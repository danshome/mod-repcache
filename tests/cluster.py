# SPDX-License-Identifier: Apache-2.0
"""Independent Apache processes with separate state and a real loopback TLS link."""
import argparse
import ctypes
import hashlib
import http.client
import os
from pathlib import Path
import secrets
import socket
import statistics
import subprocess
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

from pairing import pair, ports


def ensure(check, message):
    if not check:
        raise RuntimeError(message)


CONTEXT_PATHS = ("client-a", "client-b", "inspect", "sibling", "invalid",
                 "race-a", "race-b", "race-read")


def context_rules():
    # Static digests represent trusted, independent fixture values. A normal
    # node change must not be confused with a new context on the same key.
    rules = []
    for index, name in enumerate(CONTEXT_PATHS):
        key = ("8" if name.startswith("race-") else "f" if name=="sibling" else "e") * 64
        ctx = {"client-a":"1", "client-b":"2", "sibling":"2", "invalid":"0",
               "race-a":"3", "race-b":"4"}.get(name)
        operand = "REPCACHE_CONTEXT=" + ctx*64 if ctx else "REPCACHE_LOOKUP=1"
        rules.append(f'SecRule REQUEST_URI "@streq /{name}" "id:{110+index},phase:1,pass,nolog,'
                     f'setenv:REPCACHE_KEY={key},setenv:{operand}"')
    scope = "^/(" + "|".join(CONTEXT_PATHS) + ")$"
    return rules + [
        f'SecRule REQUEST_URI "@rx {scope}" "id:120,phase:2,deny,status:503,nolog,chain"',
        'SecRule ENV:REPCACHE_STATUS "!@streq replicated"',
        f'SecRule REQUEST_URI "@rx {scope}" "id:121,phase:2,deny,status:403,nolog,chain"',
        'SecRule ENV:REPCACHE_CONTEXTS "@ge 2"']


def check_contexts(get_a, get_b):
    ensure(get_a("inspect") == (200,"replicated","0","0"), "missing lookup was not confirmed")
    ensure(get_a("invalid")[0] == 503, "invalid context accepted")
    ensure(get_a("client-a") == (200,"replicated","1","1"), "first context unavailable")
    ensure(get_b("client-a") == (200,"replicated","2","2"), "node switch falsely denied")
    for query in (get_b, get_a):
        ensure(query("inspect") == (200,"replicated","2","2"), "lookup mutated shared state")
    ensure(get_b("client-b")[0] == 403, "first collision missed")
    ensure(get_a("inspect")[0] == 403, "remote lookup missed collision")
    ensure(get_a("client-a")[0] == 403, "original context escaped after collision")
    ensure(get_b("sibling")[0] == 200, "unrelated key incorrectly denied")
    print("Node change allowed, distinct context denied, remote read-only check denied",flush=True)
    barrier = threading.Barrier(2, timeout=5)
    def concurrent(get, route):
        barrier.wait()
        return get(route)[0]
    with ThreadPoolExecutor(2) as pool:
        a = pool.submit(concurrent, get_a, "race-a")
        b = pool.submit(concurrent, get_b, "race-b")
        ensure(sorted([a.result(), b.result()]) == [200,403], "concurrent observations misordered")
    ensure([get("race-read")[0] for get in (get_a,get_b)]==[403,403],"concurrent hold lost")
    print("Concurrent distinct contexts allowed only the first and held both subsequent lookups",flush=True)


def fields(profile):
    return (profile / "peer.conf").read_text().split()


def update(profile, index, value):
    state = fields(profile)
    state[index] = value
    (profile / "peer.conf").write_text(" ".join(state) + "\n")


class Server:
    proc = None

    def __init__(self, base, profile, port, args):
        self.base, self.profile, self.port = base, profile, port
        self.httpd = args.httpd.resolve()
        self.security = args.security
        self.foreground = args.multiprocess
        binary = (args.dist.resolve() / "bin").as_posix()
        modules = args.modules.resolve().as_posix()
        builtins = subprocess.check_output([self.httpd, "-l"], text=True)
        www = base / "www"
        www.mkdir(parents=True)
        for page in ("ready", "check", "gate", "other", "burst", "rotate", "health", *CONTEXT_PATHS):
            (www / page).write_text("synthetic")
        for index in range(getattr(args, "rows", 0)):
            (www / ("entry"+str(index))).write_text("synthetic")
        load = []
        if os.name == "nt":
            load.append(f'LoadFile "{binary}/repcache.dll"')
        elif "mpm_" not in builtins:
            load.append(f'LoadModule mpm_event_module "{modules}/mod_mpm_event.so"')
        names = ["authz_core", "setenvif", "headers"]
        if os.name != "nt":
            names.append("unixd")
        if self.security:
            names.extend(["unique_id", "security2"])
        for name in names:
            if f"mod_{name}.c" not in builtins:
                load.append(f'LoadModule {name}_module "{modules}/mod_{name}.so"')
        if self.security:
            load.extend(["SecRuleEngine On", "SecAuditEngine Off",
                         'SecRule REQUEST_URI "@streq /gate" "id:101,phase:1,pass,nolog,setenv:REPCACHE_KEY=' + 'a'*64 + '"',
                         'SecRule REQUEST_URI "@streq /gate" "id:102,phase:2,deny,status:503,nolog,chain"',
                         'SecRule ENV:REPCACHE_STATUS "!@streq replicated"',
                         'SecRule REQUEST_URI "@streq /gate" "id:103,phase:2,deny,status:403,nolog,chain"',
                         'SecRule ENV:REPCACHE_COUNT "@ge 2"'])
            load.extend(context_rules())
        module = args.dist.resolve() / "modules" / "mod_repcache.so"
        if not module.exists():
            module = args.dist.resolve() / "bin" / "mod_repcache.so"
        load.append(f'LoadModule repcache_module "{module.as_posix()}"')
        load.append(f'RepCachePeer "{profile.as_posix()}"')
        self.level=base/"level"
        load.append(f'RepCacheEvents "{base.as_posix()}/peer" "{self.level.as_posix()}"')
        for n, page in enumerate(("ready", "check", "burst", "rotate")):
            load.append(f'SetEnvIf Request_URI "^/{page}$" REPCACHE_KEY={str(n+1)*64}')
        for index in range(getattr(args, "rows", 0)):
            key = hashlib.sha256(f"entry{index}".encode()).hexdigest()
            load.append(f'SetEnvIf Request_URI "^/entry{index}$" REPCACHE_KEY={key}')
        conf = base / "httpd.conf"
        conf.write_text(f"""ServerRoot "{base.as_posix()}"
ServerName localhost
Listen 127.0.0.1:{port}
PidFile "{base.as_posix()}/httpd.pid"
ErrorLog "{base.as_posix()}/error.log"
DefaultRuntimeDir "{base.as_posix()}"
EnableSendfile Off
EnableMMAP Off
{chr(10).join(load)}
DocumentRoot "{www.as_posix()}"
<Directory "{www.as_posix()}">
    Require all granted
</Directory>
Header set X-Count "%{{REPCACHE_COUNT}}e"
Header set X-Sources "%{{REPCACHE_SOURCES}}e"
Header set X-Status "%{{REPCACHE_STATUS}}e"
SetEnvIf Request_URI "^/health$" REPCACHE_PROBE=1
Header set X-Health "%{{REPCACHE_HEALTH}}e"
Header set X-Sequence "%{{REPCACHE_SEQUENCE}}e"
Header set X-Active "%{{REPCACHE_ENTRIES}}e"
Header set X-Age "%{{REPCACHE_ACK_MS}}e"
Header set X-Reason "%{{REPCACHE_REASON}}e"
<VirtualHost 127.0.0.1:{port}>
    ServerName node.invalid
</VirtualHost>
""")
        self.cmd = [str(self.httpd), "-f", str(conf)]
        subprocess.run(self.cmd + ["-t"], check=True)

    def events(self):
        return "".join(p.read_text(errors="replace") for p in self.base.glob("peer_*_events.log"))

    def await_event(self, label, previous=0):
        for _ in range(100):
            if self.events().count(label)>previous:
                return
            time.sleep(0.05)
        raise RuntimeError("Missing diagnostic: "+label)

    def start(self):
        self.ready_before_start=self.events().count("event=replication_ready")
        self.proc = subprocess.Popen(self.cmd + (["-DFOREGROUND"] if self.foreground else ["-X"]))
        for _ in range(200):
            ensure(self.proc.poll() is None, "Apache exited during startup")
            try:
                with socket.create_connection(("127.0.0.1", self.port), timeout=0.15):
                    return
            except OSError:
                time.sleep(0.05)
        raise RuntimeError("Apache start timed out")

    def stop(self):
        if self.proc is not None:
            if self.proc.poll() is None:
                self.proc.terminate()
            self.proc.wait(timeout=12)
            self.proc = None

    def request(self, name):
        connection = http.client.HTTPConnection("127.0.0.1", self.port, timeout=3)
        try:
            connection.request("GET", "/" + name,
                               headers={"REPCACHE_COUNT": "999", "REPCACHE_KEY": "a"*64,
                                        "REPCACHE_CONTEXT":"b"*64,"REPCACHE_LOOKUP":"1",
                                        "REPCACHE_CONTEXTS":"2"})
            response = connection.getresponse()
            response.read()
            if name == "health":
                return tuple(response.getheader("X-"+v) for v in ("Health","Sequence","Active","Age"))
            if name == "burst" and response.getheader("X-Status") != "replicated":
                raise RuntimeError("Burst unavailable: status %d, reason %s" %
                                   (response.status, response.getheader("X-Reason")))
            return (response.status, response.getheader("X-Status"),
                    response.getheader("X-Count"), response.getheader("X-Sources"))
        finally:
            connection.close()

    def wait(self, expected="replicated"):
        for _ in range(120):
            result = self.request("ready")
            if result[1] == expected:
                return
            time.sleep(0.05)
        raise RuntimeError("Missing expected peer state " + expected + " got " + str(result[:2]))


def exercise(nodes, total, clients):
    first, second = nodes
    for node in nodes:
        node.start()
    for node in nodes:
        node.wait()
        ensure(node.request("other") == (200, "(null)", "(null)", "(null)"), "unrelated route changed")
    ensure(first.request("check") == (200, "replicated", "1", "1"), "initial increment")
    ensure(second.request("check") == (200, "replicated", "2", "2"), "cross-peer count")
    time.sleep(0.05)
    h=first.request("health")
    ensure(h[0]=="ready" and int(h[2])==2 and int(h[3])<=500, "invalid health metrics")
    ensure(second.request("health")[:3]==h[:3],"read-only probes changed the sequence")
    if first.security:
        check_contexts(first.request, second.request)
        ensure(first.request("gate")[0] == 200, "initial rule request failed")
        ensure(second.request("gate")[0] == 403, "cross-server denial failed")
        ensure(first.request("gate")[0] == 403, "origin did not see remote hit")
    print("Cross-server counts and unaffected route passed", flush=True)
    if first.security:
        print("ModSecurity allowed on first, denied on second and denied on first", flush=True)

    def timed(i):
        start = time.perf_counter()
        got = nodes[i%2].request("burst")
        ensure(got[:2] == (200, "replicated"), "unconfirmed burst request")
        return int(got[2]), (time.perf_counter()-start)*1000

    with ThreadPoolExecutor(clients) as pool:
        samples = list(pool.map(timed, range(total)))
    ensure(sorted(s[0] for s in samples) == list(range(1,total+1)), "lost or duplicate increment")
    times=statistics.quantiles([s[1] for s in samples], n=100)
    print(f"{total} ordered requests from {clients} workers, loopback p50 {times[49]:.2f} ms "
          f"p95 {times[94]:.2f} ms p99 {times[98]:.2f} ms", flush=True)

    first.await_event("event=replication_ready")
    if not first.foreground:
        # A broken log destination must leave replication usable.
        output=next(first.base.glob("peer_*_events.log"))
        backup=output.with_suffix(".saved")
        output.rename(backup)
        output.mkdir()
        first.level.write_text("debug")
        try:
            for _ in range(100):
                if "event log unavailable" in (first.base/"error.log").read_text(errors="replace"):
                    break
                time.sleep(0.05)
            else:
                raise RuntimeError("Missing error log warning")
            ensure(first.request("ready")[1]=="replicated","logging blocked replication")
        finally:
            output.rmdir()
            backup.rename(output)
        first.await_event("event=log_write_restored")
    first.level.write_text("trace extra")
    time.sleep(1.2)
    ensure("detail=trace" not in first.events(), "malformed setting accepted")
    first.level.write_text("trace")
    first.await_event("detail=trace")
    prior=first.events().count("detail=info")
    old=time.time()-901
    os.utime(first.level,(old,old))
    first.await_event("detail=info",prior)
    for n, node in enumerate(nodes[::-1]):
        remaining = nodes[n]
        remaining.await_event("event=replication_ready",remaining.ready_before_start)
        prior=remaining.events().count("event=replication_ready")
        prior_down=remaining.events().count("event=replication_unavailable")
        node.stop()
        remaining.wait("unavailable")
        ensure(remaining.request("health")[0]=="unavailable", "false ready probe")
        ensure(remaining.request("check")[2] == "(null)", "unconfirmed count leaked")
        ensure(remaining.request("other")[0] == 200, "outage affected unrelated route")
        if remaining.security:
            ensure(remaining.request("gate")[0] == 503, "outage policy failed")
            ensure(remaining.request("inspect")[0] == 503, "offline lookup returned stale state")
        remaining.await_event("event=replication_unavailable",prior_down)
        node.start()
        node.wait()
        remaining.await_event("event=replication_ready",prior)
        ensure(node.request("check") == (200, "replicated", str(3+n), "2"), "lost restored count")
        if node.security:
            ensure(node.request("inspect")[0] == 403, "restart lost context state")
    print("Partition behavior and automatic rejoin of either process passed", flush=True)

    second.stop()
    first.wait("unavailable")
    expected = fields(second.profile)[8]
    update(second.profile, 8, secrets.token_hex(48))
    second.start()
    time.sleep(1.3)
    ensure(all(node.request("ready")[1] == "unavailable" for node in nodes), "wrong pin accepted")
    second.await_event("reason=pin_mismatch")
    ensure(expected not in second.events() and "1"*64 not in first.events(), "sensitive event content")
    second.stop()
    update(second.profile, 8, expected)
    # Simulate a key reaching its scheduled replacement age.
    before = fields(second.profile)[7]
    update(second.profile, 4, str(int(time.time())-61*86400))
    second.start()
    second.wait()
    after = fields(second.profile)[7]
    ensure(after != before and fields(first.profile)[8] == after, "rollover not committed")
    ensure(second.request("check") == (200, "replicated", "5", "2"), "rollover lost state")
    print("Unknown peer refused and automatic key rollover passed", flush=True)


def cleanup(profiles,program=b""):
    if os.name != "nt":
        for i, path in enumerate(profiles):
            raw = bytes.fromhex("5243503100010004"+fields(path)[5]) + bytes([1-i]) + program
            name = "/rc2_" + hashlib.sha256(raw).hexdigest()[:24]
            ctypes.CDLL(None).shm_unlink(name.encode())


def main():
    parser = argparse.ArgumentParser()
    for arg in ("httpd", "modules", "dist"):
        parser.add_argument(arg, type=Path)
    parser.add_argument("--security", action="store_true")
    parser.add_argument("--multiprocess", action="store_true")
    parser.add_argument("--total", type=int, default=240)
    parser.add_argument("--clients", type=int, default=12)
    args = parser.parse_args()
    exe = "repcache-pair.exe" if os.name == "nt" else "repcache-pair"
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        profiles, _ = pair(args.dist.resolve() / "bin" / exe, root)
        nodes = [Server(root / str(i), profiles[i], p, args) for i,p in enumerate(ports())]
        try:
            exercise(nodes, args.total, args.clients)
        finally:
            for node in nodes:
                node.stop()
            cleanup(profiles)


if __name__ == "__main__":
    main()

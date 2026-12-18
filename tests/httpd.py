"""Exercise the installed module on a private loopback-only Apache listener."""
import argparse
import ctypes
import http.client
import os
from pathlib import Path
import secrets
import socket
import re
import subprocess
import tempfile
import time

p = argparse.ArgumentParser()
p.add_argument("httpd", type=Path)
p.add_argument("modules", type=Path)
p.add_argument("dist", type=Path)
p.add_argument("--security", action="store_true")
args = p.parse_args()
name = "t" + secrets.token_hex(5)
host = "127.0.0.1"
with socket.socket() as sock:
    sock.bind((host, 0))
    port = sock.getsockname()[1]
exe = str(args.httpd.resolve())
builtins = subprocess.check_output([exe, "-l"], text=True)
modules = args.modules.resolve().as_posix()
bindir = args.dist.resolve() / "bin"
with tempfile.TemporaryDirectory() as root:
    base = Path(root).as_posix()
    www = Path(root) / "www"
    www.mkdir()
    (www / "check").write_text("synthetic")
    (www / "other").write_text("test")
    config = Path(root) / "httpd.conf"
    load = ""
    if os.name == "nt":
        load += f'LoadFile "{bindir.as_posix()}/repcache.dll"\n'
    elif "mpm_" not in builtins:
        load += f'LoadModule mpm_event_module "{modules}/mod_mpm_event.so"\n'
    if os.name != "nt" and "mod_unixd.c" not in builtins:
        load += f'LoadModule unixd_module "{modules}/mod_unixd.so"\n'
    for mod in ("authz_core", "setenvif", "headers"):
        if f"mod_{mod}.c" not in builtins:
            load += f'LoadModule {mod}_module "{modules}/mod_{mod}.so"\n'
    rule = f'SetEnvIf Request_URI "^/check$" REPCACHE_KEY={"a"*64}'
    if args.security:
        load += f'LoadModule unique_id_module "{modules}/mod_unique_id.so"\n'
        load += f'LoadModule security2_module "{modules}/mod_security2.so"\n'
        rule = f"""SecRuleEngine On
SecAuditEngine Off
SecRule REQUEST_URI "@streq /check" "id:101,phase:1,pass,nolog,setenv:REPCACHE_KEY={'a'*64}"
SecRule ENV:REPCACHE_COUNT "@ge 2" "id:102,phase:2,deny,status:403,nolog"
"""
    config.write_text(f"""ServerRoot "{base}"
ServerName localhost
Listen {host}:{port}
PidFile "{base}/httpd.pid"
ServerTokens Prod
LogLevel warn repcache:info
ErrorLog "{base}/error.log"
DefaultRuntimeDir "{base}"
ServerTokens Prod
EnableSendfile Off
EnableMMAP Off
{load}
LoadModule repcache_module "{bindir.as_posix()}/mod_repcache.so"
RepCacheName {name}
DocumentRoot "{base}/www"
<Directory "{base}/www">
    Require all granted
</Directory>
{rule}
Header set X-Count "%{{REPCACHE_COUNT}}e"
""")
    command = [exe, "-f", str(config)]
    subprocess.run(command + ["-t"], check=True)
    proc = subprocess.Popen(command + ["-X"])
    try:
        for _ in range(100):
            if proc.poll() is not None:
                raise RuntimeError("Apache exited before test")
            try:
                socket.create_connection((host,port),timeout=0.1).close()
                break
            except OSError:
                time.sleep(0.05)
        for path, target in [("check", "1"), ("other", "(null)"), ("check", "2"), ("other", "(null)")]:
            c = http.client.HTTPConnection(host,port,timeout=4)
            c.request("GET", "/" + path, headers={"REPCACHE_KEY": "b"*64})
            r = c.getresponse()
            r.read()
            if "repcache" in r.getheader("Server","").lower():
                raise RuntimeError("Module exposed under ServerTokens Prod")
            count = r.getheader("X-Count")
            c.close()
            deny = args.security and target == "2"
            if r.status != (403 if deny else 200) or (not deny and count != target):
                raise RuntimeError(f"Unexpected status or count on {path}: {r.status}, {count}")
    except Exception:
        # Keep diagnostics to numeric Apache codes, exit status and fixed labels.
        time.sleep(0.25)
        log = Path(root) / "error.log"
        text = log.read_text(errors="replace") if log.exists() else ""
        print("Apache status", proc.poll(), "codes", re.findall(r"AH[0-9]+", text)[-16:],
              "cache unavailable", "storage unavailable" in text, flush=True)
        raise
    finally:
        if proc.poll() is None:
            proc.terminate()
        proc.wait(timeout=10)
        if os.name != "nt":
            n = f"/rc1_{os.geteuid()}_{name}"
            ctypes.CDLL(None).shm_unlink(n.encode())
            Path("/tmp" + n + ".lock").unlink(missing_ok=True)
print("Apache integration passed")

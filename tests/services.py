# SPDX-License-Identifier: Apache-2.0
"""Install two copies of the packaged runtime in isolated Windows Server containers."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import hashlib
import http.client
import ipaddress
import os
import secrets
import shutil
import statistics
import subprocess
import sys
import tempfile
import time
import zipfile

from cluster import CONTEXT_PATHS, check_contexts, context_rules, ensure
from maps import PROGRAM, map_config, verify

IMAGE = "mcr.microsoft.com/windows/servercore:ltsc2022"
SERVICE = "PeerHttpd"
HTTP = 18081
PORT = 27244

def docker(*args, timeout=90):
    run = subprocess.run(["docker", *args], text=True, stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, timeout=timeout)
    if run.returncode:
        raise RuntimeError(f"Container operation {args[0]} failed with {run.returncode}")
    return run.stdout.strip()


def prepare(runtime, output):
    archive, = runtime.glob("*.zip")
    for algorithm in ("sha256","sha512"):
        line = (runtime/(algorithm.upper()+"SUMS")).read_text().split()
        ensure(line == [hashlib.new(algorithm, archive.read_bytes()).hexdigest(), archive.name],
               "runtime digest mismatch")
    apache = Path("C:/Apache24")
    for name in ("bin", "modules"):
        shutil.copytree(apache/name, output/name)
    # Fresh Server Core containers do not include the VS runtime. Use only
    # the runner's installed x64 runtime DLLs, never include them in the ZIP.
    for pattern in ("msvcp140*.dll","vcruntime140*.dll","concrt140.dll"):
        for dll in (Path(os.environ["SystemRoot"])/"System32").glob(pattern):
            shutil.copyfile(dll,output/"bin"/dll.name)
    with zipfile.ZipFile(archive) as z:
        for name in ("bin/repcache.dll", "bin/repcache-pair.exe", "modules/mod_repcache.so"):
            (output/name).write_bytes(z.read("Release/"+name))
    for directory in ("www","logs","conf"):
        (output/directory).mkdir()
    for page in ("check","gate","ready","other","load","bad","large","opaque",*CONTEXT_PATHS):
        (output/"www"/page).write_text("fixture")
    (output/"conf"/"httpd.conf").write_text(f"""ServerRoot "C:/Apache24"
Listen {HTTP}
ServerName localhost
ErrorLog logs/error.log
PidFile logs/httpd.pid
EnableSendfile Off
EnableMMAP Off
LoadModule authz_core_module modules/mod_authz_core.so
LoadModule headers_module modules/mod_headers.so
LoadModule setenvif_module modules/mod_setenvif.so
LoadModule unique_id_module modules/mod_unique_id.so
LoadModule security2_module modules/mod_security2.so
LoadFile bin/repcache.dll
LoadModule repcache_module modules/mod_repcache.so
RepCachePeer "C:/peer"
DocumentRoot "C:/Apache24/www"
<Directory "C:/Apache24/www">
    Require all granted
</Directory>
SecRuleEngine On
SecAuditEngine Off
SecRule REQUEST_URI "@streq /gate" "id:101,phase:1,pass,nolog,setenv:REPCACHE_KEY={'a'*64}"
SecRule REQUEST_URI "@streq /gate" "id:102,phase:2,deny,status:503,nolog,chain"
SecRule ENV:REPCACHE_STATUS "!@streq replicated"
SecRule REQUEST_URI "@streq /gate" "id:103,phase:2,deny,status:403,nolog,chain"
SecRule ENV:REPCACHE_COUNT "@ge 2"
{chr(10).join(context_rules())}
SetEnvIf Request_URI "^/ready$" REPCACHE_KEY={'b'*64}
SetEnvIf Request_URI "^/check$" REPCACHE_KEY={'c'*64}
SetEnvIf Request_URI "^/load$" REPCACHE_KEY={'d'*64}
Header set X-State "%{{REPCACHE_STATUS}}e"
Header set X-Count "%{{REPCACHE_COUNT}}e"
Header set X-Nodes "%{{REPCACHE_SOURCES}}e"
Header set X-Reason "%{{REPCACHE_REASON}}e"
""")


class Node:
    def __init__(self):
        self.name="rc"+secrets.token_hex(6)
        self.created=False

    def install(self, folder):
        docker("run","--isolation=process","--network","nat","--name",self.name,
               "-di", "--user","ContainerAdministrator", IMAGE,"cmd.exe",timeout=180)
        self.created=True
        self.ip=docker("inspect","--format","{{range .NetworkSettings.Networks}}{{.IPAddress}}{{end}}",self.name)
        address=ipaddress.ip_address(self.ip)
        ensure(address.version==4 and address.is_private and not address.is_loopback,"expected private network")
        docker("cp",str(folder),self.name+":C:/Apache24",timeout=180)
        ensure("Server version" in self.cmd("C:/Apache24/bin/httpd.exe","-v"),"Apache unavailable")

    def cmd(self,*args):
        return docker("exec",self.name,*args)

    def enroll(self,role,remote):
        return subprocess.Popen(["docker","exec","-i",self.name,"C:/Apache24/bin/repcache-pair.exe",
             role,"C:/peer",f"{self.ip}:{PORT}",f"{remote.ip}:{PORT}"],
             stdin=subprocess.PIPE,stdout=subprocess.PIPE,text=True)

    def start(self,install=False):
        if install:
            self.cmd("C:/Apache24/bin/httpd.exe","-k","install","-n",SERVICE,
                     "-f","C:/Apache24/conf/httpd.conf")
        self.cmd("sc.exe","start",SERVICE)
        self.wait(None)

    def stop(self):
        self.cmd("sc.exe","stop",SERVICE)
        for _ in range(40):
            if "STOPPED" in self.cmd("sc.exe","query",SERVICE):
                return
            time.sleep(.25)
        raise RuntimeError("Service did not stop")

    def get(self, route):
        connection=http.client.HTTPConnection(self.ip,HTTP,timeout=3)
        try:
            connection.request("GET","/"+route)
            response=connection.getresponse()
            response.read()
            if route=="load" and response.getheader("X-State")!="replicated":
                raise RuntimeError("Workload unavailable: %s" % response.getheader("X-Reason"))
            return (response.status,response.getheader("X-State"),response.getheader("X-Count"),
                    response.getheader("X-Nodes"))
        finally:
            connection.close()

    def wait(self,mode):
        for _ in range(60):
            try:
                got=self.get("ready")
                if got[0]==200 and (mode is None or got[1]==mode):
                    return
            except (OSError,http.client.HTTPException):
                pass
            time.sleep(.25)
        state=self.cmd("sc.exe","query",SERVICE)
        logs=self.cmd("cmd.exe","/c","type","C:\\Apache24\\logs\\error.log")
        failed="peer enrollment unavailable" in logs
        raise RuntimeError(f"Expected state {mode}. Service running: {'RUNNING' in state}. Enrollment unavailable: {failed}")

    def dispose(self):
        if self.created:
            docker("rm","--force",self.name)


def enroll(a,b):
    commands=[a.enroll("primary",b),b.enroll("replica",a)]
    def prompt(proc):
        for line in proc.stdout:
            if line.startswith("Verification code:"):
                return line.split(":")[1].split()
        raise RuntimeError("Enrollment ended before confirmation")
    try:
        with ThreadPoolExecutor(2) as pool:
            tasks=[pool.submit(prompt,p) for p in commands]
            try:
                left,right=[task.result(timeout=25) for task in tasks]
                ensure(left==right and len(left)==6,"pairing did not match")
            except Exception:
                for p in commands:
                    if p.poll() is None:
                        p.kill()
                raise
        for p in commands:
            p.stdin.write("MATCH\n")
            p.stdin.flush()
        for p in commands:
            ensure(p.wait(timeout=10)==0,"peer enrollment failed")
    finally:
        for p in commands:
            if p.poll() is None:
                p.kill()
            p.wait()
            p.stdout.close()
            p.stdin.close()


def check(nodes):
    a,b=nodes
    ensure(a.ip!=b.ip,"expected independent network addresses")
    enroll(a,b)
    print("Independent Windows identities paired over private network",flush=True)
    for n in nodes:
        ensure("Local enrollment verified" in n.cmd("C:/Apache24/bin/repcache-pair.exe","--check","C:/peer"),
               "console cannot reopen enrollment")
        owner=n.cmd("powershell.exe","-NoProfile","-Command",
                    "$a=Get-Acl C:/peer; $a.GetOwner([Security.Principal.SecurityIdentifier]).Value")
        ensure(owner in ("S-1-5-18","S-1-5-32-544"),"unexpected service enrollment owner")
    for n in nodes:
        n.start(install=True)
    for n in nodes:
        n.wait("replicated")
    ensure(a.get("check")== (200,"replicated","1","1"),"first observation")
    ensure(b.get("check")== (200,"replicated","2","2"),"second observation")
    ensure([n.get("gate")[0] for n in (a,b,a)]==[200,403,403],"rule sequence")
    check_contexts(a.get,b.get)
    print("Service account access and cross-node enforcement passed",flush=True)
    def load(i):
        start=time.perf_counter()
        response=nodes[i%2].get("load")
        ensure(response[:2]==(200,"replicated"),"unconfirmed observation under load")
        return int(response[2]), (time.perf_counter()-start)*1000
    with ThreadPoolExecutor(12) as pool:
        values=list(pool.map(load,range(1200)))
    ensure(sorted(v[0] for v in values)==list(range(1,1201)),"lost updates")
    ms=statistics.quantiles([v[1] for v in values],n=100)
    print(f"1200 ordered requests p50 {ms[49]:.2f} ms p95 {ms[94]:.2f} ms p99 {ms[98]:.2f} ms",flush=True)
    for i in (0,1):
        reboot,other=nodes[i],nodes[1-i]
        reboot.stop()
        other.wait("unavailable")
        ensure(other.get("gate")[0]==503 and other.get("other")[0]==200,"outage policy")
        ensure(other.get("inspect")[0]==503,"offline lookup returned stale state")
        reboot.start()
        reboot.wait("replicated")
        ensure(reboot.get("check")== (200,"replicated",str(3+i),"2"),"restart state")
        ensure(reboot.get("gate")[0]==403,"prior rule lost")
        ensure(reboot.get("inspect")[0]==403,"restart lost context state")
    print("Rolling service restarts, resync, outage behavior and unrelated paths passed",flush=True)


def check_maps(nodes,root):
    conf=root/"conf"/"httpd.conf"
    script=root/"conf"/"sample.lua"
    script.write_text(PROGRAM)
    conf.write_text(conf.read_text()+map_config(root,"C:/Apache24/modules","C:/Apache24/conf/sample.lua"))
    for n in nodes:
        n.stop()
        for file in (conf,script):
            docker("cp",str(file),n.name+":C:/Apache24/conf/"+file.name)
    for n in nodes: n.start()
    for n in nodes: n.wait("replicated")
    verify(nodes[0].get,nodes[1].get)
    for i,n in enumerate(nodes):
        n.stop()
        nodes[1-i].wait("unavailable")
        ensure(nodes[1-i].get("check")[2]=="E","unexpected offline map result")
        n.start()
        n.wait("replicated")
        ensure(n.get("check")[2]=="193" and n.get("opaque")[2]=="4","lost map after restart")
    print("Windows services restored ordered maps on either restart",flush=True)


if __name__=="__main__":
    with tempfile.TemporaryDirectory() as tmp:
        root=Path(tmp)/"Apache24"
        prepare(Path(sys.argv[1]),root)
        print("Runtime ZIP verified",flush=True)
        nodes=[Node(),Node()]
        try:
            for node in nodes:
                node.install(root)
            print("Two isolated Server Core containers running",flush=True)
            check(nodes)
            check_maps(nodes,root)
        finally:
            for node in nodes:
                node.dispose()

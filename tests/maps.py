# SPDX-License-Identifier: Apache-2.0
"""Run the internal rewrite map against a real pair with no external services."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import argparse
import hashlib
import os
import subprocess
import tempfile
import time

from cluster import Server,cleanup,ensure,pair,ports

PROGRAM = """return function(key,now)
    if key=="ready" then return 0 end
    local value=tonumber(cache.get("counter") or "0")
    if key=="check" then return value end
    if key=="bad" then cache.put("counter","99",5000) error("failed write") end
    if key=="large" then cache.put("opaque",string.rep("x",40000),60000) return 1 end
    if key=="load" then
        cache.put("counter",tostring(value+1),60000)
        return value+1
    end
    if key=="opaque" then return #(cache.get("opaque") or "")//10000 end
    return 255
end
"""


def map_config(base,modules,script):
    return f"""
LoadModule rewrite_module "{modules}/mod_rewrite.so"
RepCacheMap "{script}"
RewriteMap sample int:repcache
<LocationMatch "^/(ready|check|load|bad|large|opaque)$">
    RewriteEngine On
    RewriteCond %{{REQUEST_URI}} ^/([a-z]+)$
    RewriteCond "${{sample:%1|E}}" "^([0-9]+|E)$"
    RewriteRule ^ - [E=MAP_RESULT:%1]
</LocationMatch>
Header set X-Count "%{{MAP_RESULT}}e"
"""


def verify(a,b):
    ensure(a("check")[2]=="0","new map had data")
    ensure(b("load")[2]=="1" and a("check")[2]=="1","remote map not visible")
    ensure(a("bad")[2]=="E" and b("check")[2]=="1","partial change escaped")
    ensure(b("large")[2]=="1" and a("opaque")[2]=="4","large row lost")
    def act(i):
        r=(a,b)[i%2]("load")
        ensure(r[:2]==(200,"replicated"),"map load unavailable")
        return int(r[2])
    with ThreadPoolExecutor(12) as pool:
        observed=list(pool.map(act,range(192)))
    ensure(sorted(observed)==list(range(2,194)),"unordered map changes")
    print("Internal rewrite map ordered 192 concurrent changes, rejected partial updates and replicated large values",flush=True)


def main():
    parser=argparse.ArgumentParser()
    for arg in ("httpd","modules","dist"):
        parser.add_argument(arg,type=Path)
    parser.add_argument("--multiprocess",action="store_true")
    parser.add_argument("--security",action="store_true")
    args=parser.parse_args()
    with tempfile.TemporaryDirectory() as folder:
        root=Path(folder)
        tool="repcache-pair.exe" if os.name=="nt" else "repcache-pair"
        profiles,_=pair(args.dist.resolve()/"bin"/tool,root)
        nodes=[Server(root/str(i),profiles[i],p,args) for i,p in enumerate(ports())]
        a,b=nodes
        try:
            for n in nodes:
                for route in ("load","bad","large","opaque"):
                    (n.base/"www"/route).write_text("fixture")
                script=n.base/"sample.lua"
                script.write_text(PROGRAM)
                n.program=hashlib.sha256(script.read_bytes()).digest()
                conf=n.base/"httpd.conf"
                content=conf.read_text()
                config=map_config(n.base,args.modules.resolve().as_posix(),script.as_posix())
                content=content.replace("<VirtualHost ",config+"\n<VirtualHost ")
                content=content.replace("ServerName node.invalid","ServerName node.invalid\n    RewriteEngine On\n    RewriteOptions Inherit")
                conf.write_text(content)
                subprocess.run(n.cmd+["-t"],check=True)
                n.start()
            for n in nodes: n.wait()
            verify(a.request,b.request)
            for i in (0,1):
                n=nodes[i]
                n.stop()
                nodes[1-i].wait("unavailable")
                ensure(nodes[1-i].request("check")[2]=="E","offline map returned data")
                n.start()
                n.wait()
                ensure(n.request("check")[2]=="193" and n.request("opaque")[2]=="4","map lost on restart")
            print("Map restart recovery in both directions and offline behavior passed",flush=True)
            b.stop()
            a.wait("unavailable")
            script=b.base/"sample.lua"
            script.write_text(PROGRAM+"-- incompatible\n")
            wrong=hashlib.sha256(script.read_bytes()).digest()
            b.start()
            time.sleep(.8)
            ensure(all(n.request("ready")[2]=="E" for n in nodes),"mismatched programs connected")
            b.stop()
            cleanup(profiles,wrong)
            script.write_text(PROGRAM)
            b.start()
            b.wait()
            ensure(b.request("check")[2]=="193","state missing after restored map")
            print("Mismatched maps refused and matching programs restored",flush=True)
        finally:
            for n in nodes: n.stop()
            cleanup(profiles)
            if hasattr(a,"program"): cleanup(profiles,a.program)


if __name__=="__main__":
    main()

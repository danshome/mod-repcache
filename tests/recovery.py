# SPDX-License-Identifier: Apache-2.0
"""Test state continuity with an opaque loopback fault injector and disposable peers."""
import argparse
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import os
import select
import socket
import tempfile
import threading
import time

from cluster import Server, cleanup, ensure, fields, update
from pairing import pair, ports


class FaultLink:
    def __init__(self, destination):
        self.destination = ("127.0.0.1", int(destination.split(":")[1]))
        self.listener = socket.socket()
        self.listener.bind(("127.0.0.1", 0))
        self.address = "127.0.0.1:" + str(self.listener.getsockname()[1])
        self.listener.listen(4)
        self.listener.settimeout(0.1)
        self.halt = threading.Event()
        self.pause = threading.Event()
        self.cut = threading.Event()
        self.interrupted = threading.Event()
        self.thread = threading.Thread(target=self.run, daemon=True)
        self.thread.start()

    def run(self):
        while not self.halt.is_set():
            try:
                client, _ = self.listener.accept()
                with client:
                    if self.pause.is_set():
                        continue
                    with socket.create_connection(self.destination, timeout=1) as server:
                        client.settimeout(1)
                        self.relay(server, client)
            except OSError:
                continue

    def relay(self, server, client):
        transferred = 0
        while not self.halt.is_set():
            sockets, _, _ = select.select([server, client], [], [], 0.1)
            for source in sockets:
                data = source.recv(8192)
                if not data:
                    return
                if self.pause.is_set():
                    # Simulate a half-open connection. Do not reset either end.
                    continue
                if source is server:
                    transferred += len(data)
                    # The full ML-DSA handshake is larger than the former
                    # 8 KiB cutoff. Interrupt the image, not authentication.
                    if self.cut.is_set() and transferred > 24576:
                        client.sendall(data[:len(data)//2])
                        self.pause.set()
                        self.interrupted.set()
                        return
                target = client if source is server else server
                target.sendall(data)

    def close(self):
        self.halt.set()
        self.thread.join(5)
        self.listener.close()
        ensure(not self.thread.is_alive(), "relay did not exit")


def wait_health(nodes, expected):
    stop = time.monotonic() + 12
    while time.monotonic() < stop:
        if all(node.request("health")[0] == expected for node in nodes):
            return
        time.sleep(0.05)
    raise RuntimeError("Both peers did not reach "+expected)


def exercise(nodes, link, count):
    a,b = nodes
    a.start()
    b.start()
    wait_health(nodes,"ready")
    ensure(a.request("health")[2]=="0","unexpected initial records")

    def fill(i):
        ensure(a.request("entry"+str(i))[1:] == ("replicated","1","1"),"seed observation failed")

    with ThreadPoolExecutor(8) as pool:
        list(pool.map(fill, range(count)))
    ensure(b.request("health")[2]==str(count),"incomplete initial copy")

    # Keep both processes up, drop traffic without FIN or RST.
    link.pause.set()
    wait_health(nodes,"unavailable")
    for node in nodes:
        ensure(node.request("entry0")[1:3]==("unavailable","(null)"),"stale count during cut")
        ensure(node.request("other")[0]==200,"unrelated path unavailable")
    link.pause.clear()
    wait_health(nodes,"ready")
    ensure(b.request("entry0")[1:]==("replicated","2","2"),"state lost during black hole")
    print("Half-open link detected, no stale result, automatic recovery passed",flush=True)

    # Cold mirror with a deliberately truncated multi-record snapshot.
    b.stop()
    a.wait("unavailable")
    link.cut.set()
    b.start()
    ensure(link.interrupted.wait(12),"snapshot not interrupted")
    wait_health(nodes,"unavailable")
    ensure(b.request("entry0")[1:3]==("unavailable","(null)"),"partial image visible")
    link.cut.clear()
    link.pause.clear()
    wait_health(nodes,"ready")
    ensure(b.request("health")[2]==str(count),"incomplete second attempt")
    ensure(b.request("entry0")[1:]==("replicated","3","2"),"recovery missed first entry")
    ensure(b.request("entry"+str(count-1))[1:]==("replicated","2","2"),"recovery missed last entry")
    print("Truncated image rejected and full snapshot retried successfully",flush=True)

    # Both current keys have reached renewal age. No operator action after enrollment.
    old=[fields(n.profile)[7] for n in nodes]
    for node in nodes:
        update(node.profile,4,str(int(time.time())-61*86400))
    link.pause.set()
    wait_health(nodes,"unavailable")
    link.pause.clear()
    wait_health(nodes,"ready")
    for i,n in enumerate(nodes):
        data=fields(n.profile)
        ensure(data[7]!=old[i] and data[8]==fields(nodes[1-i].profile)[7],"asymmetric key change")
        ensure(all(v=="0"*96 for v in data[9:]),"pending key after activation")
    ensure(a.request("entry0")[1:]==("replicated","4","2"),"rollover reset count")
    print("Simultaneous renewal, retirement and counter continuity passed",flush=True)


def main():
    parser=argparse.ArgumentParser()
    for name in ("httpd","modules","dist"):
        parser.add_argument(name,type=Path)
    args=parser.parse_args()
    args.security=False
    args.multiprocess=False
    args.rows=512
    exe="repcache-pair.exe" if os.name=="nt" else "repcache-pair"
    with tempfile.TemporaryDirectory() as directory:
        root=Path(directory)
        profiles, endpoints=pair(args.dist.resolve()/"bin"/exe,root)
        link=FaultLink(endpoints[0])
        nodes=[]
        try:
            update(profiles[1],3,link.address)
            nodes=[Server(root/str(i),profiles[i],port,args) for i,port in enumerate(ports())]
            exercise(nodes,link,args.rows)
        finally:
            for node in nodes:
                node.stop()
            link.close()
            cleanup(profiles)


if __name__=="__main__":
    main()

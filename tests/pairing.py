# SPDX-License-Identifier: Apache-2.0
"""Drive two synthetic consoles without printing identity data."""
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time


def ports():
    with socket.socket() as a, socket.socket() as b:
        for s in (a, b):
            s.bind(("127.0.0.1", 0))
        return [s.getsockname()[1] for s in (a, b)]


def pair(tool, directory, approve=True):
    paths = [directory / "first", directory / "second"]
    endpoints = [f"127.0.0.1:{n}" for n in ports()]
    procs = []
    try:
        for n, role in enumerate(("primary", "replica")):
            procs.append(subprocess.Popen([str(tool), role, str(paths[n]), endpoints[n], endpoints[1-n]],
                                          stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True))

        def code(proc):
            verified = False
            for line in proc.stdout:
                if line.startswith("Verified TLS 1.3 / TLS_AES_256_GCM_SHA384 / MLKEM1024 / mutual ML-DSA-87"):
                    verified = True
                if line.startswith("Verification code:"):
                    if not verified:
                        raise RuntimeError("Missing negotiated peer security checks")
                    return line.split(":")[1].split()
            raise RuntimeError("No verification prompt")

        with ThreadPoolExecutor(2) as pool:
            tasks = [pool.submit(code, proc) for proc in procs]
            try:
                a, b = [task.result(12) for task in tasks]
                if a != b or len(a) != 6 or any(len(word) != 4 for word in a):
                    raise RuntimeError("Mismatched verification codes")
            except Exception:
                for proc in procs:
                    if proc.poll() is None:
                        proc.kill()
                raise
        for n, proc in enumerate(procs):
            proc.stdin.write("MATCH\n" if approve or n == 0 else "CANCEL\n")
            proc.stdin.flush()
        for proc, path in zip(procs, paths):
            result = proc.wait(timeout=8)
            if (result == 0) != approve or (path / "peer.conf").is_file() != approve:
                raise RuntimeError("Pairing outcome incorrect")
        return paths, endpoints
    finally:
        for proc in procs:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            proc.stdout.close()
            proc.stdin.close()


def reject_downgrades(tool):
    # Each client offers one incompatible option. Verify an actual TLS alert,
    # so a client failing locally or a connection timeout cannot pass.
    cases = [
        ("version", ["-tls1_2"], 70),
        ("cipher", ["-tls1_3", "-ciphersuites", "TLS_AES_128_GCM_SHA256"], 40),
        ("classical group", ["-tls1_3", "-groups", "P-384"], 40),
        ("hybrid group", ["-tls1_3", "-groups", "X25519MLKEM768"], 40),
        ("signature", ["-tls1_3", "-sigalgs", "ecdsa_secp384r1_sha384"], 40),
        ("missing client certificate", ["-tls1_3", "-groups", "MLKEM1024",
                                        "-sigalgs", "mldsa87", "-ciphersuites", "TLS_AES_256_GCM_SHA384"], 116),
    ]
    for reason, options, alert in cases:
        with tempfile.TemporaryDirectory() as root:
            output = Path(root) / "peer"
            endpoints = [f"127.0.0.1:{n}" for n in ports()]
            with subprocess.Popen([tool, "primary", output, *endpoints], text=True,
                                  stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL) as server:
                try:
                    if not server.stdout.readline().startswith("Waiting"):
                        raise RuntimeError("Cannot create test peer")
                    for _ in range(25):
                        result = subprocess.run(["openssl", "s_client", "-connect", endpoints[0], "-brief",
                                                 "-ign_eof", *options], text=True, timeout=8,
                                                stdin=subprocess.DEVNULL, capture_output=True)
                        if "connect:errno=" not in result.stderr:
                            break
                        time.sleep(0.03)
                    if f"alert number {alert}" not in result.stderr.lower():
                        raise RuntimeError(f"Expected TLS alert {alert} for {reason}")
                    if not server.wait(8) or (output / "peer.conf").exists():
                        raise RuntimeError(f"Enrolled invalid peer for {reason}")
                finally:
                    if server.poll() is None:
                        server.kill()
                        server.wait()
    print("Rejected TLS 1.2, AES-128, classical and hybrid groups, alternate signatures and missing client identity")


if __name__ == "__main__":
    tool = Path(sys.argv[1]).resolve()
    for accept in (False, True):
        with tempfile.TemporaryDirectory() as root:
            paths, endpoints = pair(tool, Path(root), accept)
            for profile in paths:
                verify = subprocess.run([tool, "--check", profile], timeout=5, capture_output=True)
                if (verify.returncode == 0) != accept:
                    raise RuntimeError("Enrollment preflight disagrees with pairing outcome")
            if accept:
                retry = subprocess.run([tool, "primary", paths[0], *endpoints], timeout=5,
                                       capture_output=True)
                if retry.returncode == 0:
                    raise RuntimeError("Replaced an existing identity")
                settings = paths[0] / "peer.conf"
                settings.write_text(settings.read_text().replace("rcp2 ", "rcp1 ", 1))
                if not subprocess.run([tool, "--check", paths[0]], timeout=5, capture_output=True).returncode:
                    raise RuntimeError("Accepted previous enrollment")
    print("TLS 1.3, AES-256-GCM/SHA-384, ML-KEM-1024, mutual ML-DSA-87 and pairing protections passed")
    reject_downgrades(tool)

#!/usr/bin/env python3
"""Offline integration test for the local DNS forwarding cache."""
import os
import socket
import subprocess
import sys
import threading
import time

binary = sys.argv[1]

def free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port

up_port, listen_port = free_port(), free_port()
TTL = 7200  # longer than the cache cap: must still be cached
upstream_count = 0
stop = threading.Event()
up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
up.bind(("127.0.0.1", up_port))
up.settimeout(0.2)

def upstream():
    global upstream_count
    while not stop.is_set():
        try:
            q, peer = up.recvfrom(4096)
        except socket.timeout:
            continue
        upstream_count += 1
        question_end = 12
        while q[question_end]:
            question_end += 1 + q[question_end]
        question_end += 5
        answer = bytearray(q[:question_end])
        answer[2:4] = b"\x81\x80"
        answer[6:8] = b"\x00\x01"
        answer += b"\xc0\x0c\x00\x01\x00\x01\x00\x00\x1c\x20\x00\x04\x01\x02\x03\x04"
        up.sendto(answer, peer)

thread = threading.Thread(target=upstream, daemon=True)
thread.start()
fd, path = None, None
try:
    import tempfile
    with tempfile.NamedTemporaryFile("w", delete=False) as f:
        f.write("# no upstream yet, as at boot before DHCP\n")
        path = f.name
    env = os.environ.copy()
    env.update({
        "AETHER_DNS_UPSTREAM_FILE": path,
        "AETHER_DNS_UPSTREAM_PORT": str(up_port),
        "AETHER_DNS_LISTEN_PORT": str(listen_port),
        "AETHER_DNS_ALLOW_LOOPBACK_UPSTREAM": "1",
    })
    proc = subprocess.Popen([binary], env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    client = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    client.settimeout(2)
    q = (b"\x12\x34\x01\x00\x00\x01\x00\x00\x00\x00\x00\x00"
         b"\x07example\x03com\x00\x00\x01\x00\x01")
    for _ in range(30):
        try:
            client.sendto(q, ("127.0.0.1", listen_port))
            first, _ = client.recvfrom(4096)
            break
        except (OSError, socket.timeout):
            time.sleep(0.05)
    else:
        raise RuntimeError("DNS daemon did not start")
    assert first[3] & 0x0F == 2 and upstream_count == 0, "expected SERVFAIL without an upstream"
    with open(path, "w") as f:
        f.write("nameserver 127.0.0.1\n")
    client.sendto(q, ("127.0.0.1", listen_port))
    first, _ = client.recvfrom(4096)
    ttl1 = int.from_bytes(first[-10:-6], "big")
    time.sleep(1.1)
    client.sendto(q, ("127.0.0.1", listen_port))
    second, _ = client.recvfrom(4096)
    ttl2 = int.from_bytes(second[-10:-6], "big")
    assert first[-4:] == b"\x01\x02\x03\x04", "forwarded answer payload differs"
    assert upstream_count == 1, f"expected one upstream query, got {upstream_count}"
    assert ttl1 == TTL and ttl2 < ttl1, f"cached TTL was not aged: {ttl1} -> {ttl2}"
    print("PASS: DNS upstream reload, forwarding, caching of a long TTL, TTL aged on cache hit")
finally:
    if 'proc' in locals():
        proc.terminate()
        try:
            proc.wait(timeout=2)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait()
    if path:
        os.unlink(path)
    stop.set()
    up.close()

#!/usr/bin/env python3
"""Guest side of tests/qemu-network-test.sh. The portal check talks to a server on the host (10.0.2.2 in the guest),
so the pass/fail result does not depend on internet access."""
import http.server, os, re, sys, threading
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "gui"))
from qemu_session import Session


class NoContent(http.server.BaseHTTPRequestHandler):
    def do_GET(self):
        self.send_response(204)
        self.end_headers()

    def log_message(self, *a):
        pass


srv = http.server.HTTPServer(("127.0.0.1", 0), NoContent)
threading.Thread(target=srv.serve_forever, daemon=True).start()
checks = []


def check(label, ok, detail=""):
    checks.append(bool(ok))
    print(("PASS " if ok else "FAIL ") + label + ("" if ok else f"\n---- {detail[-1500:]}\n----"), flush=True)


s = Session(initrd=os.environ["AETHER_TEST_INITRD"],
            extra_args=["-netdev", "user,id=n0", "-device", "virtio-net-pci,netdev=n0"])
n = [0]


def run(cmd, timeout=90):
    """Run one guest command; return its output. The end marker is assembled by the shell so the echo cannot match."""
    n[0] += 1
    mark = s.mark()
    s.serial(f"{cmd}; echo END''{n[0]}=$?")
    s.wait(rf"END{n[0]}=\d+", timeout, since=mark)
    out = s.text_since(mark)
    m = re.search(rf"END{n[0]}=(\d+)", out)
    return out, int(m.group(1)) if m else -1


try:
    check("boot reaches the serial login", s.wait(r"aether login:", 240) is not None, s.text())
    s.serial("root")
    s.wait(r"Password:", 60)
    s.serial(os.environ["AETHER_TEST_ROOT_PASSWORD"])
    check("root shell", s.wait(r"(?m)[#$] ?(\x1b\[6n)?$", 90) is not None, s.text())
    out, rc = run("aether network environment")
    check("environment is detected as qemu", "environment: qemu" in out and "automatic" in out, out)
    out, rc = run("cat /run/aether/environment")
    check("netd publishes the environment record", "kind=qemu" in out, out)
    out, rc = run("aether network capabilities")
    check("virtio NIC discovered from the live kernel", "virtio_net" in out and "ethernet" in out, out)
    check("no Wi-Fi is invented", ": wifi" not in out, out)
    out, rc = run("I=$(for p in /sys/class/net/*; do [ -e $p/device ] && basename $p; done | head -n1); echo IFACE=$I")
    m = re.search(r"IFACE=([a-z]\w*)\s", out)
    iface = m.group(1) if m else "eth0"
    out, rc = run(f"aether network profile set {iface} METHOD=dhcp")
    check("profile written through netd", rc == 0, out)
    out, rc = run("aether network apply", 120)
    check("profile applied through netd", rc == 0 and "applied" in out, out)
    out, rc = run("aether network status")
    check("DHCPv4 address and default route", "10.0.2.15" in out and "10.0.2.2" in out, out)
    out, rc = run("cat /etc/resolv.conf /etc/aether/resolv.upstream")
    check("local resolver in front, DHCP server as upstream", "127.0.0.1" in out and "10.0.2.3" in out, out)
    out, rc = run("aether service status dnsd")
    check("dnsd is running", "running" in out, out)
    out, rc = run("ping -c 1 -W 5 10.0.2.2")
    check("gateway answers ping", rc == 0, out)
    out, rc = run(f"aether network captive 10.0.2.2 {srv.server_port}")
    check("portal check through the configured link", rc == 0 and "no captive portal" in out, out)
    out, rc = run("aether network apply", 120)
    check("applying twice is safe", rc == 0, out)
    out, rc = run("nslookup example.com 127.0.0.1", 40)
    print(("INFO external lookup through dnsd succeeded" if rc == 0 else
           "INFO external lookup through dnsd did not succeed (depends on the host's internet DNS; not counted)"))
    out, rc = run("aether service status ntpd")
    print("INFO ntpd: " + " | ".join(l for l in out.splitlines() if "state" in l.lower() or "running" in l or "fail" in l)[:200])
finally:
    s.proc.kill()
    srv.shutdown()
print(f"QEMU-NETWORK SUMMARY pass={sum(checks)} fail={len(checks) - sum(checks)}")
sys.exit(0 if checks and all(checks) else 1)

#!/usr/bin/env python3
"""Verify ordinary multi-user QEMU boot reaches Aether getty without a root shell."""
import os, re, sys
sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "gui"))
from qemu_session import Session

s = None
checks = []
def check(label, ok, detail=""):
    checks.append(bool(ok))
    print(("PASS " if ok else "FAIL ") + label + ("" if ok else f" [{detail}]"), flush=True)
try:
    initrd = os.path.join(os.path.dirname(__file__), "../build/aether-initramfs.cpio.gz")
    s = Session(pointer="ps2", initrd=initrd)
    print("kernel:", s.kernel_desc, flush=True)
    check("native init reaches multi-user target", s.wait(r"Aether: boot target: multi-user", 90) is not None, s.text()[-1000:])
    check("ASS starts the configured text login on ttyS0", s.wait(r"aether login:", 45) is not None, s.text()[-1400:])
    log = s.text()
    check("normal boot does not start a recovery root shell", "started recovery" not in log and "~ #" not in log, log[-900:])
    check("login prompt is Aether-owned", "Aether OS (x86_64) ttyS0" in log)
finally:
    if s:
        try: s.qmp("quit")
        except Exception:
            try: s.proc.kill()
            except Exception: pass
        try: os.unlink(s.sock_path)
        except OSError: pass
passed = sum(checks)
print(f"QEMU-LOGIN SUMMARY pass={passed} fail={len(checks)-passed}")
sys.exit(0 if checks and passed == len(checks) else 1)

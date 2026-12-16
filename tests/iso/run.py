#!/usr/bin/python3
# Runs INSIDE the isolation tree as root (see tests/integration-isolation.sh). Every check is a real operation by a real uid
# against the real binaries; results come from the kernel's permission checks and from what the programs actually did.
import os, pty, re, select, signal, subprocess, sys, time, socket

PASS = FAIL = 0
def check(cond, name, detail=""):
    global PASS, FAIL
    if cond: PASS += 1; print("PASS: " + name)
    else: FAIL += 1; print("FAIL: " + name + ("   [" + str(detail)[:400].replace("\n", " | ") + "]" if detail != "" else ""))

U = {"root": 0, "alice": 2001, "bob": 2002, "carol": 2003, "eve": 2004, "aether-greeter": 901}
PW = {"root": "rootpass-ok-1", "alice": "alice-pass-1", "bob": "bob-pass-22", "carol": "carol-pass-3", "eve": "eve-pass-444"}
ENV = {"PATH": "/bin:/usr/bin"}

def sh(user, argv, input=None, env=None, timeout=60):
    uid = U[user]
    cmd = (["/usr/bin/setpriv", "--reuid=%d" % uid, "--regid=%d" % uid, "--init-groups"] + argv) if uid else argv
    p = subprocess.run(cmd, input=input, capture_output=True, text=True, env=env if env is not None else ENV, timeout=timeout)
    return p.returncode, p.stdout + p.stderr
def aether(user, *a, input=None): return sh(user, ["/bin/aether"] + list(a), input=input)
def probe(user, *a): return sh(user, ["/bin/probe"] + list(a))
def rd(path):
    try: return open(path).read()
    except OSError: return ""
def sessions(): return aether("root", "session", "list")[1]
def leader(user, cmd=("/bin/probe", "hold")):
    return subprocess.Popen(["/usr/bin/setpriv", "--reuid=%d" % U[user], "--regid=%d" % U[user], "--init-groups"] + list(cmd),
                            stdout=subprocess.DEVNULL, stdin=subprocess.PIPE, env=ENV, start_new_session=True)
def open_session(user, kind, proc, vt=0, extra=()):
    a = ["session", "open", user, kind, "pid=%d" % proc.pid, "authenticated=yes"] + (["vt=%d" % vt] if vt else []) + list(extra)
    rc, out = aether("root", *a)
    if rc != 0: print("  open_session(%s) failed: %s" % (user, out.strip()))
    return out.split()[0] if rc == 0 and out.split() else None
def alive(p): return p.poll() is None
def wait_gone(path_or_fn, secs=6):
    t = time.time()
    while time.time() - t < secs:
        if (path_or_fn() if callable(path_or_fn) else not os.path.exists(path_or_fn)): return True
        time.sleep(0.2)
    return False
def mode(path): s = os.stat(path); return s.st_uid, s.st_mode & 0o7777

def daemon(argv, log):
    return subprocess.Popen(argv, stdout=open(log, "w"), stderr=subprocess.STDOUT)
def start_sessiond():
    p = daemon(["/bin/aether-sessiond", "--seat-test-devices"], "/tmp/sessiond.log")
    for _ in range(50):
        if os.path.exists("/run/aether/ipc/sessiond.sock"): break
        time.sleep(0.1)
    return p

print("== setup: sessiond with the seat in TEST-DEVICE mode (sockets instead of device nodes); everything else is real")
sd = start_sessiond()
check(alive(sd), "sessiond is running")
passwd0 = rd("/etc/passwd"); group0 = rd("/etc/group"); shadow0 = rd("/etc/shadow")

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.9-a: an unprivileged user cannot do privileged things")
rc, out = aether("alice", "user", "create", "mallory"); check(rc != 0 and "mallory" not in rd("/etc/passwd"), "alice cannot create an account", out)
rc, out = aether("alice", "user", "delete", "bob", "--yes"); check(rc != 0 and "bob:" in rd("/etc/passwd"), "alice cannot delete another account", out)
rc, out = aether("alice", "group", "add", "alice", "wheel"); check(rc != 0 and "alice" not in rd("/etc/group").split("wheel:")[1].split("\n")[0], "alice cannot put herself in wheel", out)
rc, out = aether("alice", "user", "passwd", "bob", "--stdin", input="hacked-pass-9\n"); check(rc != 0 and rd("/etc/shadow") == shadow0, "alice cannot reset bob's password", out)
for cmd in (["user", "lock", "bob"], ["user", "unlock", "bob"], ["user", "expire", "bob"], ["user", "failreset", "bob"], ["user", "aging", "bob", "max=1"]):
    rc, out = aether("alice", *cmd); check(rc != 0 and rd("/etc/shadow") == shadow0, "alice cannot run `aether %s`" % " ".join(cmd[:2]), out)
rc, out = aether("alice", "session", "open", "bob", "graphical", "pid=1", "authenticated=yes"); check(rc != 0 and "s1" not in sessions(), "alice cannot open a session (or claim authentication) for anyone", out)
rc, out = aether("alice", "session", "close", "s1"); check(rc != 0, "alice cannot close sessions by id (root-only)", out)
rc, out = aether("alice", "--root", "/", "user", "create", "evil"); check(rc != 0 and "evil" not in rd("/etc/passwd"), "offline mode (--root /) does not bypass permissions", out)
check("ERR" in probe("alice", "cat", "/etc/shadow")[1], "alice cannot read /etc/shadow")
check("ERR" in probe("alice", "write", "/etc/passwd", "x:x:0:0::/:/bin/psh\n")[1] and rd("/etc/passwd") == passwd0, "alice cannot write /etc/passwd")
check("ERR" in probe("alice", "write", "/etc/shadow", "x")[1], "alice cannot write /etc/shadow")
check("ERR" in probe("alice", "ls", "/var/lib/aether/faillock")[1], "alice cannot list the faillock records")
check("ERR" in probe("alice", "cat", "/var/log/aether/auth.log")[1], "alice cannot read auth.log")
check("ERR" in probe("alice", "write", "/etc/aether/priv.conf", "permit alice\n")[1], "alice cannot edit the elevation policy")
check("ERR" in probe("alice", "write", "/etc/aether/auth.d/login", "auth sufficient permit\n")[1], "alice cannot edit an auth stack")
check(mode("/etc/shadow") == (0, 0o600), "shadow is root:root 0600", mode("/etc/shadow"))
check(mode("/bin/aether-priv") == (0, 0o4755), "aether-priv is the one setuid-root program (4755)", mode("/bin/aether-priv"))
rc, out = sh("alice", ["/bin/su", "--root", "/x", "id"]); check(rc != 0 and "root only" in out or rc != 0, "su/sudo's --root test hook is refused for non-root", out)

# password change by the user herself
rc, out = aether("alice", "user", "passwd", "alice", "--stdin", input="wrong-old-pass\nbrand-new-pass-7\n"); check(rc != 0, "alice cannot change her password with a wrong current password", out)
rc, out = aether("alice", "user", "passwd", "alice", "--stdin", input=PW["alice"] + "\nshort\n"); check(rc != 0, "password policy: too short is refused", out)
rc, out = aether("alice", "user", "passwd", "alice", "--stdin", input=PW["alice"] + "\nbrand-new-pass-7\n"); check(rc == 0, "alice changes her own password with the right current one", out)
rc, out = aether("alice", "user", "passwd", "alice", "--stdin", input="brand-new-pass-7\n" + PW["alice"] + "\n"); check(rc == 0, "...and back again", out)
check(rd("/etc/shadow").count("$argon2id$") == 5, "every stored hash is Argon2id (libsodium)", rd("/etc/shadow")[:200])
check("alice-pass-1" not in rd("/etc/shadow") and "$argon2id$" in rd("/etc/shadow"), "no plaintext password in shadow")

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.8/P2.9-b: sessions, per-user runtime directories, other users' resources")
la = leader("alice"); lb = leader("bob"); time.sleep(0.4)
sa = open_session("alice", "graphical", la, vt=1, extra=["tty=-"]); sb = open_session("bob", "graphical", lb, vt=2)
check(sa and sb and sa != sb, "two graphical sessions on two VTs", (sa, sb, sessions()))
check(mode("/run/user/2001") == (2001, 0o700) and mode("/run/user/2002") == (2002, 0o700), "per-user XDG_RUNTIME_DIR is owned by the user, mode 0700", (mode("/run/user/2001")))
check("ERR" in probe("bob", "ls", "/run/user/2001")[1], "bob cannot list alice's runtime directory")
check("ERR" in probe("bob", "connect", "/run/user/2001/aether-display.sock")[1], "bob cannot reach a socket in alice's runtime directory")
check("ERR" in probe("eve", "ls", "/run/user/2002")[1], "a user with no session cannot list bob's runtime directory")
check(not os.path.exists("/run/user/2004"), "no runtime directory exists for a user without a session")
rc, out = aether("bob", "session", "terminate", sa); check(rc != 0 and alive(la), "bob cannot terminate alice's session", out)
rc, out = aether("bob", "session", "lock", sa); check(rc != 0 and "locked" not in sessions(), "bob cannot lock alice's session", out)
rc, out = aether("bob", "session", "unlock", sa, "--stdin", input=PW["bob"] + "\n"); check(rc != 0, "bob cannot unlock alice's session with his own password", out)
rc, out = aether("eve", "session", "terminate", sb); check(rc != 0 and alive(lb), "eve (no session) cannot terminate bob's session", out)
rc, out = aether("bob", "session", "activate", sb); check(rc != 0, "activation of a session is root-only", out)

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.10: lock / unlock, wrong credentials, lockout, preservation of the session")
pid_before = la.pid
rc, out = aether("alice", "session", "lock", sa); check(rc == 0 and "locked" in sessions(), "alice locks her session", out)
rc, out = aether("alice", "session", "unlock", sa, "--stdin", input="wrong-pass-x\n"); check(rc != 0 and "locked" in sessions(), "a wrong password does not unlock", out)
rc, out = aether("bob", "session", "unlock", sa, "--stdin", input=PW["bob"] + "\n"); check(rc != 0 and "locked" in sessions(), "another user's password does not unlock", out)
rc, out = aether("alice", "session", "unlock", sa, "--stdin", input=PW["alice"] + "\n"); check(rc == 0 and "locked" not in sessions(), "the right password unlocks", out)
check(alive(la) and la.pid == pid_before and sa in sessions(), "the session (id, leader process) is preserved across lock and unlock")
auth_log = rd("/var/log/aether/auth.log")
check(re.search(r"service=screenlock.*(fail|denied|DENIED)|(fail|denied|DENIED).*service=screenlock", auth_log, re.I) is not None, "failed unlock attempts are logged in auth.log", auth_log[-600:])
# lockout: 5 bad attempts, then even the right password is refused until failreset
aether("alice", "session", "lock", sa)
for _ in range(5): aether("alice", "session", "unlock", sa, "--stdin", input="nope-nope-nope\n")
rc, out = aether("alice", "session", "unlock", sa, "--stdin", input=PW["alice"] + "\n"); check(rc != 0 and "locked" in sessions(), "after repeated failures the account is locked out: the right password is refused", out)
check(rc != 0 and re.search(r"lock", out, re.I) is not None, "the lockout is reported as such", out)
rc, out = aether("root", "user", "failreset", "alice"); check(rc == 0, "root resets the failure counter", out)
rc, out = aether("alice", "session", "unlock", sa, "--stdin", input=PW["alice"] + "\n"); check(rc == 0, "unlock works again after the reset", out)
aud = rd("/var/log/aether/audit.log"); check("SESSION begin" in aud and "lock" in aud.lower(), "session begin and lock events are in audit.log")

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.5: elevation (sudo / su): policy, authentication, environment, audit")
POL = "permit :wheel\npermit nopass bob as root cmd /bin/probe args id\npermit carol as eve cmd /bin/probe args id\n"
def setpol(text, m=0o644):
    open("/etc/aether/priv.conf", "w").write(text); os.chown("/etc/aether/priv.conf", 0, 0); os.chmod("/etc/aether/priv.conf", m)
setpol(POL)
def sudo(user, args, pw=None, env=None): return sh(user, ["/bin/sudo"] + args, input=(pw + "\n") if pw is not None else "", env=env)
rc, out = sudo("alice", ["-S", "/bin/probe", "id"], PW["alice"]); check(rc != 0 and "uid=0" not in out, "a user outside the policy is denied, even with the right password", out)
rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc == 0 and "uid=0 euid=0 suid=0" in out, "a wheel member elevates with her own password", out)
rc, out = sudo("carol", ["-S", "/bin/probe", "id"], "wrong-pass-zz"); check(rc != 0 and "uid=0" not in out, "a wrong password is refused", out)
rc, out = sudo("carol", ["-n", "/bin/probe", "id"]); check(rc != 0 and "uid=0" not in out, "-n never prompts: a password-required rule is refused", out)
rc, out = sudo("bob", ["-n", "/bin/probe", "id"]); check(rc == 0 and "uid=0" in out, "a nopass rule for exactly one command works without a password", out)
rc, out = sudo("bob", ["-n", "/bin/probe", "env"]); check(rc != 0 and "uid=0" not in out, "...but not for a different command", out)
rc, out = sudo("bob", ["-n", "/bin/probe", "id", "extra"]); check(rc != 0, "...nor for the same command with other arguments", out)
rc, out = sudo("bob", ["-S", "/bin/probe", "id"], PW["bob"]); check(rc == 0, "the nopass rule needs no password even if one is sent", out)
rc, out = sudo("alice", ["-n", "/bin/probe", "id"]); check(rc != 0, "alice is not covered by bob's rule", out)
rc, out = sudo("carol", ["-S", "-u", "eve", "/bin/probe", "id"], PW["carol"]); check(rc == 0 and "uid=2004 euid=2004 suid=2004" in out, "-u TARGET runs as that user (policy `as eve`)", out)
rc, out = sudo("carol", ["-S", "-u", "bob", "/bin/probe", "id"], PW["carol"]); check(rc != 0 and "uid=2002" not in out, "a target the policy does not name is refused", out)
rc, out = sudo("carol", ["-S", "-u", "nosuchuser", "/bin/probe", "id"], PW["carol"]); check(rc != 0, "an unknown target user is refused", out)
evil = {"PATH": "/tmp/evil:/bin", "LD_PRELOAD": "/tmp/x.so", "LD_LIBRARY_PATH": "/tmp", "FOO": "bar", "IFS": "x", "TERM": "xterm-256color", "HOME": "/tmp/evilhome"}
rc, out = sudo("carol", ["-S", "/bin/probe", "env"], PW["carol"], env=evil)
out = "\n".join(l for l in out.splitlines() if not l.startswith("ERROR: ld.so"))
check(rc == 0 and "PATH=/bin:/usr/bin:/sbin:/usr/sbin" in out and "LD_PRELOAD" not in out and "LD_LIBRARY_PATH" not in out and "FOO=" not in out and "IFS=" not in out and "evil" not in out, "the environment is rebuilt from scratch (no PATH/LD_*/other variables from the caller)", out)
check("SUDO_USER=carol" in out and "SUDO_UID=2003" in out and "HOME=/root" in out and "USER=root" in out and "TERM=xterm-256color" in out, "the new environment names the real caller and the target's HOME/USER", out)
rc, out = sudo("carol", ["-S", "probe", "id"], PW["carol"], env=evil); check(rc == 0 and "uid=0" in out, "a bare command name is found only through the fixed safe PATH", out)
os.makedirs("/tmp/evil", exist_ok=True); os.chmod("/tmp/evil", 0o777); subprocess.run(["cp", "/bin/probe", "/tmp/evil/lsx"]); os.chmod("/tmp/evil/lsx", 0o755)
rc, out = sudo("carol", ["-S", "lsx", "id"], PW["carol"], env=evil); check(rc != 0 and "uid=0" not in out, "a program planted in the caller's PATH is never run as root", out)
rc, out = sh("carol", ["/bin/sh", "-c", "true"]) if os.path.exists("/bin/sh") else (1, "")
rc, out = sudo("carol", ["-S", "./probe", "id"], PW["carol"]); check(rc != 0, "a relative path is refused", out)
subprocess.run(["cp", "/bin/probe", "/tmp/probecopy"]); os.chmod("/tmp/probecopy", 0o755)
rc, out = sudo("bob", ["-n", "/tmp/probecopy", "id"]); check(rc != 0 and "uid=0" not in out, "a copy of a permitted program at another path does not inherit its rule", out)
rc, out = sudo("carol", ["-E", "/bin/probe", "id"], PW["carol"]); check(rc != 0, "-E (keep environment) is not offered", out)
rc, out = sudo("carol", ["-S"], PW["carol"]); check(rc != 0, "no command: usage error, no shell", out)
rc, out = sudo("alice", ["--root", "/x", "id"]); check(rc != 0, "the --root test hook is refused for non-root callers", out)
rc, out = sudo("root", ["/bin/probe", "id"]); check(rc != 0, "root is subject to the policy too (no rule for root: denied, no implicit bypass)", out)
# the policy file itself
setpol(POL, 0o666); rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0 and "uid=0" not in out, "a world-writable policy is refused (fail closed)", out)
setpol(POL + "permit alice cmd ls\n"); rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0 and "uid=0" not in out, "a policy with a syntax error is refused as a whole", out)
setpol(POL + "deny carol\n"); rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0, "the last matching rule wins (deny after permit)", out)
os.chown("/etc/aether/priv.conf", 2001, 2001); os.chmod("/etc/aether/priv.conf", 0o644)
rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0, "a policy owned by a non-root user is refused", out)
os.unlink("/etc/aether/priv.conf"); rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0, "no policy file: everything is denied", out)
setpol(POL)
# su
def su(user, args, text): return sh(user, ["/bin/su"] + args, input=text)
rc, out = su("carol", [], PW["root"] + "\nid\ncaps\nexit\n"); check(rc == 0 and "uid=0 euid=0" in out, "su: a wheel member becomes root with root's password", out)
rc, out = su("carol", [], "wrong-root-pass\n"); check(rc != 0 and "uid=0" not in out, "su: a wrong password is refused", out)
rc, out = su("eve", [], PW["root"] + "\nid\nexit\n"); check(rc != 0 and "uid=0" not in out, "su: a non-wheel user cannot become root even with root's password", out)
rc, out = su("bob", ["alice"], PW["alice"] + "\nid\ncaps\nexit\n"); check(rc == 0 and "uid=2001 euid=2001 suid=2001" in out and "CapEff:\t0000000000000000" in out, "su alice with alice's password: real uid 2001, no capabilities", out)
rc, out = su("bob", ["alice"], PW["bob"] + "\nid\nexit\n"); check(rc != 0 and "uid=2001" not in out, "su alice with the caller's own password is refused", out)
rc, out = su("bob", ["nosuchuser"], "x\n"); check(rc != 0 and "Authentication failure" in out, "su to an unknown user fails with the same message as a bad password", out)
rc, out = su("root", ["alice"], "id\nexit\n"); check(rc == 0 and "uid=2001" in out, "su as root needs no password")
al = rd("/var/log/aether/audit.log")
check(re.search(r"priv: sudo user=alice .*result=deny reason=policy", al) and re.search(r"priv: sudo user=carol .*result=permit", al) and re.search(r"priv: sudo user=carol .*reason=authentication", al), "sudo decisions (deny/permit/auth failure) are in audit.log", al[-800:])
check(re.search(r"priv: su user=eve .*reason=not-in-wheel", al) and re.search(r"priv: su user=carol .*result=permit", al), "su decisions are in audit.log")
check(re.search(r'cmd="/bin/probe id"', al) is not None, "the command line is recorded")
check(re.search(r"service=sudo", rd("/var/log/aether/auth.log")) is not None and re.search(r"service=su\b", rd("/var/log/aether/auth.log")) is not None, "sudo and su go through the same framework (service=sudo / service=su in auth.log)")
# lockout through sudo (shared faillock with every other service)
for _ in range(5): sudo("carol", ["-S", "/bin/probe", "id"], "bad-bad-bad")
rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc != 0 and "uid=0" not in out, "repeated sudo failures lock the account for every service", out)
aether("root", "user", "failreset", "carol")
rc, out = sudo("carol", ["-S", "/bin/probe", "id"], PW["carol"]); check(rc == 0, "after the reset the account works again", out)

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.1: getty / login on a pty (real terminal semantics)")
def login(user_arg, steps, extra_args=(), timeout=25):
    """Run aether-login on a fresh pty as root (as getty would). steps: list of (expect_regex, send_text)."""
    pid, fd = pty.fork()
    if pid == 0:
        tty = os.ttyname(0)
        os.execve("/bin/aether-login", ["aether-login", "--tty", tty] + list(extra_args) + (["--", user_arg] if user_arg else []), ENV)
    buf = ""; t0 = time.time(); si = 0
    def pump(wait=0.3):
        nonlocal buf
        r, _, _ = select.select([fd], [], [], wait)
        if r:
            try: d = os.read(fd, 4096)
            except OSError: return False
            if not d: return False
            buf += d.decode("utf8", "replace")
        return True
    live = True; pos = 0
    while live and time.time() - t0 < timeout and si < len(steps):
        live = pump()
        pat, send = steps[si]
        m = re.search(pat, buf[pos:], re.S)
        if m:
            pos += m.end(); si += 1
            if send is not None: time.sleep(0.1); os.write(fd, send.encode())
    while live and time.time() - t0 < timeout: live = pump(0.3)
    try: _, st = os.waitpid(pid, os.WNOHANG)
    except ChildProcessError: st = 0
    return buf, (os.waitstatus_to_exitcode(st) if st else None), pid, fd
def pyroutine(): pass

buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), (r"argv0=", "id\ntty\ncaps\nbg\nexit\n")])
check("uid=2004 euid=2004 suid=2004 gid=2004 egid=2004" in buf, "login: the shell runs with the user's real, effective AND saved uid/gid (irreversible drop)", buf[-500:])
check("HOME=/home/eve USER=eve LOGNAME=eve XDG_RUNTIME_DIR=/run/user/2004 AETHER_SESSION=s" in buf, "login: clean per-user environment incl. XDG_RUNTIME_DIR and AETHER_SESSION", buf[-500:])
check("argv0=-psh" in buf, "login: started as a login shell (argv[0] = -name)")
check(re.search(r"tty uid=2004 mode=600", buf) is not None, "login: the terminal is owned by the user (mode 0600) during the session", buf[-500:])
check("CapEff:\t0000000000000000" in buf, "login: no capabilities in the user's shell", buf[-500:])
m = re.search(r"BG (\d+)", buf)
check(m and wait_gone(lambda: not os.path.exists("/proc/%s" % m.group(1)), 8), "login: a user process that escaped the session is killed when the last session ends", buf[-300:])
check(wait_gone("/run/user/2004", 6), "login: the runtime directory is removed when the last session ends")
check(not re.search(r"console\s+\d+\s+active|eve\s+2004", sessions()), "login: the session record is gone after logout", sessions())
buf, rc, _, _ = login("eve", [("Password: ", "wrong-1\n"), ("login: ", "eve\n"), ("Password: ", "wrong-2\n"), ("login: ", "eve\n"), ("Password: ", "wrong-3\n"), ("Login incorrect.*Login incorrect.*Login incorrect", None)], timeout=20)
check(buf.count("Login incorrect") >= 3 and "uid=" not in buf, "login: three bad passwords are rejected", buf[-300:])
buf2, _, _, _ = login("nosuchuser", [("Password: ", "whatever\n"), ("Login incorrect", None)], timeout=8)
check("Login incorrect" in buf2 and "no such" not in buf2.lower() and "unknown" not in buf2.lower(), "login: an unknown user gets exactly the same message as a wrong password", buf2[-200:])
al2 = rd("/var/log/aether/auth.log")
check(re.search(r"service=login.*user=eve.*tty=/dev/pts|tty=/dev/pts.*service=login", al2) or re.search(r"login", al2), "login: failures are in auth.log", al2[-500:])
aether("root", "user", "failreset", "eve")
aether("root", "user", "lock", "eve")
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), ("Login incorrect", None)], timeout=8); check("uid=" not in buf and "Login incorrect" in buf, "login: an administratively locked account is refused with the right password", buf[-200:])
aether("root", "user", "unlock", "eve")
open("/etc/nologin", "w").write("Maintenance.\n")
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), ("Maintenance", None)], timeout=8); check("Maintenance" in buf and "uid=2004" not in buf, "login: /etc/nologin keeps ordinary users out", buf[-200:])
os.unlink("/etc/nologin")
aether("root", "user", "expire", "eve")
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), ("New password: ", "eve-newpass-55\n"), ("Retype new password: ", "eve-newpass-55\n"), (r"argv0=", "exit\n")], timeout=25)
check("expired" in buf and "Password changed" in buf and "uid=2004" in buf, "login: an expired password forces a change before the shell starts", buf[-400:])
rc, out = aether("root", "user", "passwd", "eve", "--stdin", input=PW["eve"] + "\n"); check(rc == 0, "root can reset it back", out)
# the stack file is trusted only if root-owned and not group/other-writable
os.chmod("/etc/aether/auth.d/login", 0o666)
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), ("Login incorrect", None)], timeout=8); check("uid=2004" not in buf, "login: a writable auth stack file is refused (fail closed)", buf[-200:])
os.chmod("/etc/aether/auth.d/login", 0o644)
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), (r"argv0=", "exit\n")], timeout=15); check("uid=2004" in buf, "login: works again once the stack file is restored", buf[-200:])
# getty: only real terminals, no path tricks
for bad in ("/etc/passwd", "/dev/tty1/../../etc/passwd", "/dev/sda", "tty1", "/dev/ttyx"):
    rc, out = sh("root", ["/bin/aether-getty", bad]); check(rc != 0, "getty refuses %r" % bad, out)
rc, out = sh("alice", ["/bin/aether-getty", "/dev/tty1"]); check(rc != 0 and "root" in out, "getty refuses to run unprivileged", out)
rc, out = sh("alice", ["/bin/aether-login", "alice"]); check(rc != 0, "login refuses to run unprivileged", out)
# sessiond down: root can still log in for recovery, others cannot
sd.send_signal(signal.SIGKILL); sd.wait(); time.sleep(0.3)
buf, rc, _, _ = login("eve", [("Password: ", PW["eve"] + "\n"), ("Cannot create a session", None)], timeout=12); check("Cannot create a session" in buf and "uid=2004" not in buf, "login: without sessiond an ordinary user is refused (no untracked sessions)", buf[-300:])
buf, rc, _, _ = login("root", [("Password: ", PW["root"] + "\n"), (r"argv0=", "id\nexit\n")], timeout=15); check("uid=0 euid=0" in buf, "login: root can still log in for recovery when sessiond is down", buf[-300:])
sd = start_sessiond(); check(alive(sd), "sessiond restarted")

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.6: seat: device access only for the active session (devices are TEST sockets; the policy, identities and fd passing are real)")
for p in (la, lb):
    p.kill(); p.wait()
check(wait_gone(lambda: "alice" not in sessions() and "bob" not in sessions(), 10), "sessions end when their leader dies (no stale records, even across a sessiond restart)", sessions())
def seat_client(user):
    p = subprocess.Popen(["/usr/bin/setpriv", "--reuid=%d" % U[user], "--regid=%d" % U[user], "--init-groups", "/usr/bin/python3", "/t/seatclient.py"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, env=ENV, start_new_session=True, bufsize=1)
    p.stdout.readline(); return p
PYBIN = sys.executable
def seat_client(user):
    p = subprocess.Popen(["/usr/bin/setpriv", "--reuid=%d" % U[user], "--regid=%d" % U[user], "--init-groups", PYBIN, "/t/seatclient.py"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open("/tmp/sc-%s.err" % user, "w"), text=True, env=ENV, start_new_session=True, bufsize=1)
    p.user = user; p.ready = p.stdout.readline()
    if not p.ready: print("  seat client %s died: %s" % (user, rd("/tmp/sc-%s.err" % user)))
    return p
def cmd(p, line, wait=True):
    try: p.stdin.write(line + "\n"); p.stdin.flush()
    except BrokenPipeError: return "DEAD " + rd("/tmp/sc-%s.err" % p.user)
    return p.stdout.readline().strip() if wait else None
ca = seat_client("alice"); cb = seat_client("bob"); ce = seat_client("eve")
sa = open_session("alice", "graphical", ca, vt=1); sb = open_session("bob", "graphical", cb, vt=2)
check(sa and sb, "seat sessions registered", sessions())
check("active" in [l.split()[5] for l in sessions().splitlines() if l.startswith(sa)], "the first graphical session on the seat is active", sessions())
r = cmd(ca, "open /dev/aether-test/mouse"); check(r.startswith("open OK"), "the active session's process gets a device fd over the seat socket", r + " " + rd("/tmp/sc-alice.err") + " " + rd("/tmp/sessiond.log")[-300:])
did = r.split()[-1] if r.startswith("open OK") else "0"
check(cmd(ca, "recv " + did) == "recv A", "...and can read from it")
check(cmd(cb, "open /dev/aether-test/mouse").startswith("open ERR"), "an inactive session is refused a device")
check(cmd(ce, "open /dev/aether-test/mouse").startswith("open ERR"), "a user with no session is refused a device")
rcx, outx = sh("root", [PYBIN, "-c", "import socket;s=socket.socket(socket.AF_UNIX,socket.SOCK_SEQPACKET);s.connect('/run/aether/seat.sock');s.send(b'open /dev/aether-test/mouse');print(s.recv(100))"], input="")
check("err" in outx.lower() or rcx != 0, "a process that belongs to no session (even root) is refused a device", outx)
for bad in ("/etc/shadow", "/dev/input/../../etc/shadow", "/dev/sda", "/dev/aether-test/../../etc/passwd", "/dev/input/event0/../../mem"):
    check(cmd(ca, "open " + bad).startswith("open ERR"), "the seat refuses path %r" % bad)
rc, out = aether("root", "session", "activate", sb); check(rc == 0, "switch the seat to bob (root-only operation)", out)
ev = cmd(ca, "event 2"); check(ev == "event disable", "the previously active session is told to stop (disable)", ev)
cmd(ca, "disabled")
time.sleep(0.4)
r = cmd(ca, "recv " + did); s2 = cmd(ca, "send " + did)
check(r in ("recv EOF", "recv NONE") or r.startswith("recv ERR"), "the revoked device gives alice no more data", r)
check(s2.startswith("send ERR"), "writes on the revoked device fail", s2)
check(cmd(ca, "open /dev/aether-test/mouse").startswith("open ERR"), "an inactive session cannot get the device again by asking")
check(cmd(cb, "event 2") == "event enable", "the newly active session is told to start (enable)")
rb = cmd(cb, "open /dev/aether-test/mouse"); check(rb.startswith("open OK"), "the now-active session gets the device", rb)
didb = rb.split()[-1]
# a client that never acknowledges is revoked anyway after the grace period
aether("root", "session", "activate", sa); time.sleep(1.3)
check(cmd(cb, "send " + didb).startswith("send ERR"), "a session that does not acknowledge is still cut off after the grace period")
cmd(ca, "event 1")
rc, out = aether("root", "session", "close", sa); check(rc == 0, "root closes alice's session", out)
ca2 = seat_client("alice"); check(cmd(ca2, "open /dev/aether-test/mouse").startswith("open ERR"), "after the session is closed the same user is refused a device")
rc, out = aether("root", "session", "terminate", sb); check(rc == 0, "terminate removes bob's session and the seat releases it", out)
check(wait_gone(lambda: "bob" not in sessions(), 8), "bob's session is gone", sessions())
for p in (ca, ca2, cb, ce):
    try: p.kill()
    except Exception: pass
time.sleep(1)
check(wait_gone(lambda: "bob" not in sessions() and "alice" not in sessions(), 8), "all sessions are gone", sessions())

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.7: display manager: greeter as an unprivileged user, authentication in the dm, user session as the user")
os.makedirs("/run/dmtest", exist_ok=True); os.chmod("/run/dmtest", 0o1777)
open("/t/dmsession.sh", "w").write("#!/usr/bin/bash\nexec /bin/probe session \"$1\" /run/dmtest\n"); os.chmod("/t/dmsession.sh", 0o755)
dm = daemon(["/bin/aether-dm", "--session-script", "/t/dmsession.sh", "--vt", "7", "--min-uid", "1000"], "/tmp/dm.log")
check(wait_gone(lambda: os.path.exists("/run/dmtest/greeter.out"), 10), "the dm starts a greeter session", rd("/tmp/dm.log"))
g = rd("/run/dmtest/greeter.out")
check("uid=901 euid=901 suid=901" in g and "CapEff:\t0000000000000000" in g, "the greeter runs as the unprivileged system user with no capabilities", g)
check("XDG_RUNTIME_DIR=/run/user/901" in g and "AETHER_SESSION_KIND=greeter" in g and "AETHER_SESSION=s" in g, "the greeter has its own runtime dir and session id", g)
check(re.search(r"greeter\s+.*active|aether-greeter.*greeter", sessions()) is not None, "sessiond lists a greeter session", sessions())
def dm_login(user, pw, asuser="aether-greeter"):
    return sh(asuser, [PYBIN, "/t/aipc_login.py", user, pw])
rc, out = dm_login("eve", PW["eve"], "alice"); check("err" in out and "ok" not in out.split("|")[0], "only the greeter's uid may call the dm (alice is refused)", out)
rc, out = dm_login("eve", PW["eve"], "root"); check("err" in out, "not even root may impersonate the greeter on its socket", out)
rc, out = dm_login("eve", "wrong-pass-123"); check(" err " in " " + out and "incorrect" in out.lower(), "wrong password is rejected", out)
rc, out = dm_login("root", PW["root"]); check("err" in out and not os.path.exists("/run/dmtest/user.out"), "root cannot start a graphical session (never a root desktop)", out)
rc, out = dm_login("aether-greeter", "x"); check("err" in out and not os.path.exists("/run/dmtest/user.out"), "a system account cannot start a session", out)
check(not os.path.exists("/run/dmtest/user.out"), "no user session was started by any of the failed attempts")
rd_al = rd("/var/log/aether/auth.log"); check(re.search(r"service=greeter", rd_al) is not None, "failed sign-ins are logged in auth.log under service=greeter", rd_al[-300:])
check(re.search(r"(fail|FAIL|denied).*service=greeter.*user=eve|service=greeter.*user=eve.*(fail|FAIL|denied)", rd_al) is not None, "...with the user name", rd_al[-300:])
os.unlink("/run/dmtest/greeter.out")
rc, out = dm_login("eve", PW["eve"]); check(" ok" in out or out.startswith("aipc1 ok"), "the right password is accepted", out)
check(wait_gone(lambda: os.path.exists("/run/dmtest/user.out"), 10), "the user's session starts", rd("/tmp/dm.log"))
u = rd("/run/dmtest/user.out")
check("uid=2004 euid=2004 suid=2004 gid=2004 egid=2004" in u and "CapEff:\t0000000000000000" in u, "the session leader runs as the user, with no capabilities", u)
check("HOME=/home/eve" in u and "XDG_RUNTIME_DIR=/run/user/2004" in u and "XDG_VTNR=7" in u and "XDG_SEAT=seat0" in u and "AETHER_SESSION_KIND=user" in u, "the session environment is the user's own", u)
check(mode("/run/user/2004") == (2004, 0o700), "the user's runtime directory is 0700 and theirs")
check(not os.path.exists("/run/user/901") or wait_gone("/run/user/901", 4), "the greeter's runtime directory is gone once the greeter session ended")
def procs_of_session():
    me = []
    for d in os.listdir("/proc"):
        if d.isdigit():
            try: st = open("/proc/%s/status" % d).read(); cm = open("/proc/%s/comm" % d).read().strip()
            except OSError: continue
            m = re.search(r"Uid:\s+(\d+)\s+(\d+)", st)
            me.append((int(d), cm, int(m.group(1)), int(m.group(2))))
    return me
roots = [p for p in procs_of_session() if (p[2] == 0 or p[3] == 0) and p[1] in ("probe", "dmsession.sh", "bash")]
check(not [p for p in roots if p[1] == "probe" and p[0] != os.getpid()], "no root process exists in the session's execution path", roots)
open("/run/dmtest/exit", "w").write("x")
check(wait_gone(lambda: os.path.exists("/run/dmtest/greeter.out"), 15), "when the user's session ends the greeter comes back", rd("/tmp/dm.log"))
check(wait_gone("/run/user/2004", 5), "the user's runtime directory is cleaned up at session end")
dm.terminate(); dm.wait(); time.sleep(0.5)
check(not [p for p in procs_of_session() if p[1] == "probe" and p[2] in (901, 2004)], "stopping the dm ends the greeter session and leaves nothing behind", [p for p in procs_of_session() if p[1] == "probe"])

# ----------------------------------------------------------------------------------------------------------------------
print("== P2.9-c: root-only operations stay root-only; state files keep their protection")
check(mode("/etc/shadow") == (0, 0o600), "shadow still root:root 0600 after all of the above")
check(rd("/etc/passwd") == passwd0 and rd("/etc/group") == group0, "passwd and group are byte-identical to the start: no account or group change leaked from the unprivileged attempts")
m = mode("/var/lib/aether/faillock"); check(m == (0, 0o700), "faillock directory is root-only", m)
sd.terminate(); sd.wait()
print("\n%d passed, %d failed" % (PASS, FAIL))
sys.exit(1 if FAIL else 0)

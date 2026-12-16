# A seat client driven over stdin/stdout lines, run as a real user inside the isolation test. It speaks the documented seat
# protocol (docs/seat.md): "open PATH" -> "ok ID" + fd (SCM_RIGHTS) | "err MSG"; asynchronous "enable"/"disable".
import socket, sys, os, select, time
s = None
def conn():
    # connect lazily: the seat identifies the peer when it connects, so the session must exist by then
    global s
    if s is None:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
        s.connect(os.environ.get("AETHER_SEAT", "/run/aether/seat.sock"))
        g = s.recv(512).decode()          # handshake: "ok enabled" | "ok disabled" | "err ..."
        if g.startswith("err"): say("open ERR " + g); sys.exit(0)
devs = {}
def say(x): sys.stdout.write(x + "\n"); sys.stdout.flush()
say("ready uid=%d pid=%d" % (os.getuid(), os.getpid()))
for line in sys.stdin:
    c = line.split()
    if not c: continue
    if c[0] in ("open", "event", "disabled"): conn()
    if c[0] == "open":
        s.send(("open " + c[1]).encode())
        while True:
            msg, fds, _, _ = socket.recv_fds(s, 512, 4)
            m = msg.decode()
            if m in ("enable", "disable"): say("event " + m); continue
            break
        if m.startswith("ok") and fds:
            did = m.split()[1]; devs[did] = fds[0]; say("open OK %s" % did)
        else:
            say("open ERR " + m)
    elif c[0] == "recv":
        fd = devs[c[1]]
        r, _, _ = select.select([fd], [], [], 0.3)
        if not r: say("recv NONE"); continue
        try:
            d = os.read(fd, 16); say("recv " + ("EOF" if not d else d.decode()))
        except OSError as e: say("recv ERR %s" % e.strerror)
    elif c[0] == "send":
        try: os.write(devs[c[1]], b"x"); say("send OK")
        except OSError as e: say("send ERR %s" % e.strerror)
    elif c[0] == "event":
        r, _, _ = select.select([s], [], [], float(c[1]) if len(c) > 1 else 2.0)
        if not r: say("event NONE"); continue
        msg = s.recv(512).decode(); say("event " + msg)
    elif c[0] == "disabled":
        s.send(b"disabled"); say("disabled sent")
    elif c[0] == "quit":
        break

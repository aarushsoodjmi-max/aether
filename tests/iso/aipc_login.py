# Minimal aipc client for the greeter socket: argv = USER PASSWORD; prints the reply on one line.
import socket, sys
def esc(x): return "".join(c if (c.isalnum() and c.isascii()) or c in "-_." else "%%%02X" % ord(c) for c in x)
s = socket.socket(socket.AF_UNIX); s.settimeout(20)
s.connect("/run/aether/dm/greeter.sock")
s.sendall(("aipc1 login %s %s\n" % (esc(sys.argv[1]), esc(sys.argv[2]))).encode())
d = b""
while True:
    x = s.recv(4096)
    if not x: break
    d += x
print(d.decode().replace("\n", " | "))

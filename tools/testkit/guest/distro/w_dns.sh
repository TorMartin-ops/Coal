# Workload: host names through the distribution's glibc. A stub DNS server on 127.0.0.1:53 (this script's own, UDP and TCP) answers
# getent, python's getaddrinfo, urllib and git, so no network is needed. The script needs its own /etc/resolv.conf and
# port 53: the expected output (w_dns.expected) was made on Linux with
#   unshare -mn sh -c 'ip link set lo up; mount --bind RESOLV /etc/resolv.conf; bash w_dns.sh DIR'   (RESOLV holds "nameserver 127.0.0.1")
export PATH=/usr/bin:/bin LC_ALL=C TZ=UTC PYTHONHASHSEED=0 PYTHONDONTWRITEBYTECODE=1 GIT_CONFIG_NOSYSTEM=1
W=${1:-/tmp/w}
mkdir -p "$W" && cd "$W" || exit 1
export HOME=$W
exec 2>&1 </dev/null
[ "$(cat /etc/resolv.conf)" = "nameserver 127.0.0.1" ] || echo "nameserver 127.0.0.1" > /etc/resolv.conf
cat > stub.py <<'PYEOF'
import os, socket, struct, threading

A = {"a.test": ["127.0.0.1"], "two.test": ["127.0.0.5", "127.0.0.6"], "big.test": ["127.0.1.%d" % i for i in range(1, 60)]}
PTR = {"9.0.0.127.in-addr.arpa": "nine.test"}

def name(n):
    return b"".join(bytes([len(p)]) + p.encode() for p in n.split(".")) + b"\0"

def answer(q, udp):
    i, labels = 12, []
    while q[i]:
        labels.append(q[i + 1:i + 1 + q[i]].decode())
        i += q[i] + 1
    host, (kind,) = ".".join(labels).lower(), struct.unpack(">H", q[i + 1:i + 3])
    question, rr = q[12:i + 5], []
    if kind == 1:
        rr = [struct.pack(">HHHIH", 0xC00C, 1, 1, 60, 4) + socket.inet_aton(a) for a in A.get(host, [])]
    elif kind == 12 and host in PTR:
        d = name(PTR[host])
        rr = [struct.pack(">HHHIH", 0xC00C, 12, 1, 60, len(d)) + d]
    flags = 0x8180 | (0 if host in A or host in PTR else 3)
    if udp and len(rr) > 20:                            # too long for a datagram: "ask again over TCP"
        flags, rr = flags | 0x0200, []
    return q[:2] + struct.pack(">HHHHH", flags, 1, len(rr), 0, 0) + question + b"".join(rr)

def udp():
    while True:
        q, peer = u.recvfrom(2048)
        u.sendto(answer(q, True), peer)

def tcp():
    while True:
        c, _ = t.accept()
        f = c.makefile("rb")
        while len(head := f.read(2)) == 2:              # A and AAAA come on one connection
            r = answer(f.read(struct.unpack(">H", head)[0]), False)
            c.sendall(struct.pack(">H", len(r)) + r)
        f.close()
        c.close()

def web():
    while True:
        c, _ = h.accept()
        req = b""
        while b"\r\n\r\n" not in req:
            req += c.recv(4096)
        host = [l for l in req.decode().split("\r\n") if l.lower().startswith("host:")][0]
        body = ("hello " + host.split(" ", 1)[1]).encode()
        c.sendall(b"HTTP/1.0 200 OK\r\nContent-Length: %d\r\n\r\n" % len(body) + body)
        c.close()

def pkt(s):
    return b"%04x" % (len(s) + 4) + s

def git():
    while True:
        c, _ = g.accept()
        c.recv(4096)
        sha = b"1234567890" * 4
        c.sendall(pkt(sha + b" HEAD\0agent=stub\n") + pkt(sha + b" refs/heads/main\n") + b"0000")
        while c.recv(4096):
            pass
        c.close()

u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
u.bind(("127.0.0.1", 53))
t, h, g = (socket.socket() for _ in range(3))
for s, port in ((t, 53), (h, 8080), (g, 9418)):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    s.bind(("127.0.0.1", port))
    s.listen(8)
for f in (tcp, web, git):
    threading.Thread(target=f, daemon=True).start()
open("ready.tmp", "w").close()
os.rename("ready.tmp", "ready")
udp()
PYEOF
cat > client.py <<'PYEOF'
import socket, urllib.request

def ask(label, f):
    try:
        print(label, f())
    except OSError as e:
        print(label, type(e).__name__, e.args[0] if isinstance(e, socket.gaierror) else e)

def addrs(host, family):
    return sorted({(r[0].name, r[4][0]) for r in socket.getaddrinfo(host, 443, family, socket.SOCK_STREAM)})

ask("inet a.test", lambda: addrs("a.test", socket.AF_INET))
ask("unspec a.test", lambda: addrs("a.test", socket.AF_UNSPEC))
ask("unspec two.test", lambda: addrs("two.test", socket.AF_UNSPEC))
ask("unspec nx.test", lambda: addrs("nx.test", socket.AF_UNSPEC))
ask("over tcp", lambda: len(addrs("big.test", socket.AF_UNSPEC)))
ask("reverse", lambda: socket.gethostbyaddr("127.0.0.9")[0])
ask("http", lambda: urllib.request.urlopen("http://a.test:8080/x", timeout=20).read())
PYEOF
rm -f ready
python3.12 stub.py > stub.log 2>&1 &
stub=$!
while [ ! -e ready ] && kill -0 $stub 2>/dev/null; do sleep 0.05; done
cat stub.log
echo "@@BEGIN"
echo "== getent"
getent hosts a.test; echo "rc $?"
getent ahosts two.test | sort; echo "rc $?"
getent ahosts a.test; echo "rc $?"
getent hosts nx.test; echo "rc $?"
echo "== python"
python3.12 client.py
echo "== git"
git ls-remote git://a.test/repo; echo "rc $?"
kill $stub
echo "@@END 15"

#!/usr/bin/env python3
"""What still leaves the machine with Red Team's firewall rules on.

usage: unshare --user --map-root-user --net python3 redteam_net.py APPLY.sh REMOVE.sh
Runs both snippets of the apply script in a network of its own, whose only link is a dummy that
swallows and records everything sent. Exit code 77: this machine can't set that up.
"""
import errno, os, socket, struct, subprocess, sys, time

LINK, V4, V6 = "dummy0", "198.51.100.1", "2001:db8:1::1"
# There is one uid in here, so Tor's rule matches every program; as_user() takes it out again
STUBS = """CITADEL_STATE=/nonexistent; CITADEL_KEEP=/nonexistent; CITADEL_FAILURES=0
citadel_fail() { echo "FAILED: $*"; CITADEL_FAILURES=1; }; citadel_warn() { echo "WARNING: $*"; }
nmcli() { :; }; rfkill() { :; }; id() { echo 0; }; citadel_tor_listening() { :; }
"""
failed = 0


def run(cmd, check=True):
    r = subprocess.run(cmd, shell=True, capture_output=True, text=True)
    if check and r.returncode:
        raise RuntimeError(f"{cmd}: {r.stderr.strip()}")
    return r.stdout


def snippet(path):
    r = subprocess.run(["bash", "-c", STUBS + open(path).read() + "\nexit $CITADEL_FAILURES"], capture_output=True, text=True)
    check(f"{os.path.basename(path)} runs without errors", (r.returncode, r.stderr, "WARNING" in r.stdout), (0, "", False))
    if r.returncode or r.stderr:
        print(r.stdout, r.stderr)


def check(what, got, want):
    global failed
    failed += got != want
    print(f"{'ok  ' if got == want else 'FAIL'}  {what}" + ("" if got == want else f"\n      got  {got}\n      want {want}"))


def listener(kind, port):
    s = socket.socket(socket.AF_INET, kind)
    s.bind(("127.0.0.1", port))
    if kind == socket.SOCK_STREAM:
        s.listen(16)
    s.setblocking(False)
    return s


def left(sniffer):
    """Names of the probes seen on the link"""
    seen = set()
    while True:
        try:
            p = sniffer.recv(2048)[14:]
        except BlockingIOError:
            return seen
        if p[0] >> 4 == 4:
            proto, at, v = p[9], (p[0] & 15) * 4, "4"
        else:
            proto, at, v = p[6], 40, "6"
        if proto in (6, 17):
            seen.add(f"{'tcp' if proto == 6 else 'udp'}{v}:{struct.unpack('!H', p[at + 2:at + 4])[0]}")


def probe(sniffer, tor_tcp, tor_dns):
    """Send one of everything; what left by the link, what reached Tor, how IPv6 TCP failed"""
    left(sniffer)
    socks, refused = [], None
    for family, host in ((socket.AF_INET, V4), (socket.AF_INET6, V6)):
        for port in (53, 123, 443):
            s = socket.socket(family, socket.SOCK_DGRAM)
            s.connect((host, port))
            try:
                s.send(b"x")
            except OSError:
                pass
            socks.append(s)
        s = socket.socket(family, socket.SOCK_STREAM)
        s.settimeout(0.2)
        try:
            s.connect((host, 443))
        except OSError as e:
            refused = e.errno == errno.ECONNREFUSED
        socks.append(s)
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.bind(("", 68))
    s.sendto(b"x", (V4, 67))
    socks.append(s)
    time.sleep(0.1)
    reached = set()
    for name, t in (("tcp", tor_tcp), ("dns", tor_dns)):
        try:
            while True:
                t.accept()[0].close() if name == "tcp" else t.recv(64)
                reached.add(name)
        except BlockingIOError:
            pass
    for s in socks:
        s.close()
    return left(sniffer), reached, refused


def as_user():
    run("iptables -t nat -D OUTPUT -m owner --uid-owner 0 -j RETURN")
    for ipt in ("iptables", "ip6tables"):
        run(f"{ipt} -D CITADEL_TOR -m owner --uid-owner 0 -j RETURN", check=False)


def rules():
    return [run(f"{ipt} -t {t} -S OUTPUT") for ipt in ("iptables", "ip6tables") for t in ("filter", "nat")]


try:
    run(f"ip link set lo up; ip link add {LINK} type dummy && ip link set {LINK} up")
    run(f"ip addr add 192.0.2.2/24 dev {LINK} && ip route add default dev {LINK}")
    run(f"ip -6 addr add 2001:db8::2/64 dev {LINK} nodad && ip -6 route add default dev {LINK}")
    run("iptables -A OUTPUT -j ACCEPT && ip6tables -A OUTPUT -j ACCEPT")  # as ufw's rules do
    sniffer = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
    sniffer.bind((LINK, 0))
    sniffer.setblocking(False)
except (RuntimeError, OSError) as e:
    print("skip:", e)
    sys.exit(77)

tor = listener(socket.SOCK_STREAM, 9040), listener(socket.SOCK_DGRAM, 5353)
EVERYTHING = {"tcp4:443", "udp4:53", "udp4:123", "udp4:443", "udp4:67", "tcp6:443", "udp6:53", "udp6:123", "udp6:443"}
before = rules()
check("without Red Team everything goes out directly", probe(sniffer, *tor)[:2], (EVERYTHING, set()))

for again in (False, True):
    if again:  # something put its own rule first since then
        run("iptables -I OUTPUT 1 -j ACCEPT && ip6tables -I OUTPUT 1 -j ACCEPT")
    snippet(sys.argv[1])
    check("Tor itself is not blocked", probe(sniffer, *tor)[:2], (EVERYTHING, set()))
    as_user()
    out, reached, refused = probe(sniffer, *tor)
    check("only DHCP leaves outside Tor" + (" after applying again" if again else ""), out, {"udp4:67"})
    check("TCP and DNS reach Tor", reached, {"tcp", "dns"})
    check("IPv6 is refused at once, not left hanging", refused, True)

run("iptables -D OUTPUT -j ACCEPT && ip6tables -D OUTPUT -j ACCEPT")
snippet(sys.argv[2])
check("leaving Red Team removes every rule", rules(), before)
check("and the blocking chain", "CITADEL" in run("iptables -S; ip6tables -S"), False)
check("everything goes out directly again", probe(sniffer, *tor)[:2], (EVERYTHING, set()))
print(f"{failed} failed")
sys.exit(1 if failed else 0)

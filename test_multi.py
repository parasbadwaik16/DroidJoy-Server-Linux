#!/usr/bin/env python3
"""Simulate many DroidJoy phones at once (you only need one PC).

By default every fake phone uses its own source address. ``--shared-ip`` instead
simulates multiple phones behind one hotspot/NAT, which exposes session collisions.

Two modes:

  1) Self-check (no hardware, no uinput needed)
       ./test_multi.py --verify --phones 8
     Starts a private droidjoyd in dry-run mode, connects N phones that each stream unique stick
     values + a unique button, disconnects phone 1 and connects a new one, and checks that every
     virtual pad only ever received its own phone's input.  Exit code 0 = pass.

  2) Live load against a real running server (creates real virtual gamepads)
       ./test_multi.py --live --phones 6 --seconds 30
     Look at them with `jstest --event /dev/input/js0 ...`, `evtest`, or a browser gamepad tester:
     every pad's left stick draws a circle (different phase per pad) and buttons cycle.
"""
import argparse, math, os, re, socket, struct, subprocess, sys, threading, time

BTN_CODES = [304, 305, 307, 308, 310, 311, 314, 315, 317, 318]   # app buttons 1..10


def frame(cmd, a=0, b=0):
    return struct.pack(">c i i 4x", cmd.encode(), a, b)


def conv(v):                                   # same as droidjoyd conv_axis()
    v = min(max(v, 0), 32767)
    return (v * 65535) // 32767 - 32768


def ip_of(k):
    n = k + 2
    return "127.%d.%d.%d" % ((n >> 16) & 255, (n >> 8) & 255, n & 255)


class Phone:
    def __init__(self, k, host, port, shared_ip=False, trace=False):
        self.k, self.host, self.port, self.ip = k, host, port, "127.0.0.1" if shared_ip else ip_of(k)
        self.trace = trace
        self.trace_udp_count = 0
        self.tcp = socket.socket()
        self.tcp.bind((self.ip, 0))
        self.tcp.connect((host, port))
        self.tcp.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        self.udp = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.udp.bind((self.ip, 0))
        if self.trace:
            print("SIM phone=%d tcp_local=%s:%d udp_local=%s:%d server=%s:%d" %
                  (k + 1, *self.tcp.getsockname(), *self.udp.getsockname(), host, port), flush=True)

    def press(self, n):
        data = frame("b", n)
        if self.trace: print("SIM TX phone=%d TCP %s" % (self.k + 1, data.hex(" ")), flush=True)
        self.tcp.sendall(data)
    def release(self, n):
        data = frame("f", n)
        if self.trace: print("SIM TX phone=%d TCP %s" % (self.k + 1, data.hex(" ")), flush=True)
        self.tcp.sendall(data)
    def stick(self, x, y, right=False):
        data = frame("r" if right else "l", x, y)
        if self.trace and self.trace_udp_count < 3:
            print("SIM TX phone=%d UDP %s" % (self.k + 1, data.hex(" ")), flush=True)
        elif self.trace and self.trace_udp_count == 3:
            print("SIM TX phone=%d UDP trace suppressed after 3 sample packets" % (self.k + 1), flush=True)
        self.trace_udp_count += 1
        self.udp.sendto(data, (self.host, self.port))

    def close(self, polite=True):
        try:
            if polite:
                self.tcp.sendall(frame("d"))
            self.tcp.close()
            self.udp.close()
        except OSError:
            pass


def stream(phones, bases, seconds, rate, cycle=40):
    """Round-robin: every tick each phone sends one stick packet (X varies each packet)."""
    period = 1.0 / rate
    t0 = time.perf_counter()
    i = 0
    sent = {p.k: 0 for p in phones}
    while time.perf_counter() - t0 < seconds:
        for p in phones:
            b = bases[p.k]
            p.stick(b + (i % cycle), b + 7)
            sent[p.k] += 1
        i += 1
        nxt = t0 + i * period
        d = nxt - time.perf_counter()
        if d > 0:
            time.sleep(d)
    return sent


def live(args):
    phones = []
    for k in range(args.phones):
        phones.append(Phone(k, args.host, args.port))
        time.sleep(0.1)
    print("%d phones connected; Ctrl-C to stop" % len(phones))
    t0 = time.time()
    try:
        while time.time() - t0 < args.seconds:
            t = time.time() - t0
            for p in phones:
                a = t * 2 * math.pi * 0.5 + p.k * 0.9
                x = int(16383 + 16000 * math.cos(a)); y = int(16383 + 16000 * math.sin(a))
                p.stick(x, y)
                if int(t * 2) != int((t - 1.0 / args.rate) * 2):
                    n = (int(t * 2) + p.k) % 10 + 1
                    p.press(n); time.sleep(0.0005); p.release(n)
            time.sleep(1.0 / args.rate)
    except KeyboardInterrupt:
        pass
    for p in phones:
        p.close()


class Server:
    def __init__(self, exe, port, bport, maxpads, trace=False):
        self.lines = []
        cmd = [exe, "-d", "-v", "-T", "-n", str(maxpads), "-p", str(port), "-b", str(bport)]
        if trace: cmd.append("-x")
        self.proc = subprocess.Popen(cmd,
                                     stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
        self.trace = trace
        self.t = threading.Thread(target=self._rd, daemon=True)
        self.t.start()

    def _rd(self):
        for ln in self.proc.stdout:
            self.lines.append(ln.rstrip("\n"))
            if self.trace: print("SERVER " + ln.rstrip("\n"), flush=True)

    def mark(self):
        time.sleep(0.4)
        return len(self.lines)

    def stop(self):
        self.proc.terminate()
        try:
            self.proc.wait(3)
        except subprocess.TimeoutExpired:
            self.proc.kill()


def collect(lines):
    """-> {pad: {'x': [...], 'y': [...], 'btn': [(code,val)], 'raw': n}}"""
    d = {}
    for ln in lines:
        m = re.match(r"pad (\d+) ev type=(\d+) code=(\d+) value=(-?\d+)", ln)
        if not m:
            continue
        pad, t, c, v = int(m[1]), int(m[2]), int(m[3]), int(m[4])
        e = d.setdefault(pad, {"x": [], "y": [], "btn": []})
        if t == 3 and c == 0: e["x"].append(v)
        elif t == 3 and c == 1: e["y"].append(v)
        elif t == 1: e["btn"].append((c, v))
    return d


def verify(args):
    exe = args.server
    if not os.path.exists(exe):
        print("build the server first: make   (expected %s)" % exe); return 2
    N = args.phones
    assert N <= 500, "max 500 phones in --verify"
    spacing = max(60, min(400, 32000 // (N + 1)))
    bases = {k: 100 + k * spacing for k in range(N + 1)}      # phone N = replacement phone
    ok = True

    def check(cond, msg):
        nonlocal ok
        print(("  PASS  " if cond else "  FAIL  ") + msg)
        ok = ok and cond

    srv = Server(exe, args.port, args.port + 1, max(N + 4, 8), args.trace)
    time.sleep(0.5)
    phones = []
    print("phase 1: connect %d phones, all stream at the same time (%d Hz each, %.1f s)" % (N, args.rate, args.seconds))
    m0 = srv.mark()
    for k in range(N):
        p = Phone(k, "127.0.0.1", args.port, args.shared_ip, args.trace)
        phones.append(p)
        time.sleep(0.03)
        p.press(k % 10 + 1)
    sent = stream(phones, bases, args.seconds, args.rate)
    for p in phones:
        p.release(p.k % 10 + 1)
    m1 = srv.mark()
    d = collect(srv.lines[m0:m1])
    check(len(d) == N, "%d virtual pads received input (got %d)" % (N, len(d)))
    if args.shared_ip:
        connects = [l for l in srv.lines[m0:m1] if "connected (wifi)" in l]
        check(len(connects) == N, "%d TCP controllers sharing one IP were accepted separately" % N)
        check(len(d) == N, "each shared-IP UDP source port was learned and routed to its own pad")
    for k in range(N):
        e = d.get(k + 1)
        if not e:
            check(False, "pad %d got no input" % (k + 1)); continue
        lo, hi = conv(bases[k]), conv(bases[k] + 39)
        foreign = [v for v in e["x"] if not (lo <= v <= hi)]
        btn_ok = (BTN_CODES[k % 10], 1) in e["btn"] and (BTN_CODES[k % 10], 0) in e["btn"]
        other_btn = [c for c, v in e["btn"] if c != BTN_CODES[k % 10]]
        # first packet equals initial state 0 -> may not emit when value equals; allow off by few
        full = len(e["x"]) >= sent[k] - 2
        if foreign or not btn_ok or other_btn or not full:
            check(False, "pad %d: foreign_x=%d button_ok=%s foreign_buttons=%d events=%d/%d" %
                  (k + 1, len(foreign), btn_ok, len(other_btn), len(e["x"]), sent[k]))
    if ok:
        check(True, "every pad got exactly its own phone's %d stick packets and its own button" % sent[0])

    print("phase 2: phone 1 disconnects, others keep streaming, a new phone joins")
    m2 = srv.mark()
    phones[0].close()
    time.sleep(0.2)
    rest = phones[1:]
    newp = Phone(N, "127.0.0.1", args.port, args.shared_ip, args.trace)
    time.sleep(0.1)
    allp = rest + [newp]
    stream(allp, bases, max(0.5, args.seconds / 2), args.rate)
    m3 = srv.mark()
    seg = srv.lines[m2:m3]
    check(any(re.search(r"pad 1: .* disconnected", l) for l in seg), "pad 1 reported disconnected")
    check(any(re.search(r"pad \d+: 127\.\d+\.\d+\.\d+ connected", l) for l in seg),
          "new phone connected without replacing existing sessions")
    d2 = collect(seg)
    bad = []
    for k in range(1, N):
        e = d2.get(k + 1)
        lo, hi = conv(bases[k]), conv(bases[k] + 39)
        if not (bool(e) and all(lo <= v <= hi for v in e["x"]) and len(e["x"]) > 5):
            bad.append(k + 1)
    check(not bad, "all %d other pads unaffected by the churn%s" % (N - 1, (" (bad: %s)" % bad[:10]) if bad else ""))
    e = d2.get(1)
    lo, hi = conv(bases[N]), conv(bases[N] + 39)
    check(bool(e) and all(lo <= v <= hi for v in e["x"]) and len(e["x"]) > 5,
          "pad 1 now carries only the new phone's input")

    for p in allp:
        p.close()
    time.sleep(0.2)
    srv.stop()
    print("RESULT:", "PASS" if ok else "FAIL")
    return 0 if ok else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--verify", action="store_true", help="self-check against a private dry-run server")
    ap.add_argument("--live", action="store_true", help="drive an already running server")
    ap.add_argument("--phones", type=int, default=4)
    ap.add_argument("--shared-ip", action="store_true", help="simulate phones behind one hotspot/NAT")
    ap.add_argument("--trace", action="store_true", help="print simulator endpoints and each transmitted frame")
    ap.add_argument("--rate", type=int, default=100, help="stick packets per second per phone")
    ap.add_argument("--seconds", type=float, default=2.0)
    ap.add_argument("--host", default="127.0.0.1")
    ap.add_argument("--port", type=int, default=None)
    ap.add_argument("--server", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "droidjoyd"))
    a = ap.parse_args()
    if a.verify:
        a.port = a.port or 15268
        sys.exit(verify(a))
    if a.live:
        a.port = a.port or 4268
        live(a); return
    ap.print_help()


if __name__ == "__main__":
    main()

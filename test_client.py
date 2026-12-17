#!/usr/bin/env python3
"""Simulated DroidJoy phone: discovery -> TCP connect -> buttons/POV -> UDP sticks.

Usage: test_client.py [host] [--port 4268] [--bport 4269] [--reply-port N] [--bench N]
"""
import argparse, socket, struct, time

def frame(cmd, a=0, b=0):
    return struct.pack(">c i i 4x", cmd.encode(), a, b)   # 1 + 4 + 4 + 4 = 13 bytes

ap = argparse.ArgumentParser()
ap.add_argument("host", nargs="?", default="127.0.0.1")
ap.add_argument("--port", type=int, default=4268)
ap.add_argument("--bport", type=int, default=4269)
ap.add_argument("--reply-port", type=int, default=0, help="where to listen for the discovery answer")
ap.add_argument("--bench", type=int, default=0, help="send N stick packets and report send rate")
a = ap.parse_args()
assert len(frame("b", 1)) == 13

# 1) discovery: broadcast-style probe "27", server answers with 256 zero bytes
rp = a.reply_port or a.port
ls = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
ls.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
ls.bind(("0.0.0.0", rp)); ls.settimeout(2)
ps = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
ps.sendto(b"27", (a.host, a.bport))
data, src = ls.recvfrom(1024)
print(f"discovery answer: {len(data)} bytes from {src[0]}")

# 2) TCP: buttons
t = socket.create_connection((a.host, a.port))
t.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
time.sleep(0.1)
print("press A(1), LT(11)"); t.sendall(frame("b", 1) + frame("b", 11)); time.sleep(0.05)
print("release A, LT");      t.sendall(frame("f", 1) + frame("f", 11)); time.sleep(0.05)
print("POV N (0), SE (5), neutral")
t.sendall(frame("p", 0)); time.sleep(0.05)
t.sendall(frame("p", 5)); time.sleep(0.05)
t.sendall(frame("o"));    time.sleep(0.05)
print("split frame test (7 + 6 bytes)")
f = frame("b", 4); t.sendall(f[:7]); time.sleep(0.05); t.sendall(f[7:]); time.sleep(0.05)
t.sendall(frame("f", 4)); time.sleep(0.05)

# 3) UDP: sticks (0..32767, centre 16383)
u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
print("left stick full right/up, right stick centre, then reset")
u.sendto(frame("l", 32767, 0), (a.host, a.port)); time.sleep(0.05)
u.sendto(frame("r", 16383, 16383), (a.host, a.port)); time.sleep(0.05)
u.sendto(frame("g"), (a.host, a.port)); time.sleep(0.05)
u.sendto(frame("h"), (a.host, a.port)); time.sleep(0.05)

if a.bench:
    t0 = time.perf_counter()
    for i in range(a.bench):
        u.sendto(frame("l", i % 32767, (i * 7) % 32767), (a.host, a.port))
    dt = time.perf_counter() - t0
    print(f"sent {a.bench} stick packets in {dt*1000:.1f} ms ({a.bench/dt:.0f}/s)")
    time.sleep(0.3)

print("disconnect"); t.sendall(frame("d")); time.sleep(0.2)

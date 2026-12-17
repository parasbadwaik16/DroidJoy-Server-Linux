#!/usr/bin/env python3
"""Bluetooth self-test without Bluetooth hardware.

Starts a private D-Bus daemon, impersonates BlueZ (org.bluez ProfileManager1) on it and checks that
droidjoyd (a) registers its RFCOMM profile, (b) accepts a "connected phone" socket passed through
D-Bus (the way BlueZ hands over real RFCOMM connections), (c) turns the 13-byte frames on that
socket into gamepad events, (d) handles RequestDisconnection and socket close.

Needs: dbus-daemon (package `dbus`, present on virtually every Linux desktop) and a built droidjoyd.
Usage: ./test_bt.py [--server ./droidjoyd]
"""
import argparse, os, re, socket, struct, subprocess, sys, tempfile, threading, time

UUID = "f481f7fd-ed0c-4ec9-8cb0-0d5ff64ea7df"


class W:
    def __init__(self): self.b = bytearray()
    def al(self, n):
        while len(self.b) % n: self.b.append(0)
    def u8(self, v): self.b.append(v)
    def u32(self, v): self.al(4); self.b += struct.pack("<I", v)
    def s(self, v):
        e = v.encode(); self.u32(len(e)); self.b += e + b"\0"
    def g(self, v):
        e = v.encode(); self.b.append(len(e)); self.b += e + b"\0"


def make_msg(mtype, serial, fields, body=b"", flags=0):
    w = W()
    w.u8(ord("l")); w.u8(mtype); w.u8(flags); w.u8(1)
    w.u32(len(body)); w.u32(serial)
    lp = len(w.b); w.u32(0); st = len(w.b)
    for code, ty, val in fields:
        w.al(8); w.u8(code); w.g(ty)
        if ty in "os": w.s(val)
        elif ty == "g": w.g(val)
        elif ty == "u": w.u32(val)
    w.b[lp:lp + 4] = struct.pack("<I", len(w.b) - st)
    w.al(8)
    return bytes(w.b) + body


def rd_s(m, pos):
    pos = (pos + 3) & ~3
    (l,) = struct.unpack_from("<I", m, pos)
    return m[pos + 4:pos + 4 + l].decode(), pos + 4 + l + 1


def parse(m):
    mtype = m[1]
    (blen,) = struct.unpack_from("<I", m, 4)
    (serial,) = struct.unpack_from("<I", m, 8)
    (flen,) = struct.unpack_from("<I", m, 12)
    pos, end, f = 16, 16 + flen, {}
    while pos < end:
        pos = (pos + 7) & ~7
        if pos >= end: break
        code = m[pos]; sl = m[pos + 1]; ty = chr(m[pos + 2]); pos += 2 + sl + 1
        if ty in "os": f[code], pos = rd_s(m, pos)
        elif ty == "g":
            l = m[pos]; f[code] = m[pos + 1:pos + 1 + l].decode(); pos += l + 2
        elif ty == "u":
            pos = (pos + 3) & ~3; (f[code],) = struct.unpack_from("<I", m, pos); pos += 4
    body_off = (end + 7) & ~7
    return {"type": mtype, "serial": serial, "f": f, "body": m[body_off:body_off + blen], "m": m, "body_off": body_off}


class Bus:
    def __init__(self, path):
        self.s = socket.socket(socket.AF_UNIX)
        self.s.connect(path)
        self.s.sendall(b"\0AUTH EXTERNAL " + str(os.geteuid()).encode().hex().encode() + b"\r\n")
        assert self.rdline().startswith(b"OK")
        self.s.sendall(b"NEGOTIATE_UNIX_FD\r\n")
        assert self.rdline().startswith(b"AGREE_UNIX_FD")
        self.s.sendall(b"BEGIN\r\n")
        self.ser, self.buf = 1, b""

    def rdline(self):
        l = b""
        while not l.endswith(b"\n"): l += self.s.recv(1)
        return l

    def call(self, dest, path, iface, member, sig="", body=b"", fds=None):
        f = [(1, "o", path), (2, "s", iface), (3, "s", member), (6, "s", dest)]
        if sig: f.append((8, "g", sig))
        if fds: f.append((9, "u", len(fds)))
        ser = self.ser; self.ser += 1
        data = make_msg(1, ser, f, body)
        if fds:
            self.s.sendmsg([data], [(socket.SOL_SOCKET, socket.SCM_RIGHTS, struct.pack("i" * len(fds), *fds))])
        else:
            self.s.sendall(data)
        return ser

    def reply(self, dest, reply_serial, mtype=2):
        ser = self.ser; self.ser += 1
        self.s.sendall(make_msg(mtype, ser, [(5, "u", reply_serial), (6, "s", dest)]))

    def next(self, timeout=5):
        self.s.settimeout(timeout)
        while True:
            if len(self.buf) >= 16:
                (bl,) = struct.unpack_from("<I", self.buf, 4); (fl,) = struct.unpack_from("<I", self.buf, 12)
                tot = 16 + ((fl + 7) & ~7) + bl
                if len(self.buf) >= tot:
                    m, self.buf = self.buf[:tot], self.buf[tot:]
                    return parse(m)
            d = self.s.recv(65536)
            if not d: raise EOFError("bus closed")
            self.buf += d

    def wait(self, pred, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            m = self.next(max(0.1, end - time.time()))
            if pred(m): return m
        raise TimeoutError


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--server", default=os.path.join(os.path.dirname(os.path.abspath(__file__)), "droidjoyd"))
    a = ap.parse_args()
    ok = True

    def check(c, msg):
        nonlocal ok
        print(("  PASS  " if c else "  FAIL  ") + msg); ok = ok and c

    tmp = tempfile.mkdtemp()
    sock = tmp + "/sock"
    cfg = tmp + "/bus.conf"
    open(cfg, "w").write("""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig><type>session</type><listen>unix:path=%s</listen><auth>EXTERNAL</auth>
<policy context="default"><allow send_destination="*" eavesdrop="true"/><allow eavesdrop="true"/><allow own="*"/></policy>
</busconfig>""" % sock)
    daemon = subprocess.Popen(["dbus-daemon", "--config-file=" + cfg, "--nofork"])
    for _ in range(50):
        if os.path.exists(sock): break
        time.sleep(0.1)
    srv = subprocess.Popen([a.server, "-d", "-v", "-B", sock, "-n", "8", "-p", "16268", "-b", "16269"],
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, bufsize=1)
    lines = []
    threading.Thread(target=lambda: [lines.append(l.rstrip()) for l in srv.stdout], daemon=True).start()

    def seen(rx, t=3):
        end = time.time() + t
        while time.time() < end:
            if any(re.search(rx, l) for l in lines): return True
            time.sleep(0.05)
        return False

    try:
        print("server starts before BlueZ exists:")
        check(seen(r"bluetooth: BlueZ .* not running"), "server reports bluetoothd not running and keeps waiting")

        print("BlueZ (mock) appears on the bus:")
        bz = Bus(sock)
        bz.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello")
        w = W(); w.s("org.bluez"); w.u32(4)
        bz.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "su", bytes(w.b))
        m = bz.wait(lambda m: m["type"] == 1 and m["f"].get(3) == "RegisterProfile")
        path, p = rd_s(m["body"], 0); uuid, p = rd_s(m["body"], p)
        check(m["f"].get(2) == "org.bluez.ProfileManager1" and m["f"].get(1) == "/org/bluez", "RegisterProfile call on ProfileManager1")
        check(uuid == UUID, "profile UUID is the DroidJoy one (%s)" % uuid)
        check(m["f"].get(8) == "osa{sv}" and b"DroidJoy" in m["body"] and b"server" in m["body"], "options contain Name=DroidJoy, Role=server")
        bz.reply(m["f"][7], m["serial"])
        check(seen(r"bluetooth: profile registered"), "server saw the successful registration")
        server_name, profile_path = m["f"][7], path

        print("a phone connects over Bluetooth (socket handed over via D-Bus fd passing):")
        def new_conn(mac):
            a_, b_ = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
            w = W(); w.s("/org/bluez/hci0/dev_" + mac); w.u32(0)       # o, h (index 0)
            w.u32(0); w.al(8)                                           # empty a{sv}
            ser = bz.call(server_name, profile_path, "org.bluez.Profile1", "NewConnection", "oha{sv}", bytes(w.b), fds=[a_.fileno()])
            a_.close()
            r = bz.wait(lambda m: m["type"] in (2, 3) and m["f"].get(5) == ser)
            return b_, r
        peer, r = new_conn("11_22_33_44_55_66")
        check(r["type"] == 2, "NewConnection answered with a method return")
        check(seen(r"pad 1: bt 11:22:33:44:55:66 connected \(bluetooth\)"), "pad 1 created for 11:22:33:44:55:66")

        def fr(c, x=0, y=0): return struct.pack(">c i i 4x", c.encode(), x, y)
        peer.sendall(fr("b", 1) + fr("b", 11) + fr("l", 32767, 0) + fr("p", 4) + fr("f", 1))
        time.sleep(0.3)
        ev = "\n".join(lines)
        check("pad 1 ev type=1 code=304 value=1" in ev, "button A press arrived over the Bluetooth stream")
        check("pad 1 ev type=3 code=2 value=255" in ev, "left trigger (button 11) arrived")
        check("pad 1 ev type=3 code=0 value=32767" in ev and "pad 1 ev type=3 code=1 value=-32768" in ev, "sticks arrive inline on Bluetooth (no UDP)")
        check("pad 1 ev type=3 code=16 value=1" in ev and "pad 1 ev type=3 code=17 value=-1" in ev, "POV north-east arrived")

        print("second phone, then BlueZ asks to disconnect the first:")
        peer2, r = new_conn("AA_BB_CC_DD_EE_FF")
        check(seen(r"pad 2: bt aa:bb:cc:dd:ee:ff connected"), "second Bluetooth phone got pad 2")
        w = W(); w.s("/org/bluez/hci0/dev_11_22_33_44_55_66")
        ser = bz.call(server_name, profile_path, "org.bluez.Profile1", "RequestDisconnection", "o", bytes(w.b))
        r = bz.wait(lambda m: m["type"] in (2, 3) and m["f"].get(5) == ser)
        check(r["type"] == 2 and seen(r"pad 1: bt 11:22:33:44:55:66 disconnected"), "RequestDisconnection closes pad 1")
        peer.settimeout(1)
        try: eof = peer.recv(1) == b""
        except OSError: eof = False
        check(eof, "server closed the first phone's socket")
        peer2.close()
        check(seen(r"pad 2: bt aa:bb:cc:dd:ee:ff disconnected"), "closing the socket (phone leaves range) frees pad 2")

        print("bluetoothd restarts -> server re-registers:")
        n_before = sum("profile registered" in l for l in lines)
        bz.s.close()
        time.sleep(0.3)
        bz2 = Bus(sock)
        bz2.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "Hello")
        w = W(); w.s("org.bluez"); w.u32(4)
        bz2.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "RequestName", "su", bytes(w.b))
        m = bz2.wait(lambda m: m["type"] == 1 and m["f"].get(3) == "RegisterProfile")
        check(True, "RegisterProfile sent again after org.bluez reappeared")
    except Exception as e:
        import traceback; traceback.print_exc()
        check(False, "exception: %r" % (e,))
    finally:
        srv.terminate(); daemon.terminate()
        try: srv.wait(3); daemon.wait(3)
        except Exception: srv.kill(); daemon.kill()
    print("RESULT:", "PASS" if ok else "FAIL")
    if not ok:
        print("--- server log ---"); print("\n".join(lines[-40:]))
    sys.exit(0 if ok else 1)


if __name__ == "__main__":
    main()

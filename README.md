# droidjoyd - DroidJoy server for Linux

Use the **DroidJoy** Android app (`com.grill.droidjoy` / `_demo`) with a Linux PC. One small daemon
replaces the Windows installer's "DroidJoy Server + vJoy/ScpVBus driver": it speaks the app's network
protocol and creates a **virtual Xbox 360 controller** (VID 045e / PID 028e) through the kernel's
built-in `uinput`. Games, Steam, SDL, Wine/Proton see a normal Xbox pad. No kernel module to build.

## Install
```sh
./install.sh            # builds, installs to /usr/local/bin, udev rule, user service
```
Open the firewall: TCP+UDP **4268**, UDP **4269**. Then in the app: Connect -> Search server.

Manual run (to look at it): `droidjoyd -v`  |  test without a phone/uinput: `droidjoyd -d -v`
and `python3 test_client.py` in another terminal.

## Latency
Design: single thread + epoll, no allocations or locks on the hot path, TCP_NODELAY, UDP for sticks,
one `write()` to uinput per received burst, optional `-r` (SCHED_FIFO + mlockall).
Server-side processing is a few microseconds; `droidjoyd -s` prints it live. The rest is your network:
- Use 5 GHz / Ethernet-backed AP, same subnet, no VPN. This matters more than anything in the daemon.
- Turn off Wi-Fi power saving on the PC: `sudo iw dev wlan0 set power_save off`.
- Prefer Wi-Fi over Bluetooth (Bluetooth is not implemented here; it is also slower).

## Config
`/etc/droidjoy/droidjoy.conf` (ports, max pads, button map). CLI flags override it (`droidjoyd -h`).

## Status / caveats
- Protocol was derived from the server binary and exercised with `test_client.py`; **not yet tested with
  a real phone** (discovery details, exact button numbering of the app's layout). If a button is on the
  wrong control, run `droidjoyd -d -v`, press it, and fix `btn.N=` in the config.
- Bluetooth transport: not implemented (RFCOMM service UUID f481f7fd-ed0c-4ec9-8cb0-0d5ff64ea7df, same
  frames). IPv4 only. Force feedback/rumble: the protocol has none.
- See `PROTOCOL.md`. vJoy and ScpVBus are third-party open-source projects; the original DroidJoy server
  is MIT licensed (github.com/grill2010/DroidJoy_Server).

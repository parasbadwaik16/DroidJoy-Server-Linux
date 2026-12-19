<p align="center"><img src="docs/img/banner.png" alt="droidjoyd - your Android phone as a Linux gamepad" width="100%"></p>

<p align="center">
  <img alt="License: MIT" src="https://img.shields.io/badge/license-MIT-blue">
  <img alt="Platform: Linux" src="https://img.shields.io/badge/platform-Linux-informational">
  <img alt="Language: C, no dependencies" src="https://img.shields.io/badge/C-no%20dependencies-orange">
  <img alt="Transport: Wi-Fi" src="https://img.shields.io/badge/transport-Wi--Fi-8a2be2">
</p>

**droidjoyd** lets you use the [DroidJoy](https://play.google.com/store/search?q=droidjoy&c=apps) Android app as a gamepad on **Linux**.
DroidJoy ships a server for Windows only (built on the vJoy/ScpVBus drivers). This project is an independent,
open-source Linux server: a single small C daemon that speaks the app's protocol over **Wi-Fi** and
turns every phone into a **virtual Xbox 360 controller** using the kernel's built-in `uinput`.
**No kernel module, no extra libraries.**

> **Unofficial.** Not affiliated with or endorsed by the DroidJoy authors. The protocol was worked out by
> reading the Windows server for interoperability. No code or assets from the app or the Windows server are included.

## Features

- **Virtual Xbox 360 pads** (045e:028e): recognised by Steam, SDL games, Wine/Proton and browsers out of the box
- **Many phones at once**: one pad per phone, `max_pads` up to 4096 (the original server stops at 4)
- **Wi-Fi**: automatic LAN discovery, works with the app's normal "search server" flow
- **Bluetooth: experimental, not working on real devices yet** (see [Bluetooth](#bluetooth-experimental)); disabled by default
- **Built for low latency**: single-threaded epoll, `TCP_NODELAY`, one `uinput` write per packet, optional realtime scheduling
- **Full-resolution sticks**: 16-bit axes (the Windows server quantises to 1 %)
- **Remappable buttons** and a live **per-phone rate / jitter / latency meter** (`droidjoyd -s`)
- **Self-tests without hardware**: simulate dozens of phones and a fake BlueZ on your own machine

## How it works

<p align="center"><img src="docs/img/architecture.png" alt="Architecture: phones to droidjoyd to uinput to virtual Xbox 360 pads" width="100%"></p>

Phones find the PC with a UDP broadcast, open a TCP connection for buttons and send analog sticks as UDP
datagrams. (The protocol also defines a Bluetooth/RFCOMM variant, which is still experimental here.) Each message is a fixed 13-byte frame.
Full details: [`PROTOCOL.md`](PROTOCOL.md).

<!--
## Screenshots
Add your own images to docs/img/ and uncomment:
![jstest showing two phones](docs/img/jstest.png)
![droidjoyd -s output](docs/img/stats.png)
-->

## Quick start

**Requirements:** Linux with the `uinput` kernel module (all mainstream distros), `gcc`/`cc` and `make`,
the DroidJoy app on your phone(s). Optional: `python3` (self-tests), `joystick` package (`jstest`).

```sh
git clone https://github.com/parasbadwaik16/DroidJoy-Server-Linux.git
cd DroidJoy-Server-Linux
./install.sh
```

The installer builds the daemon, installs it to `/usr/local/bin`, adds a udev rule so your user may use
`/dev/uinput`, loads the `uinput` module at boot and starts a systemd **user** service.
Remove everything again with `./uninstall.sh`.

1. **Open the firewall** for your LAN: TCP + UDP **4268**, UDP **4269**
   (e.g. `sudo ufw allow from 192.168.0.0/16 to any port 4268` and `... port 4269 proto udp`).
2. Make sure the phone and PC are on the same network, then open the app and search for the server.
3. Check that it works: `sudo apt install joystick && jstest --event /dev/input/js0`, or open a gamepad tester in your
   browser (see [Browser notes](#browser-notes)).

```text
$ systemctl --user status droidjoyd
$ journalctl --user -u droidjoyd -f
pad 1: 192.168.1.23 connected (wifi)
pad 2: 192.168.1.41 connected (wifi)
```

## Usage

### Several phones
Every phone gets its own pad, numbered in connection order (`pad 1`, `pad 2`, ...). A free slot is reused by the next
phone. `kill -USR1 $(pidof droidjoyd)` lists who is connected.
Two phones behind the *same* IP address (hotspot/NAT) look like one phone; the log tells you when that happens.

### Bluetooth (experimental)
**Status: does not work on real devices yet. Use Wi-Fi.** The code is in place and passes an automated test against a
mock BlueZ (`python3 test_bt.py`), but a real phone could not connect, so it is **disabled by default** (`bluetooth=0`).
Help wanted: set `bluetooth=1`, run `droidjoyd -v`, try to connect after pairing, and open a *hardware report* issue with the log.
If the log says *access denied*, add yourself to the `bluetooth` group: `sudo usermod -aG bluetooth $USER` and log in again.

### Configuration
`/etc/droidjoy/droidjoy.conf` (all keys optional, command-line flags override it):

| Key | Default | Meaning |
|---|---|---|
| `port` / `broadcast_port` | `4268` / `4269` | Must match the app |
| `max_pads` | `64` | Maximum phones at once (1 - 4096) |
| `bluetooth` | `0` | `1` enables the experimental Bluetooth support |
| `persistent` | `0` | Pre-create and keep the first N pads (no hot-plug) |
| `name`, `name_suffix` | `Microsoft X-Box 360 pad`, `1` | Device name (`... 1`, `... 2`) |
| `btn.N` | A B X Y LB RB BACK START L3 R3 LT RT NONE NONE | Map app button N to an Xbox control |

Command line: `droidjoyd -h` (`-v` verbose, `-s` live stats, `-d` dry run without uinput, `-r` realtime priority).

### Measuring rate and latency
```sh
systemctl --user stop droidjoyd
droidjoyd -s
```
prints, per phone and every 5 s, the stick packet rate, interval, jitter and the daemon's own processing time
(kernel receive -> written to `uinput`).

## Performance, honestly

- The daemon has **no rate limiter**: every packet becomes one `uinput` report immediately. In simulated runs it passed
  1000 packets/s per phone through unchanged and spent roughly 15 us per packet (dry-run, kernel receive to finished).
- Real end-to-end latency is dominated by the **phone** (touch sampling, app send rate) and the **Wi-Fi link**.
  Use 5 GHz, stay on the same subnet and turn off Wi-Fi power saving (`sudo iw dev wlan0 set power_save off`).
- Spec-sheet figures like 1000-8000 Hz belong to USB/2.4 GHz controllers. A phone touchscreen reports at roughly 60-480 Hz,
  so these numbers are not comparable. Use `droidjoyd -s` to see what *your* phone delivers.

## Browser notes

Browsers only expose a gamepad after you press a button on it, and most online testers (e.g. polling-rate pages) read **one**
controller at a time. In our testing **Firefox** detected the virtual pads while **Brave** did not; Steam and SDL games are
unaffected. WebHID-based tools cannot see these pads (they are `uinput` devices, not raw HID).

## Troubleshooting

| Symptom | Try |
|---|---|
| App does not find the PC | Firewall ports (4268 TCP/UDP, 4269 UDP); same subnet; guest/AP-isolation Wi-Fi blocks broadcasts |
| `cannot open /dev/uinput` | Log out/in once, or `sudo setfacl -m u:$USER:rw /dev/uinput`; `sudo modprobe uinput` |
| A button is on the wrong control | Run `droidjoyd -d -v`, press it, edit `btn.N=` in the config |
| Second phone replaces the first | Same IP address (NAT/hotspot). See the log line "connected again" |
| Bluetooth does not connect | Known: Bluetooth is experimental and not working yet. Use Wi-Fi |
| Pad missing in a game | Start the game after the phone connected, or set `persistent=N` |

## Testing

No phone or Bluetooth adapter needed:

```sh
make check                                   # runs the two suites below
python3 test_multi.py --verify --phones 8    # simulated phones, checks routing + connect/disconnect churn
python3 test_bt.py                           # Bluetooth path vs. a private D-Bus daemon with a mock BlueZ
python3 test_multi.py --live --phones 6      # drive a REAL running server: extra virtual pads you can watch in jstest
```

## Project layout

| File | Purpose |
|---|---|
| `droidjoyd.c` | The whole daemon (sockets, sessions, uinput, experimental D-Bus client for BlueZ) |
| `PROTOCOL.md` | Wire protocol, byte by byte |
| `droidjoy.conf` | Default configuration |
| `install.sh` / `uninstall.sh` | Install and remove binary, udev rule, module-load file, user service |
| `99-droidjoy-uinput.rules`, `droidjoyd.service` | udev rule and systemd user unit |
| `test_multi.py`, `test_bt.py`, `test_client.py` | Simulators and self-tests |
| `CONTRIBUTING.md` | How to build, test and contribute |

## Contributing

Bug reports, hardware reports (distro, phone model, Wi-Fi band) and pull requests are welcome.
Read [`CONTRIBUTING.md`](CONTRIBUTING.md) first. Good first areas: getting Bluetooth working on real hardware, packaging (AUR, `.deb`, Flatpak-friendly docs), IPv6,
a tray/status UI, an authentication option, more real-device test reports.

## Roadmap

- [ ] **Bluetooth that works on real phones** (code exists, needs debugging with real hardware)
- [ ] Packages: AUR, `.deb`, `.rpm`
- [ ] IPv6 and mDNS discovery
- [ ] Optional access control (allow-list by address / pairing PIN)
- [ ] Gyro/accelerometer axes if the app protocol exposes them
- [ ] An open-source Android client able to send at the touchscreen's full sampling rate

## Credits and legal

- DroidJoy is by Florian Grill. The original Windows server is open source ([github.com/grill2010/DroidJoy_Server](https://github.com/grill2010/DroidJoy_Server));
  check its license for details. This project is a separate implementation and shares no code with it.
- vJoy and ScpVBus, used by the Windows server, are third-party projects and are **not** used or included here.
- Android and Xbox are trademarks of their respective owners; used only to describe compatibility.
- **Security note:** like the original server, droidjoyd has no authentication. Anyone who can reach the ports can
  send gamepad input to your PC, so only run it on networks you trust or firewall the ports to your LAN.

## License

[MIT](LICENSE)

# droidjoyd - DroidJoy server for Linux  (v2)

Use the **DroidJoy** Android app with a Linux PC. One small daemon replaces the Windows installer's
"DroidJoy Server + vJoy/ScpVBus driver": it speaks the app's protocol over **Wi-Fi and Bluetooth** and
creates one **virtual Xbox 360 controller per phone** (VID 045e / PID 028e) through the kernel's built-in
`uinput`. Games, Steam, SDL, Wine/Proton see normal Xbox pads. No kernel module to build.

## Install
```sh
./install.sh            # builds, installs to /usr/local/bin, udev rule, user service
./uninstall.sh          # removes installed daemon/service; keeps /etc/droidjoy/droidjoy.conf
```
Open the firewall: TCP+UDP **4268**, UDP **4269**. In the app: Connect -> Search server (Wi-Fi) or pick
Bluetooth after pairing the phone with the PC.

## Many phones
`max_pads` in `/etc/droidjoy/droidjoy.conf` (default 64, up to 4096). Pads are numbered in connection
order; a freed slot is reused by the next phone. The same phone reconnecting replaces its old session.
Limits you may hit: ~16 `js*` joystick nodes (browsers, legacy apps; evdev/SDL/Steam see all) and
the open-file limit (the daemon raises it itself).

## Testing without 4 phones (no hardware needed)
```sh
make check                                  # runs both self-tests below
python3 test_multi.py --verify --phones 8   # N simulated phones (own source IP each) in a dry-run server;
                                            # checks every pad gets only its own sticks+button, and that
                                            # disconnecting/reconnecting one phone leaves the others alone
python3 test_bt.py                          # Bluetooth path against a private D-Bus + mock BlueZ
python3 test_multi.py --live --phones 6     # drive a REAL running server: 6 virtual pads whose sticks
                                            # draw circles and buttons cycle (use jstest/evtest/browser);
                                            # works alongside your real phones
droidjoyd -d -v                             # dry run: print events instead of using uinput
kill -USR1 $(pidof droidjoyd)               # list connected phones (pad number, address, wifi/bluetooth)
```

## Polling rate and latency
`droidjoyd -s` prints, every 5 s and per phone: **stick packets per second, interval, jitter and
the server's own latency** (kernel receive time -> written to uinput). This is the number to trust:
- Browser gamepad testers sample once per display frame, so they cannot show more than your monitor's
  refresh rate (60 Hz is typical) and their jitter figure is the display's, not your network's.
- The server has no rate limiter; each UDP packet becomes one uinput report immediately (tested at
  1000 packets/s per phone: 1000.0 Hz in, 1000.0 Hz out). What you get is what the **phone sends**
  (touchscreen sampling and the app's send loop) plus the Wi-Fi/Bluetooth link.
- Wi-Fi tips: 5 GHz, same subnet, no VPN, `sudo iw dev wlan0 set power_save off`. Bluetooth (classic RFCOMM)
  is slower and jitterier than Wi-Fi; use it when there is no Wi-Fi.
- `-r` adds SCHED_FIFO + mlockall for the lowest jitter (needs realtime rights for your user).
- The 8000 Hz figures in controller reviews are USB/2.4 GHz microcontroller report rates of dedicated
  pads. A phone touchscreen reports at roughly 60-480 Hz depending on the model, so no phone-based
  controller can reach them regardless of server software.

## Config
`/etc/droidjoy/droidjoy.conf` (ports, max pads, Bluetooth, button map, names). CLI flags override it
(`droidjoyd -h`).

## Bluetooth notes
- Uses BlueZ's Profile API over D-Bus (no extra libraries): UUID f481f7fd-ed0c-4ec9-8cb0-0d5ff64ea7df,
  name "DroidJoy". Pair the phone with the PC first. Needs `bluetoothd` running.
- If the log says "access denied": `sudo usermod -aG bluetooth $USER`, log out and in.
- Tested here against a real D-Bus daemon with a mock BlueZ (`test_bt.py`), not with a real phone/adapter.

## Status / caveats
- Protocol derived from the server binary and exercised with simulators; not yet verified on a real
  phone for this release. If a button is on the wrong control, fix `btn.N=` in the config.
- IPv4 only. No rumble (the protocol has none). For phones sharing an IP, Wi-Fi stick streams are
  assigned to TCP sessions in connection order as each UDP source port first appears. Keep each
  controller connected and streaming sticks while joining the next one so the server can learn them.
- See `PROTOCOL.md`. vJoy and ScpVBus are third-party open-source projects; the original DroidJoy server
  is MIT licensed (github.com/grill2010/DroidJoy_Server).

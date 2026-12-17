#!/bin/sh
# Installs droidjoyd + uinput access + user service.  Run as your normal user; uses sudo.
set -eu
cd "$(dirname "$0")"

command -v cc >/dev/null 2>&1 || { echo "Need a C compiler (e.g. sudo apt install build-essential)"; exit 1; }
[ -f /usr/include/linux/uinput.h ] || { echo "Need kernel headers (linux-libc-dev)"; exit 1; }

make
sudo make install
sudo install -d /etc/droidjoy
[ -f /etc/droidjoy/droidjoy.conf ] || sudo install -m644 droidjoy.conf /etc/droidjoy/droidjoy.conf
sudo install -m644 99-droidjoy-uinput.rules /etc/udev/rules.d/99-droidjoy-uinput.rules
echo uinput | sudo tee /etc/modules-load.d/droidjoy.conf >/dev/null
sudo modprobe uinput
sudo udevadm control --reload-rules
sudo udevadm trigger /dev/uinput 2>/dev/null || true
sudo install -Dm644 droidjoyd.service /etc/systemd/user/droidjoyd.service
systemctl --user daemon-reload
systemctl --user enable droidjoyd.service
# --now does not restart a service that's already active. Restart explicitly so
# an updated binary installed above is actually loaded into the running daemon.
systemctl --user restart droidjoyd.service

cat <<MSG

Installed. Check:   systemctl --user status droidjoyd
Recent logs:        journalctl --user -u droidjoyd -n 50 --no-pager
Open the firewall:  tcp+udp 4268 and udp 4269 (e.g. sudo ufw allow 4268 && sudo ufw allow 4269/udp)
If the service cannot open /dev/uinput, log out and in once (uaccess ACL) or run:
  sudo setfacl -m u:$USER:rw /dev/uinput
Test the pad:       sudo apt install joystick && jstest /dev/input/js0
Several phones:     python3 test_multi.py --live --phones 6     (simulated phones, real virtual pads)
Bluetooth:          pair the phone with this PC first (Settings -> Bluetooth), then connect from the app.
                    If the log says "access denied", run: sudo usermod -aG bluetooth $USER   (then log out/in)
Live phone rates:   systemctl --user stop droidjoyd; droidjoyd -s     (prints Hz / jitter / latency per phone)
MSG

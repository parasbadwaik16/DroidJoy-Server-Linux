#!/bin/sh
# Removes DroidJoy server components installed by install.sh. Run as your normal user.
set -eu

systemctl --user disable --now droidjoyd.service 2>/dev/null || true
rm -f "$HOME/.config/systemd/user/default.target.wants/droidjoyd.service"
sudo rm -f /etc/systemd/user/droidjoyd.service
systemctl --user daemon-reload

sudo rm -f /usr/local/bin/droidjoyd
sudo rm -f /etc/udev/rules.d/99-droidjoy-uinput.rules
sudo rm -f /etc/modules-load.d/droidjoy.conf
sudo udevadm control --reload-rules

cat <<'MSG'
Uninstalled the DroidJoy daemon, user service, uinput udev rule, and module-load setting.
The existing /etc/droidjoy/droidjoy.conf was kept so your settings remain available if you reinstall.
The uinput kernel module was left loaded; it may be used by other applications.
MSG

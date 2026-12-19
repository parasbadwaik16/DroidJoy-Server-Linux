# Changelog

## 0.2.0 - first public release
- Linux server for the DroidJoy Android app: virtual Xbox 360 pads through `uinput`
- Wi-Fi (discovery + TCP buttons + UDP sticks)
- Bluetooth (RFCOMM via BlueZ D-Bus profile): **experimental, off by default, not yet working on real devices**
- Many phones at once (`max_pads`, up to 4096), distinct device names per pad
- Per-phone stick rate / jitter / latency meter (`-s`), `SIGUSR1` status, dry-run mode
- Remappable buttons, systemd user service, udev rule, installer and uninstaller
- Self-tests: multi-phone simulator, Bluetooth test with mock BlueZ

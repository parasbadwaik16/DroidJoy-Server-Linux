# Contributing to droidjoyd

Thanks for helping! This is a small project; the whole daemon is one C file, so it is easy to get into.

## Build and test
```sh
make                 # builds ./droidjoyd with -Wall -Wextra (must stay warning-free)
make check           # multi-phone simulation + Bluetooth test with a mock BlueZ (no hardware needed)
./droidjoyd -d -v    # dry run: prints the events instead of using /dev/uinput
```
Real-device checks: run the service, connect a phone, `jstest --event /dev/input/js0` or `evtest`, and
`droidjoyd -s` for rate/jitter/latency numbers. `python3 test_multi.py --live --phones 6` creates extra simulated pads on a running server.

## Design rules
1. **Latency first.** The hot path (`on_udp`, `on_stream`, `handle_frame`, `flush`) must not allocate, lock, sleep or log.
   One received packet = one `uinput` write.
2. **No dependencies** beyond libc and Linux headers. Bluetooth talks D-Bus with the tiny client in `droidjoyd.c`; keep it that way
   unless there is a strong reason.
3. **Single thread, epoll.** New I/O sources get an `epoll` tag in the `K_*` enum and a handler.
4. **Defensive parsing.** Everything from the network is untrusted: bounds-check, never trust lengths.
5. Keep `-Wall -Wextra` clean; C11/GNU, 4-space indent, no tabs.

## Code map (`droidjoyd.c`)
| Section | What it does |
|---|---|
| uinput | Creates the virtual Xbox 360 device (`uinput_create`) |
| event queue | `emit` / `flush`: batches events and writes them with one `SYN_REPORT` |
| gamepad state | Button/axis/hat helpers; Xbox mapping lives in `btnmap[]` |
| sessions | `open_session` / `close_session`; key = IPv4 address or Bluetooth address |
| sockets | UDP discovery, UDP sticks, TCP accept/read, 13-byte framing |
| D-Bus client | `send_msg`, `parse_msg`, `bt_start`: registers an RFCOMM profile with BlueZ and receives connections via fd passing |
| stats / config / main | `-s` meter, config parser, CLI, event loop |

The wire format is in [`PROTOCOL.md`](PROTOCOL.md). If you find that the app sends something not documented there
(new commands, extra axes, rumble), please open an issue with a capture of the frames (`droidjoyd -d -v` shows decoded events).

## Reporting bugs and hardware results
Use the issue templates. A **hardware report** ("works on Fedora 41 + Pixel 8, 5 GHz Wi-Fi, 2 phones") is genuinely useful.
Please include `droidjoyd -v` output for bugs.

## Pull requests
- Small, focused PRs; describe the behaviour change and how you tested it (real device or simulator).
- Update `README.md`, `PROTOCOL.md` and the config comments if user-visible behaviour changes.
- Add or extend a test in `test_multi.py` / `test_bt.py` when you fix a bug that a simulator can reproduce.
- By contributing you agree that your contribution is licensed under the project's MIT license.

## Ideas that need help
**Bluetooth on real hardware** (the BlueZ profile registers and passes the mock test, but real phones fail to connect: `droidjoyd -v`, `btmon` and `busctl monitor org.bluez` output would help), packaging (AUR, deb, rpm), IPv6 + mDNS discovery, access control (allow-list / PIN), a status tray app, documentation translations,
and an open Android client that sends at the touchscreen's full sampling rate.

## Security
droidjoyd has no authentication (inherited from the protocol). If you find a way to crash or exploit it from the network, open a
private security advisory on GitHub instead of a public issue.

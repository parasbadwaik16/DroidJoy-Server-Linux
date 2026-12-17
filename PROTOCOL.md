# DroidJoy wire protocol (as implemented by DroidJoy Server 2.1.0 for Windows)

Derived by reading the server's IL code (`DroidJoyServer.exe`, extracted from the Inno Setup
installer). The "driver" in that installer is the open-source vJoy + ScpVBus virtual HID/Xbox driver;
the app-specific part is only the network protocol below, which is why a Linux server needs no
kernel driver of its own (uinput replaces vJoy/ScpVBus).

Default ports: **4268** (connection, TCP and UDP), **4269** (discovery, UDP). Configurable in
the app and the server; they must match.

## 1. Discovery
Phone -> broadcast UDP `<LAN>:4269`: ASCII text whose first two characters parse to the integer `27`
(e.g. `"27"`).
Server -> `<phone-ip>:4268` (UDP, from an ephemeral port): 256 zero bytes, sent 3x, 50 ms apart.
The phone takes the sender IP as the server address. The server ignores repeat probes from the same
IP for 1.5 s.

## 2. Session
Phone opens **TCP** `<server>:4268` (server sets TCP_NODELAY). Each TCP connection owns one virtual
gamepad. Sticks are sent as **UDP** to the same `<server>:4268`; the server maps datagrams to a
session by source IP and the UDP source port it learns from that phone's first stick datagram. For
multiple phones sharing one IP, new UDP ports are assigned to unbound TCP sessions in connection
order; leave each controller sending stick updates while connecting the next one so the server learns
the mapping. The legacy protocol carries no explicit cross-transport session ID.

## 3. Frames
Every message is exactly **13 bytes** (TCP is a byte stream: split at 13-byte boundaries).

| offset | size | meaning                                  |
|-------:|-----:|------------------------------------------|
| 0      | 1    | command (ASCII)                          |
| 1      | 4    | int32 big-endian, argument 1             |
| 5      | 4    | int32 big-endian, argument 2 (sticks)    |
| 9      | 4    | unused                                   |

| cmd | transport (original) | meaning |
|-----|----------------------|---------|
| `b` | TCP | button *arg1* pressed (1..12 on Xbox pad) |
| `f` | TCP | button *arg1* released |
| `p` | TCP | POV/D-pad direction *arg1*: 0 N, 1 E, 2 S, 3 W, 4 NE, 5 SE, 6 SW, 7 NW |
| `o` | TCP | POV neutral |
| `d` | TCP | disconnect |
| `l` | UDP | left stick  X=*arg1*, Y=*arg2*, range 0..32767 (centre ~16383) |
| `r` | UDP | right stick X=*arg1*, Y=*arg2* |
| `g` | UDP | left stick back to centre |
| `h` | UDP | right stick back to centre |

### Bluetooth
Same 13-byte frames inside a classic RFCOMM stream; sticks (`l r g h`) travel inside that stream
because there is no UDP. The server advertises an RFCOMM service named "DroidJoy" with UUID
`f481f7fd-ed0c-4ec9-8cb0-0d5ff64ea7df`; the phone connects by that UUID. The session is keyed by the
phone's Bluetooth address.

## 4. Xbox 360 mapping used by the original server
Buttons 1..10 -> A, B, X, Y, LB, RB, Back, Start, L3, R3 (vJoy/vGen numbering); 11 = left trigger and
12 = right trigger (digital, full press); 13/14 ignored on Xbox. Y is inverted for the Xbox device
(Windows uses "up = positive"); on Linux evdev "up = negative", so droidjoyd does **not** invert.
The original also quantised sticks to 0..100 %; droidjoyd uses the full 16-bit resolution.

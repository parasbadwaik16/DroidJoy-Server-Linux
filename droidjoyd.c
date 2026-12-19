/*
 * droidjoyd - Linux server for the DroidJoy Android gamepad app.   (v2)
 *
 * Replaces the Windows "DroidJoy Server + vJoy/ScpVBus driver" with one small
 * daemon that creates virtual Xbox 360 controllers through the kernel's
 * built-in uinput module (no out-of-tree driver).
 *
 * Transports: Wi-Fi (TCP buttons + UDP sticks)  and  Bluetooth (RFCOMM).
 * Phones: as many as you configure (max_pads, default 64, up to 4096).
 *
 * Latency design: single thread, epoll, non-blocking sockets, no allocation
 * on the hot path, TCP_NODELAY, every UDP datagram becomes exactly one uinput
 * write (one SYN_REPORT) the moment it is received, optional SCHED_FIFO.
 * There is no rate limiter anywhere: the stick rate you get is the rate the
 * phone sends.
 *
 * Bluetooth needs no libraries: a ~250 line D-Bus client registers an RFCOMM
 * "profile" with BlueZ (org.bluez.ProfileManager1) and receives connections.
 *
 * License: MIT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <math.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define FRAME 13 /* every command is exactly 13 bytes        */
#define HARD_MAXPADS 4096
#define EVMAX 40
#define AXIS_IN_MAX 32767 /* app sends 0..32767 for stick axes        */
#define NBTN 14           /* app button numbers 1..14                 */
#define BCAST_MAGIC 27    /* first two ASCII chars of discovery probe */
#define BT_UUID_DEFAULT "f481f7fd-ed0c-4ec9-8cb0-0d5ff64ea7df"
#define BT_PROFILE_PATH "/io/droidjoy/profile"

#define MAP_NONE 0
#define MAP_LT -1
#define MAP_RT -2

enum { K_BCAST = 1, K_UDP, K_LISTEN, K_STREAM, K_TIMER, K_TICK, K_DBUS };
#define TAG(k, i) (((uint64_t)(k) << 32) | (uint32_t)(i))

enum { T_TCP = 0, T_BT = 1 };
#define KEY_IP(ip) ((uint64_t)(ip))
#define KEY_BT(mac) ((1ull << 56) | (mac))

typedef struct {
  int active;
  uint64_t key; /* KEY_IP(ip) or KEY_BT(mac)             */
  int transport;
  uint16_t udp_port;  /* learned source port for Wi-Fi sticks  */
  uint16_t peer_port; /* TCP peer port, for connection tracing */
  int fd;             /* TCP or RFCOMM stream                  */
  int ui_fd;          /* uinput, -1 in dry-run / not created   */
  char label[40];
  uint8_t rbuf[FRAME * 16];
  int rlen;
  int ax[4]; /* X Y RX RY (evdev units)               */
  int trig[2];
  int hat_x, hat_y;
  uint8_t btn[NBTN + 1];
  struct input_event ev[EVMAX];
  int nev;
  uint64_t tcp_frames, udp_frames, uinput_writes, uinput_write_errors;
  /* stick-rate / latency statistics (only with -s) */
  uint64_t st_n, st_last, st_sum, st_sum2, st_max, lat_n, lat_sum, lat_max;
} pad_t;

typedef struct {
  uint32_t ip;
  int left;
} pending_t;

/* ---- configuration ---------------------------------------------------- */
static int cfg_port = 4268;
static int cfg_bport = 4269;
static int cfg_reply_port = 0;
static int cfg_maxpads = 64;
static int cfg_persistent = 0; /* pre-create + keep N pads         */
static int cfg_dry = 0;
static int cfg_verbose = 0;
static int cfg_trace = 0;
static int cfg_monitor = 0;
static int cfg_rt = 0;
static int cfg_stats = 0;
static int cfg_suffix = 1; /* " 1", " 2" ... in the pad name   */
static int cfg_bt = 1;
static char cfg_name[64] = "Microsoft X-Box 360 pad";
static char cfg_bt_uuid[48] = BT_UUID_DEFAULT;
static char cfg_bus[256] = "";
static int btnmap[NBTN + 1] = {0,         BTN_A,      BTN_B,      BTN_X,
                               BTN_Y,     BTN_TL,     BTN_TR,     BTN_SELECT,
                               BTN_START, BTN_THUMBL, BTN_THUMBR, MAP_LT,
                               MAP_RT,    MAP_NONE,   MAP_NONE};

/* ---- state ------------------------------------------------------------ */
static pad_t *pads;
static int high_water; /* highest slot index in use + 1    */
static int ep = -1, s_bcast = -1, s_udp = -1, s_listen = -1, s_reply = -1,
           s_timer = -1, s_tick = -1, s_dbus = -1;
static pending_t pend[16];
static uint32_t last_probe_ip[16];
static uint64_t last_probe_ms[16];
static volatile sig_atomic_t stop_flag, status_flag;

#define LOG(...)                                                               \
  do {                                                                         \
    fprintf(stderr, __VA_ARGS__);                                              \
    fputc('\n', stderr);                                                       \
  } while (0)
#define VLOG(...)                                                              \
  do {                                                                         \
    if (cfg_verbose)                                                           \
      LOG(__VA_ARGS__);                                                        \
  } while (0)

static uint64_t mono_ms(void) {
  struct timespec t;
  clock_gettime(CLOCK_MONOTONIC, &t);
  return (uint64_t)t.tv_sec * 1000ull + (uint64_t)t.tv_nsec / 1000000ull;
}

static uint64_t real_ns(void) {
  struct timespec t;
  clock_gettime(CLOCK_REALTIME, &t);
  return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

static void on_signal(int s) {
  if (s == SIGUSR1)
    status_flag = 1;
  else
    stop_flag = 1;
}

static uint32_t be32(const uint8_t *p) {
  return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
         ((uint32_t)p[2] << 8) | p[3];
}

/* ---- uinput ----------------------------------------------------------- */
static void abs_setup(int fd, int code, int min, int max, int flat) {
  struct uinput_abs_setup as;
  memset(&as, 0, sizeof as);
  as.code = (uint16_t)code;
  as.absinfo.minimum = min;
  as.absinfo.maximum = max;
  as.absinfo.flat = flat;
  ioctl(fd, UI_ABS_SETUP, &as);
}

static int uinput_create(int idx) {
  if (cfg_dry)
    return -1;
  int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    LOG("cannot open /dev/uinput: %s (see README: udev rule / modprobe uinput)",
        strerror(errno));
    return -2;
  }
  ioctl(fd, UI_SET_EVBIT, EV_KEY);
  ioctl(fd, UI_SET_EVBIT, EV_ABS);
  ioctl(fd, UI_SET_EVBIT, EV_SYN);
  static const int keys[] = {BTN_A,    BTN_B,      BTN_X,      BTN_Y,
                             BTN_TL,   BTN_TR,     BTN_SELECT, BTN_START,
                             BTN_MODE, BTN_THUMBL, BTN_THUMBR};
  for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++)
    ioctl(fd, UI_SET_KEYBIT, keys[i]);
  static const int axes[] = {ABS_X, ABS_Y,  ABS_RX,    ABS_RY,
                             ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y};
  for (unsigned i = 0; i < sizeof axes / sizeof *axes; i++)
    ioctl(fd, UI_SET_ABSBIT, axes[i]);

  char phys[48];
  snprintf(phys, sizeof phys, "droidjoy/pad%d", idx + 1);
  ioctl(fd, UI_SET_PHYS, phys);

  struct uinput_setup us;
  memset(&us, 0, sizeof us);
  us.id.bustype = BUS_USB;
  us.id.vendor = 0x045e; /* Microsoft                           */
  us.id.product =
      0x028e; /* Xbox 360 controller: SDL/Steam/Wine/Chrome know it */
  us.id.version = 0x0114;
  if (cfg_suffix)
    snprintf(us.name, sizeof us.name, "%s %d", cfg_name, idx + 1);
  else
    snprintf(us.name, sizeof us.name, "%s", cfg_name);
  ioctl(fd, UI_DEV_SETUP, &us);

  abs_setup(fd, ABS_X, -32768, 32767, 128);
  abs_setup(fd, ABS_Y, -32768, 32767, 128);
  abs_setup(fd, ABS_RX, -32768, 32767, 128);
  abs_setup(fd, ABS_RY, -32768, 32767, 128);
  abs_setup(fd, ABS_Z, 0, 255, 0);
  abs_setup(fd, ABS_RZ, 0, 255, 0);
  abs_setup(fd, ABS_HAT0X, -1, 1, 0);
  abs_setup(fd, ABS_HAT0Y, -1, 1, 0);

  if (ioctl(fd, UI_DEV_CREATE) < 0) {
    LOG("UI_DEV_CREATE failed: %s", strerror(errno));
    close(fd);
    return -2;
  }
  if (cfg_trace)
    LOG("TRACE UINPUT_CREATE pad=%d name='%s' phys='%s' fd=%d", idx + 1,
        us.name, phys, fd);
  return fd;
}

/* ---- event queue ------------------------------------------------------ */
static void flush(pad_t *p) {
  if (!p->nev)
    return;
  struct input_event *e = &p->ev[p->nev++];
  memset(e, 0, sizeof *e);
  e->type = EV_SYN;
  e->code = SYN_REPORT;
  if (p->ui_fd >= 0) {
    size_t bytes = sizeof(struct input_event) * (size_t)p->nev;
    ssize_t w = write(p->ui_fd, p->ev, bytes);
    if (w == (ssize_t)bytes)
      p->uinput_writes++;
    else
      p->uinput_write_errors++;
    if (cfg_trace) {
      int id = (int)(p - pads) + 1;
      LOG("TRACE UINPUT_WRITE pad=%d events=%d bytes=%zd/%zu%s", id, p->nev - 1,
          w, bytes, w < 0 ? strerror(errno) : "");
      for (int i = 0; i < p->nev - 1; i++)
        LOG("TRACE UINPUT_EVENT pad=%d type=%u code=%u value=%d", id,
            p->ev[i].type, p->ev[i].code, p->ev[i].value);
    }
    if (w != (ssize_t)bytes)
      LOG("uinput write failed on pad %d: wrote %zd/%zu bytes%s",
          (int)(p - pads) + 1, w, bytes,
          w < 0 ? strerror(errno) : " (short write)");
  } else if (cfg_dry) {
    int id = (int)(p - pads) + 1;
    for (int i = 0; i < p->nev - 1; i++)
      printf("pad %d ev type=%u code=%u value=%d\n", id, p->ev[i].type,
             p->ev[i].code, p->ev[i].value);
    printf("pad %d SYN\n", id);
    fflush(stdout);
  }
  p->nev = 0;
}

static void emit(pad_t *p, int type, int code, int value) {
  if (p->nev >= EVMAX - 1)
    flush(p);
  struct input_event *e = &p->ev[p->nev++];
  memset(e, 0, sizeof *e);
  e->type = (uint16_t)type;
  e->code = (uint16_t)code;
  e->value = value;
}

/* ---- gamepad state ---------------------------------------------------- */
static int conv_axis(uint32_t v) {
  if (v > AXIS_IN_MAX)
    v = AXIS_IN_MAX;
  return (int)(((int64_t)v * 65535) / AXIS_IN_MAX) - 32768;
}

static void set_axis(pad_t *p, int slot, int code, int v) {
  if (p->ax[slot] == v)
    return;
  p->ax[slot] = v;
  emit(p, EV_ABS, code, v);
}

static void set_trigger(pad_t *p, int which, int v) {
  if (p->trig[which] == v)
    return;
  p->trig[which] = v;
  emit(p, EV_ABS, which ? ABS_RZ : ABS_Z, v);
}

static void set_hat(pad_t *p, int x, int y) {
  if (p->hat_x != x) {
    p->hat_x = x;
    emit(p, EV_ABS, ABS_HAT0X, x);
  }
  if (p->hat_y != y) {
    p->hat_y = y;
    emit(p, EV_ABS, ABS_HAT0Y, y);
  }
}

static void set_button(pad_t *p, uint32_t n, int down) {
  if (n < 1 || n > NBTN)
    return;
  int code = btnmap[n];
  if (code == MAP_NONE)
    return;
  if (code == MAP_LT) {
    set_trigger(p, 0, down ? 255 : 0);
    return;
  }
  if (code == MAP_RT) {
    set_trigger(p, 1, down ? 255 : 0);
    return;
  }
  if (p->btn[n] == (uint8_t)down)
    return;
  p->btn[n] = (uint8_t)down;
  emit(p, EV_KEY, code, down);
}

/* POV index -> hat.  Order used by DroidJoy:
 * 0 N, 1 E, 2 S, 3 W, 4 NE, 5 SE, 6 SW, 7 NW, anything else = neutral */
static void set_pov(pad_t *p, uint32_t idx) {
  static const int8_t hx[8] = {0, 1, 0, -1, 1, 1, -1, -1};
  static const int8_t hy[8] = {-1, 0, 1, 0, -1, 1, 1, -1};
  if (idx < 8)
    set_hat(p, hx[idx], hy[idx]);
  else
    set_hat(p, 0, 0);
}

static void stat_note(pad_t *p, uint64_t rx) {
  if (p->st_last) {
    uint64_t iv = rx > p->st_last ? rx - p->st_last : 0;
    p->st_sum += iv;
    p->st_sum2 += (iv / 1000) * (iv / 1000); /* in us^2 to avoid overflow */
    if (iv > p->st_max)
      p->st_max = iv;
    p->st_n++;
  }
  p->st_last = rx;
}

/* returns 1 if the session must be closed.  rx = arrival time (ns, realtime) or
 * 0 */
static int handle_frame(pad_t *p, const uint8_t *f, int stream, uint64_t rx) {
  if (stream)
    p->tcp_frames++;
  else
    p->udp_frames++;
  if (cfg_trace) {
    char raw[FRAME * 3];
    for (int i = 0; i < FRAME; i++)
      snprintf(raw + i * 3, sizeof raw - (size_t)i * 3, "%02x%s", f[i],
               i + 1 == FRAME ? "" : " ");
    LOG("TRACE pad=%d transport=%s channel=%s frame=%s cmd='%c' arg1=%u "
        "arg2=%u",
        (int)(p - pads) + 1, p->transport == T_BT ? "bluetooth" : "wifi",
        stream ? "stream" : "udp", raw, isprint(f[0]) ? f[0] : '.', be32(f + 1),
        be32(f + 5));
  }
  switch (f[0]) {
  case 'b':
    set_button(p, be32(f + 1), 1);
    break;
  case 'f':
    set_button(p, be32(f + 1), 0);
    break;
  case 'p':
    set_pov(p, be32(f + 1));
    break;
  case 'o':
    set_hat(p, 0, 0);
    break;
  case 'l':
    if (rx)
      stat_note(p, rx);
    set_axis(p, 0, ABS_X, conv_axis(be32(f + 1)));
    set_axis(p, 1, ABS_Y, conv_axis(be32(f + 5)));
    break;
  case 'r':
    if (rx)
      stat_note(p, rx);
    set_axis(p, 2, ABS_RX, conv_axis(be32(f + 1)));
    set_axis(p, 3, ABS_RY, conv_axis(be32(f + 5)));
    break;
  case 'g':
    set_axis(p, 0, ABS_X, 0);
    set_axis(p, 1, ABS_Y, 0);
    break;
  case 'h':
    set_axis(p, 2, ABS_RX, 0);
    set_axis(p, 3, ABS_RY, 0);
    break;
  case 'd':
    if (stream)
      return 1;
    break;
  default:
    break;
  }
  return 0;
}

/* ---- sessions --------------------------------------------------------- */
static pad_t *find_by_key(uint64_t key) {
  for (int i = 0; i < high_water; i++)
    if (pads[i].active && pads[i].key == key)
      return &pads[i];
  return NULL;
}

static void monitor_pad(const pad_t *p, const char *reason);

/* The app uses separate TCP and UDP sockets. Learn each UDP source port on
 * its first stick packet and bind it to the oldest session that hasn't sent
 * UDP yet. Subsequent packets route by (IP, UDP port), so controllers behind
 * one hotspot remain independent. */
static pad_t *find_wifi_by_udp(uint32_t ip, uint16_t port) {
  pad_t *oldest_unbound = NULL;
  for (int i = 0; i < high_water; i++) {
    pad_t *p = &pads[i];
    if (p->active && p->transport == T_TCP && (uint32_t)p->key == ip) {
      if (p->udp_port == port)
        return p;
      if (!p->udp_port && !oldest_unbound)
        oldest_unbound = p;
    }
  }
  if (!oldest_unbound)
    return NULL;
  oldest_unbound->udp_port = port;
  char addr[INET_ADDRSTRLEN];
  inet_ntop(AF_INET, &ip, addr, sizeof addr);
  VLOG("pad %d: learned UDP source %s:%u for TCP peer port %u",
       (int)(oldest_unbound - pads) + 1, addr, ntohs(port),
       ntohs(oldest_unbound->peer_port));
  monitor_pad(oldest_unbound, "udp-port-learned");
  return oldest_unbound;
}

static void monitor_pad(const pad_t *p, const char *reason) {
  if (!cfg_monitor)
    return;
  unsigned buttons = 0;
  for (int n = 1; n <= NBTN; n++)
    if (p->btn[n])
      buttons |= 1u << (n - 1);
  LOG("MONITOR event=%s slot=%d active=%d transport=%s peer=%s tcp_port=%u "
      "udp_port=%u fd=%d ui_fd=%d axes=[%d,%d,%d,%d] triggers=[%d,%d] "
      "hat=[%d,%d] buttons=0x%04x rx_tcp=%llu rx_udp=%llu ui_ok=%llu ui_err=%llu",
      reason, (int)(p - pads) + 1, p->active,
      p->transport == T_BT ? "bt" : "wifi", p->label[0] ? p->label : "-",
      ntohs(p->peer_port), ntohs(p->udp_port), p->fd, p->ui_fd, p->ax[0],
      p->ax[1], p->ax[2], p->ax[3], p->trig[0], p->trig[1], p->hat_x,
      p->hat_y, buttons, (unsigned long long)p->tcp_frames,
      (unsigned long long)p->udp_frames,
      (unsigned long long)p->uinput_writes,
      (unsigned long long)p->uinput_write_errors);
}

static void monitor_all(const char *reason) {
  if (!cfg_monitor)
    return;
  LOG("MONITOR ---- %s high_water=%d max_pads=%d ----", reason, high_water,
      cfg_maxpads);
  for (int i = 0; i < high_water; i++)
    monitor_pad(&pads[i], reason);
}

static void pad_reset_state(pad_t *p) {
  memset(p->ax, 0, sizeof p->ax);
  memset(p->trig, 0, sizeof p->trig);
  memset(p->btn, 0, sizeof p->btn);
  p->hat_x = p->hat_y = 0;
  p->nev = 0;
  p->rlen = 0;
  p->st_n = p->st_last = p->st_sum = p->st_sum2 = p->st_max = 0;
  p->lat_n = p->lat_sum = p->lat_max = 0;
}

static int keep_device(const pad_t *p) {
  return (int)(p - pads) < cfg_persistent;
}

static void close_session(pad_t *p) {
  if (!p->active)
    return;
  monitor_pad(p, "disconnect-begin");
  LOG("pad %d: %s disconnected", (int)(p - pads) + 1, p->label);
  if (p->fd >= 0) {
    epoll_ctl(ep, EPOLL_CTL_DEL, p->fd, NULL);
    close(p->fd);
    p->fd = -1;
  }
  if (p->ui_fd >= 0 && keep_device(p)) { /* persistent: release everything */
    pad_reset_state(p);
    emit(p, EV_ABS, ABS_X, 0);
    emit(p, EV_ABS, ABS_Y, 0);
    emit(p, EV_ABS, ABS_RX, 0);
    emit(p, EV_ABS, ABS_RY, 0);
    emit(p, EV_ABS, ABS_Z, 0);
    emit(p, EV_ABS, ABS_RZ, 0);
    emit(p, EV_ABS, ABS_HAT0X, 0);
    emit(p, EV_ABS, ABS_HAT0Y, 0);
    for (int n = 1; n <= NBTN; n++)
      if (btnmap[n] > 0)
        emit(p, EV_KEY, btnmap[n], 0);
    flush(p);
  } else if (p->ui_fd >= 0) {
    ioctl(p->ui_fd, UI_DEV_DESTROY);
    close(p->ui_fd);
    p->ui_fd = -1;
  }
  p->active = 0;
  monitor_pad(p, "disconnect-complete");
}

static pad_t *open_session(uint64_t key, int fd, int transport,
                           const char *label) {
  pad_t *p = transport == T_BT ? find_by_key(key) : NULL;
  if (p) {
    LOG("pad %d: %s connected again - replacing its previous Bluetooth "
        "connection",
        (int)(p - pads) + 1, label);
    close_session(p);
  }
  if (!p) {
    for (int i = 0; i < cfg_maxpads; i++)
      if (!pads[i].active) {
        p = &pads[i];
        break;
      }
  }
  if (!p)
    return NULL;
  int idx = (int)(p - pads);
  if (p->ui_fd < 0) {
    int u = uinput_create(idx);
    if (u == -2)
      return NULL;
    p->ui_fd = u;
  }
  pad_reset_state(p);
  p->key = key;
  p->transport = transport;
  p->udp_port = 0;
  p->peer_port = 0;
  p->tcp_frames = p->udp_frames = 0;
  p->uinput_writes = p->uinput_write_errors = 0;
  p->fd = fd;
  p->active = 1;
  snprintf(p->label, sizeof p->label, "%s", label);
  if (idx + 1 > high_water)
    high_water = idx + 1;
  LOG("pad %d: %s connected (%s)", idx + 1, label,
      transport == T_BT ? "bluetooth" : "wifi");
  monitor_pad(p, "connect-complete");
  return p;
}

/* ---- sockets ---------------------------------------------------------- */
static int make_udp(int port, int reuse) {
  int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (fd < 0)
    return -1;
  if (reuse) {
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  }
  int prio = 6;
  setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio);
  int rcv = 1 << 20;
  setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &rcv, sizeof rcv);
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_port = htons((uint16_t)port),
                          .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}

static void ep_add(int fd, uint64_t tag) {
  struct epoll_event e = {.events = EPOLLIN, .data.u64 = tag};
  epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
}

static void send_reply(uint32_t ip) {
  static const uint8_t zeros[256];
  struct sockaddr_in a = {
      .sin_family = AF_INET,
      .sin_port = htons((uint16_t)(cfg_reply_port ? cfg_reply_port : cfg_port)),
      .sin_addr.s_addr = ip};
  sendto(s_reply, zeros, sizeof zeros, 0, (struct sockaddr *)&a, sizeof a);
}

static void arm_timer(int ms) {
  struct itimerspec its = {
      .it_value = {.tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L}};
  timerfd_settime(s_timer, 0, &its, NULL);
}

static void on_probe(uint32_t ip, const uint8_t *buf, ssize_t n) {
  if (n < 2 || !isdigit(buf[0]) || !isdigit(buf[1]))
    return;
  if ((buf[0] - '0') * 10 + (buf[1] - '0') != BCAST_MAGIC)
    return;

  uint64_t now = mono_ms();
  for (int i = 0; i < 16; i++) /* one answer burst per 1.5 s per phone */
    if (last_probe_ip[i] == ip && now - last_probe_ms[i] < 1500)
      return;
  static int rr;
  last_probe_ip[rr & 15] = ip;
  last_probe_ms[rr & 15] = now;
  rr++;

  send_reply(ip);
  for (int i = 0; i < 16; i++)
    if (pend[i].left == 0) {
      pend[i].ip = ip;
      pend[i].left = 2;
      arm_timer(50);
      break;
    }
  if (cfg_verbose) {
    char b[16];
    inet_ntop(AF_INET, &ip, b, sizeof b);
    LOG("discovery probe from %s", b);
  }
}

static void on_timer(void) {
  uint64_t exp;
  int again = 0;
  if (read(s_timer, &exp, sizeof exp) < 0)
    return;
  for (int i = 0; i < 16; i++) {
    if (pend[i].left > 0) {
      send_reply(pend[i].ip);
      if (--pend[i].left > 0)
        again = 1;
    }
  }
  if (again)
    arm_timer(50);
}

static void on_bcast(void) {
  uint8_t buf[512];
  struct sockaddr_in from;
  socklen_t fl;
  for (;;) {
    fl = sizeof from;
    ssize_t n =
        recvfrom(s_bcast, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
    if (n < 0)
      break;
    on_probe(from.sin_addr.s_addr, buf, n);
  }
}

static void on_udp(void) {
  uint8_t buf[2048];
  struct sockaddr_in from;
  char cbuf[128];
  struct iovec iov = {buf, sizeof buf};
  for (;;) {
    struct msghdr mh = {.msg_name = &from,
                        .msg_namelen = sizeof from,
                        .msg_iov = &iov,
                        .msg_iovlen = 1,
                        .msg_control = cbuf,
                        .msg_controllen = sizeof cbuf};
    ssize_t n = recvmsg(s_udp, &mh, 0);
    if (n < 0)
      break;
    if (n < FRAME) {
      if (cfg_trace)
        LOG("TRACE DROP UDP short datagram from %s:%u bytes=%zd",
            inet_ntoa(from.sin_addr), ntohs(from.sin_port), n);
      continue;
    }
    pad_t *p = find_wifi_by_udp(from.sin_addr.s_addr, from.sin_port);
    if (!p) {
      if (cfg_trace) {
        char raw[FRAME * 3];
        for (int i = 0; i < FRAME; i++)
          snprintf(raw + i * 3, sizeof raw - (size_t)i * 3, "%02x%s", buf[i],
                   i + 1 == FRAME ? "" : " ");
        LOG("TRACE DROP UDP no session source=%s:%u frame=%s",
            inet_ntoa(from.sin_addr), ntohs(from.sin_port), raw);
      }
      continue;
    }
    uint64_t rx = 0;
    if (cfg_stats) {
      for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
        if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_TIMESTAMPNS) {
          struct timespec ts;
          memcpy(&ts, CMSG_DATA(c), sizeof ts);
          rx = (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
        }
      if (!rx)
        rx = real_ns();
    }
    handle_frame(p, buf, 0, rx);
    flush(p); /* one uinput report per datagram */
    if (rx) {
      uint64_t d = real_ns() - rx;
      p->lat_n++;
      p->lat_sum += d;
      if (d > p->lat_max)
        p->lat_max = d;
    }
  }
}

static void stream_register(pad_t *p) {
  ep_add(p->fd, TAG(K_STREAM, p - pads));
}

static void on_listen(void) {
  for (;;) {
    struct sockaddr_in from;
    socklen_t fl = sizeof from;
    int fd = accept4(s_listen, (struct sockaddr *)&from, &fl,
                     SOCK_NONBLOCK | SOCK_CLOEXEC);
    if (fd < 0)
      break;
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    setsockopt(fd, IPPROTO_TCP, TCP_QUICKACK, &one, sizeof one);
    int prio = 6;
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio);
    setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
    int idle = 5, intvl = 2, cnt = 3;
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof idle);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof intvl);
    setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof cnt);

    char lab[32];
    inet_ntop(AF_INET, &from.sin_addr, lab, sizeof lab);
    pad_t *p = open_session(KEY_IP(from.sin_addr.s_addr), fd, T_TCP, lab);
    if (!p) {
      LOG("rejecting %s: no free pad (max_pads=%d)", lab, cfg_maxpads);
      close(fd);
      continue;
    }
    p->peer_port = from.sin_port;
    VLOG("pad %d: accepted TCP peer %s:%u", (int)(p - pads) + 1, lab,
         ntohs(from.sin_port));
    monitor_pad(p, "tcp-peer-accepted");
    stream_register(p);
  }
}

static void on_stream(int idx) {
  pad_t *p = &pads[idx];
  if (!p->active)
    return;
  int close_it = 0;
  for (;;) {
    ssize_t n =
        read(p->fd, p->rbuf + p->rlen, sizeof p->rbuf - (size_t)p->rlen);
    if (n == 0) {
      close_it = 1;
      break;
    }
    if (n < 0) {
      if (errno == EAGAIN || errno == EWOULDBLOCK)
        break;
      if (errno == EINTR)
        continue;
      close_it = 1;
      break;
    }
    p->rlen += (int)n;
    uint64_t rx = cfg_stats ? real_ns() : 0;
    int off = 0;
    while (p->rlen - off >= FRAME) {
      if (handle_frame(p, p->rbuf + off, 1, rx)) {
        close_it = 1;
        break;
      }
      off += FRAME;
    }
    if (off) {
      memmove(p->rbuf, p->rbuf + off, (size_t)(p->rlen - off));
      p->rlen -= off;
    }
    if (close_it)
      break;
    if ((size_t)p->rlen >= sizeof p->rbuf)
      p->rlen = 0; /* garbage guard */
  }
  flush(p);
  if (close_it)
    close_session(p);
}

/* ======================================================================
 * Minimal D-Bus client: registers an RFCOMM profile with BlueZ and receives
 * the connected sockets (org.bluez.Profile1.NewConnection, fd passing).
 * Little-endian hosts only (x86, ARM, RISC-V: all of them in practice).
 * ====================================================================== */
typedef struct {
  uint8_t b[4096];
  size_t n;
} mb_t;

static void mb_al(mb_t *m, int a) {
  while (m->n % (size_t)a)
    m->b[m->n++] = 0;
}
static void mb_u8(mb_t *m, uint8_t v) { m->b[m->n++] = v; }
static void mb_u32(mb_t *m, uint32_t v) {
  mb_al(m, 4);
  memcpy(m->b + m->n, &v, 4);
  m->n += 4;
}
static void mb_str(mb_t *m, const char *s) {
  uint32_t l = (uint32_t)strlen(s);
  mb_u32(m, l);
  memcpy(m->b + m->n, s, l + 1);
  m->n += l + 1;
}
static void mb_sig(mb_t *m, const char *s) {
  uint8_t l = (uint8_t)strlen(s);
  mb_u8(m, l);
  memcpy(m->b + m->n, s, (size_t)l + 1);
  m->n += (size_t)l + 1;
}
static void fld_s(mb_t *h, int code, char type, const char *v) {
  mb_al(h, 8);
  mb_u8(h, (uint8_t)code);
  char sg[2] = {type, 0};
  mb_sig(h, sg);
  if (type == 'g')
    mb_sig(h, v);
  else
    mb_str(h, v);
}
static void fld_u(mb_t *h, int code, uint32_t v) {
  mb_al(h, 8);
  mb_u8(h, (uint8_t)code);
  mb_sig(h, "u");
  mb_u32(h, v);
}

static uint32_t g_serial = 1, reg_serial;

static uint32_t send_msg(uint8_t type, const char *dest, const char *path,
                         const char *iface, const char *member,
                         const char *errname, uint32_t reply_serial,
                         const char *sig, const mb_t *body) {
  mb_t h;
  h.n = 0;
  mb_u8(&h, 'l');
  mb_u8(&h, type);
  mb_u8(&h, 0);
  mb_u8(&h, 1);
  mb_u32(&h, body ? (uint32_t)body->n : 0);
  uint32_t serial = g_serial++;
  mb_u32(&h, serial);
  size_t flen_pos = h.n;
  mb_u32(&h, 0);
  size_t fstart = h.n;
  if (path)
    fld_s(&h, 1, 'o', path);
  if (iface)
    fld_s(&h, 2, 's', iface);
  if (member)
    fld_s(&h, 3, 's', member);
  if (errname)
    fld_s(&h, 4, 's', errname);
  if (reply_serial)
    fld_u(&h, 5, reply_serial);
  if (dest)
    fld_s(&h, 6, 's', dest);
  if (sig && *sig)
    fld_s(&h, 8, 'g', sig);
  uint32_t flen = (uint32_t)(h.n - fstart);
  memcpy(h.b + flen_pos, &flen, 4);
  mb_al(&h, 8);
  if (body) {
    memcpy(h.b + h.n, body->b, body->n);
    h.n += body->n;
  }
  if (send(s_dbus, h.b, h.n, MSG_NOSIGNAL) < 0)
    VLOG("dbus send: %s", strerror(errno));
  return serial;
}

static void dict_s(mb_t *b, const char *k, const char *v) {
  mb_al(b, 8);
  mb_str(b, k);
  mb_sig(b, "s");
  mb_str(b, v);
}
static void dict_b(mb_t *b, const char *k, int v) {
  mb_al(b, 8);
  mb_str(b, k);
  mb_sig(b, "b");
  mb_u32(b, (uint32_t)v);
}

static void bt_register_profile(void) {
  mb_t b;
  b.n = 0;
  mb_str(&b, BT_PROFILE_PATH);
  mb_str(&b, cfg_bt_uuid);
  mb_al(&b, 4);
  size_t lp = b.n;
  mb_u32(&b, 0);
  mb_al(&b, 8);
  size_t st = b.n;
  dict_s(&b, "Name", "DroidJoy");
  dict_s(&b, "Role", "server");
  dict_b(&b, "RequireAuthentication", 0);
  dict_b(&b, "RequireAuthorization", 0);
  uint32_t dl = (uint32_t)(b.n - st);
  memcpy(b.b + lp, &dl, 4);
  reg_serial =
      send_msg(1, "org.bluez", "/org/bluez", "org.bluez.ProfileManager1",
               "RegisterProfile", NULL, 0, "osa{sv}", &b);
}

typedef struct {
  uint8_t type;
  uint32_t serial, reply_serial, nfds;
  char path[160], iface[96], member[96], sender[96], err[96], sig[40];
  size_t body_off, body_len;
} dmsg_t;

static int rd_str(const uint8_t *m, size_t total, size_t *pos, char *out,
                  size_t cap) {
  *pos = (*pos + 3) & ~(size_t)3;
  if (*pos + 4 > total)
    return -1;
  uint32_t l;
  memcpy(&l, m + *pos, 4);
  *pos += 4;
  if (*pos + l + 1 > total)
    return -1;
  if (out)
    snprintf(out, cap, "%.*s", (int)(l < cap - 1 ? l : cap - 1),
             (const char *)m + *pos);
  *pos += l + 1;
  return 0;
}

static int parse_msg(const uint8_t *m, size_t total, dmsg_t *o) {
  memset(o, 0, sizeof *o);
  if (total < 16 || m[0] != 'l')
    return -1;
  o->type = m[1];
  uint32_t blen, flen;
  memcpy(&blen, m + 4, 4);
  memcpy(&o->serial, m + 8, 4);
  memcpy(&flen, m + 12, 4);
  size_t pos = 16, end = 16 + (size_t)flen;
  if (end > total)
    return -1;
  while (pos < end) {
    pos = (pos + 7) & ~(size_t)7;
    if (pos >= end)
      break;
    int code = m[pos++];
    uint8_t sl = m[pos++];
    char t = (char)m[pos];
    pos += (size_t)sl + 1;
    if (pos > end)
      return -1;
    if (t == 'o' || t == 's') {
      char *dst = code == 1   ? o->path
                  : code == 2 ? o->iface
                  : code == 3 ? o->member
                  : code == 4 ? o->err
                  : code == 7 ? o->sender
                              : NULL;
      size_t cap = code == 1   ? sizeof o->path
                   : code == 2 ? sizeof o->iface
                   : code == 3 ? sizeof o->member
                   : code == 4 ? sizeof o->err
                               : sizeof o->sender;
      if (rd_str(m, total, &pos, dst, cap) < 0)
        return -1;
    } else if (t == 'g') {
      uint8_t gl = m[pos++];
      if (code == 8)
        snprintf(o->sig, sizeof o->sig, "%.*s", gl, (const char *)m + pos);
      pos += (size_t)gl + 1;
    } else if (t == 'u') {
      pos = (pos + 3) & ~(size_t)3;
      uint32_t v;
      memcpy(&v, m + pos, 4);
      pos += 4;
      if (code == 5)
        o->reply_serial = v;
      if (code == 9)
        o->nfds = v;
    } else
      return -1;
  }
  o->body_off = (end + 7) & ~(size_t)7;
  o->body_len = blen;
  return 0;
}

static int fdq[32], nfdq;

static uint64_t mac_from_path(const char *path) {
  const char *d = strstr(path, "dev_");
  unsigned v[6];
  if (d && sscanf(d + 4, "%2x_%2x_%2x_%2x_%2x_%2x", &v[0], &v[1], &v[2], &v[3],
                  &v[4], &v[5]) == 6) {
    uint64_t mac = 0;
    for (int i = 0; i < 6; i++)
      mac = (mac << 8) | (v[i] & 0xff);
    return mac;
  }
  return 0;
}

static void bt_new_connection(const char *devpath, int fd) {
  uint64_t mac = mac_from_path(devpath);
  char lab[40];
  if (mac)
    snprintf(lab, sizeof lab, "bt %02x:%02x:%02x:%02x:%02x:%02x",
             (unsigned)(mac >> 40) & 0xff, (unsigned)(mac >> 32) & 0xff,
             (unsigned)(mac >> 24) & 0xff, (unsigned)(mac >> 16) & 0xff,
             (unsigned)(mac >> 8) & 0xff, (unsigned)mac & 0xff);
  else {
    snprintf(lab, sizeof lab, "bt fd%d", fd);
    mac = 0xffff00000000ull + (uint64_t)fd;
  }
  int fl = fcntl(fd, F_GETFL);
  fcntl(fd, F_SETFL, fl | O_NONBLOCK);
  pad_t *p = open_session(KEY_BT(mac), fd, T_BT, lab);
  if (!p) {
    LOG("rejecting %s: no free pad (max_pads=%d)", lab, cfg_maxpads);
    close(fd);
    return;
  }
  stream_register(p);
}

static void dbus_handle(const uint8_t *m, size_t total, const dmsg_t *d,
                        int *fds, int nfds) {
  (void)total;
  if (d->type == 1) { /* method call to us */
    if (!strcmp(d->member, "NewConnection")) {
      size_t pos = d->body_off;
      char dev[160];
      int ok = rd_str(m, d->body_off + d->body_len, &pos, dev, sizeof dev) == 0;
      uint32_t idx = 0;
      if (ok) {
        pos = (pos + 3) & ~(size_t)3;
        if (pos + 4 <= d->body_off + d->body_len)
          memcpy(&idx, m + pos, 4);
        else
          ok = 0;
      }
      if (ok && (int)idx < nfds && fds[idx] >= 0) {
        int fd = fds[idx];
        fds[idx] = -1;
        send_msg(2, d->sender, NULL, NULL, NULL, NULL, d->serial, NULL, NULL);
        bt_new_connection(dev, fd);
      } else {
        send_msg(3, d->sender, NULL, NULL, NULL,
                 "org.freedesktop.DBus.Error.InvalidArgs", d->serial, NULL,
                 NULL);
      }
    } else if (!strcmp(d->member, "RequestDisconnection")) {
      size_t pos = d->body_off;
      char dev[160];
      if (rd_str(m, d->body_off + d->body_len, &pos, dev, sizeof dev) == 0) {
        uint64_t mac = mac_from_path(dev);
        pad_t *p = mac ? find_by_key(KEY_BT(mac)) : NULL;
        if (p)
          close_session(p);
      }
      send_msg(2, d->sender, NULL, NULL, NULL, NULL, d->serial, NULL, NULL);
    } else if (!strcmp(d->member, "Release") || !strcmp(d->member, "Ping")) {
      send_msg(2, d->sender, NULL, NULL, NULL, NULL, d->serial, NULL, NULL);
    } else {
      send_msg(3, d->sender, NULL, NULL, NULL,
               "org.freedesktop.DBus.Error.UnknownMethod", d->serial, NULL,
               NULL);
    }
  } else if (d->type == 2 || d->type == 3) { /* reply to one of our calls */
    if (d->reply_serial == reg_serial) {
      if (d->type == 2)
        LOG("bluetooth: profile registered with BlueZ (uuid %s)", cfg_bt_uuid);
      else if (strstr(d->err, "ServiceUnknown"))
        LOG("bluetooth: BlueZ (bluetoothd) not running - will register when it "
            "appears");
      else if (strstr(d->err, "AccessDenied"))
        LOG("bluetooth: access denied by D-Bus policy - add your user to the "
            "'bluetooth' group");
      else
        LOG("bluetooth: RegisterProfile failed: %s", d->err);
    }
  } else if (d->type == 4) { /* signal */
    if (!strcmp(d->member, "NameOwnerChanged")) {
      size_t pos = d->body_off, end = d->body_off + d->body_len;
      char name[64], oldo[64], newo[64];
      if (rd_str(m, end, &pos, name, sizeof name) == 0 &&
          rd_str(m, end, &pos, oldo, sizeof oldo) == 0 &&
          rd_str(m, end, &pos, newo, sizeof newo) == 0 &&
          !strcmp(name, "org.bluez") && newo[0]) {
        VLOG("bluetooth: bluetoothd appeared, registering profile");
        bt_register_profile();
      }
    }
  }
}

static uint8_t dbuf[1 << 16];
static size_t dlen;

static void on_dbus(void) {
  for (;;) {
    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    struct iovec iov = {dbuf + dlen, sizeof dbuf - dlen};
    struct msghdr mh = {.msg_iov = &iov,
                        .msg_iovlen = 1,
                        .msg_control = cbuf,
                        .msg_controllen = sizeof cbuf};
    ssize_t n = recvmsg(s_dbus, &mh, MSG_CMSG_CLOEXEC);
    if (n == 0) {
      LOG("bluetooth: D-Bus connection closed; Bluetooth disabled until "
          "restart");
      epoll_ctl(ep, EPOLL_CTL_DEL, s_dbus, NULL);
      close(s_dbus);
      s_dbus = -1;
      return;
    }
    if (n < 0)
      return;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c))
      if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
        int cnt = (int)((c->cmsg_len - CMSG_LEN(0)) / sizeof(int));
        int *f = (int *)CMSG_DATA(c);
        for (int i = 0; i < cnt; i++) {
          if (nfdq < 32)
            fdq[nfdq++] = f[i];
          else
            close(f[i]);
        }
      }
    dlen += (size_t)n;
    size_t off = 0;
    while (dlen - off >= 16) {
      uint32_t blen, flen;
      memcpy(&blen, dbuf + off + 4, 4);
      memcpy(&flen, dbuf + off + 12, 4);
      size_t total = 16 + (((size_t)flen + 7) & ~(size_t)7) + blen;
      if (total > sizeof dbuf) {
        dlen = 0;
        off = 0;
        break;
      } /* absurd: drop */
      if (dlen - off < total)
        break;
      dmsg_t d;
      if (parse_msg(dbuf + off, total, &d) == 0) {
        int mf[16], k = 0;
        for (uint32_t i = 0; i < d.nfds && i < 16; i++) {
          if (nfdq > 0) {
            mf[k++] = fdq[0];
            nfdq--;
            memmove(fdq, fdq + 1, sizeof(int) * (size_t)nfdq);
          } else
            mf[k++] = -1;
        }
        dbus_handle(dbuf + off, total, &d, mf, k);
        for (int i = 0; i < k; i++)
          if (mf[i] >= 0)
            close(mf[i]);
      }
      off += total;
    }
    if (off) {
      memmove(dbuf, dbuf + off, dlen - off);
      dlen -= off;
    }
  }
}

static int rd_line(int fd, char *buf, size_t cap) {
  size_t n = 0;
  while (n + 1 < cap) {
    char c;
    if (read(fd, &c, 1) != 1)
      return -1;
    if (c == '\n')
      break;
    buf[n++] = c;
  }
  buf[n] = 0;
  return 0;
}

static int bt_start(void) {
  const char *path = cfg_bus[0] ? cfg_bus : NULL;
  char tmp[256];
  if (!path) {
    const char *e = getenv("DBUS_SYSTEM_BUS_ADDRESS");
    if (e && !strncmp(e, "unix:path=", 10)) {
      snprintf(tmp, sizeof tmp, "%s", e + 10);
      char *c = strchr(tmp, ',');
      if (c)
        *c = 0;
      path = tmp;
    } else
      path = "/run/dbus/system_bus_socket";
  }
  struct sockaddr_un sa = {.sun_family = AF_UNIX};
  if (strlen(path) >= sizeof sa.sun_path) {
    LOG("bluetooth: D-Bus socket path too long");
    return -1;
  }
  strcpy(sa.sun_path, path);
  int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0 || connect(fd, (struct sockaddr *)&sa, sizeof sa) < 0) {
    LOG("bluetooth: cannot connect to the system D-Bus (%s): %s - Bluetooth "
        "disabled",
        path, strerror(errno));
    if (fd >= 0)
      close(fd);
    return -1;
  }
  struct timeval tv = {3, 0};
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  char line[128], hex[64] = "";
  char uid[24];
  snprintf(uid, sizeof uid, "%u", (unsigned)geteuid());
  for (char *u = uid; *u; u++)
    sprintf(hex + strlen(hex), "%02x", (unsigned)*u);
  char hello[128];
  int hl = snprintf(hello, sizeof hello, "%cAUTH EXTERNAL %s\r\n", 0, hex);
  if (write(fd, hello, (size_t)hl) != hl ||
      rd_line(fd, line, sizeof line) < 0 || strncmp(line, "OK", 2))
    goto fail;
  if (write(fd, "NEGOTIATE_UNIX_FD\r\n", 19) != 19 ||
      rd_line(fd, line, sizeof line) < 0 || strncmp(line, "AGREE_UNIX_FD", 13))
    goto fail;
  if (write(fd, "BEGIN\r\n", 7) != 7)
    goto fail;
  tv.tv_sec = 0;
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
  s_dbus = fd;
  ep_add(fd, TAG(K_DBUS, 0));

  send_msg(1, "org.freedesktop.DBus", "/org/freedesktop/DBus",
           "org.freedesktop.DBus", "Hello", NULL, 0, NULL, NULL);
  mb_t b;
  b.n = 0;
  mb_str(&b, "type='signal',sender='org.freedesktop.DBus',interface='org."
             "freedesktop.DBus',"
             "member='NameOwnerChanged',arg0='org.bluez'");
  send_msg(1, "org.freedesktop.DBus", "/org/freedesktop/DBus",
           "org.freedesktop.DBus", "AddMatch", NULL, 0, "s", &b);
  bt_register_profile();
  return 0;
fail:
  LOG("bluetooth: D-Bus authentication failed - Bluetooth disabled");
  close(fd);
  return -1;
}

/* ---- status / stats --------------------------------------------------- */
static void print_status(void) {
  int n = 0;
  LOG("---- status ----");
  if (cfg_monitor)
    monitor_all("SIGUSR1-status");
  for (int i = 0; i < high_water; i++)
    if (pads[i].active) {
      LOG("pad %d: %-22s %s", i + 1, pads[i].label,
          pads[i].transport == T_BT ? "bluetooth" : "wifi");
      n++;
    }
  LOG("%d phone(s) connected, %d slot(s) max", n, cfg_maxpads);
}

static void print_stats(void) {
  for (int i = 0; i < high_water; i++) {
    pad_t *p = &pads[i];
    if (!p->active || p->st_n < 2) {
      if (p->active) {
        p->st_n = p->st_last = 0;
      }
      continue;
    }
    double avg = (double)p->st_sum / (double)p->st_n; /* ns */
    double var =
        (double)p->st_sum2 / (double)p->st_n - (avg / 1000.0) * (avg / 1000.0);
    double sd_us = var > 0 ? sqrt(var) : 0;
    LOG("pad %d [%s]: stick rate %.1f Hz | interval avg %.2f ms, jitter(sd) "
        "%.2f ms, max %.1f ms%s",
        i + 1, p->label, 1e9 / avg, avg / 1e6, sd_us / 1000.0,
        (double)p->st_max / 1e6, p->transport == T_BT ? " | bluetooth" : "");
    if (p->lat_n)
      LOG("         server latency (kernel rx -> uinput written): avg %.1f us, "
          "max %.1f us over %llu pkts",
          (double)p->lat_sum / 1000.0 / (double)p->lat_n,
          (double)p->lat_max / 1000.0, (unsigned long long)p->lat_n);
    p->st_n = p->st_sum = p->st_sum2 = p->st_max = 0;
    p->st_last = 0;
    p->lat_n = p->lat_sum = p->lat_max = 0;
  }
}

/* ---- config / CLI ----------------------------------------------------- */
static int btn_code(const char *s) {
  static const struct {
    const char *n;
    int c;
  } t[] = {
      {"A", BTN_A},         {"B", BTN_B},           {"X", BTN_X},
      {"Y", BTN_Y},         {"LB", BTN_TL},         {"RB", BTN_TR},
      {"BACK", BTN_SELECT}, {"SELECT", BTN_SELECT}, {"START", BTN_START},
      {"GUIDE", BTN_MODE},  {"L3", BTN_THUMBL},     {"R3", BTN_THUMBR},
      {"LT", MAP_LT},       {"RT", MAP_RT},         {"NONE", MAP_NONE},
  };
  for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
    if (!strcasecmp(s, t[i].n))
      return t[i].c;
  return -99;
}

static void conf_line(char *k, char *v) {
  if (!strcmp(k, "port"))
    cfg_port = atoi(v);
  else if (!strcmp(k, "broadcast_port"))
    cfg_bport = atoi(v);
  else if (!strcmp(k, "reply_port"))
    cfg_reply_port = atoi(v);
  else if (!strcmp(k, "max_pads"))
    cfg_maxpads = atoi(v);
  else if (!strcmp(k, "persistent"))
    cfg_persistent = atoi(v);
  else if (!strcmp(k, "name"))
    snprintf(cfg_name, sizeof cfg_name, "%s", v);
  else if (!strcmp(k, "name_suffix"))
    cfg_suffix = atoi(v);
  else if (!strcmp(k, "bluetooth"))
    cfg_bt = atoi(v);
  else if (!strcmp(k, "bt_uuid"))
    snprintf(cfg_bt_uuid, sizeof cfg_bt_uuid, "%s", v);
  else if (!strncmp(k, "btn.", 4)) {
    int n = atoi(k + 4), c = btn_code(v);
    if (n >= 1 && n <= NBTN && c != -99)
      btnmap[n] = c;
    else
      LOG("config: bad mapping %s=%s", k, v);
  }
}

static void load_conf(const char *path) {
  FILE *f = fopen(path, "r");
  if (!f) {
    LOG("cannot read config %s: %s", path, strerror(errno));
    return;
  }
  char line[256];
  while (fgets(line, sizeof line, f)) {
    char *s = line;
    while (isspace((unsigned char)*s))
      s++;
    if (*s == '#' || *s == 0)
      continue;
    char *eq = strchr(s, '=');
    if (!eq)
      continue;
    *eq = 0;
    char *k = s, *v = eq + 1;
    for (char *e = k + strlen(k); e > k && isspace((unsigned char)e[-1]);)
      *--e = 0;
    while (isspace((unsigned char)*v))
      v++;
    for (char *e = v + strlen(v); e > v && isspace((unsigned char)e[-1]);)
      *--e = 0;
    conf_line(k, v);
  }
  fclose(f);
}

static void usage(const char *a0) {
  fprintf(stderr,
          "usage: %s [options]\n"
          "  -c FILE   config file (default: /etc/droidjoy/droidjoy.conf if it "
          "exists)\n"
          "  -p PORT   TCP+UDP connection port   (default 4268)\n"
          "  -b PORT   UDP discovery port        (default 4269)\n"
          "  -n N      max simultaneous phones 1..%d (default 64)\n"
          "  -P N      persistent: pre-create N virtual pads at start and keep "
          "them\n"
          "  -T        disable Bluetooth\n"
          "  -r        realtime: SCHED_FIFO prio 10 + mlockall (needs rtprio "
          "rights)\n"
          "  -s        every 5 s print per-phone stick rate / jitter / server "
          "latency\n"
          "  -d        dry run: no uinput, print events (for testing)\n"
          "  -v        verbose\n"
          "  -x        trace every decoded 13-byte input frame (high volume)\n"
          "  -m        monitor pad state on changes and once per second\n"
          "SIGUSR1 prints the connected phones.\n",
          a0, HARD_MAXPADS);
}

int main(int argc, char **argv) {
  const char *conf = NULL;
  int opt;
  for (int i = 1; i < argc - 1; i++)
    if (!strcmp(argv[i], "-c"))
      conf = argv[i + 1];
  if (conf)
    load_conf(conf);
  else if (access("/etc/droidjoy/droidjoy.conf", R_OK) == 0)
    load_conf("/etc/droidjoy/droidjoy.conf");

  while ((opt = getopt(argc, argv, "c:p:b:n:P:R:B:Trsdvxmh")) != -1) {
    switch (opt) {
    case 'c':
      break;
    case 'p':
      cfg_port = atoi(optarg);
      break;
    case 'b':
      cfg_bport = atoi(optarg);
      break;
    case 'R':
      cfg_reply_port = atoi(optarg);
      break; /* testing only */
    case 'B':
      snprintf(cfg_bus, sizeof cfg_bus, "%s", optarg);
      break; /* testing only */
    case 'n':
      cfg_maxpads = atoi(optarg);
      break;
    case 'P':
      cfg_persistent = atoi(optarg);
      break;
    case 'T':
      cfg_bt = 0;
      break;
    case 'r':
      cfg_rt = 1;
      break;
    case 's':
      cfg_stats = 1;
      break;
    case 'd':
      cfg_dry = 1;
      break;
    case 'v':
      cfg_verbose = 1;
      break;
    case 'x':
      cfg_trace = 1;
      cfg_verbose = 1;
      break;
    case 'm':
      cfg_monitor = 1;
      break;
    default:
      usage(argv[0]);
      return 2;
    }
  }
  if (cfg_maxpads < 1)
    cfg_maxpads = 1;
  if (cfg_maxpads > HARD_MAXPADS)
    cfg_maxpads = HARD_MAXPADS;
  if (cfg_persistent > cfg_maxpads)
    cfg_persistent = cfg_maxpads;
  if (cfg_persistent < 0)
    cfg_persistent = 0;

  setvbuf(stderr, NULL, _IOLBF, 0);
  struct sigaction sa;
  memset(&sa, 0, sizeof sa);
  sa.sa_handler = on_signal; /* no SA_RESTART: epoll_wait must return */
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGUSR1, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);

  struct rlimit rl;
  if (getrlimit(RLIMIT_NOFILE, &rl) == 0 && rl.rlim_cur < rl.rlim_max) {
    rl.rlim_cur = rl.rlim_max > 1048576 ? 1048576 : rl.rlim_max;
    setrlimit(RLIMIT_NOFILE, &rl);
  }

  pads = calloc((size_t)cfg_maxpads, sizeof *pads);
  if (!pads) {
    LOG("out of memory");
    return 1;
  }
  for (int i = 0; i < cfg_maxpads; i++) {
    pads[i].fd = -1;
    pads[i].ui_fd = -1;
  }

  if (cfg_rt) {
    struct sched_param sp = {.sched_priority = 10};
    if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0)
      LOG("SCHED_FIFO failed: %s", strerror(errno));
    if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)
      LOG("mlockall failed: %s", strerror(errno));
  }

  ep = epoll_create1(EPOLL_CLOEXEC);
  s_bcast = make_udp(cfg_bport, 1);
  s_udp = make_udp(cfg_port, 1);
  s_reply = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  s_timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  s_tick = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  s_listen = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
  if (s_bcast < 0 || s_udp < 0 || s_listen < 0 || s_reply < 0 || s_timer < 0 ||
      s_tick < 0) {
    LOG("socket setup failed (ports %d/%d busy?): %s", cfg_port, cfg_bport,
        strerror(errno));
    return 1;
  }
  if (cfg_stats) {
    int one = 1;
    setsockopt(s_udp, SOL_SOCKET, SO_TIMESTAMPNS, &one, sizeof one);
  }
  int one = 1;
  setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
  setsockopt(s_listen, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
  struct sockaddr_in a = {.sin_family = AF_INET,
                          .sin_port = htons((uint16_t)cfg_port),
                          .sin_addr.s_addr = htonl(INADDR_ANY)};
  if (bind(s_listen, (struct sockaddr *)&a, sizeof a) < 0 ||
      listen(s_listen, 128) < 0) {
    LOG("cannot listen on tcp/%d: %s", cfg_port, strerror(errno));
    return 1;
  }
  ep_add(s_bcast, TAG(K_BCAST, 0));
  ep_add(s_udp, TAG(K_UDP, 0));
  ep_add(s_listen, TAG(K_LISTEN, 0));
  ep_add(s_timer, TAG(K_TIMER, 0));
  ep_add(s_tick, TAG(K_TICK, 0));
  struct itimerspec tk = {.it_interval = {1, 0}, .it_value = {1, 0}};
  timerfd_settime(s_tick, 0, &tk, NULL);

  if (cfg_persistent > 0 && !cfg_dry) {
    for (int i = 0; i < cfg_persistent; i++) {
      int u = uinput_create(i);
      if (u == -2)
        return 1;
      pads[i].ui_fd = u;
    }
    if (cfg_persistent > high_water)
      high_water = cfg_persistent;
  }

  LOG("droidjoyd ready: tcp+udp/%d, discovery udp/%d, up to %d phone(s)%s%s",
      cfg_port, cfg_bport, cfg_maxpads, cfg_dry ? " [dry-run]" : "",
      cfg_rt ? " [rt]" : "");
  if (cfg_monitor)
    LOG("MONITOR config port=%d broadcast_port=%d max_pads=%d persistent=%d "
        "bluetooth=%d suffix=%d name='%s'",
        cfg_port, cfg_bport, cfg_maxpads, cfg_persistent, cfg_bt, cfg_suffix,
        cfg_name);
  if (cfg_bt)
    bt_start();

  struct epoll_event evs[64];
  int ticks = 0;
  while (!stop_flag) {
    int n = epoll_wait(ep, evs, 64, -1);
    if (status_flag) {
      status_flag = 0;
      print_status();
    }
    for (int i = 0; i < n; i++) {
      uint32_t kind = (uint32_t)(evs[i].data.u64 >> 32);
      uint32_t idx = (uint32_t)evs[i].data.u64;
      switch (kind) {
      case K_UDP:
        on_udp();
        break;
      case K_STREAM:
        on_stream((int)idx);
        break;
      case K_LISTEN:
        on_listen();
        break;
      case K_BCAST:
        on_bcast();
        break;
      case K_TIMER:
        on_timer();
        break;
      case K_DBUS:
        on_dbus();
        break;
      case K_TICK: {
        uint64_t e;
        if (read(s_tick, &e, sizeof e) > 0) {
          if (cfg_stats && ++ticks >= 5) {
            ticks = 0;
            print_stats();
          }
          if (cfg_monitor)
            monitor_all("1s-tick");
        }
        break;
      }
      }
    }
  }

  for (int i = 0; i < cfg_maxpads; i++) {
    if (pads[i].active) {
      int keep = cfg_persistent;
      cfg_persistent = 0;
      close_session(&pads[i]);
      cfg_persistent = keep;
    }
    if (pads[i].ui_fd >= 0) {
      ioctl(pads[i].ui_fd, UI_DEV_DESTROY);
      close(pads[i].ui_fd);
    }
  }
  LOG("bye");
  return 0;
}

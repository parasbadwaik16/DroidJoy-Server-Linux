/*
 * droidjoyd - Linux server for the DroidJoy Android gamepad app.
 *
 * Replaces the Windows "DroidJoy Server + vJoy/ScpVBus driver" with a single
 * tiny daemon that creates virtual Xbox 360 controllers through the kernel's
 * built-in uinput module (no out-of-tree driver needed).
 *
 * Design goals: minimum input latency.
 *   - single thread, epoll, non-blocking sockets, zero allocations on hot path
 *   - TCP_NODELAY on the button channel, UDP for analog sticks (latest wins)
 *   - every received packet is turned into ONE write() to /dev/uinput
 *   - bursts of datagrams are drained first, then flushed once (coalescing)
 *   - optional SCHED_FIFO + mlockall (--rt)
 *
 * Wire protocol (reverse engineered from DroidJoy Server 2.1.0), see PROTOCOL.md.
 *
 * License: MIT
 */
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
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
#include <sys/socket.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

#define FRAME        13          /* every command is exactly 13 bytes        */
#define MAXPADS      4
#define EVMAX        40
#define AXIS_IN_MAX  32767       /* app sends 0..32767 for stick axes        */
#define NBTN         14          /* app button numbers 1..14                 */
#define BCAST_MAGIC  27          /* first two ASCII chars of discovery probe */

/* special values in the button map */
#define MAP_NONE  0
#define MAP_LT   -1
#define MAP_RT   -2

enum { K_BCAST = 1, K_UDP, K_LISTEN, K_TCP, K_TIMER };
#define TAG(k, i) (((uint64_t)(k) << 32) | (uint32_t)(i))

typedef struct {
    int      active;
    uint32_t ip;                    /* network byte order                    */
    int      tcp_fd;
    int      ui_fd;                 /* -1 in dry-run                         */
    uint8_t  rbuf[FRAME * 16];
    int      rlen;
    int      ax[4];                 /* X Y RX RY  (evdev units)              */
    int      trig[2];
    int      hat_x, hat_y;
    uint8_t  key[NBTN + 1];
    struct input_event ev[EVMAX];
    int      nev;
} pad_t;

typedef struct { uint32_t ip; int left; } pending_t;

/* ---- configuration ---------------------------------------------------- */
static int  cfg_port       = 4268;
static int  cfg_bport      = 4269;
static int  cfg_reply_port = 0;          /* 0 = same as cfg_port            */
static int  cfg_maxpads    = MAXPADS;
static int  cfg_dry        = 0;
static int  cfg_verbose    = 0;
static int  cfg_rt         = 0;
static int  cfg_persistent = 0;
static int  cfg_stats      = 0;
static char cfg_name[80]   = "Microsoft X-Box 360 pad";
static int  btnmap[NBTN + 1] = {
    0, BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT, BTN_START,
    BTN_THUMBL, BTN_THUMBR, MAP_LT, MAP_RT, MAP_NONE, MAP_NONE
};

/* ---- state ------------------------------------------------------------ */
static pad_t     pads[MAXPADS];
static int       ep = -1, s_bcast = -1, s_udp = -1, s_listen = -1, s_reply = -1, s_timer = -1;
static pending_t pend[16];
static uint32_t  last_probe_ip[16];
static uint64_t  last_probe_ms[16];
static volatile sig_atomic_t stop_flag;

/* latency stats (time between epoll wakeup and finished uinput write) */
static uint64_t st_n, st_sum_ns, st_max_ns;

static uint64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000ull + (uint64_t)t.tv_nsec;
}

#define LOG(...) do { fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } while (0)
#define VLOG(...) do { if (cfg_verbose) LOG(__VA_ARGS__); } while (0)

static void on_signal(int s) { (void)s; stop_flag = 1; }

static uint32_t be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static const char *ipstr(uint32_t ip, char *buf)
{
    struct in_addr a = { .s_addr = ip };
    return inet_ntop(AF_INET, &a, buf, 16);
}

/* ---- uinput ----------------------------------------------------------- */
static void abs_setup(int fd, int code, int min, int max, int flat)
{
    struct uinput_abs_setup as;
    memset(&as, 0, sizeof as);
    as.code = (uint16_t)code;
    as.absinfo.minimum = min;
    as.absinfo.maximum = max;
    as.absinfo.flat = flat;
    ioctl(fd, UI_ABS_SETUP, &as);
}

static int uinput_create(int idx)
{
    if (cfg_dry) return -1;
    int fd = open("/dev/uinput", O_WRONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        LOG("cannot open /dev/uinput: %s (see README: udev rule / modprobe uinput)", strerror(errno));
        return -2;
    }
    ioctl(fd, UI_SET_EVBIT, EV_KEY);
    ioctl(fd, UI_SET_EVBIT, EV_ABS);
    ioctl(fd, UI_SET_EVBIT, EV_SYN);
    static const int keys[] = { BTN_A, BTN_B, BTN_X, BTN_Y, BTN_TL, BTN_TR, BTN_SELECT,
                                BTN_START, BTN_MODE, BTN_THUMBL, BTN_THUMBR };
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) ioctl(fd, UI_SET_KEYBIT, keys[i]);
    static const int axes[] = { ABS_X, ABS_Y, ABS_RX, ABS_RY, ABS_Z, ABS_RZ, ABS_HAT0X, ABS_HAT0Y };
    for (unsigned i = 0; i < sizeof axes / sizeof *axes; i++) ioctl(fd, UI_SET_ABSBIT, axes[i]);

    struct uinput_setup us;
    memset(&us, 0, sizeof us);
    us.id.bustype = BUS_USB;
    us.id.vendor  = 0x045e;          /* Microsoft  */
    us.id.product = 0x028e;          /* Xbox 360 controller: SDL/Steam/Wine know it */
    us.id.version = 0x0114;
    snprintf(us.name, sizeof us.name, "%s", cfg_name);
    ioctl(fd, UI_DEV_SETUP, &us);

    abs_setup(fd, ABS_X,  -32768, 32767, 128);
    abs_setup(fd, ABS_Y,  -32768, 32767, 128);
    abs_setup(fd, ABS_RX, -32768, 32767, 128);
    abs_setup(fd, ABS_RY, -32768, 32767, 128);
    abs_setup(fd, ABS_Z,  0, 255, 0);
    abs_setup(fd, ABS_RZ, 0, 255, 0);
    abs_setup(fd, ABS_HAT0X, -1, 1, 0);
    abs_setup(fd, ABS_HAT0Y, -1, 1, 0);

    if (ioctl(fd, UI_DEV_CREATE) < 0) {
        LOG("UI_DEV_CREATE failed: %s", strerror(errno));
        close(fd);
        return -2;
    }
    (void)idx;
    return fd;
}

/* ---- event queue ------------------------------------------------------ */
static void flush(pad_t *p)
{
    if (!p->nev) return;
    struct input_event *e = &p->ev[p->nev++];
    memset(e, 0, sizeof *e);
    e->type = EV_SYN;
    e->code = SYN_REPORT;
    if (p->ui_fd >= 0) {
        ssize_t w = write(p->ui_fd, p->ev, sizeof(struct input_event) * (size_t)p->nev);
        if (w < 0 && errno != EAGAIN) LOG("uinput write: %s", strerror(errno));
    } else if (cfg_dry) {
        for (int i = 0; i < p->nev - 1; i++)
            printf("  ev type=%u code=%u value=%d\n", p->ev[i].type, p->ev[i].code, p->ev[i].value);
        printf("  SYN\n");
        fflush(stdout);
    }
    p->nev = 0;
}

static void emit(pad_t *p, int type, int code, int value)
{
    if (p->nev >= EVMAX - 1) flush(p);
    struct input_event *e = &p->ev[p->nev++];
    memset(e, 0, sizeof *e);
    e->type  = (uint16_t)type;
    e->code  = (uint16_t)code;
    e->value = value;
}

static void flush_all(void)
{
    for (int i = 0; i < MAXPADS; i++)
        if (pads[i].active && pads[i].nev) flush(&pads[i]);
}

/* ---- gamepad state ---------------------------------------------------- */
static int conv_axis(uint32_t v)
{
    if (v > AXIS_IN_MAX) v = AXIS_IN_MAX;
    return (int)(((int64_t)v * 65535) / AXIS_IN_MAX) - 32768;
}

static void set_axis(pad_t *p, int slot, int code, int v)
{
    if (p->ax[slot] == v) return;
    p->ax[slot] = v;
    emit(p, EV_ABS, code, v);
}

static void set_trigger(pad_t *p, int which, int v)
{
    if (p->trig[which] == v) return;
    p->trig[which] = v;
    emit(p, EV_ABS, which ? ABS_RZ : ABS_Z, v);
}

static void set_hat(pad_t *p, int x, int y)
{
    if (p->hat_x != x) { p->hat_x = x; emit(p, EV_ABS, ABS_HAT0X, x); }
    if (p->hat_y != y) { p->hat_y = y; emit(p, EV_ABS, ABS_HAT0Y, y); }
}

static void set_button(pad_t *p, uint32_t n, int down)
{
    if (n < 1 || n > NBTN) return;
    int code = btnmap[n];
    if (code == MAP_NONE) return;
    if (code == MAP_LT) { set_trigger(p, 0, down ? 255 : 0); return; }
    if (code == MAP_RT) { set_trigger(p, 1, down ? 255 : 0); return; }
    if (p->key[n] == (uint8_t)down) return;
    p->key[n] = (uint8_t)down;
    emit(p, EV_KEY, code, down);
}

/* POV index -> hat.  Order is the one used by DroidJoy:
 * 0 N, 1 E, 2 S, 3 W, 4 NE, 5 SE, 6 SW, 7 NW, anything else = neutral */
static void set_pov(pad_t *p, uint32_t idx)
{
    static const int8_t hx[8] = { 0,  1, 0, -1,  1, 1, -1, -1 };
    static const int8_t hy[8] = { -1, 0, 1,  0, -1, 1,  1, -1 };
    if (idx < 8) set_hat(p, hx[idx], hy[idx]);
    else         set_hat(p, 0, 0);
}

/* returns 1 if the session must be closed */
static int handle_frame(pad_t *p, const uint8_t *f, int via_tcp)
{
    switch (f[0]) {
    case 'b': set_button(p, be32(f + 1), 1); break;
    case 'f': set_button(p, be32(f + 1), 0); break;
    case 'p': set_pov(p, be32(f + 1)); break;
    case 'o': set_hat(p, 0, 0); break;
    case 'l':
        set_axis(p, 0, ABS_X,  conv_axis(be32(f + 1)));
        set_axis(p, 1, ABS_Y,  conv_axis(be32(f + 5)));
        break;
    case 'r':
        set_axis(p, 2, ABS_RX, conv_axis(be32(f + 1)));
        set_axis(p, 3, ABS_RY, conv_axis(be32(f + 5)));
        break;
    case 'g': set_axis(p, 0, ABS_X, 0);  set_axis(p, 1, ABS_Y, 0);  break;
    case 'h': set_axis(p, 2, ABS_RX, 0); set_axis(p, 3, ABS_RY, 0); break;
    case 'd': if (via_tcp) return 1; break;
    default:  break;
    }
    return 0;
}

/* ---- sessions --------------------------------------------------------- */
static pad_t *find_by_ip(uint32_t ip)
{
    for (int i = 0; i < cfg_maxpads; i++)
        if (pads[i].active && pads[i].ip == ip) return &pads[i];
    return NULL;
}

static void pad_reset_state(pad_t *p)
{
    memset(p->ax, 0, sizeof p->ax);
    memset(p->trig, 0, sizeof p->trig);
    memset(p->key, 0, sizeof p->key);
    p->hat_x = p->hat_y = 0;
    p->nev = 0;
    p->rlen = 0;
}

static void close_session(pad_t *p)
{
    char b[16];
    if (!p->active) return;
    LOG("pad %d: %s disconnected", (int)(p - pads) + 1, ipstr(p->ip, b));
    if (p->tcp_fd >= 0) {
        epoll_ctl(ep, EPOLL_CTL_DEL, p->tcp_fd, NULL);
        close(p->tcp_fd);
        p->tcp_fd = -1;
    }
    if (cfg_persistent && p->ui_fd >= 0) {
        /* keep the virtual device, but release everything */
        pad_reset_state(p);
        emit(p, EV_ABS, ABS_X, 0);  emit(p, EV_ABS, ABS_Y, 0);
        emit(p, EV_ABS, ABS_RX, 0); emit(p, EV_ABS, ABS_RY, 0);
        emit(p, EV_ABS, ABS_Z, 0);  emit(p, EV_ABS, ABS_RZ, 0);
        emit(p, EV_ABS, ABS_HAT0X, 0); emit(p, EV_ABS, ABS_HAT0Y, 0);
        for (int n = 1; n <= NBTN; n++)
            if (btnmap[n] > 0) emit(p, EV_KEY, btnmap[n], 0);
        flush(p);
    } else if (p->ui_fd >= 0) {
        ioctl(p->ui_fd, UI_DEV_DESTROY);
        close(p->ui_fd);
        p->ui_fd = -1;
    }
    p->active = 0;
}

static pad_t *open_session(uint32_t ip, int fd)
{
    char b[16];
    pad_t *p = find_by_ip(ip);
    if (p) close_session(p);                 /* phone reconnecting: replace */
    if (!p) {
        for (int i = 0; i < cfg_maxpads; i++)
            if (!pads[i].active) { p = &pads[i]; break; }
    }
    if (!p) return NULL;
    if (p->ui_fd < 0) {
        int u = uinput_create((int)(p - pads));
        if (u == -2) return NULL;
        p->ui_fd = u;
    }
    pad_reset_state(p);
    p->ip = ip;
    p->tcp_fd = fd;
    p->active = 1;
    LOG("pad %d: %s connected", (int)(p - pads) + 1, ipstr(ip, b));
    return p;
}

/* ---- sockets ---------------------------------------------------------- */
static int make_udp(int port, int reuse)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (reuse) {
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    }
    int prio = 6;
    setsockopt(fd, SOL_SOCKET, SO_PRIORITY, &prio, sizeof prio);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(fd, (struct sockaddr *)&a, sizeof a) < 0) { close(fd); return -1; }
    return fd;
}

static void ep_add(int fd, uint64_t tag)
{
    struct epoll_event e = { .events = EPOLLIN, .data.u64 = tag };
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &e);
}

static void send_reply(uint32_t ip)
{
    static const uint8_t zeros[256];
    struct sockaddr_in a = { .sin_family = AF_INET,
                             .sin_port = htons((uint16_t)(cfg_reply_port ? cfg_reply_port : cfg_port)),
                             .sin_addr.s_addr = ip };
    sendto(s_reply, zeros, sizeof zeros, 0, (struct sockaddr *)&a, sizeof a);
}

static void arm_timer(int ms)
{
    struct itimerspec its = { .it_value = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L } };
    timerfd_settime(s_timer, 0, &its, NULL);
}

/* discovery probe from the phone: "27..." on the broadcast port.
 * Answer 3 times (50 ms apart) with 256 zero bytes to <phone>:<port>. */
static void on_probe(uint32_t ip, const uint8_t *buf, ssize_t n)
{
    if (n < 2 || !isdigit(buf[0]) || !isdigit(buf[1])) return;
    if ((buf[0] - '0') * 10 + (buf[1] - '0') != BCAST_MAGIC) return;

    uint64_t now = now_ns() / 1000000ull;
    for (int i = 0; i < 16; i++)             /* de-bounce: one answer burst per 1.5 s */
        if (last_probe_ip[i] == ip && now - last_probe_ms[i] < 1500) return;
    static int rr;
    last_probe_ip[rr & 15] = ip;
    last_probe_ms[rr & 15] = now;
    rr++;

    send_reply(ip);
    for (int i = 0; i < 16; i++)
        if (pend[i].left == 0) { pend[i].ip = ip; pend[i].left = 2; arm_timer(50); break; }
    char b[16];
    VLOG("discovery probe from %s", ipstr(ip, b));
}

static void on_timer(void)
{
    uint64_t exp;
    int again = 0;
    if (read(s_timer, &exp, sizeof exp) < 0) return;
    for (int i = 0; i < 16; i++) {
        if (pend[i].left > 0) {
            send_reply(pend[i].ip);
            if (--pend[i].left > 0) again = 1;
        }
    }
    if (again) arm_timer(50);
}

static void on_bcast(void)
{
    uint8_t buf[512];
    struct sockaddr_in from;
    socklen_t fl;
    for (;;) {
        fl = sizeof from;
        ssize_t n = recvfrom(s_bcast, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n < 0) break;
        on_probe(from.sin_addr.s_addr, buf, n);
    }
}

static void on_udp(void)
{
    uint8_t buf[2048];
    struct sockaddr_in from;
    socklen_t fl;
    for (;;) {
        fl = sizeof from;
        ssize_t n = recvfrom(s_udp, buf, sizeof buf, 0, (struct sockaddr *)&from, &fl);
        if (n < 0) break;
        if (n < FRAME) continue;
        pad_t *p = find_by_ip(from.sin_addr.s_addr);
        if (!p) continue;
        handle_frame(p, buf, 0);
    }
}

static void on_listen(void)
{
    for (;;) {
        struct sockaddr_in from;
        socklen_t fl = sizeof from;
        int fd = accept4(s_listen, (struct sockaddr *)&from, &fl, SOCK_NONBLOCK | SOCK_CLOEXEC);
        if (fd < 0) break;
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

        pad_t *p = open_session(from.sin_addr.s_addr, fd);
        if (!p) {
            char b[16];
            LOG("rejecting %s: no free pad (max %d)", ipstr(from.sin_addr.s_addr, b), cfg_maxpads);
            close(fd);
            continue;
        }
        ep_add(fd, TAG(K_TCP, p - pads));
    }
}

static void on_tcp(int idx)
{
    pad_t *p = &pads[idx];
    if (!p->active) return;
    int close_it = 0;
    for (;;) {
        ssize_t n = read(p->tcp_fd, p->rbuf + p->rlen, sizeof p->rbuf - (size_t)p->rlen);
        if (n == 0) { close_it = 1; break; }
        if (n < 0) {
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            if (errno == EINTR) continue;
            close_it = 1;
            break;
        }
        p->rlen += (int)n;
        int off = 0;
        while (p->rlen - off >= FRAME) {
            if (handle_frame(p, p->rbuf + off, 1)) { close_it = 1; break; }
            off += FRAME;
        }
        if (off) { memmove(p->rbuf, p->rbuf + off, (size_t)(p->rlen - off)); p->rlen -= off; }
        if (close_it) break;
        if ((size_t)p->rlen >= sizeof p->rbuf) p->rlen = 0;   /* garbage guard */
    }
    flush(p);
    if (close_it) close_session(p);
}

/* ---- config / CLI ----------------------------------------------------- */
static int btn_code(const char *s)
{
    static const struct { const char *n; int c; } t[] = {
        {"A", BTN_A}, {"B", BTN_B}, {"X", BTN_X}, {"Y", BTN_Y}, {"LB", BTN_TL}, {"RB", BTN_TR},
        {"BACK", BTN_SELECT}, {"SELECT", BTN_SELECT}, {"START", BTN_START}, {"GUIDE", BTN_MODE},
        {"L3", BTN_THUMBL}, {"R3", BTN_THUMBR}, {"LT", MAP_LT}, {"RT", MAP_RT}, {"NONE", MAP_NONE},
    };
    for (unsigned i = 0; i < sizeof t / sizeof *t; i++)
        if (!strcasecmp(s, t[i].n)) return t[i].c;
    return -99;
}

static void conf_line(char *k, char *v)
{
    if (!strcmp(k, "port")) cfg_port = atoi(v);
    else if (!strcmp(k, "broadcast_port")) cfg_bport = atoi(v);
    else if (!strcmp(k, "reply_port")) cfg_reply_port = atoi(v);
    else if (!strcmp(k, "max_pads")) { cfg_maxpads = atoi(v); if (cfg_maxpads < 1) cfg_maxpads = 1; if (cfg_maxpads > MAXPADS) cfg_maxpads = MAXPADS; }
    else if (!strcmp(k, "name")) snprintf(cfg_name, sizeof cfg_name, "%s", v);
    else if (!strcmp(k, "persistent")) cfg_persistent = atoi(v);
    else if (!strncmp(k, "btn.", 4)) {
        int n = atoi(k + 4), c = btn_code(v);
        if (n >= 1 && n <= NBTN && c != -99) btnmap[n] = c;
        else LOG("config: bad mapping %s=%s", k, v);
    }
}

static void load_conf(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f) { LOG("cannot read config %s: %s", path, strerror(errno)); return; }
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char *s = line;
        while (isspace((unsigned char)*s)) s++;
        if (*s == '#' || *s == 0) continue;
        char *eq = strchr(s, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = s, *v = eq + 1;
        for (char *e = k + strlen(k); e > k && isspace((unsigned char)e[-1]); ) *--e = 0;
        while (isspace((unsigned char)*v)) v++;
        for (char *e = v + strlen(v); e > v && isspace((unsigned char)e[-1]); ) *--e = 0;
        conf_line(k, v);
    }
    fclose(f);
}

static void usage(const char *a0)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  -c FILE   config file (default: /etc/droidjoy/droidjoy.conf if it exists)\n"
        "  -p PORT   TCP+UDP connection port   (default 4268)\n"
        "  -b PORT   UDP discovery port        (default 4269)\n"
        "  -n N      max simultaneous phones 1..4 (default 4)\n"
        "  -P        persistent: create all virtual pads at start, keep them\n"
        "  -r        realtime: SCHED_FIFO prio 10 + mlockall (needs rtprio rights)\n"
        "  -s        print latency stats every 10 s (recv wakeup -> uinput written)\n"
        "  -d        dry run: no uinput, print events (for testing)\n"
        "  -v        verbose\n", a0);
}

int main(int argc, char **argv)
{
    const char *conf = NULL;
    int opt;
    /* two passes: config first, CLI overrides */
    for (int i = 1; i < argc - 1; i++)
        if (!strcmp(argv[i], "-c")) conf = argv[i + 1];
    if (conf) load_conf(conf);
    else if (access("/etc/droidjoy/droidjoy.conf", R_OK) == 0) load_conf("/etc/droidjoy/droidjoy.conf");

    while ((opt = getopt(argc, argv, "c:p:b:n:R:Prsdvh")) != -1) {
        switch (opt) {
        case 'c': break;
        case 'p': cfg_port = atoi(optarg); break;
        case 'b': cfg_bport = atoi(optarg); break;
        case 'R': cfg_reply_port = atoi(optarg); break;   /* testing only */
        case 'n': cfg_maxpads = atoi(optarg); break;
        case 'P': cfg_persistent = 1; break;
        case 'r': cfg_rt = 1; break;
        case 's': cfg_stats = 1; break;
        case 'd': cfg_dry = 1; break;
        case 'v': cfg_verbose = 1; break;
        default: usage(argv[0]); return 2;
        }
    }
    if (cfg_maxpads < 1) cfg_maxpads = 1;
    if (cfg_maxpads > MAXPADS) cfg_maxpads = MAXPADS;

    setvbuf(stderr, NULL, _IOLBF, 0);
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    signal(SIGPIPE, SIG_IGN);

    for (int i = 0; i < MAXPADS; i++) { pads[i].tcp_fd = -1; pads[i].ui_fd = -1; }

    if (cfg_rt) {
        struct sched_param sp = { .sched_priority = 10 };
        if (sched_setscheduler(0, SCHED_FIFO, &sp) < 0) LOG("SCHED_FIFO failed: %s", strerror(errno));
        if (mlockall(MCL_CURRENT | MCL_FUTURE) < 0)      LOG("mlockall failed: %s", strerror(errno));
    }

    ep = epoll_create1(EPOLL_CLOEXEC);
    s_bcast = make_udp(cfg_bport, 1);
    s_udp   = make_udp(cfg_port, 1);
    s_reply = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    s_timer = timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
    s_listen = socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (s_bcast < 0 || s_udp < 0 || s_listen < 0 || s_reply < 0 || s_timer < 0) {
        LOG("socket setup failed: %s", strerror(errno));
        return 1;
    }
    int one = 1;
    setsockopt(s_listen, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(s_listen, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons((uint16_t)cfg_port),
                             .sin_addr.s_addr = htonl(INADDR_ANY) };
    if (bind(s_listen, (struct sockaddr *)&a, sizeof a) < 0 || listen(s_listen, 8) < 0) {
        LOG("cannot listen on tcp/%d: %s", cfg_port, strerror(errno));
        return 1;
    }
    ep_add(s_bcast, TAG(K_BCAST, 0));
    ep_add(s_udp, TAG(K_UDP, 0));
    ep_add(s_listen, TAG(K_LISTEN, 0));
    ep_add(s_timer, TAG(K_TIMER, 0));

    if (cfg_persistent && !cfg_dry) {
        for (int i = 0; i < cfg_maxpads; i++) {
            int u = uinput_create(i);
            if (u == -2) return 1;
            pads[i].ui_fd = u;
        }
    }

    LOG("droidjoyd ready: tcp+udp/%d, discovery udp/%d, up to %d pad(s)%s%s",
        cfg_port, cfg_bport, cfg_maxpads, cfg_dry ? " [dry-run]" : "", cfg_rt ? " [rt]" : "");

    struct epoll_event evs[16];
    uint64_t last_stat = now_ns();
    while (!stop_flag) {
        int n = epoll_wait(ep, evs, 16, cfg_stats ? 1000 : -1);
        uint64_t t0 = now_ns();
        for (int i = 0; i < n; i++) {
            uint32_t kind = (uint32_t)(evs[i].data.u64 >> 32);
            uint32_t idx  = (uint32_t)evs[i].data.u64;
            switch (kind) {
            case K_UDP:    on_udp(); break;
            case K_TCP:    on_tcp((int)idx); break;
            case K_LISTEN: on_listen(); break;
            case K_BCAST:  on_bcast(); break;
            case K_TIMER:  on_timer(); break;
            }
        }
        if (n > 0) {
            flush_all();
            if (cfg_stats) {
                uint64_t d = now_ns() - t0;
                st_n++; st_sum_ns += d;
                if (d > st_max_ns) st_max_ns = d;
            }
        }
        if (cfg_stats && now_ns() - last_stat > 10000000000ull) {
            if (st_n) LOG("stats: %llu wakeups, avg %.1f us, max %.1f us (wakeup->uinput written)",
                          (unsigned long long)st_n, st_sum_ns / 1000.0 / (double)st_n, st_max_ns / 1000.0);
            st_n = st_sum_ns = st_max_ns = 0;
            last_stat = now_ns();
        }
    }

    for (int i = 0; i < MAXPADS; i++) {
        if (pads[i].active) { int keep = cfg_persistent; cfg_persistent = 0; close_session(&pads[i]); cfg_persistent = keep; }
        if (pads[i].ui_fd >= 0) { ioctl(pads[i].ui_fd, UI_DEV_DESTROY); close(pads[i].ui_fd); }
    }
    LOG("bye");
    return 0;
}

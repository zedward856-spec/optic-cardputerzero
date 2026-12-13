// optic-cardputerzero-wifiscan: the one privileged piece of Optic Suite's Analyser page.
//
// It makes a USB Wi-Fi adapter listen (monitor mode), hops channels, and writes what it hears
// to its standard output as small records; when it ends, for whatever reason, it puts the
// adapter back as it was and hands it back to NetworkManager.
//
// How it listens: the adapter's own interface is taken from NetworkManager and set down, and a
// second, monitor-only interface ("optmon0") is added on the same radio; that one is removed
// again at the end. (With the rtw89 USB driver, turning the adapter's own interface into a
// monitor leaves the radio deaf on every channel but the last one it was connected on.) A
// driver that can't add an interface gets its own interface switched to monitor and back.
//
// What it does not do, by construction:
//   - it never sends: the packet socket is only ever read (there is no send call in this file)
//   - it never writes a capture: there is no file output at all
//   - it passes on whole frames only for beacons and probe responses (what a network says about
//     itself); of every other frame at most the radio's notes and the 24-byte 802.11 header
//     (kind and addresses) leave this program; control frames are only counted
//   - it only works on a USB adapter: the built-in radio is refused
//
//   optic-cardputerzero-wifiscan run <iface> [seconds]   capture until stdin closes, a signal, or the time is up
//   optic-cardputerzero-wifiscan restore <iface>         put an adapter left in monitor mode back
//   optic-cardputerzero-wifiscan check                   exit 0 when run with admin rights
//   sudo optic-cardputerzero-wifiscan --allow            let this user run it without a password from now on
//   sudo optic-cardputerzero-wifiscan --forbid           take that back
//
// Records on stdout: 1 byte kind, 2 bytes length (little endian), then that many bytes.
//   'F' a frame (radiotap header + 802.11, cut as said above)
//   'C' the channel now listened on: u16 channel, u16 MHz
//   'K' u32: control frames counted since the last 'K'
//   'S' a state word ("monitor", "restored"),  'E' an error line
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <arpa/inet.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

#include <linux/genetlink.h>
#include <linux/if_ether.h>
#include <linux/if_packet.h>
#include <linux/netlink.h>
#include <linux/nl80211.h>

#define SUDOERS_FILE "/etc/sudoers.d/optic-cardputerzero-wifiscan"

#define MON_NAME "optmon0"

static char g_if[IFNAMSIZ];          // the adapter's own interface
static char g_cap[IFNAMSIZ];         // the one listened on: MON_NAME, or the adapter's own
static int g_ifindex = 0, g_capindex = 0;
static int g_changed = 0;            // the adapter was touched: restore it on the way out
static int g_own_type = 0;           // the adapter's own interface was switched to monitor
static volatile sig_atomic_t g_stop = 0;
static int g_nl = -1, g_family = -1;
static uint32_t g_seq = 1;

// ------------------------------------------------------------------ output
static unsigned char g_out[32768];
static size_t g_out_n = 0;
static int g_out_dead = 0;

static void out_flush(void) {
    size_t at = 0;
    while (at < g_out_n && !g_out_dead) {
        ssize_t w = write(STDOUT_FILENO, g_out + at, g_out_n - at);
        if (w < 0) {
            if (errno == EINTR) continue;
            g_out_dead = 1;   // the reader is gone
            g_stop = 1;
            break;
        }
        at += (size_t)w;
    }
    g_out_n = 0;
}

static void emit(char kind, const void* data, size_t len) {
    if (len > 4000) len = 4000;
    if (g_out_n + 3 + len > sizeof g_out) out_flush();
    g_out[g_out_n++] = (unsigned char)kind;
    g_out[g_out_n++] = (unsigned char)(len & 0xFF);
    g_out[g_out_n++] = (unsigned char)(len >> 8);
    memcpy(g_out + g_out_n, data, len);
    g_out_n += len;
}

static void emit_text(char kind, const char* s) {
    emit(kind, s, strlen(s));
    out_flush();
}

static int64_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void nap_ms(int ms) {
    struct timespec ts = {ms / 1000, (ms % 1000) * 1000000L};
    nanosleep(&ts, NULL);
}

// ------------------------------------------------------------------ which adapter
// A wireless interface on the USB bus, and nothing else: the built-in radio (SDIO / PCI /
// platform) is the device's own connection and is never touched.
static int iface_ok(const char* ifn, const char** why) {
    size_t n = strlen(ifn);
    if (n == 0 || n >= IFNAMSIZ) { *why = "not an interface name"; return 0; }
    for (size_t i = 0; i < n; ++i) {
        char c = ifn[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            *why = "not an interface name";
            return 0;
        }
    }
    char path[128], real[PATH_MAX];
    snprintf(path, sizeof path, "/sys/class/net/%s/phy80211", ifn);
    if (access(path, F_OK) != 0) { *why = "not a Wi-Fi interface"; return 0; }
    snprintf(path, sizeof path, "/sys/class/net/%s/device/subsystem", ifn);
    if (!realpath(path, real)) { *why = "can't tell what the interface is on"; return 0; }
    const char* base = strrchr(real, '/');
    if (!base || strcmp(base + 1, "usb") != 0) { *why = "not a USB adapter: the built-in radio is left alone"; return 0; }
    return 1;
}

static int iface_is_monitor(const char* ifn) {
    char path[128], buf[16] = {0};
    snprintf(path, sizeof path, "/sys/class/net/%s/type", ifn);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    ssize_t r = read(fd, buf, sizeof buf - 1);
    close(fd);
    return r > 0 && atoi(buf) == 803;   // ARPHRD_IEEE80211_RADIOTAP
}

// ------------------------------------------------------------------ small tools
static int run_quiet(const char* const argv[], int wait_s) {
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        int nul = open("/dev/null", O_RDWR);
        if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
        signal(SIGTERM, SIG_DFL);
        signal(SIGINT, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        execv(argv[0], (char* const*)argv);
        _exit(127);
    }
    int st = 0;
    for (int i = 0; i < wait_s * 20; ++i) {
        pid_t r = waitpid(pid, &st, WNOHANG);
        if (r == pid) return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
        if (r < 0 && errno != EINTR) return -1;
        nap_ms(50);
    }
    kill(pid, SIGKILL);
    waitpid(pid, &st, 0);
    return -1;
}

static const char* nmcli_path(void) {
    static const char* const places[] = {"/usr/bin/nmcli", "/bin/nmcli", "/usr/local/bin/nmcli"};
    for (size_t i = 0; i < sizeof places / sizeof places[0]; ++i)
        if (access(places[i], X_OK) == 0) return places[i];
    return NULL;
}

static void nm_managed(int yes) {
    const char* nm = nmcli_path();
    if (!nm) return;
    const char* const argv[] = {nm, "device", "set", g_if, "managed", yes ? "yes" : "no", NULL};
    run_quiet(argv, 10);
}

static int link_set(const char* ifn, int up) {
    int s = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (s < 0) return -errno;
    struct ifreq ifr;
    memset(&ifr, 0, sizeof ifr);
    snprintf(ifr.ifr_name, IFNAMSIZ, "%s", ifn);
    int r = 0;
    if (ioctl(s, SIOCGIFFLAGS, &ifr) < 0) r = -errno;
    else {
        if (up) ifr.ifr_flags |= IFF_UP; else ifr.ifr_flags &= ~IFF_UP;
        if (ioctl(s, SIOCSIFFLAGS, &ifr) < 0) r = -errno;
    }
    close(s);
    return r;
}

// ------------------------------------------------------------------ nl80211, by hand
struct nlreq {
    struct nlmsghdr n;
    struct genlmsghdr g;
    char attrs[256];
};

static void req_init(struct nlreq* r, int type, int cmd) {
    memset(r, 0, sizeof *r);
    r->n.nlmsg_len = NLMSG_LENGTH(GENL_HDRLEN);
    r->n.nlmsg_type = (uint16_t)type;
    r->n.nlmsg_flags = NLM_F_REQUEST | NLM_F_ACK;
    r->g.cmd = (uint8_t)cmd;
    r->g.version = 1;
}

static void req_put(struct nlreq* r, int type, const void* data, size_t len) {
    struct nlattr* a = (struct nlattr*)((char*)r + NLMSG_ALIGN(r->n.nlmsg_len));
    if (NLMSG_ALIGN(r->n.nlmsg_len) + NLA_ALIGN(NLA_HDRLEN + len) > sizeof *r) return;
    a->nla_type = (uint16_t)type;
    a->nla_len = (uint16_t)(NLA_HDRLEN + len);
    memcpy((char*)a + NLA_HDRLEN, data, len);
    r->n.nlmsg_len = (uint32_t)(NLMSG_ALIGN(r->n.nlmsg_len) + NLA_ALIGN(a->nla_len));
}

// Sends the request and waits for the kernel's answer: 0 or -errno. [family] gets the id
// from a "which family" answer.
static int req_talk(struct nlreq* r, int* family) {
    r->n.nlmsg_seq = ++g_seq;
    if (send(g_nl, r, r->n.nlmsg_len, 0) < 0) return -errno;
    char buf[8192];
    for (int tries = 0; tries < 16; ++tries) {
        ssize_t got = recv(g_nl, buf, sizeof buf, 0);
        if (got < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        unsigned left = (unsigned)got;
        for (struct nlmsghdr* h = (struct nlmsghdr*)buf; NLMSG_OK(h, left); h = NLMSG_NEXT(h, left)) {
            if (h->nlmsg_seq != g_seq) continue;
            if (h->nlmsg_type == NLMSG_ERROR) return ((struct nlmsgerr*)NLMSG_DATA(h))->error;
            if (family && h->nlmsg_len >= NLMSG_LENGTH(GENL_HDRLEN)) {
                int alen = (int)h->nlmsg_len - (int)NLMSG_LENGTH(GENL_HDRLEN);
                struct nlattr* a = (struct nlattr*)((char*)NLMSG_DATA(h) + GENL_HDRLEN);
                while (alen >= (int)NLA_HDRLEN && a->nla_len >= NLA_HDRLEN && (int)a->nla_len <= alen) {
                    if (a->nla_type == CTRL_ATTR_FAMILY_ID && a->nla_len >= NLA_HDRLEN + 2)
                        *family = *(uint16_t*)((char*)a + NLA_HDRLEN);
                    alen -= (int)NLA_ALIGN(a->nla_len);
                    a = (struct nlattr*)((char*)a + NLA_ALIGN(a->nla_len));
                }
            }
        }
    }
    return -ETIMEDOUT;
}

static int nl_open(void) {
    if (g_nl >= 0) return 0;
    g_nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_GENERIC);
    if (g_nl < 0) return -errno;
    struct sockaddr_nl sa;
    memset(&sa, 0, sizeof sa);
    sa.nl_family = AF_NETLINK;
    if (bind(g_nl, (struct sockaddr*)&sa, sizeof sa) < 0) return -errno;
    struct timeval tv = {3, 0};
    setsockopt(g_nl, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    struct nlreq r;
    req_init(&r, GENL_ID_CTRL, CTRL_CMD_GETFAMILY);
    req_put(&r, CTRL_ATTR_FAMILY_NAME, "nl80211", 8);
    int e = req_talk(&r, &g_family);
    if (e < 0) return e;
    return g_family > 0 ? 0 : -ENOENT;
}

static int wifi_set_type(uint32_t iftype) {
    struct nlreq r;
    uint32_t idx = (uint32_t)g_ifindex;
    req_init(&r, g_family, NL80211_CMD_SET_INTERFACE);
    req_put(&r, NL80211_ATTR_IFINDEX, &idx, 4);
    req_put(&r, NL80211_ATTR_IFTYPE, &iftype, 4);
    return req_talk(&r, NULL);
}

// The monitor-only interface on the adapter's radio; 0 or -errno.
static int wifi_add_monitor(void) {
    char path[128], buf[16] = {0};
    snprintf(path, sizeof path, "/sys/class/net/%s/phy80211/index", g_if);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -errno;
    ssize_t got = read(fd, buf, sizeof buf - 1);
    close(fd);
    if (got <= 0) return -EIO;
    struct nlreq r;
    uint32_t phy = (uint32_t)atoi(buf), type = NL80211_IFTYPE_MONITOR;
    req_init(&r, g_family, NL80211_CMD_NEW_INTERFACE);
    req_put(&r, NL80211_ATTR_WIPHY, &phy, 4);
    req_put(&r, NL80211_ATTR_IFNAME, MON_NAME, sizeof MON_NAME);
    req_put(&r, NL80211_ATTR_IFTYPE, &type, 4);
    return req_talk(&r, NULL);
}

// Removes the monitor-only interface, if there is one and it is on this adapter's radio.
static void wifi_del_monitor(void) {
    char a[PATH_MAX], b[PATH_MAX], path[128];
    if (!realpath("/sys/class/net/" MON_NAME "/phy80211", a)) return;
    snprintf(path, sizeof path, "/sys/class/net/%s/phy80211", g_if);
    if (!realpath(path, b) || strcmp(a, b) != 0) return;
    uint32_t idx = if_nametoindex(MON_NAME);
    if (!idx) return;
    link_set(MON_NAME, 0);
    struct nlreq r;
    req_init(&r, g_family, NL80211_CMD_DEL_INTERFACE);
    req_put(&r, NL80211_ATTR_IFINDEX, &idx, 4);
    req_talk(&r, NULL);
}

static int wifi_set_freq(uint32_t mhz) {
    struct nlreq r;
    uint32_t idx = (uint32_t)g_capindex, ht20 = NL80211_CHAN_HT20;
    req_init(&r, g_family, NL80211_CMD_SET_WIPHY);
    req_put(&r, NL80211_ATTR_IFINDEX, &idx, 4);
    req_put(&r, NL80211_ATTR_WIPHY_FREQ, &mhz, 4);
    req_put(&r, NL80211_ATTR_WIPHY_CHANNEL_TYPE, &ht20, 4);
    return req_talk(&r, NULL);
}

// ------------------------------------------------------------------ there and back
// Managed mode again, and NetworkManager's again. Safe to call twice, and from a signal
// handler (system calls only, plus a fork for nmcli).
static void restore_iface(void) {
    if (!g_changed) return;
    g_changed = 0;
    int e = nl_open();
    if (e == 0) wifi_del_monitor();
    if (g_own_type || iface_is_monitor(g_if)) {
        link_set(g_if, 0);
        e = -1;
        if (nl_open() == 0) {
            for (int i = 0; i < 3 && e != 0; ++i) {
                e = wifi_set_type(NL80211_IFTYPE_STATION);
                if (e != 0) nap_ms(200);
            }
        }
        g_own_type = 0;
    }
    link_set(g_if, 1);
    nm_managed(1);
    if (e != 0 || iface_is_monitor(g_if) || access("/sys/class/net/" MON_NAME, F_OK) == 0)
        emit_text('E', "could not put the adapter back as it was");
    else emit_text('S', "restored");
}

static void on_stop(int sig) {
    (void)sig;
    g_stop = 1;
}

static void on_crash(int sig) {
    restore_iface();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void set_signals(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_stop;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGQUIT, &sa, NULL);
    sa.sa_handler = on_crash;
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGABRT, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);
    prctl(PR_SET_PDEATHSIG, SIGTERM);   // whoever started this is gone: stop
}

static int to_monitor(void) {
    g_changed = 1;
    nm_managed(0);
    for (int i = 0; i < 30 && !g_stop; ++i) nap_ms(50);   // NetworkManager lets go of it
    int e = link_set(g_if, 0);
    if (e < 0) return e;
    wifi_del_monitor();   // one left behind by a run that was killed
    if (wifi_add_monitor() == 0 && (g_capindex = (int)if_nametoindex(MON_NAME)) > 0) {
        snprintf(g_cap, sizeof g_cap, "%s", MON_NAME);
        return link_set(g_cap, 1);
    }
    // this driver adds no interfaces: the adapter's own one becomes the monitor
    g_own_type = 1;
    e = wifi_set_type(NL80211_IFTYPE_MONITOR);
    if (e < 0) return e;
    snprintf(g_cap, sizeof g_cap, "%s", g_if);
    g_capindex = g_ifindex;
    return link_set(g_if, 1);
}

// ------------------------------------------------------------------ capture
static const uint16_t kChannels[] = {1,  6,  11, 2,  7,  12,  3,   8,   13,  4,   9,   5,   10,
                                     36, 40, 44, 48, 52, 56,  60,  64,  100, 104, 108, 112, 116,
                                     120, 124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165};
#define N_CHANNELS ((int)(sizeof kChannels / sizeof kChannels[0]))
#ifndef DWELL_MS
#define DWELL_MS 200
#endif
#define FLUSH_MS 100

static int capture(int seconds) {
    int fd = socket(AF_PACKET, SOCK_RAW | SOCK_CLOEXEC, htons(ETH_P_ALL));
    if (fd < 0) { emit_text('E', "can't open the capture socket"); return 5; }
    struct sockaddr_ll ll;
    memset(&ll, 0, sizeof ll);
    ll.sll_family = AF_PACKET;
    ll.sll_protocol = htons(ETH_P_ALL);
    ll.sll_ifindex = g_capindex;
    if (bind(fd, (struct sockaddr*)&ll, sizeof ll) < 0) { emit_text('E', "can't listen on the adapter"); close(fd); return 5; }
    emit_text('S', "monitor");

    char dead[N_CHANNELS];
    memset(dead, 0, sizeof dead);
    int ci = -1, alive = N_CHANNELS, in_open = 1;
    uint32_t control = 0;
    const int64_t t0 = now_ms();
    int64_t hop_at = 0, flush_at = t0 + FLUSH_MS;
    unsigned char buf[2400];

    while (!g_stop) {
        int64_t now = now_ms();
        if (seconds > 0 && now - t0 >= (int64_t)seconds * 1000) break;
        if (now >= hop_at && alive > 0) {
            for (int tries = 0; tries < N_CHANNELS; ++tries) {
                ci = (ci + 1) % N_CHANNELS;
                if (dead[ci]) continue;
                const uint16_t ch = kChannels[ci];
                const uint16_t mhz = (uint16_t)(ch <= 13 ? 2407 + 5 * ch : 5000 + 5 * ch);
                if (wifi_set_freq(mhz) == 0) {
                    const unsigned char rec[4] = {(unsigned char)(ch & 0xFF), (unsigned char)(ch >> 8),
                                                  (unsigned char)(mhz & 0xFF), (unsigned char)(mhz >> 8)};
                    emit('C', rec, 4);
                    break;
                }
                dead[ci] = 1;   // not allowed here, or not one the adapter has
                if (--alive == 0) { emit_text('E', "the adapter won't change channel: listening where it is"); break; }
            }
            now = now_ms();
            hop_at = now + DWELL_MS;
        }
        if (now >= flush_at) {
            if (control) {
                const unsigned char rec[4] = {(unsigned char)control, (unsigned char)(control >> 8),
                                              (unsigned char)(control >> 16), (unsigned char)(control >> 24)};
                emit('K', rec, 4);
                control = 0;
            }
            out_flush();
            flush_at = now + FLUSH_MS;
        }
        int64_t until = flush_at;
        if (alive > 0 && hop_at < until) until = hop_at;
        int wait = (int)(until - now);
        if (wait < 1) wait = 1;
        struct pollfd p[2] = {{fd, POLLIN, 0}, {STDIN_FILENO, POLLIN, 0}};
        int pr = poll(p, in_open ? 2 : 1, wait);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (in_open && (p[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL))) {
            char junk[64];
            ssize_t r = read(STDIN_FILENO, junk, sizeof junk);
            if (r == 0 || (r < 0 && errno != EINTR && errno != EAGAIN)) break;   // the app let go: stop
            if (r > 0 && memchr(junk, 'q', (size_t)r)) break;
        }
        if (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) { emit_text('E', "the adapter went away"); break; }
        if (!(p[0].revents & POLLIN)) continue;
        for (int burst = 0; burst < 64; ++burst) {
            struct sockaddr_ll from;
            socklen_t fl = sizeof from;
            ssize_t n = recvfrom(fd, buf, sizeof buf, MSG_DONTWAIT | MSG_TRUNC, (struct sockaddr*)&from, &fl);
            if (n < 0) break;
            if (from.sll_pkttype == PACKET_OUTGOING) continue;
            if ((size_t)n > sizeof buf) n = sizeof buf;
            if (n < 12) continue;
            const size_t rt = (size_t)buf[2] | ((size_t)buf[3] << 8);
            if (buf[0] != 0 || rt < 8 || rt > 256 || rt + 2 > (size_t)n) continue;
            const unsigned type = (buf[rt] >> 2) & 3, sub = buf[rt] >> 4;
            if (type == 1) { ++control; continue; }
            size_t keep = (size_t)n;
            const int says_network = type == 0 && (sub == 8 || sub == 5);   // beacon, probe response
            if (!says_network && keep > rt + 24) keep = rt + 24;
            emit('F', buf, keep);
        }
    }
    close(fd);
    return 0;
}

// ------------------------------------------------------------------ --allow / --forbid
// A rule for one user and this one program. Refused unless the program is root's and nobody
// else can change it (or the rule would hand out root).
static int path_is_roots(const char* path) {
    char p[PATH_MAX];
    snprintf(p, sizeof p, "%s", path);
    for (;;) {
        struct stat st;
        if (stat(p, &st) != 0) return 0;
        if (st.st_uid != 0 || (st.st_mode & (S_IWGRP | S_IWOTH))) return 0;
        char* slash = strrchr(p, '/');
        if (!slash) return 0;
        if (slash == p) {
            if (p[1] == 0) return 1;
            p[1] = 0;
        } else {
            *slash = 0;
        }
    }
}

static int allow(const char* user) {
    if (!user || !*user) { fprintf(stderr, "Run it as: sudo optic-cardputerzero-wifiscan --allow\n"); return 2; }
    for (const char* c = user; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || *c == '_' || *c == '-' || *c == '.')) {
            fprintf(stderr, "Odd user name: not writing a rule for it.\n");
            return 2;
        }
    }
    if (!getpwnam(user)) { fprintf(stderr, "No user called %s.\n", user); return 2; }
    char self[PATH_MAX];
    if (!realpath("/proc/self/exe", self)) { perror("optic-cardputerzero-wifiscan"); return 2; }
    for (const char* c = self; *c; ++c) {
        if (!((*c >= 'a' && *c <= 'z') || (*c >= 'A' && *c <= 'Z') || (*c >= '0' && *c <= '9') || strchr("/_-.+", *c))) {
            fprintf(stderr, "This program's path has characters a sudo rule can't hold: %s\n", self);
            return 2;
        }
    }
    if (!path_is_roots(self)) {
        fprintf(stderr, "%s (or a folder above it) can be changed by someone other than root,\n"
                        "so a no-password rule for it would not be safe. Install the package and use its copy.\n", self);
        return 2;
    }
    const char* tmp = SUDOERS_FILE ".tmp";
    unlink(tmp);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0440);
    if (fd < 0) { perror(tmp); return 2; }
    char line[PATH_MAX + 256];
    int n = snprintf(line, sizeof line,
                     "# Optic Suite's Wi-Fi analyser: %s may start its capture helper without a password.\n"
                     "# Written by `optic-cardputerzero-wifiscan --allow`; `sudo optic-cardputerzero-wifiscan --forbid` removes it.\n"
                     "%s ALL=(root) NOPASSWD: %s\n", user, user, self);
    if (write(fd, line, (size_t)n) != n) { perror(tmp); close(fd); unlink(tmp); return 2; }
    fchmod(fd, 0440);
    close(fd);
    const char* visudo = access("/usr/sbin/visudo", X_OK) == 0 ? "/usr/sbin/visudo" : "/sbin/visudo";
    const char* const check[] = {visudo, "-c", "-f", tmp, NULL};
    if (run_quiet(check, 10) != 0) {
        unlink(tmp);
        fprintf(stderr, "visudo did not accept the rule: nothing was changed.\n");
        return 2;
    }
    if (rename(tmp, SUDOERS_FILE) != 0) { perror(SUDOERS_FILE); unlink(tmp); return 2; }
    printf("Done: %s can now use the Analyser page. (sudo optic-cardputerzero-wifiscan --forbid takes it back.)\n", user);
    return 0;
}

int main(int argc, char** argv) {
    const char* cmd = argc > 1 ? argv[1] : "";
    if (strcmp(cmd, "check") == 0) return geteuid() == 0 ? 0 : 1;
    if (strcmp(cmd, "--allow") == 0 || strcmp(cmd, "--forbid") == 0) {
        if (geteuid() != 0) { fprintf(stderr, "Needs admin rights: sudo optic-cardputerzero-wifiscan %s\n", cmd); return 1; }
        if (strcmp(cmd, "--forbid") == 0) {
            if (unlink(SUDOERS_FILE) != 0 && errno != ENOENT) { perror(SUDOERS_FILE); return 2; }
            printf("Done: the Analyser page will ask for admin rights again.\n");
            return 0;
        }
        return allow(argc > 2 ? argv[2] : getenv("SUDO_USER"));
    }
    const int run = strcmp(cmd, "run") == 0, restore = strcmp(cmd, "restore") == 0;
    if ((!run && !restore) || argc < 3) {
        fprintf(stderr, "optic-cardputerzero-wifiscan: the capture helper of Optic Suite's Analyser page (listens only).\n"
                        "  sudo optic-cardputerzero-wifiscan --allow    let your user start it without a password\n"
                        "  sudo optic-cardputerzero-wifiscan --forbid   take that back\n");
        return 2;
    }
    if (geteuid() != 0) { emit_text('E', "needs admin rights"); return 1; }
    const char* why = "";
    if (!iface_ok(argv[2], &why)) { emit_text('E', why); return 3; }
    snprintf(g_if, sizeof g_if, "%s", argv[2]);
    g_ifindex = (int)if_nametoindex(g_if);
    if (g_ifindex <= 0) { emit_text('E', "no such interface"); return 3; }
    set_signals();
    if (nl_open() != 0) { emit_text('E', "can't talk to the Wi-Fi driver"); return 4; }

    if (restore) {
        if (!iface_is_monitor(g_if) && access("/sys/class/net/" MON_NAME, F_OK) != 0) return 0;   // nothing to put back
        g_changed = 1;
        restore_iface();
        return iface_is_monitor(g_if) || access("/sys/class/net/" MON_NAME, F_OK) == 0 ? 4 : 0;
    }

    int seconds = argc > 3 ? atoi(argv[3]) : 0;
    if (seconds < 0 || seconds > 86400) seconds = 0;
    int rc = 0;
    if (to_monitor() < 0 || !iface_is_monitor(g_cap)) {
        emit_text('E', "the adapter did not go into monitor mode");
        rc = 4;
    } else if (!g_stop) {
        rc = capture(seconds);
    }
    out_flush();
    restore_iface();
    out_flush();
    return rc;
}

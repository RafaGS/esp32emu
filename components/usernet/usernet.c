/*
 * usernet (usernet.h): the guest's Ethernet frames against the host's
 * sockets. From the RFCs: Ethernet II framing and ARP (RFC 826), IPv4 (791),
 * ICMP echo (792), UDP (768), TCP (793; RFC 1122's host requirements where
 * they matter here: an MSS option, ACKs for every data segment, a zero
 * window probed), RIP version 1 (1058) for the default route.
 *
 * TCP toward the guest is go-back-N: the bytes the host sent and the guest
 * hasn't acknowledged stay in the connection's buffer, and after a timeout
 * (from 300 ms, doubling to 4 s) everything from the first unacknowledged
 * byte goes again. From the guest, a segment is taken only in order and only
 * as far as the host's socket takes it at once; the ACK then says how far,
 * and the guest's own retransmission brings the rest.
 */
#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>
#include "usernet.h"

#ifdef ESP_PLATFORM
#include "lwip/sockets.h"
#include <sys/poll.h>
#elif defined(_WIN32)
/* Winsock (sdlemu's Windows builds; its runtime has called WSAStartup): a
 * socket kept in an int as on the others (Windows' handles fit 32 bits)
 */
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#define poll WSAPoll
typedef ULONG nfds_t;
#define SHUT_WR SD_SEND
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#endif

/* A socket's close and its last error (Winsock's own on Windows: no errno,
 * a would-block connect is WSAEWOULDBLOCK)
 */
#ifdef _WIN32
static void sock_close(int fd)
{
    closesocket((SOCKET)fd);
}

static int sock_errno(void)
{
    int e = WSAGetLastError();
    return e == WSAEWOULDBLOCK ? EWOULDBLOCK : e == WSAEINPROGRESS ? EINPROGRESS : e == WSAEINTR ? EINTR : EIO;
}
#define SOCK_IN_PROGRESS(e) ((e) == EINPROGRESS || (e) == EWOULDBLOCK)
#else
#define sock_close close
#define sock_errno() errno
#define SOCK_IN_PROGRESS(e) ((e) == EINPROGRESS)
#endif

#ifndef MSG_NOSIGNAL
#define MSG_NOSIGNAL 0
#endif
#ifndef MSG_DONTWAIT
#define MSG_DONTWAIT 0
#endif

#define QUEUE       128             /* frames waiting for the guest */
#define TCP_CONNS   64
#define UDP_FLOWS   32
#define TCP_BUF     (64 * 1024)     /* the host's bytes the guest hasn't acknowledged, at most */
#define TCP_WINDOW  32768           /* the window we offer the guest */
#define OUR_MSS     1460
#define RTO_MIN     300
#define RTO_MAX     4000
#define TCP_RETRIES 12
#define LINGER_MS   2000            /* a closed connection answers the guest's late FIN */
#define UDP_IDLE_MS 60000
#define RIP_EVERY   30000
#define PORT_FIRST  40000           /* forwards' connections come from .2, these ports */

enum { T_FREE, T_CONNECTING, T_SYN_RCVD, T_SYN_SENT, T_ESTABLISHED, T_LINGER };
enum { F_FIN = 0x01, F_SYN = 0x02, F_RST = 0x04, F_PSH = 0x08, F_ACK = 0x10 };

typedef struct {
    uint8_t state;
    bool inbound;                   /* a forward's (our SYN to the guest) */
    bool host_eof;                  /* the host's side closed: a FIN after its data */
    bool fin_sent, guest_fin;
    int fd;
    uint32_t raddr;                 /* the other end as the guest sees it */
    uint16_t rport, gport;
    uint32_t iss, snd_una, snd_nxt, snd_max, fin_seq;   /* (snd_max: the furthest sent; fin_seq once fin_sent) */
    uint32_t snd_wnd;               /* the guest's window */
    uint32_t rcv_nxt;               /* the guest's next byte */
    uint16_t mss;
    uint8_t *buf;                   /* buf[0] is snd_una's byte (after the SYN) */
    uint32_t buf_len;
    uint32_t rto, rto_at, retries;
    bool timing;
    uint32_t linger_until;
} tcp_t;

typedef struct {
    bool used;
    int fd;
    uint32_t raddr;
    uint16_t rport, gport;
    uint32_t last;
} udp_t;

struct usernet {
    usernet_config_t cfg;
    uint32_t net, gw, dnsaddr, guest, host_lo, dns;
    uint8_t guest_mac[6];
    bool guest_seen;
    uint32_t now;
    uint16_t ip_id, next_port;
    uint32_t next_rip;
    bool rip_due;
    struct {
        uint16_t len;
        uint8_t data[USERNET_FRAME_MAX];
    } q[QUEUE];
    int q_head, q_count;
    tcp_t tcp[TCP_CONNS];
    udp_t udp[UDP_FLOWS];
    int listen_fd[USERNET_FORWARDS];
    usernet_stats_t st;
    /* The SLIP line: a packet coming in (its Ethernet header's 14 bytes
       first), the bytes of one going out */
    uint8_t slip_in[USERNET_FRAME_MAX];
    int slip_in_len;
    bool slip_esc, slip_bad;
    uint8_t slip_out[2 * USERNET_FRAME_MAX + 2];
    int slip_out_len, slip_out_pos;
};

static const uint8_t GW_MAC[6] = { 0x52, 0x55, 0xC0, 0x00, 0x02, 0x02 };
static const uint8_t BCAST[6] = { 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF };

static void logf_(usernet_t *u, const char *fmt, ...)
{
    if (!u->cfg.log) {
        return;
    }
    char t[160];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(t, sizeof(t), fmt, ap);
    va_end(ap);
    u->cfg.log(u->cfg.ctx, t);
}

/* ---- Bytes ---- */

static inline uint16_t get16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static inline uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static inline void put16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static inline void put32(uint8_t *p, uint32_t v) { put16(p, v >> 16); put16(p + 2, v); }
static inline bool seq_lt(uint32_t a, uint32_t b) { return (int32_t)(a - b) < 0; }
static inline bool seq_le(uint32_t a, uint32_t b) { return (int32_t)(a - b) <= 0; }

static uint32_t sum_add(uint32_t sum, const uint8_t *p, int n)
{
    for (int i = 0; i + 1 < n; i += 2) {
        sum += get16(p + i);
    }
    if (n & 1) {
        sum += (uint32_t)p[n - 1] << 8;
    }
    return sum;
}

static uint16_t sum_fold(uint32_t sum)
{
    while (sum >> 16) {
        sum = (sum & 0xFFFF) + (sum >> 16);
    }
    return (uint16_t)~sum;
}

/* The pseudo header's part of a TCP or UDP checksum */
static uint32_t sum_pseudo(uint32_t src, uint32_t dst, int proto, int len)
{
    return (src >> 16) + (src & 0xFFFF) + (dst >> 16) + (dst & 0xFFFF) + (uint32_t)proto + (uint32_t)len;
}

static void set_nonblock(int fd)
{
#ifdef _WIN32
    u_long on = 1;
    ioctlsocket((SOCKET)fd, FIONBIO, &on);
#else
    int fl = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, fl | O_NONBLOCK);
#endif
}

/* A TCP socket of the host's: no Nagle (the guest's own TCP already
 * gathers small writes; a second delay doubles the latency of each keystroke
 * over telnet) */
static void tcp_socket_opts(int fd)
{
    int one = 1;
    set_nonblock(fd);
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const void *)&one, sizeof(one));
}

static void sockaddr_of(struct sockaddr_in *sa, uint32_t addr, uint16_t port)
{
    memset(sa, 0, sizeof(*sa));
    sa->sin_family = AF_INET;
    sa->sin_port = htons(port);
    sa->sin_addr.s_addr = htonl(addr);
}

/* ---- Frames for the guest ---- */

/* The next free slot (NULL: the queue is full: the frame is lost) */
static uint8_t *out_begin(usernet_t *u)
{
    if (u->q_count >= QUEUE) {
        u->st.frames_dropped++;
        return NULL;
    }
    return u->q[(u->q_head + u->q_count) % QUEUE].data;
}

static void out_end(usernet_t *u, int len)
{
    u->q[(u->q_head + u->q_count) % QUEUE].len = (uint16_t)len;
    u->q_count++;
    u->st.frames_out++;
}

static void arp_ask(usernet_t *u, uint32_t ip);

/* An IP packet to the guest (or broadcast): the Ethernet and IP headers
 * written, the payload's place returned (NULL: no slot, or the guest's
 * hardware address unknown yet: asked for, the packet lost) */
static uint8_t *ip_begin(usernet_t *u, bool bcast, int proto, uint32_t src, uint32_t dst, int plen, uint8_t **frame)
{
    if (!bcast && !u->guest_seen) {
        arp_ask(u, u->guest);
        return NULL;
    }
    uint8_t *f = out_begin(u);
    if (!f) {
        return NULL;
    }
    memcpy(f, bcast ? BCAST : u->guest_mac, 6);
    memcpy(f + 6, GW_MAC, 6);
    put16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    ip[0] = 0x45;
    ip[1] = 0;
    put16(ip + 2, (uint32_t)(20 + plen));
    put16(ip + 4, u->ip_id++);
    put16(ip + 6, 0);
    ip[8] = 64;
    ip[9] = (uint8_t)proto;
    put16(ip + 10, 0);
    put32(ip + 12, src);
    put32(ip + 16, dst);
    put16(ip + 10, sum_fold(sum_add(0, ip, 20)));
    *frame = f;
    return ip + 20;
}

static void ip_end(usernet_t *u, int plen)
{
    out_end(u, 14 + 20 + plen < 60 ? 60 : 14 + 20 + plen);
}

/* ---- ARP ---- */

static void arp_ask(usernet_t *u, uint32_t ip)
{
    uint8_t *f = out_begin(u);
    if (!f) {
        return;
    }
    memset(f, 0, 60);
    memcpy(f, BCAST, 6);
    memcpy(f + 6, GW_MAC, 6);
    put16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    put16(a, 1);
    put16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    put16(a + 6, 1);
    memcpy(a + 8, GW_MAC, 6);
    put32(a + 14, u->gw);
    put32(a + 24, ip);
    out_end(u, 60);
}

static void learn(usernet_t *u, const uint8_t *mac, uint32_t ip)
{
    if ((ip & 0xFFFFFF00u) != u->net || ip == u->gw || ip == u->dnsaddr || (ip & 0xFF) == 0 || (ip & 0xFF) == 255 ||
        (mac[0] & 1)) {
        return;
    }
    if (!u->guest_seen || ip != u->guest || memcmp(mac, u->guest_mac, 6)) {
        u->rip_due = true;                              /* (a new guest: tell it the route soon) */
    }
    memcpy(u->guest_mac, mac, 6);
    u->guest = ip;
    u->guest_seen = true;
}

static void arp_in(usernet_t *u, const uint8_t *f, int len)
{
    if (len < 14 + 28) {
        return;
    }
    const uint8_t *a = f + 14;
    if (get16(a) != 1 || get16(a + 2) != 0x0800 || a[4] != 6 || a[5] != 4) {
        return;
    }
    uint16_t op = get16(a + 6);
    uint32_t sip = get32(a + 14), tip = get32(a + 24);
    learn(u, a + 8, sip);
    if (op != 1 || sip == tip || (tip & 0xFFFFFF00u) != u->net || tip == u->guest) {
        return;                                         /* (a gratuitous one, or not ours to answer) */
    }
    uint8_t *o = out_begin(u);
    if (!o) {
        return;
    }
    memset(o, 0, 60);
    memcpy(o, a + 8, 6);
    memcpy(o + 6, GW_MAC, 6);
    put16(o + 12, 0x0806);
    uint8_t *r = o + 14;
    put16(r, 1);
    put16(r + 2, 0x0800);
    r[4] = 6;
    r[5] = 4;
    put16(r + 6, 2);
    memcpy(r + 8, GW_MAC, 6);                           /* (every other address on the network is the gateway) */
    put32(r + 14, tip);
    memcpy(r + 18, a + 8, 6);
    put32(r + 24, sip);
    out_end(u, 60);
}

/* ---- Where the guest's addresses go on the host ---- */

/* 0: nowhere (another address on the virtual network, multicast) */
static uint32_t to_host(const usernet_t *u, uint32_t addr)
{
    if (addr == u->gw) {
        return u->host_lo;
    }
    if (addr == u->dnsaddr) {
        return u->dns;
    }
    if ((addr & 0xFFFFFF00u) == u->net || (addr >> 28) >= 14 || (addr >> 24) == 0 || (addr >> 24) == 127) {
        return 0;
    }
    return addr;
}

/* ---- ICMP ---- */

static void icmp_in(usernet_t *u, uint32_t src, uint32_t dst, const uint8_t *p, int len)
{
    (void)src;
    if (len < 8 || p[0] != 8 || (dst != u->gw && dst != u->dnsaddr)) {
        return;                                         /* (echo requests to the gateway only) */
    }
    uint8_t *frame, *o = ip_begin(u, false, 1, dst, u->guest, len, &frame);
    if (!o) {
        return;
    }
    memcpy(o, p, (size_t)len);
    o[0] = 0;                                           /* echo reply */
    put16(o + 2, 0);
    put16(o + 2, sum_fold(sum_add(0, o, len)));
    ip_end(u, len);
}

/* ---- UDP ---- */

static void udp_out(usernet_t *u, bool bcast, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport,
                    const uint8_t *data, int len)
{
    if (len > USERNET_FRAME_MAX - 14 - 20 - 8) {
        return;
    }
    uint8_t *frame, *o = ip_begin(u, bcast, 17, src, dst, 8 + len, &frame);
    if (!o) {
        return;
    }
    put16(o, sport);
    put16(o + 2, dport);
    put16(o + 4, (uint32_t)(8 + len));
    put16(o + 6, 0);
    memcpy(o + 8, data, (size_t)len);
    uint16_t c = sum_fold(sum_add(sum_pseudo(src, dst, 17, 8 + len), o, 8 + len));
    put16(o + 6, c ? c : 0xFFFF);
    ip_end(u, 8 + len);
}

/* RIP version 1: the gateway as the default route (metric 1), to the
 * network's broadcast address */
static void rip_announce(usernet_t *u)
{
    uint8_t r[24];
    memset(r, 0, sizeof(r));
    r[0] = 2;                                           /* response */
    r[1] = 1;                                           /* version 1 */
    put16(r + 4, 2);                                    /* AF_INET; 0.0.0.0 */
    put32(r + 20, 1);                                   /* metric */
    udp_out(u, true, u->gw, 520, u->net | 0xFF, 520, r, sizeof(r));
}

/* ---- DNS: what .3 answers itself ---- */

/* The names of the gateway and the DNS server (for a guest whose tools
   want its server named: SunOS 4.1.4's nslookup) */
static const char *own_name(const usernet_t *u, uint32_t addr)
{
    return addr == u->gw ? "gateway.usernet." : addr == u->dnsaddr ? "dns.usernet." : NULL;
}

/* A name in DNS's form (labels) from dotted text; its length */
static int dns_labels(uint8_t *out, const char *name)
{
    int n = 0;
    while (*name) {
        const char *dot = strchr(name, '.');
        int len = dot ? (int)(dot - name) : (int)strlen(name);
        out[n++] = (uint8_t)len;
        memcpy(out + n, name, (size_t)len);
        n += len;
        name += len + (dot ? 1 : 0);
    }
    out[n++] = 0;
    return n;
}

/* The question's name as lowercase dotted text (ending in '.'); the offset
   after it, 0 if it doesn't parse */
static int dns_qname(const uint8_t *q, int n, char *name, int size)
{
    int o = 12, k = 0;
    while (o < n && q[o]) {
        int len = q[o];
        if (len > 63 || o + 1 + len > n || k + len + 2 >= size) {
            return 0;
        }
        for (int i = 0; i < len; i++) {
            char c = (char)q[o + 1 + i];
            name[k++] = (char)(c >= 'A' && c <= 'Z' ? c + 32 : c);
        }
        name[k++] = '.';
        o += 1 + len;
    }
    name[k] = 0;
    return o < n ? o + 1 : 0;
}

static void dns_reply(usernet_t *u, uint16_t sport, const uint8_t *r, int len)
{
    udp_out(u, false, u->dnsaddr, 53, u->guest, sport, r, len);
}

/* A DNS query to .3 that's ours to answer, at once (the host's resolver may
 * never answer these: systemd-resolved let them time out, 10 s each):
 * - a reverse lookup in the virtual network: the gateway's and the DNS
 *   server's names, else no such name (authoritative). IRIX's telnetd,
 *   looking up its caller, took 35-75 s to say login: (2026-12-07);
 * - an inverse query (IQUERY, opcode 1): the two names, else not
 *   implemented (what servers say since RFC 3425 retired it). SunOS 4.1.4's
 *   nslookup asks for its server's name so, and without one fell back to a
 *   server at 127.0.0.1 (2026-12-07);
 * - the two names' addresses (an A query)
 */
static bool dns_local(usernet_t *u, uint16_t sport, const uint8_t *q, int n)
{
    uint8_t r[512];
    if (n < 12 || n > 400 || (q[2] & 0x80)) {
        return false;
    }
    if (((q[2] >> 3) & 15) == 1) {                      /* IQUERY: one answer RR, an address */
        const char *name = NULL;
        int o = 12;
        if (get16(q + 4) == 0 && get16(q + 6) == 1) {
            while (o < n && q[o] && (q[o] & 0xC0) == 0) {
                o += 1 + q[o];
            }
            o += (o < n && (q[o] & 0xC0) == 0xC0) ? 2 : 1;
            if (o + 14 <= n && get16(q + o) == 1 && get16(q + o + 8) == 4) {
                name = own_name(u, get32(q + o + 10));
            }
        }
        if (!name) {
            memcpy(r, q, (size_t)n);
            r[2] = (uint8_t)(0x80 | (q[2] & 0x79));
            r[3] = 0x80 | 4;                            /* NOTIMP */
            dns_reply(u, sport, r, n);
            return true;
        }
        memcpy(r, q, 12);                               /* the question: the name found; the answer echoed */
        r[2] = (uint8_t)(0x80 | (q[2] & 0x79) | 0x04);
        r[3] = 0x80;
        put16(r + 4, 1);
        int k = 12 + dns_labels(r + 12, name);
        put16(r + k, 1);
        put16(r + k + 2, 1);
        k += 4;
        memcpy(r + k, q + 12, (size_t)(n - 12));
        dns_reply(u, sport, r, k + n - 12);
        return true;
    }
    if (get16(q + 4) != 1) {
        return false;                                   /* (not a query of one question) */
    }
    char name[256];
    int o = dns_qname(q, n, name, sizeof(name));
    if (!o || o + 4 > n) {
        return false;
    }
    uint16_t qtype = get16(q + o), qclass = get16(q + o + 2);
    int len = o + 4;                                    /* (the header and the question) */
    memcpy(r, q, (size_t)len);
    r[2] = (uint8_t)(0x80 | (q[2] & 0x79) | 0x04);      /* QR, the opcode and RD kept, AA */
    r[3] = 0x80;                                        /* RA */
    put16(r + 6, 0);
    put16(r + 8, 0);
    put16(r + 10, 0);
    uint32_t addr = 0;
    if ((qtype == 1 || qtype == 255) && qclass == 1) {  /* A: our own names */
        addr = !strcmp(name, "gateway.usernet.") ? u->gw : !strcmp(name, "dns.usernet.") ? u->dnsaddr : 0;
        if (!addr) {
            return false;
        }
        put16(r + 6, 1);
        put16(r + len, 0xC00C);
        put16(r + len + 2, 1);
        put16(r + len + 4, 1);
        put32(r + len + 6, 3600);
        put16(r + len + 10, 4);
        put32(r + len + 12, addr);
        dns_reply(u, sport, r, len + 16);
        return true;
    }
    char zone[48];
    snprintf(zone, sizeof(zone), "%u.%u.%u.in-addr.arpa.", (unsigned)((u->net >> 8) & 255),
             (unsigned)((u->net >> 16) & 255), (unsigned)(u->net >> 24));
    int nl = (int)strlen(name), zl = (int)strlen(zone);
    if (qtype != 12 || nl <= zl || strcmp(name + nl - zl, zone) || name[nl - zl - 1] != '.') {
        return false;
    }
    const char *own = NULL;
    unsigned host;
    if (sscanf(name, "%u.", &host) == 1 && host < 256) {
        own = own_name(u, u->net | host);
    }
    if (!own) {
        r[3] = 0x80 | 3;                                /* NXDOMAIN */
        dns_reply(u, sport, r, len);
        return true;
    }
    put16(r + 6, 1);                                    /* the PTR */
    put16(r + len, 0xC00C);
    put16(r + len + 2, 12);
    put16(r + len + 4, 1);
    put32(r + len + 6, 3600);
    int nb = dns_labels(r + len + 12, own);
    put16(r + len + 10, (uint32_t)nb);
    dns_reply(u, sport, r, len + 12 + nb);
    return true;
}

static udp_t *udp_flow(usernet_t *u, uint16_t gport, uint32_t raddr, uint16_t rport)
{
    udp_t *free_one = NULL;
    for (int i = 0; i < UDP_FLOWS; i++) {
        udp_t *f = &u->udp[i];
        if (f->used && f->gport == gport && f->raddr == raddr && f->rport == rport) {
            return f;
        }
        if (!f->used && !free_one) {
            free_one = f;
        }
    }
    uint32_t host = to_host(u, raddr);
    if (!free_one || !host) {
        return NULL;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        return NULL;
    }
    set_nonblock(fd);
    struct sockaddr_in sa;
    sockaddr_of(&sa, host, rport);
    if (connect(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0) {
        sock_close(fd);
        return NULL;
    }
    free_one->used = true;
    free_one->fd = fd;
    free_one->gport = gport;
    free_one->raddr = raddr;
    free_one->rport = rport;
    u->st.udp_open++;
    return free_one;
}

static void udp_close(usernet_t *u, udp_t *f)
{
    sock_close(f->fd);
    f->used = false;
    u->st.udp_open--;
}

static void udp_in(usernet_t *u, uint32_t src, uint32_t dst, const uint8_t *p, int len)
{
    if (len < 8 || get16(p + 4) < 8 || get16(p + 4) > len) {
        return;
    }
    uint16_t sport = get16(p), dport = get16(p + 2);
    int n = get16(p + 4) - 8;
    if (dst == 0xFFFFFFFFu || dst == (u->net | 0xFF) || dst == u->gw) {
        if (dport == 520 && n >= 4 && p[8] == 1) {      /* a RIP request: answered at once */
            u->rip_due = true;
        }
        if (dst != u->gw) {
            return;                                     /* (other broadcasts: nobody else here) */
        }
    }
    (void)src;
    if (dst == u->dnsaddr && dport == 53 && dns_local(u, sport, p + 8, n)) {
        return;
    }
    udp_t *f = udp_flow(u, sport, dst, dport);
    if (!f) {
        return;
    }
    f->last = u->now;
    send(f->fd, (const void *)(p + 8), (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL);
}

/* ---- TCP ---- */

static void tcp_out(usernet_t *u, tcp_t *c, int flags, uint32_t seq, const uint8_t *data, int len)
{
    bool mss = (flags & F_SYN) != 0;
    int hl = mss ? 24 : 20;
    uint8_t *frame, *o = ip_begin(u, false, 6, c->raddr, u->guest, hl + len, &frame);
    if (!o) {
        return;
    }
    put16(o, c->rport);
    put16(o + 2, c->gport);
    put32(o + 4, seq);
    put32(o + 8, (flags & F_ACK) ? c->rcv_nxt : 0);
    o[12] = (uint8_t)((hl / 4) << 4);
    o[13] = (uint8_t)flags;
    put16(o + 14, TCP_WINDOW);
    put16(o + 16, 0);
    put16(o + 18, 0);
    if (mss) {
        o[20] = 2;
        o[21] = 4;
        put16(o + 22, OUR_MSS);
    }
    if (len) {
        memcpy(o + hl, data, (size_t)len);
    }
    put16(o + 16, sum_fold(sum_add(sum_pseudo(c->raddr, u->guest, 6, hl + len), o, hl + len)));
    ip_end(u, hl + len);
}

/* A reset for a segment with no connection (RFC 793's rules) */
static void tcp_reset_reply(usernet_t *u, uint32_t src, uint16_t sport, uint32_t dst, uint16_t dport, uint32_t seq,
                            uint32_t ack, int flags, int len)
{
    tcp_t t;
    memset(&t, 0, sizeof(t));
    t.raddr = dst;
    t.rport = dport;
    t.gport = sport;
    (void)src;
    if (flags & F_ACK) {
        tcp_out(u, &t, F_RST, ack, NULL, 0);
    } else {
        t.rcv_nxt = seq + (uint32_t)len + ((flags & F_SYN) ? 1u : 0u) + ((flags & F_FIN) ? 1u : 0u);
        tcp_out(u, &t, F_RST | F_ACK, 0, NULL, 0);
    }
}

static void tcp_free(usernet_t *u, tcp_t *c)
{
    if (c->fd >= 0) {
        sock_close(c->fd);
    }
    free(c->buf);
    if (c->state != T_FREE) {
        u->st.tcp_open--;
    }
    memset(c, 0, sizeof(*c));
    c->fd = -1;
}

/* The connection's end: lingers to answer the guest's last FIN */
static void tcp_done(usernet_t *u, tcp_t *c)
{
    if (c->fd >= 0) {
        sock_close(c->fd);
        c->fd = -1;
    }
    free(c->buf);
    c->buf = NULL;
    c->buf_len = 0;
    c->state = T_LINGER;
    c->timing = false;
    c->linger_until = u->now + LINGER_MS;
}

static void tcp_abort(usernet_t *u, tcp_t *c)
{
    if (c->state == T_ESTABLISHED || c->state == T_SYN_RCVD || c->state == T_SYN_SENT) {
        tcp_out(u, c, F_RST | F_ACK, c->snd_nxt, NULL, 0);
    }
    tcp_free(u, c);
}

static tcp_t *tcp_new(usernet_t *u)
{
    for (int i = 0; i < TCP_CONNS; i++) {
        tcp_t *c = &u->tcp[i];
        if (c->state == T_LINGER && seq_le(c->linger_until, u->now)) {
            tcp_free(u, c);
        }
        if (c->state == T_FREE) {
            c->buf = malloc(TCP_BUF);
            if (!c->buf) {
                return NULL;
            }
            c->fd = -1;
            c->iss = (uint32_t)rand() << 16 ^ (uint32_t)rand() ^ u->now;
            c->snd_una = c->snd_nxt = c->snd_max = c->iss;
            c->state = T_SYN_RCVD;                      /* (the caller's to set; a reset then carries an ACK) */
            c->rto = RTO_MIN;
            c->mss = 536;
            c->snd_wnd = 1024;
            u->st.tcp_open++;
            u->st.tcp_total++;
            return c;
        }
    }
    return NULL;
}

static void timer_start(usernet_t *u, tcp_t *c)
{
    if (!c->timing) {
        c->timing = true;
        c->rto_at = u->now + c->rto;
    }
}

static void sent_to(tcp_t *c, uint32_t nxt)
{
    c->snd_nxt = nxt;
    if (seq_lt(c->snd_max, nxt)) {
        c->snd_max = nxt;
    }
}

/* Data and the FIN toward the guest from snd_nxt, as its window allows */
static void tcp_push(usernet_t *u, tcp_t *c)
{
    if (c->state != T_ESTABLISHED) {
        return;
    }
    for (;;) {
        uint32_t off = c->snd_nxt - c->snd_una;         /* (the next byte's place in buf) */
        int32_t wnd = (int32_t)(c->snd_una + c->snd_wnd - c->snd_nxt);
        if (off < c->buf_len) {
            if (wnd <= 0 || u->q_count >= QUEUE - 4) {
                break;
            }
            uint32_t n = c->buf_len - off;
            n = n < c->mss ? n : c->mss;
            n = n < (uint32_t)wnd ? n : (uint32_t)wnd;
            tcp_out(u, c, F_ACK | (off + n == c->buf_len ? F_PSH : 0), c->snd_nxt, c->buf + off, (int)n);
            sent_to(c, c->snd_nxt + n);
            timer_start(u, c);
            continue;
        }
        if (off == c->buf_len && c->host_eof && (!c->fin_sent || c->snd_nxt == c->fin_seq) && u->q_count < QUEUE) {
            c->fin_seq = c->snd_nxt;
            c->fin_sent = true;
            tcp_out(u, c, F_FIN | F_ACK, c->snd_nxt, NULL, 0);
            sent_to(c, c->snd_nxt + 1);
            timer_start(u, c);
        }
        break;
    }
}

static void tcp_timeout(usernet_t *u, tcp_t *c)
{
    if (++c->retries > TCP_RETRIES) {
        logf_(u, "usernet: TCP to %u.%u.%u.%u:%u: the guest stopped answering", c->raddr >> 24, (c->raddr >> 16) & 255,
              (c->raddr >> 8) & 255, c->raddr & 255, c->rport);
        tcp_abort(u, c);
        return;
    }
    c->rto = c->rto * 2 > RTO_MAX ? RTO_MAX : c->rto * 2;
    c->timing = false;
    switch (c->state) {
    case T_SYN_RCVD:
        tcp_out(u, c, F_SYN | F_ACK, c->iss, NULL, 0);
        timer_start(u, c);
        return;
    case T_SYN_SENT:
        tcp_out(u, c, F_SYN, c->iss, NULL, 0);
        timer_start(u, c);
        return;
    case T_ESTABLISHED:
        if (c->snd_wnd == 0 && c->buf_len) {            /* a zero window probed with a byte */
            tcp_out(u, c, F_ACK, c->snd_una, c->buf, 1);
            if (c->snd_nxt == c->snd_una) {
                sent_to(c, c->snd_nxt + 1);
            }
            timer_start(u, c);
            return;
        }
        c->snd_nxt = c->snd_una;                        /* go back to the first unacknowledged (the FIN keeps its place) */
        tcp_push(u, c);
        return;
    default:
        return;
    }
}

/* The guest's acknowledgement up to ack */
static void tcp_acked(usernet_t *u, tcp_t *c, uint32_t ack)
{
    if (!seq_lt(c->snd_una, ack) || seq_lt(c->snd_max, ack)) {
        return;
    }
    uint32_t n = ack - c->snd_una;
    if (c->fin_sent && seq_lt(c->fin_seq, ack)) {
        n--;                                            /* (the FIN's) */
    }
    if (n > c->buf_len) {
        n = c->buf_len;
    }
    memmove(c->buf, c->buf + n, c->buf_len - n);
    c->buf_len -= n;
    c->snd_una = ack;
    if (seq_lt(c->snd_nxt, ack)) {
        c->snd_nxt = ack;
    }
    c->retries = 0;
    c->rto = RTO_MIN;
    c->timing = false;
    if (c->snd_una != c->snd_nxt) {
        timer_start(u, c);
    }
}

static void tcp_in(usernet_t *u, uint32_t src, uint32_t dst, const uint8_t *p, int len)
{
    if (len < 20) {
        return;
    }
    uint16_t sport = get16(p), dport = get16(p + 2);
    uint32_t seq = get32(p + 4), ack = get32(p + 8);
    int hl = (p[12] >> 4) * 4, flags = p[13];
    uint32_t wnd = get16(p + 14);
    if (hl < 20 || hl > len) {
        return;
    }
    const uint8_t *data = p + hl;
    int n = len - hl;
    tcp_t *c = NULL;
    for (int i = 0; i < TCP_CONNS; i++) {
        tcp_t *t = &u->tcp[i];
        if (t->state != T_FREE && t->gport == sport && t->raddr == dst && t->rport == dport) {
            c = t;
            break;
        }
    }
    if (c && c->state == T_LINGER) {
        if (flags & F_RST) {
            tcp_free(u, c);
        } else if (flags & F_FIN) {
            tcp_out(u, c, F_ACK, c->snd_nxt, NULL, 0);  /* (our ACK of its FIN was lost) */
        }
        return;
    }
    if (!c) {
        if (flags & F_RST) {
            return;
        }
        if ((flags & (F_SYN | F_ACK)) != F_SYN) {
            tcp_reset_reply(u, src, sport, dst, dport, seq, ack, flags, n);
            return;
        }
        uint32_t host = to_host(u, dst);
        c = host ? tcp_new(u) : NULL;
        if (!c) {
            tcp_reset_reply(u, src, sport, dst, dport, seq, ack, flags, n);
            return;
        }
        c->raddr = dst;
        c->rport = dport;
        c->gport = sport;
        c->rcv_nxt = seq + 1;
        c->snd_wnd = wnd;
        for (int o = 20; o + 1 < hl;) {                 /* the guest's MSS */
            if (p[o] == 0) {
                break;
            }
            if (p[o] == 1) {
                o++;
                continue;
            }
            if (p[o] == 2 && p[o + 1] == 4 && o + 4 <= hl) {
                c->mss = get16(p + o + 2);
            }
            o += p[o + 1] ? p[o + 1] : 1;
        }
        if (c->mss > OUR_MSS) {
            c->mss = OUR_MSS;
        }
        c->fd = socket(AF_INET, SOCK_STREAM, 0);
        if (c->fd < 0) {
            tcp_abort(u, c);
            return;
        }
        tcp_socket_opts(c->fd);
        struct sockaddr_in sa;
        sockaddr_of(&sa, host, dport);
        int r = connect(c->fd, (struct sockaddr *)&sa, sizeof(sa));
        if (r < 0 && !SOCK_IN_PROGRESS(sock_errno())) {
            tcp_abort(u, c);                            /* (SYN_RCVD still: the reset carries an ACK) */
            return;
        }
        c->state = T_CONNECTING;
        return;
    }
    if (flags & F_RST) {
        tcp_free(u, c);
        return;
    }
    if (c->state == T_CONNECTING) {
        return;                                         /* (the guest's SYN again: the host still connecting) */
    }
    if (c->state == T_SYN_SENT) {
        if ((flags & (F_SYN | F_ACK)) == (F_SYN | F_ACK) && ack == c->iss + 1) {
            c->rcv_nxt = seq + 1;
            c->snd_una = c->snd_nxt = c->snd_max = ack;
            c->snd_wnd = wnd;
            for (int o = 20; o + 3 < hl;) {
                if (p[o] == 0) {
                    break;
                }
                if (p[o] == 1) {
                    o++;
                    continue;
                }
                if (p[o] == 2 && p[o + 1] == 4) {
                    c->mss = get16(p + o + 2) < OUR_MSS ? get16(p + o + 2) : OUR_MSS;
                }
                o += p[o + 1] ? p[o + 1] : 1;
            }
            c->state = T_ESTABLISHED;
            c->timing = false;
            c->retries = 0;
            c->rto = RTO_MIN;
            tcp_out(u, c, F_ACK, c->snd_nxt, NULL, 0);
            tcp_push(u, c);
        }
        return;
    }
    if (flags & F_SYN) {
        if (c->state == T_SYN_RCVD) {
            tcp_out(u, c, F_SYN | F_ACK, c->iss, NULL, 0);
        }
        return;
    }
    if (!(flags & F_ACK)) {
        return;
    }
    if (c->state == T_SYN_RCVD) {
        if (ack != c->iss + 1) {
            return;
        }
        c->state = T_ESTABLISHED;
        c->snd_una = c->snd_nxt = c->snd_max = ack;
        c->timing = false;
        c->retries = 0;
        c->rto = RTO_MIN;
    } else {
        tcp_acked(u, c, ack);
    }
    c->snd_wnd = wnd;
    bool ack_now = false;
    if (n > 0) {
        ack_now = true;
        if (seq == c->rcv_nxt && !c->guest_fin && c->fd >= 0) {
            ssize_t w = send(c->fd, (const void *)data, (size_t)n, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (w < 0 && sock_errno() != EAGAIN && sock_errno() != EWOULDBLOCK) {
                tcp_abort(u, c);
                return;
            }
            if (w > 0) {
                c->rcv_nxt += (uint32_t)w;
                n = (int)w == n ? n : -1;               /* (only part taken: the FIN, if any, later) */
            } else {
                n = -1;
            }
        } else {
            n = -1;                                     /* (out of order or a resend: our ACK says where we are) */
        }
    }
    if ((flags & F_FIN) && n >= 0 && seq + (uint32_t)n == c->rcv_nxt && !c->guest_fin) {
        c->rcv_nxt++;
        c->guest_fin = true;
        if (c->fd >= 0) {
            shutdown(c->fd, SHUT_WR);
        }
        ack_now = true;
    } else if ((flags & F_FIN) && c->guest_fin) {
        ack_now = true;                                 /* (its FIN again) */
    }
    if (ack_now) {
        tcp_out(u, c, F_ACK, c->snd_nxt, NULL, 0);
    }
    if (c->guest_fin && c->fin_sent && c->snd_una == c->fin_seq + 1) {
        tcp_done(u, c);
        return;
    }
    tcp_push(u, c);
}

/* ---- The guest's frames ---- */

void usernet_from_guest(usernet_t *u, const uint8_t *f, int len)
{
    u->st.frames_in++;
    if (len < 14) {
        return;
    }
    uint16_t type = get16(f + 12);
    if (type == 0x0806) {
        arp_in(u, f, len);
        return;
    }
    if (type != 0x0800 || len < 14 + 20) {
        return;
    }
    const uint8_t *ip = f + 14;
    int hl = (ip[0] & 15) * 4, total = get16(ip + 2);
    if ((ip[0] >> 4) != 4 || hl < 20 || total < hl || 14 + total > len || sum_fold(sum_add(0, ip, hl)) != 0) {
        return;
    }
    if (get16(ip + 6) & 0x3FFF) {
        return;                                         /* (fragments) */
    }
    uint32_t src = get32(ip + 12), dst = get32(ip + 16);
    learn(u, f + 6, src);
    if (src != u->guest) {
        return;
    }
    const uint8_t *p = ip + hl;
    int n = total - hl;
    switch (ip[9]) {
    case 1:
        icmp_in(u, src, dst, p, n);
        break;
    case 6:
        if (sum_fold(sum_add(sum_pseudo(src, dst, 6, n), p, n)) == 0) {
            tcp_in(u, src, dst, p, n);
        }
        break;
    case 17:
        udp_in(u, src, dst, p, n);
        break;
    default:
        break;
    }
}

/* ---- The SLIP line ---- */

enum { SLIP_END = 0xC0, SLIP_ESC = 0xDB, SLIP_ESC_END = 0xDC, SLIP_ESC_ESC = 0xDD };
static const uint8_t SLIP_MAC[6] = { 0x02, 0x53, 0x4C, 0x49, 0x50, 0x00 };   /* the guest's, made up */

void usernet_slip_from_guest(usernet_t *u, uint8_t byte)
{
    if (byte == SLIP_END) {
        int n = u->slip_in_len;
        bool ok = !u->slip_bad && n >= 14 + 20 && (u->slip_in[14] >> 4) == 4;
        u->slip_in_len = 0;
        u->slip_esc = u->slip_bad = false;
        if (ok) {                                       /* (an END alone, noise, CSLIP's packets: dropped) */
            memcpy(u->slip_in, GW_MAC, 6);
            memcpy(u->slip_in + 6, SLIP_MAC, 6);
            put16(u->slip_in + 12, 0x0800);
            usernet_from_guest(u, u->slip_in, n);
        }
        return;
    }
    if (byte == SLIP_ESC) {
        u->slip_esc = true;
        return;
    }
    if (u->slip_esc) {
        u->slip_esc = false;
        byte = byte == SLIP_ESC_END ? SLIP_END : byte == SLIP_ESC_ESC ? SLIP_ESC : byte;
    }
    if (u->slip_in_len == 0) {
        u->slip_in_len = 14;
    }
    if (u->slip_in_len >= USERNET_FRAME_MAX) {
        u->slip_bad = true;                             /* (too long for a frame: dropped at its END) */
        return;
    }
    u->slip_in[u->slip_in_len++] = byte;
}

/* The next frame for the guest onto the line: an IP packet to it as SLIP,
 * an ARP request for its address answered as if it had (the guest is at
 * SLIP_MAC), anything else dropped */
static bool slip_next(usernet_t *u)
{
    const uint8_t *f;
    int len;
    while ((len = usernet_peek(u, &f)) > 0) {
        uint16_t type = len >= 14 ? get16(f + 12) : 0;
        if (type == 0x0806 && len >= 14 + 28 && get16(f + 14 + 6) == 1) {
            uint8_t r[60] = { 0 };
            uint32_t tip = get32(f + 14 + 24);
            memcpy(r, GW_MAC, 6);
            memcpy(r + 6, SLIP_MAC, 6);
            put16(r + 12, 0x0806);
            put16(r + 14, 1);
            put16(r + 16, 0x0800);
            r[18] = 6;
            r[19] = 4;
            put16(r + 20, 2);
            memcpy(r + 22, SLIP_MAC, 6);
            put32(r + 28, tip);
            memcpy(r + 32, f + 14 + 8, 6);
            memcpy(r + 38, f + 14 + 14, 4);
            usernet_pop(u);
            usernet_from_guest(u, r, 60);               /* (usernet learns the guest's address from it) */
            continue;
        }
        if (type != 0x0800 || len < 14 + 20 || (f[0] & 1)) {
            usernet_pop(u);                             /* (broadcasts: RIP stays off the line) */
            continue;
        }
        int total = get16(f + 14 + 2);                  /* (the packet's own length: frames are padded to 60) */
        if (total < 20 || 14 + total > len) {
            usernet_pop(u);
            continue;
        }
        uint8_t *o = u->slip_out;
        int n = 0;
        o[n++] = SLIP_END;                              /* (RFC 1055: an END first flushes the line's noise) */
        for (int i = 0; i < total; i++) {
            uint8_t b = f[14 + i];
            if (b == SLIP_END) {
                o[n++] = SLIP_ESC;
                o[n++] = SLIP_ESC_END;
            } else if (b == SLIP_ESC) {
                o[n++] = SLIP_ESC;
                o[n++] = SLIP_ESC_ESC;
            } else {
                o[n++] = b;
            }
        }
        o[n++] = SLIP_END;
        u->slip_out_len = n;
        u->slip_out_pos = 0;
        usernet_pop(u);
        return true;
    }
    return false;
}

int usernet_slip_peek(usernet_t *u)
{
    if (u->slip_out_pos >= u->slip_out_len && !slip_next(u)) {
        return -1;
    }
    return u->slip_out[u->slip_out_pos];
}

void usernet_slip_pop(usernet_t *u)
{
    if (u->slip_out_pos < u->slip_out_len) {
        u->slip_out_pos++;
    }
}

int usernet_peek(usernet_t *u, const uint8_t **frame)
{
    if (!u->q_count) {
        return 0;
    }
    *frame = u->q[u->q_head].data;
    return u->q[u->q_head].len;
}

void usernet_pop(usernet_t *u)
{
    if (u->q_count) {
        u->q_head = (u->q_head + 1) % QUEUE;
        u->q_count--;
    }
}

/* ---- The host's side ---- */

void usernet_poll(usernet_t *u, uint32_t now_ms)
{
    u->now = now_ms;
    struct pollfd pf[USERNET_FORWARDS + UDP_FLOWS + TCP_CONNS];
    void *who[USERNET_FORWARDS + UDP_FLOWS + TCP_CONNS];
    int kind[USERNET_FORWARDS + UDP_FLOWS + TCP_CONNS];
    int n = 0;
    for (int i = 0; i < u->cfg.nfwd; i++) {
        if (u->listen_fd[i] >= 0) {
            pf[n] = (struct pollfd){ .fd = u->listen_fd[i], .events = POLLIN };
            who[n] = &u->listen_fd[i];
            kind[n++] = 0;
        }
    }
    for (int i = 0; i < UDP_FLOWS; i++) {
        udp_t *f = &u->udp[i];
        if (f->used) {
            if ((uint32_t)(u->now - f->last) > UDP_IDLE_MS) {
                udp_close(u, f);
                continue;
            }
            pf[n] = (struct pollfd){ .fd = f->fd, .events = POLLIN };
            who[n] = f;
            kind[n++] = 1;
        }
    }
    for (int i = 0; i < TCP_CONNS; i++) {
        tcp_t *c = &u->tcp[i];
        if (c->state == T_LINGER && seq_le(c->linger_until, u->now)) {
            tcp_free(u, c);
            continue;
        }
        short ev = 0;
        if (c->state == T_CONNECTING) {
            ev = POLLOUT;
        } else if (c->state == T_ESTABLISHED && !c->host_eof && c->buf_len < TCP_BUF && c->fd >= 0) {
            ev = POLLIN;
        }
        if (ev) {
            pf[n] = (struct pollfd){ .fd = c->fd, .events = ev };
            who[n] = c;
            kind[n++] = 2;
        }
    }
    if (n && poll(pf, (nfds_t)n, 0) > 0) {
        for (int i = 0; i < n; i++) {
            if (!pf[i].revents) {
                continue;
            }
            if (kind[i] == 0) {                         /* a forward's connection */
                int fwd = (int)((int *)who[i] - u->listen_fd);
                int fd = accept(pf[i].fd, NULL, NULL);
                if (fd < 0) {
                    continue;
                }
                tcp_t *c = tcp_new(u);
                if (!c) {
                    sock_close(fd);
                    continue;
                }
                tcp_socket_opts(fd);
                c->fd = fd;
                c->inbound = true;
                c->raddr = u->gw;
                c->rport = u->next_port++;
                if (u->next_port < PORT_FIRST) {
                    u->next_port = PORT_FIRST;
                }
                c->gport = u->cfg.fwd[fwd].guest_port;
                c->state = T_SYN_SENT;
                sent_to(c, c->iss + 1);
                tcp_out(u, c, F_SYN, c->iss, NULL, 0);
                timer_start(u, c);
            } else if (kind[i] == 1) {                  /* a UDP flow's answer */
                udp_t *f = who[i];
                uint8_t b[USERNET_FRAME_MAX];
                for (int k = 0; k < 16; k++) {
                    ssize_t r = recv(f->fd, (void *)b, sizeof(b) - 14 - 20 - 8, MSG_DONTWAIT);
                    if (r < 0) {
                        break;
                    }
                    f->last = u->now;
                    udp_out(u, false, f->raddr, f->rport, u->guest, f->gport, b, (int)r);
                }
            } else {
                tcp_t *c = who[i];
                if (c->state == T_CONNECTING) {
                    int err = 0;
                    socklen_t el = sizeof(err);
                    getsockopt(c->fd, SOL_SOCKET, SO_ERROR, (void *)&err, &el);
                    if (err) {
                        c->state = T_SYN_RCVD;          /* (so the reset carries an ACK) */
                        tcp_abort(u, c);
                        continue;
                    }
                    c->state = T_SYN_RCVD;
                    sent_to(c, c->iss + 1);
                    tcp_out(u, c, F_SYN | F_ACK, c->iss, NULL, 0);
                    timer_start(u, c);
                } else if (c->state == T_ESTABLISHED) {
                    ssize_t r = recv(c->fd, (void *)(c->buf + c->buf_len), TCP_BUF - c->buf_len, MSG_DONTWAIT);
                    if (r > 0) {
                        c->buf_len += (uint32_t)r;
                    } else if (r == 0) {
                        c->host_eof = true;
                    } else if (sock_errno() != EAGAIN && sock_errno() != EWOULDBLOCK) {
                        tcp_abort(u, c);
                        continue;
                    }
                    tcp_push(u, c);
                }
            }
        }
    }
    for (int i = 0; i < TCP_CONNS; i++) {
        tcp_t *c = &u->tcp[i];
        if (c->state == T_ESTABLISHED) {
            tcp_push(u, c);                             /* (a window the guest opened, room in the queue) */
            if (c->guest_fin && c->fin_sent && c->snd_una == c->fin_seq + 1) {
                tcp_done(u, c);
                continue;
            }
        }
        if (c->timing && seq_le(c->rto_at, u->now) && c->state != T_FREE && c->state != T_LINGER) {
            tcp_timeout(u, c);
        }
    }
    if (u->guest_seen && (u->rip_due || seq_le(u->next_rip, u->now))) {
        rip_announce(u);
        u->rip_due = false;
        u->next_rip = u->now + RIP_EVERY;
    }
}

/* ---- Setting up ---- */

static uint32_t resolv_conf(void)
{
#ifdef ESP_PLATFORM
    return 0;
#elif defined(_WIN32)
    /* Windows: its first DNS server, from the IP helper */
    ULONG size = 0;
    uint32_t a = 0;
    if (GetNetworkParams(NULL, &size) != ERROR_BUFFER_OVERFLOW) {
        return 0;
    }
    FIXED_INFO *info = malloc(size);
    if (info && GetNetworkParams(info, &size) == NO_ERROR) {
        unsigned b[4];
        if (sscanf(info->DnsServerList.IpAddress.String, "%u.%u.%u.%u", &b[0], &b[1], &b[2], &b[3]) == 4 &&
            b[0] < 256 && b[1] < 256 && b[2] < 256 && b[3] < 256) {
            a = b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
        }
    }
    free(info);
    return a;
#else
    FILE *f = fopen("/etc/resolv.conf", "r");
    if (!f) {
        return 0;
    }
    char line[256];
    uint32_t a = 0;
    while (!a && fgets(line, sizeof(line), f)) {
        unsigned b[4];
        if (sscanf(line, " nameserver %u.%u.%u.%u", &b[0], &b[1], &b[2], &b[3]) == 4 && b[0] < 256 && b[1] < 256 &&
            b[2] < 256 && b[3] < 256) {
            a = b[0] << 24 | b[1] << 16 | b[2] << 8 | b[3];
        }
    }
    fclose(f);
    return a;
#endif
}

usernet_t *usernet_new(const usernet_config_t *cfg)
{
    usernet_t *u = calloc(1, sizeof(*u));
    if (!u) {
        return NULL;
    }
    u->cfg = *cfg;
    u->net = (cfg->net ? cfg->net : 0xC0000200u) & 0xFFFFFF00u;
    u->gw = u->net | 2;
    u->dnsaddr = u->net | 3;
    u->guest = cfg->guest ? cfg->guest : u->net | 15;
    u->host_lo = cfg->host_lo ? cfg->host_lo : 0x7F000001u;
    u->dns = cfg->dns ? cfg->dns : resolv_conf();
    u->next_port = PORT_FIRST;
    for (int i = 0; i < TCP_CONNS; i++) {
        u->tcp[i].fd = -1;
    }
    for (int i = 0; i < USERNET_FORWARDS; i++) {
        u->listen_fd[i] = -1;
    }
    if (u->cfg.nfwd > USERNET_FORWARDS) {
        u->cfg.nfwd = USERNET_FORWARDS;
    }
    for (int i = 0; i < u->cfg.nfwd; i++) {
        int fd = socket(AF_INET, SOCK_STREAM, 0);
        int one = 1;
        struct sockaddr_in sa;
        sockaddr_of(&sa, cfg->loopback_only ? 0x7F000001u : 0, cfg->fwd[i].host_port);
        if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const void *)&one, sizeof(one)) < 0 ||
            bind(fd, (struct sockaddr *)&sa, sizeof(sa)) < 0 || listen(fd, 4) < 0) {
            logf_(u, "usernet: port %u for the guest's %u: error %d", cfg->fwd[i].host_port, cfg->fwd[i].guest_port,
                  sock_errno());
            if (fd >= 0) {
                sock_close(fd);
            }
            continue;
        }
        set_nonblock(fd);
        u->listen_fd[i] = fd;
    }
    return u;
}

void usernet_free(usernet_t *u)
{
    if (!u) {
        return;
    }
    for (int i = 0; i < TCP_CONNS; i++) {
        if (u->tcp[i].state != T_FREE) {
            tcp_free(u, &u->tcp[i]);
        }
    }
    for (int i = 0; i < UDP_FLOWS; i++) {
        if (u->udp[i].used) {
            udp_close(u, &u->udp[i]);
        }
    }
    for (int i = 0; i < USERNET_FORWARDS; i++) {
        if (u->listen_fd[i] >= 0) {
            sock_close(u->listen_fd[i]);
        }
    }
    free(u);
}

void usernet_stats(const usernet_t *u, usernet_stats_t *st)
{
    *st = u->st;
    st->guest_ip = u->guest;
    memcpy(st->guest_mac, u->guest_mac, 6);
    st->guest_seen = u->guest_seen;
}

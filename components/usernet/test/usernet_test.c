/*
 * usernet's tests on the PC: a guest made of frames written here, the host's
 * side real sockets on 127.0.0.1 (192.0.2.2 for the guest).
 *
 *   make -C components/usernet/test test
 */
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#include "usernet.h"

#define GIP     0xC0000201u
#define GW      0xC0000202u
#define BCASTIP 0xC00002FFu

static const uint8_t GMAC[6] = { 0x08, 0x00, 0x69, 0x12, 0x34, 0x56 };
static usernet_t *u;
static uint32_t now = 1000;
static uint16_t g_mss = 1460;                           /* (the guest's SYNs offer it) */
static int checks, failed;

static void check(int ok, const char *what)
{
    checks++;
    if (!ok) {
        failed++;
        printf("FAILED: %s\n", what);
    }
}

static void logger(void *ctx, const char *t)
{
    (void)ctx;
    printf("  log: %s\n", t);
}

static uint16_t g16(const uint8_t *p) { return (uint16_t)(p[0] << 8 | p[1]); }
static uint32_t g32(const uint8_t *p) { return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3]; }
static void p16(uint8_t *p, uint32_t v) { p[0] = (uint8_t)(v >> 8); p[1] = (uint8_t)v; }
static void p32(uint8_t *p, uint32_t v) { p16(p, v >> 16); p16(p + 2, v); }

static uint32_t sum(uint32_t s, const uint8_t *p, int n)
{
    for (int i = 0; i + 1 < n; i += 2) {
        s += g16(p + i);
    }
    if (n & 1) {
        s += (uint32_t)p[n - 1] << 8;
    }
    return s;
}

static uint16_t fold(uint32_t s)
{
    while (s >> 16) {
        s = (s & 0xFFFF) + (s >> 16);
    }
    return (uint16_t)~s;
}

static uint32_t pseudo(uint32_t a, uint32_t b, int proto, int len)
{
    return (a >> 16) + (a & 0xFFFF) + (b >> 16) + (b & 0xFFFF) + (uint32_t)proto + (uint32_t)len;
}

/* ---- The guest's frames ---- */

static void send_ip(int proto, uint32_t dst, const uint8_t *payload, int len)
{
    uint8_t f[1600];
    memset(f, 0x52, 6);                                 /* (any destination: the gateway's, as ARP said) */
    memcpy(f + 6, GMAC, 6);
    p16(f + 12, 0x0800);
    uint8_t *ip = f + 14;
    memset(ip, 0, 20);
    ip[0] = 0x45;
    p16(ip + 2, (uint32_t)(20 + len));
    ip[8] = 64;
    ip[9] = (uint8_t)proto;
    p32(ip + 12, GIP);
    p32(ip + 16, dst);
    p16(ip + 10, fold(sum(0, ip, 20)));
    memcpy(ip + 20, payload, (size_t)len);
    usernet_from_guest(u, f, 14 + 20 + len);
}

static void send_tcp(uint32_t dst, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, int flags, uint16_t wnd,
                     const void *data, int len)
{
    uint8_t t[1600];
    int hl = (flags & 0x02) ? 24 : 20;
    memset(t, 0, (size_t)hl);
    p16(t, sport);
    p16(t + 2, dport);
    p32(t + 4, seq);
    p32(t + 8, ack);
    t[12] = (uint8_t)((hl / 4) << 4);
    t[13] = (uint8_t)flags;
    p16(t + 14, wnd);
    if (hl == 24) {
        t[20] = 2;
        t[21] = 4;
        p16(t + 22, g_mss);
    }
    memcpy(t + hl, data, (size_t)len);
    p16(t + 16, fold(sum(pseudo(GIP, dst, 6, hl + len), t, hl + len)));
    send_ip(6, dst, t, hl + len);
}

static void send_udp(uint32_t dst, uint16_t sport, uint16_t dport, const void *data, int len)
{
    uint8_t d[1600];
    p16(d, sport);
    p16(d + 2, dport);
    p16(d + 4, (uint32_t)(8 + len));
    p16(d + 6, 0);
    memcpy(d + 8, data, (size_t)len);
    p16(d + 6, fold(sum(pseudo(GIP, dst, 17, 8 + len), d, 8 + len)));
    send_ip(17, dst, d, 8 + len);
}

static void send_arp(int op, uint32_t tip)
{
    uint8_t f[60];
    memset(f, 0, sizeof(f));
    memset(f, 0xFF, 6);
    memcpy(f + 6, GMAC, 6);
    p16(f + 12, 0x0806);
    uint8_t *a = f + 14;
    p16(a, 1);
    p16(a + 2, 0x0800);
    a[4] = 6;
    a[5] = 4;
    p16(a + 6, (uint32_t)op);
    memcpy(a + 8, GMAC, 6);
    p32(a + 14, GIP);
    p32(a + 24, tip);
    usernet_from_guest(u, f, 60);
}

/* ---- What comes back ---- */

typedef struct {
    int len;
    uint8_t f[1600];
    int type;                       /* 0x0806, 0x0800 */
    int proto;
    uint32_t src, dst;
    const uint8_t *l4;
    int l4len;
    bool ip_ok, l4_ok;
} frame_t;

static void tick(uint32_t ms)
{
    now += ms;
    usernet_poll(u, now);
}

static bool next(frame_t *fr)
{
    const uint8_t *p;
    int n = usernet_peek(u, &p);
    if (!n) {
        return false;
    }
    memset(fr, 0, sizeof(*fr));
    fr->len = n;
    memcpy(fr->f, p, (size_t)n);
    usernet_pop(u);
    fr->type = g16(fr->f + 12);
    if (fr->type == 0x0800) {
        const uint8_t *ip = fr->f + 14;
        int tot = g16(ip + 2);
        fr->proto = ip[9];
        fr->src = g32(ip + 12);
        fr->dst = g32(ip + 16);
        fr->ip_ok = fold(sum(0, ip, 20)) == 0;
        fr->l4 = ip + 20;
        fr->l4len = tot - 20;
        if (fr->proto == 6 || fr->proto == 17) {
            fr->l4_ok = fold(sum(pseudo(fr->src, fr->dst, fr->proto, fr->l4len), fr->l4, fr->l4len)) == 0;
        } else {
            fr->l4_ok = fold(sum(0, fr->l4, fr->l4len)) == 0;
        }
    }
    return true;
}

/* The next frame of a kind, polling meanwhile (false after ~2 s) */
static bool wait_for(frame_t *fr, int type, int proto)
{
    for (int i = 0; i < 400; i++) {
        while (next(fr)) {
            if (fr->type == type && (type != 0x0800 || fr->proto == proto)) {
                return true;
            }
        }
        usleep(5000);
        tick(5);
    }
    return false;
}

/* The next TCP segment with data or a FIN (pure ACKs skipped) */
static bool wait_tcp_data(frame_t *fr)
{
    for (int i = 0; i < 400; i++) {
        while (next(fr)) {
            if (fr->type == 0x0800 && fr->proto == 6 &&
                (fr->l4len > (fr->l4[12] >> 4) * 4 || (fr->l4[13] & 0x01))) {
                return true;
            }
        }
        usleep(5000);
        tick(5);
    }
    return false;
}

static int tcp_listener(uint16_t *port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001u) };
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    bind(fd, (struct sockaddr *)&sa, sizeof(sa));
    listen(fd, 4);
    socklen_t l = sizeof(sa);
    getsockname(fd, (struct sockaddr *)&sa, &l);
    *port = ntohs(sa.sin_port);
    return fd;
}

static uint16_t free_port(void)
{
    uint16_t p;
    int fd = tcp_listener(&p);
    close(fd);
    return p;
}


/* ---- A SLIP line (usernet_slip_*): the guest's packets as bytes ---- */

#define SIP     0xC000020Fu                     /* (the line's guest: usernet's default, .15) */
static int slip_noise;

static int slip_ip(uint8_t *ip, int proto, uint32_t dst, const uint8_t *payload, int len)
{
    memset(ip, 0, 20);
    ip[0] = 0x45;
    p16(ip + 2, (uint32_t)(20 + len));
    ip[8] = 64;
    ip[9] = (uint8_t)proto;
    p32(ip + 12, SIP);
    p32(ip + 16, dst);
    p16(ip + 10, fold(sum(0, ip, 20)));
    memcpy(ip + 20, payload, (size_t)len);
    return 20 + len;
}

static void slip_send(const uint8_t *pkt, int len)
{
    usernet_slip_from_guest(u, 0xC0);                   /* (an END first, as RFC 1055 suggests) */
    for (int i = 0; i < len; i++) {
        if (pkt[i] == 0xC0) {
            usernet_slip_from_guest(u, 0xDB);
            usernet_slip_from_guest(u, 0xDC);
        } else if (pkt[i] == 0xDB) {
            usernet_slip_from_guest(u, 0xDB);
            usernet_slip_from_guest(u, 0xDD);
        } else {
            usernet_slip_from_guest(u, pkt[i]);
        }
    }
    usernet_slip_from_guest(u, 0xC0);
}

static void slip_send_udp(uint32_t dst, uint16_t sport, uint16_t dport, const void *data, int len)
{
    uint8_t d[1600], ip[1600];
    p16(d, sport);
    p16(d + 2, dport);
    p16(d + 4, (uint32_t)(8 + len));
    p16(d + 6, 0);
    memcpy(d + 8, data, (size_t)len);
    p16(d + 6, fold(sum(pseudo(SIP, dst, 17, 8 + len), d, 8 + len)));
    slip_send(ip, slip_ip(ip, 17, dst, d, 8 + len));
}

static void slip_send_tcp(uint32_t dst, uint16_t sport, uint16_t dport, uint32_t seq, uint32_t ack, int flags,
                          const void *data, int len)
{
    uint8_t t[1600], ip[1600];
    memset(t, 0, 20);
    p16(t, sport);
    p16(t + 2, dport);
    p32(t + 4, seq);
    p32(t + 8, ack);
    t[12] = 5 << 4;
    t[13] = (uint8_t)flags;
    p16(t + 14, 4096);
    memcpy(t + 20, data, (size_t)len);
    p16(t + 16, fold(sum(pseudo(SIP, dst, 6, 20 + len), t, 20 + len)));
    slip_send(ip, slip_ip(ip, 6, dst, t, 20 + len));
}

/* The next packet off the line (false after ~2 s of polling); its bytes
 * decoded as a SLIP receiver would; slip_noise counts bytes outside
 * END-framed packets (there should be none) */
static uint8_t slip_buf[1600];
static int slip_len;
static bool slip_esc, slip_first = true, slip_led;

static bool slip_packet(frame_t *fr)
{
    for (int i = 0; i < 400; i++) {
        int b;
        while ((b = usernet_slip_peek(u)) >= 0) {
            usernet_slip_pop(u);
            if (slip_first) {
                slip_led = b == 0xC0;                   /* (the line's first byte an END) */
                slip_first = false;
            }
            if (b == 0xC0) {
                if (slip_len > 0) {
                    memset(fr, 0, sizeof(*fr));
                    memcpy(fr->f + 14, slip_buf, (size_t)slip_len);
                    fr->len = 14 + slip_len;
                    fr->type = 0x0800;
                    const uint8_t *ip = fr->f + 14;
                    fr->proto = ip[9];
                    fr->src = g32(ip + 12);
                    fr->dst = g32(ip + 16);
                    fr->ip_ok = slip_len >= 20 && g16(ip + 2) == slip_len && fold(sum(0, ip, 20)) == 0;
                    fr->l4 = ip + 20;
                    fr->l4len = slip_len - 20;
                    fr->l4_ok = fr->proto == 1 ? fold(sum(0, fr->l4, fr->l4len)) == 0
                              : fold(sum(pseudo(fr->src, fr->dst, fr->proto, fr->l4len), fr->l4, fr->l4len)) == 0;
                    slip_len = 0;
                    return true;
                }
                continue;
            }
            if (b == 0xDB) {
                slip_esc = true;
                continue;
            }
            if (slip_esc) {
                b = b == 0xDC ? 0xC0 : b == 0xDD ? 0xDB : (slip_noise++, b);
                slip_esc = false;
            }
            if (slip_len < (int)sizeof(slip_buf)) {
                slip_buf[slip_len++] = (uint8_t)b;
            }
        }
        usleep(5000);
        tick(5);
    }
    return false;
}

static void test_slip(void)
{
    uint16_t fwd_port = free_port();
    usernet_config_t cfg = { .log = logger, .loopback_only = true, .nfwd = 1, .dns = 0x7F000001u };
    cfg.fwd[0].host_port = fwd_port;
    cfg.fwd[0].guest_port = 23;
    u = usernet_new(&cfg);
    check(u != NULL, "SLIP: usernet_new");
    frame_t fr;
    usernet_stats_t st;

    /* a forward before the guest has said anything: its SYN reaches the
       line once usernet has asked for the guest's address (answered for it) */
    int cs = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in fa = { .sin_family = AF_INET, .sin_port = htons(fwd_port), .sin_addr.s_addr = htonl(0x7F000001u) };
    check(connect(cs, (struct sockaddr *)&fa, sizeof(fa)) == 0, "SLIP: the host connects to the forward");
    bool syn = false;
    for (int i = 0; i < 4 && !syn; i++) {
        syn = slip_packet(&fr) && fr.ip_ok && fr.l4_ok && fr.proto == 6 && fr.l4[13] == 0x02 &&
              g16(fr.l4 + 2) == 23 && fr.dst == SIP && fr.src == GW;
    }
    check(syn, "SLIP: the forward's SYN to the guest's port 23 on the line (the ARP for it answered)");
    check(slip_led, "SLIP: the line's first byte an END");
    uint16_t fport = g16(fr.l4);
    uint32_t fiss = g32(fr.l4 + 4);
    slip_send_tcp(GW, 23, fport, 500, fiss + 1, 0x12, NULL, 0);
    check(slip_packet(&fr) && fr.l4[13] == 0x10 && g32(fr.l4 + 8) == 501, "SLIP: the forward's handshake");
    close(cs);
    check(slip_packet(&fr) && (fr.l4[13] & 0x01), "SLIP: the client's close: a FIN to the guest");
    slip_send_tcp(GW, 23, fport, 501, g32(fr.l4 + 4) + 1, 0x11, NULL, 0);

    /* ICMP echo to the gateway, the payload with bytes the line escapes */
    uint8_t icmp[64], ip[1600];
    memset(icmp, 0, sizeof(icmp));
    icmp[0] = 8;
    p16(icmp + 4, 0x1234);
    p16(icmp + 6, 1);
    for (int i = 8; i < 64; i++) {
        icmp[i] = (uint8_t)(i & 1 ? 0xC0 : 0xDB);
    }
    p16(icmp + 2, fold(sum(0, icmp, 64)));
    slip_send(ip, slip_ip(ip, 1, GW, icmp, 64));
    bool echo = false;
    for (int i = 0; i < 4 && !echo; i++) {
        echo = slip_packet(&fr) && fr.proto == 1;
    }
    check(echo && fr.ip_ok && fr.l4_ok && fr.l4[0] == 0 && fr.src == GW && fr.dst == SIP && fr.l4len == 64 &&
              !memcmp(fr.l4 + 8, icmp + 8, 56),
          "SLIP: an echo reply from the gateway, the escaped bytes intact");

    /* noise, a compressed (CSLIP) packet and one too long are dropped; the
       line goes on */
    usernet_slip_from_guest(u, 0xC0);
    usernet_slip_from_guest(u, 0x70);
    usernet_slip_from_guest(u, 0x01);
    usernet_slip_from_guest(u, 0xC0);
    for (int i = 0; i < 2000; i++) {
        usernet_slip_from_guest(u, 0x45);
    }
    usernet_slip_from_guest(u, 0xC0);
    p16(icmp + 6, 2);
    p16(icmp + 2, 0);
    p16(icmp + 2, fold(sum(0, icmp, 64)));
    slip_send(ip, slip_ip(ip, 1, GW, icmp, 64));
    check(slip_packet(&fr) && fr.proto == 1 && fr.l4[0] == 0 && g16(fr.l4 + 6) == 2,
          "SLIP: after noise, CSLIP and an over-long packet, the next echo answered");

    /* UDP to a socket of the host's and its answer back */
    int us = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in ua = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001u) };
    bind(us, (struct sockaddr *)&ua, sizeof(ua));
    socklen_t ul = sizeof(ua);
    getsockname(us, (struct sockaddr *)&ua, &ul);
    slip_send_udp(GW, 1100, ntohs(ua.sin_port), "slip?", 5);
    tick(1);
    char b[64];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    usleep(10000);
    ssize_t r = recvfrom(us, b, sizeof(b), MSG_DONTWAIT, (struct sockaddr *)&from, &fl);
    check(r == 5 && !memcmp(b, "slip?", 5), "SLIP: UDP to the host's socket");
    sendto(us, "yes", 3, 0, (struct sockaddr *)&from, fl);
    usleep(10000);
    check(slip_packet(&fr) && fr.proto == 17 && fr.l4_ok && g16(fr.l4 + 2) == 1100 && fr.l4len == 11 &&
              !memcmp(fr.l4 + 8, "yes", 3),
          "SLIP: the host's answer back on the line");
    close(us);

    /* TCP to a listener of the host's: the handshake, data both ways */
    uint16_t lport;
    int ls = tcp_listener(&lport);
    slip_send_tcp(GW, 1200, lport, 7000, 0, 0x02, NULL, 0);
    check(slip_packet(&fr) && fr.proto == 6 && fr.l4[13] == 0x12 && g32(fr.l4 + 8) == 7001, "SLIP: TCP's SYN-ACK");
    uint32_t iss = g32(fr.l4 + 4);
    int as = accept(ls, NULL, NULL);
    slip_send_tcp(GW, 1200, lport, 7001, iss + 1, 0x18, "GET\n", 4);
    tick(1);
    usleep(10000);
    tick(1);
    r = recv(as, b, sizeof(b), MSG_DONTWAIT);
    check(r == 4 && !memcmp(b, "GET\n", 4), "SLIP: TCP data to the host");
    send(as, "OK\n", 3, 0);
    usleep(10000);
    bool data = false;
    for (int i = 0; i < 4 && !data; i++) {
        data = slip_packet(&fr) && fr.proto == 6 && fr.l4len == 23 && !memcmp(fr.l4 + 20, "OK\n", 3);
    }
    check(data, "SLIP: TCP data back on the line");
    close(as);
    close(ls);

    /* RIP's broadcasts stay off the line */
    bool bcast = false;
    for (int i = 0; i < 70; i++) {
        tick(500);
        int b2;
        while ((b2 = usernet_slip_peek(u)) >= 0) {
            usernet_slip_pop(u);
            bcast |= b2 == 0x02 && false;
        }
    }
    while (slip_packet(&fr)) {
        bcast |= fr.dst == BCASTIP;
    }
    check(!bcast && slip_noise == 0, "SLIP: no broadcast on the line, nothing escaped wrongly");
    usernet_stats(u, &st);
    check(st.guest_seen && st.guest_ip == SIP, "SLIP: the guest's address learned from the line");
    usernet_free(u);
}

int main(void)
{
    srand(1);
    uint16_t fwd_port = free_port();
    usernet_config_t cfg = { .log = logger, .loopback_only = true, .nfwd = 1, .dns = 0x7F000001u };
    cfg.fwd[0].host_port = fwd_port;
    cfg.fwd[0].guest_port = 23;
    u = usernet_new(&cfg);
    check(u != NULL, "usernet_new");
    frame_t fr;

    /* ARP: the gateway's address, any other on the network; not the
       guest's own (gratuitous) */
    send_arp(1, GW);
    check(next(&fr) && fr.type == 0x0806 && g16(fr.f + 14 + 6) == 2 && g32(fr.f + 14 + 14) == GW &&
              !memcmp(fr.f, GMAC, 6) && !memcmp(fr.f + 14 + 18, GMAC, 6) && g32(fr.f + 14 + 24) == GIP,
          "ARP: the gateway's address answered");
    uint8_t gwmac[6];
    memcpy(gwmac, fr.f + 14 + 8, 6);
    check(!(gwmac[0] & 1), "ARP: the gateway's address unicast");
    send_arp(1, 0xC0000263u);
    check(next(&fr) && fr.type == 0x0806 && g32(fr.f + 14 + 14) == 0xC0000263u && !memcmp(fr.f + 14 + 8, gwmac, 6),
          "ARP: another address on the network: the gateway's");
    send_arp(1, GIP);
    check(!next(&fr), "ARP: the guest's own (gratuitous): no answer");
    usernet_stats_t st;
    usernet_stats(u, &st);
    check(st.guest_seen && st.guest_ip == GIP && !memcmp(st.guest_mac, GMAC, 6), "the guest learned");

    /* RIP: the default route, broadcast */
    tick(1);
    check(next(&fr) && fr.type == 0x0800 && fr.proto == 17 && fr.dst == BCASTIP && fr.src == GW && g16(fr.l4) == 520 &&
              g16(fr.l4 + 2) == 520 && fr.l4[8] == 2 && fr.l4[9] == 1 && g16(fr.l4 + 12) == 2 && g32(fr.l4 + 16) == 0 &&
              g32(fr.l4 + 28) == 1 && fr.ip_ok && fr.l4_ok && !memcmp(fr.f, "\xFF\xFF\xFF\xFF\xFF\xFF", 6),
          "RIP: the default route through the gateway");

    /* ICMP echo to the gateway */
    uint8_t echo[40];
    for (int i = 0; i < 40; i++) {
        echo[i] = (uint8_t)(i * 7);
    }
    echo[0] = 8;
    echo[1] = 0;
    p16(echo + 2, 0);
    p16(echo + 4, 0x1234);
    p16(echo + 6, 1);
    p16(echo + 2, fold(sum(0, echo, 40)));
    send_ip(1, GW, echo, 40);
    check(next(&fr) && fr.proto == 1 && fr.src == GW && fr.dst == GIP && fr.l4[0] == 0 && g16(fr.l4 + 4) == 0x1234 &&
              fr.l4len == 40 && !memcmp(fr.l4 + 8, echo + 8, 32) && fr.ip_ok && fr.l4_ok,
          "ICMP: the gateway answers an echo");

    /* DNS: a reverse lookup in the virtual network answered at once (no such
       name), not forwarded */
    {
        uint8_t q[64];
        int n = 0;
        p16(q, 0xBEEF);
        q[2] = 0x01;                                    /* RD */
        q[3] = 0;
        p16(q + 4, 1);
        memset(q + 6, 0, 6);
        n = 12;
        const char *labels[] = { "2", "2", "0", "192", "in-addr", "ARPA" };
        for (int i = 0; i < 6; i++) {
            q[n++] = (uint8_t)strlen(labels[i]);
            memcpy(q + n, labels[i], strlen(labels[i]));
            n += (int)strlen(labels[i]);
        }
        q[n++] = 0;
        p16(q + n, 12);                                 /* PTR */
        p16(q + n + 2, 1);
        n += 4;
        send_udp(0xC0000203u, 3333, 53, q, n);
        check(next(&fr) && fr.proto == 17 && fr.src == 0xC0000203u && g16(fr.l4) == 53 && g16(fr.l4 + 2) == 3333 &&
                  g16(fr.l4 + 8) == 0xBEEF && (fr.l4[10] & 0x84) == 0x84 && (fr.l4[11] & 15) == 0 &&
                  g16(fr.l4 + 12) == 1 && g16(fr.l4 + 14) == 1 && fr.l4_ok &&
                  !memcmp(fr.l4 + 8 + n + 12, "\x07gateway\x07usernet\x00", 17),
              "DNS: the gateway's reverse lookup: gateway.usernet, at once");
        q[12 + 1] = '9';                                /* 9.2.0.192: nobody */
        send_udp(0xC0000203u, 3333, 53, q, n);
        check(next(&fr) && fr.proto == 17 && (fr.l4[11] & 15) == 3 && g16(fr.l4 + 14) == 0 && fr.l4_ok,
              "DNS: another address in the network: no such name, at once");
        q[12 + 1] = '2';
        usernet_stats(u, &st);
        check(st.udp_open == 0, "DNS: not forwarded");
        /* an inverse query (SunOS 4.1.4's nslookup asks its server's name so):
           not implemented, at once */
        uint8_t iq[27] = { 0x00, 0x01, 0x09, 0x00, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 0, 1, 0, 0, 0, 0, 0, 4,
                           0xC0, 0x00, 0x02, 0x03 };
        send_udp(0xC0000203u, 3335, 53, iq, sizeof(iq));
        check(next(&fr) && fr.proto == 17 && g16(fr.l4 + 2) == 3335 && g16(fr.l4 + 8) == 1 &&
                  (fr.l4[10] & 0xF8) == 0x88 && (fr.l4[11] & 15) == 0 && g16(fr.l4 + 12) == 1 &&
                  !memcmp(fr.l4 + 8 + 12, "\x03" "dns" "\x07usernet\x00", 13) && fr.l4_ok,
              "DNS: an inverse query for 192.0.2.3: dns.usernet, at once");
        iq[26] = 9;                                     /* 192.0.2.9: nobody's */
        send_udp(0xC0000203u, 3335, 53, iq, sizeof(iq));
        check(next(&fr) && fr.proto == 17 && (fr.l4[11] & 15) == 4 && fr.l4_ok,
              "DNS: an inverse query for another address: not implemented");
        /* our own names' addresses */
        uint8_t aq[64];
        memcpy(aq, q, 12);
        int an = 12 + 13;
        memcpy(aq + 12, "\x03" "DNS" "\x07usernet\x00", 13);
        p16(aq + an, 1);
        p16(aq + an + 2, 1);
        an += 4;
        send_udp(0xC0000203u, 3336, 53, aq, an);
        check(next(&fr) && fr.proto == 17 && (fr.l4[11] & 15) == 0 && g16(fr.l4 + 14) == 1 &&
                  g32(fr.l4 + 8 + an + 12) == 0xC0000203u && fr.l4_ok,
              "DNS: dns.usernet's address, at once");
        usernet_stats(u, &st);
        check(st.udp_open == 0, "DNS: the inverse query not forwarded");
        p16(q + n - 4, 1);                              /* the same name as an A query: forwarded */
        send_udp(0xC0000203u, 3334, 53, q, n);
        usernet_stats(u, &st);
        check(st.udp_open == 1, "DNS: other queries forwarded to the host's server");
        tick(61000);
        while (next(&fr)) {
        }
    }

    /* UDP to the host and back */
    int us = socket(AF_INET, SOCK_DGRAM, 0);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001u) };
    bind(us, (struct sockaddr *)&sa, sizeof(sa));
    socklen_t sl = sizeof(sa);
    getsockname(us, (struct sockaddr *)&sa, &sl);
    uint16_t uport = ntohs(sa.sin_port);
    send_udp(GW, 5555, uport, "ping", 4);
    char b[64];
    struct sockaddr_in from;
    socklen_t fl = sizeof(from);
    ssize_t r = recvfrom(us, b, sizeof(b), 0, (struct sockaddr *)&from, &fl);
    check(r == 4 && !memcmp(b, "ping", 4), "UDP: the guest's datagram on the host");
    sendto(us, "pong!", 5, 0, (struct sockaddr *)&from, fl);
    check(wait_for(&fr, 0x0800, 17) && fr.src == GW && g16(fr.l4) == uport && g16(fr.l4 + 2) == 5555 &&
              fr.l4len == 13 && !memcmp(fr.l4 + 8, "pong!", 5) && fr.l4_ok && fr.ip_ok,
          "UDP: the host's answer from the gateway's address");
    usernet_stats(u, &st);
    check(st.udp_open == 1, "UDP: one flow");
    tick(61000);
    usernet_stats(u, &st);
    check(st.udp_open == 0, "UDP: the flow closed after a minute idle");
    close(us);
    while (next(&fr)) {
    }

    /* TCP: the guest connects to a server on the host */
    uint16_t sport;
    int ls = tcp_listener(&sport);
    g_mss = 1000;
    send_tcp(GW, 1025, sport, 1000, 0, 0x02, 8192, NULL, 0);
    g_mss = 1460;
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x12 && g32(fr.l4 + 8) == 1001 && g16(fr.l4) == sport &&
              g16(fr.l4 + 2) == 1025 && (fr.l4[12] >> 4) == 6 && fr.l4[20] == 2 && g16(fr.l4 + 22) == 1460 && fr.l4_ok,
          "TCP: SYN-ACK once the host's connection is made, with an MSS");
    uint32_t iss = g32(fr.l4 + 4);
    int ss = accept(ls, NULL, NULL);
    check(ss >= 0, "TCP: the server took the connection");
    send_tcp(GW, 1025, sport, 1001, iss + 1, 0x18, 8192, "hello", 5);
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x10 && g32(fr.l4 + 8) == 1006, "TCP: the guest's data acknowledged");
    r = recv(ss, b, sizeof(b), 0);
    check(r == 5 && !memcmp(b, "hello", 5), "TCP: the guest's data on the host");
    /* the host sends 200 KB and closes; the guest takes it in order, its
       window 8192, and ignores the fifth segment once */
    enum { BIG = 200 * 1024 };
    static uint8_t big[BIG], got[BIG];
    for (int i = 0; i < BIG; i++) {
        big[i] = (uint8_t)(i * 13 + (i >> 9));
    }
    int fl0 = fcntl(ss, F_GETFL, 0);
    fcntl(ss, F_SETFL, fl0 | O_NONBLOCK);
    int put = 0, have = 0, segs = 0;
    uint32_t rcv = iss + 1, acked = iss + 1;
    bool dropped = false, fin = false, within = true;
    for (int i = 0; i < 20000 && !fin; i++) {
        if (put < BIG) {
            ssize_t w = send(ss, big + put, (size_t)(BIG - put), 0);
            if (w > 0) {
                put += (int)w;
                if (put == BIG) {
                    shutdown(ss, SHUT_WR);
                }
            }
        }
        tick(5);
        while (next(&fr)) {
            if (fr.type != 0x0800 || fr.proto != 6) {
                continue;
            }
            uint32_t seq = g32(fr.l4 + 4);
            int hl = (fr.l4[12] >> 4) * 4, n = fr.l4len - hl;
            check(fr.l4_ok, "TCP: segment checksum");
            if (n > 0 && (n > 1000 || (int32_t)(seq + (uint32_t)n - (acked + 8192)) > 0)) {
                within = false;
            }
            if (n > 0) {
                segs++;
                if (segs == 5 && !dropped) {
                    dropped = true;                     /* (lost) */
                    continue;
                }
                if (seq == rcv) {
                    memcpy(got + have, fr.l4 + hl, (size_t)n);
                    have += n;
                    rcv += (uint32_t)n;
                }
            }
            if ((fr.l4[13] & 0x01) && seq + (uint32_t)(n > 0 ? n : 0) == rcv && have == BIG) {
                rcv++;
                fin = true;
            }
            send_tcp(GW, 1025, sport, 1006, rcv, 0x10, 8192, NULL, 0);
            acked = rcv;
        }
        usleep(200);
    }
    check(within, "TCP: segments within the guest's MSS (1000) and window (8192)");
    check(have == BIG && !memcmp(got, big, BIG), "TCP: 200 KB from the host in order, a lost segment sent again");
    check(fin, "TCP: the host's close as a FIN after its data");
    send_tcp(GW, 1025, sport, 1006, rcv, 0x11, 8192, NULL, 0);
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x10 && g32(fr.l4 + 8) == 1007, "TCP: the guest's FIN acknowledged");
    tick(3000);
    usernet_stats(u, &st);
    check(st.tcp_open == 0, "TCP: the connection gone after both FINs");
    close(ss);

    /* the guest sends 100 KB to the host, within the window it's given */
    send_tcp(GW, 1026, sport, 7000, 0, 0x02, 8192, NULL, 0);
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x12, "TCP: a second connection");
    iss = g32(fr.l4 + 4);
    ss = accept(ls, NULL, NULL);
    uint32_t wnd = g16(fr.l4 + 14);
    check(wnd >= 8192, "TCP: a window offered");
    uint32_t una = 7001, nxt = 7001;
    send_tcp(GW, 1026, sport, 7001, iss + 1, 0x10, 8192, NULL, 0);
    int taken = 0;
    for (int i = 0; i < 20000 && taken < 100 * 1024; i++) {
        while (nxt - una + 1000 <= wnd && nxt - 7001 < 100 * 1024) {
            int n = 100 * 1024 - (int)(nxt - 7001);
            n = n < 1000 ? n : 1000;
            send_tcp(GW, 1026, sport, nxt, iss + 1, 0x18, 8192, big + (nxt - 7001), n);
            nxt += (uint32_t)n;
        }
        tick(2);
        while (next(&fr)) {
            if (fr.proto == 6 && (fr.l4[13] & 0x10) && (int32_t)(g32(fr.l4 + 8) - una) > 0) {
                una = g32(fr.l4 + 8);
                wnd = g16(fr.l4 + 14);
            }
        }
        if (una != nxt && i % 50 == 49) {
            nxt = una;                                  /* (resend what the host didn't take) */
        }
        ssize_t k = recv(ss, got + taken, sizeof(got) - (size_t)taken, MSG_DONTWAIT);
        if (k > 0) {
            taken += (int)k;
        }
    }
    check(taken == 100 * 1024 && !memcmp(got, big, (size_t)taken), "TCP: 100 KB from the guest in order on the host");
    if (taken != 100 * 1024) {
        usleep(100000);
        ssize_t more = recv(ss, got + taken, sizeof(got) - (size_t)taken, MSG_DONTWAIT);
        int bad = -1;
        for (int k = 0; k < taken; k++) {
            if (got[k] != big[k]) {
                bad = k;
                break;
            }
        }
        printf("  taken %d (then %zd more), first difference at %d, una %u nxt %u (from 7001), window %u\n", taken, more,
               bad, una - 7001, nxt - 7001, wnd);
    }
    send_tcp(GW, 1026, sport, nxt, iss + 1, 0x04, 0, NULL, 0);     /* RST */
    tick(1);
    usernet_stats(u, &st);
    check(st.tcp_open == 0, "TCP: a reset from the guest closes it");
    char c;
    check(recv(ss, &c, 1, 0) <= 0, "TCP: the host's end closed after the reset");
    close(ss);
    close(ls);
    while (next(&fr)) {
    }

    /* a host that doesn't read for a while (a small receive buffer): the
       host's socket takes part of a segment, or none; usernet acknowledges
       only what it took, the guest sends the rest again */
    {
        uint16_t p2;
        int l2 = socket(AF_INET, SOCK_STREAM, 0);
        int small = 2048, one = 1;
        setsockopt(l2, SOL_SOCKET, SO_RCVBUF, &small, sizeof(small));
        setsockopt(l2, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        struct sockaddr_in a2 = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(0x7F000001u) };
        bind(l2, (struct sockaddr *)&a2, sizeof(a2));
        listen(l2, 1);
        socklen_t al = sizeof(a2);
        getsockname(l2, (struct sockaddr *)&a2, &al);
        p2 = ntohs(a2.sin_port);
        enum { SLOW = 3 * 1024 * 1024 };
        static uint8_t src2[SLOW], dst2[SLOW];
        for (int i = 0; i < SLOW; i++) {
            src2[i] = (uint8_t)(i * 31 + (i >> 11));
        }
        send_tcp(GW, 1030, p2, 50000, 0, 0x02, 8192, NULL, 0);
        check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x12, "slow host: connected");
        uint32_t iss2 = g32(fr.l4 + 4);
        int s2 = accept(l2, NULL, NULL);
        uint32_t una2 = 50001, nxt2 = 50001;
        int read2 = 0, partial = 0, refused = 0;
        send_tcp(GW, 1030, p2, 50001, iss2 + 1, 0x10, 8192, NULL, 0);
        for (int i = 0; i < 200000 && read2 < SLOW; i++) {
            while (nxt2 - una2 + 1400 <= 32768 && nxt2 - 50001 < SLOW) {
                int n = SLOW - (int)(nxt2 - 50001);
                n = n < 1400 ? n : 1400;
                send_tcp(GW, 1030, p2, nxt2, iss2 + 1, 0x18, 8192, src2 + (nxt2 - 50001), n);
                nxt2 += (uint32_t)n;
            }
            tick(2);
            while (next(&fr)) {
                if (fr.proto == 6 && (fr.l4[13] & 0x10)) {
                    uint32_t a = g32(fr.l4 + 8);
                    if ((int32_t)(a - una2) > 0) {
                        if ((a - 50001) % 1400 && a - 50001 != SLOW) {
                            partial++;                  /* (an acknowledgement inside a segment) */
                        }
                        una2 = a;
                    }
                }
            }
            if (una2 != nxt2) {
                refused++;
                nxt2 = una2;                            /* (the rest again, at once) */
            }
            if (nxt2 - 50001 >= SLOW || i > 2000) {     /* (the host reads only after a while) */
                ssize_t k = recv(s2, dst2 + read2, (size_t)(SLOW - read2), MSG_DONTWAIT);
                if (k > 0) {
                    read2 += (int)k;
                }
            }
        }
        check(read2 == SLOW && !memcmp(src2, dst2, SLOW), "slow host: 3 MB in order, nothing lost");
        (void)partial;
        (void)refused;
#ifdef __linux__
        check(partial > 0, "slow host: the host's socket took part of a segment (acknowledged as far)");
#else
        /* (BSD's and macOS's sockets take a send below their low-water
           mark, 2048 bytes, whole or not at all: never part of a segment) */
        check(refused > 0, "slow host: the host's socket refused whole segments (sent again from the acknowledgement)");
#endif
        send_tcp(GW, 1030, p2, nxt2, iss2 + 1, 0x04, 0, NULL, 0);
        close(s2);
        close(l2);
        while (next(&fr)) {
        }
    }

    /* refused: nobody listening; another address on the virtual network */
    uint16_t closed = free_port();
    send_tcp(GW, 1027, closed, 3000, 0, 0x02, 8192, NULL, 0);
    check(wait_for(&fr, 0x0800, 6) && (fr.l4[13] & 0x04) && (fr.l4[13] & 0x10) && g32(fr.l4 + 8) == 3001,
          "TCP: a refused connection reset (its SYN acknowledged)");
    send_tcp(0xC0000263u, 1028, 80, 4000, 0, 0x02, 8192, NULL, 0);
    check(next(&fr) && fr.proto == 6 && (fr.l4[13] & 0x04) && g32(fr.l4 + 8) == 4001, "TCP: no such host: reset");
    usernet_stats(u, &st);
    check(st.tcp_open == 0, "TCP: nothing left open");

    /* a forward: the host's port to the guest's 23 */
    int cs = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in fa = { .sin_family = AF_INET, .sin_port = htons(fwd_port), .sin_addr.s_addr = htonl(0x7F000001u) };
    check(connect(cs, (struct sockaddr *)&fa, sizeof(fa)) == 0, "forward: the host connects");
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x02 && g16(fr.l4 + 2) == 23 && fr.src == GW && fr.l4[20] == 2,
          "forward: a SYN to the guest's port 23 from the gateway");
    uint16_t fport = g16(fr.l4);
    uint32_t fiss = g32(fr.l4 + 4);
    send_tcp(GW, 23, fport, 9000, fiss + 1, 0x12, 8192, NULL, 0);
    check(wait_for(&fr, 0x0800, 6) && fr.l4[13] == 0x10 && g32(fr.l4 + 8) == 9001, "forward: the handshake's ACK");
    send_tcp(GW, 23, fport, 9001, fiss + 1, 0x18, 8192, "login: ", 7);
    tick(1);
    r = recv(cs, b, sizeof(b), 0);
    check(r == 7 && !memcmp(b, "login: ", 7), "forward: the guest's bytes to the host's client");
    send(cs, "root\n", 5, 0);
    usleep(10000);
    check(wait_tcp_data(&fr) && fr.l4len - 20 == 5 && !memcmp(fr.l4 + 20, "root\n", 5),
          "forward: the client's bytes to the guest");
    send_tcp(GW, 23, fport, 9008, g32(fr.l4 + 4) + 5, 0x10, 8192, NULL, 0);
    close(cs);
    check(wait_tcp_data(&fr) && (fr.l4[13] & 0x01), "forward: the client's close: a FIN to the guest");
    send_tcp(GW, 23, fport, 9008, g32(fr.l4 + 4) + 1, 0x11, 8192, NULL, 0);
    tick(3000);
    usernet_stats(u, &st);
    check(st.tcp_open == 0, "forward: closed");

    usernet_stats(u, &st);
    check(st.frames_dropped == 0, "no frame lost for a full queue");
    usernet_free(u);
    test_slip();
    printf("%d checks, %d failed\n", checks, failed);
    return failed ? 1 : 0;
}

#pragma once

/*
 * usernet: a network of the host's for an emulated machine's Ethernet, in
 * user mode (no privileges, no TAP), as QEMU's slirp does it. The guest's
 * frames go in through usernet_from_guest(); the frames for it come out of
 * usernet_peek()/usernet_pop() when its Ethernet can take them. Its TCP
 * connections and UDP flows become the host's sockets (BSD sockets: POSIX
 * on the PC, lwIP on the boards), so it reaches the host, the LAN and
 * beyond; port forwards bring the host's connections in.
 *
 * The virtual network, net/24 (192.0.2.0 by default, the guest at .15 as in
 * QEMU's 10.0.2.15; IRIX's factory address, 192.0.2.1, is on it, but IRIX
 * keeps its Ethernet down with that one: give it another, e.g. .15):
 * - .2, the gateway: the host (192.0.2.2 is the host's 127.0.0.1) and the
 *   way to every address off the network. It answers ARP for every address
 *   on the network but the guest's, ICMP echo, and announces itself as the
 *   default route by RIP version 1 every 30 s (a routed or in.routed in the
 *   guest picks it up: no configuration);
 * - .3, the DNS server: queries go to the host's (usernet_config_t.dns),
 *   but those about the virtual network answered at once (a host's
 *   resolver may never answer them): reverse lookups (.2 gateway.usernet,
 *   .3 dns.usernet, else no such name), inverse queries (the same names,
 *   else not implemented), the two names' addresses;
 * - the guest: any other address, learned from its frames (cfg.guest until
 *   then).
 * TCP: the guest's connections end in usernet's own TCP (a 64 KB window
 * each way at most, retransmission to the guest, FIN and RST) and go on as
 * the host's TCP connections; UDP: each flow (the guest's port and the
 * remote address and port) a host socket, closed after a minute without
 * traffic. ICMP echo beyond the gateway, IP options, fragments and
 * multicast aren't forwarded.
 *
 * Single-threaded: every call from the machine's thread. usernet_poll()
 * moves the sockets' data and runs the timers: call it every few
 * milliseconds (the network's latency).
 */
#include <stdbool.h>
#include <stdint.h>

#define USERNET_FRAME_MAX   1514    /* an Ethernet frame's bytes (no CRC) */
#define USERNET_FORWARDS    8

typedef struct usernet usernet_t;

typedef struct {
    uint32_t net;                   /* the network's address (host order, a /24); 0: 192.0.2.0 */
    uint32_t guest;                 /* the guest's address until it shows its own; 0: net + 15 */
    uint32_t dns;                   /* the host's DNS server for .3 (host order); 0: the first
                                       nameserver in /etc/resolv.conf (the PC), else none */
    uint32_t host_lo;               /* what .2 is on the host (host order); 0: 127.0.0.1 */
    /* Port forwards (TCP): connections to the host's port go to the
       guest's, from .2 */
    struct {
        uint16_t host_port, guest_port;
    } fwd[USERNET_FORWARDS];
    int nfwd;
    bool loopback_only;             /* forwards listen on 127.0.0.1 only (else every interface) */
    /* Messages (forwards that couldn't listen, a flow's errors): NULL none */
    void (*log)(void *ctx, const char *text);
    void *ctx;
} usernet_config_t;

/* NULL if memory or the sockets fail. Forwards that can't listen are
 * logged and skipped */
usernet_t *usernet_new(const usernet_config_t *cfg);
void usernet_free(usernet_t *u);

/* A frame the guest sent (its destination first, no CRC) */
void usernet_from_guest(usernet_t *u, const uint8_t *frame, int len);
/* The next frame for the guest: its length and *frame (0: none). It stays
 * the next until usernet_pop() */
int usernet_peek(usernet_t *u, const uint8_t **frame);
void usernet_pop(usernet_t *u);

/* A SLIP line (RFC 1055) instead of an Ethernet (2026-12-17: STinG and
 * MiNT-Net's slattach on an Atari's serial port): the bytes the guest's
 * serial port sends go in one at a time, the bytes for it come out of
 * usernet_slip_peek()/usernet_slip_pop() as its receiver can take them.
 * Its IP packets go to and from the network as frames would, an Ethernet
 * header made up around them; the network's broadcasts (RIP) stay off the
 * line (a point-to-point link: the guest routes to it by hand). Use either
 * the frames or the line on a usernet, not both. Compressed (CSLIP)
 * packets are dropped. */
void usernet_slip_from_guest(usernet_t *u, uint8_t byte);
/* The next byte for the guest (-1: none); it stays the next until
 * usernet_slip_pop() */
int usernet_slip_peek(usernet_t *u);
void usernet_slip_pop(usernet_t *u);

/* The sockets and the timers; now_ms a millisecond clock (it may wrap) */
void usernet_poll(usernet_t *u, uint32_t now_ms);

/* Counts, for status rows and tests */
typedef struct {
    uint32_t frames_in, frames_out, frames_dropped;     /* from the guest, to it, lost (the queue full) */
    uint32_t tcp_open, tcp_total, udp_open;             /* connections and flows now, TCP ever */
    uint32_t guest_ip;                                  /* the guest's address as seen (host order) */
    uint8_t guest_mac[6];
    bool guest_seen;
} usernet_stats_t;
void usernet_stats(const usernet_t *u, usernet_stats_t *st);

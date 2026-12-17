#pragma once

/*
 * The Zilog Z8530 SCC (Serial Communications Controller), asynchronous
 * mode, from Zilog's SCC/ESCC User Manual: two channels (A and B), each a
 * control port (WR0's pointer, then the register pointed at) and a data
 * port (the transmit and receive buffers); the baud rate generator and the
 * clock modes time each character; the receiver's three-byte FIFO; the
 * interrupt pending bits (receive, transmit, external/status: DCD, CTS,
 * break and the baud rate generator's zero count) and the master
 * interrupt enable; RR2's vector, modified by status in channel B.
 *
 * Not here: the synchronous modes (SDLC, bisync: CRC, hunt, flags), the
 * DPLL, DMA requests (wait/request pins), the interrupt acknowledge cycle's
 * own state (z8530_vector() gives its vector, for the Atari TT; a machine
 * that has none, like Sun's, reads RR2 and RR3: the interrupts-under-service
 * bits never set). Lines a machine leaves alone:
 * DCD and CTS asserted, no break.
 *
 * Shared (esp32emu): esp32sun's SPARCstation 1, esp32sgi's IRIS Indigo and
 * esp32ste's TT (sdltt);
 * esp32sun's components/sun4c/test/chips_test.c tests it.
 *
 * No machine here: time is the machine's (`time_hz` units a second), the
 * characters go out through a callback when their last bit is sent, and
 * come in through z8530_receive().
 */
#include <stdbool.h>
#include <stdint.h>

enum { Z8530_A, Z8530_B };

typedef struct {
    uint32_t pclk;                  /* PCLK, Hz (a source for the baud rate generator) */
    uint32_t rtxc;                  /* the RTxC pins' clock, Hz (0: none) */
    uint32_t time_hz;               /* the machine's time units a second */
    void *ctx;
    void (*tx)(void *ctx, int channel, uint8_t byte);   /* a character sent */
    void (*irq)(void *ctx, bool on);                     /* the /INT pin (asserted: on) */
} z8530_config_t;

typedef struct {
    uint8_t wr[16];
    uint8_t ptr;                    /* WR0's register pointer for the next control access */
    /* transmitter */
    uint8_t tx_buf;
    bool tx_full;                   /* the buffer holds a character */
    bool tx_shifting;               /* the shift register sends one */
    uint8_t tx_shift;
    uint64_t tx_end;                /* when its last bit is out */
    bool tx_ip;                     /* transmit buffer empty interrupt pending */
    bool tx_armed;                  /* a character was written since the last reset (the IP may set) */
    /* receiver */
    uint8_t rx_fifo[3];
    int rx_n;
    bool rx_overrun;
    bool rx_first;                  /* "interrupt on first character": armed */
    uint64_t rx_next;               /* when the next host character may land */
    uint8_t rx_queue[256];          /* the host's characters waiting for the line */
    unsigned rx_head, rx_tail;
    /* external/status */
    bool dcd, cts, brk;
    bool ext_ip;
    uint8_t rr0_latched;            /* RR0's status bits held while ext_ip */
    /* the baud rate generator's zero count (an external/status source) */
    uint64_t brg_start;             /* when its count began (its enable, a new time constant) */
    uint64_t zc_next;               /* the zero count that will set ext_ip (UINT64_MAX: none armed) */
} z8530_channel_t;

typedef struct {
    z8530_config_t cfg;
    z8530_channel_t ch[2];
    uint8_t wr2, wr9;               /* the shared registers */
    bool irq;
    uint64_t now;
} z8530_t;

void z8530_init(z8530_t *s, const z8530_config_t *cfg);
/* The hardware reset (the /RD and /WR pins together, or WR9's 11) */
void z8530_reset(z8530_t *s, uint64_t now);
/* A bus access: channel A or B, the control port or the data port */
uint8_t z8530_read(z8530_t *s, int channel, bool data, uint64_t now);
void z8530_write(z8530_t *s, int channel, bool data, uint8_t v, uint64_t now);
/* The machine's time moves on: characters sent and received by now */
void z8530_sync(z8530_t *s, uint64_t now);
/* When something will next happen (UINT64_MAX: nothing planned) */
uint64_t z8530_next_event(const z8530_t *s);
/* A character from outside for a channel's receiver (queued: it lands at
 * the line's rate, when the FIFO has room); false if the queue is full
 */
bool z8530_receive(z8530_t *s, int channel, uint8_t byte, uint64_t now);
/* The interrupt acknowledge's vector, for a machine with that cycle (the
 * Atari TT's level-5 interrupt): WR2 as written, or with the highest
 * pending source's code in it (as RR2 reads in channel B) when WR9's VIS
 * says the vector includes status; *none set when WR9's NV says the chip
 * puts no vector out
 */
uint8_t z8530_vector(const z8530_t *s, bool *none);
/* The modem lines a machine wires (asserted: true) and a break */
void z8530_set_lines(z8530_t *s, int channel, bool dcd, bool cts, bool brk, uint64_t now);

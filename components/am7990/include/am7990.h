#pragma once

/*
 * The AMD Am7990 LANCE (Local Area Network Controller for Ethernet), the
 * SPARCstation 1's Ethernet controller (esp32sun; here since 2026-12-17,
 * for the Atari TT's Riebl VME card too), from AMD's Am7990 Technical Manual
 * (1986): the register address port (RAP) and data port (RDP), CSR0's
 * status and control bits, CSR1-2 (the initialization block's address)
 * and CSR3 (BSWP, ACON, BCON), the initialization block (mode, physical
 * address, logical address filter, the descriptor rings), the transmit
 * and receive rings' descriptors and their polling, the INTR pin, the
 * hard reset and STOP.
 *
 * The wire: with a transceiver on the AUI port (`wire_send`, the host's
 * network: esp32emu's usernet) a frame goes out whole as its last bit
 * leaves and the host's come in through am7990_wire_receive(): the address
 * filter, the receive ring, the CRC stored after the frame as the LANCE
 * does. Without one nothing answers, so RENA never rises while it
 * transmits (LCAR, loss of carrier, in TMD3) and no heartbeat follows
 * (CERR in CSR0); nothing is received from the wire. Internal loopback
 * (the mode's LOOP and INTL) reaches the receiver either way: the frame
 * (and its CRC unless DTCR) through the address filter into the receive
 * ring; external loopback (LOOP alone) the same with a transceiver (its
 * cable returns it), nothing put on the host's network. Not here:
 * collisions (COLL forces none), BABL, the silo's underflow and overflow
 * timing.
 *
 * Memory goes through the machine (the LANCE's 24-bit addresses; the bus
 * puts the byte at an even address on DAL15:8, as the SPARCstation's
 * S4-DMA does): the initialization block and the descriptors are 16-bit
 * words that way, the frames' bytes swapped in pairs unless BSWP.
 *
 * No machine here: time is the machine's (`time_hz` units a second).
 */
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t time_hz;
    void *ctx;
    /* n bytes at a 24-bit address through the LANCE's DMA: 0, or nonzero
     * when the memory gives no READY (a memory error: MERR)
     */
    int (*dma_read)(void *ctx, uint32_t addr, uint8_t *buf, int n);
    int (*dma_write)(void *ctx, uint32_t addr, const uint8_t *buf, int n);
    /* Whether the bus is granted to the LANCE now (HOLDA): when it isn't,
     * the LANCE waits. NULL: always
     */
    bool (*dma_granted)(void *ctx);
    void (*irq)(void *ctx, bool on);            /* INTR (asserted: on) */
    /* The transceiver: a frame on the wire (destination first, no CRC), as
     * its last bit leaves. NULL: none (LCAR and CERR, nothing received)
     */
    void (*wire_send)(void *ctx, const uint8_t *frame, int len);
} am7990_config_t;

/* CSR0's bits */
enum {
    AM7990_ERR = 0x8000, AM7990_BABL = 0x4000, AM7990_CERR = 0x2000, AM7990_MISS = 0x1000,
    AM7990_MERR = 0x0800, AM7990_RINT = 0x0400, AM7990_TINT = 0x0200, AM7990_IDON = 0x0100,
    AM7990_INTR = 0x0080, AM7990_INEA = 0x0040, AM7990_RXON = 0x0020, AM7990_TXON = 0x0010,
    AM7990_TDMD = 0x0008, AM7990_STOP = 0x0004, AM7990_STRT = 0x0002, AM7990_INIT = 0x0001,
};

#define AM7990_FRAME_MAX    1536    /* the frame's bytes kept (Ethernet's largest is 1518) */

typedef struct {
    am7990_config_t cfg;
    uint64_t now;
    uint16_t rap;
    uint16_t csr0;                  /* the stored bits (not ERR, INTR) */
    uint16_t csr1, csr2, csr3;
    /* the initialization block as read */
    bool initialized;
    uint16_t mode;
    uint8_t padr[6];                /* in the order the bytes go on the wire */
    uint16_t ladrf[4];
    uint32_t rdra, tdra;
    int rlen, tlen;                 /* entries */
    int rx, tx;                     /* the current entries */
    /* events */
    uint64_t init_at;               /* the initialization block read by then */
    uint64_t poll_at;               /* the next look at the transmit ring */
    uint64_t sent_at;               /* the frame on the wire done */
    /* the frame on the wire */
    int sent_entry;                 /* its last descriptor */
    uint16_t sent_tmd1, sent_tmd3;
    uint8_t frame[AM7990_FRAME_MAX + 4];    /* (the bytes past the largest frame aren't kept) */
    int frame_n;
    bool irq;
} am7990_t;

void am7990_init(am7990_t *l, const am7990_config_t *cfg);
/* The RESET pin */
void am7990_reset(am7990_t *l, uint64_t now);
/* The bus: ADR 0 the data port (RDP), 1 the address port (RAP) */
uint16_t am7990_read(am7990_t *l, int adr, uint64_t now);
void am7990_write(am7990_t *l, int adr, uint16_t v, uint64_t now);
void am7990_sync(am7990_t *l, uint64_t now);
/* When something will next happen (UINT64_MAX: nothing planned) */
uint64_t am7990_next_event(const am7990_t *l);
/* A frame from the wire (destination first, no CRC; under 60 bytes
 * padded): AM7990_WIRE_TAKEN (into the receive ring with its CRC),
 * AM7990_WIRE_DROPPED (the receiver off, stopped or in loopback, the
 * address filter's, no transceiver, a memory error: gone, as on a real
 * cable), AM7990_WIRE_BUSY (the ring's next entry not the LANCE's, or its
 * DMA not granted: offered again later; ours, where a real LANCE would
 * count MISS and lose it) */
enum { AM7990_WIRE_TAKEN, AM7990_WIRE_DROPPED, AM7990_WIRE_BUSY };
int am7990_wire_receive(am7990_t *l, const uint8_t *frame, int len, uint64_t now);

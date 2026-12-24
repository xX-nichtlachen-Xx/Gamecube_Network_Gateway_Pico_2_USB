// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
// SPDX-FileCopyrightText: Copyright 2008 Dolphin Emulator Project
//
// Based in part on Dolphin's Source/Core/Core/HW/EXI/EXI_DeviceEthernet
// (GPL-2.0-or-later). Modified: rewritten in C in November 2026 as a
// standalone model for a microcontroller. See THIRD_PARTY_NOTICES.md.
/*
 * GameCube Broadband Adapter (DOL-015, Macronix MX98730EC) register-level model.
 *
 * Hardware independent: no Pico SDK, no ESP-IDF. It is fed whole EXI frames by
 * a PHY layer and Ethernet frames by a network layer, and can be compiled and
 * tested on a PC (see test/test_bba).
 *
 * EXI frame format (everything between CS falling and CS rising):
 *
 *   2-byte header  0b0W00RRRR 0x00        "EXI" register R (ID, IRQ mask...)
 *   4-byte header  0b1W00AAAA A A 0x00    "MX" address A (MAC registers and,
 *                                          from 0x100 up, the packet memory)
 *   W = 1: the bytes after the header are written to the device
 *   W = 0: the device sends bytes back after the header
 *
 * Threading contract (this is what makes it lock free):
 *   PHY context : bba_read_lookup(), bba_write_frame(), bba_poll(),
 *                 bba_irq_asserted()            -- exactly one thread/core
 *   NET context : bba_net_rx(), bba_set_link()  -- exactly one other thread
 * Reads never have side effects, so the PHY may answer them straight from the
 * pointer bba_read_lookup() returns.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Functions the bus core calls. On the Pico they are copied to RAM at boot:
 * the bus core must never wait for the flash. */
#ifndef BBA_FAST
#if defined(PICO_RP2040) || defined(PICO_RP2350)
#define BBA_FAST __attribute__((section(".time_critical.bba")))
#else
#define BBA_FAST
#endif
#endif

#define BBA_PAGE_SIZE    0x100
#define BBA_NUM_PAGES    0x10
#define BBA_MEM_SIZE     (BBA_NUM_PAGES * BBA_PAGE_SIZE)
/* Slack after the packet memory. It gives a read that runs past the end of
 * page 15 valid bytes behind the pointer, and it holds page 0x10: libogc2
 * sets RHBP = 0x10 and reads every packet linearly, so the receive path
 * accepts that page and mirrors a wrapped frame tail behind the ring top. */
#define BBA_MEM_GUARD    0x800
/* Highest RHBP the receive path accepts (page 0x10 sits in the guard). */
#define BBA_RX_LAST_PAGE BBA_NUM_PAGES
/* MX address decoding: the registers (page 0) and 4 KiB of packet memory
 * behind them (pages 1..0x10). Above that the packet memory repeats, never the
 * registers, and the whole pattern repeats every 8 KiB. */
#define BBA_MX_END       ((BBA_NUM_PAGES + 1) * BBA_PAGE_SIZE)
#define BBA_MX_PERIOD    0x2000
#define BBA_TXFIFO_SIZE  1518
#define BBA_FRAME_MIN    60   /* without FCS */
#define BBA_FRAME_MAX    1514 /* without FCS */

/* Every buffer handed to bba_write_frame() must be at least this big, even if
 * the frame in it is shorter: a retained buffer becomes the TX FIFO. */
#define BBA_FRAME_BUF_SIZE 1664

#define BBA_EXI_ID       0x04020200u

/* EXI-level registers (2-byte header) */
enum {
    BBA_CMD_ID        = 0x00,
    BBA_CMD_REVID     = 0x01,
    BBA_CMD_IRQ_MASK  = 0x02,
    BBA_CMD_IRQ_STAT  = 0x03,
    BBA_CMD_DEVID     = 0x04,
    BBA_CMD_START     = 0x05,
    BBA_CMD_CHALLENGE = 0x08,
    BBA_CMD_RESPONSE  = 0x09,
    BBA_CMD_CHRESULT  = 0x0b,
    BBA_CMD_INIT      = 0x0f,
};

#define BBA_IRQ_GMAC 0x80 /* EXI-level interrupt bit: the MAC wants attention */

/* MX (MAC) registers (4-byte header) */
enum {
    BBA_NCRA      = 0x00,
    BBA_NCRB      = 0x01,
    BBA_LTPS      = 0x04,
    BBA_LRPS      = 0x05,
    BBA_IMR       = 0x08,
    BBA_IR        = 0x09,
    BBA_BP        = 0x0a,
    BBA_TLBP      = 0x0c,
    BBA_TWP       = 0x0e,
    BBA_TRP       = 0x12,
    BBA_RXINTT    = 0x14,
    BBA_RWP       = 0x16,
    BBA_RRP       = 0x18,
    BBA_RHBP      = 0x1a,
    BBA_PAR0      = 0x20,
    BBA_MAR0      = 0x26,
    BBA_NWAYC     = 0x30,
    BBA_NWAYS     = 0x31,
    BBA_GCA       = 0x32,
    BBA_MISC      = 0x3d,
    BBA_TXFIFOCNT = 0x3e,
    BBA_WRTXFIFOD = 0x48,
    BBA_MISC2     = 0x50,
};

enum { /* NCRA */
    BBA_NCRA_RESET = 0x01,
    BBA_NCRA_ST0   = 0x02, /* start TX from packet memory */
    BBA_NCRA_ST1   = 0x04, /* start TX from the direct FIFO */
    BBA_NCRA_SR    = 0x08, /* receiver enable */
};

enum { /* NCRB */
    BBA_NCRB_PR = 0x01, /* promiscuous */
    BBA_NCRB_PM = 0x04, /* pass all multicast */
    BBA_NCRB_AB = 0x10, /* accept broadcast */
};

enum { /* IMR / IR */
    BBA_INT_R   = 0x02,
    BBA_INT_T   = 0x04,
    BBA_INT_RBF = 0x80,
};

enum { /* NWAYC / NWAYS / MISC */
    BBA_NWAYC_ANE    = 0x04,
    BBA_NWAYC_LTE    = 0x80,
    BBA_NWAYS_LS100  = 0x02,
    BBA_NWAYS_LPNWAY = 0x04,
    BBA_NWAYS_ANCLPT = 0x08,
    BBA_NWAYS_100TXF = 0x10,
    BBA_MISC_TXFIFORST = 0x40,
};

enum { /* RX descriptor status */
    BBA_DESC_MF = 0x20, /* multicast frame */
};

/*
 * Called from PHY context.
 *   len > 0 : the console started a transmission. `data` points at `len`
 *             frame bytes inside the retained buffer `buf`.
 *   len == 0: the retained buffer `buf` was discarded without being sent.
 * In both cases ownership of `buf` returns to the caller of bba_write_frame().
 * With len > 0 it may call bba_tx_wait() to keep the console from sending more.
 */
typedef void (*bba_tx_fn)(void *ctx, uint8_t *buf, const uint8_t *data, size_t len);

typedef struct {
    volatile uint32_t rx_frames;      /* delivered into the ring */
    volatile uint32_t rx_filtered;    /* dropped by the MAC filter / receiver off */
    volatile uint32_t rx_ring_full;   /* dropped, console too slow */
    volatile uint32_t rx_ring_bad;    /* dropped, ring pointers not sane */
    volatile uint32_t tx_frames;
    volatile uint32_t tx_dropped;     /* bad length or FIFO overflow */
    volatile uint32_t tx_waits;       /* transmissions reported done later (bba_tx_wait) */
} bba_stats_t;

typedef struct bba {
    /* MX address space: page 0 = registers, pages 1..0x10 = packet memory. */
    uint8_t mem[BBA_MEM_SIZE + BBA_MEM_GUARD];

    /* EXI-level registers, one 4-byte slot per register number so a read is
     * a table lookup. Slot contents are in wire order. */
    uint8_t exi[16][4];

    /* TX FIFO: lives inside a buffer retained from bba_write_frame(). */
    uint8_t *tx_buf;   /* retained buffer or NULL */
    uint8_t *tx_data;  /* first FIFO byte inside tx_buf */
    size_t   tx_len;
    bool     tx_overflow;
    bool     tx_wait;  /* sent, but not reported done yet */
    bool     tx_start; /* start bit written, bba_tx_start() is due */

    bba_tx_fn tx_fn;
    void     *tx_ctx;

    /* RX hand-over NET -> PHY (see bba.c) */
    volatile uint32_t rx_pub;
    uint32_t          rx_applied;
    volatile uint8_t  ring_gen;
    uint8_t           net_gen;
    uint8_t           net_rwp;
    uint8_t           net_seq;

    /* NET context: receive memory the console has only just given back */
    uint32_t rx_hold_us; /* leave it alone for this long; 0 = reuse at once */
    uint32_t net_now;
    uint32_t net_rrp_time;
    unsigned net_rrp, net_rrp_seen;

    bba_stats_t stats;
} bba_t;

void bba_init(bba_t *b, const uint8_t mac[6], bba_tx_fn tx_fn, void *tx_ctx);

/* ---- PHY context ------------------------------------------------------ */

/* Header length in bytes, decided by the first byte on the wire. */
static inline unsigned bba_hdr_len(uint8_t b0) { return (b0 & 0x80) ? 4u : 2u; }
static inline bool bba_hdr_is_write(uint8_t b0) { return (b0 & 0x40) != 0; }
static inline bool bba_hdr_is_mx(uint8_t b0) { return (b0 & 0x80) != 0; }
/* The cell an MX address selects: always below BBA_MX_END. */
static inline unsigned bba_mx_cell(unsigned addr)
{
    addr &= BBA_MX_PERIOD - 1;
    return addr < BBA_MX_END ? addr : addr - BBA_NUM_PAGES * BBA_PAGE_SIZE;
}
static inline unsigned bba_hdr_mx_addr(const uint8_t *hdr)
{
    return bba_mx_cell(((unsigned)hdr[1] << 8) | hdr[2]);
}
/* A write to registers, not to the TX FIFO or the packet memory. */
static inline bool bba_hdr_is_reg(const uint8_t *hdr)
{
    unsigned addr = bba_hdr_mx_addr(hdr);
    return !bba_hdr_is_mx(hdr[0]) || (addr < BBA_PAGE_SIZE && addr != BBA_WRTXFIFOD);
}

/* Bytes the device would send after the read header `hdr`. `*avail` is how
 * many bytes are valid behind the returned pointer (at least 4). Never NULL.
 * Inline because it sits in the bus turnaround. For an MX read only hdr[0..2]
 * are used, for an EXI register read only hdr[0], so the PHY may call it
 * before the last header byte has arrived. */
static inline const uint8_t *bba_read_lookup(const bba_t *b, const uint8_t *hdr, size_t *avail)
{
    if (bba_hdr_is_mx(hdr[0])) {
        unsigned addr = bba_hdr_mx_addr(hdr);
        *avail = sizeof(b->mem) - addr;
        return &b->mem[addr];
    }
    unsigned reg = hdr[0] & 0x3f;
    if (reg > 15) {
        reg = 0x0e; /* never written: reads as zero */
    }
    *avail = sizeof(b->exi[0]);
    return b->exi[reg];
}

/* Feed one complete EXI frame (header + data) after CS went high. Read frames
 * are ignored. `frame` must have BBA_FRAME_BUF_SIZE bytes of capacity.
 * Returns true if the buffer was retained as the TX FIFO: the caller must not
 * touch it again until it comes back through the tx callback. */
bool bba_write_frame(bba_t *b, uint8_t *frame, size_t len);

/* Feed data byte number `i` of a register write (bba_hdr_is_reg()) the moment
 * it comes in, as the real chip does. Instead of bba_write_frame(), for a PHY
 * that has no time to spare after CS went high. A start bit is only noted, as
 * sending takes longer than the console keeps CS high: the PHY calls
 * bba_tx_start() at a better moment, which sends if it was set. Frames may come
 * in between, the start bit reads 1 until then. */
void bba_write_reg(bba_t *b, const uint8_t *hdr, unsigned i, uint8_t v);
void bba_tx_start(bba_t *b);

/* Apply frames the network side published since the last call. Cheap; call
 * it whenever the bus is idle. */
void bba_poll(bba_t *b);

/* Only from inside the tx callback: the frame is taken, but the chip stays busy
 * (start bit set, no transmit interrupt) until bba_tx_done(). Drivers wait for
 * that before they send the next frame, as they do for a real transmission. */
static inline void bba_tx_wait(bba_t *b) { b->tx_wait = true; }
static inline bool bba_tx_waiting(const bba_t *b) { return b->tx_wait; }
void bba_tx_done(bba_t *b);

/* Level of the EXI INT line (true = pull the pin low). */
static inline bool bba_irq_asserted(const bba_t *b)
{
    return (b->exi[BBA_CMD_IRQ_STAT][0] & b->exi[BBA_CMD_IRQ_MASK][0]) != 0;
}

/* ---- NET context ------------------------------------------------------ */

/* The time in microseconds (may wrap), for rx_hold_us. Call it before the two
 * functions below. */
static inline void bba_net_time(bba_t *b, uint32_t now_us) { b->net_now = now_us; }

/* Deliver one Ethernet frame (no FCS) from the network to the console.
 * Returns false if it was dropped. */
bool bba_net_rx(bba_t *b, const uint8_t *frame, size_t len);

/* True if bba_net_rx() would drop this frame only because the ring is full
 * right now, so offering it again later makes sense. Counts nothing. */
bool bba_net_rx_must_wait(bba_t *b, const uint8_t *frame, size_t len);

void bba_set_link(bba_t *b, bool up);

#ifdef __cplusplus
}
#endif

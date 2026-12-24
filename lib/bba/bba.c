// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
// SPDX-FileCopyrightText: Copyright 2008 Dolphin Emulator Project
//
// Based in part on Dolphin's Source/Core/Core/HW/EXI/EXI_DeviceEthernet
// (GPL-2.0-or-later). Modified: rewritten in C in November 2026 as a
// standalone model for a microcontroller. See THIRD_PARTY_NOTICES.md.
/*
 * GameCube Broadband Adapter register-level model. See bba.h for the contract.
 *
 * Register semantics follow the Dolphin emulator's EXI_DeviceEthernet and the
 * libogc BBA driver, with one deliberate difference: the MAC interrupt is
 * level sensitive here. IR bits are always recorded and the EXI-level
 * interrupt is (re)raised whenever (IR & IMR) is non-zero, so an event that
 * arrives while the console has it masked is never lost.
 */
#include "bba.h"

#include <string.h>

static inline unsigned BBA_FAST page_ptr(const bba_t *b, unsigned reg)
{
    return b->mem[reg] | ((unsigned)b->mem[reg + 1] << 8);
}

/* A one-byte register: a longer read gets the same value again and again. */
static inline void BBA_FAST exi_set8(bba_t *b, unsigned reg, uint8_t v)
{
    b->exi[reg][0] = v;
    b->exi[reg][1] = v;
    b->exi[reg][2] = v;
    b->exi[reg][3] = v;
}

static inline void BBA_FAST irq_eval(bba_t *b)
{
    if (b->mem[BBA_IR] & b->mem[BBA_IMR]) {
        exi_set8(b, BBA_CMD_IRQ_STAT, b->exi[BBA_CMD_IRQ_STAT][0] | BBA_IRQ_GMAC);
    }
}

/* ---- TX FIFO ---------------------------------------------------------- */

static inline void BBA_FAST fifo_set_count(bba_t *b, size_t n)
{
    b->tx_len = n;
    b->mem[BBA_TXFIFOCNT]     = (uint8_t)(n & 0xff);
    b->mem[BBA_TXFIFOCNT + 1] = (uint8_t)((n >> 8) & 0x0f);
}

static void BBA_FAST fifo_release(bba_t *b)
{
    uint8_t *buf = b->tx_buf;
    b->tx_buf = NULL;
    b->tx_overflow = false;
    fifo_set_count(b, 0);
    if (buf) {
        b->tx_fn(b->tx_ctx, buf, NULL, 0);
    }
}

/* Returns true if `frame` was retained. */
static bool BBA_FAST fifo_write(bba_t *b, uint8_t *frame, uint8_t *data, size_t n)
{
    if (n == 0) {
        return false;
    }
    if (!b->tx_buf) {
        /* First chunk: the capture buffer itself becomes the FIFO. */
        b->tx_buf = frame;
        b->tx_data = data;
        b->tx_overflow = n > BBA_TXFIFO_SIZE;
        fifo_set_count(b, n);
        return true;
    }
    /* Later chunks (padding, or a driver that writes in pieces): append. */
    size_t used = (size_t)(b->tx_data - b->tx_buf) + b->tx_len;
    if (b->tx_len + n > BBA_TXFIFO_SIZE || used + n > BBA_FRAME_BUF_SIZE) {
        b->tx_overflow = true;
    } else {
        memcpy(b->tx_data + b->tx_len, data, n);
    }
    fifo_set_count(b, b->tx_len + n);
    return false;
}

static void BBA_FAST tx_complete(bba_t *b)
{
    if (b->tx_wait) { /* still busy: bba_tx_done() gets here again */
        b->mem[BBA_NCRA] |= BBA_NCRA_ST1;
        return;
    }
    b->mem[BBA_NCRA] &= (uint8_t)~(BBA_NCRA_ST0 | BBA_NCRA_ST1);
    b->mem[BBA_LTPS] = 0;
    b->mem[BBA_IR] |= BBA_INT_T;
    irq_eval(b);
}

void BBA_FAST bba_tx_done(bba_t *b)
{
    if (b->tx_wait) {
        b->tx_wait = false;
        tx_complete(b);
    }
}

void BBA_FAST bba_tx_start(bba_t *b)
{
    if (!b->tx_start) {
        return;
    }
    b->tx_start = false;

    uint8_t *buf = b->tx_buf;
    size_t len = b->tx_len;
    bool ok = buf && !b->tx_overflow && len >= 14 && len <= BBA_TXFIFO_SIZE;

    b->tx_buf = NULL;
    b->tx_overflow = false;
    fifo_set_count(b, 0);

    if (ok) {
        b->stats.tx_frames++;
        b->tx_wait = false;
        b->tx_fn(b->tx_ctx, buf, b->tx_data, len);
        if (b->tx_wait) {
            b->stats.tx_waits++;
        }
    } else {
        b->stats.tx_dropped++;
        if (buf) {
            b->tx_fn(b->tx_ctx, buf, NULL, 0);
        }
    }
    tx_complete(b);
}

/* ---- register writes -------------------------------------------------- */

static void BBA_FAST mx_write8(bba_t *b, unsigned addr, uint8_t v)
{
    switch (addr) {
    case BBA_NCRA: {
        uint8_t old = b->mem[BBA_NCRA];
        if (v & BBA_NCRA_RESET) {
            fifo_release(b);
            b->tx_wait = false;
            b->tx_start = false;
        }
        if (((old ^ v) & BBA_NCRA_SR) || (v & BBA_NCRA_RESET)) {
            b->ring_gen++;
        }
        /* RESET and the start bits complete instantly, so they read back 0,
         * except for a transmission that is still waiting. */
        b->mem[BBA_NCRA] = (v & (uint8_t)~(BBA_NCRA_RESET | BBA_NCRA_ST0 | BBA_NCRA_ST1)) |
                           (b->tx_wait || b->tx_start ? BBA_NCRA_ST1 : 0);
        if (v & BBA_NCRA_ST1) {
            b->mem[BBA_NCRA] |= BBA_NCRA_ST1; /* busy until bba_tx_start() */
            b->tx_start = true;
        } else if (v & BBA_NCRA_ST0) {
            /* TX from packet memory is not used by known software. Report it
             * done so nothing waits forever. */
            b->stats.tx_dropped++;
            tx_complete(b);
        }
        return;
    }
    case BBA_IMR:
        b->mem[BBA_IMR] = v;
        irq_eval(b);
        return;
    case BBA_IR: /* write 1 to clear */
        b->mem[BBA_IR] &= (uint8_t)~v;
        irq_eval(b);
        return;
    case BBA_MISC:
        if (v & BBA_MISC_TXFIFORST) {
            fifo_release(b);
        }
        b->mem[BBA_MISC] = v & 0x3f;
        return;
    case BBA_NWAYS:         /* link status: read only */
    case BBA_TXFIFOCNT:     /* read only */
    case BBA_TXFIFOCNT + 1:
        return;
    case BBA_BP:
    case BBA_BP + 1:
    case BBA_RWP:
    case BBA_RWP + 1:
    case BBA_RHBP:
    case BBA_RHBP + 1:
        /* The console re-laid the receive ring: the network side must
         * resynchronise before it publishes anything again. */
        b->mem[addr] = v;
        b->ring_gen++;
        return;
    default:
        b->mem[addr] = v;
        return;
    }
}

/* Data byte `i` of a write to an EXI-level register. The interrupt registers
 * are one byte wide and do not auto-increment, every byte goes to the same
 * register: libogc and the SDK send one byte, the driver Swiss patches into
 * games sends header and data as one 4-byte transfer, with the value last. */
static inline void BBA_FAST exi_write8(bba_t *b, unsigned reg, unsigned i, uint8_t v)
{
    switch (reg) {
    case BBA_CMD_IRQ_MASK:
        exi_set8(b, BBA_CMD_IRQ_MASK, v);
        break;
    case BBA_CMD_IRQ_STAT: /* write 1 to acknowledge */
        exi_set8(b, BBA_CMD_IRQ_STAT, b->exi[BBA_CMD_IRQ_STAT][0] & (uint8_t)~v);
        /* Unread packets keep the receive interrupt alive (as Dolphin does). */
        if (page_ptr(b, BBA_RRP) != page_ptr(b, BBA_RWP)) {
            b->mem[BBA_IR] |= BBA_INT_R;
        }
        irq_eval(b);
        break;
    case BBA_CMD_DEVID:
        if (i < 2) {
            b->exi[BBA_CMD_DEVID][i] = v;
        }
        break;
    case BBA_CMD_START:
        if (i == 0) {
            b->exi[BBA_CMD_START][0] = v;
        }
        break;
    default: /* RESPONSE and unknown registers: accepted, ignored */
        break;
    }
}

void BBA_FAST bba_write_reg(bba_t *b, const uint8_t *hdr, unsigned i, uint8_t v)
{
    if (bba_hdr_is_mx(hdr[0])) {
        mx_write8(b, bba_mx_cell(bba_hdr_mx_addr(hdr) + i), v);
    } else {
        exi_write8(b, hdr[0] & 0x3f, i, v);
    }
}

bool BBA_FAST bba_write_frame(bba_t *b, uint8_t *frame, size_t len)
{
    if (len < 3 || !bba_hdr_is_write(frame[0])) {
        return false;
    }
    if (len > BBA_FRAME_BUF_SIZE) {
        len = BBA_FRAME_BUF_SIZE;
    }
    if (bba_hdr_is_mx(frame[0])) {
        if (len <= 4) {
            return false;
        }
        unsigned addr = bba_hdr_mx_addr(frame);
        uint8_t *d = frame + 4;
        size_t n = len - 4;
        if (addr == BBA_WRTXFIFOD) {
            return fifo_write(b, frame, d, n);
        }
        for (size_t i = 0; i < n; i++) {
            mx_write8(b, bba_mx_cell(addr + (unsigned)i), d[i]);
        }
        bba_tx_start(b);
        return false;
    }
    for (size_t i = 0; i < len - 2; i++) {
        exi_write8(b, frame[0] & 0x3f, (unsigned)i, frame[2 + i]);
    }
    return false;
}

/* ---- receive: NET context writes the ring, PHY context publishes it ----
 *
 * The network thread copies a frame into ring pages the console cannot see
 * yet (they are beyond the published RWP) and then posts one 32-bit word:
 *
 *     gen:8 | seq:8 | status:8 | new_rwp:8
 *
 * bba_poll(), in PHY context, turns that into the visible register update.
 * `gen` is bumped by the PHY whenever the console re-lays the ring; a word
 * carrying an old generation is ignored and the network thread picks the new
 * layout up on its next frame. Nothing here ever blocks.
 *
 * The word is stored with release and loaded with acquire semantics: the other
 * core never sees it before the frame and its descriptor are in the ring.
 */

void BBA_FAST bba_poll(bba_t *b)
{
    uint32_t pub = __atomic_load_n(&b->rx_pub, __ATOMIC_ACQUIRE);
    if (pub == b->rx_applied) {
        return;
    }
    b->rx_applied = pub;
    if ((uint8_t)(pub >> 24) != b->ring_gen) {
        return;
    }
    b->mem[BBA_RWP]     = (uint8_t)pub;
    b->mem[BBA_RWP + 1] = 0;
    b->mem[BBA_LRPS]    = (uint8_t)(pub >> 8);
    b->mem[BBA_IR] |= BBA_INT_R;
    irq_eval(b);
}

static unsigned hash_index(const uint8_t *dst)
{
    uint32_t crc = 0xffffffffu;
    for (int i = 0; i < 6; i++) {
        uint8_t cur = dst[i];
        for (int bit = 0; bit < 8; bit++) {
            uint32_t carry = ((crc >> 31) & 1u) ^ (cur & 1u);
            crc <<= 1;
            cur >>= 1;
            if (carry) {
                crc = (crc ^ 0x04c11db6u) | carry;
            }
        }
    }
    return crc >> 26;
}

static bool mac_filter(const bba_t *b, const uint8_t *dst)
{
    static const uint8_t bcast[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};
    uint8_t ncrb = b->mem[BBA_NCRB];

    if (ncrb & BBA_NCRB_PR) {
        return true;
    }
    if (!(dst[0] & 1)) {
        return memcmp(dst, &b->mem[BBA_PAR0], 6) == 0;
    }
    if (memcmp(dst, bcast, 6) == 0) {
        return (ncrb & BBA_NCRB_AB) != 0;
    }
    if (ncrb & BBA_NCRB_PM) {
        return true;
    }
    unsigned idx = hash_index(dst);
    return (b->mem[BBA_MAR0 + idx / 8] >> (idx % 8)) & 1;
}

/* Copy bytes [from, from + n) of the frame, zero-padded past len, to dst. */
static void frame_put(uint8_t *dst, const uint8_t *frame, size_t len, size_t from, size_t n)
{
    size_t c = from < len ? len - from : 0;
    if (c > n) {
        c = n;
    }
    memcpy(dst, frame + from, c);
    memset(dst + c, 0, n - c);
}

/* Worst case for the linear copy: a full frame starting in the last page. */
_Static_assert(((BBA_RX_LAST_PAGE + 0u) << 8) + 4 + BBA_FRAME_MAX <= BBA_MEM_SIZE + BBA_MEM_GUARD,
               "the guard must hold page 0x10 and a mirrored frame tail");

typedef struct {
    uint8_t  gen;
    unsigned bp, rhbp, rwp;
    unsigned ring; /* pages in the ring */
    unsigned need; /* pages this frame takes */
} rx_plan_t;

typedef enum { RX_FITS, RX_FILTERED, RX_RING_BAD, RX_RING_FULL, RX_TOO_BIG } rx_verdict_t;

/* How far the console's receive memory may be reused. The driver Swiss patches
 * into games moves RRP past a packet and only then reads the packet's data. A
 * real chip needs a while to fill that memory again, a waiting frame would be
 * there at once. So the packet given back last stays untouched for rx_hold_us;
 * the ones before it are done with. */
static unsigned rx_reusable(bba_t *b, unsigned rrp)
{
    if (rrp != b->net_rrp_seen) {
        b->net_rrp = b->net_rrp_seen;
        b->net_rrp_seen = rrp;
        b->net_rrp_time = b->net_now;
    }
    if (b->net_now - b->net_rrp_time >= b->rx_hold_us) {
        b->net_rrp = rrp;
    }
    return b->net_rrp;
}

/* What would happen to this frame right now, and where it would go. */
static rx_verdict_t rx_check(bba_t *b, const uint8_t *frame, size_t len, rx_plan_t *p)
{
    const uint8_t *m = b->mem;

    if (!(m[BBA_NCRA] & BBA_NCRA_SR) || len < 14 || len > BBA_FRAME_MAX ||
        !mac_filter(b, frame)) {
        return RX_FILTERED;
    }

    uint8_t gen = b->ring_gen;
    if (gen != b->net_gen) {
        b->net_gen = gen;
        b->net_rwp = m[BBA_RWP];
        b->net_rrp = b->net_rrp_seen = page_ptr(b, BBA_RRP);
    }

    unsigned bp = page_ptr(b, BBA_BP);
    unsigned rhbp = page_ptr(b, BBA_RHBP);
    unsigned rrp = page_ptr(b, BBA_RRP);
    unsigned rwp = b->net_rwp;

    /* Page 0 holds the registers, so a sane ring lives in pages 1..16. RHBP
     * is the last ring page here: the SDK sets 0x0f, libogc2 sets 0x10. */
    if (bp < 1 || rhbp < bp || rhbp > BBA_RX_LAST_PAGE || rwp < bp || rwp > rhbp ||
        rrp < bp || rrp > rhbp) {
        return RX_RING_BAD;
    }
    unsigned reusable = rx_reusable(b, rrp);
    if (reusable >= bp && reusable <= rhbp) {
        rrp = reusable;
    }

    size_t flen = len < BBA_FRAME_MIN ? BBA_FRAME_MIN : len;
    unsigned ring = rhbp - bp + 1;
    unsigned used = rwp >= rrp ? rwp - rrp : rwp + ring - rrp;
    unsigned need = (unsigned)((flen + 4 + BBA_PAGE_SIZE - 1) / BBA_PAGE_SIZE);
    p->gen = gen;
    p->bp = bp;
    p->rhbp = rhbp;
    p->rwp = rwp;
    p->ring = ring;
    p->need = need;
    /* One page always stays free so that RWP == RRP means "empty". */
    if (need > ring - 1) {
        return RX_TOO_BIG; /* not even an empty ring holds it */
    }
    return need > ring - 1 - used ? RX_RING_FULL : RX_FITS;
}

bool bba_net_rx_must_wait(bba_t *b, const uint8_t *frame, size_t len)
{
    rx_plan_t p;
    return rx_check(b, frame, len, &p) == RX_RING_FULL;
}

bool bba_net_rx(bba_t *b, const uint8_t *frame, size_t len)
{
    rx_plan_t p;
    switch (rx_check(b, frame, len, &p)) {
    case RX_FITS:
        break;
    case RX_FILTERED:
        b->stats.rx_filtered++;
        return false;
    case RX_RING_BAD:
        b->stats.rx_ring_bad++;
        return false;
    default:
        b->stats.rx_ring_full++;
        return false;
    }
    unsigned rwp = p.rwp, bp = p.bp, rhbp = p.rhbp;
    size_t flen = len < BBA_FRAME_MIN ? BBA_FRAME_MIN : len;

    /* The frame wraps at the ring top to BP. When the top lies behind the
     * 4 KiB, the wrapped tail is also written linearly behind it: libogc2
     * reads a packet in one sweep and never wraps by itself, the SDK wraps at
     * 0x1000 and reads the copy at BP. */
    unsigned start = (rwp << 8) + 4;
    unsigned top = (rhbp + 1) << 8;
    size_t first = flen < top - start ? flen : top - start;
    frame_put(&b->mem[start], frame, len, 0, first);
    if (flen > first) {
        frame_put(&b->mem[bp << 8], frame, len, first, flen - first);
        if (top >= BBA_MEM_SIZE) {
            frame_put(&b->mem[top], frame, len, first, flen - first);
        }
    }
    unsigned page = rwp + p.need;
    if (page > rhbp) {
        page -= p.ring;
    }
    uint8_t *desc = &b->mem[rwp << 8];

    /* Descriptor: status:8 | length:12 | next_page:12, little endian. The
     * length counts the 4 bytes the real chip appends as FCS. */
    uint8_t status = (frame[0] & 1) ? BBA_DESC_MF : 0;
    unsigned plen = (unsigned)flen + 4;
    desc[0] = (uint8_t)page;
    desc[1] = (uint8_t)((plen & 0x0f) << 4);
    desc[2] = (uint8_t)(plen >> 4);
    desc[3] = status;

    b->net_rwp = (uint8_t)page;
    b->net_seq++;
    b->stats.rx_frames++;
    uint32_t pub = ((uint32_t)p.gen << 24) | ((uint32_t)b->net_seq << 16) |
                   ((uint32_t)status << 8) | page;
    __atomic_store_n(&b->rx_pub, pub, __ATOMIC_RELEASE);
    return true;
}

void bba_set_link(bba_t *b, bool up)
{
    b->mem[BBA_NWAYS] = up ? (BBA_NWAYS_LS100 | BBA_NWAYS_LPNWAY | BBA_NWAYS_ANCLPT |
                              BBA_NWAYS_100TXF)
                           : 0;
}

void bba_init(bba_t *b, const uint8_t mac[6], bba_tx_fn tx_fn, void *tx_ctx)
{
    memset(b, 0, sizeof(*b));
    b->tx_fn = tx_fn;
    b->tx_ctx = tx_ctx;

    /* Power-on register state */
    b->mem[BBA_NCRB] = BBA_NCRB_PR;
    b->mem[BBA_NWAYC] = BBA_NWAYC_LTE | BBA_NWAYC_ANE;
    b->mem[BBA_MISC] = 0x3c; /* TPF | TPH | TXF | TXH */
    memcpy(&b->mem[BBA_PAR0], mac, 6);

    b->exi[BBA_CMD_ID][0] = (uint8_t)(BBA_EXI_ID >> 24);
    b->exi[BBA_CMD_ID][1] = (uint8_t)(BBA_EXI_ID >> 16);
    b->exi[BBA_CMD_ID][2] = (uint8_t)(BBA_EXI_ID >> 8);
    b->exi[BBA_CMD_ID][3] = (uint8_t)BBA_EXI_ID;
    b->exi[BBA_CMD_DEVID][0] = 0xd1;
    b->exi[BBA_CMD_DEVID][1] = 0x07;
    b->exi[BBA_CMD_START][0] = 0x4e;
}

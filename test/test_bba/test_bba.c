// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
//
// The fake console follows the register sequences of libogc's bba.c (Zlib).
// See THIRD_PARTY_NOTICES.md.
/*
 * Host tests for the BBA model. A tiny "console" drives the model through the
 * same EXI frames the libogc Broadband Adapter driver issues.
 *
 * Build and run (any C compiler):
 *   gcc -std=c11 -Wall -Wextra -Ilib/bba test/test_bba/test_bba.c lib/bba/bba.c -o test_bba
 */
#include "bba.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_checks, g_failures;

#define CHECK(cond)                                                         \
    do {                                                                    \
        g_checks++;                                                         \
        if (!(cond)) {                                                      \
            g_failures++;                                                   \
            printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);          \
        }                                                                   \
    } while (0)

#define CHECK_EQ(a, b)                                                      \
    do {                                                                    \
        long _a = (long)(a), _b = (long)(b);                     \
        g_checks++;                                                         \
        if (_a != _b) {                                                     \
            g_failures++;                                                   \
            printf("FAIL %s:%d: %s == %s (0x%lx vs 0x%lx)\n", __FILE__,   \
                   __LINE__, #a, #b, _a, _b);                               \
        }                                                                   \
    } while (0)

/* ---- the fake PHY: frame buffers and the TX callback ------------------- */

#define NBUF 4
static uint8_t g_bufs[NBUF][BBA_FRAME_BUF_SIZE];
static bool g_buf_busy[NBUF];

static uint8_t g_sent[8][BBA_TXFIFO_SIZE];
static size_t g_sent_len[8];
static int g_sent_count;
static int g_released_unsent;
static bool g_tx_wait; /* the PHY has no buffer left: hold back the completion */

static bba_t g_bba;

static void tx_cb(void *ctx, uint8_t *buf, const uint8_t *data, size_t len)
{
    (void)ctx;
    for (int i = 0; i < NBUF; i++) {
        if (buf == g_bufs[i]) {
            CHECK(g_buf_busy[i]);
            g_buf_busy[i] = false;
        }
    }
    if (len == 0) {
        g_released_unsent++;
        return;
    }
    if (g_sent_count < 8) {
        memcpy(g_sent[g_sent_count], data, len);
        g_sent_len[g_sent_count] = len;
    }
    g_sent_count++;
    if (g_tx_wait) {
        bba_tx_wait(&g_bba);
    }
}

static uint8_t *buf_get(int *idx)
{
    for (int i = 0; i < NBUF; i++) {
        if (!g_buf_busy[i]) {
            *idx = i;
            return g_bufs[i];
        }
    }
    printf("FAIL: out of frame buffers\n");
    exit(2);
}

/* ---- the fake console: EXI accessors like libogc's --------------------- */

static void exi_frame_write(const uint8_t *hdr, size_t hlen, const void *data, size_t n)
{
    int idx;
    uint8_t *f = buf_get(&idx);
    memcpy(f, hdr, hlen);
    memcpy(f + hlen, data, n);
    if (bba_write_frame(&g_bba, f, hlen + n)) {
        g_buf_busy[idx] = true;
    }
}

static void exi_frame_read(const uint8_t *hdr, void *out, size_t n)
{
    size_t avail;
    const uint8_t *p = bba_read_lookup(&g_bba, hdr, &avail);
    CHECK(p != NULL);
    memset(out, 0, n);
    memcpy(out, p, n < avail ? n : avail);
    /* A read frame must be a no-op for the write path. */
    int idx;
    uint8_t *f = buf_get(&idx);
    memcpy(f, hdr, bba_hdr_len(hdr[0]));
    CHECK(!bba_write_frame(&g_bba, f, bba_hdr_len(hdr[0]) + n));
}

static void cmd_read(unsigned reg, void *out, size_t n)
{
    uint8_t h[2] = {(uint8_t)reg, 0};
    exi_frame_read(h, out, n);
}
static void cmd_write(unsigned reg, const void *d, size_t n)
{
    uint8_t h[2] = {(uint8_t)(0x40 | reg), 0};
    exi_frame_write(h, 2, d, n);
}
static uint8_t cmd_read8(unsigned reg) { uint8_t v; cmd_read(reg, &v, 1); return v; }
static void cmd_write8(unsigned reg, uint8_t v) { cmd_write(reg, &v, 1); }

static void gmac_read(unsigned addr, void *out, size_t n)
{
    uint8_t h[4] = {0x80, (uint8_t)(addr >> 8), (uint8_t)addr, 0};
    exi_frame_read(h, out, n);
}
static void gmac_write(unsigned addr, const void *d, size_t n)
{
    uint8_t h[4] = {0xc0, (uint8_t)(addr >> 8), (uint8_t)addr, 0};
    exi_frame_write(h, 4, d, n);
}
static uint8_t gmac_read8(unsigned a) { uint8_t v; gmac_read(a, &v, 1); return v; }
static void gmac_write8(unsigned a, uint8_t v) { gmac_write(a, &v, 1); }
static unsigned gmac_read12(unsigned a)
{
    uint8_t v[2];
    gmac_read(a, v, 2);
    return (v[0] | (v[1] << 8)) & 0xfff;
}
static void gmac_write12(unsigned a, unsigned v)
{
    uint8_t d[2] = {(uint8_t)v, (uint8_t)((v >> 8) & 0x0f)};
    gmac_write(a, d, 2);
}

static const uint8_t MAC[6] = {0x00, 0x09, 0xbf, 0x12, 0x34, 0x56};
static const uint8_t PEER[6] = {0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee};
static const uint8_t BCAST[6] = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff};

#define RXBUF_START 0x01
#define RXBUF_END   0x0f

static void fresh(void)
{
    memset(g_buf_busy, 0, sizeof(g_buf_busy));
    g_sent_count = 0;
    g_released_unsent = 0;
    g_tx_wait = false;
    bba_init(&g_bba, MAC, tx_cb, NULL);
    bba_set_link(&g_bba, true);
}

/* libogc BBA_Init(), register for register. */
static void console_init(void)
{
    uint8_t id[4];
    cmd_read(BBA_CMD_ID, id, 4);
    CHECK_EQ(id[0], 0x04);
    CHECK_EQ(id[1], 0x02);
    CHECK_EQ(id[2], 0x02);
    CHECK_EQ(id[3], 0x00);

    gmac_write8(0x60, 0x00);
    (void)cmd_read8(BBA_CMD_INIT);
    gmac_write8(BBA_NCRA, BBA_NCRA_RESET);
    gmac_write8(BBA_NCRA, 0);
    gmac_write8(0x60, 0x10);

    uint8_t mac[6];
    gmac_read(BBA_PAR0, mac, 6);
    CHECK(memcmp(mac, MAC, 6) == 0);

    (void)cmd_read8(BBA_CMD_REVID);
    uint8_t devid[2] = {0xd1, 0x07};
    cmd_write(BBA_CMD_DEVID, devid, 2);
    cmd_write8(BBA_CMD_START, 0x4e);

    gmac_write8(BBA_NCRB, 0x02 | BBA_NCRB_PM | BBA_NCRB_AB | 0x40);
    gmac_write8(BBA_MISC2, 0x80);
    gmac_write8(BBA_IMR, 0xff);
    cmd_write8(BBA_CMD_IRQ_MASK, 0xf8);

    gmac_write12(BBA_TLBP, 0x00);
    gmac_write12(BBA_BP, RXBUF_START);
    gmac_write12(BBA_RWP, RXBUF_START);
    gmac_write12(BBA_RRP, RXBUF_START);
    gmac_write12(BBA_RHBP, RXBUF_END);

    gmac_write8(BBA_NCRA, BBA_NCRA_SR);
}

/* libogc BBA_ProcessRx(): returns the number of packets taken, stores the
 * last one in `out`. `max` limits how many packets are consumed. */
static int console_rx(uint8_t *out, size_t *out_len, int max)
{
    int n = 0;
    unsigned rwp = gmac_read12(BBA_RWP);
    unsigned rrp = gmac_read12(BBA_RRP);
    while (rwp != rrp && n < max) {
        uint8_t d[4];
        gmac_read(rrp << 8, d, 4);
        uint32_t word = d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
        unsigned next = word & 0xfff;
        unsigned plen = (word >> 12) & 0xfff;
        size_t len = plen - 4;
        unsigned pos = (rrp << 8) + 4;
        unsigned end = (RXBUF_END + 1) << 8;
        if (pos + len <= end) {
            gmac_read(pos, out, len);
        } else {
            size_t first = end - pos;
            gmac_read(pos, out, first);
            gmac_read(RXBUF_START << 8, out + first, len - first);
        }
        *out_len = len;
        n++;
        rrp = next;
        gmac_write12(BBA_RRP, rrp);
        rwp = gmac_read12(BBA_RWP);
    }
    return n;
}

static size_t make_frame(uint8_t *f, const uint8_t *dst, size_t len, uint8_t seed)
{
    memcpy(f, dst, 6);
    memcpy(f + 6, PEER, 6);
    f[12] = 0x08;
    f[13] = 0x00;
    for (size_t i = 14; i < len; i++) {
        f[i] = (uint8_t)(seed + i * 7);
    }
    return len;
}

/* ---- tests ------------------------------------------------------------- */

static void test_reset_state(void)
{
    fresh();
    CHECK_EQ(gmac_read8(BBA_NCRB), BBA_NCRB_PR);
    CHECK_EQ(gmac_read8(BBA_NWAYC), 0x84);
    CHECK_EQ(gmac_read8(BBA_NWAYS) & 0x03, BBA_NWAYS_LS100);
    CHECK(!bba_irq_asserted(&g_bba));
    uint8_t devid[2];
    cmd_read(BBA_CMD_DEVID, devid, 2);
    CHECK_EQ(devid[0], 0xd1);
    CHECK_EQ(devid[1], 0x07);
    CHECK_EQ(cmd_read8(0x3f), 0); /* unknown register reads as zero */
    bba_set_link(&g_bba, false);
    CHECK_EQ(gmac_read8(BBA_NWAYS), 0);
    gmac_write8(BBA_NWAYS, 0xff); /* read only */
    CHECK_EQ(gmac_read8(BBA_NWAYS), 0);
}

static void test_init_and_rx(void)
{
    fresh();
    uint8_t f[1600], got[1600];
    size_t got_len = 0;

    /* Receiver off: nothing is accepted. */
    make_frame(f, MAC, 100, 1);
    CHECK(!bba_net_rx(&g_bba, f, 100));

    console_init();
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
    CHECK(!bba_irq_asserted(&g_bba));

    CHECK(bba_net_rx(&g_bba, f, 100));
    /* Not visible to the console until the PHY polls. */
    CHECK_EQ(gmac_read12(BBA_RWP), RXBUF_START);
    CHECK(!bba_irq_asserted(&g_bba));
    bba_poll(&g_bba);
    CHECK(bba_irq_asserted(&g_bba));
    CHECK_EQ(cmd_read8(BBA_CMD_IRQ_STAT) & 0xf8, BBA_IRQ_GMAC);
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_R, BBA_INT_R);
    CHECK_EQ(gmac_read12(BBA_RWP), RXBUF_START + 1);

    /* libogc interrupt flow */
    cmd_write8(BBA_CMD_IRQ_MASK, 0);
    CHECK(!bba_irq_asserted(&g_bba));
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    cmd_write8(BBA_CMD_IRQ_MASK, 0x78);
    CHECK_EQ(console_rx(got, &got_len, 99), 1);
    CHECK_EQ(got_len, 100);
    CHECK(memcmp(got, f, 100) == 0);
    gmac_write8(BBA_IR, BBA_INT_R);
    CHECK_EQ(gmac_read8(BBA_IR), 0);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    cmd_write8(BBA_CMD_IRQ_MASK, 0xf8);
    CHECK(!bba_irq_asserted(&g_bba));
    CHECK_EQ(cmd_read8(BBA_CMD_IRQ_STAT), 0);
}

static void test_short_frame_padding_and_multicast(void)
{
    fresh();
    console_init();
    uint8_t f[64], got[1600];
    size_t got_len = 0;
    make_frame(f, BCAST, 42, 9); /* an ARP-sized frame */
    CHECK(bba_net_rx(&g_bba, f, 42));
    bba_poll(&g_bba);
    CHECK_EQ(g_bba.mem[(RXBUF_START << 8) + 3], BBA_DESC_MF);
    CHECK_EQ(gmac_read8(BBA_LRPS), BBA_DESC_MF);
    CHECK_EQ(console_rx(got, &got_len, 99), 1);
    CHECK_EQ(got_len, 60);
    CHECK(memcmp(got, f, 42) == 0);
    for (int i = 42; i < 60; i++) {
        CHECK_EQ(got[i], 0);
    }
}

static void test_ring_wrap(void)
{
    fresh();
    console_init();
    uint8_t f[1600], got[1600];
    size_t got_len = 0;
    /* 1514-byte frames take 6 pages each; 15 pages in the ring, so the third
     * one wraps from page 15 back to page 1. */
    for (int i = 0; i < 40; i++) {
        size_t len = (i % 3 == 0) ? 1514 : (size_t)(61 + i * 31);
        make_frame(f, MAC, len, (uint8_t)i);
        CHECK(bba_net_rx(&g_bba, f, len));
        bba_poll(&g_bba);
        CHECK_EQ(console_rx(got, &got_len, 99), 1);
        CHECK_EQ(got_len, len);
        CHECK(memcmp(got, f, len) == 0);
        unsigned rwp = gmac_read12(BBA_RWP);
        CHECK(rwp >= RXBUF_START && rwp <= RXBUF_END);
    }
    CHECK_EQ(g_bba.stats.rx_frames, 40);
    /* The registers in page 0 must have survived all of that. */
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
    uint8_t mac[6];
    gmac_read(BBA_PAR0, mac, 6);
    CHECK(memcmp(mac, MAC, 6) == 0);
}

/* libogc2 gcif.c since May 2023: BP = 0x01, RHBP = 0x10, and every packet
 * is read in one linear sweep from (RRP << 8) + 4 with no software wrap. */
static void test_libogc2_ring(void)
{
    fresh();
    console_init();
    gmac_write8(BBA_NCRA, 0);
    gmac_write12(BBA_BP, 0x01);
    gmac_write12(BBA_RHBP, 0x10);
    gmac_write12(BBA_RWP, 0x01);
    gmac_write12(BBA_RRP, 0x01);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR);

    uint8_t f[1600], got[1600];
    unsigned max_rwp = 0;
    bool wrapped = false;
    for (int i = 0; i < 60; i++) {
        size_t len = (i % 3 == 0) ? 1514 : (size_t)(40 + (i * 97) % 1400);
        make_frame(f, MAC, len, (uint8_t)(i + 7));
        if (!bba_net_rx(&g_bba, f, len)) {
            CHECK(!"frame refused");
            break;
        }
        bba_poll(&g_bba);
        unsigned rwp = gmac_read12(BBA_RWP);
        unsigned rrp = gmac_read12(BBA_RRP);
        CHECK(rwp != rrp);
        CHECK(rwp >= 0x01 && rwp <= 0x10);
        max_rwp = rwp > max_rwp ? rwp : max_rwp;
        uint8_t d[4];
        gmac_read(rrp << 8, d, 4);
        uint32_t word = d[0] | (d[1] << 8) | (d[2] << 16) | ((uint32_t)d[3] << 24);
        unsigned next = word & 0xfff;
        size_t plen = ((word >> 12) & 0xfff) - 4;
        size_t want = len < BBA_FRAME_MIN ? BBA_FRAME_MIN : len;
        CHECK_EQ(plen, want);
        if (plen != want) {
            break;
        }
        unsigned pos = (rrp << 8) + 4;
        wrapped |= pos + plen > 0x1100;
        /* Two reads, the way a pbuf chain splits it. */
        size_t half = plen / 2;
        gmac_read(pos, got, half);
        gmac_read(pos + half, got + half, plen - half);
        CHECK(memcmp(got, f, len) == 0);
        gmac_write12(BBA_RRP, next);
        CHECK_EQ(gmac_read12(BBA_RRP), next);
    }
    CHECK_EQ(g_bba.stats.rx_ring_bad, 0);
    CHECK_EQ(g_bba.stats.rx_frames, 60);
    CHECK_EQ(max_rwp, 0x10);
    CHECK(wrapped);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
    uint8_t mac[6];
    gmac_read(BBA_PAR0, mac, 6);
    CHECK(memcmp(mac, MAC, 6) == 0);

    /* Beyond page 0x10 the ring is refused. */
    gmac_write12(BBA_RHBP, 0x11);
    CHECK(!bba_net_rx(&g_bba, f, 100));
    CHECK_EQ(g_bba.stats.rx_ring_bad, 1);
}

static void test_ring_full_and_burst(void)
{
    fresh();
    console_init();
    uint8_t f[1600], got[1600];
    size_t got_len = 0;
    /* 300-byte frames need 2 pages: 7 fit (14 pages), the 8th must not. */
    int accepted = 0;
    for (int i = 0; i < 10; i++) {
        make_frame(f, MAC, 300, (uint8_t)i);
        if (bba_net_rx(&g_bba, f, 300)) {
            accepted++;
        }
    }
    CHECK_EQ(accepted, 7);
    CHECK_EQ(g_bba.stats.rx_ring_full, 3);
    bba_poll(&g_bba); /* one poll publishes the whole burst */
    CHECK_EQ(gmac_read12(BBA_RWP), RXBUF_START + 14);

    /* Take two, acknowledge: unread packets must keep the interrupt alive. */
    CHECK_EQ(console_rx(got, &got_len, 2), 2);
    make_frame(f, MAC, 300, 1);
    CHECK(memcmp(got, f, 300) == 0);
    gmac_write8(BBA_IR, BBA_INT_R);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    CHECK(bba_irq_asserted(&g_bba));
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_R, BBA_INT_R);

    /* Space was freed, so a new frame fits again and order is preserved. */
    make_frame(f, MAC, 300, 77);
    CHECK(bba_net_rx(&g_bba, f, 300));
    bba_poll(&g_bba);
    CHECK_EQ(console_rx(got, &got_len, 99), 6);
    CHECK(memcmp(got, f, 300) == 0);
    gmac_write8(BBA_IR, BBA_INT_R);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    CHECK(!bba_irq_asserted(&g_bba));
}

static void test_mac_filter(void)
{
    fresh();
    console_init(); /* NCRB = pass multicast + accept broadcast, not promiscuous */
    uint8_t f[128];
    static const uint8_t other[6] = {0x02, 1, 2, 3, 4, 5};
    static const uint8_t mcast[6] = {0x01, 0x00, 0x5e, 0x00, 0x00, 0xfb};

    make_frame(f, other, 100, 0);
    CHECK(!bba_net_rx(&g_bba, f, 100));
    make_frame(f, MAC, 100, 0);
    CHECK(bba_net_rx(&g_bba, f, 100));
    make_frame(f, BCAST, 100, 0);
    CHECK(bba_net_rx(&g_bba, f, 100));
    make_frame(f, mcast, 100, 0);
    CHECK(bba_net_rx(&g_bba, f, 100));

    gmac_write8(BBA_NCRB, 0); /* unicast + hash only */
    make_frame(f, BCAST, 100, 0);
    CHECK(!bba_net_rx(&g_bba, f, 100));
    make_frame(f, mcast, 100, 0);
    CHECK(!bba_net_rx(&g_bba, f, 100));
    uint8_t all[8];
    memset(all, 0xff, 8);
    gmac_write(BBA_MAR0, all, 8); /* every hash bucket */
    CHECK(bba_net_rx(&g_bba, f, 100));

    gmac_write8(BBA_NCRB, BBA_NCRB_PR);
    make_frame(f, other, 100, 0);
    CHECK(bba_net_rx(&g_bba, f, 100));

    /* Runts and giants never get in. */
    CHECK(!bba_net_rx(&g_bba, f, 13));
    uint8_t big[1600];
    make_frame(big, MAC, 1515, 0);
    CHECK(!bba_net_rx(&g_bba, big, 1515));
}

static void test_tx(void)
{
    fresh();
    console_init();
    uint8_t f[1600];

    /* libogc BBA_TxBegin(): FIFO data, then NCRA |= start. */
    make_frame(f, PEER, 1514, 3);
    gmac_write(BBA_WRTXFIFOD, f, 1514);
    CHECK_EQ(gmac_read12(BBA_TXFIFOCNT), 1514);
    CHECK_EQ(g_sent_count, 0);
    gmac_write8(BBA_NCRA, gmac_read8(BBA_NCRA) | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 1);
    CHECK_EQ(g_sent_len[0], 1514);
    CHECK(memcmp(g_sent[0], f, 1514) == 0);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR); /* start bit self-clears */
    CHECK_EQ(gmac_read12(BBA_TXFIFOCNT), 0);
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_T, BBA_INT_T);
    CHECK(bba_irq_asserted(&g_bba));
    gmac_write8(BBA_IR, BBA_INT_T);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    CHECK(!bba_irq_asserted(&g_bba));

    /* Short frame written in two pieces (data, then padding to 60). */
    uint8_t pad[32];
    memset(pad, 0xee, sizeof(pad));
    make_frame(f, PEER, 42, 5);
    gmac_write(BBA_WRTXFIFOD, f, 42);
    gmac_write(BBA_WRTXFIFOD, pad, 18);
    CHECK_EQ(gmac_read12(BBA_TXFIFOCNT), 60);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 2);
    CHECK_EQ(g_sent_len[1], 60);
    CHECK(memcmp(g_sent[1], f, 42) == 0);
    CHECK(memcmp(g_sent[1] + 42, pad, 18) == 0);

    /* Every buffer came back. */
    for (int i = 0; i < NBUF; i++) {
        CHECK(!g_buf_busy[i]);
    }
    CHECK_EQ(g_bba.stats.tx_frames, 2);
}

static void test_tx_wait(void)
{
    fresh();
    console_init();
    uint8_t f[1600];
    make_frame(f, PEER, 1000, 3);

    /* No buffer left: the frame goes out, but the chip stays busy. */
    g_tx_wait = true;
    gmac_write(BBA_WRTXFIFOD, f, 1000);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 1);
    CHECK_EQ(g_sent_len[0], 1000);
    CHECK(bba_tx_waiting(&g_bba));
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(gmac_read8(BBA_IR), 0);
    CHECK(!bba_irq_asserted(&g_bba));

    /* Receiving goes on meanwhile. */
    uint8_t r[100], got[1600];
    size_t got_len = 0;
    make_frame(r, MAC, 100, 8);
    CHECK(bba_net_rx(&g_bba, r, 100));
    bba_poll(&g_bba);
    CHECK_EQ(gmac_read8(BBA_IR), BBA_INT_R);
    CHECK_EQ(console_rx(got, &got_len, 99), 1);
    gmac_write8(BBA_IR, BBA_INT_R);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);

    /* Neither another register write nor an empty start ends the wait. */
    gmac_write8(BBA_NCRA, BBA_NCRA_SR);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR | BBA_NCRA_ST1);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST0);
    CHECK_EQ(gmac_read8(BBA_IR), 0);
    CHECK_EQ(g_sent_count, 1);

    /* A buffer came back: done, exactly once. */
    g_tx_wait = false;
    bba_tx_done(&g_bba);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
    CHECK_EQ(gmac_read8(BBA_IR), BBA_INT_T);
    CHECK(bba_irq_asserted(&g_bba));
    gmac_write8(BBA_IR, BBA_INT_T);
    cmd_write8(BBA_CMD_IRQ_STAT, BBA_IRQ_GMAC);
    bba_tx_done(&g_bba);
    CHECK_EQ(gmac_read8(BBA_IR), 0);
    CHECK(!bba_irq_asserted(&g_bba));
    CHECK_EQ(g_bba.stats.tx_waits, 1);

    /* The next frame completes at once again. */
    gmac_write(BBA_WRTXFIFOD, f, 1000);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 2);
    CHECK_EQ(gmac_read8(BBA_IR), BBA_INT_T);
    gmac_write8(BBA_IR, BBA_INT_T);

    /* A chip reset ends the wait without an interrupt. */
    g_tx_wait = true;
    gmac_write(BBA_WRTXFIFOD, f, 1000);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK(bba_tx_waiting(&g_bba));
    gmac_write8(BBA_NCRA, BBA_NCRA_RESET);
    CHECK_EQ(gmac_read8(BBA_NCRA), 0);
    bba_tx_done(&g_bba);
    CHECK_EQ(gmac_read8(BBA_IR), 0);
    for (int i = 0; i < NBUF; i++) {
        CHECK(!g_buf_busy[i]);
    }
}

static void test_tx_edge_cases(void)
{
    fresh();
    console_init();
    uint8_t f[1600];
    memset(f, 0x11, sizeof(f));

    /* Start with an empty FIFO: completes, sends nothing. */
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 0);
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_T, BBA_INT_T);
    CHECK_EQ(g_bba.stats.tx_dropped, 1);

    /* Oversized frame: dropped, buffer returned, nothing overruns. */
    gmac_write(BBA_WRTXFIFOD, f, 1000);
    gmac_write(BBA_WRTXFIFOD, f, 600);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 0);
    CHECK_EQ(g_released_unsent, 1);
    CHECK_EQ(g_bba.stats.tx_dropped, 2);

    /* A chip reset abandons a half-written frame. */
    gmac_write(BBA_WRTXFIFOD, f, 200);
    gmac_write8(BBA_NCRA, BBA_NCRA_RESET);
    CHECK_EQ(g_released_unsent, 2);
    CHECK_EQ(gmac_read12(BBA_TXFIFOCNT), 0);
    CHECK_EQ(gmac_read8(BBA_NCRA), 0);

    /* So does a FIFO reset. */
    gmac_write(BBA_WRTXFIFOD, f, 200);
    gmac_write8(BBA_MISC, BBA_MISC_TXFIFORST);
    CHECK_EQ(g_released_unsent, 3);
    for (int i = 0; i < NBUF; i++) {
        CHECK(!g_buf_busy[i]);
    }
}

static void test_irq_masking_is_level_sensitive(void)
{
    fresh();
    console_init();
    uint8_t f[128];
    gmac_write8(BBA_IMR, 0); /* console masks everything at the MAC */
    make_frame(f, MAC, 100, 0);
    CHECK(bba_net_rx(&g_bba, f, 100));
    bba_poll(&g_bba);
    CHECK(!bba_irq_asserted(&g_bba));
    CHECK_EQ(cmd_read8(BBA_CMD_IRQ_STAT), 0);
    gmac_write8(BBA_IMR, BBA_INT_R); /* unmasking delivers the pending event */
    CHECK(bba_irq_asserted(&g_bba));
}

/* The driver Swiss patches into games moves header and data of an interrupt
 * register in one 4-byte transfer and uses the last byte of it. */
static void test_swiss_ingame_irq_access(void)
{
    uint8_t v[2];
    fresh();
    console_init();
    const uint8_t none[2] = {0, 0xf8}, all[2] = {0, 0}, ack[2] = {0, BBA_IRQ_GMAC};
    cmd_write(BBA_CMD_IRQ_MASK, all, 2);
    CHECK(!bba_irq_asserted(&g_bba));
    cmd_write(BBA_CMD_IRQ_MASK, none, 2);
    cmd_read(BBA_CMD_IRQ_MASK, v, 2);
    CHECK_EQ(v[1], 0xf8);

    uint8_t f[100];
    make_frame(f, MAC, sizeof(f), 1);
    CHECK(bba_net_rx(&g_bba, f, sizeof(f)));
    bba_poll(&g_bba);
    CHECK(bba_irq_asserted(&g_bba));
    cmd_read(BBA_CMD_IRQ_STAT, v, 2);
    CHECK_EQ(v[0], BBA_IRQ_GMAC);
    CHECK_EQ(v[1], BBA_IRQ_GMAC);

    gmac_write8(BBA_RRP, gmac_read8(BBA_RWP));
    gmac_write8(BBA_IR, gmac_read8(BBA_IR));
    cmd_write(BBA_CMD_IRQ_STAT, ack, 2);
    cmd_read(BBA_CMD_IRQ_STAT, v, 2);
    CHECK_EQ(v[1], 0);
    CHECK(!bba_irq_asserted(&g_bba));
}

/* Byte by byte or as a whole frame: a register write must do the same. */
static void test_write_reg_matches_write_frame(void)
{
    static bba_t whole;
    static const struct { uint8_t hdr[4], n, d[6]; } w[] = {
        {{0x42, 0}, 1, {0xf8}},       {{0x42, 0}, 2, {0, 0xf8}},
        {{0x43, 0}, 1, {0x80}},       {{0x43, 0}, 2, {0, 0x80}},
        {{0x44, 0}, 2, {0xd1, 0x07}}, {{0x45, 0}, 1, {0x4e}},
        {{0x49, 0}, 4, {1, 2, 3, 4}}, {{0xc0, 0, BBA_IMR, 0}, 1, {0xff}},
        {{0xc0, 0, BBA_IR, 0}, 1, {0x02}},
        {{0xc0, 0, BBA_BP, 0}, 2, {0x02, 0}},
        {{0xc0, 0, BBA_RWP, 0}, 4, {3, 0, 4, 0}},
        {{0xc0, 0, BBA_PAR0, 0}, 6, {1, 2, 3, 4, 5, 6}},
        {{0xc0, 0, BBA_NCRA, 0}, 1, {BBA_NCRA_SR}},
        {{0xc0, 0, BBA_NCRA, 0}, 1, {BBA_NCRA_RESET}},
        {{0xc0, 0, BBA_NCRA, 0}, 1, {BBA_NCRA_SR | BBA_NCRA_ST1}},
    };
    for (size_t k = 0; k < sizeof(w) / sizeof(w[0]); k++) {
        fresh();
        console_init();
        uint8_t f[100];
        make_frame(f, MAC, sizeof(f), 1);
        CHECK(bba_net_rx(&g_bba, f, sizeof(f)));
        bba_poll(&g_bba);
        whole = g_bba;
        CHECK(bba_hdr_is_reg(w[k].hdr));
        size_t hlen = bba_hdr_len(w[k].hdr[0]);
        static uint8_t buf[BBA_FRAME_BUF_SIZE];
        memcpy(buf, w[k].hdr, hlen);
        memcpy(buf + hlen, w[k].d, w[k].n);
        CHECK(!bba_write_frame(&whole, buf, hlen + w[k].n));
        for (unsigned i = 0; i < w[k].n; i++) {
            bba_write_reg(&g_bba, w[k].hdr, i, w[k].d[i]);
        }
        bba_tx_start(&g_bba);
        CHECK(memcmp(whole.mem, g_bba.mem, sizeof(whole.mem)) == 0);
        CHECK(memcmp(whole.exi, g_bba.exi, sizeof(whole.exi)) == 0);
        CHECK_EQ(whole.ring_gen, g_bba.ring_gen);
    }
    const uint8_t fifo[4] = {0xc0, 0, BBA_WRTXFIFOD, 0}, mem[4] = {0xc0, 1, 0, 0};
    CHECK(!bba_hdr_is_reg(fifo));
    CHECK(!bba_hdr_is_reg(mem));
}

/* Byte by byte, a start bit only sends once the PHY is done with the frame. */
static void test_tx_start_deferred(void)
{
    static const uint8_t ncra[4] = {0xc0, 0, BBA_NCRA, 0};
    uint8_t f[100];
    fresh();
    console_init();
    make_frame(f, PEER, sizeof(f), 5);
    gmac_write(BBA_WRTXFIFOD, f, sizeof(f));
    gmac_write8(BBA_IR, 0xff);

    bba_write_reg(&g_bba, ncra, 0, BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 0);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_T, 0);
    /* Frames may come before that: still busy, whatever they write. */
    bba_write_reg(&g_bba, ncra, 0, BBA_NCRA_SR);
    bba_poll(&g_bba);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR | BBA_NCRA_ST1);
    CHECK_EQ(g_sent_count, 0);
    bba_tx_start(&g_bba);
    CHECK_EQ(g_sent_count, 1);
    CHECK_EQ(g_sent_len[0], sizeof(f));
    CHECK(memcmp(g_sent[0], f, sizeof(f)) == 0);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
    CHECK_EQ(gmac_read8(BBA_IR) & BBA_INT_T, BBA_INT_T);
    bba_tx_start(&g_bba); /* only once */
    CHECK_EQ(g_sent_count, 1);

    /* A reset before that cancels it. */
    gmac_write(BBA_WRTXFIFOD, f, sizeof(f));
    bba_write_reg(&g_bba, ncra, 0, BBA_NCRA_SR | BBA_NCRA_ST1);
    bba_write_reg(&g_bba, ncra, 0, BBA_NCRA_RESET);
    bba_tx_start(&g_bba);
    CHECK_EQ(g_sent_count, 1);
    CHECK_EQ(gmac_read8(BBA_NCRA), 0);
}

/* Swiss's in-game driver moves RRP past a packet before it reads the data. */
static void test_rx_reuse_hold(void)
{
    uint8_t a[1514], x[1514], got[1514];
    fresh();
    console_init();
    g_bba.rx_hold_us = 1000;
    uint32_t t = 0xfffffe00u; /* the clock wraps on the way */
    bba_net_time(&g_bba, t);
    make_frame(a, MAC, sizeof(a), 1);
    make_frame(x, MAC, sizeof(x), 99);
    CHECK(bba_net_rx(&g_bba, a, sizeof(a)));
    CHECK(bba_net_rx(&g_bba, x, sizeof(x)));
    CHECK(bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
    bba_poll(&g_bba);

    unsigned page = gmac_read8(BBA_RRP);
    gmac_write8(BBA_RRP, gmac_read8(page << 8)); /* first packet given back */
    CHECK(bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
    bba_net_time(&g_bba, t + 999);
    CHECK(bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
    gmac_read((page << 8) + 4, got, sizeof(got));
    CHECK(memcmp(got, a, sizeof(a)) == 0); /* still there */

    /* The next one given back: the console is done with the first. */
    gmac_write8(BBA_RRP, gmac_read8((unsigned)gmac_read8(BBA_RRP) << 8));
    CHECK(!bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
    CHECK(bba_net_rx(&g_bba, x, sizeof(x)));
    CHECK(bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
    bba_net_time(&g_bba, t + 1999);
    CHECK(!bba_net_rx_must_wait(&g_bba, x, sizeof(x)));
}

static void test_ring_relayout_resync(void)
{
    fresh();
    console_init();
    uint8_t f[128], got[1600];
    size_t got_len = 0;
    make_frame(f, MAC, 100, 1);
    CHECK(bba_net_rx(&g_bba, f, 100));
    /* The console re-initialises before the PHY published that frame. */
    gmac_write8(BBA_NCRA, 0);
    gmac_write12(BBA_BP, 0x04);
    gmac_write12(BBA_RWP, 0x04);
    gmac_write12(BBA_RRP, 0x04);
    gmac_write12(BBA_RHBP, 0x08);
    gmac_write8(BBA_NCRA, BBA_NCRA_SR);
    bba_poll(&g_bba); /* stale publication must be ignored */
    CHECK_EQ(gmac_read12(BBA_RWP), 0x04);
    CHECK(!bba_irq_asserted(&g_bba));

    /* New frames land in the new, smaller ring (pages 4..8). */
    for (int i = 0; i < 12; i++) {
        make_frame(f, MAC, 100, (uint8_t)(40 + i));
        CHECK(bba_net_rx(&g_bba, f, 100));
        bba_poll(&g_bba);
        unsigned rwp = gmac_read12(BBA_RWP);
        CHECK(rwp >= 4 && rwp <= 8);
        unsigned rrp = gmac_read12(BBA_RRP);
        uint8_t d[4];
        gmac_read(rrp << 8, d, 4);
        unsigned next = (d[0] | (d[1] << 8)) & 0xfff;
        gmac_read((rrp << 8) + 4, got, 100);
        CHECK(memcmp(got, f, 100) == 0);
        gmac_write12(BBA_RRP, next);
        (void)got_len;
    }

    /* A nonsensical ring (page 0 holds the registers) is refused. */
    gmac_write12(BBA_BP, 0x00);
    gmac_write12(BBA_RWP, 0x00);
    gmac_write12(BBA_RRP, 0x00);
    CHECK(!bba_net_rx(&g_bba, f, 100));
    CHECK_EQ(g_bba.stats.rx_ring_bad, 1);
    CHECK_EQ(gmac_read8(BBA_NCRA), BBA_NCRA_SR);
}

static void test_reads_have_no_side_effects(void)
{
    fresh();
    console_init();
    uint8_t snapshot[sizeof(g_bba.mem)];
    memcpy(snapshot, g_bba.mem, sizeof(snapshot));
    uint8_t tmp[64];
    for (unsigned a = 0; a < 0x100; a += 3) {
        gmac_read(a, tmp, 4);
    }
    for (unsigned r = 0; r < 0x40; r++) {
        cmd_read(r, tmp, 4);
    }
    /* A read near the very end of the address space stays inside the buffer. */
    size_t avail;
    uint8_t h[4] = {0x80, 0x0f, 0xff, 0};
    (void)bba_read_lookup(&g_bba, h, &avail);
    CHECK(avail >= BBA_MEM_GUARD);
    CHECK(memcmp(snapshot, g_bba.mem, sizeof(snapshot)) == 0);
    CHECK(!bba_irq_asserted(&g_bba));
}

/* Registers, 4 KiB of packet memory in pages 1..0x10, then the packet memory
 * again up to 8 KiB; that pattern repeats over the 16-bit address range. */
static void test_mx_address_map(void)
{
    fresh();
    unsigned wrong = 0;
    size_t min_avail = sizeof(g_bba.mem);
    for (unsigned a = 0; a < 0x10000; a++) {
        unsigned page = (a >> 8) % 0x20;
        unsigned want = ((page <= 0x10 ? page : page - 0x10) << 8) | (a & 0xff);
        uint8_t h[4] = {0x80, (uint8_t)(a >> 8), (uint8_t)a, 0};
        size_t avail;
        const uint8_t *p = bba_read_lookup(&g_bba, h, &avail);
        wrong += p != &g_bba.mem[want];
        min_avail = avail < min_avail ? avail : min_avail;
    }
    CHECK_EQ(wrong, 0);
    /* Wherever a read starts, a full frame rounded up to 32 bytes is there. */
    CHECK(min_avail >= 1536);
}

static void test_packet_memory_writes(void)
{
    fresh();
    console_init();
    uint8_t regs[0x100], d[0x100], got[0x100];
    memcpy(regs, g_bba.mem, sizeof(regs));

    /* Every page takes a full block write; the registers stay as they are. */
    for (unsigned page = 1; page <= 0x10; page++) {
        memset(d, (int)(0xa0 + page), sizeof(d));
        gmac_write(page << 8, d, sizeof(d));
    }
    for (unsigned page = 1; page <= 0x10; page++) {
        memset(d, (int)(0xa0 + page), sizeof(d));
        gmac_read(page << 8, got, sizeof(got));
        CHECK(memcmp(got, d, sizeof(d)) == 0);
    }
    CHECK(memcmp(regs, g_bba.mem, sizeof(regs)) == 0);

    /* A write across the end of page 0x10 goes on in page 1. */
    static const uint8_t cross[4] = {1, 2, 3, 4};
    gmac_write(0x10fe, cross, 4);
    CHECK_EQ(gmac_read8(0x10fe), 1);
    CHECK_EQ(gmac_read8(0x10ff), 2);
    CHECK_EQ(gmac_read8(0x0100), 3);
    CHECK_EQ(gmac_read8(0x0101), 4);
    CHECK(memcmp(regs, g_bba.mem, sizeof(regs)) == 0);

    /* 0x1100 is page 1 again, 0x2000 the registers. */
    gmac_write8(0x1102, 0x77);
    CHECK_EQ(gmac_read8(0x0102), 0x77);
    gmac_write8(0x2000 + BBA_NCRB, 0x15);
    CHECK_EQ(gmac_read8(BBA_NCRB), 0x15);
}

static void test_rx_must_wait(void)
{
    fresh();
    uint8_t f[1600], got[1600];
    size_t got_len = 0;
    static const uint8_t other[6] = {0x02, 1, 2, 3, 4, 5};

    make_frame(f, MAC, 1514, 1);
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 1514)); /* receiver off */
    console_init();
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 1514)); /* fits */
    CHECK(bba_net_rx(&g_bba, f, 1514));
    CHECK(bba_net_rx(&g_bba, f, 1514));
    CHECK(bba_net_rx_must_wait(&g_bba, f, 1514)); /* two fill the ring */
    CHECK_EQ(g_bba.stats.rx_ring_full, 0);        /* asking counts nothing */
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 100)); /* a short one still fits */
    make_frame(f, other, 1514, 1);
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 1514)); /* filtered anyway */

    bba_poll(&g_bba);
    CHECK_EQ(console_rx(got, &got_len, 1), 1);
    make_frame(f, MAC, 1514, 9);
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 1514)); /* room again */
    CHECK(bba_net_rx(&g_bba, f, 1514));
    bba_poll(&g_bba);
    CHECK_EQ(console_rx(got, &got_len, 99), 2);
    CHECK(memcmp(got, f, 1514) == 0);

    /* A ring that can never hold the frame is no reason to wait. */
    gmac_write12(BBA_RHBP, RXBUF_START + 5);
    gmac_write12(BBA_RWP, RXBUF_START);
    gmac_write12(BBA_RRP, RXBUF_START);
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 1514));
    CHECK(!bba_net_rx(&g_bba, f, 1514));
    CHECK_EQ(g_bba.stats.rx_ring_full, 1);
    gmac_write12(BBA_RHBP, 0x11); /* neither is an invalid one */
    CHECK(!bba_net_rx_must_wait(&g_bba, f, 100));
}

int main(void)
{
    test_reset_state();
    test_init_and_rx();
    test_short_frame_padding_and_multicast();
    test_ring_wrap();
    test_libogc2_ring();
    test_ring_full_and_burst();
    test_mac_filter();
    test_tx();
    test_tx_wait();
    test_tx_edge_cases();
    test_irq_masking_is_level_sensitive();
    test_swiss_ingame_irq_access();
    test_write_reg_matches_write_frame();
    test_tx_start_deferred();
    test_rx_reuse_hold();
    test_ring_relayout_resync();
    test_reads_have_no_side_effects();
    test_mx_address_map();
    test_packet_memory_writes();
    test_rx_must_wait();

    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}

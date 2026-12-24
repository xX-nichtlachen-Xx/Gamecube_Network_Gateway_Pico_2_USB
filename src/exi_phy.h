// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * EXI slave PHY for the RP2350 / RP2040: makes a Raspberry Pi Pico 2 look
 * like a device in the GameCube's Serial Port 1 and shuttles EXI frames
 * to/from the BBA model.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "bba.h"

#ifdef __cplusplus
extern "C" {
#endif

#define EXI_GAP_BUCKETS 8
#define EXI_LOG_LEN     64 /* power of two */

typedef struct {
    volatile uint32_t frames;        /* chip-select assertions, without the next */
    volatile uint32_t unlogged;      /* only counted: core 0 did not keep up */
    volatile uint32_t reads;
    volatile uint32_t writes;
    volatile uint32_t short_frames;  /* CS released before a full header */
    /* Reads where the console clocked the first data bit before the reply
     * was in the FIFO. Any non-zero value means corrupted reads. */
    volatile uint32_t late_reads;
    /* Reads whose reply was queued before the console had even finished
     * sending the header (the normal case on this chip). */
    volatile uint32_t early_reads;
    volatile uint32_t rx_timeouts;   /* write data never left the PIO FIFO */
    volatile uint32_t rx_overruns;   /* write data lost: PIO FIFO was full */
    volatile uint32_t merged;        /* two frames taken for one, must stay 0 */
    volatile uint32_t tx_nobuf;      /* console TX dropped: no free buffer */
    volatile uint32_t tx_queue_full;
    /* CPU cycles from "the header byte the reply depends on arrived" to
     * "reply queued". See exi_phy_cycles_per_us(). */
    volatile uint32_t arm_min, arm_max;
    volatile uint64_t arm_sum;
    /* Smallest number of header clocks still to come when a reply was
     * queued. Negative values are clocks into the data phase (late). */
    volatile int32_t lead_min;
    /* Idle time the console leaves between header and data, in CPU cycles.
     * Exact when the reply was early; otherwise measured from the moment the
     * firmware noticed the header had ended, so a lower bound. */
    volatile uint32_t gap_min, gap_max;
    volatile uint32_t gap_hist[EXI_GAP_BUCKETS];
} exi_stats_t;

/* Upper bounds of the gap histogram buckets in nanoseconds (last = open). */
extern const uint16_t exi_gap_bucket_ns[EXI_GAP_BUCKETS];

typedef struct {
    uint8_t  hdr[4];
    uint16_t len;        /* bytes captured (writes) or 0 */
    uint8_t  flags;      /* EXI_LOG_* */
    int8_t   lead;       /* header clocks left when the reply was queued */
    uint16_t arm_cycles;
    uint16_t gap_cycles;
    uint8_t  val;        /* read: first reply byte; register write: last data byte */
    uint32_t time_ms;    /* since start-up, of the first one */
    uint32_t count;      /* the same access this many times in a row */
} exi_log_entry_t;

enum {
    EXI_LOG_WRITE = 0x01,
    EXI_LOG_MX    = 0x02,
    EXI_LOG_LATE  = 0x04,
    EXI_LOG_SHORT = 0x08,
    EXI_LOG_DMA   = 0x10,
    EXI_LOG_EARLY = 0x20,
};

typedef enum { EXI_LOG_ALL, EXI_LOG_SETUP, EXI_LOG_LATE_READS } exi_log_t;

/* Claim PIO0 (all four state machines), two DMA channels and the PWM slice
 * of the CLK pin, and set up the pins. Call once on core 0.
 * `bba` is only stored here; it must be initialised before exi_phy_run().
 * The bus pins stay high impedance until exi_phy_run() starts. */
void exi_phy_init(bba_t *bba);

/* The bus service loop. Never returns. Runs from RAM on core 1, which does
 * nothing else: it keeps interrupts disabled there. */
void exi_phy_run(void) __attribute__((noreturn));

/* Stop/resume servicing the bus from core 0, e.g. before a restart. The
 * bus pins are released while paused. Blocks until acknowledged. */
void exi_phy_pause(bool pause);

const exi_stats_t *exi_phy_stats(void);
void exi_phy_stats_reset(void);
uint32_t exi_phy_cycles_per_us(void);

/* Work off what the bus core has noted. Call often, on core 0. */
void exi_phy_stats_poll(void);

/* Copy the most recent frames, only the writes that set the adapter up, or only
 * the late reads, each after the frame before it (oldest first). Returns the
 * count. Core 0 only. */
int exi_phy_log_read(exi_log_entry_t *out, int max, exi_log_t which);

/* TX callback to hand to bba_init(). */
void exi_phy_tx_hook(void *ctx, uint8_t *buf, const uint8_t *data, size_t len);

/* Network side: fetch the next frame the console sent, then give the buffer
 * back with the token once it is on the air. */
bool exi_phy_tx_pop(const uint8_t **data, size_t *len, uint32_t *token);
void exi_phy_tx_done(uint32_t token);

#ifdef __cplusplus
}
#endif

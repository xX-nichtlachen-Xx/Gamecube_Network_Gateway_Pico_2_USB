// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * EXI slave PHY for the RP2350 (Raspberry Pi Pico 2). Also builds for the RP2040.
 *
 * The problem this file solves
 * ----------------------------
 * EXI is SPI mode 0 at up to 27 MHz with the console as master, and one chip
 * select assertion ("frame") looks like this:
 *
 *     CS low | header: 2 or 4 bytes | short pause | data ... | CS high
 *
 * For a read, the first data bit must be on the wire when the pause ends,
 * and which data that is depends on the header that has only just arrived.
 * The pause is just the time the console's CPU needs to start the next
 * transfer (about a microsecond, unmeasured).
 *
 * How the PIO does it
 * -------------------
 * Three PIO state machines follow the bus bit by bit, with no notion of
 * "transactions", so pauses anywhere in a frame cost nothing:
 *
 *   RX  shifts every DO bit in on the rising clock edge and pushes whole
 *       bytes into an 8-deep FIFO. The CPU reads the header straight out of
 *       it; for writes a DMA channel drains the rest into a capture buffer.
 *   TX  watches the same clock and decides the header length itself from
 *       the very first bit (bit 7 of byte 0 is the "MX" flag: 4-byte header,
 *       else 2). It skips exactly that many clocks and then shifts out
 *       whatever the CPU has queued in its 8-deep FIFO. Because of that the
 *       CPU can queue the reply BEFORE the header has finished: the address
 *       is known after byte 0 (EXI register) or byte 2 (MX), so the console
 *       is still clocking 8 header bits plus the pause while the reply is
 *       already waiting. Long replies are topped up by a second DMA channel.
 *   OE  drives DI only while CS is low, in hardware. DI is shared with
 *       memory card slot A and the IPL chip.
 *
 * Reply bits change right after the rising edge on which the console sampled
 * the previous bit (not on the falling edge as a textbook mode-0 slave does):
 * the PIO needs about 4 cycles to see an edge through the input synchroniser,
 * which after a falling edge would be too late for the next rising edge at
 * 27 MHz, but after a rising edge leaves most of a clock period of set-up.
 *
 * The CPU's job (core 1, from RAM, interrupts off) is reduced to: read the
 * header, look the reply up, queue it, and reset the state machines when CS
 * goes high. A PWM slice counts clock edges on the side so the firmware can
 * report how early every reply was ("bus" command).
 *
 * The console may start its next frame well under a microsecond after a write
 * (Swiss's in-game driver does), and the reply to a register read is then due
 * 16 clocks later. So as little as possible happens after CS went high:
 * register writes are applied byte by byte as they come in, and the statistics
 * are noted during the frame and worked off by core 0.
 *
 * The work during the frame has to be short, too: if CS goes high and low again
 * unseen, the next frame looks like more data. Sending takes too long for that,
 * and for the gap right after the start bit as well: Swiss's in-game driver then
 * reads the interrupt status, the only reply due after 16 clocks instead of 32.
 * Measured: every late read was this one. So the send waits for the end of the
 * next frame, or for a console that stays quiet (SEND_IDLE_PASSES). If that frame
 * is a long read, the send goes out during it: the driver asks for the next packet
 * and then reads the last one, and waiting 0.5 ms for that costs a third of the speed.
 *
 * The way from CS high back to the idle loop is as long as the console's gap.
 * Every counter or check added there makes replies late, even if it looks like
 * nothing: look at the machine code and at `late_reads` after a change.
 *
 * Watch `late_reads` and `merged` (must stay 0).
 */
#include "exi_phy.h"

#include <string.h>

#include "config.h"
#include "hardware/clocks.h"
#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/pio.h"
#include "hardware/pio_instructions.h"
#include "hardware/pwm.h"
#include "hardware/structs/busctrl.h"
#if defined(__riscv)
#include "hardware/riscv.h"
#else
#include "hardware/structs/systick.h"
#endif
#include "hardware/sync.h"
#include "pico/platform.h"
#include "pico/time.h"

#ifndef busctrl_hw /* SDK 2.0 name */
#define busctrl_hw bus_ctrl_hw
#endif

#if (EXI_PIN_CLK & 1) == 0
#error "EXI_PIN_CLK must be an odd GPIO: only odd pins are PWM B (counter) inputs"
#endif
#if EXI_PIN_CS > 29 || EXI_PIN_CLK > 29 || EXI_PIN_MOSI > 29 || EXI_PIN_MISO > 29 || EXI_PIN_INT > 29
#error "EXI pins must be GPIO0..29"
#endif

#define EXI_PIO     pio0
#define EXI_PIO_HW  pio0_hw
enum { SM_RX = 0, SM_TX = 1, SM_OE = 2 };
#define SM_BUS_MASK ((1u << SM_RX) | (1u << SM_TX))
#define SM_ALL_MASK (SM_BUS_MASK | (1u << SM_OE))

#define CS_MASK   (1u << EXI_PIN_CS)
#define INT_MASK  (1u << EXI_PIN_INT)
#define RX_EMPTY  (1u << (PIO_FSTAT_RXEMPTY_LSB + SM_RX))
#define RX_STALL  (1u << (PIO_FDEBUG_RXSTALL_LSB + SM_RX))

#define CPU_REPLY_LEN 4    /* bytes the CPU queues itself; bba_read_lookup gives >= 4 */
#define DMA_REPLY_MAX 2048 /* further bytes offered for MX reads */
#define SPIN_LIMIT    2000 /* bounded waits on hardware */

/* Hot code: always inlined into the RAM-resident loop. */
#define FAST static inline __attribute__((always_inline))
#define RAM_FUNC(name) __not_in_flash_func(name)

/* Bump a counter; compiles to nothing with ENABLE_BUS_STATS 0. */
#define STAT_INC(field)          \
    do {                         \
        if (ENABLE_BUS_STATS) {  \
            s_stats.field++;     \
        }                        \
    } while (0)

/* ---- PIO programs ---------------------------------------------------------
 *
 * Built at run time with pio_encode_*() so the pin numbers in "wait gpio"
 * come straight from config.h and no pioasm is needed. Addresses are
 * relative to the program start; pio_add_program() relocates the jumps.
 */

/* RX: DO -> FIFO, MSB first, autopush every 8 bits.
 *   0: wait 0 gpio CS
 *   1: wait 1 gpio CLK     <- wrap target
 *   2: in   pins, 1        ; in_base = DO
 *   3: wait 0 gpio CLK     <- wrap
 */
#define RX_WRAP_TARGET 1
#define RX_WRAP        3
static uint16_t s_rx_code[4];

/* TX: header skip, then FIFO -> DI, MSB first, autopull every 8 bits.
 *   0: wait 0 gpio CS
 *   1: wait 1 gpio CLK     ; header bit 1 is on DO now
 *   2: jmp  pin, 5         ; jmp_pin = DO: set = MX = 4-byte header
 *   3: set  x, 14          ; 2-byte header: 15 more clocks
 *   4: jmp  6
 *   5: set  x, 30          ; 4-byte header: 31 more clocks
 *   6: wait 0 gpio CLK
 *   7: wait 1 gpio CLK
 *   8: jmp  x--, 6
 *   9: wait 0 gpio CLK     ; header complete
 *  10: out  pins, 1        ; first reply bit; stalls until the CPU queued it
 *  11: wait 1 gpio CLK     <- wrap target: the console samples here
 *  12: out  pins, 1        ; next bit, right after the sampling edge
 *  13: wait 0 gpio CLK     <- wrap
 * For writes nothing is queued: the SM just stalls at 10 until CS rises.
 */
#define TX_WRAP_TARGET 11
#define TX_WRAP        13
static uint16_t s_tx_code[14];

/* OE: DI is an output only while CS is low.
 *   0: wait 0 gpio CS      <- wrap target
 *   1: set  pindirs, 1
 *   2: wait 1 gpio CS
 *   3: set  pindirs, 0     <- wrap
 */
static uint16_t s_oe_code[4];

static void build_programs(void)
{
    s_rx_code[0] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CS);
    s_rx_code[1] = (uint16_t)pio_encode_wait_gpio(true, EXI_PIN_CLK);
    s_rx_code[2] = (uint16_t)pio_encode_in(pio_pins, 1);
    s_rx_code[3] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CLK);

    s_tx_code[0] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CS);
    s_tx_code[1] = (uint16_t)pio_encode_wait_gpio(true, EXI_PIN_CLK);
    s_tx_code[2] = (uint16_t)pio_encode_jmp_pin(5);
    s_tx_code[3] = (uint16_t)pio_encode_set(pio_x, 14);
    s_tx_code[4] = (uint16_t)pio_encode_jmp(6);
    s_tx_code[5] = (uint16_t)pio_encode_set(pio_x, 30);
    s_tx_code[6] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CLK);
    s_tx_code[7] = (uint16_t)pio_encode_wait_gpio(true, EXI_PIN_CLK);
    s_tx_code[8] = (uint16_t)pio_encode_jmp_x_dec(6);
    s_tx_code[9] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CLK);
    s_tx_code[10] = (uint16_t)pio_encode_out(pio_pins, 1);
    s_tx_code[11] = (uint16_t)pio_encode_wait_gpio(true, EXI_PIN_CLK);
    s_tx_code[12] = (uint16_t)pio_encode_out(pio_pins, 1);
    s_tx_code[13] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CLK);

    s_oe_code[0] = (uint16_t)pio_encode_wait_gpio(false, EXI_PIN_CS);
    s_oe_code[1] = (uint16_t)pio_encode_set(pio_pindirs, 1);
    s_oe_code[2] = (uint16_t)pio_encode_wait_gpio(true, EXI_PIN_CS);
    s_oe_code[3] = (uint16_t)pio_encode_set(pio_pindirs, 0);
}

static uint load_program(const uint16_t *code, uint8_t len)
{
    pio_program_t prog = {.instructions = code, .length = len, .origin = -1};
#if PICO_PIO_VERSION > 0
    prog.used_gpio_ranges = 1; /* GPIO 0..29 only, no high bank */
#endif
    int off = pio_add_program(EXI_PIO, &prog);
    if (off < 0) {
        panic("EXI: no room for the PIO programs");
    }
    return (uint)off;
}

/* ---- single-producer single-consumer queue between the cores -------------- */

#define SPSC_LEN 32 /* power of two */
_Static_assert(SPSC_LEN > EXI_NUM_BUFFERS, "the return queue must never fill");
_Static_assert((SPSC_LEN & (SPSC_LEN - 1)) == 0, "the queue indices wrap at 2^32");
typedef struct {
    volatile uint32_t head, tail;
    volatile uint32_t item[SPSC_LEN];
} spsc_t;

FAST bool spsc_push(spsc_t *q, uint32_t v)
{
    uint32_t h = q->head;
    if (h - q->tail >= SPSC_LEN) {
        return false;
    }
    q->item[h % SPSC_LEN] = v;
    __dmb(); /* item visible before the index */
    q->head = h + 1;
    return true;
}

FAST bool spsc_pop(spsc_t *q, uint32_t *v)
{
    uint32_t t = q->tail;
    if (t == q->head) {
        return false;
    }
    __dmb();
    *v = q->item[t % SPSC_LEN];
    __dmb(); /* item read before the slot is handed back */
    q->tail = t + 1;
    return true;
}

/* ---- state ---------------------------------------------------------------- */

static bba_t *s_bba;
static uint8_t s_bufs[EXI_NUM_BUFFERS * BBA_FRAME_BUF_SIZE] __attribute__((aligned(4)));
static uint8_t s_free[EXI_NUM_BUFFERS]; /* PHY-owned free list */
static int s_nfree;
static uint8_t s_fifo; /* the buffer the model holds as its TX FIFO (one at most) */
static int s_cur;     /* buffer the next write is captured into */
static spsc_t s_txq;  /* PHY -> net: frames to send */
static spsc_t s_retq; /* net -> PHY: buffers coming back */

static uint s_rx_off, s_tx_off, s_oe_off;
static int s_dma_rx, s_dma_tx;
static uint32_t r_dma_rx_ctrl, r_dma_tx_ctrl; /* CTRL_TRIG images, EN included */
static uint32_t r_rx_jmp0, r_tx_jmp0, r_oe_jmp0, r_tx_pins0, r_oe_release;
static io_ro_32 *s_clk_ctr; /* PWM counter on CLK */

static bool s_irq_low;
static volatile bool s_running, s_pause_req, s_paused;
static uint32_t s_cycles_per_us;

static exi_stats_t s_stats;
static exi_log_entry_t s_log[EXI_LOG_LEN];
static uint32_t s_log_head;
static exi_log_entry_t s_setup[EXI_LOG_LEN]; /* set-up writes only */
static uint32_t s_setup_head;
static exi_log_entry_t s_late[EXI_LOG_LEN];  /* late reads, each after its predecessor */
static uint32_t s_late_head;
static uint32_t s_gap_bucket_cycles[EXI_GAP_BUCKETS];

const uint16_t exi_gap_bucket_ns[EXI_GAP_BUCKETS] = {250, 500, 750, 1000, 1500, 2000, 4000, 0};

/* ---- small always-inline helpers ------------------------------------------ */

FAST bool cs_high(void)
{
    return (sio_hw->gpio_in & CS_MASK) != 0;
}

FAST uint32_t clk_count(void)
{
    return *s_clk_ctr;
}

/* Clock edges since `base` (16-bit counter). */
FAST uint32_t clk_delta(uint32_t base)
{
    return (clk_count() - base) & 0xffffu;
}

/* A cycle counter that counts DOWN at the CPU clock, 24 bits wide.
 * Interval = earlier - later. Arm cores: SysTick. RISC-V cores (Hazard3):
 * mcycle counts up, so it is negated to give the same meaning. */
#if defined(__riscv)
FAST uint32_t cycles_now(void)
{
    return 0u - (uint32_t)riscv_read_csr(mcycle);
}
#else
FAST uint32_t cycles_now(void)
{
    return systick_hw->cvr;
}
#endif

FAST uint32_t cycles_since(uint32_t then)
{
    return (then - cycles_now()) & 0x00ffffffu;
}

FAST uint8_t *buf_at(int idx)
{
    return s_bufs + (uint32_t)idx * BBA_FRAME_BUF_SIZE;
}

FAST void irq_update(void)
{
    bool low = bba_irq_asserted(s_bba);
    if (low != s_irq_low) {
        s_irq_low = low;
        if (low) {
            sio_hw->gpio_oe_set = INT_MASK; /* drive the (preset) 0 */
        } else {
            sio_hw->gpio_oe_clr = INT_MASK; /* let the pull-up have it */
        }
    }
}

/* Next header byte, or -1 if CS went high first. */
FAST int rx_byte(void)
{
    for (;;) {
        if (!(EXI_PIO_HW->fstat & RX_EMPTY)) {
            return (int)(uint8_t)EXI_PIO_HW->rxf[SM_RX];
        }
        if (cs_high()) {
            /* The last byte may have landed while we looked at CS. */
            if (!(EXI_PIO_HW->fstat & RX_EMPTY)) {
                return (int)(uint8_t)EXI_PIO_HW->rxf[SM_RX];
            }
            return -1;
        }
    }
}

FAST void dma_start(int ch, const volatile void *rd, volatile void *wr, uint32_t n, uint32_t ctrl)
{
    dma_channel_hw_t *c = &dma_hw->ch[ch];
    c->read_addr = (uintptr_t)rd;
    c->write_addr = (uintptr_t)wr;
    c->transfer_count = n;
    c->ctrl_trig = ctrl; /* EN set: starts */
}

FAST void dma_stop(int ch)
{
    dma_hw->abort = 1u << ch;
    while (dma_hw->ch[ch].ctrl_trig & DMA_CH0_CTRL_TRIG_BUSY_BITS) {
    }
}

FAST void fifo_flush(pio_sm_hw_t *sm, uint32_t join_bit)
{
    /* Changing the FIFO join clears both FIFOs; flip it and flip it back. */
    hw_xor_bits(&sm->shiftctrl, join_bit);
    hw_xor_bits(&sm->shiftctrl, join_bit);
}

/* Put RX and TX back at "wait for CS low" with empty FIFOs and shift
 * registers. OE is never touched: it tracks CS by itself. */
FAST void bus_sm_reset(void)
{
    pio_hw_t *p = EXI_PIO_HW;
    hw_clear_bits(&p->ctrl, SM_BUS_MASK << PIO_CTRL_SM_ENABLE_LSB);
    p->sm[SM_TX].instr = r_tx_pins0; /* DI reads 0 at the start of a frame */
    p->sm[SM_RX].instr = r_rx_jmp0;
    p->sm[SM_TX].instr = r_tx_jmp0;
    fifo_flush(&p->sm[SM_RX], PIO_SM0_SHIFTCTRL_FJOIN_RX_BITS);
    fifo_flush(&p->sm[SM_TX], PIO_SM0_SHIFTCTRL_FJOIN_TX_BITS);
    p->fdebug = RX_STALL; /* write 1 to clear */
    hw_set_bits(&p->ctrl, (SM_BUS_MASK << PIO_CTRL_SM_RESTART_LSB) |
                              (SM_BUS_MASK << PIO_CTRL_SM_ENABLE_LSB));
}

/* Takes back at most one returned buffer, only when none is left: this runs
 * between two frames, right before the console's next read, so its time must
 * not grow with the number of buffers. The queue has room for all of them. */
FAST bool spare_available(void)
{
    uint32_t idx;
    if (s_nfree == 0 && spsc_pop(&s_retq, &idx)) {
        s_free[s_nfree++] = (uint8_t)idx;
    }
    return s_nfree > 0;
}

FAST uint16_t sat16(uint32_t v)
{
    return v > 0xffff ? 0xffff : (uint16_t)v;
}

/* ---- buffer hand-over with the network side ------------------------------- */

void RAM_FUNC(exi_phy_tx_hook)(void *ctx, uint8_t *buf, const uint8_t *data, size_t len)
{
    (void)ctx;
    uint32_t idx = s_fifo; /* `buf` is always the one retained last */
    if (len != 0) {
        uint32_t item = (idx << 24) | ((uint32_t)(data - buf) << 16) | (uint32_t)len;
        if (spsc_push(&s_txq, item)) {
            /* The buffer comes back through s_retq. Without another one for
             * the next frame, the console has to wait for that. */
            if (!spare_available()) {
                bba_tx_wait(s_bba);
            }
            return;
        }
        STAT_INC(tx_queue_full);
    }
    s_free[s_nfree++] = (uint8_t)idx;
}

bool exi_phy_tx_pop(const uint8_t **data, size_t *len, uint32_t *token)
{
    uint32_t item;
    if (!spsc_pop(&s_txq, &item)) {
        return false;
    }
    uint32_t idx = item >> 24;
    *data = buf_at((int)idx) + ((item >> 16) & 0xff);
    *len = item & 0xffff;
    *token = idx;
    return true;
}

void exi_phy_tx_done(uint32_t token)
{
    /* Cannot overflow: there are fewer buffers than queue slots. */
    spsc_push(&s_retq, token);
}

/* ---- statistics ----------------------------------------------------------- */

const exi_stats_t *exi_phy_stats(void)
{
    return &s_stats;
}

void exi_phy_stats_reset(void)
{
    memset((void *)&s_stats, 0, sizeof(s_stats));
    s_stats.arm_min = UINT32_MAX;
    s_stats.gap_min = UINT32_MAX;
    s_stats.lead_min = INT32_MAX;
}

uint32_t exi_phy_cycles_per_us(void)
{
    return s_cycles_per_us;
}

int exi_phy_log_read(exi_log_entry_t *out, int max, exi_log_t which)
{
    const exi_log_entry_t *log = which == EXI_LOG_SETUP        ? s_setup
                                 : which == EXI_LOG_LATE_READS ? s_late
                                                               : s_log;
    uint32_t head = which == EXI_LOG_SETUP        ? s_setup_head
                    : which == EXI_LOG_LATE_READS ? s_late_head
                                                  : s_log_head;
    int n = head < EXI_LOG_LEN ? (int)head : EXI_LOG_LEN;
    if (n > max) {
        n = max;
    }
    for (int i = 0; i < n; i++) {
        out[i] = log[(head - (uint32_t)n + (uint32_t)i) % EXI_LOG_LEN];
    }
    return n;
}

/* ---- pause (core 0 restarts the chip, or wants the bus pins released) ----- */

void exi_phy_pause(bool pause)
{
    s_pause_req = pause;
    if (!s_running) {
        return;
    }
    for (int i = 0; i < 500 && s_paused != pause; i++) {
        sleep_ms(1);
    }
}

static void RAM_FUNC(pause_here)(void)
{
    pio_hw_t *p = EXI_PIO_HW;
    hw_clear_bits(&p->ctrl, SM_ALL_MASK << PIO_CTRL_SM_ENABLE_LSB);
    p->sm[SM_OE].instr = r_oe_release; /* DI back to input */
    sio_hw->gpio_oe_clr = INT_MASK;
    s_irq_low = false;

    s_paused = true;
    while (s_pause_req) {
        /* Spin in RAM, touching nothing. */
    }
    s_paused = false;

    p->sm[SM_OE].instr = r_oe_jmp0;
    hw_set_bits(&p->ctrl, (1u << SM_OE) << PIO_CTRL_SM_RESTART_LSB);
    bus_sm_reset();
    hw_set_bits(&p->ctrl, (1u << SM_OE) << PIO_CTRL_SM_ENABLE_LSB);
}

/* ---- bookkeeping ----------------------------------------------------------
 * Core 1 notes each frame while it is still on the bus (rec_note), core 0 turns
 * the notes into statistics and the log (exi_phy_stats_poll). If core 0 falls
 * behind, frames are only counted.
 */

#define REC_LEN 1024 /* power of two */

typedef struct {
    uint8_t  hdr[4];
    uint32_t arm_cycles, gap_cycles;
    int16_t  lead;
    uint16_t len;
    uint8_t  val;  /* read: first reply byte; register write: last data byte */
    bool     have_hdr, armed;
} frame_rec_t;

#if ENABLE_BUS_STATS
static frame_rec_t s_rec[REC_LEN];
#else
static frame_rec_t s_rec[1];
#endif
static volatile uint32_t s_rec_head, s_rec_tail; /* written by core 1 / core 0 */
static frame_rec_t s_rec_none; /* no room: the note goes nowhere */

/* Never NULL; the caller adds length and value and moves the head on. */
FAST frame_rec_t *rec_note(const uint8_t hdr[4], bool have_hdr, bool armed, int32_t lead,
                           uint32_t arm_cycles, uint32_t gap_cycles)
{
    uint32_t head = s_rec_head;
    frame_rec_t *r = &s_rec[head % count_of(s_rec)];
    if (armed && lead < 0) {
        s_stats.late_reads++;
    }
    if (head - s_rec_tail >= count_of(s_rec)) {
        s_stats.unlogged++;
        r = &s_rec_none;
    }
    r->hdr[0] = hdr[0];
    r->hdr[1] = hdr[1];
    r->hdr[2] = hdr[2];
    r->hdr[3] = hdr[3];
    r->arm_cycles = arm_cycles;
    r->gap_cycles = gap_cycles;
    r->lead = (int16_t)lead;
    r->have_hdr = have_hdr;
    r->armed = armed;
    return r;
}

/* A register write that sets the adapter up, not one of normal operation. */
static bool is_setup_write(const frame_rec_t *r)
{
    if (!bba_hdr_is_mx(r->hdr[0])) {
        unsigned reg = r->hdr[0] & 0x3f;
        return reg != BBA_CMD_IRQ_MASK && reg != BBA_CMD_IRQ_STAT;
    }
    unsigned addr = bba_hdr_mx_addr(r->hdr);
    switch (addr) {
    case BBA_NCRA: /* not the plain "send" with the receiver on */
        return (r->val & (BBA_NCRA_RESET | BBA_NCRA_SR)) != BBA_NCRA_SR;
    case BBA_IR:
    case BBA_RRP:
    case BBA_RRP + 1:
    case BBA_WRTXFIFOD:
        return false;
    default:
        return addr < BBA_PAGE_SIZE;
    }
}

static void record_work(const frame_rec_t *r)
{
    uint8_t flags = 0;
    bool write = bba_hdr_is_write(r->hdr[0]);
    s_stats.frames++;
    if (!r->have_hdr) {
        s_stats.short_frames++;
        flags |= EXI_LOG_SHORT;
    } else if (write) {
        s_stats.writes++;
        flags |= EXI_LOG_WRITE;
    } else {
        s_stats.reads++;
    }
    if (bba_hdr_is_mx(r->hdr[0])) {
        flags |= EXI_LOG_MX;
    }
    if (r->armed) {
        if (bba_hdr_is_mx(r->hdr[0])) {
            flags |= EXI_LOG_DMA; /* MX replies are always topped up by DMA */
        }
        if (r->lead < 0) { /* counted already */
            flags |= EXI_LOG_LATE;
        } else if (r->lead > 0) {
            s_stats.early_reads++;
            flags |= EXI_LOG_EARLY;
        }
        if (r->lead < s_stats.lead_min) s_stats.lead_min = r->lead;
        if (r->arm_cycles < s_stats.arm_min) s_stats.arm_min = r->arm_cycles;
        if (r->arm_cycles > s_stats.arm_max) s_stats.arm_max = r->arm_cycles;
        s_stats.arm_sum += r->arm_cycles;
    }
    if (r->gap_cycles) {
        if (r->gap_cycles < s_stats.gap_min) s_stats.gap_min = r->gap_cycles;
        if (r->gap_cycles > s_stats.gap_max) s_stats.gap_max = r->gap_cycles;
        int bkt = 0;
        while (bkt < EXI_GAP_BUCKETS - 1 && r->gap_cycles > s_gap_bucket_cycles[bkt]) {
            bkt++;
        }
        s_stats.gap_hist[bkt]++;
    }

    exi_log_entry_t n = {
        .hdr = {r->hdr[0], r->hdr[1], r->hdr[2], r->hdr[3]},
        .len = r->len,
        .flags = flags,
        .lead = (int8_t)(r->lead < -128 ? -128 : r->lead > 127 ? 127 : r->lead),
        .val = r->val,
        .arm_cycles = sat16(r->arm_cycles),
        .gap_cycles = sat16(r->gap_cycles),
        .time_ms = to_ms_since_boot(get_absolute_time()),
        .count = 1,
    };
    if (r->have_hdr && write && is_setup_write(r)) {
        s_setup[s_setup_head++ % EXI_LOG_LEN] = n;
    }
    exi_log_entry_t *last = &s_log[(s_log_head - 1) % EXI_LOG_LEN];
    if ((flags & EXI_LOG_LATE) && s_log_head) {
        s_late[s_late_head++ % EXI_LOG_LEN] = *last;
        s_late[s_late_head++ % EXI_LOG_LEN] = n;
    }
    /* The same access again and again (polling) stays one entry. */
    if (s_log_head && last->flags == n.flags && last->len == n.len && last->val == n.val &&
        !memcmp(last->hdr, n.hdr, sizeof(n.hdr))) {
        last->count++;
        return;
    }
    s_log[s_log_head % EXI_LOG_LEN] = n;
    s_log_head++;
}

void exi_phy_stats_poll(void)
{
    for (int i = 0; i < 256 && s_rec_tail != s_rec_head; i++) {
        __dmb(); /* the note is complete before the head moved */
        record_work(&s_rec[s_rec_tail % count_of(s_rec)]);
        __dmb();
        s_rec_tail++;
    }
}

/* ---- the service loop ----------------------------------------------------- */

/* Passes of the idle loop, several microseconds in all: longer than any gap
 * between two frames that belong together. */
#define SEND_IDLE_PASSES 100

/* A read of packet memory that has come this far past its header is a long one:
 * enough time to send meanwhile without missing its end. */
#define SEND_READ_CLOCKS 64

void RAM_FUNC(exi_phy_run)(void)
{
    bba_t *const bba = s_bba;
    pio_hw_t *const p = EXI_PIO_HW;
    io_wo_32 *const txf = &p->txf[SM_TX];

    (void)save_and_disable_interrupts(); /* for good: nothing else runs here */

    /* Core 1 wins bus arbitration against core 0 and the USB stack. */
    busctrl_hw->priority = BUSCTRL_BUS_PRIORITY_PROC1_BITS;

    /* Free-running cycle counter for the statistics (no interrupt). */
#if defined(__riscv)
    riscv_clear_csr(0x320, 1u); /* mcountinhibit.CY: Hazard3 resets with mcycle stopped */
#else
    systick_hw->rvr = 0x00ffffffu;
    systick_hw->cvr = 0;
    systick_hw->csr = (1u << 2) | (1u << 0); /* CLKSOURCE = CPU, ENABLE */
#endif

    s_running = true;
    bus_sm_reset();
    hw_set_bits(&p->ctrl, ((1u << SM_OE) << PIO_CTRL_SM_RESTART_LSB) |
                              ((1u << SM_OE) << PIO_CTRL_SM_ENABLE_LSB));

    uint32_t base = clk_count();
    uint32_t send_in = 0; /* a send is pending: idle passes left until it is due */

    for (;;) {
        /* ---- bus idle ---- */
        while (cs_high()) {
            base = clk_count(); /* other devices share CLK: re-take it */
            if (send_in) {
                if (--send_in == 0) {
                    bba_tx_start(bba);
                    irq_update();
                }
                continue;
            }
            bba_poll(bba);
            if (bba_tx_waiting(bba) && spare_available()) {
                bba_tx_done(bba);
            }
            irq_update();
            if (s_pause_req) {
                pause_here();
                base = clk_count();
            }
        }

        /* ---- frame ---- */
        uint8_t hdr[4] = {0, 0, 0, 0};
        uint32_t hdr_bits = 0, len = 0, t_need = 0, arm_cycles = 0, gap_cycles = 0;
        int32_t lead = 0;
        unsigned got = 0, hlen = 0;
        bool have_hdr = false, is_write = false, armed = false, tx_dma = false, rx_dma = false;
        frame_rec_t *rec = NULL;
        uint8_t val = 0;
        uint8_t *const f = buf_at(s_cur);

        int c = rx_byte();
        if (c >= 0) {
            hdr[0] = (uint8_t)c;
            got = 1;
            hlen = bba_hdr_len(hdr[0]);
            hdr_bits = hlen * 8;
            is_write = bba_hdr_is_write(hdr[0]);

            if (!is_write) {
                /* The reply depends on byte 0 (EXI) or bytes 0..2 (MX):
                 * queue it as soon as those are in, while the console is
                 * still sending the rest of the header. */
                unsigned need = bba_hdr_is_mx(hdr[0]) ? 3 : 1;
                while (got < need && (c = rx_byte()) >= 0) {
                    hdr[got++] = (uint8_t)c;
                }
                if (got == need) {
                    if (ENABLE_BUS_STATS) {
                        t_need = cycles_now();
                    }
                    size_t avail;
                    const uint8_t *r = bba_read_lookup(bba, hdr, &avail);
                    *txf = (uint32_t)r[0] << 24; /* TX shifts out bits 31..24 */
                    *txf = (uint32_t)r[1] << 24;
                    *txf = (uint32_t)r[2] << 24;
                    *txf = (uint32_t)r[3] << 24;
                    if (avail > CPU_REPLY_LEN) {
                        uint32_t n = avail - CPU_REPLY_LEN;
                        dma_start(s_dma_tx, r + CPU_REPLY_LEN, txf,
                                  n < DMA_REPLY_MAX ? n : DMA_REPLY_MAX, r_dma_tx_ctrl);
                        tx_dma = true;
                    }
                    if (ENABLE_BUS_STATS) {
                        arm_cycles = cycles_since(t_need);
                        lead = (int32_t)hdr_bits - (int32_t)clk_delta(base);
                        armed = true;
                        val = r[0];
                    }
                }
            }

            while (got < hlen && (c = rx_byte()) >= 0) {
                hdr[got++] = (uint8_t)c;
            }
            have_hdr = got == hlen;

            if (have_hdr && is_write) {
                if (ENABLE_BUS_STATS) {
                    rec = rec_note(hdr, true, false, 0, 0, 0);
                }
            }
            if (have_hdr && is_write && bba_hdr_is_reg(hdr)) {
                /* Registers: applied byte by byte, done when CS goes high. The
                 * FIFO holds 8 bytes meanwhile, more than the console sends in
                 * one go. */
                uint32_t n = 0;
                while ((c = rx_byte()) >= 0) {
                    val = (uint8_t)c;
                    bba_write_reg(bba, hdr, n++, val);
                }
                len = hlen + n;
                if (n > 1 && bba_hdr_is_mx(hdr[0]) && bba_hdr_mx_addr(hdr) == BBA_NCRA) {
                    /* Drivers write this one alone: CS went high and low again
                     * unseen, and the next frame was taken for data. */
                    STAT_INC(merged);
                }
                if (p->fdebug & RX_STALL) {
                    STAT_INC(rx_overruns);
                }
            } else if (have_hdr && is_write) {
                /* The capture buffer gets header + data, as bba_write_frame()
                 * wants it. Data bytes wait in the 8-deep FIFO meanwhile. */
                f[0] = hdr[0];
                f[1] = hdr[1];
                f[2] = hdr[2];
                f[3] = hdr[3];
                dma_start(s_dma_rx, &p->rxf[SM_RX], f + hlen, BBA_FRAME_BUF_SIZE - hlen,
                          r_dma_rx_ctrl);
                rx_dma = true;
            } else if (send_in && tx_dma && bba_hdr_mx_addr(hdr) >= BBA_PAGE_SIZE) {
                /* Here, not in a place that writes pass, too: see the top. */
                while (!cs_high() && clk_delta(base) <= hdr_bits + SEND_READ_CLOCKS) {
                }
                if (!cs_high()) {
                    send_in = 0;
                    bba_tx_start(bba);
                }
            }

            /* Time the console's pause before the data phase. */
            if (ENABLE_BUS_STATS && armed && have_hdr) {
                uint32_t t_end = 0;
                bool seen_end = false;
                while (!cs_high()) {
                    uint32_t d = clk_delta(base);
                    uint32_t now = cycles_now();
                    if (d > hdr_bits) {
                        if (seen_end) {
                            gap_cycles = (t_end - now) & 0x00ffffffu;
                        }
                        break;
                    }
                    if (d == hdr_bits && !seen_end) {
                        t_end = now;
                        seen_end = true;
                    }
                }
                rec = rec_note(hdr, true, true, lead, arm_cycles, gap_cycles);
            }
        }

        while (!cs_high()) {
        }

        /* ---- frame end ---- */
        if (tx_dma) {
            dma_stop(s_dma_tx);
        }
        if (rx_dma) {
            /* Let the DMA take the last bytes out of the FIFO first. */
            int spin = 0;
            while (!(p->fstat & RX_EMPTY) && ++spin < SPIN_LIMIT) {
            }
            dma_stop(s_dma_rx);
            len = (uint32_t)((uint8_t *)dma_hw->ch[s_dma_rx].write_addr - f);
            if (spin >= SPIN_LIMIT) {
                STAT_INC(rx_timeouts);
                len = 0;
            } else if (p->fdebug & RX_STALL) {
                /* The FIFO was full at some point: bits were lost. */
                STAT_INC(rx_overruns);
                len = 0;
            }
        }
        bus_sm_reset();
        base = clk_count();
        if (send_in) { /* the start bit came with the frame before this one */
            send_in = 0;
            bba_tx_start(bba);
        } else if (bba->tx_start) {
            send_in = SEND_IDLE_PASSES;
        }

        if (rx_dma && len >= 3) {
            bool fifo = bba_hdr_is_mx(f[0]) && bba_hdr_mx_addr(f) == BBA_WRTXFIFOD;
            /* Only the first piece of a frame takes a buffer. */
            if (fifo && !bba->tx_buf && !spare_available()) {
                STAT_INC(tx_nobuf);
            } else if (bba_write_frame(bba, f, len)) {
                /* The buffer became the TX FIFO; capture into a spare.
                 * (A transmit may have handed buffers back just now.) */
                s_fifo = (uint8_t)s_cur;
                spare_available();
                s_cur = s_free[--s_nfree];
            }
        }
        irq_update();

        if (ENABLE_BUS_STATS) {
            if (!rec) { /* CS went high before the header was complete */
                rec = rec_note(hdr, false, false, 0, 0, 0);
            }
            rec->len = (uint16_t)len;
            rec->val = val;
            if (rec != &s_rec_none) {
                __dmb(); /* the note is complete before core 0 sees it */
                s_rec_head++;
            }
        }
    }
}

/* ---- one-time setup ------------------------------------------------------- */

static void sm_setup(uint sm, uint off, pio_sm_config *c)
{
    sm_config_set_clkdiv_int_frac8(c, 1, 0);
    pio_sm_init(EXI_PIO, sm, off, c); /* leaves the SM disabled */
}

void exi_phy_init(bba_t *bba)
{
    s_bba = bba;
    s_cycles_per_us = clock_get_hz(clk_sys) / 1000000u;
    exi_phy_stats_reset();
    for (int i = 0; i < EXI_GAP_BUCKETS; i++) {
        s_gap_bucket_cycles[i] = (uint32_t)exi_gap_bucket_ns[i] * s_cycles_per_us / 1000u;
    }
    s_cur = 0;
    s_nfree = 0;
    for (int i = 1; i < EXI_NUM_BUFFERS; i++) {
        s_free[s_nfree++] = (uint8_t)i;
    }

    /* ---- pins ---- */
    gpio_init(EXI_PIN_CS); /* input; pull-up so an unpowered console reads idle */
    gpio_pull_up(EXI_PIN_CS);
    gpio_init(EXI_PIN_MOSI);
    gpio_disable_pulls(EXI_PIN_MOSI);
    gpio_set_function(EXI_PIN_CLK, GPIO_FUNC_PWM); /* the PIO reads it all the same */
    gpio_disable_pulls(EXI_PIN_CLK);

    gpio_init(EXI_PIN_INT); /* open drain: output 0, toggled through OE */
    gpio_put(EXI_PIN_INT, 0);
    gpio_set_dir(EXI_PIN_INT, GPIO_IN);
    gpio_pull_up(EXI_PIN_INT);

    pio_gpio_init(EXI_PIO, EXI_PIN_MISO);
    gpio_disable_pulls(EXI_PIN_MISO);
    gpio_set_slew_rate(EXI_PIN_MISO, GPIO_SLEW_RATE_FAST);
    gpio_set_drive_strength(EXI_PIN_MISO, GPIO_DRIVE_STRENGTH_8MA);

#if EXI_PIO_SYNC_BYPASS
    hw_set_bits(&EXI_PIO_HW->input_sync_bypass,
                (1u << EXI_PIN_CLK) | (1u << EXI_PIN_MOSI) | (1u << EXI_PIN_CS));
#endif

    /* ---- clock edge counter: PWM slice in "count rising edges of B" ---- */
    uint slice = pwm_gpio_to_slice_num(EXI_PIN_CLK);
    pwm_config pc = pwm_get_default_config();
    pwm_config_set_clkdiv_mode(&pc, PWM_DIV_B_RISING);
    pwm_config_set_clkdiv_int(&pc, 1);
    pwm_config_set_wrap(&pc, 0xffff);
    pwm_init(slice, &pc, true);
    s_clk_ctr = &pwm_hw->slice[slice].ctr;

    /* ---- PIO: claim the whole block for the bus ---- */
    pio_claim_sm_mask(EXI_PIO, 0xf);
    build_programs();
    s_rx_off = load_program(s_rx_code, (uint8_t)count_of(s_rx_code));
    s_tx_off = load_program(s_tx_code, (uint8_t)count_of(s_tx_code));
    s_oe_off = load_program(s_oe_code, (uint8_t)count_of(s_oe_code));

    pio_sm_config c = pio_get_default_sm_config();
    sm_config_set_in_pins(&c, EXI_PIN_MOSI);
    sm_config_set_in_shift(&c, false, true, 8); /* MSB first, autopush 8 */
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_RX);
    sm_config_set_wrap(&c, s_rx_off + RX_WRAP_TARGET, s_rx_off + RX_WRAP);
    sm_setup(SM_RX, s_rx_off, &c);

    c = pio_get_default_sm_config();
    sm_config_set_out_pins(&c, EXI_PIN_MISO, 1);
    sm_config_set_set_pins(&c, EXI_PIN_MISO, 1);
    sm_config_set_jmp_pin(&c, EXI_PIN_MOSI);
    sm_config_set_out_shift(&c, false, true, 8); /* MSB first, autopull 8 */
    sm_config_set_fifo_join(&c, PIO_FIFO_JOIN_TX);
    sm_config_set_wrap(&c, s_tx_off + TX_WRAP_TARGET, s_tx_off + TX_WRAP);
    sm_setup(SM_TX, s_tx_off, &c);

    c = pio_get_default_sm_config();
    sm_config_set_set_pins(&c, EXI_PIN_MISO, 1);
    sm_config_set_wrap(&c, s_oe_off, s_oe_off + (uint)count_of(s_oe_code) - 1);
    sm_setup(SM_OE, s_oe_off, &c);
    pio_sm_set_consecutive_pindirs(EXI_PIO, SM_OE, EXI_PIN_MISO, 1, false);

    r_rx_jmp0 = pio_encode_jmp(s_rx_off);
    r_tx_jmp0 = pio_encode_jmp(s_tx_off);
    r_oe_jmp0 = pio_encode_jmp(s_oe_off);
    r_tx_pins0 = pio_encode_set(pio_pins, 0);
    r_oe_release = pio_encode_set(pio_pindirs, 0);

    /* ---- DMA: FIFO -> capture buffer (writes), packet memory -> FIFO ---- */
    s_dma_rx = dma_claim_unused_channel(true);
    s_dma_tx = dma_claim_unused_channel(true);

    dma_channel_config d = dma_channel_get_default_config((uint)s_dma_rx);
    channel_config_set_transfer_data_size(&d, DMA_SIZE_8); /* low byte of RXF */
    channel_config_set_read_increment(&d, false);
    channel_config_set_write_increment(&d, true);
    channel_config_set_dreq(&d, pio_get_dreq(EXI_PIO, SM_RX, false));
    r_dma_rx_ctrl = channel_config_get_ctrl_value(&d);

    d = dma_channel_get_default_config((uint)s_dma_tx);
    channel_config_set_transfer_data_size(&d, DMA_SIZE_8); /* replicated to bits 31..24 */
    channel_config_set_read_increment(&d, true);
    channel_config_set_write_increment(&d, false);
    channel_config_set_dreq(&d, pio_get_dreq(EXI_PIO, SM_TX, true));
    r_dma_tx_ctrl = channel_config_get_ctrl_value(&d);
}

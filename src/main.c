// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * GameCube Broadband Adapter gateway for the Raspberry Pi Pico 2: the console
 * goes onto the network through a USB network adapter on the PC.
 *
 * Core 0: USB (network adapter and serial console), the console -> PC frame
 *         pump and the console commands, in one polling loop.
 * Core 1: nothing but the EXI bus loop, from RAM, with interrupts off.
 */
#include <stddef.h>
#include <stdio.h>
#include <string.h>

#include "bba.h"
#include "config.h"
#include "exi_phy.h"
#include "hardware/clocks.h"
#include "hardware/gpio.h"
#include "hardware/vreg.h"
#include "hardware/watchdog.h"
#include "net_usb.h"
#include "pico/bootrom.h"
#include "pico/multicore.h"
#include "pico/stdio_usb.h"
#include "pico/stdlib.h"
#include "tusb.h"

/* In plain SRAM: the TX DMA serves packet reads straight out of it. */
static bba_t g_bba __attribute__((aligned(4)));

static void __attribute__((noreturn, unused)) reboot(void)
{
    exi_phy_pause(true); /* release the bus pins first */
    watchdog_reboot(0, 0, 0);
    for (;;) {
        tight_loop_contents();
    }
}

/* ---- LED ---------------------------------------------------------------------
 * On while the PC has the network adapter up, off for a moment on every frame
 * either way. Boards without a plain GPIO LED (the W boards) have no
 * PICO_DEFAULT_LED_PIN, and the LED stays off. */

#if ENABLE_LED && defined(PICO_DEFAULT_LED_PIN)
static void led_init(void)
{
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
}

static void led_poll(void)
{
    static uint32_t frames;
    static absolute_time_t dark_until;
    const net_stats_t *n = net_usb_stats();
    uint32_t now = n->to_host + n->from_host;
    if (now != frames) {
        frames = now;
        dark_until = make_timeout_time_ms(30);
    }
    gpio_put(PICO_DEFAULT_LED_PIN, net_usb_link_up() && time_reached(dark_until));
}
#else
static void led_init(void)
{
}
static void led_poll(void)
{
}
#endif

/* ---- console ---------------------------------------------------------------- */

#if ENABLE_CONSOLE

static unsigned ns(uint32_t cycles)
{
    return (unsigned)((uint64_t)cycles * 1000u / exi_phy_cycles_per_us());
}

static void print_mac(const char *label, const uint8_t m[6])
{
    printf("%-14s%02x:%02x:%02x:%02x:%02x:%02x\n", label, m[0], m[1], m[2], m[3], m[4], m[5]);
}

static void print_status(void)
{
    uint8_t mac[6];
    const bba_stats_t *b = &g_bba.stats;
    const net_stats_t *n = net_usb_stats();
    net_usb_console_mac(mac);
    print_mac("Console MAC", mac);
    net_usb_host_mac(mac);
    print_mac("PC adapter", mac);
    printf("USB network   %s, set up %u times\n", net_usb_state(), (unsigned)n->link_ups);
    printf("CPU clock     %u MHz\n", (unsigned)exi_phy_cycles_per_us());
    printf("Adapter       receiver %s, interrupt line %s\n",
           (g_bba.mem[BBA_NCRA] & BBA_NCRA_SR) ? "on" : "off (console has not started it)",
           bba_irq_asserted(&g_bba) ? "asserted" : "idle");
    printf("To console    %u delivered, %u filtered, %u ring full, %u ring invalid (of %u from PC)\n",
           (unsigned)b->rx_frames, (unsigned)b->rx_filtered, (unsigned)b->rx_ring_full,
           (unsigned)b->rx_ring_bad, (unsigned)n->from_host);
    printf("              %u had to wait for room in the ring\n", (unsigned)n->from_host_held);
    printf("From console  %u to PC, %u dropped by adapter, %u dropped on USB\n",
           (unsigned)n->to_host, (unsigned)b->tx_dropped, (unsigned)n->to_host_drop);
    printf("              console had to wait %u times for USB\n", (unsigned)b->tx_waits);
}

#if ENABLE_BUS_STATS
static void print_bus(void)
{
    const exi_stats_t *s = exi_phy_stats();
    printf("Frames        %u (%u reads, %u writes, %u short)\n",
           (unsigned)(s->frames + s->unlogged),
           (unsigned)s->reads, (unsigned)s->writes, (unsigned)s->short_frames);
    printf("Not logged    %u (too many at once; late reads are counted all the same)\n",
           (unsigned)s->unlogged);
    printf("Late reads    %u   <- must be 0, otherwise the console got garbage\n",
           (unsigned)s->late_reads);
    printf("Merged frames %u   <- must be 0, two accesses were taken for one\n",
           (unsigned)s->merged);
    printf("Early reads   %u   (reply queued while the header was still coming in)\n",
           (unsigned)s->early_reads);
    printf("Errors        write timeout %u, write overrun %u, tx no buffer %u, tx queue full %u\n",
           (unsigned)s->rx_timeouts, (unsigned)s->rx_overruns, (unsigned)s->tx_nobuf,
           (unsigned)s->tx_queue_full);
    if (s->reads) {
        printf("Reply set-up  min %u ns, avg %u ns, max %u ns\n", ns(s->arm_min),
               ns((uint32_t)(s->arm_sum / s->reads)), ns(s->arm_max));
        printf("Lead          at worst %d header clocks to spare (negative = late)\n",
               (int)s->lead_min);
    }
    if (s->gap_min != UINT32_MAX) {
        printf("Console gap   min %u ns, max %u ns (header end -> first data clock)\n",
               ns(s->gap_min), ns(s->gap_max));
        printf("Gap histogram ");
        for (int i = 0; i < EXI_GAP_BUCKETS; i++) {
            if (exi_gap_bucket_ns[i]) {
                printf("<=%u:%u  ", (unsigned)exi_gap_bucket_ns[i], (unsigned)s->gap_hist[i]);
            } else {
                printf("more:%u\n", (unsigned)s->gap_hist[i]);
            }
        }
    }
}

/* The registers that decide what the adapter does. */
static void print_regs(void)
{
    const uint8_t *m = g_bba.mem;
    printf("NCRA %02x  NCRB %02x  IMR %02x  IR %02x  NWAYC %02x  NWAYS %02x  MISC %02x\n",
           m[BBA_NCRA], m[BBA_NCRB], m[BBA_IMR], m[BBA_IR], m[BBA_NWAYC], m[BBA_NWAYS],
           m[BBA_MISC]);
    printf("BP %02x%02x  RHBP %02x%02x  RWP %02x%02x  RRP %02x%02x\n", m[BBA_BP + 1], m[BBA_BP],
           m[BBA_RHBP + 1], m[BBA_RHBP], m[BBA_RWP + 1], m[BBA_RWP], m[BBA_RRP + 1], m[BBA_RRP]);
    printf("PAR %02x:%02x:%02x:%02x:%02x:%02x  MAR %02x %02x %02x %02x %02x %02x %02x %02x\n",
           m[BBA_PAR0], m[BBA_PAR0 + 1], m[BBA_PAR0 + 2], m[BBA_PAR0 + 3], m[BBA_PAR0 + 4],
           m[BBA_PAR0 + 5], m[BBA_MAR0], m[BBA_MAR0 + 1], m[BBA_MAR0 + 2], m[BBA_MAR0 + 3],
           m[BBA_MAR0 + 4], m[BBA_MAR0 + 5], m[BBA_MAR0 + 6], m[BBA_MAR0 + 7]);
    printf("EXI interrupt mask %02x  status %02x\n", g_bba.exi[BBA_CMD_IRQ_MASK][0],
           g_bba.exi[BBA_CMD_IRQ_STAT][0]);
}

static void print_log(exi_log_t which)
{
    static exi_log_entry_t log[EXI_LOG_LEN];
    static const char *const name[] = {"frames", "set-up writes", "late reads and the frames before"};
    int n = exi_phy_log_read(log, EXI_LOG_LEN, which);
    printf("Last %d %s (oldest first), now %u ms:\n", n, name[which],
           (unsigned)to_ms_since_boot(get_absolute_time()));
    for (int i = 0; i < n; i++) {
        const exi_log_entry_t *e = &log[i];
        if (e->flags & EXI_LOG_SHORT) {
            printf("  ??  %02x %02x %02x %02x  (short frame)\n", e->hdr[0], e->hdr[1], e->hdr[2],
                   e->hdr[3]);
            continue;
        }
        bool mx = e->flags & EXI_LOG_MX;
        unsigned addr = mx ? bba_hdr_mx_addr(e->hdr) : (e->hdr[0] & 0x3fu);
        printf("  %8u ms %6ux", (unsigned)e->time_ms, (unsigned)e->count);
        printf("  %s %s %03x = %02x", (e->flags & EXI_LOG_WRITE) ? "WR" : "RD", mx ? "mac" : "exi", addr,
               e->val);
        if (e->flags & EXI_LOG_WRITE) {
            printf("  %u data bytes", e->len > (mx ? 4u : 2u) ? (unsigned)(e->len - (mx ? 4 : 2)) : 0u);
        } else {
            printf("  reply queued in %u ns, %d clocks early%s%s", ns(e->arm_cycles), (int)e->lead,
                   (e->flags & EXI_LOG_DMA) ? " (dma)" : "",
                   (e->flags & EXI_LOG_LATE) ? "  ** LATE **" : "");
        }
        if (e->gap_cycles) {
            printf("  gap %u ns", ns(e->gap_cycles));
        }
        printf("\n");
    }
}
#endif /* ENABLE_BUS_STATS */

static const char *ncm_request_name(uint8_t req)
{
    switch (req) {
    case 0x00: return "GET_STATUS";
    case 0x01: return "CLEAR_FEATURE";
    case 0x0a: return "GET_INTERFACE";
    case 0x0b: return "SET_INTERFACE";
    case 0x40: return "SET_ETHERNET_MULTICAST_FILTERS";
    case 0x41: return "SET_ETHERNET_PM_PATTERN_FILTER";
    case 0x42: return "GET_ETHERNET_PM_PATTERN_FILTER";
    case 0x43: return "SET_ETHERNET_PACKET_FILTER";
    case 0x44: return "GET_ETHERNET_STATISTIC";
    case 0x80: return "GET_NTB_PARAMETERS";
    case 0x81: return "GET_NET_ADDRESS";
    case 0x82: return "SET_NET_ADDRESS";
    case 0x83: return "GET_NTB_FORMAT";
    case 0x84: return "SET_NTB_FORMAT";
    case 0x85: return "GET_NTB_INPUT_SIZE";
    case 0x86: return "SET_NTB_INPUT_SIZE";
    case 0x87: return "GET_MAX_DATAGRAM_SIZE";
    case 0x88: return "SET_MAX_DATAGRAM_SIZE";
    case 0x89: return "GET_CRC_MODE";
    case 0x8a: return "SET_CRC_MODE";
    default: return "?";
    }
}

static void print_usb_log(void)
{
    static usb_log_entry_t log[64];
    int n = net_usb_log_read(log, 64);
    printf("USB events (oldest first, %d): state %s, %s speed\n", n, net_usb_state(),
           tud_speed_get() == TUSB_SPEED_HIGH ? "high" : "full");
    for (int i = 0; i < n; i++) {
        const usb_log_entry_t *e = &log[i];
        printf("  %7u ms  ", (unsigned)e->ms);
        switch (e->kind) {
        case USB_LOG_CTRL: {
            bool cls = (e->req_type & 0x60) == 0x20;
            printf("%s %02x %-30s val %04x idx %04x len %-4u %s%s%s\n",
                   (e->req_type & 0x80) ? "IN " : "OUT", e->req_type,
                   cls || e->request <= 0x0b ? ncm_request_name(e->request) : "?",
                   e->value, e->index, e->length, (e->flags & USB_LOG_OK) ? "ok" : "STALLED",
                   (e->flags & USB_LOG_LATE) ? " (after set-up)" : "",
                   (e->flags & USB_LOG_OURS) ? "  [answered by net_usb.c]" : "");
            break;
        }
        case USB_LOG_STRING:
            printf("string descriptor %u read\n", e->value);
            break;
        case USB_LOG_MOUNT:
            printf("set up by the PC (mounted)\n");
            break;
        case USB_LOG_UMOUNT:
            printf("unmounted\n");
            break;
        case USB_LOG_SUSPEND:
            printf("suspended\n");
            break;
        default:
            printf("resumed\n");
            break;
        }
    }
}

static char *trim(char *s)
{
    while (*s == ' ' || *s == '\t') {
        s++;
    }
    char *e = s + strlen(s);
    while (e > s && (e[-1] == ' ' || e[-1] == '\t')) {
        *--e = '\0';
    }
    return s;
}

static void handle_line(char *line)
{
    line = trim(line);
    if (!*line) {
        return;
    }
    if (!strcmp(line, "help") || !strcmp(line, "?")) {
        printf("status    USB network and adapter state\n");
#if ENABLE_BUS_STATS
        printf("bus       EXI bus counters and timing margins\n");
        printf("log       the last EXI frames, decoded\n");
        printf("setup     the last writes that set the adapter up\n");
        printf("late      the last late reads, each after the frame before it\n");
        printf("regs      the adapter's main registers\n");
        printf("clear     reset the bus counters\n");
#endif
        printf("usb       what the PC asked of the USB network adapter\n");
        printf("usb clear empty that log\n");
        printf("reboot\n");
        printf("bootsel   restart into the USB drive for flashing\n");
    } else if (!strcmp(line, "status")) {
        print_status();
#if ENABLE_BUS_STATS
    } else if (!strcmp(line, "bus")) {
        print_bus();
    } else if (!strcmp(line, "log")) {
        print_log(EXI_LOG_ALL);
    } else if (!strcmp(line, "setup")) {
        print_log(EXI_LOG_SETUP);
    } else if (!strcmp(line, "late")) {
        print_log(EXI_LOG_LATE_READS);
    } else if (!strcmp(line, "regs")) {
        print_regs();
    } else if (!strcmp(line, "clear")) {
        exi_phy_stats_reset();
#else
    } else if (!strcmp(line, "bus") || !strcmp(line, "log") || !strcmp(line, "setup") ||
               !strcmp(line, "late") || !strcmp(line, "regs") || !strcmp(line, "clear")) {
        printf("Not in this build (ENABLE_BUS_STATS is 0 in include/config.h).\n");
#endif
    } else if (!strcmp(line, "usb")) {
        print_usb_log();
    } else if (!strcmp(line, "usb clear")) {
        net_usb_log_clear();
    } else if (!strcmp(line, "reboot")) {
        reboot();
    } else if (!strcmp(line, "bootsel")) {
        exi_phy_pause(true);
        rom_reset_usb_boot(0, 0);
    } else {
        printf("Unknown command. Type help.\n");
    }
}

static void console_poll(void)
{
    static char line[128];
    static size_t n;
    int c;
    while ((c = getchar_timeout_us(0)) >= 0) {
        if (c == '\n' || c == '\r') {
            line[n] = '\0';
            if (n) {
                printf("\n");
            }
            handle_line(line);
            n = 0;
        } else if (n < sizeof(line) - 1) {
            line[n++] = (char)c;
            putchar(c); /* local echo */
        }
    }
}

#endif /* ENABLE_CONSOLE */

/* ---- start-up --------------------------------------------------------------- */

static void core1_main(void)
{
    exi_phy_run(); /* never returns */
}

int main(void)
{
    /* Overclock first: everything below derives its timing from clk_sys.
     * USB runs from its own 48 MHz PLL and is not affected. */
    vreg_set_voltage(EXI_VREG_VOLTAGE);
    busy_wait_us(1000);
    set_sys_clock_khz(EXI_SYS_CLOCK_KHZ, true);

    exi_phy_init(&g_bba);

    uint8_t mac[6];
    net_usb_console_mac(mac);
    bba_init(&g_bba, mac, exi_phy_tx_hook, NULL);
    g_bba.rx_hold_us = NET_RX_REUSE_US;

    /* TinyUSB first: the USB console runs on top of it. */
    net_usb_init(&g_bba);
#if ENABLE_CONSOLE
    stdio_init_all();
#endif
    led_init();

    multicore_launch_core1(core1_main); /* the console port answers from here on */

#if ENABLE_CONSOLE
    /* Give a terminal a moment to attach before the banner. */
    absolute_time_t banner = make_timeout_time_ms(1500);
    bool shown = false;
#endif
    for (;;) {
        net_usb_poll();
        if (ENABLE_BUS_STATS) {
            exi_phy_stats_poll();
        }
        led_poll();
#if ENABLE_CONSOLE
        if (!shown && (stdio_usb_connected() || time_reached(banner))) {
            shown = true;
            printf("\nGameCube Broadband Adapter gateway (%s, USB network)\n", GCBBA_BOARD);
            print_status();
            printf("Type help for commands.\n");
        }
        console_poll();
#endif
    }
}

// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * Network side of the gateway: a USB network adapter (CDC-NCM) on the PC,
 * bridged at layer 2 to the BBA model.
 *
 * Every Ethernet frame the console sends comes out of the PC's "GameCube BBA
 * network" adapter unchanged, and every frame the PC sends into it is offered
 * to the console (the BBA model's own address filter decides). No IP stack
 * runs on the Pico. What the PC does with the adapter decides what the
 * console sees: Internet Connection Sharing gives it DHCP and NAT, a network
 * bridge puts it on the LAN, and Wireshark on the adapter records it all.
 *
 * Two addresses are involved, both made from the board's unique ID and both
 * "locally administered" (02:... and 06:...), so they never clash with a
 * real vendor's:
 *   console MAC : the GameCube's own address, what the BBA reports
 *   host MAC    : the PC's end of the USB link (the adapter Windows shows)
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "bba.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    volatile uint32_t to_host;      /* frames console -> PC */
    volatile uint32_t to_host_drop; /* dropped: no USB link, or the PC stopped taking them */
    volatile uint32_t from_host;    /* frames PC -> console (before the adapter's filter) */
    volatile uint32_t from_host_held; /* of these, had to wait for room in the ring */
    volatile uint32_t link_ups;     /* times the PC set the adapter up */
} net_stats_t;

void net_usb_console_mac(uint8_t mac[6]);
void net_usb_host_mac(uint8_t mac[6]);

/* Start the USB device. Call once, on core 0, after bba_init() and BEFORE
 * stdio_init_all(): the USB console expects TinyUSB to be running. */
void net_usb_init(bba_t *bba);

/* Run the USB stack, move frames from the console to the PC, follow the link
 * state. Call continuously from the core 0 main loop; this is the one and
 * only "NET context" of bba.h. */
void net_usb_poll(void);

bool net_usb_link_up(void);
const char *net_usb_state(void);
const net_stats_t *net_usb_stats(void);

/* ---- USB event log ("usb" console command) ----------------------------------
 * What the PC asked of the network adapter: every request to its two
 * interfaces, string descriptor reads, and mount/suspend events. Meant for
 * finding out why a host driver refuses to start the adapter. */

#define USB_ITF_NCM 2 /* control interface of the network adapter (data: +1) */

enum {
    USB_LOG_CTRL,    /* control request to the NCM interfaces */
    USB_LOG_STRING,  /* string descriptor read (value = index) */
    USB_LOG_MOUNT,
    USB_LOG_UMOUNT,
    USB_LOG_SUSPEND,
    USB_LOG_RESUME,
};

enum {
    USB_LOG_OK   = 0x01, /* request accepted (else stalled) */
    USB_LOG_OURS = 0x02, /* answered by net_usb.c, not by TinyUSB's driver */
    USB_LOG_LATE = 0x04, /* refused in the data or status stage, after the set-up */
};

typedef struct {
    uint32_t ms;       /* since start-up */
    uint8_t  kind;     /* USB_LOG_* */
    uint8_t  flags;    /* USB_LOG_OK | USB_LOG_OURS */
    uint8_t  req_type; /* bmRequestType */
    uint8_t  request;  /* bRequest */
    uint16_t value, index, length;
} usb_log_entry_t;

/* Copy the most recent entries (oldest first). Returns the count. */
int net_usb_log_read(usb_log_entry_t *out, int max);
void net_usb_log_clear(void);
void net_usb_log_string(uint8_t index);

#ifdef __cplusplus
}
#endif

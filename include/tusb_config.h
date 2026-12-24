// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * TinyUSB configuration: one serial port (CDC-ACM, the console) and one USB
 * network adapter (CDC-NCM) on the Pico's USB port.
 *
 * Because the application links tinyusb_device itself, pico_stdio_usb does
 * not bring its own configuration or descriptors (see src/usb_descriptors.c)
 * and does not run tud_task() in the background: net_usb_poll() does, in the
 * core 0 main loop. printf() still goes to the serial port (CDC instance 0).
 */
#pragma once

#define CFG_TUSB_RHPORT0_MODE  OPT_MODE_DEVICE
#define CFG_TUD_ENDPOINT0_SIZE 64

/* ---- console ---- */
#define CFG_TUD_CDC            1
#define CFG_TUD_CDC_RX_BUFSIZE 256
#define CFG_TUD_CDC_TX_BUFSIZE 1024 /* "log" prints a lot in one go */
#define CFG_TUD_CDC_EP_BUFSIZE 64

/* ---- network adapter ----
 * Frames up to 1514 bytes (Ethernet without FCS, as the BBA model uses).
 * Buffer counts as recommended for full-speed RP2040/RP2350 in TinyUSB's
 * ncm.h: 2 receive, 3 transmit. That is 5 x 3200 bytes of RAM. */
#define CFG_TUD_NCM            1
#define CFG_TUD_NET_MTU        1514
#define CFG_TUD_NCM_OUT_NTB_N  2
#define CFG_TUD_NCM_IN_NTB_N   3

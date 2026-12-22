// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * Board wiring and tunables. Everything a user normally changes is here.
 * Every value can also be overridden from the CMake command line, for example
 *   cmake -B build -DGCBBA_DEFINES="ENABLE_LED=0"
 */
#pragma once

/* ---- Features --------------------------------------------------------------
 * 1 = on, 0 = compiled out.
 */

/* Set by the CMake option of the same name, which is ON by default: turns the
 * console off, and with it the bus statistics. -DGCBBA_RELEASE=OFF for both. */
#ifndef GCBBA_RELEASE
#define GCBBA_RELEASE 0
#endif

/* Serial console on the USB port, next to the network adapter: commands and
 * boot messages (core 0). The network adapter works without it. The PC sees the
 * serial port either way, silent without the console: if it came and went, the
 * interface numbers would change, and Windows would take the network adapter for
 * a new one and forget its settings. */
#ifndef ENABLE_CONSOLE
#if GCBBA_RELEASE
#define ENABLE_CONSOLE 0
#else
#define ENABLE_CONSOLE 1
#endif
#endif

/* Timing measurement and frame log behind the "bus" and "log" commands. Runs
 * on the bus core, after the reply is already armed, so it never delays a
 * reply; it only adds a little work between frames. Off by default without
 * the console, because nothing could display it. */
#ifndef ENABLE_BUS_STATS
#define ENABLE_BUS_STATS ENABLE_CONSOLE
#endif

/* ---- GameCube Serial Port 1 (EXI channel 0, device 2) -------------------
 *
 *  SP1 pin  signal   direction         Pico GPIO           Pico pin
 *  -------  -------  ----------------  ------------------  --------
 *    10     CS       console -> Pico   EXI_PIN_CS   GP4     6
 *     4     CLK      console -> Pico   EXI_PIN_CLK  GP3     5
 *     6     DO       console -> Pico   EXI_PIN_MOSI GP2     4
 *     9     DI       Pico -> console   EXI_PIN_MISO GP5     7  (33..100 ohm)
 *     3     INT      Pico -> console   EXI_PIN_INT  GP7     10 (open drain)
 *     1     EXTIN    tie to GND at the connector
 *  2,11,12  GND      common ground                         3, 8
 *
 * Any GPIO 0..22 or 26..28 works, with one rule: EXI_PIN_CLK must be an ODD
 * number. A PWM slice counts the clock edges for the "late read" check, and
 * only odd GPIOs are PWM "B" inputs. GP23..25 and GP29 are used on the board
 * itself (power supply, USB sense, LED, VSYS) and are not on the header.
 *
 * The bus is 3.3 V, so it connects directly. Keep the wires short (a few
 * centimetres): the clock runs at up to 27 MHz.
 */
#ifndef EXI_PIN_MOSI
#define EXI_PIN_MOSI 2
#endif
#ifndef EXI_PIN_CLK
#define EXI_PIN_CLK 3
#endif
#ifndef EXI_PIN_CS
#define EXI_PIN_CS 4
#endif
#ifndef EXI_PIN_MISO
#define EXI_PIN_MISO 5
#endif
#ifndef EXI_PIN_INT
#define EXI_PIN_INT 7
#endif

/* ---- Speed ----------------------------------------------------------------
 *
 * System clock in kHz. The PIO programs need a few cycles per bus clock: at
 * 27 MHz one bit lasts 37 ns, and the reply bit changes about 4 PIO cycles
 * after the console's clock edge. 250 MHz leaves about 15 ns of margin, 200 MHz
 * about 10 ns. Both chips are rated lower (RP2350 150 MHz, RP2040 200 MHz):
 * this is an overclock, which almost every chip does at 1.20 V. If a board is
 * unstable, try 200000 with VREG_VOLTAGE_1_10.
 */
#ifndef EXI_SYS_CLOCK_KHZ
#define EXI_SYS_CLOCK_KHZ 250000
#endif
#ifndef EXI_VREG_VOLTAGE
#define EXI_VREG_VOLTAGE VREG_VOLTAGE_1_20
#endif

/* 1 = skip the 2-cycle input synchroniser on CLK, DO and CS. Replies appear
 * about 8 ns earlier, at the risk of a metastable sample on a slow edge. Only
 * try it if "bus" shows corrupted data at the default. */
#ifndef EXI_PIO_SYNC_BYPASS
#define EXI_PIO_SYNC_BYPASS 0
#endif

/* ---- EXI PHY tunables ---------------------------------------------------- */

/* Capture buffers shared between the bus core and the USB side, 1664 bytes
 * each. One is always in use for the bus; the others hold frames the console
 * sent until USB takes them. libogc2 sends up to 8 full frames in one go,
 * faster than USB carries them; with no buffer left, the console is told that
 * its last frame is still being sent, and waits. At most 31 (SPSC_LEN in
 * src/exi_phy.c). */
#ifndef EXI_NUM_BUFFERS
#define EXI_NUM_BUFFERS 16
#endif

/* ---- USB ------------------------------------------------------------------
 *
 * The Pico shows up on the PC as two devices on one cable: a serial port
 * (the console) and a USB network adapter (CDC-NCM). Everything the
 * GameCube sends comes out of that network adapter, and everything sent into
 * it reaches the GameCube.
 *
 * 1209:0001 is the pid.codes test ID, meant for private testing only. Change
 * it to an ID of your own before you hand out devices.
 */
#ifndef USB_VID
#define USB_VID 0x1209
#endif
#ifndef USB_PID
#define USB_PID 0x0001
#endif
#ifndef USB_MANUFACTURER
#define USB_MANUFACTURER "GC Broadband Gateway"
#endif
#ifndef USB_PRODUCT
#define USB_PRODUCT "GameCube LAN over USB"
#endif

/* If the PC stops taking frames (for example the network adapter is
 * disabled in Windows) for this long, frames from the console are dropped
 * instead of piling up, until it takes them again. */
#ifndef NET_TX_STALL_MS
#define NET_TX_STALL_MS 200
#endif

/* A frame from the PC that finds the console's receive ring full waits in the
 * USB buffers. If the console frees no room for this long, frames are dropped
 * until it does. 0 = never wait, drop at once like a real adapter. */
#ifndef NET_RX_STALL_MS
#define NET_RX_STALL_MS 100
#endif

/* Receive memory the console has just given back is left alone for this long
 * (microseconds): Swiss's in-game driver gives a packet back before it has read
 * it, and reading 1.5 KB takes about 500 us. 0 = reuse it at once. */
#ifndef NET_RX_REUSE_US
#define NET_RX_REUSE_US 1000
#endif

/* The on-board LED (GP25 on the Pico 2): on while the PC has the network
 * adapter set up, flickers on every frame. 0 = leave the LED alone. */
#ifndef ENABLE_LED
#define ENABLE_LED 1
#endif

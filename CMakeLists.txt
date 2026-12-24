# == DO NOT EDIT THE FOLLOWING LINES for the Raspberry Pi Pico VS Code Extension to work ==
if(WIN32)
    set(USERHOME $ENV{USERPROFILE})
else()
    set(USERHOME $ENV{HOME})
endif()
set(sdkVersion 2.3.1)
set(toolchainVersion 15_2_Rel1)
set(picotoolVersion 2.3.1)
set(picoVscode ${USERHOME}/.pico-sdk/cmake/pico-vscode.cmake)
if (EXISTS ${picoVscode})
    include(${picoVscode})
endif()
# ====================================================================================
# SPDX-License-Identifier: GPL-3.0-or-later
# SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
#
# GameCube Broadband Adapter gateway for the Raspberry Pi Pico 2: the console
# reaches the network through a USB network adapter (CDC-NCM) on the PC.
#
#   cmake -B build -G Ninja
#   cmake --build build                           -> build/gcbba.uf2
#
# Build options from include/config.h can be overridden as a list, e.g.
#   -DGCBBA_DEFINES="ENABLE_LED=0;EXI_SYS_CLOCK_KHZ=200000"
#
# This is a release build. With the serial console and the bus statistics:
#   cmake -B build-diag -G Ninja -DGCBBA_RELEASE=OFF
#
# Needs the Pico SDK 2.x (PICO_SDK_PATH, or the VS Code "Raspberry Pi Pico"
# extension, which installs everything).

cmake_minimum_required(VERSION 3.13)

set(PICO_BOARD pico2 CACHE STRING "Board type")

include(pico_sdk_import.cmake)

option(GCBBA_RELEASE "Leave out the serial console and the bus statistics" ON)

project(gcbba C CXX ASM)
set(CMAKE_C_STANDARD 11)

if (PICO_SDK_VERSION_MAJOR LESS 2)
    message(FATAL_ERROR "Pico SDK 2.0 or later is required")
endif ()

pico_sdk_init()

add_executable(gcbba
    src/main.c
    src/exi_phy.c
    src/net_usb.c
    src/usb_descriptors.c
    lib/bba/bba.c
)

# include/ first: its tusb_config.h must win over pico_stdio_usb's own.
target_include_directories(gcbba PRIVATE include lib/bba src)
target_compile_options(gcbba PRIVATE -Wall -Wextra -Wno-unused-parameter)
target_compile_definitions(gcbba PRIVATE
    GCBBA_BOARD="${PICO_BOARD}"
    # Sets the defaults in include/config.h; GCBBA_DEFINES still wins.
    GCBBA_RELEASE=$<BOOL:${GCBBA_RELEASE}>
    # Do not hold up start-up waiting for a USB terminal.
    PICO_STDIO_USB_CONNECT_WAIT_TIMEOUT_MS=0
    # picotool / "Run Project" can restart the Pico into BOOTSEL: the SDK's
    # reset interface (interface 4, see src/usb_descriptors.c) with a
    # Microsoft OS 2.0 descriptor, and the 1200-baud trick on the serial port.
    PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE=1
    PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR=1
    PICO_USB_RESET_MS_OS_20_DESCRIPTOR_ITF=4
    PICO_ENABLE_USB_RESET_VIA_BAUD_RATE=1
    ${GCBBA_DEFINES}
)

target_link_libraries(gcbba
    pico_stdlib
    pico_multicore
    pico_unique_id
    # Linked directly (not only through stdio): the application provides the
    # descriptors (src/usb_descriptors.c) and runs tud_task() itself.
    tinyusb_device
    pico_usb_reset
    hardware_pio
    hardware_dma
    hardware_pwm
    hardware_vreg
)

# src/net_usb.c answers the NCM class requests that the SDK's TinyUSB stalls,
# in front of the driver's own handler.
target_link_options(gcbba PRIVATE "LINKER:--wrap=netd_control_xfer_cb")

pico_enable_stdio_usb(gcbba 1)
pico_enable_stdio_uart(gcbba 0)
pico_add_extra_outputs(gcbba)

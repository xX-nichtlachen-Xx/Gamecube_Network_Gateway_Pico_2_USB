// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
/*
 * USB descriptors: a composite device with
 *   interfaces 0+1  CDC-ACM  serial console ("printf", commands)
 *   interfaces 2+3  CDC-NCM  network adapter, bridged to the GameCube
 *   interface  4    the Pico SDK's reset interface, so that picotool (and
 *                   "Run Project" in VS Code) can restart the Pico into
 *                   BOOTSEL without the button
 *
 * Windows 11 (and Windows 10 from version 2004), Linux and macOS have class
 * drivers for the first two. For the reset interface the SDK supplies a
 * Microsoft OS 2.0 descriptor (pico_usb_reset), so Windows binds WinUSB to it
 * by itself; that descriptor needs bcdUSB 2.1.
 */
#include <string.h>

#include "config.h"
#include "net_usb.h"
#include "pico/unique_id.h"
#include "pico/usb_reset.h"
#include "tusb.h"

enum {
    ITF_CDC = 0,
    ITF_CDC_DATA,
    ITF_NCM,
    ITF_NCM_DATA,
#if PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE
    ITF_RESET,
#endif
    ITF_COUNT
};
_Static_assert(ITF_NCM == USB_ITF_NCM, "USB_ITF_NCM (net_usb.h) must be the NCM control interface");

enum {
    STR_LANG = 0,
    STR_MANUFACTURER,
    STR_PRODUCT,
    STR_SERIAL,
    STR_CDC,
    STR_NCM,
    STR_MAC,
    STR_RESET,
};

#if PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE && PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR
_Static_assert(PICO_USB_RESET_MS_OS_20_DESCRIPTOR_ITF == ITF_RESET,
               "PICO_USB_RESET_MS_OS_20_DESCRIPTOR_ITF (CMakeLists.txt) must be the reset interface number");
#endif

#define EP_CDC_NOTIF 0x81
#define EP_CDC_OUT   0x02
#define EP_CDC_IN    0x82
#define EP_NCM_NOTIF 0x83
#define EP_NCM_OUT   0x04
#define EP_NCM_IN    0x84

static const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
#if PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE && PICO_USB_RESET_SUPPORT_MS_OS_20_DESCRIPTOR
    .bcdUSB = 0x0210,
#else
    .bcdUSB = 0x0200,
#endif
    /* Interface association descriptors: one device, two functions. */
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = 0x0100,
    .iManufacturer = STR_MANUFACTURER,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

#if PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE
#define RESET_LEN TUD_RPI_RESET_DESC_LEN
#else
#define RESET_LEN 0
#endif
#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_DESC_LEN + TUD_CDC_NCM_DESC_LEN + RESET_LEN)

static const uint8_t s_config[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, CONFIG_LEN, 0, 100),
    TUD_CDC_DESCRIPTOR(ITF_CDC, STR_CDC, EP_CDC_NOTIF, 8, EP_CDC_OUT, EP_CDC_IN,
                       CFG_TUD_CDC_EP_BUFSIZE),
    TUD_CDC_NCM_DESCRIPTOR(ITF_NCM, STR_NCM, STR_MAC, EP_NCM_NOTIF, 64, EP_NCM_OUT, EP_NCM_IN,
                           CFG_TUD_NET_ENDPOINT_SIZE, CFG_TUD_NET_MTU),
#if PICO_ENABLE_USB_RESET_VIA_VENDOR_INTERFACE
    TUD_RPI_RESET_DESCRIPTOR(ITF_RESET, STR_RESET),
#endif
};
_Static_assert(sizeof(s_config) == CONFIG_LEN, "configuration descriptor length");

const uint8_t *tud_descriptor_device_cb(void)
{
    return (const uint8_t *)&s_device;
}

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return s_config;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static uint16_t desc[1 + 32];
    char tmp[2 * PICO_UNIQUE_BOARD_ID_SIZE_BYTES + 1];
    const char *s;

    net_usb_log_string(index);

    switch (index) {
    case STR_LANG:
        desc[1] = 0x0409; /* English (US) */
        desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | 4);
        return desc;
    case STR_MANUFACTURER:
        s = USB_MANUFACTURER;
        break;
    case STR_PRODUCT:
        s = USB_PRODUCT;
        break;
    case STR_SERIAL:
        pico_get_unique_board_id_string(tmp, sizeof(tmp));
        s = tmp;
        break;
    case STR_CDC:
        s = "GameCube BBA console";
        break;
    case STR_NCM:
        s = "GameCube BBA network";
        break;
    case STR_RESET:
        s = "Reset";
        break;
    case STR_MAC: {
        /* The address of the PC's end of the link, as 12 hex digits. Not the
         * console's address: that one sits behind the link. */
        static const char hex[] = "0123456789ABCDEF";
        uint8_t mac[6];
        net_usb_host_mac(mac);
        for (int i = 0; i < 6; i++) {
            tmp[2 * i] = hex[mac[i] >> 4];
            tmp[2 * i + 1] = hex[mac[i] & 15];
        }
        tmp[12] = '\0';
        s = tmp;
        break;
    }
    default:
        return NULL;
    }

    size_t n = strlen(s);
    if (n > 32) {
        n = 32;
    }
    for (size_t i = 0; i < n; i++) {
        desc[1 + i] = (uint8_t)s[i];
    }
    desc[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return desc;
}

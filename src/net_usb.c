// SPDX-License-Identifier: GPL-3.0-or-later
// SPDX-FileCopyrightText: Copyright (C) 2026 The GameCube Broadband Gateway authors
#include "net_usb.h"

#include <string.h>

#include "config.h"
#include "exi_phy.h"
#include "pico/time.h"
#include "pico/unique_id.h"
#include "tusb.h"
#include "class/net/ncm.h" /* after tusb.h: request codes, NTB sizes */

/* Declared by TinyUSB's net_device.h. The NCM driver itself does not use it;
 * usb_descriptors.c reports the same address as the adapter's MAC string. */
uint8_t tud_network_mac_address[6];

static bba_t *s_bba;
static net_stats_t s_stats;
static bool s_link;
static bool s_renew; /* the driver handed us a frame and waits to be asked for the next */

static bool s_rx_waiting; /* a frame for the console waits since s_rx_wait_since */
static absolute_time_t s_rx_wait_since;
static bool s_rx_stalled; /* ...for NET_RX_STALL_MS: frames are dropped */

/* The frame taken from the bus core that waits for room in the USB buffers. */
static bool s_pend;
static const uint8_t *s_pend_data;
static size_t s_pend_len;
static uint32_t s_pend_token;

static bool s_waiting; /* the PC has not taken frames since s_wait_since */
static absolute_time_t s_wait_since;
static bool s_stalled; /* ...for NET_TX_STALL_MS: frames are dropped */

/* ---- addresses -------------------------------------------------------------- */

static uint64_t board_hash(void)
{
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    uint64_t h = 0xcbf29ce484222325ull; /* FNV-1a */
    for (int i = 0; i < PICO_UNIQUE_BOARD_ID_SIZE_BYTES; i++) {
        h = (h ^ id.id[i]) * 0x100000001b3ull;
    }
    return h;
}

void net_usb_console_mac(uint8_t mac[6])
{
    uint64_t h = board_hash();
    mac[0] = 0x02; /* locally administered, unicast */
    for (int i = 1; i < 6; i++) {
        mac[i] = (uint8_t)(h >> (8 * (i - 1)));
    }
}

void net_usb_host_mac(uint8_t mac[6])
{
    net_usb_console_mac(mac);
    mac[0] = 0x06; /* also locally administered unicast, but a different address */
}

/* ---- TinyUSB NCM callbacks (run inside tud_task(), so in NET context) ------ */

/* The receive ring holds only two full-size frames, so a burst from the PC
 * easily fills it. True = keep this frame and offer it again: meanwhile the
 * USB buffers fill up and the PC waits instead of losing frames. If the
 * console frees nothing for NET_RX_STALL_MS, frames are dropped until one fits
 * again, so a hung console does not block the adapter. */
static bool rx_hold(const uint8_t *frame, size_t len)
{
    if (NET_RX_STALL_MS == 0 || s_rx_stalled || !bba_net_rx_must_wait(s_bba, frame, len)) {
        s_rx_waiting = false;
        return false;
    }
    if (!s_rx_waiting) {
        s_rx_waiting = true;
        s_rx_wait_since = get_absolute_time();
        s_stats.from_host_held++;
        return true;
    }
    if (absolute_time_diff_us(s_rx_wait_since, get_absolute_time()) <
        (int64_t)NET_RX_STALL_MS * 1000) {
        return true;
    }
    s_rx_waiting = false;
    s_rx_stalled = true;
    return false;
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    /* Either way net_usb_poll() asks for the next frame, or this one again,
     * with tud_network_recv_renew(). */
    s_renew = true;
    if (s_bba) {
        bba_net_time(s_bba, time_us_32()); /* for both calls into the model below */
        if (rx_hold(src, size)) {
            return false; /* the driver keeps it */
        }
        /* Copies the frame into the receive ring, or drops it (filter,
         * receiver off, console hung). */
        if (bba_net_rx(s_bba, src, size)) {
            s_rx_stalled = false;
        }
    }
    s_stats.from_host++;
    return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    memcpy(dst, ref, arg);
    return arg;
}

/* Only the ECM/RNDIS driver calls this; defined so that either driver links. */
void tud_network_init_cb(void)
{
}

/* ---- USB event log ------------------------------------------------------------ */

#define USB_LOG_LEN 64 /* power of two */

static usb_log_entry_t s_log[USB_LOG_LEN];
static uint32_t s_log_head; /* entries written so far */

static void log_add(uint8_t kind, uint8_t flags, const tusb_control_request_t *r)
{
    usb_log_entry_t *e = &s_log[s_log_head % USB_LOG_LEN];
    memset(e, 0, sizeof(*e));
    e->ms = to_ms_since_boot(get_absolute_time());
    e->kind = kind;
    e->flags = flags;
    if (r) {
        e->req_type = r->bmRequestType;
        e->request = r->bRequest;
        e->value = r->wValue;
        e->index = r->wIndex;
        e->length = r->wLength;
    }
    s_log_head++;
}

void net_usb_log_string(uint8_t index)
{
    tusb_control_request_t r = {.wValue = index};
    log_add(USB_LOG_STRING, USB_LOG_OK, &r);
}

int net_usb_log_read(usb_log_entry_t *out, int max)
{
    uint32_t head = s_log_head;
    uint32_t n = head < USB_LOG_LEN ? head : USB_LOG_LEN;
    if (n > (uint32_t)max) {
        n = (uint32_t)max;
    }
    for (uint32_t i = 0; i < n; i++) {
        out[i] = s_log[(head - n + i) % USB_LOG_LEN];
    }
    return (int)n;
}

void net_usb_log_clear(void)
{
    s_log_head = 0;
}

void tud_mount_cb(void)
{
    log_add(USB_LOG_MOUNT, USB_LOG_OK, NULL);
}

void tud_umount_cb(void)
{
    log_add(USB_LOG_UMOUNT, USB_LOG_OK, NULL);
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
    log_add(USB_LOG_SUSPEND, USB_LOG_OK, NULL);
}

void tud_resume_cb(void)
{
    log_add(USB_LOG_RESUME, USB_LOG_OK, NULL);
}

/* ---- NCM requests the SDK's TinyUSB driver gets wrong or does not answer ---
 *
 * GET_NTB_PARAMETERS: the SDK's driver reports wNdbInDivisor and
 * wNdbOutDivisor = 1. Since Windows update KB5124008 (September 2026),
 * Windows' own NCM driver (usbncm.sys) demands at least 4, a power of two,
 * and otherwise refuses to start the adapter: Device Manager code 10,
 * STATUS_DEVICE_HARDWARE_ERROR. TinyUSB fixed this upstream (issue #3913,
 * commit 16bedd9); the SDK 2.3.1 copy predates the fix, so the parameters are
 * answered here instead. Divisor 4 describes what the driver really does:
 * it starts every datagram it sends at a multiple of 4, so the payload behind
 * the 14-byte Ethernet header sits at 2 modulo 4 (wNdbInPayloadRemainder 2,
 * as upstream reports now). Datagrams from the host may sit anywhere; the
 * driver copes with any placement.
 *
 * TinyUSB as shipped with Pico SDK 2.3.1 answers only GET_NTB_PARAMETERS on
 * the NCM control interface and stalls every other class request. Hosts send
 * more than that during start-up, some of them even when the device does not
 * advertise the feature (SET_ETHERNET_PACKET_FILTER in particular; TinyUSB's
 * later versions answer it for that reason), and a stall there can make the
 * host driver give up on the adapter.
 *
 * The linker option --wrap=netd_control_xfer_cb (CMakeLists.txt) routes
 * TinyUSB's calls to the driver's request handler through this function, so
 * the missing requests are answered here without touching the SDK. Anything
 * else goes on to the real handler. Every request is logged for "usb".
 *
 * The answers match what this device can do: NTB16 only, no CRC, NTBs of
 * CFG_TUD_NCM_IN_NTB_MAX_SIZE towards the host, frames up to CFG_TUD_NET_MTU.
 * Filters are accepted and ignored: the BBA model filters for the console.
 */

bool __real_netd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request);

static uint8_t s_ctl_buf[192]; /* data stage of a SET request (up to 32 multicast addresses) */
_Static_assert(sizeof(ntb_parameters_t) == 28, "NCM 1.0 Table 6-3: NTB parameter structure");

static void put_le(uint8_t *p, uint32_t v, int n)
{
    for (int i = 0; i < n; i++) {
        p[i] = (uint8_t)(v >> (8 * i));
    }
}

/* -1: not one of ours, 0: refuse (stall), 1: handled */
static int ncm_extra_request(uint8_t rhport, uint8_t stage, const tusb_control_request_t *r)
{
    if (r->bmRequestType_bit.type != TUSB_REQ_TYPE_CLASS ||
        r->bmRequestType_bit.recipient != TUSB_REQ_RCPT_INTERFACE ||
        (uint8_t)r->wIndex != USB_ITF_NCM) {
        return -1;
    }
    bool in = r->bmRequestType_bit.direction == TUSB_DIR_IN;

    switch (r->bRequest) {
    case NCM_SET_ETHERNET_PACKET_FILTER:
    case NCM_SET_ETHERNET_MULTICAST_FILTERS:
    case NCM_SET_NTB_FORMAT:
    case NCM_SET_NTB_INPUT_SIZE:
    case NCM_SET_MAX_DATAGRAM_SIZE:
    case NCM_SET_CRC_MODE:
        if (in) {
            return 0;
        }
        if (stage == CONTROL_STAGE_SETUP) {
            if ((r->bRequest == NCM_SET_NTB_FORMAT || r->bRequest == NCM_SET_CRC_MODE) &&
                r->wValue != 0) {
                return 0; /* only NTB16, only without CRC */
            }
            if (r->wLength == 0) {
                return tud_control_status(rhport, r) ? 1 : 0;
            }
            if (r->wLength > sizeof(s_ctl_buf)) {
                return 0;
            }
            memset(s_ctl_buf, 0, sizeof(s_ctl_buf));
            return tud_control_xfer(rhport, r, s_ctl_buf, r->wLength) ? 1 : 0;
        }
        if (stage == CONTROL_STAGE_DATA && r->bRequest == NCM_SET_NTB_INPUT_SIZE) {
            /* The driver always builds NTBs of up to CFG_TUD_NCM_IN_NTB_MAX_SIZE:
             * a host that wants smaller ones cannot be served. */
            uint32_t size = (uint32_t)s_ctl_buf[0] | ((uint32_t)s_ctl_buf[1] << 8) |
                            ((uint32_t)s_ctl_buf[2] << 16) | ((uint32_t)s_ctl_buf[3] << 24);
            return size >= CFG_TUD_NCM_IN_NTB_MAX_SIZE ? 1 : 0;
        }
        return 1;

    case NCM_GET_NTB_PARAMETERS: {
        if (!in) {
            return 0;
        }
        if (stage != CONTROL_STAGE_SETUP) {
            return 1;
        }
        static const ntb_parameters_t params = {
            .wLength = sizeof(ntb_parameters_t),
            .bmNtbFormatsSupported = 0x01, /* NTB16 */
            .dwNtbInMaxSize = CFG_TUD_NCM_IN_NTB_MAX_SIZE,
            .wNdbInDivisor = 4,
            .wNdbInPayloadRemainder = 2,
            .wNdbInAlignment = 4,
            .wReserved = 0,
            .dwNtbOutMaxSize = CFG_TUD_NCM_OUT_NTB_MAX_SIZE,
            .wNdbOutDivisor = 4,
            .wNdbOutPayloadRemainder = 0,
            .wNdbOutAlignment = 4,
            .wNtbOutMaxDatagrams = CFG_TUD_NCM_OUT_MAX_DATAGRAMS_PER_NTB,
        };
        memcpy(s_ctl_buf, &params, sizeof(params));
        uint16_t len = sizeof(params) < r->wLength ? (uint16_t)sizeof(params) : r->wLength;
        return tud_control_xfer(rhport, r, s_ctl_buf, len) ? 1 : 0;
    }

    case NCM_GET_NTB_FORMAT:
    case NCM_GET_NTB_INPUT_SIZE:
    case NCM_GET_MAX_DATAGRAM_SIZE:
    case NCM_GET_CRC_MODE:
    case NCM_GET_NET_ADDRESS: {
        if (!in) {
            return 0;
        }
        if (stage != CONTROL_STAGE_SETUP) {
            return 1;
        }
        uint16_t len;
        switch (r->bRequest) {
        case NCM_GET_NTB_FORMAT:
            put_le(s_ctl_buf, 0, 2); /* NTB16 */
            len = 2;
            break;
        case NCM_GET_NTB_INPUT_SIZE:
            put_le(s_ctl_buf, CFG_TUD_NCM_IN_NTB_MAX_SIZE, 4);
            len = 4;
            break;
        case NCM_GET_MAX_DATAGRAM_SIZE:
            put_le(s_ctl_buf, CFG_TUD_NET_MTU, 2);
            len = 2;
            break;
        case NCM_GET_CRC_MODE:
            put_le(s_ctl_buf, 0, 2);
            len = 2;
            break;
        default: /* NCM_GET_NET_ADDRESS: the address the host side uses */
            net_usb_host_mac(s_ctl_buf);
            len = 6;
            break;
        }
        if (len > r->wLength) {
            len = r->wLength;
        }
        return tud_control_xfer(rhport, r, s_ctl_buf, len) ? 1 : 0;
    }

    default:
        return -1;
    }
}

bool __wrap_netd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request)
{
    int mine = ncm_extra_request(rhport, stage, request);
    bool ok = mine < 0 ? __real_netd_control_xfer_cb(rhport, stage, request) : mine > 0;
    if (stage == CONTROL_STAGE_SETUP || !ok) {
        log_add(USB_LOG_CTRL,
                (uint8_t)((ok ? USB_LOG_OK : 0) | (mine >= 0 ? USB_LOG_OURS : 0) |
                          (stage != CONTROL_STAGE_SETUP ? USB_LOG_LATE : 0)),
                request);
    }
    return ok;
}

/* ---- API ------------------------------------------------------------------ */

void net_usb_init(bba_t *bba)
{
    s_bba = bba;
    net_usb_host_mac(tud_network_mac_address);
    tusb_init();
}

static void tx_release(bool sent)
{
    if (sent) {
        s_stats.to_host++;
    } else {
        s_stats.to_host_drop++;
    }
    exi_phy_tx_done(s_pend_token);
    s_pend = false;
}

void net_usb_poll(void)
{
    tud_task();

    bool up = tud_ready(); /* set up by the PC and not suspended */
    if (up != s_link) {
        s_link = up;
        if (up) {
            s_stats.link_ups++;
            s_stalled = false;
            s_waiting = false;
            s_rx_stalled = false;
            s_rx_waiting = false;
        }
        bba_set_link(s_bba, up); /* the console sees "cable plugged in" */
    }

    /* PC -> console: let the driver pass on the next (or the held) frame. */
    if (s_renew) {
        s_renew = false;
        tud_network_recv_renew();
    }

    /* Console -> PC. tud_network_xmit() copies the frame into the driver's
     * buffer before it returns, so the capture buffer goes straight back. */
    for (int n = 0; n < EXI_NUM_BUFFERS; n++) {
        if (!s_pend) {
            if (!exi_phy_tx_pop(&s_pend_data, &s_pend_len, &s_pend_token)) {
                break;
            }
            s_pend = true;
        }
        if (!s_link || s_pend_len > CFG_TUD_NET_MTU) {
            tx_release(false);
            continue;
        }
        if (tud_network_can_xmit((uint16_t)s_pend_len)) {
            tud_network_xmit((void *)s_pend_data, (uint16_t)s_pend_len);
            s_stalled = false;
            s_waiting = false;
            tx_release(true);
            continue;
        }
        /* No room. Keep the frame for a while; if the PC does not take
         * anything for NET_TX_STALL_MS, drop frames until it does again, so
         * the bus core always has capture buffers for the console. */
        if (s_stalled) {
            tx_release(false);
            continue;
        }
        if (!s_waiting) {
            s_waiting = true;
            s_wait_since = get_absolute_time();
        } else if (absolute_time_diff_us(s_wait_since, get_absolute_time()) >=
                   (int64_t)NET_TX_STALL_MS * 1000) {
            s_stalled = true;
            s_waiting = false;
            tx_release(false);
            continue;
        }
        break;
    }
}

bool net_usb_link_up(void)
{
    return s_link;
}

const char *net_usb_state(void)
{
    if (!tud_connected()) {
        return "no USB host (plug the Pico into the PC, not into a charger)";
    }
    if (!tud_mounted()) {
        return "USB connected, waiting for the PC to set the device up";
    }
    if (tud_suspended()) {
        return "PC is asleep (USB suspended)";
    }
    if (s_stalled) {
        return "up, but the PC is not taking frames (adapter disabled?)";
    }
    return "up";
}

const net_stats_t *net_usb_stats(void)
{
    return &s_stats;
}

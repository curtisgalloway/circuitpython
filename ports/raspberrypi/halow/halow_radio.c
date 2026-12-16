// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#include "halow/halow_radio.h"

#include <stdio.h>
#include <string.h>

#include "py/mpconfig.h"
#include "py/runtime.h"
#include "common-hal/microcontroller/__init__.h"
#include "shared-bindings/microcontroller/Pin.h"
#include "supervisor/background_callback.h"
#include "supervisor/port_heap.h"
#include "supervisor/shared/tick.h"

#include "hardware/dma.h"
#include "hardware/gpio.h"
#include "hardware/spi.h"
#include "pico/multicore.h"
#include "pico/rand.h"
#include "pico/unique_id.h"

#include "lwip/dhcp.h"
#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/sys.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"

#include "mm_halow.h"
#include "mm_halow_internal.h"

MP_STATIC_ASSERT(HALOW_SECURITY_OPEN == MM_HALOW_SEC_OPEN);
MP_STATIC_ASSERT(HALOW_SECURITY_OWE == MM_HALOW_SEC_OWE);
MP_STATIC_ASSERT(HALOW_SECURITY_SAE == MM_HALOW_SEC_SAE);
MP_STATIC_ASSERT(HALOW_SSID_MAX == MMWLAN_SSID_MAXLEN);

#define CORE1_STACK_WORDS (2048)
// At least the driver's MM_HALOW_HEAP_SIZE.
#define DRIVER_HEAP_SIZE (96 * 1024)

// ---------------------------------------------------------------------------
// Frame rings. One core writes only head and the other writes only tail.

#define FRAME_MAX (1536)
#define RING_FRAMES (12)

typedef struct {
    uint16_t len;
    uint8_t data[FRAME_MAX];
} frame_t;

typedef struct {
    volatile uint32_t head; // Next slot to fill.
    volatile uint32_t tail; // Next slot to empty.
    frame_t frames[RING_FRAMES];
} ring_t;

static frame_t *ring_reserve(ring_t *ring) {
    uint32_t head = ring->head;
    if ((head + 1) % RING_FRAMES == ring->tail) {
        return NULL;
    }
    __dmb();
    return &ring->frames[head];
}

static void ring_commit(ring_t *ring) {
    __dmb();
    ring->head = (ring->head + 1) % RING_FRAMES;
}

static frame_t *ring_peek(ring_t *ring) {
    uint32_t tail = ring->tail;
    if (tail == ring->head) {
        return NULL;
    }
    __dmb();
    return &ring->frames[tail];
}

static void ring_pop(ring_t *ring) {
    __dmb();
    ring->tail = (ring->tail + 1) % RING_FRAMES;
}

// ---------------------------------------------------------------------------
// State

typedef struct {
    // First, so that port_malloc()'s alignment is enough for the driver.
    uint64_t driver_heap[DRIVER_HEAP_SIZE / sizeof(uint64_t)];
    uint32_t stack[CORE1_STACK_WORDS];
    ring_t rx; // Core 1 to core 0.
    ring_t tx; // Core 0 to core 1.
    halow_network_t scan[HALOW_SCAN_MAX];
    mm_halow_ev_scan_result_t scan_raw[HALOW_SCAN_MAX];
} shared_t;

static shared_t *shared;
static volatile bool core1_ready;
static bool radio_running;

static volatile bool link_up;
static volatile halow_join_state_t join_state;
static volatile bool scan_active;
static volatile size_t scan_count;

struct netif halow_netif;
static struct dhcp dhcp_client;
static uint32_t lwip_depth;

static background_callback_t net_callback;

static void net_background(void *data) {
    (void)data;
    halow_radio_background();
}

// What to set up again after a restart. Core 1 reads it while it boots the radio,
// so core 0 only changes it when a restart isn't under way.
static struct {
    char country[2];
    int16_t tx_power; // Negative if never set.
    bool power_save;
    bool joined;
    uint8_t ssid[HALOW_SSID_MAX];
    uint8_t ssid_len;
    uint8_t password[HALOW_PASSPHRASE_MAX];
    uint8_t password_len;
    uint8_t bssid[6];
    bool has_bssid;
} config = { .tx_power = -1 };

static uint8_t mac_address[6];

// Core 1 counts up while it is alive, including while it waits for the radio.
static volatile uint32_t core1_heartbeat;

void halow_radio_core1_poll(void) {
    core1_heartbeat++;
    mm_halow_poll_func();
}

// Called from either core.
static void wake_core0(void) {
    background_callback_add(&net_callback, net_background, NULL);
}

// ---------------------------------------------------------------------------
// Requests from core 0, run one at a time on core 1

typedef enum {
    OP_START,
    OP_JOIN,
    OP_LEAVE,
    OP_SCAN,
    OP_GET_AP,
    OP_TX_POWER,
    OP_POWER_SAVE,
    OP_VERSION,
} op_t;

typedef struct {
    op_t op;
    union {
        halow_network_t ap;
        uint32_t value;
        struct mmwlan_version version;
    };
    int result;
    volatile bool done;
} request_t;

// Core 0 writes head and core 1 writes tail. Background tasks on core 0 can make
// a request while another is waiting, so there can be more than one.
#define MAX_REQUESTS (4)
static request_t *volatile requests[MAX_REQUESTS];
static volatile uint32_t requests_head;
static volatile uint32_t requests_tail;

static void sta_status_cb(enum mmwlan_sta_state state) {
    switch (state) {
        case MMWLAN_STA_CONNECTING:
            mm_halow_state.link_status = MM_HALOW_LINK_JOIN;
            break;
        case MMWLAN_STA_CONNECTED:
            mm_halow_state.link_status = MM_HALOW_LINK_NOIP;
            break;
        default:
            mm_halow_state.link_status = MM_HALOW_LINK_DOWN;
            break;
    }
}

// The library retries forever and never says why a join isn't working, but how
// far each attempt gets shows it. An access point only lets a station associate
// after WPA3 has proved that both know the password.
static void sta_event_cb(const struct mmwlan_sta_event_cb_args *args, void *arg) {
    (void)arg;
    static bool authenticating;
    static uint8_t attempts;
    switch (args->event) {
        case MMWLAN_STA_EVT_SCAN_REQUEST:
            authenticating = false;
            break;
        case MMWLAN_STA_EVT_SCAN_COMPLETE:
            // Authentication follows at once if the scan found the network.
            if (join_state == HALOW_JOIN_STARTED) {
                attempts = 0;
                join_state = HALOW_JOIN_NOT_FOUND;
            }
            break;
        case MMWLAN_STA_EVT_AUTH_REQUEST:
            // WPA3 sends two of these in a good exchange. Count the exchange.
            if (!authenticating) {
                authenticating = true;
                attempts++;
                // A lost frame can fail one attempt, so don't blame the password yet.
                join_state = attempts > 2 ? HALOW_JOIN_REFUSED : HALOW_JOIN_AUTHENTICATING;
            }
            break;
        case MMWLAN_STA_EVT_ASSOC_REQUEST:
            attempts = 0;
            join_state = HALOW_JOIN_ASSOCIATING;
            break;
        case MMWLAN_STA_EVT_CTRL_PORT_OPEN:
            join_state = HALOW_JOIN_DONE;
            break;
        default:
            break;
    }
}

// Like mm_halow_wifi_join(), which doesn't ask for events.
static int join_run(void) {
    struct mmwlan_sta_args args = MMWLAN_STA_ARGS_INIT;
    memcpy(args.ssid, config.ssid, config.ssid_len);
    args.ssid_len = config.ssid_len;
    if (config.password_len > 0) {
        args.security_type = MMWLAN_SAE;
        memcpy(args.passphrase, config.password, config.password_len);
        args.passphrase_len = config.password_len;
    } else {
        args.security_type = MMWLAN_OPEN;
        args.pmf_mode = MMWLAN_PMF_DISABLED;
    }
    if (config.has_bssid) {
        memcpy(args.bssid, config.bssid, sizeof(args.bssid));
    }
    // The default is to back off to minutes between attempts.
    args.scan_interval_base_s = 2;
    args.scan_interval_limit_s = 10;
    args.sta_evt_cb = sta_event_cb;

    join_state = HALOW_JOIN_STARTED;
    mm_halow_state.link_status = MM_HALOW_LINK_JOIN;
    if (mmwlan_sta_enable(&args, sta_status_cb) != MMWLAN_SUCCESS) {
        mm_halow_state.link_status = MM_HALOW_LINK_DOWN;
        return -EIO;
    }
    return 0;
}

// Boots the radio, and after a restart puts everything back as it was.
static int start_run(void) {
    mm_halow_t *self = &mm_halow_state;
    int ret = mm_halow_wifi_set_up(self, MM_HALOW_ITF_STA, true, config.country);
    if (ret == 0 && config.tx_power >= 0) {
        ret = mm_halow_wifi_set_radio(self, MM_HALOW_RADIO_TXPOWER, config.tx_power);
    }
    if (ret == 0 && config.power_save) {
        ret = mm_halow_wifi_pm(self, MM_HALOW_PM_POWERSAVE);
    }
    if (ret == 0 && config.joined) {
        ret = join_run();
    }
    return ret;
}

static int request_run(request_t *request) {
    mm_halow_t *self = &mm_halow_state;
    switch (request->op) {
        case OP_START:
            return start_run();
        case OP_JOIN:
            return join_run();
        case OP_LEAVE:
            return mm_halow_wifi_leave(self, MM_HALOW_ITF_STA);
        case OP_GET_AP: {
            int32_t rssi = 0;
            uint16_t channel = 0;
            uint8_t bw_mhz = 0;
            int ret = mm_halow_wifi_get_bssid(self, request->ap.bssid);
            if (ret == 0) {
                ret = mm_halow_wifi_get_rssi(self, &rssi);
            }
            if (ret == 0) {
                ret = mm_halow_wifi_get_channel(self, MM_HALOW_ITF_STA, &channel, &bw_mhz);
            }
            request->ap.rssi = rssi;
            request->ap.channel = channel;
            return ret;
        }
        case OP_TX_POWER:
            return mm_halow_wifi_set_radio(self, MM_HALOW_RADIO_TXPOWER, request->value);
        case OP_POWER_SAVE:
            return mm_halow_wifi_pm(self, request->value ? MM_HALOW_PM_POWERSAVE : MM_HALOW_PM_NONE);
        case OP_VERSION:
            return mm_halow_wifi_get_version(self, &request->version);
        case OP_SCAN:
            break;
    }
    return -EINVAL;
}

// On core 1. Blocks until the sweep ends; the radio is still serviced meanwhile.
static void scan_run(void) {
    size_t n = mm_halow_wifi_scan_cached(&mm_halow_state, shared->scan_raw, HALOW_SCAN_MAX);
    for (size_t i = 0; i < n; i++) {
        const mm_halow_ev_scan_result_t *raw = &shared->scan_raw[i];
        halow_network_t *network = &shared->scan[i];
        network->ssid_len = raw->ssid_len;
        memcpy(network->ssid, raw->ssid, sizeof(network->ssid));
        memcpy(network->bssid, raw->bssid, sizeof(network->bssid));
        network->rssi = raw->rssi;
        network->channel = raw->chan_num;
        network->security = raw->security;
    }
    scan_count = n;
    __dmb();
    scan_active = false;
}

// ---------------------------------------------------------------------------
// The watchdog, on core 0. It restarts core 1 and the radio if the library crashes,
// if it hangs, or if it reports that the radio has stopped working.

// How long core 1's count can stand still.
#define CORE1_TIMEOUT_US (5 * 1000 * 1000)
// The wait after a failed restart doubles up to this, and starts again from nothing
// once the radio has worked for this long.
#define RESTART_DELAY_MAX_US (60 * 1000 * 1000)
// How long a caller waits for a restart. One takes about a second.
#define RESTART_WAIT_US (10 * 1000 * 1000)

static int dma_tx = -1;
static int dma_rx = -1;

static void core1_main(void);

// The library can't clean up after a crash, so its memory is put back to how it was
// at boot. The linker script keeps it all together.
extern uint32_t _ld_halow_data_start, _ld_halow_data_end, _ld_halow_data_flash_copy;
extern uint32_t _ld_halow_bss_start, _ld_halow_bss_end;

static enum {
    CORE1_STOPPED,
    CORE1_BOOTING, // Core 1 is running boot_request.
    CORE1_RUNNING,
} core1_state;

static request_t boot_request;
// Counts the times core 1 was stopped, so that a waiting request can tell.
static uint32_t core1_stops;
static uint64_t restart_at_us;
static uint64_t running_since_us;
static uint32_t restart_delay_us;

static uint32_t heartbeat_seen;
static uint64_t heartbeat_checked_us;
static uint32_t heartbeat_still_us;

static void core1_stop(void) {
    // If it is alive, stop it where it isn't holding a lock. This fails if it isn't.
    if (core1_ready) {
        multicore_lockout_start_timeout_us(10 * 1000);
    }
    multicore_reset_core1();
    dma_channel_abort(dma_tx);
    dma_channel_abort(dma_rx);
    // Hold the radio in reset, so that it doesn't transmit with nobody in charge.
    gpio_put(CIRCUITPY_HALOW_PIN_RESET, 0);
    core1_ready = false;
    core1_state = CORE1_STOPPED;
    core1_stops++;
    link_up = false;
    scan_active = false;
}

// Boots the radio in the background. Don't call this from inside lwIP, because it
// empties the frame rings.
static void core1_start(void) {
    size_t data_size = (uint8_t *)&_ld_halow_data_end - (uint8_t *)&_ld_halow_data_start;
    size_t bss_size = (uint8_t *)&_ld_halow_bss_end - (uint8_t *)&_ld_halow_bss_start;
    memcpy(&_ld_halow_data_start, &_ld_halow_data_flash_copy, data_size);
    memset(&_ld_halow_bss_start, 0, bss_size);
    memset(shared, 0, sizeof(shared_t));
    scan_count = 0;
    join_state = HALOW_JOIN_STARTED;

    boot_request.op = OP_START;
    boot_request.done = false;
    requests[0] = &boot_request;
    requests_tail = 0;
    requests_head = 1;
    heartbeat_checked_us = time_us_64();
    heartbeat_still_us = 0;
    __dmb();

    multicore_reset_core1();
    multicore_launch_core1_with_stack(core1_main, shared->stack, sizeof(shared->stack));
    while (!core1_ready) {
        tight_loop_contents();
    }
    core1_state = CORE1_BOOTING;
}

static bool core1_failed(void) {
    uint64_t now = time_us_64();
    uint32_t heartbeat = core1_heartbeat;
    if (heartbeat != heartbeat_seen) {
        heartbeat_seen = heartbeat;
        heartbeat_still_us = 0;
    } else {
        // Core 0 may not have looked for a while, perhaps because it had parked core
        // 1 to write to flash. Only count time when it was looking.
        heartbeat_still_us += MIN(now - heartbeat_checked_us, 100 * 1000);
    }
    heartbeat_checked_us = now;
    return heartbeat_still_us > CORE1_TIMEOUT_US || mm_halow_state.link_status == MM_HALOW_LINK_FAIL;
}

static void watchdog_poll(void) {
    uint64_t now = time_us_64();
    if (core1_state != CORE1_STOPPED) {
        bool failed = core1_failed();
        if (core1_state == CORE1_BOOTING && boot_request.done) {
            __dmb();
            if (boot_request.result == 0) {
                core1_state = CORE1_RUNNING;
                running_since_us = now;
            } else {
                failed = true;
            }
        }
        if (failed) {
            if (core1_state == CORE1_RUNNING && now - running_since_us > RESTART_DELAY_MAX_US) {
                restart_delay_us = 0;
            }
            core1_stop();
        }
    } else if (radio_running) {
        if (restart_at_us == 0) {
            restart_at_us = now + restart_delay_us;
            restart_delay_us = MIN(MAX(restart_delay_us * 2, 1000 * 1000), RESTART_DELAY_MAX_US);
        }
        if (now >= restart_at_us) {
            restart_at_us = 0;
            core1_start();
        }
    }
}

// Returns false if the radio isn't running and can't be restarted soon.
static bool wait_until_running(void) {
    uint64_t deadline = time_us_64() + RESTART_WAIT_US;
    while (core1_state != CORE1_RUNNING) {
        if (!radio_running || time_us_64() > deadline) {
            return false;
        }
        RUN_BACKGROUND_TASKS;
        // In case this is already in a background task.
        watchdog_poll();
    }
    return true;
}

// The request is on the caller's stack, so this always waits until core 1 has
// finished with it or has been stopped, even after a keyboard interrupt.
static int request_wait(request_t *request) {
    if (!wait_until_running()) {
        return -EIO;
    }
    uint32_t stops = core1_stops;
    request->done = false;
    while ((requests_head + 1) % MAX_REQUESTS == requests_tail) {
        watchdog_poll();
        if (core1_stops != stops) {
            return -EIO;
        }
    }
    requests[requests_head] = request;
    __dmb();
    requests_head = (requests_head + 1) % MAX_REQUESTS;
    while (!request->done) {
        RUN_BACKGROUND_TASKS;
        watchdog_poll();
        if (core1_stops != stops) {
            return -EIO;
        }
    }
    __dmb();
    return request->result;
}

// ---------------------------------------------------------------------------
// What the driver needs from its host. All of this runs on core 1.

void mm_halow_port_spi_init(void) {
    spi_init(CIRCUITPY_HALOW_SPI, MM_HALOW_SPI_BAUDRATE);
    gpio_set_function(CIRCUITPY_HALOW_PIN_SCK, GPIO_FUNC_SPI);
    gpio_set_function(CIRCUITPY_HALOW_PIN_MOSI, GPIO_FUNC_SPI);
    gpio_set_function(CIRCUITPY_HALOW_PIN_MISO, GPIO_FUNC_SPI);
}

void mm_halow_port_spi_deinit(void) {
    spi_deinit(CIRCUITPY_HALOW_SPI);
}

void mm_halow_port_spi_transfer(size_t len, const uint8_t *src, uint8_t *dest) {
    // Short transfers finish sooner than DMA can be set up.
    if (len < 16) {
        if (dest == NULL) {
            spi_write_blocking(CIRCUITPY_HALOW_SPI, src, len);
        } else {
            spi_write_read_blocking(CIRCUITPY_HALOW_SPI, src, dest, len);
        }
        return;
    }

    static uint8_t discard;
    dma_channel_config c = dma_channel_get_default_config(dma_tx);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_dreq(&c, spi_get_dreq(CIRCUITPY_HALOW_SPI, true));
    dma_channel_configure(dma_tx, &c, &spi_get_hw(CIRCUITPY_HALOW_SPI)->dr, src, len, false);

    c = dma_channel_get_default_config(dma_rx);
    channel_config_set_transfer_data_size(&c, DMA_SIZE_8);
    channel_config_set_dreq(&c, spi_get_dreq(CIRCUITPY_HALOW_SPI, false));
    channel_config_set_read_increment(&c, false);
    channel_config_set_write_increment(&c, dest != NULL);
    dma_channel_configure(dma_rx, &c, dest != NULL ? dest : &discard,
        &spi_get_hw(CIRCUITPY_HALOW_SPI)->dr, len, false);

    dma_start_channel_mask((1u << dma_tx) | (1u << dma_rx));
    // Every byte sent is received, so this also waits for the last one to go out.
    dma_channel_wait_for_finish_blocking(dma_rx);
}

uint8_t *mm_halow_port_heap_alloc(size_t size) {
    return size <= DRIVER_HEAP_SIZE ? (uint8_t *)shared->driver_heap : NULL;
}

void mm_halow_port_heap_free(uint8_t *ptr) {
    (void)ptr;
}

uint32_t mm_halow_port_random_u32(void) {
    return get_rand_32();
}

void mm_halow_port_get_mac(uint8_t mac_addr[6]) {
    pico_unique_board_id_t id;
    pico_get_unique_board_id(&id);
    memcpy(mac_addr, &id.id[PICO_UNIQUE_BOARD_ID_SIZE_BYTES - 6], 6);
    // Locally administered, unicast.
    mac_addr[0] = (mac_addr[0] & 0xfe) | 0x02;
}

void mm_halow_port_assert_fail(void) {
    // Takes the radio down but leaves CircuitPython running. The watchdog sees the
    // link status and restarts it.
    link_up = false;
    mm_halow_state.link_status = MM_HALOW_LINK_FAIL;
    wake_core0();
    while (true) {
        __wfe();
    }
}

void mm_halow_cb_tcpip_init(mm_halow_t *self, int itf) {
    (void)self;
    (void)itf;
}

void mm_halow_cb_tcpip_deinit(mm_halow_t *self, int itf) {
    (void)self;
    (void)itf;
}

void mm_halow_cb_tcpip_set_link_up(mm_halow_t *self, int itf) {
    (void)self;
    (void)itf;
    link_up = true;
    wake_core0();
}

void mm_halow_cb_tcpip_set_link_down(mm_halow_t *self, int itf) {
    (void)self;
    (void)itf;
    link_up = false;
    wake_core0();
}

void mm_halow_cb_process_ethernet(void *cb_data, int itf,
    const uint8_t *header, size_t header_len, const uint8_t *payload, size_t payload_len) {
    (void)cb_data;
    (void)itf;
    if (header_len + payload_len > FRAME_MAX) {
        return;
    }
    frame_t *frame = ring_reserve(&shared->rx);
    if (frame == NULL) {
        // Core 0 is behind. Drop it, as a network card would.
        return;
    }
    memcpy(frame->data, header, header_len);
    memcpy(frame->data + header_len, payload, payload_len);
    frame->len = header_len + payload_len;
    ring_commit(&shared->rx);
    wake_core0();
}

// Returns true if it sent anything.
static bool tx_run(void) {
    bool sent = false;
    frame_t *frame;
    while ((frame = ring_peek(&shared->tx)) != NULL) {
        if (link_up) {
            if (mmwlan_tx_wait_until_ready(0) != MMWLAN_SUCCESS) {
                break;
            }
            struct mmpkt *pkt = mmwlan_alloc_mmpkt_for_tx(frame->len, MMWLAN_TX_DEFAULT_QOS_TID);
            if (pkt == NULL) {
                break;
            }
            struct mmpktview *view = mmpkt_open(pkt);
            mmpkt_append_data(view, frame->data, frame->len);
            mmpkt_close(&view);
            struct mmwlan_tx_metadata metadata = MMWLAN_TX_METADATA_INIT;
            metadata.tid = MMWLAN_TX_DEFAULT_QOS_TID;
            mmwlan_tx_pkt(pkt, &metadata);
            sent = true;
        }
        ring_pop(&shared->tx);
    }
    if (sent) {
        mm_halow_request_poll();
    }
    return sent;
}

static void core1_main(void) {
    // Lets core 0 park this core in RAM while it writes to flash.
    multicore_lockout_victim_init();
    core1_ready = true;

    while (true) {
        halow_radio_core1_poll();

        if (requests_tail != requests_head) {
            __dmb();
            request_t *request = requests[requests_tail];
            requests_tail = (requests_tail + 1) % MAX_REQUESTS;
            if (request->op == OP_SCAN) {
                // Core 0 doesn't wait for the sweep, so answer before starting.
                request->result = 0;
                __dmb();
                request->done = true;
                scan_run();
            } else {
                request->result = request_run(request);
                __dmb();
                request->done = true;
            }
        }

        if (mm_halow_state.booted && tx_run()) {
            continue;
        }
        busy_wait_us_32(20);
    }
}

// ---------------------------------------------------------------------------
// lwIP, on core 0

void halow_lwip_enter(void) {
    lwip_depth++;
}

void halow_lwip_exit(void) {
    lwip_depth--;
}

// lwIP is only entered from core 0, and never from an interrupt.
sys_prot_t sys_arch_protect(void) {
    return 0;
}

void sys_arch_unprotect(sys_prot_t pval) {
    (void)pval;
}

u32_t sys_now(void) {
    return to_ms_since_boot(get_absolute_time());
}

static err_t netif_output(struct netif *netif, struct pbuf *p) {
    (void)netif;
    if (p->tot_len > FRAME_MAX) {
        return ERR_BUF;
    }
    frame_t *frame = ring_reserve(&shared->tx);
    if (frame == NULL) {
        // The queue is full, so drop it, as a network card would. TCP resends.
        return ERR_OK;
    }
    frame->len = pbuf_copy_partial(p, frame->data, p->tot_len, 0);
    ring_commit(&shared->tx);
    return ERR_OK;
}

#if LWIP_IGMP
static err_t netif_igmp_filter(struct netif *netif, const ip4_addr_t *group, enum netif_mac_filter_action action) {
    // The transceiver doesn't filter multicast; lwIP does.
    (void)netif;
    (void)group;
    (void)action;
    return ERR_OK;
}
#endif

static err_t netif_setup(struct netif *netif) {
    netif->linkoutput = netif_output;
    netif->output = etharp_output;
    netif->mtu = 1500;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET;
    netif->name[0] = 'w';
    netif->name[1] = '0';
    halow_radio_get_mac(netif->hwaddr);
    netif->hwaddr_len = 6;
    #if LWIP_IGMP
    netif->flags |= NETIF_FLAG_IGMP;
    netif_set_igmp_mac_filter(netif, netif_igmp_filter);
    #endif
    return ERR_OK;
}

void halow_radio_background(void) {
    if (!radio_running || lwip_depth > 0) {
        return;
    }
    watchdog_poll();
    halow_lwip_enter();

    bool up = link_up;
    if (up != (netif_is_link_up(&halow_netif) != 0)) {
        if (up) {
            netif_set_link_up(&halow_netif);
            dhcp_start(&halow_netif);
        } else {
            netif_set_link_down(&halow_netif);
        }
    }

    frame_t *frame;
    while ((frame = ring_peek(&shared->rx)) != NULL) {
        struct pbuf *p = pbuf_alloc(PBUF_RAW, frame->len, PBUF_POOL);
        if (p != NULL) {
            pbuf_take(p, frame->data, frame->len);
        }
        ring_pop(&shared->rx);
        if (p != NULL && halow_netif.input(p, &halow_netif) != ERR_OK) {
            pbuf_free(p);
        }
    }

    sys_check_timeouts();
    halow_lwip_exit();
}

// ---------------------------------------------------------------------------
// The interface for the rest of core 0

int halow_radio_start(const char *country) {
    if (radio_running) {
        return 0;
    }

    if (dma_tx < 0) {
        dma_tx = dma_claim_unused_channel(false);
    }
    if (dma_rx < 0) {
        dma_rx = dma_claim_unused_channel(false);
    }
    if (dma_tx < 0 || dma_rx < 0) {
        return -EBUSY;
    }

    if (shared == NULL) {
        shared = port_malloc(sizeof(shared_t), true);
        if (shared == NULL) {
            return -ENOMEM;
        }

        static const uint8_t pins[] = {
            CIRCUITPY_HALOW_PIN_SCK, CIRCUITPY_HALOW_PIN_MOSI, CIRCUITPY_HALOW_PIN_MISO,
            CIRCUITPY_HALOW_PIN_CS, CIRCUITPY_HALOW_PIN_RESET, CIRCUITPY_HALOW_PIN_WAKE,
            CIRCUITPY_HALOW_PIN_BUSY, CIRCUITPY_HALOW_PIN_IRQ,
        };
        for (size_t i = 0; i < MP_ARRAY_SIZE(pins); i++) {
            // Never released: core 1 keeps using them across reloads.
            claim_pin(mcu_get_pin_by_number(pins[i]));
            gpio_init(pins[i]);
        }
    }

    memcpy(config.country, country, sizeof(config.country));
    core1_start();
    while (core1_state == CORE1_BOOTING) {
        RUN_BACKGROUND_TASKS;
        watchdog_poll();
    }
    if (core1_state != CORE1_RUNNING) {
        return boot_request.done ? boot_request.result : -EIO;
    }
    memcpy(mac_address, mm_halow_state.mac, sizeof(mac_address));

    lwip_init();
    ip4_addr_t any;
    ip4_addr_set_zero(&any);
    netif_add(&halow_netif, &any, &any, &any, NULL, netif_setup, ethernet_input);
    netif_set_default(&halow_netif);
    netif_set_up(&halow_netif);
    dhcp_set_struct(&halow_netif, &dhcp_client);

    radio_running = true;
    // lwIP's timers run from the background tick, so keep it on.
    supervisor_enable_tick();
    return 0;
}

bool halow_radio_running(void) {
    return radio_running;
}

int halow_radio_join(const uint8_t *ssid, size_t ssid_len, const uint8_t *password, size_t password_len, const uint8_t *bssid) {
    if (ssid_len == 0 || ssid_len > HALOW_SSID_MAX || password_len > HALOW_PASSPHRASE_MAX) {
        return -EINVAL;
    }
    if (!wait_until_running()) {
        return -EIO;
    }
    memcpy(config.ssid, ssid, ssid_len);
    config.ssid_len = ssid_len;
    memcpy(config.password, password, password_len);
    config.password_len = password_len;
    config.has_bssid = bssid != NULL;
    if (bssid != NULL) {
        memcpy(config.bssid, bssid, sizeof(config.bssid));
    }
    config.joined = true;
    request_t request = { .op = OP_JOIN };
    return request_wait(&request);
}

int halow_radio_leave(void) {
    wait_until_running();
    config.joined = false;
    request_t request = { .op = OP_LEAVE };
    return request_wait(&request);
}

bool halow_radio_link_up(void) {
    return radio_running && link_up;
}

halow_join_state_t halow_radio_join_state(void) {
    return join_state;
}

int halow_radio_scan_start(void) {
    if (!radio_running) {
        return -ENODEV;
    }
    if (scan_active) {
        return -EBUSY;
    }
    if (!wait_until_running()) {
        return -EIO;
    }
    scan_count = 0;
    scan_active = true;
    request_t request = { .op = OP_SCAN };
    return request_wait(&request);
}

bool halow_radio_scan_active(void) {
    return scan_active;
}

size_t halow_radio_scan_count(void) {
    return scan_active ? 0 : scan_count;
}

const halow_network_t *halow_radio_scan_result(size_t index) {
    return &shared->scan[index];
}

void halow_radio_get_mac(uint8_t mac[6]) {
    memcpy(mac, mac_address, sizeof(mac_address));
}

int halow_radio_get_ap(halow_network_t *ap) {
    request_t request = { .op = OP_GET_AP };
    int ret = request_wait(&request);
    if (ret == 0) {
        memcpy(ap->bssid, request.ap.bssid, sizeof(ap->bssid));
        ap->rssi = request.ap.rssi;
        ap->channel = request.ap.channel;
    }
    return ret;
}

int halow_radio_set_tx_power(unsigned dbm) {
    request_t request = { .op = OP_TX_POWER };
    request.value = dbm;
    int ret = request_wait(&request);
    if (ret == 0) {
        config.tx_power = dbm;
    }
    return ret;
}

int halow_radio_set_power_save(bool enabled) {
    request_t request = { .op = OP_POWER_SAVE };
    request.value = enabled;
    int ret = request_wait(&request);
    if (ret == 0) {
        config.power_save = enabled;
    }
    return ret;
}

int halow_radio_get_version(char *buf, size_t len) {
    request_t request = { .op = OP_VERSION };
    int ret = request_wait(&request);
    if (ret == 0) {
        snprintf(buf, len, "%s/%s", request.version.morselib_version, request.version.morse_fw_version);
    }
    return ret;
}

static bool flash_locked;

void halow_radio_flash_lock(void) {
    if (!core1_ready) {
        return;
    }
    // Pausing the radio while it boots can make the boot fail, so let it finish. That
    // takes less than a second.
    uint64_t deadline = time_us_64() + 2 * 1000 * 1000;
    while (core1_state == CORE1_BOOTING && !boot_request.done && time_us_64() < deadline) {
        tight_loop_contents();
    }
    // A working core answers at once. One that has crashed never does.
    if (multicore_lockout_start_timeout_us(1000 * 1000)) {
        flash_locked = true;
    } else {
        core1_stop();
    }
}

void halow_radio_flash_unlock(void) {
    if (flash_locked) {
        flash_locked = false;
        multicore_lockout_end_blocking();
    }
}

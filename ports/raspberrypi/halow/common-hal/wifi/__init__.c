// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#include "common-hal/wifi/__init__.h"
#include "shared-bindings/wifi/__init__.h"

#include "shared-bindings/ipaddress/IPv4Address.h"
#include "shared-bindings/wifi/Monitor.h"
#include "shared-bindings/wifi/Radio.h"

#include <string.h>

#include "py/mpstate.h"
#include "py/runtime.h"

#if CIRCUITPY_SETTINGS_TOML
#include "supervisor/shared/settings.h"
#endif
#include "supervisor/workflow.h"

#include "halow/halow_radio.h"

wifi_radio_obj_t common_hal_wifi_radio_obj;

static bool wifi_inited;
static bool wifi_user_initiated;

void common_hal_wifi_init(bool user_initiated) {
    wifi_radio_obj_t *self = &common_hal_wifi_radio_obj;

    if (wifi_inited) {
        if (user_initiated && !wifi_user_initiated) {
            common_hal_wifi_radio_set_enabled(self, true);
        }
        wifi_user_initiated = wifi_user_initiated || user_initiated;
        return;
    }

    self->base.type = &wifi_radio_type;
    self->current_scan = NULL;

    // HaLow channels differ by country and no set is legal everywhere.
    char country[3] = CIRCUITPY_HALOW_DEFAULT_COUNTRY;
    #if CIRCUITPY_SETTINGS_TOML
    char setting[sizeof(country)];
    if (settings_get_str("CIRCUITPY_WIFI_COUNTRY", setting, sizeof(setting)) == SETTINGS_OK && strlen(setting) == 2) {
        memcpy(country, setting, sizeof(country));
    }
    #endif

    int result = halow_radio_start(country);
    if (result != 0) {
        if (user_initiated) {
            halow_check_result(result);
        }
        return;
    }
    wifi_inited = true;
    wifi_user_initiated = user_initiated;

    char hostname[sizeof(self->hostname)];
    wifi_get_default_hostname(hostname, sizeof(hostname));
    #if CIRCUITPY_SETTINGS_TOML
    settings_get_str("CIRCUITPY_WIFI_HOSTNAME", hostname, sizeof(hostname));
    #endif
    common_hal_wifi_radio_set_hostname(self, hostname);

    common_hal_wifi_radio_set_enabled(self, true);
}

bool wifi_is_initialized(void) {
    return wifi_inited;
}

void wifi_get_default_hostname(char *buf, size_t buf_size) {
    strlcpy(buf, "circuitpython-halow", buf_size);
}

void wifi_user_reset(void) {
    if (wifi_user_initiated) {
        wifi_reset();
        wifi_user_initiated = false;
    }
}

void wifi_reset(void) {
    if (!wifi_inited) {
        return;
    }
    // The radio stays on, running on core 1. Only the connection is dropped.
    common_hal_wifi_monitor_deinit(MP_STATE_VM(wifi_monitor_singleton));
    common_hal_wifi_radio_obj.current_scan = NULL;
    common_hal_wifi_radio_set_enabled(&common_hal_wifi_radio_obj, false);
    supervisor_workflow_request_background();
}

void common_hal_wifi_gc_collect(void) {
    common_hal_wifi_radio_gc_collect(&common_hal_wifi_radio_obj);
}

void halow_check_result(int result) {
    if (result != 0) {
        mp_raise_OSError(-result);
    }
}

void ipaddress_ipaddress_to_lwip(mp_obj_t ip_address, ip_addr_t *lwip_ip_address) {
    if (!mp_obj_is_type(ip_address, &ipaddress_ipv4address_type)) {
        mp_raise_ValueError(MP_ERROR_TEXT("Only IPv4 addresses supported"));
    }
    mp_obj_t packed = common_hal_ipaddress_ipv4address_get_packed(ip_address);
    size_t len;
    const char *bytes = mp_obj_str_get_data(packed, &len);

    IP_ADDR4(lwip_ip_address, bytes[0], bytes[1], bytes[2], bytes[3]);
}

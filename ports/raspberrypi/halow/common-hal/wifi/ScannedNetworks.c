// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#include "shared/runtime/interrupt_char.h"
#include "py/runtime.h"
#include "shared-bindings/wifi/__init__.h"
#include "shared-bindings/wifi/Network.h"
#include "shared-bindings/wifi/Radio.h"
#include "shared-bindings/wifi/ScannedNetworks.h"

#include "halow/halow_radio.h"

mp_obj_t common_hal_wifi_scannednetworks_next(wifi_scannednetworks_obj_t *self) {
    // Results all arrive at the end of the sweep.
    while (halow_radio_scan_active()) {
        RUN_BACKGROUND_TASKS;
        if (mp_hal_is_interrupted()) {
            return mp_const_none;
        }
    }

    if (self->next >= halow_radio_scan_count()) {
        common_hal_wifi_radio_obj.current_scan = NULL;
        return mp_const_none;
    }

    wifi_network_obj_t *entry = mp_obj_malloc(wifi_network_obj_t, &wifi_network_type);
    entry->record = *halow_radio_scan_result(self->next++);
    return MP_OBJ_FROM_PTR(entry);
}

void wifi_scannednetworks_deinit(wifi_scannednetworks_obj_t *self) {
    // A sweep can't be stopped, but its results can be ignored.
    common_hal_wifi_radio_obj.current_scan = NULL;
}

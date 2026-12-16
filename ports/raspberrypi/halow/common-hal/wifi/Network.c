// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#include <string.h>

#include "py/objlist.h"

#include "shared-bindings/wifi/Network.h"
#include "shared-bindings/wifi/AuthMode.h"

mp_obj_t common_hal_wifi_network_get_ssid(wifi_network_obj_t *self) {
    const char *cstr = (const char *)self->record.ssid;
    return mp_obj_new_str(cstr, self->record.ssid_len);
}

#define MAC_ADDRESS_LENGTH 6

mp_obj_t common_hal_wifi_network_get_bssid(wifi_network_obj_t *self) {
    return mp_obj_new_bytes(self->record.bssid, MAC_ADDRESS_LENGTH);
}

mp_obj_t common_hal_wifi_network_get_rssi(wifi_network_obj_t *self) {
    return mp_obj_new_int(self->record.rssi);
}

mp_obj_t common_hal_wifi_network_get_channel(wifi_network_obj_t *self) {
    return mp_obj_new_int(self->record.channel);
}

mp_obj_t common_hal_wifi_network_get_country(wifi_network_obj_t *self) {
    return MP_OBJ_NEW_QSTR(MP_QSTR_);
}

mp_obj_t common_hal_wifi_network_get_authmode(wifi_network_obj_t *self) {
    mp_obj_t authmode_list = mp_obj_new_list(0, NULL);
    if (self->record.security == HALOW_SECURITY_SAE) {
        mp_obj_list_append(authmode_list, cp_enum_find(&wifi_authmode_type, AUTHMODE_WPA3));
        mp_obj_list_append(authmode_list, cp_enum_find(&wifi_authmode_type, AUTHMODE_PSK));
    } else {
        // There is no AuthMode for OWE, which needs no password either.
        mp_obj_list_append(authmode_list, cp_enum_find(&wifi_authmode_type, AUTHMODE_OPEN));
    }
    return authmode_list;
}

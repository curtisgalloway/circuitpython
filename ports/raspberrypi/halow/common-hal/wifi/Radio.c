// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

// wifi.radio for a HaLow radio. The parts that only concern lwIP are the same as
// the CYW43 version in common-hal/wifi/Radio.c.

#include "shared-bindings/wifi/PowerManagement.h"
#include "shared-bindings/wifi/Radio.h"
#include "shared-bindings/wifi/__init__.h"
#include "shared-bindings/wifi/Network.h"

#include <math.h>
#include <string.h>

#include "common-hal/wifi/__init__.h"
#include "shared/runtime/interrupt_char.h"
#include "py/gc.h"
#include "py/runtime.h"
#include "shared-bindings/ipaddress/IPv4Address.h"
#include "shared-bindings/wifi/ScannedNetworks.h"
#include "shared-module/ipaddress/__init__.h"
#include "common-hal/socketpool/__init__.h"
#include "supervisor/port.h"

#include "lwip/dhcp.h"
#include "lwip/dns.h"
#include "lwip/icmp.h"
#include "lwip/raw.h"
#include "lwip/sys.h"
#include "lwip_src/ping.h"

#include "halow/halow_radio.h"

#define MAC_ADDRESS_LENGTH 6
#define NETIF_STA (&halow_netif)

// Joining takes about 5 seconds on a good signal: the radio scans every channel.
#define DEFAULT_CONNECT_TIMEOUT_MS (20000)

static bool has_ip(void) {
    return halow_radio_link_up() && netif_is_link_up(NETIF_STA) && !ip_addr_isany(&NETIF_STA->ip_addr);
}

MP_NORETURN static void ro_attribute(qstr attr) {
    mp_raise_NotImplementedError_varg(MP_ERROR_TEXT("%q is read-only for this board"), attr);
}

MP_NORETURN static void ap_not_implemented(void) {
    mp_raise_NotImplementedError(NULL);
}

bool common_hal_wifi_radio_get_enabled(wifi_radio_obj_t *self) {
    return self->enabled;
}

void common_hal_wifi_radio_set_enabled(wifi_radio_obj_t *self, bool enabled) {
    if (self->enabled && !enabled) {
        common_hal_wifi_radio_stop_station(self);
    }
    self->enabled = enabled;
}

mp_obj_t common_hal_wifi_radio_get_version(wifi_radio_obj_t *self) {
    char version[80];
    halow_check_result(halow_radio_get_version(version, sizeof(version)));
    return mp_obj_new_str(version, strlen(version));
}

mp_obj_t common_hal_wifi_radio_get_hostname(wifi_radio_obj_t *self) {
    if (!NETIF_STA->hostname) {
        return mp_const_none;
    }
    return mp_obj_new_str(NETIF_STA->hostname, strlen(NETIF_STA->hostname));
}

void common_hal_wifi_radio_set_hostname(wifi_radio_obj_t *self, const char *hostname) {
    strlcpy(self->hostname, hostname, sizeof(self->hostname));
    netif_set_hostname(NETIF_STA, self->hostname);
}

const char *wifi_get_hostname_raw(void) {
    return NETIF_STA->hostname == NULL ? "" : NETIF_STA->hostname;
}

void wifi_radio_get_mac_address(wifi_radio_obj_t *self, uint8_t *mac) {
    halow_radio_get_mac(mac);
}

mp_obj_t common_hal_wifi_radio_get_mac_address(wifi_radio_obj_t *self) {
    uint8_t mac[MAC_ADDRESS_LENGTH];
    halow_radio_get_mac(mac);
    return mp_obj_new_bytes(mac, sizeof(mac));
}

void common_hal_wifi_radio_set_mac_address(wifi_radio_obj_t *self, const uint8_t *mac) {
    ro_attribute(MP_QSTR_mac_address);
}

mp_float_t common_hal_wifi_radio_get_tx_power(wifi_radio_obj_t *self) {
    return self->tx_power;
}

void common_hal_wifi_radio_set_tx_power(wifi_radio_obj_t *self, const mp_float_t tx_power) {
    // The radio takes whole dBm, as a limit below the regulatory one.
    mp_int_t dbm = (mp_int_t)tx_power;
    mp_arg_validate_int_range(dbm, 0, 30, MP_QSTR_tx_power);
    halow_check_result(halow_radio_set_tx_power(dbm));
    self->tx_power = dbm;
}

wifi_power_management_t common_hal_wifi_radio_get_power_management(wifi_radio_obj_t *self) {
    return self->power_save ? POWER_MANAGEMENT_MIN : POWER_MANAGEMENT_NONE;
}

void common_hal_wifi_radio_set_power_management(wifi_radio_obj_t *self, wifi_power_management_t power_management) {
    bool power_save = power_management != POWER_MANAGEMENT_NONE;
    halow_check_result(halow_radio_set_power_save(power_save));
    self->power_save = power_save;
}

mp_obj_t common_hal_wifi_radio_get_mac_address_ap(wifi_radio_obj_t *self) {
    return common_hal_wifi_radio_get_mac_address(self);
}

void common_hal_wifi_radio_set_mac_address_ap(wifi_radio_obj_t *self, const uint8_t *mac) {
    ro_attribute(MP_QSTR_mac_address_ap);
}

mp_obj_t common_hal_wifi_radio_start_scanning_networks(wifi_radio_obj_t *self, uint8_t start_channel, uint8_t stop_channel) {
    // The channel bounds are for 2.4 GHz. A sweep covers the whole local band.
    if (self->current_scan) {
        mp_raise_RuntimeError(MP_ERROR_TEXT("Already scanning for wifi networks"));
    }
    if (!common_hal_wifi_radio_get_enabled(self)) {
        mp_raise_RuntimeError(MP_ERROR_TEXT("WiFi is not enabled"));
    }
    // The radio can't leave its channel while it is connected.
    if (halow_radio_link_up()) {
        common_hal_wifi_radio_stop_station(self);
    }
    halow_check_result(halow_radio_scan_start());
    wifi_scannednetworks_obj_t *scan = mp_obj_malloc(wifi_scannednetworks_obj_t, &wifi_scannednetworks_type);
    scan->next = 0;
    self->current_scan = scan;
    return scan;
}

void common_hal_wifi_radio_stop_scanning_networks(wifi_radio_obj_t *self) {
    self->current_scan = NULL;
}

void common_hal_wifi_radio_start_station(wifi_radio_obj_t *self) {
    // The station interface is always on.
}

void common_hal_wifi_radio_stop_station(wifi_radio_obj_t *self) {
    if (!halow_radio_running()) {
        return;
    }
    halow_radio_leave();
    // Let the background task see the link go down.
    uint64_t deadline = port_get_raw_ticks(NULL) + 500;
    while (netif_is_link_up(NETIF_STA) && port_get_raw_ticks(NULL) < deadline) {
        RUN_BACKGROUND_TASKS;
    }
    // Drop the DHCP address so the next connect() waits for a lease from the new network.
    MICROPY_PY_LWIP_ENTER
    if (dhcp_supplied_address(NETIF_STA)) {
        netif_set_ipaddr(NETIF_STA, IP4_ADDR_ANY4);
    }
    MICROPY_PY_LWIP_EXIT
    self->connected_ssid_len = 0;
}

// The driver's access point mode doesn't work yet.
void common_hal_wifi_radio_start_ap(wifi_radio_obj_t *self, uint8_t *ssid, size_t ssid_len, uint8_t *password, size_t password_len, uint8_t channel, uint32_t authmode, uint8_t max_connections) {
    ap_not_implemented();
}

void common_hal_wifi_radio_stop_ap(wifi_radio_obj_t *self) {
}

bool common_hal_wifi_radio_get_ap_active(wifi_radio_obj_t *self) {
    return false;
}

mp_obj_t common_hal_wifi_radio_get_stations_ap(wifi_radio_obj_t *self) {
    return mp_const_none;
}

mp_obj_t common_hal_wifi_radio_get_ipv4_gateway_ap(wifi_radio_obj_t *self) {
    return mp_const_none;
}

mp_obj_t common_hal_wifi_radio_get_ipv4_subnet_ap(wifi_radio_obj_t *self) {
    return mp_const_none;
}

mp_obj_t common_hal_wifi_radio_get_ipv4_address_ap(wifi_radio_obj_t *self) {
    return mp_const_none;
}

mp_obj_t common_hal_wifi_radio_get_addresses_ap(wifi_radio_obj_t *self) {
    return mp_const_empty_tuple;
}

void common_hal_wifi_radio_start_dhcp_server(wifi_radio_obj_t *self) {
    ap_not_implemented();
}

void common_hal_wifi_radio_stop_dhcp_server(wifi_radio_obj_t *self) {
}

void common_hal_wifi_radio_set_ipv4_address_ap(wifi_radio_obj_t *self, mp_obj_t ipv4, mp_obj_t netmask, mp_obj_t gateway) {
    ap_not_implemented();
}

static bool connection_unchanged(wifi_radio_obj_t *self, const uint8_t *ssid, size_t ssid_len) {
    if (!has_ip()) {
        return false;
    }
    if (ssid_len != self->connected_ssid_len) {
        return false;
    }
    if (memcmp(ssid, self->connected_ssid, self->connected_ssid_len)) {
        return false;
    }
    return true;
}

wifi_radio_error_t common_hal_wifi_radio_connect(wifi_radio_obj_t *self, uint8_t *ssid, size_t ssid_len, uint8_t *password, size_t password_len, uint8_t channel, mp_float_t timeout, uint8_t *bssid, size_t bssid_len) {
    if (!common_hal_wifi_radio_get_enabled(self)) {
        mp_raise_RuntimeError(MP_ERROR_TEXT("WiFi is not enabled"));
    }
    if (ssid_len > HALOW_SSID_MAX) {
        return WIFI_RADIO_ERROR_CONNECTION_FAIL;
    }

    size_t timeout_ms = timeout <= 0 ? DEFAULT_CONNECT_TIMEOUT_MS : (size_t)MICROPY_FLOAT_C_FUN(ceil)(timeout * 1000);
    uint64_t deadline = port_get_raw_ticks(NULL) + timeout_ms;

    if (connection_unchanged(self, ssid, ssid_len)) {
        return WIFI_RADIO_ERROR_NONE;
    }

    common_hal_wifi_radio_stop_station(self);

    // A HaLow network is either open or WPA3, so a password always means WPA3.
    if (halow_radio_join(ssid, ssid_len, password, password_len, bssid_len == MAC_ADDRESS_LENGTH ? bssid : NULL) != 0) {
        return WIFI_RADIO_ERROR_CONNECTION_FAIL;
    }
    // Record the network now: the join carries on after a timeout.
    memcpy(self->connected_ssid, ssid, ssid_len);
    self->connected_ssid_len = ssid_len;
    self->connected_security = password_len > 0 ? HALOW_SECURITY_SAE : HALOW_SECURITY_OPEN;

    while (port_get_raw_ticks(NULL) < deadline) {
        RUN_BACKGROUND_TASKS;
        if (mp_hal_is_interrupted()) {
            break;
        }
        if (has_ip()) {
            return WIFI_RADIO_ERROR_NONE;
        }
        // The radio would keep trying, so stop it when there is no point.
        halow_join_state_t state = halow_radio_join_state();
        if (state == HALOW_JOIN_FAILED) {
            return WIFI_RADIO_ERROR_CONNECTION_FAIL;
        }
        if (state == HALOW_JOIN_REFUSED) {
            common_hal_wifi_radio_stop_station(self);
            return WIFI_RADIO_ERROR_AUTH_FAIL;
        }
    }

    // Timed out or interrupted. One scan can miss a network, so the radio keeps
    // looking until the deadline.
    if (halow_radio_join_state() == HALOW_JOIN_NOT_FOUND) {
        common_hal_wifi_radio_stop_station(self);
        return WIFI_RADIO_ERROR_NO_AP_FOUND;
    }
    return WIFI_RADIO_ERROR_UNSPECIFIED;
}

bool common_hal_wifi_radio_get_connected(wifi_radio_obj_t *self) {
    return has_ip();
}

mp_obj_t common_hal_wifi_radio_get_ap_info(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return mp_const_none;
    }
    wifi_network_obj_t *ap_info = mp_obj_malloc(wifi_network_obj_t, &wifi_network_type);
    memset(&ap_info->record, 0, sizeof(ap_info->record));
    halow_check_result(halow_radio_get_ap(&ap_info->record));
    memcpy(ap_info->record.ssid, self->connected_ssid, self->connected_ssid_len);
    ap_info->record.ssid_len = self->connected_ssid_len;
    ap_info->record.security = self->connected_security;
    return MP_OBJ_FROM_PTR(ap_info);
}

mp_obj_t common_hal_wifi_radio_get_ipv4_gateway(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return mp_const_none;
    }
    return common_hal_ipaddress_new_ipv4address(NETIF_STA->gw.addr);
}

mp_obj_t common_hal_wifi_radio_get_ipv4_subnet(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return mp_const_none;
    }
    return common_hal_ipaddress_new_ipv4address(NETIF_STA->netmask.addr);
}

uint32_t wifi_radio_get_ipv4_address(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return 0;
    }
    return NETIF_STA->ip_addr.addr;
}

mp_obj_t common_hal_wifi_radio_get_ipv4_address(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return mp_const_none;
    }
    return common_hal_ipaddress_new_ipv4address(NETIF_STA->ip_addr.addr);
}

mp_obj_t common_hal_wifi_radio_get_ipv4_dns(wifi_radio_obj_t *self) {
    uint32_t addr = dns_getserver(0)->addr;
    if (!has_ip() || addr == 0) {
        return mp_const_none;
    }
    return common_hal_ipaddress_new_ipv4address(addr);
}

void common_hal_wifi_radio_set_ipv4_dns(wifi_radio_obj_t *self, mp_obj_t ipv4_dns_addr) {
    ip4_addr_t addr;
    ipaddress_ipaddress_to_lwip(ipv4_dns_addr, &addr);
    dns_setserver(0, &addr);
}

void common_hal_wifi_radio_start_dhcp_client(wifi_radio_obj_t *self, bool ipv4, bool ipv6) {
    if (ipv4) {
        dhcp_start(NETIF_STA);
    } else {
        dhcp_stop(NETIF_STA);
    }
    if (ipv6) {
        mp_raise_NotImplementedError_varg(MP_ERROR_TEXT("%q"), MP_QSTR_ipv6);
    }
}

void common_hal_wifi_radio_stop_dhcp_client(wifi_radio_obj_t *self) {
    dhcp_stop(NETIF_STA);
}

void common_hal_wifi_radio_set_ipv4_address(wifi_radio_obj_t *self, mp_obj_t ipv4, mp_obj_t netmask, mp_obj_t gateway, mp_obj_t ipv4_dns) {
    common_hal_wifi_radio_stop_dhcp_client(self);

    ip4_addr_t ipv4_addr, netmask_addr, gateway_addr;
    ipaddress_ipaddress_to_lwip(ipv4, &ipv4_addr);
    ipaddress_ipaddress_to_lwip(netmask, &netmask_addr);
    ipaddress_ipaddress_to_lwip(gateway, &gateway_addr);
    netif_set_addr(NETIF_STA, &ipv4_addr, &netmask_addr, &gateway_addr);
    if (ipv4_dns != MP_OBJ_NULL) {
        common_hal_wifi_radio_set_ipv4_dns(self, ipv4_dns);
    }
}

static volatile bool ping_received;
static uint32_t ping_time;

static u8_t
ping_recv(void *arg, struct raw_pcb *pcb, struct pbuf *p, const ip_addr_t *addr) {
    struct icmp_echo_hdr *iecho;
    LWIP_ASSERT("p != NULL", p != NULL);

    if ((p->tot_len >= (PBUF_IP_HLEN + sizeof(struct icmp_echo_hdr))) &&
        pbuf_remove_header(p, PBUF_IP_HLEN) == 0) {

        iecho = (struct icmp_echo_hdr *)p->payload;

        if ((iecho->id == PING_ID) && (iecho->seqno == lwip_htons(ping_seq_num))) {
            LWIP_DEBUGF(PING_DEBUG, ("ping: recv "));
            ip_addr_debug_print(PING_DEBUG, addr);
            LWIP_DEBUGF(PING_DEBUG, (" %"U32_F " ms\n", (sys_now() - ping_time)));

            /* do some ping result processing */
            ping_received = true;
            pbuf_free(p);
            return 1; /* eat the packet */
        }
        /* not eaten, restore original packet */
        pbuf_add_header(p, PBUF_IP_HLEN);
    }
    return 0; /* don't eat the packet */
}

mp_int_t common_hal_wifi_radio_ping(wifi_radio_obj_t *self, mp_obj_t ip_address, mp_float_t timeout) {
    ping_time = sys_now();
    ip_addr_t ping_addr;
    if (mp_obj_is_str(ip_address)) {
        socketpool_resolve_host_raise(mp_obj_str_get_str(ip_address), &ping_addr);
    } else {
        ipaddress_ipaddress_to_lwip(ip_address, &ping_addr);
    }

    struct raw_pcb *ping_pcb;
    MICROPY_PY_LWIP_ENTER
        ping_pcb = raw_new(IP_PROTO_ICMP);
    if (!ping_pcb) {
        MICROPY_PY_LWIP_EXIT
        return -1;
    }
    raw_recv(ping_pcb, ping_recv, NULL);
    raw_bind(ping_pcb, IP_ADDR_ANY);
    ping_received = false;
    ping_send(ping_pcb, &ping_addr);
    MICROPY_PY_LWIP_EXIT;

    size_t timeout_ms = (size_t)MICROPY_FLOAT_C_FUN(ceil)(timeout * 1000);
    uint64_t start = port_get_raw_ticks(NULL);
    uint64_t deadline = start + timeout_ms;
    while (port_get_raw_ticks(NULL) < deadline && !ping_received) {
        RUN_BACKGROUND_TASKS;
        if (mp_hal_is_interrupted()) {
            break;
        }
    }
    mp_int_t result = -1;
    if (ping_received) {
        uint64_t now = port_get_raw_ticks(NULL);
        result = now - start;
    }

    MICROPY_PY_LWIP_ENTER;
    raw_remove(ping_pcb);
    MICROPY_PY_LWIP_EXIT;

    return result;
}

void common_hal_wifi_radio_gc_collect(wifi_radio_obj_t *self) {
    // Only bother to scan the actual object references.
    gc_collect_ptr(self->current_scan);
}

mp_obj_t common_hal_wifi_radio_get_addresses(wifi_radio_obj_t *self) {
    if (!has_ip()) {
        return mp_const_empty_tuple;
    }
    mp_obj_t args[] = {
        socketpool_ip_addr_to_str(&NETIF_STA->ip_addr),
    };
    return mp_obj_new_tuple(1, args);
}

mp_obj_t common_hal_wifi_radio_get_dns(wifi_radio_obj_t *self) {
    const ip_addr_t *dns_addr = dns_getserver(0);
    if (!has_ip() || dns_addr->addr == 0) {
        return mp_const_empty_tuple;
    }
    mp_obj_t args[] = {
        socketpool_ip_addr_to_str(dns_addr),
    };
    return mp_obj_new_tuple(MP_ARRAY_SIZE(args), args);
}

void common_hal_wifi_radio_set_dns(wifi_radio_obj_t *self, mp_obj_t dns_addrs_obj) {
    mp_int_t len = mp_obj_get_int(mp_obj_len(dns_addrs_obj));
    mp_arg_validate_length_max(len, 1, MP_QSTR_dns);
    ip_addr_t addr;
    if (len == 0) {
        addr.addr = IPADDR_NONE;
    } else {
        mp_obj_t dns_addr_obj = mp_obj_subscr(dns_addrs_obj, MP_OBJ_NEW_SMALL_INT(0), MP_OBJ_SENTINEL);
        socketpool_resolve_host_raise(mp_obj_str_get_str(dns_addr_obj), &addr);
    }
    dns_setserver(0, &addr);
}

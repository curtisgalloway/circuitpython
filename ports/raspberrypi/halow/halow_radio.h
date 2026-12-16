// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

// A Wi-Fi HaLow (802.11ah) radio driven from core 1.
//
// Core 1 owns the Morse Micro driver, its SPI bus and its vendor library. Core 0
// keeps lwIP and everything Python sees. They share a queue of requests, which
// core 0 waits on, and one ring of Ethernet frames each way. Everything here is
// for core 0.
//
// If core 1 or the radio stops working, core 0 restarts both and joins the same
// network again. Calls made meanwhile wait, and the call that was running fails.

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "lwip/netif.h"

#define HALOW_SSID_MAX (32)
#define HALOW_PASSPHRASE_MAX (63)
#define HALOW_SCAN_MAX (32)

typedef enum {
    HALOW_SECURITY_OPEN = 0,
    HALOW_SECURITY_OWE = 1,
    HALOW_SECURITY_SAE = 2,
} halow_security_t;

typedef struct {
    uint8_t ssid_len;
    uint8_t ssid[HALOW_SSID_MAX];
    uint8_t bssid[6];
    int16_t rssi;
    uint8_t channel;
    uint8_t security; // halow_security_t
} halow_network_t;

typedef enum {
    HALOW_JOIN_STARTED,
    HALOW_JOIN_NOT_FOUND, // The last scan didn't find it. Still trying.
    HALOW_JOIN_AUTHENTICATING,
    HALOW_JOIN_REFUSED, // Repeatedly failed to authenticate. Still trying.
    HALOW_JOIN_ASSOCIATING,
    HALOW_JOIN_DONE,
} halow_join_state_t;

extern struct netif halow_netif;

// Launches core 1 and boots the transceiver. Returns 0 or a negative errno. Does
// nothing if it is already running.
int halow_radio_start(const char *country);
bool halow_radio_running(void);

// Starts joining a network. Watch halow_radio_link_up() and the netif's address.
int halow_radio_join(const uint8_t *ssid, size_t ssid_len, const uint8_t *password, size_t password_len, const uint8_t *bssid);
int halow_radio_leave(void);
// True once associated, whether or not there is an IP address yet.
bool halow_radio_link_up(void);
halow_join_state_t halow_radio_join_state(void);

// Scanning runs on core 1 and takes several seconds.
int halow_radio_scan_start(void);
bool halow_radio_scan_active(void);
size_t halow_radio_scan_count(void);
const halow_network_t *halow_radio_scan_result(size_t index);

void halow_radio_get_mac(uint8_t mac[6]);
// Fills in the bssid, rssi and channel of the connected network.
int halow_radio_get_ap(halow_network_t *ap);
int halow_radio_set_tx_power(unsigned dbm);
int halow_radio_set_power_save(bool enabled);
// Writes "library version/firmware version".
int halow_radio_get_version(char *buf, size_t len);

// Moves frames between the rings and lwIP, and runs lwIP's timers.
void halow_radio_background(void);

// Core 1 runs from flash, so it has to be parked while flash can't be read.
void halow_radio_flash_lock(void);
void halow_radio_flash_unlock(void);

// lwIP runs only on core 0, from background tasks. These keep a background task
// out of it while other code on core 0 is using it.
void halow_lwip_enter(void);
void halow_lwip_exit(void);

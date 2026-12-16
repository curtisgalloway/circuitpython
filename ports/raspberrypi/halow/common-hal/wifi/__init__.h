// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#pragma once

#include "py/obj.h"
#include "py/mpconfig.h"
#include "lwip/ip_addr.h"

void wifi_reset(void);

// Raises OSError for a negative errno.
void halow_check_result(int result);

void ipaddress_ipaddress_to_lwip(mp_obj_t ip_address, ip_addr_t *lwip_ip_address);

// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#pragma once

#include "py/obj.h"

#include "halow/halow_radio.h"

typedef struct {
    mp_obj_base_t base;
    halow_network_t record;
} wifi_network_obj_t;

// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2020 Scott Shawcroft for Adafruit Industries
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

#pragma once

#include <stddef.h>

#include "py/obj.h"

typedef struct {
    mp_obj_base_t base;
    size_t next;
} wifi_scannednetworks_obj_t;

void wifi_scannednetworks_deinit(wifi_scannednetworks_obj_t *self);

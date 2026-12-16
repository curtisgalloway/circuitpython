// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2021 Scott Shawcroft for Adafruit Industries
//
// SPDX-License-Identifier: MIT
#include "background.h"

#include "py/runtime.h"
#include "supervisor/port.h"

#if CIRCUITPY_HALOW
#include "halow/halow_radio.h"
#endif

void port_start_background_tick(void) {
}

void port_finish_background_tick(void) {
}

void port_background_tick(void) {
    #if CIRCUITPY_HALOW
    halow_radio_background();
    #endif
}

void port_background_task(void) {
}

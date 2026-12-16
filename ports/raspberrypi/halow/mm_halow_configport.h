// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

// Configuration of lib/mm-halow-driver for CircuitPython on the RP2350. The
// driver runs only on core 1; see halow_radio.c.

#pragma once

#include <errno.h>

#include "py/mpconfig.h" // For the board's CIRCUITPY_HALOW_ settings.

#include "RP2350.h" // CMSIS
#include "hardware/gpio.h"
#include "hardware/sync.h"
#include "pico/time.h"

#define MM_HALOW_ENABLED (1)
// lwIP stays on core 0, so the driver is built without its netif.
#define MM_HALOW_ENABLE_LWIP (0)
// Core 1 has nothing else to do, so it polls the IRQ line.
#define MM_HALOW_ENABLE_PIN_IRQ (0)

#ifndef CIRCUITPY_HALOW_CHIP
#define CIRCUITPY_HALOW_CHIP mmhal_mm6108
#endif
#define MM_HALOW_CHIPSET CIRCUITPY_HALOW_CHIP

#ifndef CIRCUITPY_HALOW_SPI_BAUDRATE
#define CIRCUITPY_HALOW_SPI_BAUDRATE (10000000)
#endif
#define MM_HALOW_SPI_BAUDRATE CIRCUITPY_HALOW_SPI_BAUDRATE

// GPIO numbers, from the board's mpconfigboard.h.
#define MM_HALOW_CS    CIRCUITPY_HALOW_PIN_CS
#define MM_HALOW_RESET CIRCUITPY_HALOW_PIN_RESET
#define MM_HALOW_WAKE  CIRCUITPY_HALOW_PIN_WAKE
#define MM_HALOW_BUSY  CIRCUITPY_HALOW_PIN_BUSY
#define MM_HALOW_IRQ   CIRCUITPY_HALOW_PIN_IRQ

// All driver state belongs to core 1, so masking its interrupts is enough.
#define MM_HALOW_BEGIN_ATOMIC_SECTION() save_and_disable_interrupts()
#define MM_HALOW_END_ATOMIC_SECTION(st) restore_interrupts(st)

// Armv8-M has a main stack limit, and driver tasks use stacks of their own.
#define MM_HALOW_SCHED_SET_MSPLIM (1)

static inline uint32_t mm_halow_ticks_ms(void) {
    return to_ms_since_boot(get_absolute_time());
}

static inline bool mm_halow_in_irq(void) {
    return false;
}

typedef uint mm_halow_pin_t;
static inline bool mm_halow_hal_pin_read(mm_halow_pin_t pin) {
    return gpio_get(pin);
}
static inline void mm_halow_hal_pin_write(mm_halow_pin_t pin, bool value) {
    gpio_put(pin, value);
}
static inline void mm_halow_hal_pin_input(mm_halow_pin_t pin) {
    gpio_set_dir(pin, GPIO_IN);
    gpio_set_function(pin, GPIO_FUNC_SIO);
}
static inline void mm_halow_hal_pin_output(mm_halow_pin_t pin) {
    gpio_set_dir(pin, GPIO_OUT);
    gpio_set_function(pin, GPIO_FUNC_SIO);
}

// The driver waits by spinning on its scheduler. Nothing else services the
// transceiver on core 1, so a wait has to do it.
void halow_radio_core1_poll(void);
#define MM_HALOW_EVENT_POLL_HOOK halow_radio_core1_poll()

// Core 1 must not print: stdio belongs to core 0.
#define MM_HALOW_PRINTF(...) (0)
#define MM_HALOW_VPRINTF(fmt, args) ((void)(fmt), (void)(args), 0)

// The driver takes this from lwIP, which it is built without.
#ifndef SIZEOF_ETH_HDR
#define SIZEOF_ETH_HDR (14)
#endif

#ifndef MIN
#define MIN(a, b) ((a) < (b) ? (a) : (b))
#endif

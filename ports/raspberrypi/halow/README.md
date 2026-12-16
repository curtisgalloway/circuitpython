<!--
SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway

SPDX-License-Identifier: MIT
-->

# Wi-Fi HaLow (802.11ah) on the RP2350

This makes a Morse Micro HaLow radio available as `wifi.radio`, so `socketpool`,
`ssl`, `adafruit_requests` and other networking code work unchanged.

The radio driver and Morse Micro's library run on core 1. lwIP and everything
Python sees stay on core 0. See `halow_radio.h`.

## Hardware

The `seeeduino_xiao_rp2350_halow` board is a XIAO RP2350 on Seeed's Wi-Fi HaLow
module for XIAO (Quectel FGH100M, Morse Micro MM6108). The radio uses D0 to D4 and
D8 to D10.

Other boards need an RP2350, the `CIRCUITPY_HALOW_` settings from that board's
`mpconfigboard.h`, and a board configuration file for the radio module
(`HALOW_BCF_MBIN`).

## Building

The driver has a submodule of its own, which holds the library and the radio's
firmware:

    make fetch-port-submodules
    git -C ../../lib/mm-halow-driver submodule update --init --depth 1
    make BOARD=seeeduino_xiao_rp2350_halow

## Using it

    import wifi
    wifi.radio.connect("network name", "password")

The channels a HaLow radio may use depend on the country. This board defaults to
the US. Elsewhere, set the country in `settings.toml`:

    CIRCUITPY_WIFI_COUNTRY = "AU"

## If the radio crashes

Core 0 restarts core 1 and the radio and joins the same network again, usually
within about 15 seconds. The program keeps running. It sees a lost connection, and
a `wifi` call that was under way raises an error.

## Limits

- It joins networks but can't host one. Monitor mode isn't available either.
- It can't be combined with a CYW43 radio or PIO USB host.

## Licensing

`morselib` and the radio firmware are prebuilt by Morse Micro, under its Binary
Distribution License. They come from the submodule and are not in this repository.

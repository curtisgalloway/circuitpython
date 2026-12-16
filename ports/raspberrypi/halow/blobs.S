// This file is part of the CircuitPython project: https://circuitpython.org
//
// SPDX-FileCopyrightText: Copyright (c) 2026 Curtis Galloway
//
// SPDX-License-Identifier: MIT

// The transceiver's firmware and board configuration, which the driver uploads.

.section .rodata.mm_halow_firmware, "a"
.balign 4
.global mm_halow_firmware_start
mm_halow_firmware_start:
.incbin HALOW_FW_MBIN
.global mm_halow_firmware_end
mm_halow_firmware_end:

.section .rodata.mm_halow_bcf, "a"
.balign 4
.global mm_halow_bcf_start
mm_halow_bcf_start:
.incbin HALOW_BCF_MBIN
.global mm_halow_bcf_end
mm_halow_bcf_end:

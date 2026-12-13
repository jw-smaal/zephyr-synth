/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file usb_midi.h
 * @brief USB MIDI 2.0 (MIDI 1.0 in UMP) device transport API.
 *
 * @note USB MIDI 2.0 class setup and UMP Stream Responder integration are
 *       based on the Zephyr USB MIDI sample by Titouan Christophe
 *       (Copyright (c) 2024 Titouan Christophe, Apache-2.0). USB device stack
 *       descriptor and configuration boilerplate is based on Zephyr's
 *       ``samples/subsys/usb/common/sample_usbd_init.c``
 *       (Copyright (c) 2023 Nordic Semiconductor ASA, Apache-2.0).
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-13
 */

#ifndef USB_MIDI_H
#define USB_MIDI_H

#include <stdbool.h>

/**
 * @brief Initialise and enable the USB MIDI 2.0 device interface.
 *
 * Registers descriptors and the Zephyr USB MIDI 2.0 class on ``zephyr_udc0``,
 * advertising a MIDI 1.0-only UMP endpoint (with USB MIDI 1.0 Alt Setting 0
 * compatibility). Incoming UMP packets are routed to midi_handler_rx_ump()
 * and UMP Stream discovery requests are answered via ump_stream_respond().
 *
 * @return 0 on success, or a negative errno code on failure.
 */
int usb_midi_init(void);

/**
 * @brief Query whether a USB host has enabled the MIDI interface.
 *
 * @return true if the USB MIDI interface is active and ready, false otherwise.
 */
bool usb_midi_is_ready(void);

#endif /* USB_MIDI_H */

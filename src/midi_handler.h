/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_handler.h
 * @brief MIDI input system API
 * @author Jan-Willem Smaal <usenet@gispen.org>
 */

#ifndef MIDI_HANDLER_H
#define MIDI_HANDLER_H

#include <stdint.h>
#include <zephyr/audio/midi.h>

/** @brief Receive MIDI messages on all channels (1 to 16) */
#define MIDI_CHANNEL_OMNI 0U

/** @brief Lowest selectable 1-based MIDI channel */
#define MIDI_CHANNEL_MIN  1U

/** @brief Highest selectable 1-based MIDI channel */
#define MIDI_CHANNEL_MAX  16U

/**
 * @brief Initialize the MIDI input system
 *
 * @return 0 on success, negative error code on failure
 */
int midi_system_init(void);

/**
 * @brief Set the active incoming MIDI channel filter.
 *
 * Values 1 to 16 restrict note processing to that channel.
 * MIDI_CHANNEL_OMNI (0) accepts notes on all channels.
 * Changing the channel releases all currently sounding voices.
 *
 * @param channel MIDI_CHANNEL_OMNI or 1..16
 */
void midi_handler_set_channel(uint8_t channel);

/**
 * @brief Get the currently configured incoming MIDI channel filter.
 *
 * @return MIDI_CHANNEL_OMNI (0) or 1..16
 */
uint8_t midi_handler_get_channel(void);

/**
 * @brief Dispatch an incoming Universal MIDI Packet from any transport.
 *
 * Stateless and thread-safe entry point shared by UART MIDI and USB MIDI 2.0.
 * Applies the active channel filter and forwards Note On/Off events to the
 * synthesizer engine queue.
 *
 * @param ump Universal MIDI Packet to process.
 */
void midi_handler_rx_ump(const struct midi_ump ump);

#endif /* MIDI_HANDLER_H */

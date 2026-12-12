/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file midi_handler.c
 * @brief MIDI 1.0 UART processing thread and callbacks
 * @author Jan-Willem Smaal <usenet@gispen.org>
 */

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/logging/log.h>
#include <zephyr/audio/midi_msg.h>
#include <zephyr/drivers/midi.h>
#include <zephyr/midi1/note.h>
#include "synth_engine.h"
#include "midi_handler.h"

LOG_MODULE_DECLARE(midi_synth, CONFIG_LOG_DEFAULT_LEVEL);

/** @brief Buffer length for formatted MIDI note names in debug logs. */
#define MIDI_NOTE_TEXT_BUF_SIZE 8U

/**
 * @brief Callback for MIDI Note On events
 */
static void midi_note_on_cb(uint8_t group, uint8_t channel, uint8_t note,
			    uint8_t velocity, void *user_data)
{
	char note_str[MIDI_NOTE_TEXT_BUF_SIZE];
	struct synth_event evt = {
		.type = SYNTH_EVT_NOTE_ON,
		.note = note,
		.velocity = velocity,
		.patch_idx = (uint8_t)synth_get_active_patch_idx(),
	};

	ARG_UNUSED(group);
	ARG_UNUSED(user_data);

	synth_submit_event(&evt);

	harm_note_to_text_w_oct(note, false, note_str, sizeof(note_str));
	LOG_DBG("Note On  | Ch: %2u | Note: %3u (%-4s) | Vel: %3u", channel + 1U,
		note, note_str, velocity);
}

/**
 * @brief Callback for MIDI Note Off events
 */
static void midi_note_off_cb(uint8_t group, uint8_t channel, uint8_t note,
			     uint8_t velocity, void *user_data)
{
	char note_str[MIDI_NOTE_TEXT_BUF_SIZE];
	struct synth_event evt = {
		.type = SYNTH_EVT_NOTE_OFF,
		.note = note,
		.velocity = velocity,
	};

	ARG_UNUSED(group);
	ARG_UNUSED(user_data);

	synth_submit_event(&evt);

	harm_note_to_text_w_oct(note, false, note_str, sizeof(note_str));
	LOG_DBG("Note Off | Ch: %2u | Note: %3u (%-4s)", channel + 1U, note,
		note_str);
}

static const struct midi_msg_callbacks midi_msg_cbs = {
	.note_on = midi_note_on_cb,
	.note_off = midi_note_off_cb,
};

static void midi_rx_packet_cb(const struct device *dev, const struct midi_ump ump,
			      void *user_data)
{
	ARG_UNUSED(dev);

	(void)midi_msg_dispatch(&midi_msg_cbs, ump, user_data);
}

static const struct midi_ops midi_ops = {
	.rx_packet_cb = midi_rx_packet_cb,
};

/**
 * @brief MIDI Processing Thread
 */
static void midi_thread_fn(void *p1, void *p2, void *p3)
{
	const struct device *midi_dev = DEVICE_DT_GET(DT_NODELABEL(midi0));

	ARG_UNUSED(p1);
	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	LOG_INF("MIDI Thread Started");

	while (1) {
		/* Blocking call that processes incoming MIDI UART data */
		(void)midi_process(midi_dev, K_FOREVER);
	}
}

K_THREAD_DEFINE(midi_tid, 1024, midi_thread_fn, NULL, NULL, NULL, 0, 0, K_TICKS_FOREVER);

int midi_system_init(void)
{
	const struct device *midi_dev = DEVICE_DT_GET(DT_NODELABEL(midi0));
	int ret;

	LOG_INF("MIDI system init");

	if (!device_is_ready(midi_dev)) {
		LOG_ERR("MIDI device not ready");
		return -ENODEV;
	}

	ret = midi_set_ops(midi_dev, &midi_ops, NULL);
	if (ret < 0) {
		LOG_ERR("Failed to register MIDI ops: %d", ret);
		return ret;
	}

	k_thread_start(midi_tid);

	return 0;
}

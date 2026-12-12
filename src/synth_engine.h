/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file synth_engine.h
 * @brief Digital Signal Processing core for the synthesizer
 * @author Jan-Willem Smaal <usenet@gispen.org>
 */

#ifndef SYNTH_ENGINE_H
#define SYNTH_ENGINE_H

#include <stdint.h>
#include "adsr.h"

/** @brief Maximum waveform layers per patch */
#define PATCH_MAX_LAYERS 2

/** @brief Maximum unison voices per note per layer */
#define PATCH_MAX_UNISON 4

/** @brief Sentinel value indicating no MIDI note has been received yet */
#define SYNTH_NOTE_NONE (-1)

/** @brief ADSR UI/runtime parameter limits */
#define SYNTH_ADSR_ATTACK_MAX_MS   2000U
#define SYNTH_ADSR_DECAY_MAX_MS    2000U
#define SYNTH_ADSR_SUSTAIN_MAX_PCT 100U
#define SYNTH_ADSR_RELEASE_MAX_MS  3000U

/** @brief Unison and detune UI/runtime parameter limits */
#define SYNTH_UNISON_MIN           1U
#define SYNTH_UNISON_MAX           PATCH_MAX_UNISON
#define SYNTH_DETUNE_MIN_CENTS     0
#define SYNTH_DETUNE_MAX_CENTS     50

/**
 * @brief Event types for the synthesizer message queue
 */
enum synth_event_type {
	SYNTH_EVT_NOTE_ON,
	SYNTH_EVT_NOTE_OFF,
	SYNTH_EVT_SET_PATCH,     /**< Change the globally active patch */
	SYNTH_EVT_ALL_NOTES_OFF, /**< Release all currently sounding voices */
	SYNTH_EVT_SET_ADSR,      /**< Update live ADSR envelope parameters */
	SYNTH_EVT_SET_UNISON,    /**< Update live unison count and detune spread */
};

/**
 * @brief Human-readable ADSR envelope settings (milliseconds and percentage)
 */
struct synth_adsr_cfg {
	uint16_t attack_ms;  /**< Attack time in milliseconds (0..2000) */
	uint16_t decay_ms;   /**< Decay time in milliseconds (0..2000) */
	uint8_t sustain_pct; /**< Sustain level in percent (0..100) */
	uint16_t release_ms; /**< Release time in milliseconds (0..3000) */
};

/**
 * @brief Live unison voice stacking and detune configuration
 */
struct synth_unison_cfg {
	uint8_t unison_count; /**< Stacked voices per note per layer (1..PATCH_MAX_UNISON) */
	int16_t detune_cents; /**< Total detune spread across unison voices (0..50 cents) */
};

/**
 * @brief Waveform identifiers.
 *
 * The order must match the wave_table[] pointer array in synth_engine.c.
 * New waveforms must be inserted before SYNTH_WAVE_COUNT.
 */
enum synth_wave {
	SYNTH_WAVE_SINE,
	SYNTH_WAVE_SAW,
	SYNTH_WAVE_SQUARE,
	SYNTH_WAVE_TRI,
	SYNTH_WAVE_COUNT, /**< Sentinel — number of waveforms; do not use as a waveform */
};

/**
 * @brief Synthesizer patch (preset) descriptor.
 *
 * Each patch fully specifies the timbre: waveform layers, octave offsets,
 * unison voice count, detune spread, and ADSR envelope timing.  The
 * effective polyphony is MAX_VOICES / (layer_count * unison_count).
 */
struct patch {
	const char       *name;                          /**< Human-readable preset name */
	uint8_t           layer_count;                   /**< Number of waveform layers (1..PATCH_MAX_LAYERS) */
	enum synth_wave   wave[PATCH_MAX_LAYERS];         /**< Waveform per layer */
	int8_t            octave_shift[PATCH_MAX_LAYERS]; /**< Semitone octave offset per layer */
	uint8_t           unison_count;                  /**< Detuned voices per note per layer (1..PATCH_MAX_UNISON) */
	int16_t           detune_cents;                  /**< Total detune spread in cents; 0 = no detune */
	struct adsr_param env;                           /**< Envelope parameters for this patch */
};

/**
 * @brief Synthesizer event structure passed through the message queue
 */
struct synth_event {
	enum synth_event_type type;
	uint8_t patch_idx;              /**< Active patch index (NOTE_ON and SET_PATCH events) */
	uint8_t channel;                /**< 1-based MIDI channel (1..16) for telemetry */
	uint8_t note;                   /**< MIDI note number */
	uint8_t velocity;               /**< MIDI velocity */
	struct synth_adsr_cfg adsr;     /**< Envelope settings (SYNTH_EVT_SET_ADSR) */
	struct synth_unison_cfg unison; /**< Unison settings (SYNTH_EVT_SET_UNISON) */
};

/**
 * @brief Snapshot of internal synthesizer runtime statistics
 */
struct synth_stats {
	uint32_t active_voices; /**< Number of voices currently sounding */
	uint32_t max_voices;    /**< Total voice slots available */
	uint32_t peak_voices;   /**< Highest simultaneous active voice count */
	uint32_t voice_steals;  /**< Total voice stealing occurrences */
	int active_patch_idx;   /**< Currently active patch index */
	int last_note;          /**< Last MIDI note received, or SYNTH_NOTE_NONE */
	uint8_t last_velocity;  /**< Velocity of last Note On event */
	uint8_t last_channel;   /**< 1-based MIDI channel of last Note On event */
};

/**
 * @brief Submit an event to the synthesizer core.
 *
 * Safe to call from any thread or ISR context.  Drops the event silently
 * if the internal queue is full, to avoid blocking the caller.
 *
 * @param evt Pointer to the event to submit
 */
void synth_submit_event(struct synth_event *evt);

/**
 * @brief Initialize the synthesizer DSP core
 */
void synth_engine_init(void);

/**
 * @brief Render a block of audio samples.
 *
 * Processes all pending events, advances ADSR envelopes, and fills the
 * output buffer with interleaved stereo Q1.15 samples.
 *
 * @param buffer  Output buffer (interleaved stereo, Q1.15)
 * @param samples Number of samples per channel to render
 */
void synth_engine_render_block(int16_t *buffer, uint32_t samples);

/**
 * @brief Return the index of the currently active patch.
 *
 * Safe to call from any thread context (uses atomic read).
 *
 * @return Patch index into the internal patch table
 */
int synth_get_active_patch_idx(void);

/**
 * @brief Return a pointer to a patch by index.
 *
 * @param idx Patch index
 * @return Pointer to the @ref patch, or NULL if out of range
 */
const struct patch *synth_get_patch(int idx);

/**
 * @brief Return the total number of available patches.
 *
 * @return Number of entries in the internal patch table
 */
int synth_get_patch_count(void);

/**
 * @brief Read a lock-free snapshot of synthesizer runtime statistics.
 *
 * Safe to call from any thread context without blocking the audio thread.
 *
 * @param stats Destination structure to populate (ignored if NULL)
 */
void synth_get_stats(struct synth_stats *stats);

/**
 * @brief Read the currently active ADSR envelope configuration.
 *
 * Safe to call from any thread context (lock-free atomic reads).
 *
 * @param cfg Destination structure to populate (ignored if NULL)
 */
void synth_get_adsr(struct synth_adsr_cfg *cfg);

/**
 * @brief Read the factory default ADSR configuration for a patch.
 *
 * @param idx Patch index
 * @param cfg Destination structure to populate
 * @return 0 on success, -EINVAL if idx is out of range or cfg is NULL
 */
int synth_get_patch_default_adsr(int idx, struct synth_adsr_cfg *cfg);

/**
 * @brief Read the currently active unison and detune configuration.
 *
 * Safe to call from any thread context (lock-free atomic reads).
 *
 * @param cfg Destination structure to populate (ignored if NULL)
 */
void synth_get_unison(struct synth_unison_cfg *cfg);

/**
 * @brief Read the factory default unison and detune configuration for a patch.
 *
 * @param idx Patch index
 * @param cfg Destination structure to populate
 * @return 0 on success, -EINVAL if idx is out of range or cfg is NULL
 */
int synth_get_patch_default_unison(int idx, struct synth_unison_cfg *cfg);

#endif /* SYNTH_ENGINE_H */

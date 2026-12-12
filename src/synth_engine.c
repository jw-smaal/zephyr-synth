/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file synth_engine.c
 * @brief Digital Signal Processing core for the synthesizer
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-06-16
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include "synth_engine.h"
#include "adsr.h"

/* This LUT is generated during the build process */
#include "synth_luts_generated.h"

LOG_MODULE_DECLARE(midi_synth, CONFIG_LOG_DEFAULT_LEVEL);

/* Look at the Kconfig */
#define MAX_VOICES CONFIG_VOICECARD_VOICES

#if MAX_VOICES <= 1
#define MIXER_SHIFT 0
#elif MAX_VOICES <= 2
#define MIXER_SHIFT 1
#elif MAX_VOICES <= 4
#define MIXER_SHIFT 2
#elif MAX_VOICES <= 8
#define MIXER_SHIFT 3
#elif MAX_VOICES <= 16
#define MIXER_SHIFT 4
#elif MAX_VOICES <= 32
#define MIXER_SHIFT 5
#else
#define MIXER_SHIFT 5
#endif

/** @brief Control rate period in samples (determines ADSR update frequency) */
#define CONTROL_RATE_PERIOD 16U

/* Event Queue for Synthesizer Core */
K_MSGQ_DEFINE(synth_evt_queue, sizeof(struct synth_event), 32, 4);

/**
 * @brief Represents a single "Voice Card"
 */
struct voice_card {
	bool gate_open;       /**< Envelope gate status */
	struct adsr envelope; /**< Voice's ADSR state */
	enum synth_wave wave; /**< Active waveform for this voice */
	uint8_t note;         /**< MIDI note number */
	q15_t velocity_scale; /**< Amplitude scale factor (Q15) */
	uint32_t phase_inc;   /**< 32-bit phase increment */
	uint32_t phase_acc;   /**< 32-bit phase accumulator */
	uint32_t age;         /**< Age tracker for voice stealing */
	q15_t pan_l;          /**< Stereo left panning weight (Q15) */
	q15_t pan_r;          /**< Stereo right panning weight (Q15) */
};

/**
 * @brief Internal synthesizer state
 */
struct synth_state {
	struct voice_card voices[MAX_VOICES];
	uint32_t note_counter;
	struct adsr_param active_env;   /**< Live ADSR durations in samples (audio thread) */
	q15_t active_sustain_level;     /**< Live sustain level in Q15 (audio thread) */
	atomic_t active_patch_idx;      /**< Global active patch index (atomic) */
	atomic_t active_voices;         /**< Currently sounding voice count (atomic) */
	atomic_t peak_voices;           /**< High-water mark of active voices (atomic) */
	atomic_t voice_steals;          /**< Total voice steal events (atomic) */
	atomic_t last_note;             /**< Last Note On MIDI note or SYNTH_NOTE_NONE */
	atomic_t last_velocity;         /**< Last Note On velocity (atomic) */
	atomic_t last_channel;          /**< Last Note On 1-based MIDI channel (atomic) */
	atomic_t adsr_attack_ms;        /**< Active attack time in ms (atomic) */
	atomic_t adsr_decay_ms;         /**< Active decay time in ms (atomic) */
	atomic_t adsr_sustain_pct;      /**< Active sustain level in percent (atomic) */
	atomic_t adsr_release_ms;       /**< Active release time in ms (atomic) */
	uint8_t active_unison_count;    /**< Live unison count (audio thread) */
	int16_t active_detune_cents;    /**< Live detune spread in cents (audio thread) */
	atomic_t unison_count;          /**< Active unison count (atomic) */
	atomic_t detune_cents;          /**< Active detune spread in cents (atomic) */
};

#define MS_TO_SAMPLES(ms)  (((uint64_t)(ms) * CONFIG_AUDIO_SAMPLE_RATE) / 1000U)
#define SAMPLES_TO_MS(smp) ((uint16_t)(((uint64_t)(smp) * 1000U) / CONFIG_AUDIO_SAMPLE_RATE))
#define Q15_MAX_VAL        32767U
#define DEFAULT_SUSTAIN_PCT 98U

/**
 * @brief Presets table
 */
static const struct patch g_patches[] = {
	{
		.name = "SAW",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_SAW },
		.octave_shift = { 0 },
		.unison_count = 1,
		.detune_cents = 0,
		.env = {
			.attack = MS_TO_SAMPLES(20),
			.decay = MS_TO_SAMPLES(50),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(100),
			.end = 0,
		}
	},
	{
		.name = "SINE",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_SINE },
		.octave_shift = { 0 },
		.unison_count = 1,
		.detune_cents = 0,
		.env = {
			.attack = MS_TO_SAMPLES(20),
			.decay = MS_TO_SAMPLES(50),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(100),
			.end = 0,
		}
	},
	{
		.name = "SQUARE",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_SQUARE },
		.octave_shift = { 0 },
		.unison_count = 1,
		.detune_cents = 0,
		.env = {
			.attack = MS_TO_SAMPLES(20),
			.decay = MS_TO_SAMPLES(50),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(50),
			.end = 0,
		}
	},
	{
		.name = "TRIANGLE",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_TRI },
		.octave_shift = { 0 },
		.unison_count = 1,
		.detune_cents = 0,
		.env = {
			.attack = MS_TO_SAMPLES(20),
			.decay = MS_TO_SAMPLES(50),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(1),
			.end = 0,
		}
	},
	{
		.name = "SUPER SAW",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_SAW },
		.octave_shift = { 0 },
		.unison_count = 3,
		.detune_cents = 30,
		.env = {
			.attack = MS_TO_SAMPLES(10),
			.decay = MS_TO_SAMPLES(80),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(5),
			.end = 0,
		}
	},
	{
		.name = "STRINGS",
		.layer_count = 1,
		.wave = { SYNTH_WAVE_SAW },
		.octave_shift = { 0 },
		.unison_count = 2,
		.detune_cents = 10,
		.env = {
			.attack = MS_TO_SAMPLES(800),
			.decay = MS_TO_SAMPLES(200),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(1200),
			.end = 0,
		}
	},
	{
		.name = "SAW+SUB",
		.layer_count = 2,
		.wave = { SYNTH_WAVE_SAW, SYNTH_WAVE_SINE },
		.octave_shift = { 0, -1 },
		.unison_count = 1,
		.detune_cents = 0,
		.env = {
			.attack = MS_TO_SAMPLES(20),
			.decay = MS_TO_SAMPLES(50),
			.sustain = 0xffffffff,
			.release = MS_TO_SAMPLES(800),
			.end = 0,
		}
	}
};

static const int16_t *const wave_table[SYNTH_WAVE_COUNT] = {
	[SYNTH_WAVE_SINE]   = wave_lut_sine,
	[SYNTH_WAVE_SAW]    = wave_lut_saw,
	[SYNTH_WAVE_SQUARE] = wave_lut_square,
	[SYNTH_WAVE_TRI]    = wave_lut_tri,
};

static struct synth_state m_synth_state = {
	.note_counter = 0,
	.active_patch_idx = ATOMIC_INIT(0),
	.active_voices = ATOMIC_INIT(0),
	.peak_voices = ATOMIC_INIT(0),
	.voice_steals = ATOMIC_INIT(0),
	.last_note = ATOMIC_INIT(SYNTH_NOTE_NONE),
	.last_velocity = ATOMIC_INIT(0),
	.last_channel = ATOMIC_INIT(0),
};

#define SUSTAIN_LEVEL 32000U

static void apply_adsr_cfg(const struct synth_adsr_cfg *cfg)
{
	uint16_t attack_ms = cfg->attack_ms;
	uint16_t decay_ms = cfg->decay_ms;
	uint8_t sustain_pct = cfg->sustain_pct;
	uint16_t release_ms = cfg->release_ms;

	if (attack_ms > SYNTH_ADSR_ATTACK_MAX_MS) {
		attack_ms = SYNTH_ADSR_ATTACK_MAX_MS;
	}
	if (decay_ms > SYNTH_ADSR_DECAY_MAX_MS) {
		decay_ms = SYNTH_ADSR_DECAY_MAX_MS;
	}
	if (sustain_pct > SYNTH_ADSR_SUSTAIN_MAX_PCT) {
		sustain_pct = SYNTH_ADSR_SUSTAIN_MAX_PCT;
	}
	if (release_ms > SYNTH_ADSR_RELEASE_MAX_MS) {
		release_ms = SYNTH_ADSR_RELEASE_MAX_MS;
	}

	m_synth_state.active_env.attack = (uint32_t)MS_TO_SAMPLES(attack_ms);
	m_synth_state.active_env.decay = (uint32_t)MS_TO_SAMPLES(decay_ms);
	m_synth_state.active_env.sustain = 0xffffffffU;
	m_synth_state.active_env.release = (uint32_t)MS_TO_SAMPLES(release_ms);
	m_synth_state.active_env.end = 0U;
	m_synth_state.active_sustain_level =
		(q15_t)(((uint32_t)sustain_pct * Q15_MAX_VAL) / 100U);

	for (int i = 0; i < MAX_VOICES; i++) {
		m_synth_state.voices[i].envelope.sustain_level =
			m_synth_state.active_sustain_level;
	}

	atomic_set(&m_synth_state.adsr_attack_ms, (atomic_val_t)attack_ms);
	atomic_set(&m_synth_state.adsr_decay_ms, (atomic_val_t)decay_ms);
	atomic_set(&m_synth_state.adsr_sustain_pct, (atomic_val_t)sustain_pct);
	atomic_set(&m_synth_state.adsr_release_ms, (atomic_val_t)release_ms);
}

static void load_patch_adsr(int patch_idx)
{
	struct synth_adsr_cfg cfg;

	if (synth_get_patch_default_adsr(patch_idx, &cfg) == 0) {
		apply_adsr_cfg(&cfg);
	}
}

static void apply_unison_cfg(const struct synth_unison_cfg *cfg)
{
	uint8_t unison_count = cfg->unison_count;
	int16_t detune_cents = cfg->detune_cents;

	if (unison_count < SYNTH_UNISON_MIN) {
		unison_count = SYNTH_UNISON_MIN;
	} else if (unison_count > SYNTH_UNISON_MAX) {
		unison_count = SYNTH_UNISON_MAX;
	}

	if (detune_cents < SYNTH_DETUNE_MIN_CENTS) {
		detune_cents = SYNTH_DETUNE_MIN_CENTS;
	} else if (detune_cents > SYNTH_DETUNE_MAX_CENTS) {
		detune_cents = SYNTH_DETUNE_MAX_CENTS;
	}

	m_synth_state.active_unison_count = unison_count;
	m_synth_state.active_detune_cents = detune_cents;

	atomic_set(&m_synth_state.unison_count, (atomic_val_t)unison_count);
	atomic_set(&m_synth_state.detune_cents, (atomic_val_t)detune_cents);
}

static void load_patch_unison(int patch_idx)
{
	struct synth_unison_cfg cfg;

	if (synth_get_patch_default_unison(patch_idx, &cfg) == 0) {
		apply_unison_cfg(&cfg);
	}
}

void synth_engine_init(void)
{
	for (int i = 0; i < MAX_VOICES; i++) {
		m_synth_state.voices[i].gate_open = false;
		m_synth_state.voices[i].wave = SYNTH_WAVE_SAW;
		m_synth_state.voices[i].phase_acc = 0;
		m_synth_state.voices[i].age = 0;
		m_synth_state.voices[i].envelope.state = END;
		m_synth_state.voices[i].envelope.sustain_level = SUSTAIN_LEVEL;
		m_synth_state.voices[i].envelope.lifetime = 0;
		m_synth_state.voices[i].envelope.initial_lifetime = 0;
		m_synth_state.voices[i].envelope.current_gain = 0;
		m_synth_state.voices[i].pan_l = 32767;
		m_synth_state.voices[i].pan_r = 32767;
	}
	atomic_set(&m_synth_state.active_patch_idx, 0);
	atomic_set(&m_synth_state.active_voices, 0);
	atomic_set(&m_synth_state.peak_voices, 0);
	atomic_set(&m_synth_state.voice_steals, 0);
	atomic_set(&m_synth_state.last_note, SYNTH_NOTE_NONE);
	atomic_set(&m_synth_state.last_velocity, 0);
	atomic_set(&m_synth_state.last_channel, 0);
	load_patch_adsr(0);
	load_patch_unison(0);
	LOG_INF("Synth Engine Initialized");
}

void synth_submit_event(struct synth_event *evt)
{
	/* Ignore failures if queue is full to prevent blocking MIDI UART */
	k_msgq_put(&synth_evt_queue, evt, K_NO_WAIT);
}

static int count_active_voices(void)
{
	int active = 0;

	for (int i = 0; i < MAX_VOICES; i++) {
		if (m_synth_state.voices[i].envelope.state != END) {
			active++;
		}
	}
	return active;
}

static void handle_note_on(uint8_t note, uint8_t velocity, uint8_t patch_idx, uint8_t channel)
{
	if (patch_idx >= ARRAY_SIZE(g_patches)) {
		return;
	}

	atomic_set(&m_synth_state.last_note, (atomic_val_t)note);
	atomic_set(&m_synth_state.last_velocity, (atomic_val_t)velocity);
	atomic_set(&m_synth_state.last_channel, (atomic_val_t)channel);

	const struct patch *p = &g_patches[patch_idx];
	uint8_t unison_count = m_synth_state.active_unison_count;
	int16_t detune_cents = m_synth_state.active_detune_cents;
	uint8_t total_voices_needed = p->layer_count * unison_count;

	if (total_voices_needed == 0) {
		return;
	}

	for (uint8_t l = 0; l < p->layer_count; l++) {
		int shifted_note = (int)note + (int)p->octave_shift[l] * 12;

		if (shifted_note < 0) {
			shifted_note = 0;
		} else if (shifted_note > 127) {
			shifted_note = 127;
		}

		uint32_t base_phase_inc = phase_inc_lut[shifted_note];

		for (uint8_t u = 0; u < unison_count; u++) {
			int voice_to_use = -1;
			int stolen_voice = -1;
			bool needs_reset = false;

			/* Pass 1: find a fully silent (END) slot */
			for (int i = 0; i < MAX_VOICES; i++) {
				if (m_synth_state.voices[i].envelope.state == END) {
					voice_to_use = i;
					m_synth_state.voices[i].envelope.sustain_level =
						m_synth_state.active_sustain_level;
					adsr_trigger_on(&m_synth_state.voices[i].envelope,
							m_synth_state.active_env);
					break;
				}
			}

			/* Pass 2: find the quietest voice in RELEASE */
			if (voice_to_use == -1) {
				int32_t min_gain = 32768;

				for (int i = 0; i < MAX_VOICES; i++) {
					if (m_synth_state.voices[i].envelope.state == RELEASE &&
					    (int32_t)m_synth_state.voices[i].envelope.current_gain < min_gain) {
						min_gain = m_synth_state.voices[i].envelope.current_gain;
						stolen_voice = i;
					}
				}
				if (stolen_voice != -1) {
					voice_to_use = stolen_voice;
					needs_reset = true;
				}
			}

			/* Pass 3: last resort — steal the oldest held note */
			if (voice_to_use == -1) {
				uint32_t oldest_age = 0xFFFFFFFF;

				for (int i = 0; i < MAX_VOICES; i++) {
					if (m_synth_state.voices[i].age <= oldest_age) {
						oldest_age = m_synth_state.voices[i].age;
						stolen_voice = i;
					}
				}
				if (stolen_voice != -1) {
					voice_to_use = stolen_voice;
					needs_reset = true;
				}
			}

			/* Reset envelope state if voice was stolen */
			if (needs_reset && voice_to_use != -1) {
				atomic_inc(&m_synth_state.voice_steals);
				m_synth_state.voices[voice_to_use].envelope.sustain_level =
					m_synth_state.active_sustain_level;
				adsr_trigger_on(&m_synth_state.voices[voice_to_use].envelope,
						m_synth_state.active_env);
			}

			if (voice_to_use != -1) {
				int32_t cents = 0;

				if (unison_count > 1) {
					cents = -detune_cents / 2 +
						(detune_cents * u) / (unison_count - 1);
				}

				uint32_t phase_inc_detuned = (uint32_t)(((uint64_t)base_phase_inc * (1731 + cents)) / 1731);

				q15_t pan_l, pan_r;

				if (unison_count > 1) {
					pan_r = (q15_t)((u * 32767) / (unison_count - 1));
					pan_l = 32767 - pan_r;
				} else {
					pan_l = 32767;
					pan_r = 32767;
				}

				m_synth_state.voices[voice_to_use].note = note;
				m_synth_state.voices[voice_to_use].wave = p->wave[l];
				m_synth_state.voices[voice_to_use].phase_inc = phase_inc_detuned;
				m_synth_state.voices[voice_to_use].phase_acc = 0;
				m_synth_state.voices[voice_to_use].velocity_scale = velocity_lut[velocity & 0x7F];
				m_synth_state.voices[voice_to_use].gate_open = true;
				m_synth_state.voices[voice_to_use].age = ++m_synth_state.note_counter;
				m_synth_state.voices[voice_to_use].pan_l = pan_l;
				m_synth_state.voices[voice_to_use].pan_r = pan_r;

				LOG_INF("Voice On:  Note %d -> Slot %d (Active: %d/%d)",
					note, voice_to_use, count_active_voices(), MAX_VOICES);
			}
		}
	}
}

static void handle_note_off(uint8_t note)
{
	for (int i = 0; i < MAX_VOICES; i++) {
		struct voice_card *v_ptr = &m_synth_state.voices[i];

		if (v_ptr->note == note && v_ptr->envelope.state != END) {
			adsr_trigger_off(&v_ptr->envelope, m_synth_state.active_env);
			LOG_DBG("Voice Off: Note %d -> Slot %d (Active: %d/%d)",
				note, i, count_active_voices(), MAX_VOICES);
		}
		if (v_ptr->envelope.state == END) {
			v_ptr->gate_open = false;
		}
	}
}

static void handle_set_patch(uint8_t patch_idx)
{
	if (patch_idx >= ARRAY_SIZE(g_patches)) {
		return;
	}

	atomic_set(&m_synth_state.active_patch_idx, (atomic_val_t)patch_idx);
	load_patch_adsr((int)patch_idx);
	load_patch_unison((int)patch_idx);

	const struct patch *p = &g_patches[patch_idx];

	/* Propagate new first-layer waveform immediately to active sounding voices */
	for (int i = 0; i < MAX_VOICES; i++) {
		if (m_synth_state.voices[i].envelope.state != END) {
			m_synth_state.voices[i].wave = p->wave[0];
		}
	}
	LOG_INF("Patch -> %s", p->name);
}

static void handle_all_notes_off(void)
{
	for (int i = 0; i < MAX_VOICES; i++) {
		struct voice_card *v_ptr = &m_synth_state.voices[i];

		if (v_ptr->envelope.state != END) {
			adsr_trigger_off(&v_ptr->envelope, m_synth_state.active_env);
		}
		if (v_ptr->envelope.state == END) {
			v_ptr->gate_open = false;
		}
	}
}

static void process_events(void)
{
	struct synth_event evt;

	while (k_msgq_get(&synth_evt_queue, &evt, K_NO_WAIT) == 0) {
		if (evt.type == SYNTH_EVT_NOTE_ON) {
			handle_note_on(evt.note, evt.velocity, evt.patch_idx, evt.channel);
		} else if (evt.type == SYNTH_EVT_NOTE_OFF) {
			handle_note_off(evt.note);
		} else if (evt.type == SYNTH_EVT_SET_PATCH) {
			handle_set_patch(evt.patch_idx);
		} else if (evt.type == SYNTH_EVT_ALL_NOTES_OFF) {
			handle_all_notes_off();
		} else if (evt.type == SYNTH_EVT_SET_ADSR) {
			apply_adsr_cfg(&evt.adsr);
		} else if (evt.type == SYNTH_EVT_SET_UNISON) {
			apply_unison_cfg(&evt.unison);
		}
	}
}

int synth_get_active_patch_idx(void)
{
	return (int)atomic_get(&m_synth_state.active_patch_idx);
}

const struct patch *synth_get_patch(int idx)
{
	if (idx < 0 || idx >= ARRAY_SIZE(g_patches)) {
		return NULL;
	}
	return &g_patches[idx];
}

int synth_get_patch_count(void)
{
	return (int)ARRAY_SIZE(g_patches);
}

void synth_get_stats(struct synth_stats *stats)
{
	if (stats == NULL) {
		return;
	}

	stats->active_voices = (uint32_t)atomic_get(&m_synth_state.active_voices);
	stats->max_voices = (uint32_t)MAX_VOICES;
	stats->peak_voices = (uint32_t)atomic_get(&m_synth_state.peak_voices);
	stats->voice_steals = (uint32_t)atomic_get(&m_synth_state.voice_steals);
	stats->active_patch_idx = (int)atomic_get(&m_synth_state.active_patch_idx);
	stats->last_note = (int)atomic_get(&m_synth_state.last_note);
	stats->last_velocity = (uint8_t)atomic_get(&m_synth_state.last_velocity);
	stats->last_channel = (uint8_t)atomic_get(&m_synth_state.last_channel);
}

void synth_get_adsr(struct synth_adsr_cfg *cfg)
{
	if (cfg == NULL) {
		return;
	}

	cfg->attack_ms = (uint16_t)atomic_get(&m_synth_state.adsr_attack_ms);
	cfg->decay_ms = (uint16_t)atomic_get(&m_synth_state.adsr_decay_ms);
	cfg->sustain_pct = (uint8_t)atomic_get(&m_synth_state.adsr_sustain_pct);
	cfg->release_ms = (uint16_t)atomic_get(&m_synth_state.adsr_release_ms);
}

int synth_get_patch_default_adsr(int idx, struct synth_adsr_cfg *cfg)
{
	if (cfg == NULL || idx < 0 || idx >= (int)ARRAY_SIZE(g_patches)) {
		return -EINVAL;
	}

	const struct patch *p = &g_patches[idx];

	cfg->attack_ms = SAMPLES_TO_MS(p->env.attack);
	cfg->decay_ms = SAMPLES_TO_MS(p->env.decay);
	cfg->sustain_pct = DEFAULT_SUSTAIN_PCT;
	cfg->release_ms = SAMPLES_TO_MS(p->env.release);

	return 0;
}

void synth_get_unison(struct synth_unison_cfg *cfg)
{
	if (cfg == NULL) {
		return;
	}

	cfg->unison_count = (uint8_t)atomic_get(&m_synth_state.unison_count);
	cfg->detune_cents = (int16_t)atomic_get(&m_synth_state.detune_cents);
}

int synth_get_patch_default_unison(int idx, struct synth_unison_cfg *cfg)
{
	if (cfg == NULL || idx < 0 || idx >= (int)ARRAY_SIZE(g_patches)) {
		return -EINVAL;
	}

	const struct patch *p = &g_patches[idx];

	cfg->unison_count = p->unison_count;
	cfg->detune_cents = p->detune_cents;

	return 0;
}

void synth_engine_render_block(int16_t *buffer, uint32_t samples)
{
	/* Process any pending events before rendering the block */
	process_events();

	uint32_t rendered = 0;

	while (rendered < samples) {
		uint32_t chunk = MIN(CONTROL_RATE_PERIOD, samples - rendered);

		/* Process the ADSR values for all voices at the control rate */
		for (int v = 0; v < MAX_VOICES; v++) {
			adsr_process(&m_synth_state.voices[v].envelope,
				     m_synth_state.active_env, chunk, true);
		}

		/* Render audio samples for the current control period */
		for (uint32_t i = 0; i < chunk; i++) {
			int32_t accumulator_l = 0;
			int32_t accumulator_r = 0;
			uint32_t buf_idx = rendered + i;

			for (int v = 0; v < MAX_VOICES; v++) {
				struct voice_card *v_ptr = &m_synth_state.voices[v];

				if (v_ptr->envelope.state != END) {
					uint16_t lut_idx = (uint16_t)(v_ptr->phase_acc >> WAVE_LUT_SHIFT);
					q15_t raw_sample = wave_table[v_ptr->wave][lut_idx];

					v_ptr->phase_acc += v_ptr->phase_inc;

					int32_t sample_vol = (v_ptr->velocity_scale * v_ptr->envelope.current_gain) >> 15;
					int32_t mono_sample = ((int32_t)raw_sample * sample_vol) >> 15;

					accumulator_l += (mono_sample * v_ptr->pan_l) >> 15;
					accumulator_r += (mono_sample * v_ptr->pan_r) >> 15;
				} else {
					v_ptr->phase_acc = 0;
				}
			}

			/* Clamp the stereo channels and write to interleaved buffer */
			buffer[buf_idx * 2] = (q15_t)CLAMP(accumulator_l >> MIXER_SHIFT, -32768, 32767);
			buffer[buf_idx * 2 + 1] = (q15_t)CLAMP(accumulator_r >> MIXER_SHIFT, -32768, 32767);
		}

		rendered += chunk;
	}

	/* Update lock-free active and peak voice telemetry */
	int active = count_active_voices();

	atomic_set(&m_synth_state.active_voices, (atomic_val_t)active);
	if (active > (int)atomic_get(&m_synth_state.peak_voices)) {
		atomic_set(&m_synth_state.peak_voices, (atomic_val_t)active);
	}
}

/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ui_display.c
 * @brief LVGL hardware-synthesizer touchscreen interface for Zephyrphonic.
 *
 * Renders a three-screen 480x320 control and telemetry interface on the NXP
 * LCD-PAR-S035 display with GT911 capacitive touch input:
 * - Screen 1 (Main): Oscillator waveform preview, MIDI RX channel selector,
 *   7-patch illuminated pad grid, and 32-segment LED voice activity meter.
 * - Screen 2 (ADSR): Interactive 5-point ADSR envelope curve with vertical
 *   phase guides, draggable Attack/Sustain/Release handles, and patch reset.
 * - Screen 3 (Voice): Illuminated 1x-4x unison pads and a touch rotary arc
 *   knob for detune spread (0..50 cents) with fine-step buttons.
 *
 * Runs in a low-priority thread so UI rendering cannot preempt the real-time
 * I2S audio or MIDI UART threads.
 *
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-12
 */

#include <stdio.h>
#include <stdint.h>
#include <stdbool.h>
#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/display.h>
#include <zephyr/logging/log.h>
#include <zephyr/midi1/note.h>
#include <lvgl.h>
#include "synth_engine.h"
#include "midi_handler.h"
#include "usb_midi.h"
#include "ui_display.h"

LOG_MODULE_DECLARE(midi_synth, CONFIG_LOG_DEFAULT_LEVEL);

/** @brief LVGL UI thread stack size in bytes. */
#define UI_THREAD_STACK_SIZE 8192U

/** @brief LVGL UI thread priority (lower than audio and MIDI threads). */
#define UI_THREAD_PRIORITY 5

/** @brief LVGL timer handler period in milliseconds. */
#define UI_TICK_PERIOD_MS 20U

/** @brief Number of UI ticks between synthesizer telemetry refreshes. */
#define UI_STATS_DIVIDER 5U

/** @brief Maximum number of patch selector buttons supported on screen. */
#define UI_MAX_PATCH_BUTTONS 12U

/** @brief Number of LED segments in the polyphony meter. */
#define UI_VOICE_LED_COUNT 32U

/** @brief Number of points in the oscillator waveform preview polyline. */
#define UI_WAVE_PREVIEW_PTS 33U

/** @brief Text formatting buffer lengths. */
#define UI_NOTE_STR_LEN 8U
#define UI_TEXT_BUF_LEN 64U

/** @brief Colour palette (RGB888 hex values). */
#define UI_COLOR_BG           0x0B0F17U
#define UI_COLOR_TOPBAR       0x0F1521U
#define UI_COLOR_PANEL        0x151D2BU
#define UI_COLOR_OLED_BG      0x090E16U
#define UI_COLOR_OLED_BORDER  0x1F354DU
#define UI_COLOR_GRID         0x1F2B3EU
#define UI_COLOR_BORDER       0x263248U
#define UI_COLOR_PAD_IDLE     0x1E293BU
#define UI_COLOR_PAD_ACTIVE   0x0A3244U
#define UI_COLOR_CYAN         0x00D4FFU
#define UI_COLOR_CYAN_DIM     0x0E7490U
#define UI_COLOR_AMBER        0xF59E0BU
#define UI_COLOR_EMERALD      0x10B981U
#define UI_COLOR_CORAL        0xEF4444U
#define UI_COLOR_LED_OFF      0x1E293BU
#define UI_COLOR_TEXT_MAIN    0xF1F5F9U
#define UI_COLOR_TEXT_BRIGHT  0xE0F7FFU
#define UI_COLOR_TEXT_MUTED   0x94A3B8U
#define UI_COLOR_TEXT_DIM     0x64748BU
#define UI_COLOR_TEXT_DARK    0x071018U

/** @brief Layout dimensions for 480x320 landscape screen. */
#define UI_SCREEN_W           480
#define UI_SCREEN_PAD         8
#define UI_CARD_WIDTH         464
#define UI_TOPBAR_H           38

/** @brief Main screen layout dimensions. */
#define UI_TOP_ROW_Y          44
#define UI_TOP_ROW_H          68
#define UI_WAVE_CARD_W        156
#define UI_MIDI_CARD_X        170
#define UI_MIDI_CARD_W        302
#define UI_PATCH_CARD_Y       118
#define UI_PATCH_CARD_H       106
#define UI_STATS_CARD_Y       230
#define UI_STATS_CARD_H       84

/** @brief Waveform preview geometry inside OLED box. */
#define UI_WAVE_X_START       8
#define UI_WAVE_X_END         136
#define UI_WAVE_Y_MID         27
#define UI_WAVE_Y_AMP         19

/** @brief ADSR curve screen layout dimensions. */
#define UI_ADSR_CARD_Y        44
#define UI_ADSR_CARD_H        224
#define UI_ADSR_GRAPH_X       2
#define UI_ADSR_GRAPH_Y       28
#define UI_ADSR_GRAPH_W       448
#define UI_ADSR_GRAPH_H       156
#define UI_ADSR_PAD_X         20
#define UI_ADSR_Y_TOP         16
#define UI_ADSR_Y_BOT         134
#define UI_ADSR_W_ATTACK      110
#define UI_ADSR_W_DECAY       110
#define UI_ADSR_W_SUSTAIN     68
#define UI_ADSR_W_RELEASE     120
#define UI_ADSR_HANDLE_SIZE   22
#define UI_ADSR_HANDLE_HALF   (UI_ADSR_HANDLE_SIZE / 2)
#define UI_ADSR_NUM_POINTS    5U
#define UI_ADSR_GRID_LINES    3U
#define UI_ADSR_PHASE_LINES   3U
#define UI_FOOT_Y             274
#define UI_FOOT_H             38

/** @brief Voice (Unison & Detune) screen layout dimensions. */
#define UI_VOICE_CARD_Y       44
#define UI_VOICE_CARD_H       224
#define UI_UNISON_CARD_W      228
#define UI_DETUNE_CARD_X      242
#define UI_DETUNE_CARD_W      230

/** @brief Screen identifiers for top navigation bar. */
enum ui_screen_id {
	UI_SCR_MAIN = 0,
	UI_SCR_ADSR,
	UI_SCR_VOICE,
};

/** @brief Active ADSR drag handle selector. */
enum ui_adsr_handle {
	UI_ADSR_HANDLE_NONE = 0,
	UI_ADSR_HANDLE_ATTACK,
	UI_ADSR_HANDLE_DECAY_SUSTAIN,
	UI_ADSR_HANDLE_RELEASE,
};

/**
 * @brief Encapsulated LVGL widget handles and cached telemetry state.
 */
struct ui_ctx {
	const struct device *display_dev;

	/* Screens */
	lv_obj_t *scr_main;
	lv_obj_t *scr_adsr;
	lv_obj_t *scr_voice;

	/* Shared MIDI activity LEDs and USB badges (one per screen topbar) */
	lv_obj_t *midi_leds[3];
	lv_obj_t *usb_lbls[3];

	/* Screen 1 (Main) widgets */
	lv_obj_t *wave_line_main;
	lv_obj_t *wave_line_sub;
	lv_point_precise_t wave_axis_pts[2];
	lv_point_precise_t wave_pts_main[UI_WAVE_PREVIEW_PTS];
	lv_point_precise_t wave_pts_sub[UI_WAVE_PREVIEW_PTS];
	lv_obj_t *midi_ch_lbl;
	lv_obj_t *omni_btn;
	lv_obj_t *patch_btns[UI_MAX_PATCH_BUTTONS];
	lv_obj_t *patch_lbls[UI_MAX_PATCH_BUTTONS];
	int patch_count;
	lv_obj_t *voices_lbl;
	lv_obj_t *peak_steals_lbl;
	lv_obj_t *voice_leds[UI_VOICE_LED_COUNT];
	lv_obj_t *last_note_lbl;
	lv_obj_t *patch_info_lbl;

	/* Screen 2 (ADSR Curve) widgets */
	lv_obj_t *adsr_title_lbl;
	lv_obj_t *adsr_graph;
	lv_obj_t *adsr_line;
	lv_obj_t *adsr_phase_lines[UI_ADSR_PHASE_LINES];
	lv_point_precise_t adsr_pts[UI_ADSR_NUM_POINTS];
	lv_point_precise_t grid_pts[UI_ADSR_GRID_LINES][2];
	lv_point_precise_t phase_pts[UI_ADSR_PHASE_LINES][2];
	lv_obj_t *handle_attack;
	lv_obj_t *handle_decay_sustain;
	lv_obj_t *handle_release;
	lv_obj_t *adsr_readout_lbl;
	lv_obj_t *adsr_voices_lbl;
	lv_obj_t *adsr_note_lbl;
	enum ui_adsr_handle active_handle;

	/* Screen 3 (Voice / Unison & Detune) widgets */
	lv_obj_t *unison_btns[PATCH_MAX_UNISON];
	lv_obj_t *unison_lbls[PATCH_MAX_UNISON];
	lv_obj_t *poly_info_lbl;
	lv_obj_t *poly_sub_lbl;
	lv_obj_t *detune_arc;
	lv_obj_t *detune_val_lbl;
	lv_obj_t *detune_sub_lbl;
	lv_obj_t *voice_voices_lbl;
	lv_obj_t *voice_note_lbl;

	/* Cached values to avoid redundant LVGL redraws */
	uint8_t cached_midi_ch;
	int cached_patch_idx;
	uint32_t cached_active_voices;
	uint32_t cached_peak_voices;
	uint32_t cached_voice_steals;
	int cached_last_note;
	uint8_t cached_last_velocity;
	uint8_t cached_last_channel;
	uint8_t midi_led_hold;
	bool cached_usb_ready;
	struct synth_adsr_cfg cached_adsr;
	struct synth_unison_cfg cached_unison;
	bool cache_valid;
};

static struct ui_ctx m_ui;

/* Forward declarations for navigation callbacks */
static void nav_to_main_cb(lv_event_t *e);
static void nav_to_adsr_cb(lv_event_t *e);
static void nav_to_voice_cb(lv_event_t *e);

static void style_card_rect(lv_obj_t *obj, int32_t x, int32_t y, int32_t w, int32_t h)
{
	lv_obj_set_pos(obj, x, y);
	lv_obj_set_size(obj, w, h);
	lv_obj_set_style_bg_color(obj, lv_color_hex(UI_COLOR_PANEL), 0);
	lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(obj, lv_color_hex(UI_COLOR_BORDER), 0);
	lv_obj_set_style_border_width(obj, 1, 0);
	lv_obj_set_style_radius(obj, 8, 0);
	lv_obj_set_style_pad_all(obj, 6, 0);
	lv_obj_set_scrollable(obj, false);
}

static void style_pad(lv_obj_t *btn, lv_obj_t *lbl, bool active)
{
	if (active) {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PAD_ACTIVE), 0);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_CYAN), 0);
		lv_obj_set_style_border_width(btn, 2, 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_BRIGHT), 0);
	} else {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PAD_IDLE), 0);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_BORDER), 0);
		lv_obj_set_style_border_width(btn, 1, 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	}
}

static lv_obj_t *create_tab_btn(lv_obj_t *bar, int32_t x, int32_t w,
				const char *text, bool active,
				lv_event_cb_t cb, struct ui_ctx *ctx)
{
	lv_obj_t *btn = lv_button_create(bar);
	lv_obj_t *lbl = lv_label_create(btn);

	lv_obj_set_pos(btn, x, 4);
	lv_obj_set_size(btn, w, 30);
	lv_obj_set_style_radius(btn, 5, 0);
	lv_obj_set_style_pad_all(btn, 0, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ctx);

	if (active) {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_PAD_ACTIVE), 0);
		lv_obj_set_style_border_color(btn, lv_color_hex(UI_COLOR_CYAN), 0);
		lv_obj_set_style_border_side(btn, LV_BORDER_SIDE_BOTTOM, 0);
		lv_obj_set_style_border_width(btn, 3, 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_CYAN), 0);
	} else {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_TOPBAR), 0);
		lv_obj_set_style_border_width(btn, 0, 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	}

	lv_label_set_text(lbl, text);
	lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(lbl);

	return btn;
}

static void build_topbar(lv_obj_t *scr, struct ui_ctx *ctx, enum ui_screen_id active_scr)
{
	lv_obj_t *bar = lv_obj_create(scr);
	lv_obj_t *led;
	lv_obj_t *title_lbl;
	lv_obj_t *info_lbl;
	char buf[UI_TEXT_BUF_LEN];

	lv_obj_set_pos(bar, 0, 0);
	lv_obj_set_size(bar, UI_SCREEN_W, UI_TOPBAR_H);
	lv_obj_set_style_bg_color(bar, lv_color_hex(UI_COLOR_TOPBAR), 0);
	lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(bar, lv_color_hex(UI_COLOR_BORDER), 0);
	lv_obj_set_style_border_side(bar, LV_BORDER_SIDE_BOTTOM, 0);
	lv_obj_set_style_border_width(bar, 1, 0);
	lv_obj_set_style_radius(bar, 0, 0);
	lv_obj_set_style_pad_all(bar, 0, 0);
	lv_obj_set_scrollable(bar, false);

	/* Live MIDI activity LED */
	led = lv_obj_create(bar);
	lv_obj_set_pos(led, 10, 14);
	lv_obj_set_size(led, 10, 10);
	lv_obj_set_style_radius(led, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(led, lv_color_hex(UI_COLOR_LED_OFF), 0);
	lv_obj_set_style_bg_opa(led, LV_OPA_COVER, 0);
	lv_obj_set_style_border_width(led, 0, 0);
	lv_obj_set_scrollable(led, false);
	lv_obj_set_clickable(led, false);
	ctx->midi_leds[active_scr] = led;

	title_lbl = lv_label_create(bar);
	lv_label_set_text(title_lbl, "Zephyrphonic");
	lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_18, 0);
	lv_obj_set_style_text_color(title_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(title_lbl, 26, 8);

	info_lbl = lv_label_create(bar);
	snprintf(buf, sizeof(buf), "%uk|%uV",
		 CONFIG_AUDIO_SAMPLE_RATE / 1000U, CONFIG_VOICECARD_VOICES);
	lv_label_set_text(info_lbl, buf);
	lv_obj_set_style_text_font(info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(info_lbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	lv_obj_set_pos(info_lbl, 156, 11);

	/* USB MIDI host connection badge */
	ctx->usb_lbls[active_scr] = lv_label_create(bar);
	lv_label_set_text(ctx->usb_lbls[active_scr], "USB");
	lv_obj_set_style_text_font(ctx->usb_lbls[active_scr], &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->usb_lbls[active_scr],
				    lv_color_hex(UI_COLOR_LED_OFF), 0);
	lv_obj_set_pos(ctx->usb_lbls[active_scr], 212, 11);

	(void)create_tab_btn(bar, 248, 70, "MAIN", active_scr == UI_SCR_MAIN,
			     nav_to_main_cb, ctx);
	(void)create_tab_btn(bar, 322, 70, "ADSR", active_scr == UI_SCR_ADSR,
			     nav_to_adsr_cb, ctx);
	(void)create_tab_btn(bar, 396, 76, "VOICE", active_scr == UI_SCR_VOICE,
			     nav_to_voice_cb, ctx);
}

static void set_usb_badges(struct ui_ctx *ctx, bool ready)
{
	uint32_t col = UI_COLOR_LED_OFF;

	if (ready) {
		col = UI_COLOR_CYAN;
	}

	for (int i = 0; i < 3; i++) {
		if (ctx->usb_lbls[i] != NULL) {
			lv_obj_set_style_text_color(ctx->usb_lbls[i], lv_color_hex(col), 0);
		}
	}
}

static void set_midi_leds(struct ui_ctx *ctx, bool lit)
{
	uint32_t col = UI_COLOR_LED_OFF;

	if (lit) {
		col = UI_COLOR_EMERALD;
	}

	for (int i = 0; i < 3; i++) {
		if (ctx->midi_leds[i] != NULL) {
			lv_obj_set_style_bg_color(ctx->midi_leds[i], lv_color_hex(col), 0);
		}
	}
}

static int32_t sample_wave_preview(enum synth_wave wave, uint32_t phase_idx, uint32_t period)
{
	/* Returns signed value in [-UI_WAVE_Y_AMP .. +UI_WAVE_Y_AMP] */
	uint32_t pos = phase_idx % period;
	uint32_t half = period / 2U;
	uint32_t quarter = period / 4U;

	if (wave == SYNTH_WAVE_SAW) {
		return (int32_t)UI_WAVE_Y_AMP -
		       (int32_t)((pos * (uint32_t)(2 * UI_WAVE_Y_AMP)) / period);
	} else if (wave == SYNTH_WAVE_SQUARE) {
		if (pos < half) {
			return -UI_WAVE_Y_AMP;
		} else {
			return UI_WAVE_Y_AMP;
		}
	} else if (wave == SYNTH_WAVE_TRI) {
		if (pos < quarter) {
			return -((int32_t)((pos * (uint32_t)UI_WAVE_Y_AMP) / quarter));
		} else if (pos < (3U * quarter)) {
			return -UI_WAVE_Y_AMP +
			       (int32_t)(((pos - quarter) * (uint32_t)(2 * UI_WAVE_Y_AMP)) / half);
		} else {
			return UI_WAVE_Y_AMP -
			       (int32_t)(((pos - (3U * quarter)) * (uint32_t)UI_WAVE_Y_AMP) /
					 quarter);
		}
	}

	/* Piecewise-smooth sine approximation (16-step lookup per cycle) */
	static const int8_t sine16[16] = {
		0, 7, 13, 18, 19, 18, 13, 7,
		0, -7, -13, -18, -19, -18, -13, -7
	};
	uint32_t idx = (pos * 16U) / period;

	return -((int32_t)sine16[idx & 15U]);
}

static void update_waveform_preview(struct ui_ctx *ctx, int patch_idx, uint8_t unison_count)
{
	const struct patch *p = synth_get_patch(patch_idx);
	enum synth_wave primary = SYNTH_WAVE_SAW;
	enum synth_wave secondary = SYNTH_WAVE_SINE;
	bool show_sub = false;
	uint32_t period = 16U;
	int32_t span_x = UI_WAVE_X_END - UI_WAVE_X_START;

	if (p != NULL) {
		primary = p->wave[0];
		if (p->layer_count > 1U) {
			secondary = p->wave[1];
			show_sub = true;
		} else if (unison_count > 1U) {
			secondary = primary;
			show_sub = true;
		}
	}

	for (uint32_t i = 0U; i < UI_WAVE_PREVIEW_PTS; i++) {
		int32_t x = UI_WAVE_X_START + (int32_t)((i * (uint32_t)span_x) /
							(UI_WAVE_PREVIEW_PTS - 1U));
		int32_t dy = sample_wave_preview(primary, i, period);

		ctx->wave_pts_main[i].x = x;
		ctx->wave_pts_main[i].y = UI_WAVE_Y_MID + dy;

		if (show_sub) {
			uint32_t sub_period = period;
			uint32_t sub_phase = i + 2U;

			if (p != NULL && p->layer_count > 1U) {
				sub_period = period * 2U;
				sub_phase = i;
			}
			ctx->wave_pts_sub[i].x = x;
			ctx->wave_pts_sub[i].y = UI_WAVE_Y_MID +
						 sample_wave_preview(secondary, sub_phase,
								     sub_period);
		}
	}

	lv_line_set_points(ctx->wave_line_main, ctx->wave_pts_main, UI_WAVE_PREVIEW_PTS);

	if (show_sub) {
		lv_line_set_points(ctx->wave_line_sub, ctx->wave_pts_sub, UI_WAVE_PREVIEW_PTS);
		lv_obj_set_style_line_opa(ctx->wave_line_sub, LV_OPA_70, 0);
	} else {
		lv_obj_set_style_line_opa(ctx->wave_line_sub, LV_OPA_TRANSP, 0);
	}
}

static void update_voice_leds(struct ui_ctx *ctx, uint32_t active_voices, uint32_t max_voices)
{
	uint32_t lit_count = 0U;

	if (max_voices > 0U) {
		lit_count = (active_voices * UI_VOICE_LED_COUNT) / max_voices;
		if (active_voices > 0U && lit_count == 0U) {
			lit_count = 1U;
		}
	}

	for (uint32_t i = 0U; i < UI_VOICE_LED_COUNT; i++) {
		uint32_t col = UI_COLOR_LED_OFF;

		if (i < lit_count) {
			if (i < 16U) {
				col = UI_COLOR_EMERALD;
			} else if (i < 24U) {
				col = UI_COLOR_CYAN;
			} else if (i < 29U) {
				col = UI_COLOR_AMBER;
			} else {
				col = UI_COLOR_CORAL;
			}
		}
		lv_obj_set_style_bg_color(ctx->voice_leds[i], lv_color_hex(col), 0);
	}
}

static lv_obj_t *create_adsr_handle(lv_obj_t *parent, const char *tag)
{
	lv_obj_t *h = lv_obj_create(parent);
	lv_obj_t *lbl = lv_label_create(h);

	lv_obj_set_size(h, UI_ADSR_HANDLE_SIZE, UI_ADSR_HANDLE_SIZE);
	lv_obj_set_style_radius(h, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(h, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_set_style_bg_opa(h, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(h, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_style_border_width(h, 2, 0);
	lv_obj_set_style_pad_all(h, 0, 0);
	lv_obj_set_scrollable(h, false);
	lv_obj_set_clickable(h, false);

	lv_label_set_text(lbl, tag);
	lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_DARK), 0);
	lv_obj_center(lbl);

	return h;
}

static void style_adsr_handles(struct ui_ctx *ctx)
{
	uint32_t col_a = UI_COLOR_CYAN;
	uint32_t col_ds = UI_COLOR_CYAN;
	uint32_t col_r = UI_COLOR_CYAN;

	if (ctx->active_handle == UI_ADSR_HANDLE_ATTACK) {
		col_a = UI_COLOR_AMBER;
	} else if (ctx->active_handle == UI_ADSR_HANDLE_DECAY_SUSTAIN) {
		col_ds = UI_COLOR_AMBER;
	} else if (ctx->active_handle == UI_ADSR_HANDLE_RELEASE) {
		col_r = UI_COLOR_AMBER;
	}

	lv_obj_set_style_bg_color(ctx->handle_attack, lv_color_hex(col_a), 0);
	lv_obj_set_style_bg_color(ctx->handle_decay_sustain, lv_color_hex(col_ds), 0);
	lv_obj_set_style_bg_color(ctx->handle_release, lv_color_hex(col_r), 0);
}

static void update_midi_channel_ui(struct ui_ctx *ctx, uint8_t channel)
{
	char buf[UI_TEXT_BUF_LEN];
	lv_obj_t *omni_lbl;

	if (channel == MIDI_CHANNEL_OMNI) {
		lv_label_set_text(ctx->midi_ch_lbl, "OMNI");
	} else {
		snprintf(buf, sizeof(buf), "CH %2u", channel);
		lv_label_set_text(ctx->midi_ch_lbl, buf);
	}

	omni_lbl = lv_obj_get_child(ctx->omni_btn, 0);
	if (omni_lbl != NULL) {
		style_pad(ctx->omni_btn, omni_lbl, channel == MIDI_CHANNEL_OMNI);
	}

	ctx->cached_midi_ch = channel;
}

static void update_adsr_curve_ui(struct ui_ctx *ctx, const struct synth_adsr_cfg *cfg)
{
	char buf[UI_TEXT_BUF_LEN];
	int32_t x0 = UI_ADSR_PAD_X;
	int32_t x1 = x0 + (((int32_t)cfg->attack_ms * UI_ADSR_W_ATTACK) /
			   (int32_t)SYNTH_ADSR_ATTACK_MAX_MS);
	int32_t x2 = x1 + (((int32_t)cfg->decay_ms * UI_ADSR_W_DECAY) /
			   (int32_t)SYNTH_ADSR_DECAY_MAX_MS);
	int32_t x3 = x2 + UI_ADSR_W_SUSTAIN;
	int32_t x4 = x3 + (((int32_t)cfg->release_ms * UI_ADSR_W_RELEASE) /
			   (int32_t)SYNTH_ADSR_RELEASE_MAX_MS);
	int32_t y_span = UI_ADSR_Y_BOT - UI_ADSR_Y_TOP;
	int32_t y_sus = UI_ADSR_Y_BOT - (((int32_t)cfg->sustain_pct * y_span) /
					 (int32_t)SYNTH_ADSR_SUSTAIN_MAX_PCT);
	int32_t phase_x[UI_ADSR_PHASE_LINES] = { x1, x2, x3 };

	ctx->adsr_pts[0].x = x0;
	ctx->adsr_pts[0].y = UI_ADSR_Y_BOT;
	ctx->adsr_pts[1].x = x1;
	ctx->adsr_pts[1].y = UI_ADSR_Y_TOP;
	ctx->adsr_pts[2].x = x2;
	ctx->adsr_pts[2].y = y_sus;
	ctx->adsr_pts[3].x = x3;
	ctx->adsr_pts[3].y = y_sus;
	ctx->adsr_pts[4].x = x4;
	ctx->adsr_pts[4].y = UI_ADSR_Y_BOT;

	lv_line_set_points(ctx->adsr_line, ctx->adsr_pts, UI_ADSR_NUM_POINTS);

	for (uint32_t i = 0U; i < UI_ADSR_PHASE_LINES; i++) {
		ctx->phase_pts[i][0].x = phase_x[i];
		ctx->phase_pts[i][0].y = UI_ADSR_Y_TOP;
		ctx->phase_pts[i][1].x = phase_x[i];
		ctx->phase_pts[i][1].y = UI_ADSR_Y_BOT;
		lv_line_set_points(ctx->adsr_phase_lines[i], ctx->phase_pts[i], 2U);
	}

	lv_obj_set_pos(ctx->handle_attack, x1 - UI_ADSR_HANDLE_HALF,
		       UI_ADSR_Y_TOP - UI_ADSR_HANDLE_HALF);
	lv_obj_set_pos(ctx->handle_decay_sustain, x2 - UI_ADSR_HANDLE_HALF,
		       y_sus - UI_ADSR_HANDLE_HALF);
	lv_obj_set_pos(ctx->handle_release, x4 - UI_ADSR_HANDLE_HALF,
		       UI_ADSR_Y_BOT - UI_ADSR_HANDLE_HALF);

	snprintf(buf, sizeof(buf), "A: %u ms   D: %u ms   S: %u %%   R: %u ms",
		 cfg->attack_ms, cfg->decay_ms, cfg->sustain_pct, cfg->release_ms);
	lv_label_set_text(ctx->adsr_readout_lbl, buf);

	ctx->cached_adsr = *cfg;
}

static void update_patch_summary_lbl(struct ui_ctx *ctx, int active_idx,
				     uint8_t unison_count)
{
	char buf[UI_TEXT_BUF_LEN];
	const struct patch *p = synth_get_patch(active_idx);

	if (p != NULL) {
		snprintf(buf, sizeof(buf), "%s  %uL x %uU",
			 p->name, p->layer_count, unison_count);
		lv_label_set_text(ctx->patch_info_lbl, buf);
	}
}

static void update_unison_ui(struct ui_ctx *ctx, const struct synth_unison_cfg *cfg,
			     int active_idx)
{
	char buf[UI_TEXT_BUF_LEN];
	const struct patch *p = synth_get_patch(active_idx);
	uint8_t layers = 1U;
	uint32_t voices_per_note;
	uint32_t polyphony;

	if (p != NULL && p->layer_count > 0U) {
		layers = p->layer_count;
	}

	for (uint8_t i = 0U; i < PATCH_MAX_UNISON; i++) {
		style_pad(ctx->unison_btns[i], ctx->unison_lbls[i],
			  (i + 1U) == cfg->unison_count);
	}

	voices_per_note = (uint32_t)layers * (uint32_t)cfg->unison_count;
	if (voices_per_note > 0U) {
		polyphony = CONFIG_VOICECARD_VOICES / voices_per_note;
	} else {
		polyphony = CONFIG_VOICECARD_VOICES;
	}

	snprintf(buf, sizeof(buf), "Polyphony: %u notes", polyphony);
	lv_label_set_text(ctx->poly_info_lbl, buf);

	snprintf(buf, sizeof(buf), "%u layer x %u unison", layers, cfg->unison_count);
	lv_label_set_text(ctx->poly_sub_lbl, buf);

	lv_arc_set_value(ctx->detune_arc, (int32_t)cfg->detune_cents);
	snprintf(buf, sizeof(buf), "%dc", cfg->detune_cents);
	lv_label_set_text(ctx->detune_val_lbl, buf);

	if (cfg->unison_count <= 1U) {
		lv_label_set_text(ctx->detune_sub_lbl, "1x (BYPASS)");
		lv_obj_set_style_text_color(ctx->detune_val_lbl,
					    lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	} else {
		lv_label_set_text(ctx->detune_sub_lbl, "CENTS");
		lv_obj_set_style_text_color(ctx->detune_val_lbl,
					    lv_color_hex(UI_COLOR_CYAN), 0);
	}

	update_patch_summary_lbl(ctx, active_idx, cfg->unison_count);
	update_waveform_preview(ctx, active_idx, cfg->unison_count);
	ctx->cached_unison = *cfg;
}

static void update_patch_ui(struct ui_ctx *ctx, int active_idx)
{
	char buf[UI_TEXT_BUF_LEN];
	const struct patch *p;

	for (int i = 0; i < ctx->patch_count; i++) {
		style_pad(ctx->patch_btns[i], ctx->patch_lbls[i], i == active_idx);
	}

	p = synth_get_patch(active_idx);
	if (p != NULL) {
		snprintf(buf, sizeof(buf), "ENVELOPE  -  %s", p->name);
		lv_label_set_text(ctx->adsr_title_lbl, buf);
	}

	update_patch_summary_lbl(ctx, active_idx, ctx->cached_unison.unison_count);
	update_waveform_preview(ctx, active_idx, ctx->cached_unison.unison_count);
	ctx->cached_patch_idx = active_idx;
}

static void nav_to_main_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);

	ctx->active_handle = UI_ADSR_HANDLE_NONE;
	lv_screen_load(ctx->scr_main);
}

static void nav_to_adsr_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_adsr_cfg cfg;

	ctx->active_handle = UI_ADSR_HANDLE_NONE;
	style_adsr_handles(ctx);
	synth_get_adsr(&cfg);
	update_adsr_curve_ui(ctx, &cfg);
	lv_screen_load(ctx->scr_adsr);
}

static void nav_to_voice_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg;

	ctx->active_handle = UI_ADSR_HANDLE_NONE;
	synth_get_unison(&cfg);
	update_unison_ui(ctx, &cfg, synth_get_active_patch_idx());
	lv_screen_load(ctx->scr_voice);
}

static int32_t dist_sq(int32_t x1, int32_t y1, int32_t x2, int32_t y2)
{
	int32_t dx = x1 - x2;
	int32_t dy = y1 - y2;

	return (dx * dx) + (dy * dy);
}

static void adsr_graph_touch_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	lv_event_code_t code = lv_event_get_code(e);
	lv_indev_t *indev;
	lv_point_t pt;
	lv_area_t area;
	int32_t lx;
	int32_t ly;
	struct synth_adsr_cfg cfg;
	struct synth_event evt;

	if (code == LV_EVENT_RELEASED || code == LV_EVENT_PRESS_LOST) {
		ctx->active_handle = UI_ADSR_HANDLE_NONE;
		style_adsr_handles(ctx);
		return;
	}

	indev = lv_indev_active();
	if (indev == NULL) {
		return;
	}

	lv_indev_get_point(indev, &pt);
	lv_obj_get_coords(ctx->adsr_graph, &area);
	lx = pt.x - area.x1;
	ly = pt.y - area.y1;

	if (code == LV_EVENT_PRESSED) {
		int32_t da = dist_sq(lx, ly, (int32_t)ctx->adsr_pts[1].x,
				     (int32_t)ctx->adsr_pts[1].y);
		int32_t dds = dist_sq(lx, ly, (int32_t)ctx->adsr_pts[2].x,
				      (int32_t)ctx->adsr_pts[2].y);
		int32_t dr = dist_sq(lx, ly, (int32_t)ctx->adsr_pts[4].x,
				     (int32_t)ctx->adsr_pts[4].y);

		if (da <= dds && da <= dr) {
			ctx->active_handle = UI_ADSR_HANDLE_ATTACK;
		} else if (dds <= dr) {
			ctx->active_handle = UI_ADSR_HANDLE_DECAY_SUSTAIN;
		} else {
			ctx->active_handle = UI_ADSR_HANDLE_RELEASE;
		}
		style_adsr_handles(ctx);
	}

	if (ctx->active_handle == UI_ADSR_HANDLE_NONE) {
		return;
	}

	cfg = ctx->cached_adsr;

	if (ctx->active_handle == UI_ADSR_HANDLE_ATTACK) {
		int32_t dx = CLAMP(lx - UI_ADSR_PAD_X, 0, UI_ADSR_W_ATTACK);

		cfg.attack_ms = (uint16_t)((dx * (int32_t)SYNTH_ADSR_ATTACK_MAX_MS) /
					   UI_ADSR_W_ATTACK);
	} else if (ctx->active_handle == UI_ADSR_HANDLE_DECAY_SUSTAIN) {
		int32_t x_a = (int32_t)ctx->adsr_pts[1].x;
		int32_t dx = CLAMP(lx - x_a, 0, UI_ADSR_W_DECAY);
		int32_t y_span = UI_ADSR_Y_BOT - UI_ADSR_Y_TOP;
		int32_t clamped_y = CLAMP(ly, UI_ADSR_Y_TOP, UI_ADSR_Y_BOT);

		cfg.decay_ms = (uint16_t)((dx * (int32_t)SYNTH_ADSR_DECAY_MAX_MS) /
					  UI_ADSR_W_DECAY);
		cfg.sustain_pct = (uint8_t)(((UI_ADSR_Y_BOT - clamped_y) *
					     (int32_t)SYNTH_ADSR_SUSTAIN_MAX_PCT) /
					    y_span);
	} else if (ctx->active_handle == UI_ADSR_HANDLE_RELEASE) {
		int32_t x_s_end = (int32_t)ctx->adsr_pts[3].x;
		int32_t dx = CLAMP(lx - x_s_end, 0, UI_ADSR_W_RELEASE);

		cfg.release_ms = (uint16_t)((dx * (int32_t)SYNTH_ADSR_RELEASE_MAX_MS) /
					    UI_ADSR_W_RELEASE);
	}

	evt.type = SYNTH_EVT_SET_ADSR;
	evt.patch_idx = 0U;
	evt.channel = 0U;
	evt.note = 0U;
	evt.velocity = 0U;
	evt.adsr = cfg;
	synth_submit_event(&evt);
	update_adsr_curve_ui(ctx, &cfg);
}

static void adsr_reset_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_event evt;
	int patch_idx = synth_get_active_patch_idx();

	if (synth_get_patch_default_adsr(patch_idx, &evt.adsr) == 0) {
		evt.type = SYNTH_EVT_SET_ADSR;
		evt.patch_idx = (uint8_t)patch_idx;
		evt.channel = 0U;
		evt.note = 0U;
		evt.velocity = 0U;
		synth_submit_event(&evt);
		update_adsr_curve_ui(ctx, &evt.adsr);
	}
}

static void submit_unison(struct ui_ctx *ctx, const struct synth_unison_cfg *cfg)
{
	struct synth_event evt;

	evt.type = SYNTH_EVT_SET_UNISON;
	evt.patch_idx = 0U;
	evt.channel = 0U;
	evt.note = 0U;
	evt.velocity = 0U;
	evt.unison = *cfg;
	synth_submit_event(&evt);
	update_unison_ui(ctx, cfg, synth_get_active_patch_idx());
}

static void unison_btn_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	lv_obj_t *target = lv_event_get_target(e);
	struct synth_unison_cfg cfg = ctx->cached_unison;

	for (uint8_t i = 0U; i < PATCH_MAX_UNISON; i++) {
		if (ctx->unison_btns[i] == target) {
			cfg.unison_count = (uint8_t)(i + 1U);
			submit_unison(ctx, &cfg);
			break;
		}
	}
}

static void detune_arc_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg = ctx->cached_unison;

	cfg.detune_cents = (int16_t)lv_arc_get_value(ctx->detune_arc);
	submit_unison(ctx, &cfg);
}

static void detune_dec_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg = ctx->cached_unison;

	if (cfg.detune_cents > SYNTH_DETUNE_MIN_CENTS) {
		cfg.detune_cents--;
		submit_unison(ctx, &cfg);
	}
}

static void detune_inc_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg = ctx->cached_unison;

	if (cfg.detune_cents < SYNTH_DETUNE_MAX_CENTS) {
		cfg.detune_cents++;
		submit_unison(ctx, &cfg);
	}
}

static void voice_reset_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg;
	int patch_idx = synth_get_active_patch_idx();

	if (synth_get_patch_default_unison(patch_idx, &cfg) == 0) {
		submit_unison(ctx, &cfg);
	}
}

static void midi_ch_dec_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	uint8_t ch = midi_handler_get_channel();

	if (ch == MIDI_CHANNEL_OMNI) {
		ch = MIDI_CHANNEL_MAX;
	} else {
		ch = (uint8_t)(ch - 1U);
	}

	midi_handler_set_channel(ch);
	update_midi_channel_ui(ctx, ch);
}

static void midi_ch_inc_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	uint8_t ch = midi_handler_get_channel();

	if (ch >= MIDI_CHANNEL_MAX) {
		ch = MIDI_CHANNEL_OMNI;
	} else {
		ch = (uint8_t)(ch + 1U);
	}

	midi_handler_set_channel(ch);
	update_midi_channel_ui(ctx, ch);
}

static void midi_ch_omni_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);

	midi_handler_set_channel(MIDI_CHANNEL_OMNI);
	update_midi_channel_ui(ctx, MIDI_CHANNEL_OMNI);
}

static void patch_btn_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	lv_obj_t *target = lv_event_get_target(e);
	struct synth_event evt;

	for (int i = 0; i < ctx->patch_count; i++) {
		if (ctx->patch_btns[i] == target) {
			evt.type = SYNTH_EVT_SET_PATCH;
			evt.patch_idx = (uint8_t)i;
			evt.channel = 0U;
			evt.note = 0U;
			evt.velocity = 0U;
			synth_submit_event(&evt);
			update_patch_ui(ctx, i);
			break;
		}
	}
}

static void ui_build_main_screen(struct ui_ctx *ctx)
{
	lv_obj_t *scr = lv_screen_active();
	lv_obj_t *wave_card;
	lv_obj_t *axis_line;
	lv_obj_t *midi_card;
	lv_obj_t *midi_lbl;
	lv_obj_t *dec_btn;
	lv_obj_t *dec_lbl;
	lv_obj_t *inc_btn;
	lv_obj_t *inc_lbl;
	lv_obj_t *omni_lbl;
	lv_obj_t *patch_card;
	lv_obj_t *stats_card;

	ctx->scr_main = scr;

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(scr, false);

	build_topbar(scr, ctx, UI_SCR_MAIN);

	/* Row 1 Left: Recessed OLED Oscillator Waveform Preview */
	wave_card = lv_obj_create(scr);
	style_card_rect(wave_card, UI_SCREEN_PAD, UI_TOP_ROW_Y,
			UI_WAVE_CARD_W, UI_TOP_ROW_H);
	lv_obj_set_style_bg_color(wave_card, lv_color_hex(UI_COLOR_OLED_BG), 0);
	lv_obj_set_style_border_color(wave_card, lv_color_hex(UI_COLOR_OLED_BORDER), 0);

	ctx->wave_axis_pts[0].x = UI_WAVE_X_START;
	ctx->wave_axis_pts[0].y = UI_WAVE_Y_MID;
	ctx->wave_axis_pts[1].x = UI_WAVE_X_END;
	ctx->wave_axis_pts[1].y = UI_WAVE_Y_MID;

	axis_line = lv_line_create(wave_card);
	lv_line_set_points(axis_line, ctx->wave_axis_pts, 2U);
	lv_obj_set_style_line_color(axis_line, lv_color_hex(UI_COLOR_GRID), 0);
	lv_obj_set_style_line_width(axis_line, 1, 0);
	lv_obj_set_clickable(axis_line, false);

	ctx->wave_line_sub = lv_line_create(wave_card);
	lv_obj_set_style_line_color(ctx->wave_line_sub, lv_color_hex(UI_COLOR_AMBER), 0);
	lv_obj_set_style_line_width(ctx->wave_line_sub, 2, 0);
	lv_obj_set_style_line_rounded(ctx->wave_line_sub, true, 0);
	lv_obj_set_clickable(ctx->wave_line_sub, false);

	ctx->wave_line_main = lv_line_create(wave_card);
	lv_obj_set_style_line_color(ctx->wave_line_main, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_set_style_line_width(ctx->wave_line_main, 2, 0);
	lv_obj_set_style_line_rounded(ctx->wave_line_main, true, 0);
	lv_obj_set_clickable(ctx->wave_line_main, false);

	/* Row 1 Right: Compact MIDI Channel Selector Card */
	midi_card = lv_obj_create(scr);
	style_card_rect(midi_card, UI_MIDI_CARD_X, UI_TOP_ROW_Y,
			UI_MIDI_CARD_W, UI_TOP_ROW_H);

	midi_lbl = lv_label_create(midi_card);
	lv_label_set_text(midi_lbl, "MIDI RX CHANNEL");
	lv_obj_set_style_text_font(midi_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(midi_lbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	lv_obj_set_pos(midi_lbl, 4, 0);

	dec_btn = lv_button_create(midi_card);
	lv_obj_set_size(dec_btn, 46, 34);
	lv_obj_set_pos(dec_btn, 4, 20);
	lv_obj_set_style_radius(dec_btn, 6, 0);
	lv_obj_add_event_cb(dec_btn, midi_ch_dec_cb, LV_EVENT_CLICKED, ctx);
	dec_lbl = lv_label_create(dec_btn);
	lv_label_set_text(dec_lbl, "-");
	lv_obj_set_style_text_font(dec_lbl, &lv_font_montserrat_22, 0);
	lv_obj_center(dec_lbl);
	style_pad(dec_btn, dec_lbl, false);

	ctx->midi_ch_lbl = lv_label_create(midi_card);
	lv_obj_set_width(ctx->midi_ch_lbl, 86);
	lv_obj_set_style_text_align(ctx->midi_ch_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(ctx->midi_ch_lbl, &lv_font_montserrat_18, 0);
	lv_obj_set_style_text_color(ctx->midi_ch_lbl, lv_color_hex(UI_COLOR_AMBER), 0);
	lv_obj_set_pos(ctx->midi_ch_lbl, 54, 26);

	inc_btn = lv_button_create(midi_card);
	lv_obj_set_size(inc_btn, 46, 34);
	lv_obj_set_pos(inc_btn, 144, 20);
	lv_obj_set_style_radius(inc_btn, 6, 0);
	lv_obj_add_event_cb(inc_btn, midi_ch_inc_cb, LV_EVENT_CLICKED, ctx);
	inc_lbl = lv_label_create(inc_btn);
	lv_label_set_text(inc_lbl, "+");
	lv_obj_set_style_text_font(inc_lbl, &lv_font_montserrat_22, 0);
	lv_obj_center(inc_lbl);
	style_pad(inc_btn, inc_lbl, false);

	ctx->omni_btn = lv_button_create(midi_card);
	lv_obj_set_size(ctx->omni_btn, 76, 34);
	lv_obj_align(ctx->omni_btn, LV_ALIGN_BOTTOM_RIGHT, -4, -1);
	lv_obj_set_style_radius(ctx->omni_btn, 6, 0);
	lv_obj_add_event_cb(ctx->omni_btn, midi_ch_omni_cb, LV_EVENT_CLICKED, ctx);
	omni_lbl = lv_label_create(ctx->omni_btn);
	lv_label_set_text(omni_lbl, "OMNI");
	lv_obj_set_style_text_font(omni_lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(omni_lbl);

	/* Row 2: Illuminated Patch Pad Grid */
	patch_card = lv_obj_create(scr);
	style_card_rect(patch_card, UI_SCREEN_PAD, UI_PATCH_CARD_Y,
			UI_CARD_WIDTH, UI_PATCH_CARD_H);
	lv_obj_set_flex_flow(patch_card, LV_FLEX_FLOW_ROW_WRAP);
	lv_obj_set_flex_align(patch_card, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER,
			      LV_FLEX_ALIGN_SPACE_EVENLY);
	lv_obj_set_style_pad_column(patch_card, 8, 0);
	lv_obj_set_style_pad_row(patch_card, 8, 0);

	ctx->patch_count = synth_get_patch_count();
	if (ctx->patch_count > (int)UI_MAX_PATCH_BUTTONS) {
		ctx->patch_count = (int)UI_MAX_PATCH_BUTTONS;
	}

	for (int i = 0; i < ctx->patch_count; i++) {
		const struct patch *p = synth_get_patch(i);
		lv_obj_t *btn = lv_button_create(patch_card);
		lv_obj_t *lbl = lv_label_create(btn);

		lv_obj_set_size(btn, 106, 40);
		lv_obj_set_style_radius(btn, 6, 0);
		lv_obj_add_event_cb(btn, patch_btn_cb, LV_EVENT_CLICKED, ctx);

		if (p != NULL) {
			lv_label_set_text(lbl, p->name);
		} else {
			lv_label_set_text(lbl, "PATCH");
		}
		lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
		lv_obj_center(lbl);

		ctx->patch_btns[i] = btn;
		ctx->patch_lbls[i] = lbl;
	}

	/* Row 3: 32-Segment LED Voice Meter & Live Telemetry */
	stats_card = lv_obj_create(scr);
	style_card_rect(stats_card, UI_SCREEN_PAD, UI_STATS_CARD_Y,
			UI_CARD_WIDTH, UI_STATS_CARD_H);

	ctx->voices_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->voices_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->voices_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(ctx->voices_lbl, 4, 2);

	ctx->peak_steals_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->peak_steals_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->peak_steals_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(ctx->peak_steals_lbl, LV_ALIGN_TOP_RIGHT, -4, 2);

	for (uint32_t i = 0U; i < UI_VOICE_LED_COUNT; i++) {
		lv_obj_t *seg = lv_obj_create(stats_card);

		lv_obj_set_pos(seg, 4 + ((int32_t)i * 14), 25);
		lv_obj_set_size(seg, 10, 18);
		lv_obj_set_style_radius(seg, 2, 0);
		lv_obj_set_style_bg_color(seg, lv_color_hex(UI_COLOR_LED_OFF), 0);
		lv_obj_set_style_bg_opa(seg, LV_OPA_COVER, 0);
		lv_obj_set_style_border_width(seg, 0, 0);
		lv_obj_set_scrollable(seg, false);
		lv_obj_set_clickable(seg, false);
		ctx->voice_leds[i] = seg;
	}

	ctx->last_note_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->last_note_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->last_note_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(ctx->last_note_lbl, 4, 50);

	ctx->patch_info_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->patch_info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->patch_info_lbl, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_align(ctx->patch_info_lbl, LV_ALIGN_BOTTOM_RIGHT, -4, -3);
}

static void ui_build_adsr_screen(struct ui_ctx *ctx)
{
	lv_obj_t *scr = lv_obj_create(NULL);
	lv_obj_t *adsr_card;
	lv_obj_t *reset_btn;
	lv_obj_t *reset_lbl;
	lv_obj_t *foot_card;
	static const char *const phase_tags[4] = { "A", "D", "S", "R" };
	static const int32_t phase_tag_x[4] = { 62, 170, 272, 368 };
	int32_t grid_y[UI_ADSR_GRID_LINES] = {
		UI_ADSR_Y_TOP,
		(UI_ADSR_Y_TOP + UI_ADSR_Y_BOT) / 2,
		UI_ADSR_Y_BOT,
	};

	ctx->scr_adsr = scr;

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(scr, false);

	build_topbar(scr, ctx, UI_SCR_ADSR);

	/* Interactive Envelope Curve Card */
	adsr_card = lv_obj_create(scr);
	style_card_rect(adsr_card, UI_SCREEN_PAD, UI_ADSR_CARD_Y,
			UI_CARD_WIDTH, UI_ADSR_CARD_H);

	ctx->adsr_title_lbl = lv_label_create(adsr_card);
	lv_label_set_text(ctx->adsr_title_lbl, "ENVELOPE");
	lv_obj_set_style_text_font(ctx->adsr_title_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->adsr_title_lbl, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_set_pos(ctx->adsr_title_lbl, 6, 4);

	reset_btn = lv_button_create(adsr_card);
	lv_obj_set_size(reset_btn, 68, 24);
	lv_obj_align(reset_btn, LV_ALIGN_TOP_RIGHT, -2, 0);
	lv_obj_set_style_radius(reset_btn, 5, 0);
	lv_obj_add_event_cb(reset_btn, adsr_reset_cb, LV_EVENT_CLICKED, ctx);
	reset_lbl = lv_label_create(reset_btn);
	lv_label_set_text(reset_lbl, "RESET");
	lv_obj_set_style_text_font(reset_lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(reset_lbl);
	style_pad(reset_btn, reset_lbl, false);

	ctx->adsr_graph = lv_obj_create(adsr_card);
	lv_obj_set_pos(ctx->adsr_graph, UI_ADSR_GRAPH_X, UI_ADSR_GRAPH_Y);
	lv_obj_set_size(ctx->adsr_graph, UI_ADSR_GRAPH_W, UI_ADSR_GRAPH_H);
	lv_obj_set_style_bg_color(ctx->adsr_graph, lv_color_hex(UI_COLOR_OLED_BG), 0);
	lv_obj_set_style_bg_opa(ctx->adsr_graph, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(ctx->adsr_graph, lv_color_hex(UI_COLOR_OLED_BORDER), 0);
	lv_obj_set_style_border_width(ctx->adsr_graph, 1, 0);
	lv_obj_set_style_radius(ctx->adsr_graph, 6, 0);
	lv_obj_set_style_pad_all(ctx->adsr_graph, 0, 0);
	lv_obj_set_scrollable(ctx->adsr_graph, false);
	lv_obj_set_clickable(ctx->adsr_graph, true);
	lv_obj_add_event_cb(ctx->adsr_graph, adsr_graph_touch_cb, LV_EVENT_PRESSED, ctx);
	lv_obj_add_event_cb(ctx->adsr_graph, adsr_graph_touch_cb, LV_EVENT_PRESSING, ctx);
	lv_obj_add_event_cb(ctx->adsr_graph, adsr_graph_touch_cb, LV_EVENT_RELEASED, ctx);
	lv_obj_add_event_cb(ctx->adsr_graph, adsr_graph_touch_cb, LV_EVENT_PRESS_LOST, ctx);

	/* Horizontal reference grid lines (100%, 50%, 0%) */
	for (uint32_t i = 0U; i < UI_ADSR_GRID_LINES; i++) {
		lv_obj_t *gline = lv_line_create(ctx->adsr_graph);

		ctx->grid_pts[i][0].x = UI_ADSR_PAD_X;
		ctx->grid_pts[i][0].y = grid_y[i];
		ctx->grid_pts[i][1].x = UI_ADSR_GRAPH_W - UI_ADSR_PAD_X;
		ctx->grid_pts[i][1].y = grid_y[i];

		lv_line_set_points(gline, ctx->grid_pts[i], 2U);
		lv_obj_set_style_line_color(gline, lv_color_hex(UI_COLOR_GRID), 0);
		lv_obj_set_style_line_width(gline, 1, 0);
		lv_obj_set_clickable(gline, false);
	}

	/* Vertical phase boundary guide lines */
	for (uint32_t i = 0U; i < UI_ADSR_PHASE_LINES; i++) {
		lv_obj_t *pline = lv_line_create(ctx->adsr_graph);

		lv_obj_set_style_line_color(pline, lv_color_hex(UI_COLOR_GRID), 0);
		lv_obj_set_style_line_width(pline, 1, 0);
		lv_obj_set_clickable(pline, false);
		ctx->adsr_phase_lines[i] = pline;
	}

	/* Phase zone labels along bottom of OLED graph */
	for (int i = 0; i < 4; i++) {
		lv_obj_t *plbl = lv_label_create(ctx->adsr_graph);

		lv_label_set_text(plbl, phase_tags[i]);
		lv_obj_set_style_text_font(plbl, &lv_font_montserrat_14, 0);
		lv_obj_set_style_text_color(plbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
		lv_obj_set_pos(plbl, phase_tag_x[i], UI_ADSR_Y_BOT + 4);
		lv_obj_set_clickable(plbl, false);
	}

	/* Envelope polyline */
	ctx->adsr_line = lv_line_create(ctx->adsr_graph);
	lv_obj_set_style_line_color(ctx->adsr_line, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_set_style_line_width(ctx->adsr_line, 3, 0);
	lv_obj_set_style_line_rounded(ctx->adsr_line, true, 0);
	lv_obj_set_clickable(ctx->adsr_line, false);

	/* Draggable control point handles */
	ctx->handle_attack = create_adsr_handle(ctx->adsr_graph, "A");
	ctx->handle_decay_sustain = create_adsr_handle(ctx->adsr_graph, "S");
	ctx->handle_release = create_adsr_handle(ctx->adsr_graph, "R");

	/* Live numeric readout under the graph */
	ctx->adsr_readout_lbl = lv_label_create(adsr_card);
	lv_obj_set_style_text_font(ctx->adsr_readout_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->adsr_readout_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->adsr_readout_lbl, LV_ALIGN_BOTTOM_MID, 0, -2);

	/* Compact Live Telemetry Footer */
	foot_card = lv_obj_create(scr);
	style_card_rect(foot_card, UI_SCREEN_PAD, UI_FOOT_Y, UI_CARD_WIDTH, UI_FOOT_H);

	ctx->adsr_voices_lbl = lv_label_create(foot_card);
	lv_obj_set_style_text_font(ctx->adsr_voices_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->adsr_voices_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->adsr_voices_lbl, LV_ALIGN_LEFT_MID, 4, 0);

	ctx->adsr_note_lbl = lv_label_create(foot_card);
	lv_obj_set_style_text_font(ctx->adsr_note_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->adsr_note_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(ctx->adsr_note_lbl, LV_ALIGN_RIGHT_MID, -4, 0);
}

static void ui_build_voice_screen(struct ui_ctx *ctx)
{
	lv_obj_t *scr = lv_obj_create(NULL);
	lv_obj_t *unison_card;
	lv_obj_t *unison_lbl;
	lv_obj_t *reset_btn;
	lv_obj_t *reset_lbl;
	lv_obj_t *detune_card;
	lv_obj_t *detune_lbl;
	lv_obj_t *dec_btn;
	lv_obj_t *dec_lbl;
	lv_obj_t *inc_btn;
	lv_obj_t *inc_lbl;
	lv_obj_t *foot_card;
	char buf[UI_TEXT_BUF_LEN];

	ctx->scr_voice = scr;

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(scr, false);

	build_topbar(scr, ctx, UI_SCR_VOICE);

	/* Left Card: Unison 2x2 Illuminated Pads */
	unison_card = lv_obj_create(scr);
	style_card_rect(unison_card, UI_SCREEN_PAD, UI_VOICE_CARD_Y,
			UI_UNISON_CARD_W, UI_VOICE_CARD_H);

	unison_lbl = lv_label_create(unison_card);
	lv_label_set_text(unison_lbl, "UNISON STACK");
	lv_obj_set_style_text_font(unison_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(unison_lbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	lv_obj_set_pos(unison_lbl, 4, 4);

	reset_btn = lv_button_create(unison_card);
	lv_obj_set_size(reset_btn, 64, 24);
	lv_obj_align(reset_btn, LV_ALIGN_TOP_RIGHT, -2, 0);
	lv_obj_set_style_radius(reset_btn, 5, 0);
	lv_obj_add_event_cb(reset_btn, voice_reset_cb, LV_EVENT_CLICKED, ctx);
	reset_lbl = lv_label_create(reset_btn);
	lv_label_set_text(reset_lbl, "RESET");
	lv_obj_set_style_text_font(reset_lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(reset_lbl);
	style_pad(reset_btn, reset_lbl, false);

	for (uint8_t i = 0U; i < PATCH_MAX_UNISON; i++) {
		lv_obj_t *btn = lv_button_create(unison_card);
		lv_obj_t *lbl = lv_label_create(btn);
		int32_t col = (int32_t)(i % 2U);
		int32_t row = (int32_t)(i / 2U);

		lv_obj_set_size(btn, 98, 54);
		lv_obj_set_pos(btn, 4 + (col * 108), 34 + (row * 64));
		lv_obj_set_style_radius(btn, 8, 0);
		lv_obj_add_event_cb(btn, unison_btn_cb, LV_EVENT_CLICKED, ctx);

		snprintf(buf, sizeof(buf), "%ux", (unsigned int)(i + 1U));
		lv_label_set_text(lbl, buf);
		lv_obj_set_style_text_font(lbl, &lv_font_montserrat_22, 0);
		lv_obj_center(lbl);

		ctx->unison_btns[i] = btn;
		ctx->unison_lbls[i] = lbl;
	}

	ctx->poly_info_lbl = lv_label_create(unison_card);
	lv_obj_set_style_text_font(ctx->poly_info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->poly_info_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->poly_info_lbl, LV_ALIGN_BOTTOM_MID, 0, -22);

	ctx->poly_sub_lbl = lv_label_create(unison_card);
	lv_obj_set_style_text_font(ctx->poly_sub_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->poly_sub_lbl, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_align(ctx->poly_sub_lbl, LV_ALIGN_BOTTOM_MID, 0, -4);

	/* Right Card: Rotary Detune Knob (lv_arc) */
	detune_card = lv_obj_create(scr);
	style_card_rect(detune_card, UI_DETUNE_CARD_X, UI_VOICE_CARD_Y,
			UI_DETUNE_CARD_W, UI_VOICE_CARD_H);

	detune_lbl = lv_label_create(detune_card);
	lv_label_set_text(detune_lbl, "DETUNE SPREAD");
	lv_obj_set_style_text_font(detune_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(detune_lbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	lv_obj_align(detune_lbl, LV_ALIGN_TOP_MID, 0, 4);

	ctx->detune_arc = lv_arc_create(detune_card);
	lv_obj_set_size(ctx->detune_arc, 144, 144);
	lv_obj_align(ctx->detune_arc, LV_ALIGN_TOP_MID, 0, 26);
	lv_arc_set_rotation(ctx->detune_arc, 135);
	lv_arc_set_bg_angles(ctx->detune_arc, 0, 270);
	lv_arc_set_range(ctx->detune_arc, SYNTH_DETUNE_MIN_CENTS, SYNTH_DETUNE_MAX_CENTS);
	lv_obj_set_style_arc_width(ctx->detune_arc, 10, LV_PART_MAIN);
	lv_obj_set_style_arc_color(ctx->detune_arc, lv_color_hex(UI_COLOR_LED_OFF), LV_PART_MAIN);
	lv_obj_set_style_arc_width(ctx->detune_arc, 10, LV_PART_INDICATOR);
	lv_obj_set_style_arc_color(ctx->detune_arc, lv_color_hex(UI_COLOR_CYAN), LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(ctx->detune_arc, lv_color_hex(UI_COLOR_TEXT_MAIN), LV_PART_KNOB);
	lv_obj_set_style_pad_all(ctx->detune_arc, 4, LV_PART_KNOB);
	lv_obj_add_event_cb(ctx->detune_arc, detune_arc_cb, LV_EVENT_VALUE_CHANGED, ctx);

	ctx->detune_val_lbl = lv_label_create(ctx->detune_arc);
	lv_obj_set_style_text_font(ctx->detune_val_lbl, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(ctx->detune_val_lbl, lv_color_hex(UI_COLOR_CYAN), 0);
	lv_obj_align(ctx->detune_val_lbl, LV_ALIGN_CENTER, 0, -8);

	ctx->detune_sub_lbl = lv_label_create(ctx->detune_arc);
	lv_obj_set_style_text_font(ctx->detune_sub_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->detune_sub_lbl, lv_color_hex(UI_COLOR_TEXT_DIM), 0);
	lv_obj_align(ctx->detune_sub_lbl, LV_ALIGN_CENTER, 0, 18);

	dec_btn = lv_button_create(detune_card);
	lv_obj_set_size(dec_btn, 58, 32);
	lv_obj_align(dec_btn, LV_ALIGN_BOTTOM_LEFT, 8, -4);
	lv_obj_set_style_radius(dec_btn, 6, 0);
	lv_obj_add_event_cb(dec_btn, detune_dec_cb, LV_EVENT_CLICKED, ctx);
	dec_lbl = lv_label_create(dec_btn);
	lv_label_set_text(dec_lbl, "-");
	lv_obj_set_style_text_font(dec_lbl, &lv_font_montserrat_22, 0);
	lv_obj_center(dec_lbl);
	style_pad(dec_btn, dec_lbl, false);

	inc_btn = lv_button_create(detune_card);
	lv_obj_set_size(inc_btn, 58, 32);
	lv_obj_align(inc_btn, LV_ALIGN_BOTTOM_RIGHT, -8, -4);
	lv_obj_set_style_radius(inc_btn, 6, 0);
	lv_obj_add_event_cb(inc_btn, detune_inc_cb, LV_EVENT_CLICKED, ctx);
	inc_lbl = lv_label_create(inc_btn);
	lv_label_set_text(inc_lbl, "+");
	lv_obj_set_style_text_font(inc_lbl, &lv_font_montserrat_22, 0);
	lv_obj_center(inc_lbl);
	style_pad(inc_btn, inc_lbl, false);

	/* Compact Live Telemetry Footer */
	foot_card = lv_obj_create(scr);
	style_card_rect(foot_card, UI_SCREEN_PAD, UI_FOOT_Y, UI_CARD_WIDTH, UI_FOOT_H);

	ctx->voice_voices_lbl = lv_label_create(foot_card);
	lv_obj_set_style_text_font(ctx->voice_voices_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->voice_voices_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->voice_voices_lbl, LV_ALIGN_LEFT_MID, 4, 0);

	ctx->voice_note_lbl = lv_label_create(foot_card);
	lv_obj_set_style_text_font(ctx->voice_note_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->voice_note_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(ctx->voice_note_lbl, LV_ALIGN_RIGHT_MID, -4, 0);
}

static void ui_refresh_stats(struct ui_ctx *ctx)
{
	struct synth_stats st;
	struct synth_adsr_cfg adsr;
	struct synth_unison_cfg unison;
	uint8_t midi_ch;
	bool usb_ready;
	char buf[UI_TEXT_BUF_LEN];
	char note_str[UI_NOTE_STR_LEN];
	bool note_changed = false;

	synth_get_stats(&st);
	synth_get_adsr(&adsr);
	synth_get_unison(&unison);
	midi_ch = midi_handler_get_channel();
	usb_ready = usb_midi_is_ready();

	if (!ctx->cache_valid || ctx->cached_usb_ready != usb_ready) {
		set_usb_badges(ctx, usb_ready);
		ctx->cached_usb_ready = usb_ready;
	}

	if (!ctx->cache_valid || ctx->cached_midi_ch != midi_ch) {
		update_midi_channel_ui(ctx, midi_ch);
	}

	if (!ctx->cache_valid || ctx->cached_patch_idx != st.active_patch_idx) {
		update_patch_ui(ctx, st.active_patch_idx);
	}

	if (!ctx->cache_valid ||
	    ctx->cached_unison.unison_count != unison.unison_count ||
	    ctx->cached_unison.detune_cents != unison.detune_cents) {
		update_unison_ui(ctx, &unison, st.active_patch_idx);
	}

	if (ctx->active_handle == UI_ADSR_HANDLE_NONE &&
	    (!ctx->cache_valid ||
	     ctx->cached_adsr.attack_ms != adsr.attack_ms ||
	     ctx->cached_adsr.decay_ms != adsr.decay_ms ||
	     ctx->cached_adsr.sustain_pct != adsr.sustain_pct ||
	     ctx->cached_adsr.release_ms != adsr.release_ms)) {
		update_adsr_curve_ui(ctx, &adsr);
	}

	if (!ctx->cache_valid || ctx->cached_active_voices != st.active_voices) {
		snprintf(buf, sizeof(buf), "VOICES: %2u / %u",
			 st.active_voices, st.max_voices);
		lv_label_set_text(ctx->voices_lbl, buf);
		lv_label_set_text(ctx->adsr_voices_lbl, buf);
		lv_label_set_text(ctx->voice_voices_lbl, buf);
		update_voice_leds(ctx, st.active_voices, st.max_voices);
		ctx->cached_active_voices = st.active_voices;
	}

	if (!ctx->cache_valid ||
	    ctx->cached_peak_voices != st.peak_voices ||
	    ctx->cached_voice_steals != st.voice_steals) {
		snprintf(buf, sizeof(buf), "PEAK: %2u   STEALS: %u",
			 st.peak_voices, st.voice_steals);
		lv_label_set_text(ctx->peak_steals_lbl, buf);
		ctx->cached_peak_voices = st.peak_voices;
		ctx->cached_voice_steals = st.voice_steals;
	}

	if (!ctx->cache_valid ||
	    ctx->cached_last_note != st.last_note ||
	    ctx->cached_last_velocity != st.last_velocity ||
	    ctx->cached_last_channel != st.last_channel) {
		if (st.last_note == SYNTH_NOTE_NONE) {
			lv_label_set_text(ctx->last_note_lbl, "NOTE: ---");
			lv_label_set_text(ctx->adsr_note_lbl, "NOTE: ---");
			lv_label_set_text(ctx->voice_note_lbl, "NOTE: ---");
		} else {
			harm_note_to_text_w_oct((uint8_t)st.last_note, false,
						note_str, sizeof(note_str));
			snprintf(buf, sizeof(buf), "NOTE: %-4s (%d) V:%u CH:%u",
				 note_str, st.last_note,
				 st.last_velocity, st.last_channel);
			lv_label_set_text(ctx->last_note_lbl, buf);
			lv_label_set_text(ctx->adsr_note_lbl, buf);
			lv_label_set_text(ctx->voice_note_lbl, buf);
			if (ctx->cache_valid) {
				note_changed = true;
			}
		}
		ctx->cached_last_note = st.last_note;
		ctx->cached_last_velocity = st.last_velocity;
		ctx->cached_last_channel = st.last_channel;
	}

	/* Pulse topbar MIDI LED on note activity or active voices */
	if (note_changed || st.active_voices > 0U) {
		ctx->midi_led_hold = 2U;
		set_midi_leds(ctx, true);
	} else if (ctx->midi_led_hold > 0U) {
		ctx->midi_led_hold--;
		if (ctx->midi_led_hold == 0U) {
			set_midi_leds(ctx, false);
		}
	}

	ctx->cache_valid = true;
}

static void ui_thread_fn(void *p1, void *p2, void *p3)
{
	struct ui_ctx *ctx = (struct ui_ctx *)p1;
	uint32_t tick_count = 0U;
	int ret;

	ARG_UNUSED(p2);
	ARG_UNUSED(p3);

	LOG_INF("UI Display Thread Started");

	ui_build_main_screen(ctx);
	ui_build_adsr_screen(ctx);
	ui_build_voice_screen(ctx);
	ui_refresh_stats(ctx);
	lv_timer_handler();

	ret = display_blanking_off(ctx->display_dev);
	if (ret < 0 && ret != -ENOSYS) {
		LOG_WRN("Display blanking off failed: %d", ret);
	}

	while (1) {
		if ((tick_count % UI_STATS_DIVIDER) == 0U) {
			ui_refresh_stats(ctx);
		}

		lv_timer_handler();
		tick_count++;
		k_sleep(K_MSEC(UI_TICK_PERIOD_MS));
	}
}

K_THREAD_DEFINE(ui_tid, UI_THREAD_STACK_SIZE, ui_thread_fn,
		&m_ui, NULL, NULL, UI_THREAD_PRIORITY, 0, K_TICKS_FOREVER);

int ui_display_init(void)
{
	m_ui.display_dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
	m_ui.cache_valid = false;
	m_ui.active_handle = UI_ADSR_HANDLE_NONE;
	m_ui.midi_led_hold = 0U;

	if (!device_is_ready(m_ui.display_dev)) {
		LOG_ERR("Display device not ready");
		return -ENODEV;
	}

	k_thread_start(ui_tid);

	return 0;
}

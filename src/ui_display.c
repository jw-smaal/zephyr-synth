/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ui_display.c
 * @brief LVGL touchscreen user interface for the MIDI synthesizer.
 *
 * Renders a three-screen 480x320 control and telemetry interface on the NXP
 * LCD-PAR-S035 display with GT911 capacitive touch input:
 * - Screen 1 (Main): MIDI RX channel selector, waveform/patch grid, and live
 *   voice/note statistics.
 * - Screen 2 (ADSR): Interactive 5-point ADSR envelope curve with draggable
 *   Attack, Decay/Sustain, and Release handles, per-patch default reset, and
 *   compact voice telemetry.
 * - Screen 3 (Voice): Live unison voice count (1..4) and detune spread
 *   (0..50 cents) controls with polyphony readout and per-patch default reset.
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

/** @brief Text formatting buffer lengths. */
#define UI_NOTE_STR_LEN   8U
#define UI_TEXT_BUF_LEN   64U

/** @brief Colour palette (RGB888 hex values). */
#define UI_COLOR_BG          0x12161EU
#define UI_COLOR_PANEL       0x1C2331U
#define UI_COLOR_GRAPH_BG    0x141A24U
#define UI_COLOR_GRID        0x263145U
#define UI_COLOR_BORDER      0x2D384DU
#define UI_COLOR_BTN_IDLE    0x2A3447U
#define UI_COLOR_BTN_ACTIVE  0x00B4D8U
#define UI_COLOR_BAR_BG      0x252F42U
#define UI_COLOR_BAR_FILL    0x00B4D8U
#define UI_COLOR_CURVE       0x00D4FFU
#define UI_COLOR_HANDLE_IDLE 0x00B4D8U
#define UI_COLOR_HANDLE_DRAG 0xF59E0BU
#define UI_COLOR_KNOB        0xF1F5F9U
#define UI_COLOR_TEXT_MAIN   0xF1F5F9U
#define UI_COLOR_TEXT_MUTED  0x94A3B8U
#define UI_COLOR_TEXT_DARK   0x0B111AU

/** @brief Layout dimensions for 480x320 landscape screen. */
#define UI_SCREEN_PAD        8
#define UI_CARD_WIDTH        464
#define UI_MIDI_CARD_Y       44
#define UI_MIDI_CARD_H       58
#define UI_PATCH_CARD_Y      108
#define UI_PATCH_CARD_H      112
#define UI_STATS_CARD_Y      226
#define UI_STATS_CARD_H      86

/** @brief ADSR curve screen layout dimensions. */
#define UI_ADSR_CARD_Y       44
#define UI_ADSR_CARD_H       224
#define UI_ADSR_GRAPH_X      2
#define UI_ADSR_GRAPH_Y      2
#define UI_ADSR_GRAPH_W      448
#define UI_ADSR_GRAPH_H      176
#define UI_ADSR_PAD_X        20
#define UI_ADSR_Y_TOP        18
#define UI_ADSR_Y_BOT        154
#define UI_ADSR_W_ATTACK     110
#define UI_ADSR_W_DECAY      110
#define UI_ADSR_W_SUSTAIN    68
#define UI_ADSR_W_RELEASE    120
#define UI_ADSR_HANDLE_SIZE  24
#define UI_ADSR_HANDLE_HALF  (UI_ADSR_HANDLE_SIZE / 2)
#define UI_ADSR_NUM_POINTS   5U
#define UI_ADSR_GRID_LINES   3U
#define UI_FOOT_Y            274
#define UI_FOOT_H            38

/** @brief Voice (Unison & Detune) screen layout dimensions. */
#define UI_UNISON_CARD_Y     44
#define UI_UNISON_CARD_H     106
#define UI_DETUNE_CARD_Y     156
#define UI_DETUNE_CARD_H     112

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

	/* Screen 1 (Main) widgets */
	lv_obj_t *header_info_lbl;
	lv_obj_t *midi_ch_lbl;
	lv_obj_t *omni_btn;
	lv_obj_t *patch_btns[UI_MAX_PATCH_BUTTONS];
	lv_obj_t *patch_lbls[UI_MAX_PATCH_BUTTONS];
	int patch_count;
	lv_obj_t *voices_lbl;
	lv_obj_t *peak_steals_lbl;
	lv_obj_t *voices_bar;
	lv_obj_t *last_note_lbl;
	lv_obj_t *patch_info_lbl;

	/* Screen 2 (ADSR Curve) widgets */
	lv_obj_t *adsr_title_lbl;
	lv_obj_t *adsr_graph;
	lv_obj_t *adsr_line;
	lv_point_precise_t adsr_pts[UI_ADSR_NUM_POINTS];
	lv_point_precise_t grid_pts[UI_ADSR_GRID_LINES][2];
	lv_obj_t *handle_attack;
	lv_obj_t *handle_decay_sustain;
	lv_obj_t *handle_release;
	lv_obj_t *adsr_readout_lbl;
	lv_obj_t *adsr_voices_lbl;
	lv_obj_t *adsr_note_lbl;
	enum ui_adsr_handle active_handle;

	/* Screen 3 (Voice / Unison & Detune) widgets */
	lv_obj_t *voice_title_lbl;
	lv_obj_t *unison_btns[PATCH_MAX_UNISON];
	lv_obj_t *unison_lbls[PATCH_MAX_UNISON];
	lv_obj_t *poly_info_lbl;
	lv_obj_t *detune_val_lbl;
	lv_obj_t *detune_slider;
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
	struct synth_adsr_cfg cached_adsr;
	struct synth_unison_cfg cached_unison;
	bool cache_valid;
};

static struct ui_ctx m_ui;

static void style_card(lv_obj_t *obj, int32_t y, int32_t h)
{
	lv_obj_set_pos(obj, UI_SCREEN_PAD, y);
	lv_obj_set_size(obj, UI_CARD_WIDTH, h);
	lv_obj_set_style_bg_color(obj, lv_color_hex(UI_COLOR_PANEL), 0);
	lv_obj_set_style_bg_opa(obj, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(obj, lv_color_hex(UI_COLOR_BORDER), 0);
	lv_obj_set_style_border_width(obj, 1, 0);
	lv_obj_set_style_radius(obj, 8, 0);
	lv_obj_set_style_pad_all(obj, 6, 0);
	lv_obj_set_scrollable(obj, false);
}

static void style_button(lv_obj_t *btn, lv_obj_t *lbl, bool active)
{
	if (active) {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_BTN_ACTIVE), 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_DARK), 0);
	} else {
		lv_obj_set_style_bg_color(btn, lv_color_hex(UI_COLOR_BTN_IDLE), 0);
		lv_obj_set_style_text_color(lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	}
}

static lv_obj_t *create_nav_button(lv_obj_t *parent, int32_t x, int32_t w,
				   const char *text, bool accent,
				   lv_event_cb_t cb, struct ui_ctx *ctx)
{
	lv_obj_t *btn = lv_button_create(parent);
	lv_obj_t *lbl = lv_label_create(btn);

	lv_obj_set_size(btn, w, 30);
	lv_obj_set_pos(btn, x, 6);
	lv_obj_set_style_radius(btn, 6, 0);
	lv_obj_add_event_cb(btn, cb, LV_EVENT_CLICKED, ctx);

	lv_label_set_text(lbl, text);
	lv_obj_set_style_text_font(lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(lbl);
	style_button(btn, lbl, accent);

	return btn;
}

static lv_obj_t *create_adsr_handle(lv_obj_t *parent, const char *tag)
{
	lv_obj_t *h = lv_obj_create(parent);
	lv_obj_t *lbl = lv_label_create(h);

	lv_obj_set_size(h, UI_ADSR_HANDLE_SIZE, UI_ADSR_HANDLE_SIZE);
	lv_obj_set_style_radius(h, LV_RADIUS_CIRCLE, 0);
	lv_obj_set_style_bg_color(h, lv_color_hex(UI_COLOR_HANDLE_IDLE), 0);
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
	uint32_t col_a = UI_COLOR_HANDLE_IDLE;
	uint32_t col_ds = UI_COLOR_HANDLE_IDLE;
	uint32_t col_r = UI_COLOR_HANDLE_IDLE;

	if (ctx->active_handle == UI_ADSR_HANDLE_ATTACK) {
		col_a = UI_COLOR_HANDLE_DRAG;
	} else if (ctx->active_handle == UI_ADSR_HANDLE_DECAY_SUSTAIN) {
		col_ds = UI_COLOR_HANDLE_DRAG;
	} else if (ctx->active_handle == UI_ADSR_HANDLE_RELEASE) {
		col_r = UI_COLOR_HANDLE_DRAG;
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
		style_button(ctx->omni_btn, omni_lbl, channel == MIDI_CHANNEL_OMNI);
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
		snprintf(buf, sizeof(buf), "%s (%uL x %uU)",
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
		style_button(ctx->unison_btns[i], ctx->unison_lbls[i],
			     (i + 1U) == cfg->unison_count);
	}

	voices_per_note = (uint32_t)layers * (uint32_t)cfg->unison_count;
	if (voices_per_note > 0U) {
		polyphony = CONFIG_VOICECARD_VOICES / voices_per_note;
	} else {
		polyphony = CONFIG_VOICECARD_VOICES;
	}

	snprintf(buf, sizeof(buf), "Polyphony: %u notes (%uL x %uU)",
		 polyphony, layers, cfg->unison_count);
	lv_label_set_text(ctx->poly_info_lbl, buf);

	lv_slider_set_value(ctx->detune_slider, (int32_t)cfg->detune_cents, LV_ANIM_OFF);
	if (cfg->unison_count <= 1U) {
		snprintf(buf, sizeof(buf), "%d cents (1x unison)", cfg->detune_cents);
		lv_obj_set_style_text_color(ctx->detune_val_lbl,
					    lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	} else {
		snprintf(buf, sizeof(buf), "%d cents", cfg->detune_cents);
		lv_obj_set_style_text_color(ctx->detune_val_lbl,
					    lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	}
	lv_label_set_text(ctx->detune_val_lbl, buf);

	update_patch_summary_lbl(ctx, active_idx, cfg->unison_count);
	ctx->cached_unison = *cfg;
}

static void update_patch_ui(struct ui_ctx *ctx, int active_idx)
{
	char buf[UI_TEXT_BUF_LEN];
	const struct patch *p;

	for (int i = 0; i < ctx->patch_count; i++) {
		style_button(ctx->patch_btns[i], ctx->patch_lbls[i], i == active_idx);
	}

	p = synth_get_patch(active_idx);
	if (p != NULL) {
		snprintf(buf, sizeof(buf), "ADSR - %s", p->name);
		lv_label_set_text(ctx->adsr_title_lbl, buf);

		snprintf(buf, sizeof(buf), "VOICE - %s", p->name);
		lv_label_set_text(ctx->voice_title_lbl, buf);
	}

	update_patch_summary_lbl(ctx, active_idx, ctx->cached_unison.unison_count);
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

static void detune_slider_cb(lv_event_t *e)
{
	struct ui_ctx *ctx = (struct ui_ctx *)lv_event_get_user_data(e);
	struct synth_unison_cfg cfg = ctx->cached_unison;

	cfg.detune_cents = (int16_t)lv_slider_get_value(ctx->detune_slider);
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
	lv_obj_t *title_lbl;
	lv_obj_t *midi_card;
	lv_obj_t *midi_lbl;
	lv_obj_t *dec_btn;
	lv_obj_t *dec_lbl;
	lv_obj_t *inc_btn;
	lv_obj_t *inc_lbl;
	lv_obj_t *omni_lbl;
	lv_obj_t *patch_card;
	lv_obj_t *stats_card;
	char buf[UI_TEXT_BUF_LEN];

	ctx->scr_main = scr;

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(scr, false);

	/* Header bar */
	title_lbl = lv_label_create(scr);
	lv_label_set_text(title_lbl, "Zephyrphonic");
	lv_obj_set_style_text_font(title_lbl, &lv_font_montserrat_18, 0);
	lv_obj_set_style_text_color(title_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(title_lbl, UI_SCREEN_PAD + 4, 10);

	ctx->header_info_lbl = lv_label_create(scr);
	snprintf(buf, sizeof(buf), "%uk|%uV",
		 CONFIG_AUDIO_SAMPLE_RATE / 1000U, CONFIG_VOICECARD_VOICES);
	lv_label_set_text(ctx->header_info_lbl, buf);
	lv_obj_set_style_text_font(ctx->header_info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->header_info_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_set_pos(ctx->header_info_lbl, 232, 13);

	(void)create_nav_button(scr, 320, 72, "ADSR", true, nav_to_adsr_cb, ctx);
	(void)create_nav_button(scr, 398, 74, "VOICE", true, nav_to_voice_cb, ctx);

	/* MIDI Channel Selector Card */
	midi_card = lv_obj_create(scr);
	style_card(midi_card, UI_MIDI_CARD_Y, UI_MIDI_CARD_H);

	midi_lbl = lv_label_create(midi_card);
	lv_label_set_text(midi_lbl, "MIDI RX CHANNEL");
	lv_obj_set_style_text_font(midi_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(midi_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(midi_lbl, LV_ALIGN_LEFT_MID, 6, 0);

	dec_btn = lv_button_create(midi_card);
	lv_obj_set_size(dec_btn, 52, 40);
	lv_obj_align(dec_btn, LV_ALIGN_LEFT_MID, 165, 0);
	lv_obj_set_style_bg_color(dec_btn, lv_color_hex(UI_COLOR_BTN_IDLE), 0);
	lv_obj_set_style_radius(dec_btn, 6, 0);
	lv_obj_add_event_cb(dec_btn, midi_ch_dec_cb, LV_EVENT_CLICKED, ctx);
	dec_lbl = lv_label_create(dec_btn);
	lv_label_set_text(dec_lbl, "-");
	lv_obj_set_style_text_font(dec_lbl, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(dec_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_center(dec_lbl);

	ctx->midi_ch_lbl = lv_label_create(midi_card);
	lv_obj_set_width(ctx->midi_ch_lbl, 86);
	lv_obj_set_style_text_align(ctx->midi_ch_lbl, LV_TEXT_ALIGN_CENTER, 0);
	lv_obj_set_style_text_font(ctx->midi_ch_lbl, &lv_font_montserrat_18, 0);
	lv_obj_set_style_text_color(ctx->midi_ch_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->midi_ch_lbl, LV_ALIGN_LEFT_MID, 222, 0);

	inc_btn = lv_button_create(midi_card);
	lv_obj_set_size(inc_btn, 52, 40);
	lv_obj_align(inc_btn, LV_ALIGN_LEFT_MID, 312, 0);
	lv_obj_set_style_bg_color(inc_btn, lv_color_hex(UI_COLOR_BTN_IDLE), 0);
	lv_obj_set_style_radius(inc_btn, 6, 0);
	lv_obj_add_event_cb(inc_btn, midi_ch_inc_cb, LV_EVENT_CLICKED, ctx);
	inc_lbl = lv_label_create(inc_btn);
	lv_label_set_text(inc_lbl, "+");
	lv_obj_set_style_text_font(inc_lbl, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(inc_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_center(inc_lbl);

	ctx->omni_btn = lv_button_create(midi_card);
	lv_obj_set_size(ctx->omni_btn, 76, 40);
	lv_obj_align(ctx->omni_btn, LV_ALIGN_RIGHT_MID, -4, 0);
	lv_obj_set_style_radius(ctx->omni_btn, 6, 0);
	lv_obj_add_event_cb(ctx->omni_btn, midi_ch_omni_cb, LV_EVENT_CLICKED, ctx);
	omni_lbl = lv_label_create(ctx->omni_btn);
	lv_label_set_text(omni_lbl, "OMNI");
	lv_obj_set_style_text_font(omni_lbl, &lv_font_montserrat_14, 0);
	lv_obj_center(omni_lbl);

	/* Waveform / Patch Selector Card */
	patch_card = lv_obj_create(scr);
	style_card(patch_card, UI_PATCH_CARD_Y, UI_PATCH_CARD_H);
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

		lv_obj_set_size(btn, 106, 42);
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

	/* Synth Statistics Card */
	stats_card = lv_obj_create(scr);
	style_card(stats_card, UI_STATS_CARD_Y, UI_STATS_CARD_H);

	ctx->voices_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->voices_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->voices_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(ctx->voices_lbl, 4, 2);

	ctx->peak_steals_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->peak_steals_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->peak_steals_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(ctx->peak_steals_lbl, LV_ALIGN_TOP_RIGHT, -4, 2);

	ctx->voices_bar = lv_bar_create(stats_card);
	lv_obj_set_pos(ctx->voices_bar, 4, 26);
	lv_obj_set_size(ctx->voices_bar, UI_CARD_WIDTH - 22, 14);
	lv_bar_set_range(ctx->voices_bar, 0, CONFIG_VOICECARD_VOICES);
	lv_bar_set_value(ctx->voices_bar, 0, LV_ANIM_OFF);
	lv_obj_set_style_bg_color(ctx->voices_bar, lv_color_hex(UI_COLOR_BAR_BG), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(ctx->voices_bar, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(ctx->voices_bar, lv_color_hex(UI_COLOR_BAR_FILL),
				  LV_PART_INDICATOR);
	lv_obj_set_style_radius(ctx->voices_bar, 4, LV_PART_MAIN);
	lv_obj_set_style_radius(ctx->voices_bar, 4, LV_PART_INDICATOR);

	ctx->last_note_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->last_note_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->last_note_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_set_pos(ctx->last_note_lbl, 4, 50);

	ctx->patch_info_lbl = lv_label_create(stats_card);
	lv_obj_set_style_text_font(ctx->patch_info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->patch_info_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_align(ctx->patch_info_lbl, LV_ALIGN_BOTTOM_RIGHT, -4, -4);
}

static void ui_build_adsr_screen(struct ui_ctx *ctx)
{
	lv_obj_t *scr = lv_obj_create(NULL);
	lv_obj_t *adsr_card;
	lv_obj_t *foot_card;
	int32_t grid_y[UI_ADSR_GRID_LINES] = {
		UI_ADSR_Y_TOP,
		(UI_ADSR_Y_TOP + UI_ADSR_Y_BOT) / 2,
		UI_ADSR_Y_BOT,
	};

	ctx->scr_adsr = scr;

	lv_obj_set_style_bg_color(scr, lv_color_hex(UI_COLOR_BG), 0);
	lv_obj_set_style_bg_opa(scr, LV_OPA_COVER, 0);
	lv_obj_set_scrollable(scr, false);

	/* Header bar */
	(void)create_nav_button(scr, UI_SCREEN_PAD, 66, "MAIN", false, nav_to_main_cb, ctx);
	(void)create_nav_button(scr, 80, 70, "VOICE", false, nav_to_voice_cb, ctx);

	ctx->adsr_title_lbl = lv_label_create(scr);
	lv_label_set_text(ctx->adsr_title_lbl, "ADSR");
	lv_obj_set_style_text_font(ctx->adsr_title_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->adsr_title_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->adsr_title_lbl, LV_ALIGN_TOP_MID, 34, 13);

	(void)create_nav_button(scr, 400, 72, "RESET", false, adsr_reset_cb, ctx);

	/* Interactive Envelope Curve Card */
	adsr_card = lv_obj_create(scr);
	style_card(adsr_card, UI_ADSR_CARD_Y, UI_ADSR_CARD_H);

	ctx->adsr_graph = lv_obj_create(adsr_card);
	lv_obj_set_pos(ctx->adsr_graph, UI_ADSR_GRAPH_X, UI_ADSR_GRAPH_Y);
	lv_obj_set_size(ctx->adsr_graph, UI_ADSR_GRAPH_W, UI_ADSR_GRAPH_H);
	lv_obj_set_style_bg_color(ctx->adsr_graph, lv_color_hex(UI_COLOR_GRAPH_BG), 0);
	lv_obj_set_style_bg_opa(ctx->adsr_graph, LV_OPA_COVER, 0);
	lv_obj_set_style_border_color(ctx->adsr_graph, lv_color_hex(UI_COLOR_BORDER), 0);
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

	/* Envelope polyline */
	ctx->adsr_line = lv_line_create(ctx->adsr_graph);
	lv_obj_set_style_line_color(ctx->adsr_line, lv_color_hex(UI_COLOR_CURVE), 0);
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
	style_card(foot_card, UI_FOOT_Y, UI_FOOT_H);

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

	/* Header bar */
	(void)create_nav_button(scr, UI_SCREEN_PAD, 66, "MAIN", false, nav_to_main_cb, ctx);
	(void)create_nav_button(scr, 80, 66, "ADSR", false, nav_to_adsr_cb, ctx);

	ctx->voice_title_lbl = lv_label_create(scr);
	lv_label_set_text(ctx->voice_title_lbl, "VOICE");
	lv_obj_set_style_text_font(ctx->voice_title_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->voice_title_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->voice_title_lbl, LV_ALIGN_TOP_MID, 32, 13);

	(void)create_nav_button(scr, 400, 72, "RESET", false, voice_reset_cb, ctx);

	/* Unison Count Card */
	unison_card = lv_obj_create(scr);
	style_card(unison_card, UI_UNISON_CARD_Y, UI_UNISON_CARD_H);

	unison_lbl = lv_label_create(unison_card);
	lv_label_set_text(unison_lbl, "UNISON VOICES");
	lv_obj_set_style_text_font(unison_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(unison_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_set_pos(unison_lbl, 6, 4);

	ctx->poly_info_lbl = lv_label_create(unison_card);
	lv_obj_set_style_text_font(ctx->poly_info_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(ctx->poly_info_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->poly_info_lbl, LV_ALIGN_TOP_RIGHT, -6, 4);

	for (uint8_t i = 0U; i < PATCH_MAX_UNISON; i++) {
		lv_obj_t *btn = lv_button_create(unison_card);
		lv_obj_t *lbl = lv_label_create(btn);

		lv_obj_set_size(btn, 102, 50);
		lv_obj_set_pos(btn, 6 + ((int32_t)i * 112), 36);
		lv_obj_set_style_radius(btn, 6, 0);
		lv_obj_add_event_cb(btn, unison_btn_cb, LV_EVENT_CLICKED, ctx);

		snprintf(buf, sizeof(buf), "%ux", (unsigned int)(i + 1U));
		lv_label_set_text(lbl, buf);
		lv_obj_set_style_text_font(lbl, &lv_font_montserrat_18, 0);
		lv_obj_center(lbl);

		ctx->unison_btns[i] = btn;
		ctx->unison_lbls[i] = lbl;
	}

	/* Detune Spread Card */
	detune_card = lv_obj_create(scr);
	style_card(detune_card, UI_DETUNE_CARD_Y, UI_DETUNE_CARD_H);

	detune_lbl = lv_label_create(detune_card);
	lv_label_set_text(detune_lbl, "DETUNE SPREAD");
	lv_obj_set_style_text_font(detune_lbl, &lv_font_montserrat_14, 0);
	lv_obj_set_style_text_color(detune_lbl, lv_color_hex(UI_COLOR_TEXT_MUTED), 0);
	lv_obj_set_pos(detune_lbl, 6, 6);

	ctx->detune_val_lbl = lv_label_create(detune_card);
	lv_obj_set_style_text_font(ctx->detune_val_lbl, &lv_font_montserrat_18, 0);
	lv_obj_set_style_text_color(ctx->detune_val_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_align(ctx->detune_val_lbl, LV_ALIGN_TOP_RIGHT, -6, 4);

	dec_btn = lv_button_create(detune_card);
	lv_obj_set_size(dec_btn, 52, 42);
	lv_obj_set_pos(dec_btn, 6, 46);
	lv_obj_set_style_bg_color(dec_btn, lv_color_hex(UI_COLOR_BTN_IDLE), 0);
	lv_obj_set_style_radius(dec_btn, 6, 0);
	lv_obj_add_event_cb(dec_btn, detune_dec_cb, LV_EVENT_CLICKED, ctx);
	dec_lbl = lv_label_create(dec_btn);
	lv_label_set_text(dec_lbl, "-");
	lv_obj_set_style_text_font(dec_lbl, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(dec_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_center(dec_lbl);

	ctx->detune_slider = lv_slider_create(detune_card);
	lv_obj_set_pos(ctx->detune_slider, 74, 59);
	lv_obj_set_size(ctx->detune_slider, 304, 16);
	lv_slider_set_range(ctx->detune_slider, SYNTH_DETUNE_MIN_CENTS, SYNTH_DETUNE_MAX_CENTS);
	lv_obj_set_style_bg_color(ctx->detune_slider, lv_color_hex(UI_COLOR_BAR_BG), LV_PART_MAIN);
	lv_obj_set_style_bg_opa(ctx->detune_slider, LV_OPA_COVER, LV_PART_MAIN);
	lv_obj_set_style_bg_color(ctx->detune_slider, lv_color_hex(UI_COLOR_BAR_FILL),
				  LV_PART_INDICATOR);
	lv_obj_set_style_bg_color(ctx->detune_slider, lv_color_hex(UI_COLOR_KNOB), LV_PART_KNOB);
	lv_obj_set_style_pad_all(ctx->detune_slider, 6, LV_PART_KNOB);
	lv_obj_add_event_cb(ctx->detune_slider, detune_slider_cb, LV_EVENT_VALUE_CHANGED, ctx);

	inc_btn = lv_button_create(detune_card);
	lv_obj_set_size(inc_btn, 52, 42);
	lv_obj_align(inc_btn, LV_ALIGN_TOP_RIGHT, -6, 46);
	lv_obj_set_style_bg_color(inc_btn, lv_color_hex(UI_COLOR_BTN_IDLE), 0);
	lv_obj_set_style_radius(inc_btn, 6, 0);
	lv_obj_add_event_cb(inc_btn, detune_inc_cb, LV_EVENT_CLICKED, ctx);
	inc_lbl = lv_label_create(inc_btn);
	lv_label_set_text(inc_lbl, "+");
	lv_obj_set_style_text_font(inc_lbl, &lv_font_montserrat_22, 0);
	lv_obj_set_style_text_color(inc_lbl, lv_color_hex(UI_COLOR_TEXT_MAIN), 0);
	lv_obj_center(inc_lbl);

	/* Compact Live Telemetry Footer */
	foot_card = lv_obj_create(scr);
	style_card(foot_card, UI_FOOT_Y, UI_FOOT_H);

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
	char buf[UI_TEXT_BUF_LEN];
	char note_str[UI_NOTE_STR_LEN];

	synth_get_stats(&st);
	synth_get_adsr(&adsr);
	synth_get_unison(&unison);
	midi_ch = midi_handler_get_channel();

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
		lv_bar_set_value(ctx->voices_bar, (int32_t)st.active_voices, LV_ANIM_OFF);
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
			lv_label_set_text(ctx->last_note_lbl, "LAST NOTE: ---");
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
		}
		ctx->cached_last_note = st.last_note;
		ctx->cached_last_velocity = st.last_velocity;
		ctx->cached_last_channel = st.last_channel;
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

	if (!device_is_ready(m_ui.display_dev)) {
		LOG_ERR("Display device not ready");
		return -ENODEV;
	}

	k_thread_start(ui_tid);

	return 0;
}

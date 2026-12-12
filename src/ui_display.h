/*
 * Copyright 2026 Jan-Willem Smaal <usenet@gispen.org>
 * SPDX-License-Identifier: Apache-2.0
 */

/**
 * @file ui_display.h
 * @brief LVGL touchscreen interface for the MIDI synthesizer.
 * @author Jan-Willem Smaal <usenet@gispen.org>
 * @date 2026-12-12
 */

#ifndef UI_DISPLAY_H
#define UI_DISPLAY_H

/**
 * @brief Initialize the PAR-LCD display and start the LVGL UI thread.
 *
 * Verifies that the chosen display device is ready and starts a low-priority
 * thread that renders the LVGL touchscreen interface and refreshes runtime
 * synthesizer statistics.
 *
 * @return 0 on success, or a negative errno value on failure.
 */
int ui_display_init(void);

#endif /* UI_DISPLAY_H */

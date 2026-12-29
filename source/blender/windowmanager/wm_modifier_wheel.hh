/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 */

#pragma once

#include <cstdint>

#include "GHOST_Types.hh"

namespace blender {
struct bContext;
struct wmWindow;
struct wmWindowManager;
struct wmOperatorType;

void wm_modifier_wheel_init(wmWindow *win);
void wm_modifier_wheel_draw(wmWindow *win);
void wm_modifier_wheel_release(wmWindow *win, uint64_t time);
/** Consume wheel input before updating the editor cursor or emulating mouse buttons. */
bool wm_modifier_wheel_event(
    wmWindowManager *wm, wmWindow *win, GHOST_TEventType type, const void *data, uint64_t time);
void wm_modifier_wheel_popup(bContext *C, wmWindow *win, const int xy[2]);
void wm_event_modifier_wheel_set(wmWindow *win, uint8_t modifiers, uint64_t time);
void WM_OT_modifier_wheel_toggle(wmOperatorType *ot);
/** Copy the wheel/square/bar positions into each window's DNA, right before the
 * startup file is written, so they are saved inside startup.blend. */
void wm_touch_overlay_positions_sync(wmWindowManager *wm);
/** Restore the wheel/square/bar positions from the window's DNA after a startup
 * file is read; defaults when the file has none saved. */
void wm_touch_overlay_positions_apply(wmWindow *win);
/** Guarantee the mouse square after any file read (save/new/startup). */
void wm_touch_overlay_after_file_read(wmWindow *win);
/* `wm_virtual_keyboard.cc`: the KEYBOARD text bar position, for the two above.
 * Get returns false (and -1,-1) when the bar was never placed; set with -1,-1
 * returns it to its default place. */
bool wm_virtual_keyboard_bar_pos_get(float r_pos[2]);
void wm_virtual_keyboard_bar_force(wmWindow *win);
void wm_touch_keyboard_toggle(wmWindow *win);
void wm_virtual_keyboard_bar_pos_set(const float pos[2]);
}  // namespace blender

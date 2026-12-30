/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup wm
 */

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>

#ifdef __ANDROID__
#  include <android/log.h>
#endif

#include "BLI_listbase.hh"
#include "BLI_math_color_c.hh"
#include "BLI_math_constants.hh"
#include "BLI_math_vector_c.hh"
#include "BLI_math_vector_types.hh"
#include "BLI_rect.hh"

#include "DNA_screen_types.h"
#include "DNA_userdef_types.h"
#include "DNA_windowmanager_types.h"

#include "BKE_appdir.hh"
#include "BKE_context.hh"
#include "BKE_screen.hh"
#include "BKE_wm_runtime.hh"

#include "BLF_api.hh"
#include "GHOST_ISystem.hh"
#include "GPU_immediate.hh"
#include "GHOST_IWindow.hh"
#include "GPU_state.hh"

#include "UI_interface.hh"
#include "UI_interface_icons.hh"
#include "UI_resources.hh"

#include "WM_api.hh"
#include "WM_types.hh"
#include "wm_event_system.hh"
#include "wm_event_types.hh"
#include "wm.hh"
#include "wm_modifier_wheel.hh"
#include "wm_window.hh"

namespace blender {

using Wheel = bke::WindowRuntime::ModifierWheel;
using Button = Wheel::Button;
using Square = bke::WindowRuntime::MouseSquare;

/* Mouse square, defined below with the drawing code. */
static bool square_contact(wmWindow *win,
                           uint64_t device,
                           uint64_t id,
                           GHOST_TTouchPhase phase,
                           const int xy[2],
                           uint64_t time);
static void square_draw(wmWindow *win);
static bke::WindowRuntime::MouseSquare::Part square_hit_test(wmWindow *win,
                                                             const int xy[2],
                                                             int *r_letter);
static void square_send_mouse(wmWindow *win,
                              bke::WindowRuntime::MouseSquare::Part part,
                              bool press);
static bool square_keyboard_btn_hit(wmWindow *win, const int xy[2]);

static constexpr float wheel_scale = 0.9f;

static void wheel_redraw(wmWindow *win)
{
  if (bScreen *screen = WM_window_get_active_screen(win)) {
    screen->do_draw = true;
  }
}

/** The device safe area in window pixels: overlays clamp inside the
 * real usable screen of the phone (Shelby, 28/12/2026), not just the
 * native window size. Falls back to the whole window when the platform
 * reports no safe area. */
static rcti overlay_safe_rect(wmWindow *win)
{
  rcti rect;
  WM_window_safe_area_calc(win, &rect);
  const int2 size = WM_window_native_pixel_size(win);
  if (rect.xmax <= rect.xmin || rect.ymax <= rect.ymin) {
    rect = {0, size[0], 0, size[1]};
  }
  rect.xmin = std::clamp(rect.xmin, 0, size[0]);
  rect.xmax = std::clamp(rect.xmax, rect.xmin, size[0]);
  rect.ymin = std::clamp(rect.ymin, 0, size[1]);
  rect.ymax = std::clamp(rect.ymax, rect.ymin, size[1]);
  return rect;
}

/** Keyboard-panel pin persistence: "saves with use" (Shelby, 28/12/2026).
 * One byte in the user config folder; the panel position is never saved. */
static std::string kb_pin_path()
{
  const std::optional<std::string> dir = BKE_appdir_folder_id_create(BLENDER_USER_CONFIG,
                                                                     nullptr);
  return dir ? *dir + "/touch_keyboard_pin.txt" : std::string();
}

static std::string kb_size_path();
static void kb_pin_load(wmWindow *win)
{
  Square &square = win->runtime->mouse_square;
  if (square.kb_pin_loaded) {
    return;
  }
  square.kb_pin_loaded = true;
  const std::string path = kb_pin_path();
  if (!path.empty()) {
    if (FILE *file = std::fopen(path.c_str(), "rb")) {
      const int ch = std::fgetc(file);
      std::fclose(file);
      square.kb_pinned = ch == '1';
    }
  }
  /* Pin only keeps the panel from vanishing on a key combo (Shelby
   * 29/12/2026); it never forces it visible. Size saves with use too. */
  const std::string size_path = kb_size_path();
  if (!size_path.empty()) {
    if (FILE *file = std::fopen(size_path.c_str(), "rb")) {
      float sx = 1.0f, sy = 1.0f;
      if (std::fscanf(file, "%f %f", &sx, &sy) == 2) {
        square.kb_scale[0] = std::clamp(sx, 0.5f, 1.6f);
        square.kb_scale[1] = std::clamp(sy, 0.5f, 1.6f);
      }
      std::fclose(file);
    }
  }
}

static std::string kb_size_path()
{
  const std::optional<std::string> dir = BKE_appdir_folder_id_create(BLENDER_USER_CONFIG,
                                                                     nullptr);
  return dir ? *dir + "/touch_keyboard_size.txt" : std::string();
}

static void kb_size_save(const Square &square)
{
  const std::string path = kb_size_path();
  if (!path.empty()) {
    if (FILE *file = std::fopen(path.c_str(), "wb")) {
      std::fprintf(file, "%.3f %.3f\n", square.kb_scale[0], square.kb_scale[1]);
      std::fclose(file);
    }
  }
}

static void kb_pin_save(const Square &square)
{
  const std::string path = kb_pin_path();
  if (!path.empty()) {
    if (FILE *file = std::fopen(path.c_str(), "wb")) {
      std::fputc(square.kb_pinned ? '1' : '0', file);
      std::fclose(file);
    }
  }
}

static float wheel_radius(const Wheel &wheel)
{
  return (wheel.collapsed ? 1.25f : 3.15f) * UI_UNIT_X * wheel_scale;
}

static void wheel_clamp(wmWindow *win)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  const rcti safe = overlay_safe_rect(win);
  const float radius = wheel_radius(wheel);
  if (wheel.center[0] < 0.0f) {
    wheel.center[0] = safe.xmin + radius + UI_UNIT_X;
    wheel.center[1] = safe.ymin + radius + UI_UNIT_X;
  }
  const float margin = radius + 0.25f * UI_UNIT_X;
  wheel.center[0] = std::clamp(wheel.center[0],
                               safe.xmin + std::min(margin, BLI_rcti_size_x(&safe) * 0.5f),
                               safe.xmax - std::min(margin, BLI_rcti_size_x(&safe) * 0.5f));
  wheel.center[1] = std::clamp(wheel.center[1],
                               safe.ymin + std::min(margin, BLI_rcti_size_y(&safe) * 0.5f),
                               safe.ymax - std::min(margin, BLI_rcti_size_y(&safe) * 0.5f));
}

/** Angle in degrees, counter-clockwise from the right, and distance from the center in units. */
static float2 wheel_button_polar(const Button button)
{
  /* Five ring buttons 72 degrees apart with Ctrl on top. Enter and Esc only show during modal
   * operations, so they sit further out in the gaps beside the bottom pair. */
  switch (button) {
    case Button::Ctrl:
      return {90.0f, 2.15f};
    case Button::Favorites:
      return {18.0f, 2.15f};
    case Button::PenMode:
      return {-54.0f, 2.15f};
    case Button::Alt:
      return {-126.0f, 2.15f};
    case Button::Shift:
      return {162.0f, 2.15f};
    case Button::Confirm:
      return {-18.0f, 3.6f};
    case Button::Cancel:
      return {198.0f, 3.6f};
    default:
      return {0.0f, 0.0f};
  }
}

static rctf wheel_button_rect(const Wheel &wheel, const Button button)
{
  const float2 polar = wheel_button_polar(button);
  const float angle = DEG2RADF(polar.x);
  const float distance = polar.y * UI_UNIT_X * wheel_scale;
  const float x = wheel.center[0] + std::cos(angle) * distance;
  const float y = wheel.center[1] + std::sin(angle) * distance;
  const float radius = (button == Button::Handle && wheel.collapsed ? 1.25f : 1.0f) * UI_UNIT_X *
                       wheel_scale;
  return {x - radius, x + radius, y - radius, y + radius};
}

static Button wheel_hit_test(const Wheel &wheel, const int xy[2])
{
  if (!wheel.enabled) {
    return Button::None;
  }
  for (const Button button : {Button::Handle,
                              Button::Ctrl,
                              Button::Shift,
                              Button::Alt,
                              Button::Favorites,
                              Button::PenMode,
                              Button::Confirm,
                              Button::Cancel})
  {
    if ((button == Button::Confirm && (!wheel.show_confirm || wheel.pen_down)) ||
        (button == Button::Cancel && (!wheel.show_cancel || wheel.pen_down)))
    {
      continue;
    }
    const rctf rect = wheel_button_rect(wheel, button);
    const float dx = xy[0] - BLI_rctf_cent_x(&rect);
    const float dy = xy[1] - BLI_rctf_cent_y(&rect);
    const float radius = BLI_rctf_size_x(&rect) * 0.5f;
    if (dx * dx + dy * dy <= radius * radius) {
      return button;
    }
    if (wheel.collapsed) {
      break;
    }
  }
  return Button::None;
}

static bool wheel_capture_touch(void *user_data, int32_t x, int32_t y)
{
  wmWindow *win = static_cast<wmWindow *>(user_data);
  if (!win || (!win->runtime->modifier_wheel.enabled &&
               !win->runtime->mouse_square.enabled && !wm_virtual_keyboard_bar_open(win)))
  {
    return false;
  }
  wm_cursor_position_from_ghost_client_coords(win, &x, &y);
  wheel_clamp(win);
  const int xy[2] = {x, y};
  /* The text bar too: without capture its drags fell through as emulated
   * middle-button orbiting and its tap only reported on release. */
  if (wm_virtual_keyboard_bar_capture(win, xy)) {
    return true;
  }
  /* KEYBOARD is NOT captured (run #31): capture is what kept it dead in
   * relative mode while the XYZ globe, on the GHOST direct-touch path,
   * answered the finger. It goes through square_direct_touch below,
   * exactly like the globe. */
  if (wheel_hit_test(win->runtime->modifier_wheel, xy) != Button::None) {
    return true;
  }
  int letter = -1;
  return square_hit_test(win, xy, &letter) != bke::WindowRuntime::MouseSquare::Part::None;
}

/**
 * GHOST asks this on every finger motion: while a mouse-square button is latched
 * down, a finger landing elsewhere on the screen is the dragging finger and must
 * move the cursor with the button pressed, not start the usual touch emulation
 * (orbit/left-drag classification, two-finger gestures) or cancel the captured
 * contact on the square.
 */
static bool square_mouse_latched(void *user_data)
{
  wmWindow *win = static_cast<wmWindow *>(user_data);
  return win && win->runtime->mouse_square.latched_buttons != 0;
}

/** GHOST asks this on every finger motion: while trackpad mode is on, one
 * finger moves the cursor relative to where it already is (Winlator-style),
 * with tap/hold clicks at the cursor instead of where the finger landed. */
static bool square_trackpad(void *user_data)
{
  wmWindow *win = static_cast<wmWindow *>(user_data);
  return win && win->runtime->mouse_square.trackpad;
}

/**
 * Direct-touch regions (Shelby, 28/12/2026): the XYZ navigation globe and
 * the KEYBOARD status-bar button answer the finger itself, separated from
 * the screen mode -- relative trackpad or absolute touch, a finger landing
 * on them acts there instead of at the relative cursor. GHOST asks this on
 * contact down and, inside a region, reports the contact as an absolute
 * left-button press/drag at the finger.
 *
 * [PREMISSA] The exact button/gizmo rectangles are not exposed to the
 * window manager, so both regions are approximated from the layout that
 * places them: KEYBOARD is the first button at the far left of the status
 * bar (space_statusbar.py), taken as the leftmost stretch of that area;
 * the globe center/radius follow view3d_gizmo_navigate.cc (offset 10 +
 * half of U.gizmo_size_navigate_v3d from the visible top-right corner of
 * the view3d window region). Validate on the G30: tapping KEYBOARD and
 * dragging the globe with trackpad mode on.
 */
static bool square_direct_touch(void *user_data, int32_t x, int32_t y)
{
  wmWindow *win = static_cast<wmWindow *>(user_data);
  if (!win) {
    return false;
  }
  wm_cursor_position_from_ghost_client_coords(win, &x, &y);
  const int xy[2] = {x, y};
  /* KEYBOARD button, same direct path as the globe (Shelby, 30/12/2026:
   * "era pra ser clicavel que nem o gizmo xyz"). GHOST presses the left
   * button absolutely at the finger, the native status-bar button gets
   * the click and its operator toggles the command keyboard, relative
   * mode on or off, any workspace. Marker frozen like the globe. */
  if (win->runtime->mouse_square.enabled && square_keyboard_btn_hit(win, xy)) {
    auto &square = win->runtime->mouse_square;
    if (square.marker_xy[0] < 0.0f) {
      square.marker_xy[0] = float(win->runtime->eventstate->xy[0]);
      square.marker_xy[1] = float(win->runtime->eventstate->xy[1]);
    }
    square.direct_active = true;
    return true;
  }
  const bScreen *screen = WM_window_get_active_screen(win);
  if (!screen) {
    return false;
  }
  /* Cause of the run #27 report (globe/KEYBOARD only answering with
   * relative mode off): the approximated region missed the real globe,
   * and absolute touch masked the miss by clicking at the finger anyway;
   * in relative mode the tap landed at the cursor instead. Fix at the
   * cause: scan every area (no early false on the first area containing
   * the point), accept the whole top-right corner box of the view3d
   * window region where the globe and its mini buttons live, and let
   * KEYBOARD be captured as its own contact (tap = command keyboard,
   * hold = text bar) instead of guessing its button rectangle here. */
  for (const ScrArea &area : screen->areabase) {
    if (area.spacetype != SPACE_VIEW3D || !BLI_rcti_isect_pt_v(&area.totrct, xy)) {
      continue;
    }
    for (const ARegion &region : area.regionbase) {
      if (region.regiontype != RGN_TYPE_WINDOW) {
        continue;
      }
      const float radius = (U.gizmo_size_navigate_v3d * 0.5f) * UI_SCALE_FAC;
      const float cx = region.winrct.xmax - UI_SCALE_FAC * (10.0f + U.gizmo_size_navigate_v3d * 0.5f);
      const float cy = region.winrct.ymax - UI_SCALE_FAC * (10.0f + U.gizmo_size_navigate_v3d * 0.5f);
      const float dx = xy[0] - cx, dy = xy[1] - cy;
      const float reach = radius * 1.7f;
      const bool in_corner = xy[0] > region.winrct.xmax - reach * 1.6f &&
                             xy[1] > region.winrct.ymax - reach * 2.2f;
      if (dx * dx + dy * dy <= reach * reach || in_corner) {
        /* Freeze the relative marker where it sits for the whole direct
         * contact (Shelby, 29/12/2026): the finger orbits the globe,
         * the marker does not follow it. Cleared on the touch button
         * release in wm_modifier_wheel_event. */
        auto &square = win->runtime->mouse_square;
        if (square.marker_xy[0] < 0.0f) {
          square.marker_xy[0] = float(win->runtime->eventstate->xy[0]);
          square.marker_xy[1] = float(win->runtime->eventstate->xy[1]);
        }
        square.direct_active = true;
        return true;
      }
    }
  }
  return false;
}

/** KEYBOARD button zone: the bottom-left corner of the window, where the
 * rectangular KEYBOARD button sits in every workspace. Deliberately not
 * derived from the status-bar area rect: that derivation is what the
 * captured-contact path used through runs #28-#30 and the button stayed
 * dead in relative mode on the G30 while the globe (corner box, direct
 * path) worked. Generous like the globe corner box; a finger landing
 * just beside the button clicks the status bar there and nothing else. */
static bool square_keyboard_btn_hit(wmWindow * /*win*/, const int xy[2])
{
  return xy[0] >= 0 && xy[0] < int(11.0f * UI_UNIT_X) && xy[1] >= 0 &&
         xy[1] < int(2.4f * UI_UNIT_Y);
}

/* KEYBOARD direct press tracking: tap lets the native button toggle the
 * command keyboard; holding 500ms forces the text bar instead and the
 * release is consumed so the operator does not also toggle. */
static uint64_t kb_btn_down_time = 0;
static bool kb_btn_down = false;
static bool kb_btn_hold_fired = false;
/* Middle latch temporarily released for a direct-touch contact
 * (KEYBOARD/globe): with the middle button held, the orbit modal ate
 * the KEYBOARD click and mirrored the camera instead of opening the
 * keyboard (Shelby 30/12/2026, scroll lock + relative mode). Re-pressed
 * from the draw loop, after the release event has been handled. */
static bool direct_repress_middle = false;

void wm_modifier_wheel_init(wmWindow *win)
{
  Wheel &wheel = win->runtime->modifier_wheel;
#ifdef __ANDROID__
  /* Outside the initialized guard on purpose: if the window runtime is ever
   * recreated with initialized already set, the guard below would skip the
   * only place that turns the mouse square on and it would stay invisible
   * for the whole session (run #19 report: gone since app opening). */
  win->runtime->mouse_square.enabled = true;
  kb_pin_load(win);
#endif
  if (!wheel.initialized) {
#ifdef __ANDROID__
    wheel.enabled = true;
    win->runtime->mouse_square.enabled = true;
#endif
    wheel.initialized = true;
    win->runtime->physical_modifiers = win->runtime->eventstate->modifier;
    copy_v2_v2_int(wheel.pointer_xy, win->runtime->eventstate->xy);
  }
  static_cast<GHOST_IWindow *>(win->runtime->ghostwin)
      ->setTouchCaptureCallback(wheel_capture_touch);
  static_cast<GHOST_IWindow *>(win->runtime->ghostwin)
      ->setTouchLatchCallback(square_mouse_latched);
  static_cast<GHOST_IWindow *>(win->runtime->ghostwin)
      ->setTouchTrackpadCallback(square_trackpad);
  static_cast<GHOST_IWindow *>(win->runtime->ghostwin)
      ->setTouchDirectCallback(square_direct_touch);
}

static bool wheel_has_modal_interaction(const wmWindow *win)
{
  /* The Screen Editing keymap is always present in the modal handler list. */
  for (const wmEventHandler &handler : win->runtime->modalhandlers) {
    if (ELEM(handler.type, WM_HANDLER_TYPE_UI, WM_HANDLER_TYPE_OP)) {
      return true;
    }
  }
  return false;
}

static int wheel_button_modifier(const Button button)
{
  switch (button) {
    case Button::Ctrl:
      return KM_CTRL;
    case Button::Shift:
      return KM_SHIFT;
    case Button::Alt:
      return KM_ALT;
    default:
      return 0;
  }
}

static void wheel_button_activate(wmWindow *win, const Button button, const uint64_t time)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  if (const int modifier = wheel_button_modifier(button)) {
    wm_event_modifier_wheel_set(win, wheel.modifiers ^ modifier, time);
  }
  else if (button == Button::Handle) {
    wheel.collapsed = !wheel.collapsed;
    wheel_clamp(win);
  }
  else if (button == Button::Favorites) {
    /* Toggle the menu when processing the event queue, where a context is available. */
    wmEvent event = *win->runtime->eventstate;
    event.type = EVT_MODIFIER_WHEEL_MENU;
    event.val = KM_PRESS;
    event.flag = eWM_EventFlag(0);
    event.utf8_buf[0] = '\0';
    WM_event_add(win, &event);
  }
  else if (button == Button::PenMode) {
    U.tablet_flag ^= USER_TABLET_TOUCH_DRAWING;
    U.runtime.is_dirty = true;
  }
  else if (ELEM(button, Button::Confirm, Button::Cancel)) {
    /* Wheel input leaves the editor cursor in place. Send unmodified Enter/Esc. */
    wmEvent event{};
    copy_v2_v2_int(event.xy, win->runtime->eventstate->xy);
    copy_v2_v2_int(event.prev_xy, event.xy);
    event.type = button == Button::Confirm ? EVT_RETKEY : EVT_ESCKEY;
    event.val = KM_PRESS;
    WM_event_add(win, &event);
    event.val = KM_RELEASE;
    WM_event_add(win, &event);
  }
}

static void wheel_contact(wmWindow *win,
                          const uint64_t device,
                          const uint64_t id,
                          const bool pointer,
                          const GHOST_TTouchPhase phase,
                          const int xy[2],
                          const uint64_t time)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  int index = -1;
  for (const int i : wheel.contacts.index_range()) {
    const Wheel::Contact &contact = wheel.contacts[i];
    if (contact.device == device && contact.id == id && contact.pointer == pointer) {
      index = i;
      break;
    }
  }
  if (phase == GHOST_TTouchPhase::Down) {
    if (index != -1) {
      wheel.contacts.remove_and_reorder(index);
    }
    const Button button = wheel_hit_test(wheel, xy);
    if (button != Button::None) {
      /* Moving the handle while another control is held would move its release target. */
      for (const Wheel::Contact &contact : wheel.contacts) {
        if (button == Button::Handle || contact.button == Button::Handle) {
          return;
        }
      }
      Wheel::Contact contact{
          device, id, button, {float(xy[0]), float(xy[1])}, {wheel.center[0], wheel.center[1]}};
      contact.pointer = pointer;
      wheel.contacts.append(contact);
      /* Toggle modifiers on press so the finger can leave the button before release. */
      if (wheel_button_modifier(button)) {
        wheel_button_activate(win, button, time);
      }
      wheel_redraw(win);
    }
    return;
  }
  if (index == -1) {
    return;
  }
  Wheel::Contact &contact = wheel.contacts[index];
  const float dx = xy[0] - contact.start[0], dy = xy[1] - contact.start[1];
  const float threshold = 5.0f * UI_SCALE_FAC;
  contact.moved |= dx * dx + dy * dy > threshold * threshold;
  if (phase == GHOST_TTouchPhase::Motion && contact.button == Button::Handle && contact.moved) {
    wheel.center[0] = contact.center[0] + dx;
    wheel.center[1] = contact.center[1] + dy;
    wheel_clamp(win);
  }
  if (phase == GHOST_TTouchPhase::Up || phase == GHOST_TTouchPhase::Cancel) {
    const Button button = contact.button;
    const bool activate = phase == GHOST_TTouchPhase::Up && !wheel_button_modifier(button) &&
                          !contact.moved && wheel_hit_test(wheel, xy) == button;
    wheel.contacts.remove_and_reorder(index);
    if (activate) {
      wheel_button_activate(win, button, time);
    }
  }
  wheel_redraw(win);
}

void wm_modifier_wheel_release(wmWindow *win, const uint64_t time)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  wm_event_modifier_wheel_set(win, 0, time);
  wheel.contacts.clear();
  auto &square = win->runtime->mouse_square;
  if (square.held_buttons & 1u) {
    square_send_mouse(win, bke::WindowRuntime::MouseSquare::Part::Left, false);
  }
  if (square.held_buttons & 2u) {
    square_send_mouse(win, bke::WindowRuntime::MouseSquare::Part::Right, false);
  }
  if (square.held_buttons & 4u) {
    square_send_mouse(win, bke::WindowRuntime::MouseSquare::Part::Scroll, false);
  }
  square.held_buttons = 0;
  square.latched_buttons = 0;
  square.last_tap_time[0] = square.last_tap_time[1] = square.last_tap_time[2] = 0;
  square.contacts.clear();
  square.letters_open = false;
  square.trackpad = false;
  wheel.hover = Button::None;
  wheel.pointer_buttons = 0;
  wheel.pen_down = false;
  wheel_redraw(win);
}

bool wm_modifier_wheel_event(wmWindowManager *wm,
                             wmWindow *win,
                             const GHOST_TEventType type,
                             const void *data,
                             const uint64_t time)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  if (type == GHOST_kEventTouch) {
    const auto &touch = *static_cast<const GHOST_TEventTouchData *>(data);
    int xy[2] = {touch.x, touch.y};
    wm_cursor_position_from_ghost_client_coords(win, &xy[0], &xy[1]);
    if (!wm_virtual_keyboard_bar_touch(
            wm, win, touch.device_id, touch.contact_id, int(touch.phase), xy) &&
        !square_contact(win, touch.device_id, touch.contact_id, touch.phase, xy, time))
    {
      wheel_contact(win, touch.device_id, touch.contact_id, false, touch.phase, xy, time);
    }
    return true;
  }
  if (type == GHOST_kEventCursorHoverClear) {
    if (wheel.hover != Button::None) {
      wheel.hover = Button::None;
      wheel_redraw(win);
    }
    return false;
  }
  if (type == GHOST_kEventCursorMove) {
    const auto &cursor = *static_cast<const GHOST_TEventCursorData *>(data);
    /* Trackpad motion is touch-flagged, so nothing downstream tags a
     * redraw for it: no button is held, hover is touch-suppressed, and the
     * cursor marker only repainted on incidental redraws -- the run #24
     * report of a marker at almost 0 fps that barely moved, even though
     * the cursor position itself was advancing. Tag the screen draw here
     * (region buffers are blitted, not re-rendered) and let the event
     * continue to the editors, so this works in every editor, sculpt
     * included. */
    if (cursor.is_touch && win->runtime->mouse_square.trackpad) {
      wheel_redraw(win);
      /* The marker follows relative motion only; direct-touch motion
       * (globe drag) leaves it where it was. */
      auto &square = win->runtime->mouse_square;
      if (!square.direct_active) {
        int mxy[2] = {cursor.x, cursor.y};
        wm_cursor_position_from_ghost_client_coords(win, &mxy[0], &mxy[1]);
        square.marker_xy[0] = float(mxy[0]);
        square.marker_xy[1] = float(mxy[1]);
      }
    }
    /* Modifier wheel ignores pen input. */
    if (cursor.is_touch || cursor.tablet.Active != GHOST_kTabletModeNone) {
      return false;
    }
    wheel.pointer_xy[0] = cursor.x;
    wheel.pointer_xy[1] = cursor.y;
    wm_cursor_position_from_ghost_screen_coords(win, &wheel.pointer_xy[0], &wheel.pointer_xy[1]);
    if (wheel.captured_buttons) {
      wheel_contact(win, 0, 0, true, GHOST_TTouchPhase::Motion, wheel.pointer_xy, time);
      return true;
    }
    const Button hover = wheel.pointer_buttons ? Button::None :
                                                 wheel_hit_test(wheel, wheel.pointer_xy);
    if (hover != wheel.hover) {
      if (wheel.hover == Button::None && hover != Button::None &&
          !wheel_has_modal_interaction(win) && !win->runtime->touch_drag_active)
      {
        wm_event_add_ghostevent(wm, win, GHOST_kEventCursorHoverClear, nullptr, time);
      }
      wheel.hover = hover;
      wheel_redraw(win);
    }
    return hover != Button::None;
  }
  if (ELEM(type, GHOST_kEventButtonDown, GHOST_kEventButtonUp)) {
    const auto &button = *static_cast<const GHOST_TEventButtonData *>(data);
    /* Captured touch is handled by GHOST_kEventTouch, not its emulated mouse events. */
    if (button.is_touch) {
      const int xy[2] = {win->runtime->eventstate->xy[0],
                         win->runtime->eventstate->xy[1]};
      if (type == GHOST_kEventButtonDown &&
          win->runtime->mouse_square.enabled && square_keyboard_btn_hit(win, xy))
      {
        kb_btn_down = true;
        kb_btn_hold_fired = false;
        kb_btn_down_time = time;
      }
      if (type == GHOST_kEventButtonDown && button.button == GHOST_kButtonMaskLeft &&
          win->runtime->mouse_square.direct_active &&
          (win->runtime->mouse_square.latched_buttons & 4u) != 0)
      {
        square_send_mouse(win, bke::WindowRuntime::MouseSquare::Part::Scroll, false);
        direct_repress_middle = true;
      }
      if (type == GHOST_kEventButtonUp) {
        win->runtime->mouse_square.direct_active = false;
        if (kb_btn_down) {
          kb_btn_down = false;
          if (kb_btn_hold_fired) {
            /* Hold already forced the text bar: swallow the release so
             * the native KEYBOARD operator does not also toggle. */
            kb_btn_hold_fired = false;
            return true;
          }
        }
      }
      return false;
    }
    const uint32_t mask = button.button;
    const bool down = type == GHOST_kEventButtonDown;
    if (button.tablet.Active != GHOST_kTabletModeNone) {
      if (mask == GHOST_kButtonMaskLeft) {
        wheel.pen_down = down;
        wheel_redraw(win);
      }
      return false;
    }
    if (down && !wheel.pointer_buttons && wheel_hit_test(wheel, wheel.pointer_xy) != Button::None)
    {
      wheel.captured_buttons |= mask;
      if (mask == GHOST_kButtonMaskLeft) {
        wheel_contact(win, 0, 0, true, GHOST_TTouchPhase::Down, wheel.pointer_xy, time);
      }
      return true;
    }
    if (wheel.captured_buttons & mask) {
      if (!down) {
        wheel.captured_buttons &= ~mask;
        if (mask == GHOST_kButtonMaskLeft) {
          wheel_contact(win, 0, 0, true, GHOST_TTouchPhase::Up, wheel.pointer_xy, time);
        }
      }
      return true;
    }
    SET_FLAG_FROM_TEST(wheel.pointer_buttons, down, mask);
  }
  return false;
}

void wm_modifier_wheel_popup(bContext *C, wmWindow *win, const int xy[2])
{
  const Wheel &wheel = win->runtime->modifier_wheel;
  bScreen *screen = WM_window_get_active_screen(win);
  if (!wheel.enabled || !screen) {
    return;
  }

  /* Wheel input leaves the editor cursor in place. */
  ScrArea *area = BKE_screen_find_area_xy(screen, SPACE_TYPE_ANY, xy);
  if (!area) {
    area = screen->areabase.first();
  }
  if (!area) {
    return;
  }
  ARegion *region = BKE_area_find_region_xy(area, RGN_TYPE_ANY, xy);
  if (!region) {
    region = BKE_area_find_region_type(area, RGN_TYPE_WINDOW);
  }
  if (!region) {
    return;
  }

  wmWindow *previous_window = CTX_wm_window(C);
  ScrArea *previous_area = CTX_wm_area(C);
  ARegion *previous_region = CTX_wm_region(C);
  CTX_wm_window_set(C, win);
  CTX_wm_area_set(C, area);
  CTX_wm_region_set(C, region);
  const int anchor[2] = {int(wheel.center[0] + wheel_radius(wheel) + UI_UNIT_X),
                         int(wheel.center[1])};
  WM_tooltip_clear(C, win);
  if (!ui::popup_menu_close_by_name(C, win, "SCREEN_MT_user_menu")) {
    ui::popup_menu_invoke(C, "SCREEN_MT_user_menu", nullptr, anchor);
  }
  CTX_wm_window_set(C, previous_window);
  CTX_wm_area_set(C, previous_area);
  CTX_wm_region_set(C, previous_region);
}

static void wheel_draw_icon(const int icon,
                            const float x,
                            const float y,
                            const float size,
                            const uchar color[4],
                            const bool active)
{
  /* Some input icons, such as Ctrl, are wider than a single key. */
  const float offset = ui::event_icon_offset(icon);
  const float width = size * (offset >= 2.0f ? 2.0f : offset >= 1.0f ? 1.5f : 1.0f);
  ui::icon_draw_ex(x - width * 0.5f,
                   y - size * 0.5f,
                   icon,
                   ICON_DEFAULT_HEIGHT / size,
                   color[3] / 255.0f,
                   0.0f,
                   color,
                   false,
                   UI_NO_ICON_OVERLAY_TEXT,
                   active);
}

static void wheel_draw_button(const Wheel &wheel, const Button button, const int icon)
{
  const uiWidgetColors &colors = ui::theme::theme_get()->tui.wcol_toolbar_item;
  const bool active = (wheel.modifiers & wheel_button_modifier(button)) != 0;
  float fill[4], outline[4];
  rgba_uchar_to_float(fill, active ? colors.inner_sel : colors.inner);
  rgba_uchar_to_float(outline, colors.outline);
  bool pressed = false;
  for (const Wheel::Contact &contact : wheel.contacts) {
    pressed |= contact.button == button && !contact.moved;
  }
  if (wheel.hover == button || pressed) {
    for (int i = 0; i < 3; i++) {
      fill[i] = std::min(fill[i] + 0.08f, 1.0f);
    }
  }
  const rctf rect = wheel_button_rect(wheel, button);
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(
      &rect, fill, nullptr, 0.0f, outline, UI_SCALE_FAC, BLI_rctf_size_x(&rect) * 0.5f);
  const uchar *text = active ? colors.text_sel : colors.text;
  const float x = BLI_rctf_cent_x(&rect);
  const float y = BLI_rctf_cent_y(&rect);
  const float unit = UI_UNIT_X * wheel_scale;
  const bool show_modifiers = button == Button::Handle && wheel.collapsed && wheel.modifiers;
  wheel_draw_icon(icon, x, y + (show_modifiers ? 0.25f * unit : 0.0f), unit, text, active);
  if (show_modifiers) {
    const int icons[] = {ICON_EVENT_CTRL, ICON_EVENT_SHIFT, ICON_EVENT_ALT};
    const int modifiers[] = {KM_CTRL, KM_SHIFT, KM_ALT};
    for (int i = 0; i < 3; i++) {
      if (wheel.modifiers & modifiers[i]) {
        wheel_draw_icon(icons[i],
                        x + (i - 1) * 0.75f * unit,
                        y - 0.65f * unit,
                        0.4f * unit,
                        colors.text_sel,
                        true);
      }
    }
  }
}


/* -------------------------------------------------------------------- */
/** \name Mouse square (Shelby, 26/12/2026)
 *
 * Floating frame (Shelby's design, approved on tappable previews
 * 28/12/2026): a scroll bar down the left side (drag = mouse wheel at the
 * cursor, tap = middle click, double-tap latches the middle button so
 * another finger orbits), half-height lock buttons over the two click
 * squares (native MOUSE_LMB/RMB icons, no text; one tap latches that
 * click, double-tapping the clicks themselves no longer does), and a
 * bottom row of two squares the same size as the clicks: the letter panel
 * (rows of five, ABCDE / FGHIJ / ..., three rows visible, sliding
 * vertically, letters fire with the wheel's latched Ctrl/Alt/Shift and
 * the grid closes) and the relative-trackpad switch. Repositions like the
 * wheel: drag the frame or either bottom button; tap acts. Click-button
 * size is untouched from the approved square; the frame grows around it.
 * \{ */

using SquarePart = Square::Part;


static float square_unit()
{
  return UI_UNIT_X * wheel_scale;
}

static float2 square_frame_size()
{
  const float u = square_unit();
  /* Scroll slider + gap + the two approved 2.2u-wide click columns +
   * gap + the middle-lock strip on the right (Shelby, 28/12/2026), and
   * bottom squares + clicks + half-height locks stacked with gaps. */
  return {7.3f * u, 6.925f * u};
}

static void square_clamp(wmWindow *win)
{
  Square &square = win->runtime->mouse_square;
  const rcti safe = overlay_safe_rect(win);
  const float2 frame = square_frame_size();
  /* Born bottom-right with a margin inside the device safe area, and
   * reborn there whenever the frame is not really on screen: non-finite,
   * or less than half of it inside the safe area. Runs on every draw
   * (via square_layout), so it self-heals after rotation/resize. The
   * final clamp keeps the whole set inside the safe area with a small
   * margin, following the real screen size of the device. */
  const float margin = 0.15f * square_unit();
  const bool placed = !(square.pos[0] == -1.0f && square.pos[1] == -1.0f) &&
                      std::isfinite(square.pos[0]) && std::isfinite(square.pos[1]) &&
                      square.pos[0] + frame.x * 0.5f > safe.xmin &&
                      square.pos[0] + frame.x * 0.5f < safe.xmax &&
                      square.pos[1] + frame.y * 0.5f > safe.ymin &&
                      square.pos[1] + frame.y * 0.5f < safe.ymax;
  if (!placed) {
    square.pos[0] = std::max(float(safe.xmin), safe.xmax - frame.x - square_unit());
    square.pos[1] = safe.ymin + square_unit();
  }
  /* No IME lift: the square stays exactly where the user left it, like the
   * modifier wheel. The phone keyboard may cover it while the text bar is
   * open; it never jumps and needs no restore. */
  square.pos[0] = std::clamp(square.pos[0],
                             safe.xmin + margin,
                             std::max(safe.xmin + margin, safe.xmax - frame.x - margin));
  square.pos[1] = std::clamp(square.pos[1],
                             safe.ymin + margin,
                             std::max(safe.ymin + margin, safe.ymax - frame.y - margin));
}

struct SquareLayout {
  rctf frame, scroll_bar, lock_left, lock_right, left, right, letters, trackpad_btn;
  rctf lock_middle, panel, panel_bar, pin_btn;
  float gap, pad, key_unit, key_unit_x, key_unit_y;
};

static SquareLayout square_layout(wmWindow *win)
{
  square_clamp(win);
  const Square &square = win->runtime->mouse_square;
  const float u = square_unit();
  const float pad = 0.6f * u, gap = 0.3f * u;
  const float2 size = square_frame_size();
  const float x = square.pos[0], y = square.pos[1];
  /* Click squares keep their approved size; every other button derives
   * from it (locks half its height, bottom row the same square). */
  const float btn_w = 2.2f * u, btn_h = 2.05f * u, lock_h = btn_h * 0.5f;
  const float col_x = x + pad;
  const float scroll_x = col_x + btn_w + gap;
  const float col2_x = scroll_x + 1.1f * u + gap;
  const float bottom_y = y + pad;
  const float click_y = bottom_y + btn_h + gap;
  const float lock_y = click_y + btn_h + gap;
  SquareLayout layout;
  layout.pad = pad;
  layout.gap = gap;
  layout.frame = {x, x + size.x, y, y + size.y};
  layout.scroll_bar = {scroll_x, scroll_x + 1.1f * u, y + pad, y + size.y - pad};
  layout.lock_left = {col_x, col_x + btn_w, lock_y, lock_y + lock_h};
  layout.lock_right = {col2_x, col2_x + btn_w, lock_y, lock_y + lock_h};
  layout.left = {col_x, col_x + btn_w, click_y, click_y + btn_h};
  layout.right = {col2_x, col2_x + btn_w, click_y, click_y + btn_h};
  layout.letters = {col_x, col_x + btn_w, bottom_y, bottom_y + btn_h};
  /* Scroll lock moved into the old panel button's square (Shelby
   * 29/12/2026); the right strip is gone, frame narrower. */
  layout.lock_middle = layout.letters;
  layout.trackpad_btn = {col2_x, col2_x + btn_w, bottom_y, bottom_y + btn_h};
  /* 100% keyboard panel: its own movable window, not glued to the square.
   * Key unit fits the safe width (22.8 units of keys) and height, capped
   * so keys stay as large as the compact format allows on the phone. */
  const rcti safe = overlay_safe_rect(win);
  const float safe_w = float(BLI_rcti_size_x(&safe));
  const float safe_h = float(BLI_rcti_size_y(&safe));
  const float base_ku = std::clamp(std::min(safe_w * 0.97f / 23.3f, safe_h * 0.92f / 7.6f),
                                   0.42f * u,
                                   0.8f * u);
  Square &square_scale = win->runtime->mouse_square;
  const float max_sx = std::max(0.5f, safe_w / (23.3f * base_ku));
  const float max_sy = std::max(0.5f, safe_h / (7.75f * base_ku));
  square_scale.kb_scale[0] = std::clamp(square_scale.kb_scale[0], 0.5f, std::min(1.6f, max_sx));
  square_scale.kb_scale[1] = std::clamp(square_scale.kb_scale[1], 0.5f, std::min(1.6f, max_sy));
  layout.key_unit_x = base_ku * square_scale.kb_scale[0];
  layout.key_unit_y = base_ku * square_scale.kb_scale[1];
  layout.key_unit = layout.key_unit_y;
  const float ku = layout.key_unit_y;
  const float panel_w = 23.3f * layout.key_unit_x;
  const float panel_h = 7.75f * ku;
  Square &square_mut = win->runtime->mouse_square;
  if (square_mut.kb_pos[0] < 0.0f || !std::isfinite(square_mut.kb_pos[0]) ||
      !std::isfinite(square_mut.kb_pos[1]))
  {
    /* Initial place = old letter panel's place (Shelby 29/12/2026):
     * glued above the mouse square, right edges aligned, but loose
     * afterwards; reopening returns here. Below the square if no room. */
    const float2 frame = square_frame_size();
    square_mut.kb_pos[0] = square.pos[0] + frame.x - panel_w;
    square_mut.kb_pos[1] = square.pos[1] + frame.y + 0.3f * u;
    if (square_mut.kb_pos[1] + panel_h > safe.ymax) {
      square_mut.kb_pos[1] = square.pos[1] - panel_h - 0.3f * u;
    }
  }
  square_mut.kb_pos[0] = std::clamp(square_mut.kb_pos[0],
                                    float(safe.xmin),
                                    std::max(float(safe.xmin), safe.xmax - panel_w));
  square_mut.kb_pos[1] = std::clamp(square_mut.kb_pos[1],
                                    float(safe.ymin),
                                    std::max(float(safe.ymin), safe.ymax - panel_h));
  layout.panel = {square_mut.kb_pos[0],
                  square_mut.kb_pos[0] + panel_w,
                  square_mut.kb_pos[1],
                  square_mut.kb_pos[1] + panel_h};
  /* Extra top strip, the height of the pin button, holding the pin. */
  layout.panel_bar = {layout.panel.xmin,
                      layout.panel.xmax,
                      layout.panel.ymax - 1.25f * ku,
                      layout.panel.ymax};
  layout.pin_btn = {layout.panel.xmax - 1.25f * layout.key_unit_x,
                    layout.panel.xmax - 0.25f * layout.key_unit_x,
                    layout.panel.ymax - 1.25f * ku,
                    layout.panel.ymax - 0.25f * ku};
  return layout;
}

static bool square_rect_contains(const rctf &rect, const int xy[2])
{
  return xy[0] >= rect.xmin && xy[0] <= rect.xmax && xy[1] >= rect.ymin && xy[1] <= rect.ymax;
}

/** One key of the compact 100% keyboard panel (Shelby, 28/12/2026):
 * physical-keyboard format in a smaller window -- main block, navigation
 * block and right numpad -- without Ctrl/Alt/Shift, which already live
 * on the modifier wheel; combine by latching there and tapping here.
 * Coordinates are key units from the panel's key area top-left, rows
 * counting down. `kind`: 0 normal, 1 Caps toggle, 2 NumLock toggle,
 * 10+d numpad digit d (navigation meaning when NumLock is off). */
struct KbKey {
  float x, row, w, h;
  wmEventType type;
  const char *label;
  int kind;
};

/* Block offsets: main 15 units, gap, navigation 3, gap, numpad 4. */
static constexpr float kb_nav_x = 15.4f;
static constexpr float kb_pad_x = 18.8f;

static const KbKey kb_keys[] = {
    /* Function row. */
    {0, 0, 1, 1, EVT_ESCKEY, "Esc", 0},
    {1, 0, 1, 1, EVT_F1KEY, "F1", 0}, {2, 0, 1, 1, EVT_F2KEY, "F2", 0},
    {3, 0, 1, 1, EVT_F3KEY, "F3", 0}, {4, 0, 1, 1, EVT_F4KEY, "F4", 0},
    {5, 0, 1, 1, EVT_F5KEY, "F5", 0}, {6, 0, 1, 1, EVT_F6KEY, "F6", 0},
    {7, 0, 1, 1, EVT_F7KEY, "F7", 0}, {8, 0, 1, 1, EVT_F8KEY, "F8", 0},
    {9, 0, 1, 1, EVT_F9KEY, "F9", 0}, {10, 0, 1, 1, EVT_F10KEY, "F10", 0},
    {11, 0, 1, 1, EVT_F11KEY, "F11", 0}, {12, 0, 1, 1, EVT_F12KEY, "F12", 0},
    {kb_nav_x + 2, 0, 1, 1, EVT_PAUSEKEY, "Pau", 0},
    /* Number row. */
    {0, 1, 1, 1, EVT_ACCENTGRAVEKEY, "`", 0},
    {1, 1, 1, 1, EVT_ONEKEY, "1", 0}, {2, 1, 1, 1, EVT_TWOKEY, "2", 0},
    {3, 1, 1, 1, EVT_THREEKEY, "3", 0}, {4, 1, 1, 1, EVT_FOURKEY, "4", 0},
    {5, 1, 1, 1, EVT_FIVEKEY, "5", 0}, {6, 1, 1, 1, EVT_SIXKEY, "6", 0},
    {7, 1, 1, 1, EVT_SEVENKEY, "7", 0}, {8, 1, 1, 1, EVT_EIGHTKEY, "8", 0},
    {9, 1, 1, 1, EVT_NINEKEY, "9", 0}, {10, 1, 1, 1, EVT_ZEROKEY, "0", 0},
    {11, 1, 1, 1, EVT_MINUSKEY, "-", 0}, {12, 1, 1, 1, EVT_EQUALKEY, "=", 0},
    {13, 1, 2, 1, EVT_BACKSPACEKEY, "Bksp", 0},
    {kb_nav_x, 1, 1, 1, EVT_INSERTKEY, "Ins", 0},
    {kb_nav_x + 1, 1, 1, 1, EVT_HOMEKEY, "Home", 0},
    {kb_nav_x + 2, 1, 1, 1, EVT_PAGEUPKEY, "PgUp", 0},
    {kb_pad_x, 1, 1, 1, EVT_UNKNOWNKEY, "Num", 2},
    {kb_pad_x + 1, 1, 1, 1, EVT_PADSLASHKEY, "/", 0},
    {kb_pad_x + 2, 1, 1, 1, EVT_PADASTERKEY, "*", 0},
    {kb_pad_x + 3, 1, 1, 1, EVT_PADMINUS, "-", 0},
    /* QWERTY row. */
    {0, 2, 1.5f, 1, EVT_TABKEY, "Tab", 0},
    {1.5f, 2, 1, 1, EVT_QKEY, "Q", 0}, {2.5f, 2, 1, 1, EVT_WKEY, "W", 0},
    {3.5f, 2, 1, 1, EVT_EKEY, "E", 0}, {4.5f, 2, 1, 1, EVT_RKEY, "R", 0},
    {5.5f, 2, 1, 1, EVT_TKEY, "T", 0}, {6.5f, 2, 1, 1, EVT_YKEY, "Y", 0},
    {7.5f, 2, 1, 1, EVT_UKEY, "U", 0}, {8.5f, 2, 1, 1, EVT_IKEY, "I", 0},
    {9.5f, 2, 1, 1, EVT_OKEY, "O", 0}, {10.5f, 2, 1, 1, EVT_PKEY, "P", 0},
    {11.5f, 2, 1, 1, EVT_LEFTBRACKETKEY, "[", 0},
    {12.5f, 2, 1, 1, EVT_RIGHTBRACKETKEY, "]", 0},
    {13.5f, 2, 1.5f, 1, EVT_BACKSLASHKEY, "\\", 0},
    {kb_nav_x, 2, 1, 1, EVT_DELKEY, "Del", 0},
    {kb_nav_x + 1, 2, 1, 1, EVT_ENDKEY, "End", 0},
    {kb_nav_x + 2, 2, 1, 1, EVT_PAGEDOWNKEY, "PgDn", 0},
    {kb_pad_x, 2, 1, 1, EVT_PAD7, "7", 17}, {kb_pad_x + 1, 2, 1, 1, EVT_PAD8, "8", 18},
    {kb_pad_x + 2, 2, 1, 1, EVT_PAD9, "9", 19},
    {kb_pad_x + 3, 2, 1, 2, EVT_PADPLUSKEY, "+", 0},
    /* Home row. */
    {0, 3, 1.75f, 1, EVT_CAPSLOCKKEY, "Caps", 1},
    {1.75f, 3, 1, 1, EVT_AKEY, "A", 0}, {2.75f, 3, 1, 1, EVT_SKEY, "S", 0},
    {3.75f, 3, 1, 1, EVT_DKEY, "D", 0}, {4.75f, 3, 1, 1, EVT_FKEY, "F", 0},
    {5.75f, 3, 1, 1, EVT_GKEY, "G", 0}, {6.75f, 3, 1, 1, EVT_HKEY, "H", 0},
    {7.75f, 3, 1, 1, EVT_JKEY, "J", 0}, {8.75f, 3, 1, 1, EVT_KKEY, "K", 0},
    {9.75f, 3, 1, 1, EVT_LKEY, "L", 0},
    {10.75f, 3, 1, 1, EVT_SEMICOLONKEY, ";", 0},
    {11.75f, 3, 1, 1, EVT_QUOTEKEY, "'", 0},
    {12.75f, 3, 2.25f, 1, EVT_RETKEY, "Enter", 0},
    {kb_pad_x, 3, 1, 1, EVT_PAD4, "4", 14}, {kb_pad_x + 1, 3, 1, 1, EVT_PAD5, "5", 15},
    {kb_pad_x + 2, 3, 1, 1, EVT_PAD6, "6", 16},
    /* Bottom letter row: no Shift (wheel), keys keep physical places. */
    {2.25f, 4, 1, 1, EVT_ZKEY, "Z", 0}, {3.25f, 4, 1, 1, EVT_XKEY, "X", 0},
    {4.25f, 4, 1, 1, EVT_CKEY, "C", 0}, {5.25f, 4, 1, 1, EVT_VKEY, "V", 0},
    {6.25f, 4, 1, 1, EVT_BKEY, "B", 0}, {7.25f, 4, 1, 1, EVT_NKEY, "N", 0},
    {8.25f, 4, 1, 1, EVT_MKEY, "M", 0}, {9.25f, 4, 1, 1, EVT_COMMAKEY, ",", 0},
    {10.25f, 4, 1, 1, EVT_PERIODKEY, ".", 0}, {11.25f, 4, 1, 1, EVT_SLASHKEY, "/", 0},
    {kb_nav_x + 1, 4, 1, 1, EVT_UPARROWKEY, "^", 0},
    {kb_pad_x, 4, 1, 1, EVT_PAD1, "1", 11}, {kb_pad_x + 1, 4, 1, 1, EVT_PAD2, "2", 12},
    {kb_pad_x + 2, 4, 1, 1, EVT_PAD3, "3", 13},
    {kb_pad_x + 3, 4, 1, 2, EVT_PADENTER, "Ent", 0},
    /* Space row: wide space where the removed modifiers would sit. */
    {3, 5, 9, 1, EVT_SPACEKEY, "Space", 0},
    {kb_nav_x, 5, 1, 1, EVT_LEFTARROWKEY, "<", 0},
    {kb_nav_x + 1, 5, 1, 1, EVT_DOWNARROWKEY, "v", 0},
    {kb_nav_x + 2, 5, 1, 1, EVT_RIGHTARROWKEY, ">", 0},
    {kb_pad_x, 5, 2, 1, EVT_PAD0, "0", 10},
    {kb_pad_x + 2, 5, 1, 1, EVT_PADPERIOD, ".", 20},
};
static constexpr int kb_key_count = int(sizeof(kb_keys) / sizeof(kb_keys[0]));

static rctf kb_key_rect(const SquareLayout &layout, const KbKey &key)
{
  const float kux = layout.key_unit_x, kuy = layout.key_unit_y;
  const float gap = 0.1f * std::min(kux, kuy);
  const float x0 = layout.panel.xmin + 0.25f * kux + key.x * kux;
  const float y_top = layout.panel.ymax - 1.5f * kuy - key.row * kuy;
  return {x0 + gap * 0.5f,
          x0 + key.w * kux - gap * 0.5f,
          y_top - key.h * kuy + gap * 0.5f,
          y_top - gap * 0.5f};
}

static int kb_key_at(const SquareLayout &layout, const int xy[2])
{
  for (int i = 0; i < kb_key_count; i++) {
    if (square_rect_contains(kb_key_rect(layout, kb_keys[i]), xy)) {
      return i;
    }
  }
  return -1;
}

static SquarePart square_hit_test(wmWindow *win, const int xy[2], int *r_letter)
{
  const Square &square = win->runtime->mouse_square;
  *r_letter = -1;
  if (!square.enabled) {
    return SquarePart::None;
  }
  /* KEYBOARD is direct-touch, not captured (run #31): no part here. */
  const SquareLayout layout = square_layout(win);
  if (square.letters_open && square_rect_contains(layout.panel, xy)) {
    /* Resize handles: right edge = horizontal, bottom edge = vertical,
     * bottom-right corner = diagonal (Shelby 29/12/2026). */
    const float edge = 0.55f * std::min(layout.key_unit_x, layout.key_unit_y);
    const bool on_right = xy[0] > layout.panel.xmax - edge;
    const bool on_bottom = xy[1] < layout.panel.ymin + edge;
    if (on_right || on_bottom) {
      *r_letter = (on_right && on_bottom) ? 3 : (on_right ? 1 : 2);
      return SquarePart::PanelResize;
    }
    if (square_rect_contains(layout.pin_btn, xy)) {
      return SquarePart::Pin;
    }
    if (square_rect_contains(layout.panel_bar, xy)) {
      return SquarePart::PanelBar;
    }
    *r_letter = kb_key_at(layout, xy);
    return SquarePart::Letter;
  }
  if (square_rect_contains(layout.scroll_bar, xy)) {
    return SquarePart::Scroll;
  }
  if (square_rect_contains(layout.lock_middle, xy)) {
    return SquarePart::LockMiddle;
  }
  if (square_rect_contains(layout.lock_left, xy)) {
    return SquarePart::LockLeft;
  }
  if (square_rect_contains(layout.lock_right, xy)) {
    return SquarePart::LockRight;
  }
  if (square_rect_contains(layout.left, xy)) {
    return SquarePart::Left;
  }
  if (square_rect_contains(layout.right, xy)) {
    return SquarePart::Right;
  }
  if (square_rect_contains(layout.trackpad_btn, xy)) {
    return SquarePart::Trackpad;
  }
  if (square_rect_contains(layout.frame, xy)) {
    return SquarePart::Frame;
  }
  return SquarePart::None;
}

static void square_send_mouse(wmWindow *win, const SquarePart part, const bool press)
{
  wmEvent event = *win->runtime->eventstate;
  event.type = part == SquarePart::Left    ? LEFTMOUSE :
               part == SquarePart::Right   ? RIGHTMOUSE :
                                             MIDDLEMOUSE;
  event.val = press ? KM_PRESS : KM_RELEASE;
  event.flag = eWM_EventFlag(0);
  event.utf8_buf[0] = '\0';
  WM_event_add(win, &event);
}

/** One mouse-wheel notch at the cursor (scroll bar drag). Copying the
 * event state aims it where the cursor sits -- viewport zoom, menu scroll,
 * proportional falloff in a modal operator -- in any editor, with the
 * modifier wheel's latched Ctrl/Alt/Shift carried along. */
static void square_send_wheel(wmWindow *win, const bool up)
{
  /* Middle latched (orbit modal running) swallowed the wheel notch:
   * Shelby 30/12/2026, scroll lock on + slider drag must still zoom.
   * Let the middle button go for the notch, press it back after. */
  const bool middle_latched = (win->runtime->mouse_square.latched_buttons & 4u) != 0;
  if (middle_latched) {
    square_send_mouse(win, SquarePart::Scroll, false);
  }
  wmEvent event = *win->runtime->eventstate;
  event.type = up ? WHEELUPMOUSE : WHEELDOWNMOUSE;
  event.val = KM_PRESS;
  event.flag = eWM_EventFlag(0);
  event.utf8_buf[0] = '\0';
  WM_event_add(win, &event);
  if (middle_latched) {
    square_send_mouse(win, SquarePart::Scroll, true);
  }
}

/** Send one keyboard-panel key press/release. Copying the event state
 * carries the cursor position and the modifier wheel's latched
 * Ctrl/Alt/Shift into the key event, in any editor. */
static void square_send_key(wmWindow *win, const int index, const bool press)
{
  const Square &square = win->runtime->mouse_square;
  const KbKey &key = kb_keys[index];
  wmEventType type = key.type;
  if (key.kind >= 10 && !square.kb_numlock) {
    /* NumLock off: numpad digits take their navigation meaning. */
    static const wmEventType nav[11] = {EVT_INSERTKEY, EVT_ENDKEY, EVT_DOWNARROWKEY,
                                        EVT_PAGEDOWNKEY, EVT_LEFTARROWKEY, EVT_UNKNOWNKEY,
                                        EVT_RIGHTARROWKEY, EVT_HOMEKEY, EVT_UPARROWKEY,
                                        EVT_PAGEUPKEY, EVT_DELKEY};
    type = nav[key.kind - 10];
  }
  if (type == EVT_UNKNOWNKEY) {
    return;
  }
  wmEvent event = *win->runtime->eventstate;
  event.type = type;
  event.flag = eWM_EventFlag(0);
  event.utf8_buf[0] = '\0';
  if (press && key.label[0] != '\0' && key.label[1] == '\0') {
    event.utf8_buf[0] = key.label[0];
  }
  event.val = press ? KM_PRESS : KM_RELEASE;
  WM_event_add(win, &event);
}

/* Tap timing: a tap itself may last at most this long. No double-tap
 * latch remains anywhere (Shelby, 28/12/2026): the half-height locks
 * own left/right, the right strip owns the middle, one tap each.
 * Key repeat while held, physical-keyboard style: first repeat after
 * the delay, then at the rate, until release. */
static constexpr uint64_t square_tap_max_ms = 500;
static constexpr uint64_t kb_repeat_delay_ms = 400;
static constexpr uint64_t kb_repeat_rate_ms = 50;

static bool square_contact(wmWindow *win,
                           const uint64_t device,
                           const uint64_t id,
                           const GHOST_TTouchPhase phase,
                           const int xy[2],
                           const uint64_t time)
{
  Square &square = win->runtime->mouse_square;
  int index = -1;
  for (const int i : square.contacts.index_range()) {
    if (square.contacts[i].device == device && square.contacts[i].id == id) {
      index = i;
      break;
    }
  }
  if (phase == GHOST_TTouchPhase::Down) {
    int letter = -1;
    const SquarePart part = square_hit_test(win, xy, &letter);
    if (part == SquarePart::None) {
      return false;
    }
    if (index != -1) {
      square.contacts.remove_and_reorder(index);
    }
    Square::Contact contact;
    contact.device = device;
    contact.id = id;
    contact.part = part;
    contact.letter = letter;
    contact.start[0] = float(xy[0]);
    contact.start[1] = float(xy[1]);
    contact.origin[0] = square.pos[0];
    contact.origin[1] = square.pos[1];
    contact.scroll0 = square.scroll;
    contact.down_time = time;
    contact.last_y = float(xy[1]);
    contact.kb_origin[0] = square.kb_pos[0];
    contact.kb_origin[1] = square.kb_pos[1];
    contact.kb_size_origin[0] = square.kb_scale[0];
    contact.kb_size_origin[1] = square.kb_scale[1];
    contact.resize_mode = part == SquarePart::PanelResize ? letter : 0;
    contact.kb_size_origin[0] = square.kb_scale[0];
    contact.kb_size_origin[1] = square.kb_scale[1];
    contact.resize_mode = part == SquarePart::PanelResize ? letter : 0;
    if (part == SquarePart::LockMiddle) {
      /* Right strip: only the middle lock, no click of its own. One tap
       * latches the middle button (highlighted, another finger orbits
       * relative to the cursor), one tap again lets go. */
      const uint32_t bit = 4u;
      if (square.latched_buttons & bit) {
        square.latched_buttons &= ~bit;
        square.held_buttons &= ~bit;
        square_send_mouse(win, SquarePart::Scroll, false);
      }
      else if (!(square.held_buttons & bit)) {
        square.held_buttons |= bit;
        square.latched_buttons |= bit;
        square_send_mouse(win, SquarePart::Scroll, true);
      }
    }
    else if (part == SquarePart::Pin) {
      /* Pin saves with use: remembered between openings, and loading a
       * file never resets it. Pinning shows the panel at once. */
      /* Pin only stops the panel vanishing on a key combo; hiding it
       * with the KEYBOARD button stays normal (Shelby 29/12/2026). */
      square.kb_pinned = !square.kb_pinned;
      kb_pin_save(square);
    }
    else if (part == SquarePart::Letter && letter >= 0) {
      /* Physical key: press on contact, release on lift, repeat while
       * held (draw loop). Caps/NumLock toggle on contact. */
      const KbKey &key = kb_keys[letter];
      if (key.kind == 1) {
        square.kb_caps = !square.kb_caps;
      }
      else if (key.kind == 2) {
        square.kb_numlock = !square.kb_numlock;
      }
      if (key.kind != 2) {
        square_send_key(win, letter, true);
      }
      contact.next_repeat = time + kb_repeat_delay_ms;
    }
    else if (ELEM(part, SquarePart::LockLeft, SquarePart::LockRight)) {
      /* Lock buttons toggle on contact, like the wheel's modifiers: one
       * tap latches the click below it pressed (highlighted, another
       * finger drags with it held), one tap again lets go. */
      const int button = part == SquarePart::LockLeft ? 0 : 1;
      const uint32_t bit = 1u << button;
      const SquarePart click = button == 0 ? SquarePart::Left : SquarePart::Right;
      if (square.latched_buttons & bit) {
        square.latched_buttons &= ~bit;
        square.held_buttons &= ~bit;
        square_send_mouse(win, click, false);
      }
      else if (!(square.held_buttons & bit)) {
        square.held_buttons |= bit;
        square.latched_buttons |= bit;
        square_send_mouse(win, click, true);
      }
    }
    else if (ELEM(part, SquarePart::Left, SquarePart::Right)) {
      const int button = part == SquarePart::Left ? 0 : 1;
      const uint32_t bit = 1u << button;
      if (square.latched_buttons & bit) {
        /* Already held by its lock button: this contact sends nothing, so
         * touching the click never physically releases the latch. */
        contact.swallowed = true;
      }
      else {
        square.held_buttons |= bit;
        square_send_mouse(win, part, true);
      }
    }
    square.contacts.append(contact);
    wheel_redraw(win);
    return true;
  }
  if (index == -1) {
    return false;
  }
  Square::Contact &contact = square.contacts[index];
  const float dx = xy[0] - contact.start[0], dy = xy[1] - contact.start[1];
  const float threshold = 5.0f * UI_SCALE_FAC;
  contact.moved |= dx * dx + dy * dy > threshold * threshold;
  if (phase == GHOST_TTouchPhase::Motion && contact.moved) {
    if (ELEM(contact.part, SquarePart::Frame, SquarePart::Trackpad, SquarePart::LockMiddle)) {
      /* Dragging the frame or either bottom button repositions the set;
       * a tap on a bottom button acts instead (below). */
      square.pos[0] = contact.origin[0] + dx;
      square.pos[1] = contact.origin[1] + dy;
      square_clamp(win);
    }
    else if (contact.part == SquarePart::PanelResize) {
      const SquareLayout layout = square_layout(win);
      const float panel_w = BLI_rctf_size_x(&layout.panel);
      const float panel_h = BLI_rctf_size_y(&layout.panel);
      if (contact.resize_mode & 1) {
        square.kb_scale[0] = contact.kb_size_origin[0] * (panel_w + dx) / panel_w;
      }
      if (contact.resize_mode & 2) {
        /* Bottom edge: dragging down grows, up shrinks. */
        square.kb_scale[1] = contact.kb_size_origin[1] * (panel_h - dy) / panel_h;
      }
      square_layout(win); /* clamps scale inside the safe area */
    }
    else if (contact.part == SquarePart::PanelBar) {
      /* Dragging the top strip moves the whole keyboard panel, like the
       * mouse square and the wheel; layout clamps it inside the safe
       * area of the device screen. */
      square.kb_pos[0] = contact.kb_origin[0] + dx;
      square.kb_pos[1] = contact.kb_origin[1] + dy;
      square_layout(win);
    }
    else if (contact.part == SquarePart::Scroll) {
      /* Wheel drag: the lines follow the finger and a notch fires per
       * step of travel. Dragging up rolls up, like the wheel. */
      const float step_dy = float(xy[1]) - contact.last_y;
      contact.last_y = float(xy[1]);
      square.wheel_offset += step_dy;
      contact.wheel_accum += step_dy;
      const float notch = 0.45f * square_unit();
      while (contact.wheel_accum >= notch) {
        contact.wheel_accum -= notch;
        square_send_wheel(win, true);
      }
      while (contact.wheel_accum <= -notch) {
        contact.wheel_accum += notch;
        square_send_wheel(win, false);
      }
    }
  }
  if (ELEM(phase, GHOST_TTouchPhase::Up, GHOST_TTouchPhase::Cancel)) {
    const SquarePart part = contact.part;
    const int letter = contact.letter;
    const bool tap = phase == GHOST_TTouchPhase::Up && !contact.moved;
    const bool swallowed = contact.swallowed;
    const bool hold_fired = contact.hold_fired;
    const bool short_tap = tap && time - contact.down_time <= square_tap_max_ms;
    square.contacts.remove_and_reorder(index);
    if (ELEM(part, SquarePart::Left, SquarePart::Right)) {
      if (!swallowed) {
        const int button = part == SquarePart::Left ? 0 : 1;
        const uint32_t bit = 1u << button;
        if (!(square.latched_buttons & bit)) {
          square.held_buttons &= ~bit;
          square_send_mouse(win, part, false);
        }
      }
    }
    else if (part == SquarePart::Scroll && short_tap) {
      /* Tap = middle click at the cursor. No double-tap latch: holding
       * the middle button is the right strip's job, and while it is
       * latched a tap here sends nothing (unlatch only on the strip).
       * Dragging still scrolls, latched or not. */
      if (!(square.latched_buttons & 4u)) {
        square_send_mouse(win, SquarePart::Scroll, true);
        square_send_mouse(win, SquarePart::Scroll, false);
      }
    }
    else if (part == SquarePart::PanelResize) {
      kb_size_save(square); /* size saves with use, like the pin */
    }
    else if (phase == GHOST_TTouchPhase::Up && part == SquarePart::KeyboardBtn &&
             !hold_fired)
    {
      /* No still-finger requirement: a thumb on the screen-edge button
       * slides a few pixels, and requiring !moved ate the tap. */
      /* KEYBOARD tap toggles the command keyboard (Shelby 29/12/2026),
       * pinned or not; reopening returns to the initial place above
       * the square. Hold forces the text bar (draw loop). */
      square.letters_open = !square.letters_open;
      square.kb_pos[0] = square.kb_pos[1] = -1.0f;
    }
    else if (tap && part == SquarePart::Trackpad) {
      square.trackpad = !square.trackpad;
    }
    else if (part == SquarePart::Letter && letter >= 0) {
      if (kb_keys[letter].kind != 2) {
        square_send_key(win, letter, false);
      }
      /* Unpinned panel closes on key use; while the key was held it
       * stayed open for the repeat, and closes now on release. */
      if (!square.kb_pinned) {
        square.letters_open = false;
        square.kb_pos[0] = square.kb_pos[1] = -1.0f;
      }
    }
  }
  wheel_redraw(win);
  return true;
}

static void square_draw_box(const rctf &rect, const float fill[4], const float outline[4], float radius)
{
  ui::draw_roundbox_corner_set(ui::CNR_ALL);
  ui::draw_roundbox_4fv_ex(&rect, fill, nullptr, 0.0f, outline, UI_SCALE_FAC, radius);
}

/** Cursor-arrow glyph with a dotted trail for the trackpad button,
 * drawn as shapes in the wheel's style (no text, like the square itself). */
static void square_draw_trackpad_glyph(const rctf &rect, const uchar color[4])
{
  float col[4];
  rgba_uchar_to_float(col, color);
  const float cx = BLI_rctf_cent_x(&rect), cy = BLI_rctf_cent_y(&rect);
  const float u = square_unit();
  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4fv(col);
  /* Arrow: tip up-left, notch, tail down-right. */
  const float tip_x = cx - 0.42f * u, tip_y = cy + 0.48f * u;
  immBegin(GPU_PRIM_TRIS, 6);
  immVertex2f(pos, tip_x, tip_y);
  immVertex2f(pos, tip_x + 0.62f * u, tip_y - 0.30f * u);
  immVertex2f(pos, tip_x + 0.34f * u, tip_y - 0.38f * u);
  immVertex2f(pos, tip_x, tip_y);
  immVertex2f(pos, tip_x + 0.34f * u, tip_y - 0.38f * u);
  immVertex2f(pos, tip_x + 0.16f * u, tip_y - 0.72f * u);
  immEnd();
  /* Dotted trail behind the arrow: relative motion, not a fixed point. */
  const float dot = 0.07f * u;
  immBegin(GPU_PRIM_TRIS, 3 * 6);
  for (int i = 0; i < 3; i++) {
    const float kx = cx + (0.18f + 0.22f * i) * u;
    const float ky = cy - (0.30f + 0.16f * i) * u;
    immVertex2f(pos, kx - dot, ky - dot);
    immVertex2f(pos, kx + dot, ky - dot);
    immVertex2f(pos, kx + dot, ky + dot);
    immVertex2f(pos, kx - dot, ky - dot);
    immVertex2f(pos, kx + dot, ky + dot);
    immVertex2f(pos, kx - dot, ky + dot);
  }
  immEnd();
  immUnbindProgram();
}

/** Padlock glyph for the lock buttons, drawn as shapes in the wheel's
 * style: shackle arc over a body, filled when latched. */
static void square_draw_lock_glyph(const rctf &rect, const uchar color[4], const bool locked)
{
  float col[4];
  rgba_uchar_to_float(col, color);
  const float cx = BLI_rctf_cent_x(&rect), cy = BLI_rctf_cent_y(&rect);
  const float u = square_unit();
  const float w = 0.62f * u, h = 0.5f * u;
  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  immUniformColor4fv(col);
  /* Body. */
  immBegin(locked ? GPU_PRIM_TRIS : GPU_PRIM_LINES, locked ? 6 : 8);
  if (locked) {
    immVertex2f(pos, cx - w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx - w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx - w * 0.5f, cy + h * 0.1f);
  }
  else {
    immVertex2f(pos, cx - w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy - h * 0.7f);
    immVertex2f(pos, cx + w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx + w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx - w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx - w * 0.5f, cy + h * 0.1f);
    immVertex2f(pos, cx - w * 0.5f, cy - h * 0.7f);
  }
  immEnd();
  /* Shackle: half ring over the body, swung open when not latched. */
  const float r = w * 0.34f;
  const float shackle_cx = locked ? cx : cx + r * 0.55f;
  constexpr int segments = 12;
  immBegin(GPU_PRIM_LINE_STRIP, segments + 1);
  for (int i = 0; i <= segments; i++) {
    const float angle = DEG2RADF(180.0f * float(i) / float(segments));
    immVertex2f(pos, shackle_cx + r * std::cos(angle), cy + h * 0.1f + r * std::sin(angle));
  }
  immEnd();
  immUnbindProgram();
}

/** Scroll-bar lines: horizontal ridges that slide with the finger and
 * fade out at both ends of the bar, like a wheel's tread passing. */
static void square_draw_scroll_lines(const Square &square,
                                     const rctf &rect,
                                     const uchar color[4])
{
  float col[4];
  rgba_uchar_to_float(col, color);
  const float spacing = 0.32f * square_unit();
  const float fade = 1.2f * square_unit();
  float offset = std::fmod(square.wheel_offset, spacing);
  if (offset < 0.0f) {
    offset += spacing;
  }
  GPUVertFormat *format = immVertexFormat();
  const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
  immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
  for (float y = rect.ymin + offset; y < rect.ymax; y += spacing) {
    const float edge = std::min(y - rect.ymin, rect.ymax - y);
    float line_col[4] = {col[0], col[1], col[2], col[3] * std::clamp(edge / fade, 0.0f, 1.0f)};
    immUniformColor4fv(line_col);
    immBegin(GPU_PRIM_LINES, 2);
    immVertex2f(pos, rect.xmin + 0.18f * square_unit(), y);
    immVertex2f(pos, rect.xmax - 0.18f * square_unit(), y);
    immEnd();
  }
  immUnbindProgram();
}

static void square_draw(wmWindow *win)
{
  Square &square = win->runtime->mouse_square;
#ifdef __ANDROID__
  /* One line of evidence in logcat at first draw, so a future "square gone"
   * report can be read instead of guessed: enabled, position, window size. */
  static bool logged_first_draw = false;
  if (!logged_first_draw) {
    logged_first_draw = true;
    const int2 size = WM_window_native_pixel_size(win);
    __android_log_print(ANDROID_LOG_INFO,
                        "blender",
                        "[MouseSquare] first draw enabled=%d pos=%.0f,%.0f window=%dx%d",
                        int(square.enabled),
                        square.pos[0],
                        square.pos[1],
                        size[0],
                        size[1]);
  }
#endif
  if (!square.enabled) {
    return;
  }
  const SquareLayout layout = square_layout(win);
  const uiWidgetColors &colors = ui::theme::theme_get()->tui.wcol_toolbar_item;
  float frame_fill[4], fill[4], outline[4];
  /* Relative mode on: ONLY its button turns blue, never the whole
   * square or the keyboard panel (Shelby 29/12/2026). */
  rgba_uchar_to_float(frame_fill, colors.inner);
  frame_fill[3] = 0.92f;
  for (int i = 0; i < 3; i++) {
    frame_fill[i] *= 0.55f;
  }
  rgba_uchar_to_float(outline, colors.outline);
  const float u = square_unit();

  GPU_blend(GPU_BLEND_ALPHA);
  /* Bigger backing panel, transparent so the model shows behind it
   * (Shelby 30/12/2026); buttons keep the modifier wheel's visual and
   * their exact format/size. The wide transparent margin is also the
   * drag grip: moving the square by it is as easy as moving the wheel. */
  float square_frame_fill[4] = {frame_fill[0], frame_fill[1], frame_fill[2], 0.35f};
  square_draw_box(layout.frame, square_frame_fill, outline, 0.45f * u);
  const auto part_pressed = [&](const SquarePart part) {
    bool pressed = false;
    for (const Square::Contact &contact : square.contacts) {
      pressed |= contact.part == part && !contact.moved;
    }
    return pressed;
  };
  const auto wheel_fill = [&](float out[4], const bool active, const SquarePart part) {
    rgba_uchar_to_float(out, active ? colors.inner_sel : colors.inner);
    if (part_pressed(part)) {
      for (int i = 0; i < 3; i++) {
        out[i] = std::min(out[i] + 0.08f, 1.0f);
      }
    }
  };

  /* Scroll slider: drag rolls, tap is the middle click. The middle
   * latch lives on the right strip, highlighted while latched. */
  const bool middle_latched = (square.latched_buttons & 4u) != 0;
  wheel_fill(fill, middle_latched, SquarePart::Scroll);
  square_draw_box(layout.scroll_bar, fill, outline, 0.35f * u);
  square_draw_scroll_lines(square, layout.scroll_bar, colors.text);

  /* Lock buttons: highlighted while their click is latched. */
  const struct {
    rctf rect;
    uint32_t bit;
    SquarePart part;
  } locks[] = {
      {layout.lock_left, 1u, SquarePart::LockLeft},
      {layout.lock_right, 2u, SquarePart::LockRight},
  };
  for (const auto &lock : locks) {
    const bool latched = (square.latched_buttons & lock.bit) != 0;
    wheel_fill(fill, latched, lock.part);
    square_draw_box(lock.rect, fill, outline, 0.3f * u);
    square_draw_lock_glyph(lock.rect, latched ? colors.text_sel : colors.text, latched);
  }

  const struct {
    rctf rect;
    SquarePart part;
    int icon;
  } buttons[] = {
      {layout.left, SquarePart::Left, ICON_MOUSE_LMB},
      {layout.right, SquarePart::Right, ICON_MOUSE_RMB},
  };
  for (const auto &button : buttons) {
    /* Held includes latched: a locked button stays in the selected
     * colors after the finger lifts, exactly like a latched Ctrl/Alt/Shift. */
    const bool held = (square.held_buttons & (button.part == SquarePart::Left ? 1u : 2u)) != 0;
    wheel_fill(fill, held, button.part);
    square_draw_box(button.rect, fill, outline, 0.35f * u);
    /* Center by the glyphs' own geometry, not by eye: in the 1800 viewBox,
     * mouse_lmb spans x 100..1200 (center 650) and mouse_rmb x 200..1300
     * (center 750), both y 0..1700 (center 850), against the cell center
     * (900, 900). Shifting the cell by the opposite of each offset puts the
     * glyph dead center in the button, like the keyboard glyph. */
    const float glyph_dx = (button.part == SquarePart::Left ? 250.0f : 150.0f) / 1800.0f;
    wheel_draw_icon(button.icon,
                    BLI_rctf_cent_x(&button.rect) + glyph_dx * 1.7f * u,
                    BLI_rctf_cent_y(&button.rect) - (50.0f / 1800.0f) * 1.7f * u,
                    1.7f * u,
                    held ? colors.text_sel : colors.text,
                    held);
  }

  /* Bottom squares, same size and highlight behavior as the clicks:
   * letters highlighted while the panel is open, trackpad while the
   * relative mode is on. */
  /* Bottom-left square: the scroll lock, same size as the clicks. */
  wheel_fill(fill, middle_latched, SquarePart::LockMiddle);
  square_draw_box(layout.lock_middle, fill, outline, 0.35f * u);
  square_draw_lock_glyph(layout.lock_middle,
                         middle_latched ? colors.text_sel : colors.text,
                         middle_latched);
  wheel_fill(fill, square.trackpad, SquarePart::Trackpad);
  square_draw_box(layout.trackpad_btn, fill, outline, 0.35f * u);
  square_draw_trackpad_glyph(layout.trackpad_btn,
                             square.trackpad ? colors.text_sel : colors.text);

  if (direct_repress_middle && !square.direct_active) {
    direct_repress_middle = false;
    if ((square.latched_buttons & 4u) != 0) {
      square_send_mouse(win, SquarePart::Scroll, true);
    }
  }
  /* Holding KEYBOARD forces the text bar if the automatic one did not
   * appear; the draw loop is the clock, holding still emits no events. */
  if (kb_btn_down && !kb_btn_hold_fired) {
    wheel_redraw(win);
    const uint64_t now = GHOST_ISystem::getSystem()->getMilliSeconds();
    if (now - kb_btn_down_time >= 500) {
      kb_btn_hold_fired = true;
      wm_virtual_keyboard_bar_force(win);
    }
  }
  if (square.letters_open) {
    /* Key repeat while held, physical-keyboard style. Holding still
     * emits no touch events, so the draw loop is the clock: tag a
     * redraw every frame while a key contact is down and fire repeats
     * when due. Ctrl latched on the wheel + holding Z repeats undo
     * until release or the history ends. */
    const uint64_t now = GHOST_ISystem::getSystem()->getMilliSeconds();
    for (Square::Contact &contact : square.contacts) {
      if (contact.part == SquarePart::Letter && contact.letter >= 0 &&
          kb_keys[contact.letter].kind == 0)
      {
        wheel_redraw(win);
        if (now >= contact.next_repeat) {
          contact.next_repeat = now + kb_repeat_rate_ms;
          square_send_key(win, contact.letter, true);
          square_send_key(win, contact.letter, false);
        }
      }
    }
    /* Backing panel covering the whole keyboard, top strip with pin. */
    square_draw_box(layout.panel, frame_fill, outline, 0.45f * u);
    rgba_uchar_to_float(fill, colors.inner);
    float strip_fill[4] = {fill[0] * 0.8f, fill[1] * 0.8f, fill[2] * 0.8f, 0.95f};
    square_draw_box(layout.panel_bar, strip_fill, outline, 0.3f * u);
    rgba_uchar_to_float(fill, square.kb_pinned ? colors.inner_sel : colors.inner);
    square_draw_box(layout.pin_btn, fill, outline, 0.3f * u);
    {
      /* Pin glyph: head circle and stem, filled colors when pinned. */
      const uchar *pin_color = square.kb_pinned ? colors.text_sel : colors.text;
      float col[4];
      rgba_uchar_to_float(col, pin_color);
      const float cx = BLI_rctf_cent_x(&layout.pin_btn);
      const float cy = BLI_rctf_cent_y(&layout.pin_btn);
      const float r = 0.22f * layout.key_unit;
      GPUVertFormat *format = immVertexFormat();
      const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
      immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
      immUniformColor4fv(col);
      constexpr int segments = 16;
      immBegin(GPU_PRIM_LINE_STRIP, segments + 1);
      for (int i = 0; i <= segments; i++) {
        const float angle = DEG2RADF(360.0f * float(i) / float(segments));
        immVertex2f(pos, cx + r * std::cos(angle), cy + r * 0.6f + r * std::sin(angle));
      }
      immEnd();
      immBegin(GPU_PRIM_LINES, 2);
      immVertex2f(pos, cx, cy - r * 0.4f);
      immVertex2f(pos, cx, cy - r * 1.8f);
      immEnd();
      immUnbindProgram();
    }
    for (int i = 0; i < kb_key_count; i++) {
      const KbKey &key = kb_keys[i];
      const rctf rect = kb_key_rect(layout, key);
      bool pressed = false;
      for (const Square::Contact &contact : square.contacts) {
        pressed |= contact.part == SquarePart::Letter && contact.letter == i;
      }
      const bool toggled = (key.kind == 1 && square.kb_caps) ||
                           (key.kind == 2 && square.kb_numlock);
      rgba_uchar_to_float(fill, (pressed || toggled) ? colors.inner_sel : colors.inner);
      square_draw_box(rect, fill, outline, 0.18f * layout.key_unit);
    }
    /* Key labels, centered, sized to the compact keys. */
    const int font_id = BLF_default();
    for (int i = 0; i < kb_key_count; i++) {
      const KbKey &key = kb_keys[i];
      const rctf rect = kb_key_rect(layout, key);
      const float key_h = BLI_rctf_size_y(&rect);
      float size = std::clamp(key_h * 0.42f, 8.0f, 15.0f * UI_SCALE_FAC);
      BLF_size(font_id, size);
      const float label_w = BLF_width(font_id, key.label, std::strlen(key.label));
      const float avail = BLI_rctf_size_x(&rect) * 0.92f;
      if (label_w > avail && label_w > 0.0f) {
        size *= avail / label_w;
        BLF_size(font_id, size);
      }
      bool pressed = false;
      for (const Square::Contact &contact : square.contacts) {
        pressed |= contact.part == SquarePart::Letter && contact.letter == i;
      }
      const bool toggled = (key.kind == 1 && square.kb_caps) ||
                           (key.kind == 2 && square.kb_numlock);
      float text_col[4];
      rgba_uchar_to_float(text_col,
                          (pressed || toggled) ? colors.text_sel : colors.text);
      BLF_color4fv(font_id, text_col);
      const float text_w = BLF_width(font_id, key.label, std::strlen(key.label));
      BLF_position(font_id,
                   BLI_rctf_cent_x(&rect) - text_w * 0.5f,
                   BLI_rctf_cent_y(&rect) - size * 0.36f,
                   0.0f);
      BLF_draw(font_id, key.label, std::strlen(key.label));
    }
    BLF_batch_draw_flush();
  }
  if (square.trackpad) {
    /* Cursor marker: a small ring with cross ticks at the cursor, so he can
     * see where the relative cursor sits without it covering the scene. */
    const int2 size = WM_window_native_pixel_size(win);
    const float marker_x = square.marker_xy[0] >= 0.0f ?
                               square.marker_xy[0] :
                               float(win->runtime->eventstate->xy[0]);
    const float marker_y = square.marker_xy[1] >= 0.0f ?
                               square.marker_xy[1] :
                               float(win->runtime->eventstate->xy[1]);
    const float cx = std::clamp(marker_x, 0.0f, float(size[0]));
    const float cy = std::clamp(marker_y, 0.0f, float(size[1]));
    const float r = 0.38f * u;
    float col[4];
    rgba_uchar_to_float(col, colors.text_sel);
    GPUVertFormat *format = immVertexFormat();
    const uint pos = GPU_vertformat_attr_add(format, "pos", gpu::VertAttrType::SFLOAT_32_32);
    immBindBuiltinProgram(GPU_SHADER_3D_UNIFORM_COLOR);
    immUniformColor4fv(col);
    constexpr int segments = 24;
    immBegin(GPU_PRIM_LINE_STRIP, segments + 1);
    for (int i = 0; i <= segments; i++) {
      const float angle = DEG2RADF(360.0f * float(i) / float(segments));
      immVertex2f(pos, cx + r * std::cos(angle), cy + r * std::sin(angle));
    }
    immEnd();
    immBegin(GPU_PRIM_LINES, 8);
    immVertex2f(pos, cx - r * 1.5f, cy);
    immVertex2f(pos, cx - r * 0.5f, cy);
    immVertex2f(pos, cx + r * 0.5f, cy);
    immVertex2f(pos, cx + r * 1.5f, cy);
    immVertex2f(pos, cx, cy - r * 1.5f);
    immVertex2f(pos, cx, cy - r * 0.5f);
    immVertex2f(pos, cx, cy + r * 0.5f);
    immVertex2f(pos, cx, cy + r * 1.5f);
    immEnd();
    immUnbindProgram();
  }
  GPU_blend(GPU_BLEND_NONE);
}

/** \} */

void wm_modifier_wheel_draw(wmWindow *win)
{
  const Wheel &wheel = win->runtime->modifier_wheel;
  if (!wheel.enabled) {
    square_draw(win);
    return;
  }
  wheel_clamp(win);
  GPU_blend(GPU_BLEND_ALPHA);
  wheel_draw_button(wheel, Button::Handle, wheel.collapsed ? ICON_ADD : ICON_COLLAPSEMENU);
  if (!wheel.collapsed) {
    wheel_draw_button(wheel, Button::Ctrl, ICON_EVENT_CTRL);
    wheel_draw_button(wheel, Button::Shift, ICON_EVENT_SHIFT);
    wheel_draw_button(wheel, Button::Alt, ICON_EVENT_ALT);
    wheel_draw_button(wheel, Button::Favorites, ICON_SOLO_ON);
    wheel_draw_button(wheel,
                      Button::PenMode,
                      (U.tablet_flag & USER_TABLET_TOUCH_DRAWING) ? ICON_GESTURE_PAN :
                                                                     ICON_STYLUS_PRESSURE);
    if (wheel.show_confirm && !wheel.pen_down) {
      wheel_draw_button(wheel, Button::Confirm, ICON_EVENT_RETURN);
    }
    if (wheel.show_cancel && !wheel.pen_down) {
      wheel_draw_button(wheel, Button::Cancel, ICON_EVENT_ESC);
    }
  }
  GPU_blend(GPU_BLEND_NONE);
  square_draw(win);
}

/* -------------------------------------------------------------------- */
/** \name Touch overlay positions in the startup file (Shelby, 27/12/2026)
 *
 * The modifier wheel, the mouse square and the KEYBOARD text bar keep their
 * places across app restarts only when the user says so, through the same
 * gesture that saves the rest of the interface: File > Defaults > Save Startup
 * File. The positions live in the window's DNA (#wmWindow::touch_overlay_xy),
 * so they are written inside startup.blend itself -- no sidecar file -- and are
 * read back when a startup file is read. Opening an ordinary .blend never moves
 * the controls, and a startup file saved before these fields existed (or a
 * factory startup) has #wmWindow::touch_overlay_saved clear, which restores the
 * default places. Positions are window pixels; the existing draw/layout clamps
 * pull them back inside if the window changed size or orientation since.
 * \{ */

/** After any file read (ordinary .blend, new project, startup): the
 * mouse square must still be there. Loading replaces the wmWindow and
 * the substitute step copies the square over, but guarantee it here too
 * so no future path that recreates the runtime can lose it silently --
 * that was the run #26 report: square gone after loading a save or a
 * new project, back only after closing and reopening the app. */
void wm_touch_keyboard_toggle(wmWindow *win)
{
  Square &square = win->runtime->mouse_square;
  square.letters_open = !square.letters_open;
  square.kb_pos[0] = square.kb_pos[1] = -1.0f;
  wheel_redraw(win);
}

void wm_touch_overlay_after_file_read(wmWindow *win)
{
#ifdef __ANDROID__
  Square &square = win->runtime->mouse_square;
  square.enabled = true;
  kb_pin_load(win);
  const int2 size = WM_window_native_pixel_size(win);
  __android_log_print(ANDROID_LOG_INFO,
                      "blender",
                      "[MouseSquare] after file read enabled=%d pos=%.0f,%.0f window=%dx%d "
                      "kb_open=%d kb_pinned=%d",
                      int(square.enabled),
                      square.pos[0],
                      square.pos[1],
                      size[0],
                      size[1],
                      int(square.letters_open),
                      int(square.kb_pinned));
  wheel_redraw(win);
#else
  (void)win;
#endif
}

void wm_touch_overlay_positions_sync(wmWindowManager *wm)
{
  float bar_pos[2] = {-1.0f, -1.0f};
  wm_virtual_keyboard_bar_pos_get(bar_pos);
  for (wmWindow &win : wm->windows) {
    const Wheel &wheel = win.runtime->modifier_wheel;
    const Square &square = win.runtime->mouse_square;
    float *xy = win.touch_overlay_xy;
    xy[0] = wheel.center[0] < 0.0f ? -1.0f : wheel.center[0];
    xy[1] = wheel.center[0] < 0.0f ? -1.0f : wheel.center[1];
    xy[2] = square.pos[0];
    xy[3] = square.pos[1];
    xy[4] = bar_pos[0];
    xy[5] = bar_pos[1];
    win.touch_overlay_saved = 1;
  }
}

void wm_touch_overlay_positions_apply(wmWindow *win)
{
  Wheel &wheel = win->runtime->modifier_wheel;
  Square &square = win->runtime->mouse_square;
  /* A startup file replaces the whole context: a button latched in the previous
   * one must not survive as a phantom press (or a stuck highlight) in the new
   * one. Cleared silently, as the handlers that saw the press are already gone. */
  square.held_buttons = 0;
  square.latched_buttons = 0;
  square.last_tap_time[0] = square.last_tap_time[1] = square.last_tap_time[2] = 0;
  square.contacts.clear();
  /* Pinned keyboard panel stays visible; its place returns to the
   * initial one on a startup read (position is never saved). */
  square.letters_open = false;
  square.kb_pos[0] = square.kb_pos[1] = -1.0f;
  /* Trackpad mode never survives into a new context: the approved absolute
   * base is what greets him, he turns the trackpad on when he wants it. */
  square.trackpad = false;

  const float *xy = win->touch_overlay_xy;
  const auto saved_pair = [&](const int i, float r_pos[2]) {
    if (win->touch_overlay_saved && std::isfinite(xy[i]) && std::isfinite(xy[i + 1]) &&
        xy[i] >= 0.0f && xy[i + 1] >= 0.0f)
    {
      r_pos[0] = xy[i];
      r_pos[1] = xy[i + 1];
    }
    else {
      r_pos[0] = r_pos[1] = -1.0f;
    }
  };
  saved_pair(0, wheel.center);
  saved_pair(2, square.pos);
  float bar_pos[2];
  saved_pair(4, bar_pos);
  wm_virtual_keyboard_bar_pos_set(bar_pos);
  wheel_redraw(win);
}

/** \} */

static wmOperatorStatus modifier_wheel_toggle_exec(bContext *C, wmOperator * /*op*/)
{
  wmWindow *win = CTX_wm_window(C);
  Wheel &wheel = win->runtime->modifier_wheel;
  wheel.enabled = !wheel.enabled;
  if (!wheel.enabled) {
    wm_modifier_wheel_release(win, GHOST_ISystem::getSystem()->getMilliSeconds());
  }
  wheel_clamp(win);
  wheel_redraw(win);
  return OPERATOR_FINISHED;
}

void WM_OT_modifier_wheel_toggle(wmOperatorType *ot)
{
  ot->name = "Toggle Modifier Wheel";
  ot->idname = "WM_OT_modifier_wheel_toggle";
  ot->description = "Show or hide the floating modifier controls";
  ot->exec = modifier_wheel_toggle_exec;
  ot->poll = WM_operator_winactive;
}

}  // namespace blender

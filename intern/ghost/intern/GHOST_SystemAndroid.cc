/* SPDX-FileCopyrightText: 2026 Blender Authors
 *
 * SPDX-License-Identifier: GPL-2.0-or-later */

/** \file
 * \ingroup GHOST
 */

#include "GHOST_SystemAndroid.hh"
#include "GHOST_WindowAndroid.hh"

#include "GHOST_AndroidMemoryTier.hh"

#include "GHOST_ContextVK.hh"
#include "GHOST_Event.hh"
#include "GHOST_EventButton.hh"
#include "GHOST_EventCursor.hh"
#include "GHOST_EventKey.hh"
#include "GHOST_EventString.hh"
#include "GHOST_EventTouch.hh"
#include "GHOST_EventTrackpad.hh"
#include "GHOST_EventWheel.hh"
#include "GHOST_ModifierKeys.hh"
#include "GHOST_WindowManager.hh"

#include <android/configuration.h>
#include <android/log.h>
#include <android/input.h>
#include <jni.h>
#include <android/keycodes.h>
#include <android/native_activity.h>
#include <android/native_window.h>
#include <android_native_app_glue.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>

static android_app *g_android_app = nullptr;

/* Hold a finger this long without moving to get a right-click. */
static constexpr uint64_t TOUCH_LONG_PRESS_MS = 500;
/* Hold this long before dragging to get a left-button drag (gizmo/UI);
 * moving sooner orbits. Must stay below TOUCH_LONG_PRESS_MS. */
static constexpr uint64_t TOUCH_HOLD_DRAG_MS = 300;
/* Movement past this (in pixels) makes the press a drag (orbit, or left-button
 * after a hold). Kept small: the button is reported where the finger landed and
 * the cursor then jumps to where it has travelled, so every pixel of slop is a
 * pixel the view or gizmo snaps in one frame when the drag starts. At 48px
 * orbiting and dragging the navigation gizmo visibly jumped; 16px is still
 * above resting jitter and matches TOUCH_LONG_PRESS_MOVE_PX below. */
static constexpr int32_t TOUCH_SLOP_PX = 16;
/* Movement past this (in pixels) means the finger is going somewhere, so the press must not be
 * turned into a right click while it travels. Above the jitter of a
 * finger that is genuinely resting. */
static constexpr int32_t TOUCH_LONG_PRESS_MOVE_PX = 16;
/* How far a two-finger gesture must travel, or how much the fingers must
 * spread, before it is called a pan or a zoom. Below this nothing is emitted:
 * the first frames of a two-finger touch always carry some of both, and acting
 * on them is what made every attempt to scroll a panel zoom it instead. */
static constexpr float GESTURE_DECIDE_PX = 24.0f;

GHOST_SystemAndroid::GHOST_SystemAndroid()
    : app_(g_android_app),
      window_(nullptr),
      meta_state_(0),
      cursor_x_(0),
      cursor_y_(0),
      stylus_button_down_(false),
      gesture_active_(false),
      gesture_prev_x_(0.0f),
      gesture_prev_y_(0.0f),
      gesture_prev_dist_(0.0f),
      gesture_start_x_(0.0f),
      gesture_start_y_(0.0f),
      gesture_start_dist_(0.0f),
      gesture_kind_(GestureKind::Undecided),
      touch_pan_active_(false),
      touch_shift_active_(false),
      touch_pending_(false),
      touch_button_down_(false),
      touch_button_(GHOST_kButtonMaskLeft),
      touch_tablet_(GHOST_TABLET_DATA_NONE),
      hover_exit_pending_(false),
      hover_exit_time_(0),
      touch_down_time_(0),
      touch_down_x_(0),
      touch_down_y_(0),
      pad_active_(false),
      pad_cursor_init_(false),
      pad_last_x_(0.0f),
      pad_last_y_(0.0f),
      cursor_fx_(0.0f),
      cursor_fy_(0.0f),
      pad_drag_dist_(0.0f),
      drag_armed_button_(-1),
      drag_button_down_(false)
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  start_time_ = uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

GHOST_SystemAndroid::~GHOST_SystemAndroid() = default;

void GHOST_SystemAndroid::setAndroidApp(android_app *app)
{
  g_android_app = app;
}

android_app *GHOST_SystemAndroid::getAndroidApp()
{
  return g_android_app;
}

GHOST_TSuccess GHOST_SystemAndroid::init()
{
  return GHOST_System::init();
}

uint64_t GHOST_SystemAndroid::getMilliSeconds() const
{
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  const uint64_t now = uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
  return now - start_time_;
}

bool GHOST_SystemAndroid::processEvents(bool /*waitForEvent*/)
{
  /* Soft-keyboard input arrives on the Android UI thread; dispatch it here. */
  drainJavaInput();

  /* Trackpad mode just turned on: start the cursor at the window center,
   * where the marker is easy to find, instead of wherever the last absolute
   * touch parked it (usually on the mouse square itself). */
  if (window_) {
    const bool trackpad = window_->isTouchTrackpad();
    if (trackpad && !trackpad_prev_) {
      uint32_t width = 0, height = 0;
      getMainDisplayDimensions(width, height);
      if (width > 0 && height > 0) {
        cursor_x_ = int32_t(width / 2);
        cursor_y_ = int32_t(height / 2);
        cursor_fx_ = float(cursor_x_);
        cursor_fy_ = float(cursor_y_);
        pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                      GHOST_kEventCursorMove,
                                                      window_,
                                                      cursor_x_,
                                                      cursor_y_,
                                                      GHOST_TABLET_DATA_NONE,
                                                      false,
                                                      0,
                                                      0,
                                                      true));
      }
    }
    trackpad_prev_ = trackpad;
  }

  /* A finger held still emits no events, so the long-press is timed here. */
  touchLongPressCheck();
  hoverExitCheck();

  /* Input arrives asynchronously via the glue calling handleInputEvent(), which
   * queues GHOST events. Report whether any are pending so the window manager
   * actually dispatches them (it only calls dispatchEvents() when this is true). */
  return getEventManager()->getNumEvents() != 0;
}

uint8_t GHOST_SystemAndroid::getNumDisplays() const
{
  return 1;
}

void GHOST_SystemAndroid::getMainDisplayDimensions(uint32_t &width, uint32_t &height) const
{
  if (app_ && app_->window) {
    /* Report the size Blender renders at, which the render scale may have reduced. */
    const uint32_t divisor = GHOST_android_render_scale_divisor();
    width = uint32_t(ANativeWindow_getWidth(app_->window)) / divisor;
    height = uint32_t(ANativeWindow_getHeight(app_->window)) / divisor;
  }
  else {
    width = height = 0;
  }
}

void GHOST_SystemAndroid::getAllDisplayDimensions(uint32_t &width, uint32_t &height) const
{
  getMainDisplayDimensions(width, height);
}

GHOST_IWindow *GHOST_SystemAndroid::createWindow(const char *title,
                                                 int32_t /*left*/,
                                                 int32_t /*top*/,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 GHOST_TWindowState state,
                                                 GHOST_GPUSettings gpu_settings,
                                                 const bool /*exclusive*/,
                                                 const bool /*is_dialog*/,
                                                 const GHOST_IWindow * /*parent_window*/)
{
  if (!app_ || !app_->window) {
    return nullptr;
  }
  /* Only one window exists on Android; its surface is exclusive to the native
   * window, so report failure rather than hand back a window that cannot draw. */
  if (window_ != nullptr) {
    return nullptr;
  }

  const GHOST_ContextParams context_params = GHOST_CONTEXT_PARAMS_FROM_GPU_SETTINGS(gpu_settings);

  GHOST_WindowAndroid *window = new GHOST_WindowAndroid(
      this, app_->window, title, width, height, state, gpu_settings.context_type, context_params);

  if (window->getValid()) {
    window_manager_->addWindow(window);
    window_manager_->setActiveWindow(window);
    window_ = window;
    pushEvent(std::make_unique<GHOST_Event>(getMilliSeconds(), GHOST_kEventWindowSize, window));
  }
  else {
    delete window;
    window = nullptr;
  }
  return window;
}

GHOST_IContext *GHOST_SystemAndroid::createOffscreenContext(GHOST_GPUSettings gpu_settings)
{
#ifdef WITH_VULKAN_BACKEND
  const GHOST_ContextParams context_params = GHOST_CONTEXT_PARAMS_FROM_GPU_SETTINGS(gpu_settings);
  GHOST_Context *context = new GHOST_ContextVK(
      context_params, nullptr, 1, 2, GHOST_GPUDevice{});
  if (context->initializeDrawingContext() == GHOST_kSuccess) {
    return context;
  }
  delete context;
#else
  (void)gpu_settings;
#endif
  return nullptr;
}

GHOST_TSuccess GHOST_SystemAndroid::disposeContext(GHOST_IContext *context)
{
  delete context;
  return GHOST_kSuccess;
}

void GHOST_SystemAndroid::handleNativeWindowInit(android_app *app)
{
  app_ = app;
  __android_log_print(ANDROID_LOG_INFO,
                      "blender-surface",
                      "INIT_WINDOW window=%p ghost_window=%p",
                      (void *)app->window,
                      (void *)window_);
  if (window_ && app->window) {
    window_->setNativeWindow(app->window);
    pushEvent(std::make_unique<GHOST_Event>(getMilliSeconds(), GHOST_kEventWindowSize, window_));
    /* The window dimensions are unchanged across a background/foreground cycle, so
     * a size event alone schedules no redraw. Force an update so the reborn surface
     * is actually painted (else the window stays black after app switch). */
    pushEvent(std::make_unique<GHOST_Event>(getMilliSeconds(), GHOST_kEventWindowUpdate, window_));
    /* The focus command can arrive before Blender exists, so claim it here as well. */
    handleWindowFocus(true);
  }
}

void GHOST_SystemAndroid::handleWindowFocus(bool gained)
{
  if (!window_) {
    return;
  }
  /* Without this the window manager never learns the window is active, and it then treats every
   * button event as arriving at a window that is being entered: it takes the cursor position from
   * GHOST at that moment and writes it over the position the event carries.
   *
   * For a stylus that costs nothing, since its press is sent on contact and nothing has moved yet.
   * For a finger it is fatal. A finger press is held back until the touch has travelled past the
   * slop and is then reported where the finger landed, deliberately, because that is what decides
   * which widget was pressed -- and this overwrote exactly that, handing the press the position
   * the finger had already reached. Dragging an editor border was impossible as a result: by the
   * time the press existed it was tens of pixels away from the border it was aimed at. */
  pushEvent(std::make_unique<GHOST_Event>(
      getMilliSeconds(),
      gained ? GHOST_kEventWindowActivate : GHOST_kEventWindowDeactivate,
      window_));
}

void GHOST_SystemAndroid::handleNativeWindowResize()
{
  if (!window_ || !app_ || !app_->window) {
    return;
  }
  /* Rotation keeps the same ANativeWindow but swaps its dimensions. Going back
   * through setNativeWindow() is what rebuilds the Vulkan surface and swapchain
   * for the new geometry; presenting to the old one gives a stretched or
   * black frame. getClientBounds() reads the size from the native window each
   * time it is asked, so nothing else has to be told the new numbers. */
  window_->setNativeWindow(app_->window);
  pushEvent(std::make_unique<GHOST_Event>(getMilliSeconds(), GHOST_kEventWindowSize, window_));
  /* A size event on its own only relayouts; force the repaint too, the same way
   * the surface-reborn path does. */
  pushEvent(std::make_unique<GHOST_Event>(getMilliSeconds(), GHOST_kEventWindowUpdate, window_));
}

void GHOST_SystemAndroid::handleNativeWindowTerm()
{
  __android_log_print(
      ANDROID_LOG_INFO, "blender-surface", "TERM_WINDOW ghost_window=%p", (void *)window_);
  if (window_) {
    window_->setNativeWindow(nullptr);
  }
}

static GHOST_TabletData tablet_from_event(AInputEvent *event)
{
  GHOST_TabletData tablet = GHOST_TABLET_DATA_NONE;
  switch (AMotionEvent_getToolType(event, 0)) {
    case AMOTION_EVENT_TOOL_TYPE_STYLUS:
      tablet.Active = GHOST_kTabletModeStylus;
      break;
    case AMOTION_EVENT_TOOL_TYPE_ERASER:
      tablet.Active = GHOST_kTabletModeEraser;
      break;
    default:
      return tablet;
  }
  tablet.Pressure = AMotionEvent_getPressure(event, 0);
  const float tilt = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_TILT, 0);
  const float orient = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_ORIENTATION, 0);
  tablet.Xtilt = std::sin(orient) * (tilt / float(M_PI_2));
  tablet.Ytilt = -std::cos(orient) * (tilt / float(M_PI_2));
  return tablet;
}

int32_t GHOST_SystemAndroid::handleInputEvent(AInputEvent *event)
{
  if (!window_) {
    return 0;
  }
  switch (AInputEvent_getType(event)) {
    case AINPUT_EVENT_TYPE_KEY:
      return handleKeyEvent(event);
    case AINPUT_EVENT_TYPE_MOTION:
      return handleMotionEvent(event);
    default:
      return 0;
  }
}

int32_t GHOST_SystemAndroid::handleMotionEvent(AInputEvent *event)
{
  const int32_t action = AMotionEvent_getAction(event) & AMOTION_EVENT_ACTION_MASK;
  const size_t count = AMotionEvent_getPointerCount(event);

  const int32_t tool_type = count > 0 ? AMotionEvent_getToolType(event, 0) :
                                        AMOTION_EVENT_TOOL_TYPE_UNKNOWN;

  /* A physical/Bluetooth mouse must not go through the delayed finger-touch path: Blender relies
   * on the middle button for viewport orbit and on the right button for context menus. */
  if (tool_type == AMOTION_EVENT_TOOL_TYPE_MOUSE) {
    const int32_t x = int32_t(ghost_android_scale_input(AMotionEvent_getX(event, 0)));
    const int32_t y = int32_t(ghost_android_scale_input(AMotionEvent_getY(event, 0)));
    cursor_x_ = x;
    cursor_y_ = y;
    meta_state_ = AMotionEvent_getMetaState(event) | latched_meta_;
    pushEvent(std::make_unique<GHOST_EventCursor>(
        getMilliSeconds(), GHOST_kEventCursorMove, window_, x, y, GHOST_TABLET_DATA_NONE));

    const int32_t button_state = AMotionEvent_getButtonState(event);
    const auto sync_button = [&](const GHOST_TButton mask, const int32_t android_mask) {
      const bool down = (button_state & android_mask) != 0;
      if (buttons_.get(mask) != down) {
        buttons_.set(mask, down);
        pushEvent(std::make_unique<GHOST_EventButton>(getMilliSeconds(),
                                                       down ? GHOST_kEventButtonDown :
                                                              GHOST_kEventButtonUp,
                                                       window_,
                                                       mask,
                                                       GHOST_TABLET_DATA_NONE));
      }
    };
    sync_button(GHOST_kButtonMaskLeft, AMOTION_EVENT_BUTTON_PRIMARY);
    sync_button(GHOST_kButtonMaskRight, AMOTION_EVENT_BUTTON_SECONDARY);
    sync_button(GHOST_kButtonMaskMiddle, AMOTION_EVENT_BUTTON_TERTIARY);
    sync_button(GHOST_kButtonMaskButton4, AMOTION_EVENT_BUTTON_BACK);
    sync_button(GHOST_kButtonMaskButton5, AMOTION_EVENT_BUTTON_FORWARD);

    if (action == AMOTION_EVENT_ACTION_SCROLL) {
      const float vertical = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_VSCROLL, 0);
      const float horizontal = AMotionEvent_getAxisValue(event, AMOTION_EVENT_AXIS_HSCROLL, 0);
      if (vertical != 0.0f) {
        pushEvent(std::make_unique<GHOST_EventWheel>(getMilliSeconds(),
                                                     window_,
                                                     GHOST_kEventWheelAxisVertical,
                                                     vertical > 0.0f ? 1 : -1));
      }
      if (horizontal != 0.0f) {
        pushEvent(std::make_unique<GHOST_EventWheel>(getMilliSeconds(),
                                                     window_,
                                                     GHOST_kEventWheelAxisHorizontal,
                                                     horizontal > 0.0f ? 1 : -1));
      }
    }
    return 1;
  }

  /* Direct-touch regions (XYZ globe / KEYBOARD button, Shelby 28/12/2026):
   * separated from the screen mode, the finger itself acts there. A contact
   * landing in one presses the left button absolutely at the finger and
   * drags it, in trackpad mode and with a button latched alike; captured
   * controls still win where they overlap. A second finger ends the direct
   * contact cleanly and the usual gestures take over from there. */
  if (tool_type == AMOTION_EVENT_TOOL_TYPE_FINGER && direct_touch_id_ == -1 &&
      action == AMOTION_EVENT_ACTION_DOWN && count == 1)
  {
    const int32_t x = int32_t(ghost_android_scale_input(AMotionEvent_getX(event, 0)));
    const int32_t y = int32_t(ghost_android_scale_input(AMotionEvent_getY(event, 0)));
    if (!window_->shouldCaptureTouch(x, y) && window_->isTouchDirectRegion(x, y)) {
      direct_touch_id_ = AMotionEvent_getPointerId(event, 0);
      if (window_->isTouchTrackpad()) {
        direct_saved_valid_ = true;
        direct_saved_x_ = cursor_x_;
        direct_saved_y_ = cursor_y_;
        direct_saved_fx_ = cursor_fx_;
        direct_saved_fy_ = cursor_fy_;
      }
      touchCancelPending();
      cursor_x_ = x;
      cursor_y_ = y;
      cursor_fx_ = float(x);
      cursor_fy_ = float(y);
      meta_state_ = AMotionEvent_getMetaState(event) | latched_meta_;
      pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                    GHOST_kEventCursorMove,
                                                    window_,
                                                    x,
                                                    y,
                                                    GHOST_TABLET_DATA_NONE,
                                                    false,
                                                    0,
                                                    0,
                                                    true));
      touch_tablet_ = GHOST_TABLET_DATA_NONE;
      touchSendButton(GHOST_kButtonMaskLeft, GHOST_kEventButtonDown);
      return 1;
    }
  }
  if (direct_touch_id_ != -1 && tool_type == AMOTION_EVENT_TOOL_TYPE_FINGER) {
    const int32_t action_index = (AMotionEvent_getAction(event) &
                                  AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                                 AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    bool direct_present = false;
    for (size_t i = 0; i < count; i++) {
      if (AMotionEvent_getPointerId(event, i) == direct_touch_id_) {
        direct_present = true;
        const int32_t x = int32_t(ghost_android_scale_input(AMotionEvent_getX(event, i)));
        const int32_t y = int32_t(ghost_android_scale_input(AMotionEvent_getY(event, i)));
        cursor_x_ = x;
        cursor_y_ = y;
        cursor_fx_ = float(x);
        cursor_fy_ = float(y);
        pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                      GHOST_kEventCursorMove,
                                                      window_,
                                                      x,
                                                      y,
                                                      GHOST_TABLET_DATA_NONE,
                                                      false,
                                                      0,
                                                      0,
                                                      true));
        break;
      }
    }
    const bool direct_up = (action == AMOTION_EVENT_ACTION_UP ||
                            action == AMOTION_EVENT_ACTION_CANCEL ||
                            (action == AMOTION_EVENT_ACTION_POINTER_UP &&
                             AMotionEvent_getPointerId(event, size_t(action_index)) ==
                                 direct_touch_id_));
    if (direct_up || !direct_present || count >= 2) {
      if (touch_button_down_ && touch_button_ == GHOST_kButtonMaskLeft) {
        touchSendButton(GHOST_kButtonMaskLeft, GHOST_kEventButtonUp);
      }
      direct_touch_id_ = -1;
      if (direct_saved_valid_) {
        /* Put the relative cursor back where it was before the direct
         * contact: marker unmoved, next relative drag anchors here. */
        direct_saved_valid_ = false;
        cursor_x_ = direct_saved_x_;
        cursor_y_ = direct_saved_y_;
        cursor_fx_ = direct_saved_fx_;
        cursor_fy_ = direct_saved_fy_;
        pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                      GHOST_kEventCursorMove,
                                                      window_,
                                                      cursor_x_,
                                                      cursor_y_,
                                                      GHOST_TABLET_DATA_NONE,
                                                      false,
                                                      0,
                                                      0,
                                                      true));
      }
      if (count < 2) {
        pushEvent(std::make_unique<GHOST_Event>(
            getMilliSeconds(), GHOST_kEventCursorHoverClear, window_));
        return 1;
      }
      /* Second finger arrived: fall through to the gesture paths with the
       * direct press already released. */
    }
    else {
      return 1;
    }
  }

  /* Latched mouse button (mouse square double-tap, Shelby 26/12/2026): the
   * button is already pressed, so a finger elsewhere on the screen drags with
   * it held -- plain cursor motion following that finger, no emulated button,
   * no orbit/pan/zoom classification, and the captured contact on the square
   * is not cancelled by the dragging finger arriving. Taps on the captured
   * controls themselves still go through the capture path below (that is how
   * the button is unlatched, and how modifiers/letters stay reachable). */
  const bool mouse_latched = window_->isTouchMouseLatched();
  if ((mouse_latched || latch_drag_active_ || latch_ignored_id_ != -1) &&
      tool_type == AMOTION_EVENT_TOOL_TYPE_FINGER)
  {
    const int32_t action_index = (AMotionEvent_getAction(event) &
                                  AMOTION_EVENT_ACTION_POINTER_INDEX_MASK) >>
                                 AMOTION_EVENT_ACTION_POINTER_INDEX_SHIFT;
    const auto pointer_xy = [&](const size_t i, int32_t &r_x, int32_t &r_y) {
      r_x = int32_t(ghost_android_scale_input(AMotionEvent_getX(event, i)));
      r_y = int32_t(ghost_android_scale_input(AMotionEvent_getY(event, i)));
    };
    if (count >= 2) {
      if (action == AMOTION_EVENT_ACTION_POINTER_DOWN && !touch_captured_) {
        /* A new finger on a captured control while the dragging finger is down
         * still belongs to that control -- this is the double-tap that unlatches
         * without lifting the dragging finger first, and modifier/letter taps
         * stay reachable mid-drag. */
        const int32_t down_id = AMotionEvent_getPointerId(event, size_t(action_index));
        int32_t x, y;
        pointer_xy(size_t(action_index), x, y);
        if (down_id != latch_drag_id_ && window_->shouldCaptureTouch(x, y)) {
          touch_captured_ = true;
          touch_captured_id_ = down_id;
          pushEvent(std::make_unique<GHOST_EventTouch>(
              getMilliSeconds(),
              window_,
              GHOST_TEventTouchData{0, uint64_t(down_id), x, y, GHOST_TTouchPhase::Down}));
          return 1;
        }
      }
      if (mouse_latched && !latch_drag_active_) {
        for (size_t i = 0; i < count; i++) {
          const int32_t id = AMotionEvent_getPointerId(event, i);
          if (id != touch_captured_id_ && id != latch_ignored_id_) {
            latch_drag_active_ = true;
            latch_drag_id_ = id;
            break;
          }
        }
      }
      for (size_t i = 0; i < count; i++) {
        const int32_t id = AMotionEvent_getPointerId(event, i);
        if (id != touch_captured_id_ && id != latch_drag_id_) {
          latch_ignored_id_ = id;
        }
      }
      if (action == AMOTION_EVENT_ACTION_CANCEL) {
        if (touch_captured_) {
          pushEvent(std::make_unique<GHOST_EventTouch>(
              getMilliSeconds(),
              window_,
              GHOST_TEventTouchData{
                  0, uint64_t(touch_captured_id_), cursor_x_, cursor_y_,
                  GHOST_TTouchPhase::Cancel}));
          touch_captured_ = false;
          touch_captured_id_ = -1;
        }
        latch_drag_active_ = false;
        latch_drag_id_ = -1;
        latch_ignored_id_ = -1;
        pad_active_ = false;
        return 1;
      }
      if (action == AMOTION_EVENT_ACTION_POINTER_UP) {
        const int32_t up_id = AMotionEvent_getPointerId(event, size_t(action_index));
        int32_t x, y;
        pointer_xy(size_t(action_index), x, y);
        if (up_id == latch_drag_id_) {
          if (mouse_latched) {
            latchDragCursor(ghost_android_scale_input(AMotionEvent_getX(event, size_t(action_index))),
                            ghost_android_scale_input(AMotionEvent_getY(event, size_t(action_index))));
          }
          latch_drag_active_ = false;
          latch_drag_id_ = -1;
          pad_active_ = false;
        }
        else if (up_id == touch_captured_id_) {
          pushEvent(std::make_unique<GHOST_EventTouch>(
              getMilliSeconds(),
              window_,
              GHOST_TEventTouchData{
                  0, uint64_t(up_id), x, y, GHOST_TTouchPhase::Up}));
          touch_captured_ = false;
          touch_captured_id_ = -1;
        }
        else if (up_id == latch_ignored_id_) {
          latch_ignored_id_ = -1;
        }
        return 1;
      }
      if (!mouse_latched) {
        /* Unlatched while fingers are still down: swallow the rest of this
         * contact set instead of letting it become a gesture mid-drag. The
         * captured contact is cancelled once so its owner sees an end. */
        if (touch_captured_) {
          pushEvent(std::make_unique<GHOST_EventTouch>(
              getMilliSeconds(),
              window_,
              GHOST_TEventTouchData{
                  0, uint64_t(touch_captured_id_), cursor_x_, cursor_y_,
                  GHOST_TTouchPhase::Cancel}));
          touch_captured_ = false;
          touch_captured_id_ = -1;
        }
        pad_active_ = false;
        return 1;
      }
      for (size_t i = 0; i < count; i++) {
        const int32_t id = AMotionEvent_getPointerId(event, i);
        int32_t x, y;
        pointer_xy(i, x, y);
        if (id == latch_drag_id_) {
          latchDragCursor(ghost_android_scale_input(AMotionEvent_getX(event, i)),
                          ghost_android_scale_input(AMotionEvent_getY(event, i)));
        }
        else if (id == touch_captured_id_) {
          pushEvent(std::make_unique<GHOST_EventTouch>(
              getMilliSeconds(),
              window_,
              GHOST_TEventTouchData{0, uint64_t(id), x, y, GHOST_TTouchPhase::Motion}));
        }
      }
      return 1;
    }
    if (count == 1) {
      const int32_t id = AMotionEvent_getPointerId(event, 0);
      int32_t x, y;
      pointer_xy(0, x, y);
      if (id == latch_ignored_id_ && action != AMOTION_EVENT_ACTION_DOWN) {
        if (action == AMOTION_EVENT_ACTION_UP || action == AMOTION_EVENT_ACTION_CANCEL) {
          latch_ignored_id_ = -1;
        }
        return 1;
      }
      if (!touch_captured_ && (mouse_latched || latch_drag_active_)) {
        if (action == AMOTION_EVENT_ACTION_DOWN && window_->shouldCaptureTouch(x, y))
        {
          /* A tap on the square/wheel/bar while latched belongs to that
           * control; fall through to the capture path below. */
          latch_drag_active_ = false;
          latch_drag_id_ = -1;
          latch_ignored_id_ = -1;
        }
        else {
          if (action == AMOTION_EVENT_ACTION_DOWN) {
            latch_drag_active_ = true;
            latch_drag_id_ = id;
            latch_ignored_id_ = -1;
            touchCancelPending();
          }
          if (id == latch_drag_id_) {
            latchDragCursor(ghost_android_scale_input(AMotionEvent_getX(event, 0)),
                            ghost_android_scale_input(AMotionEvent_getY(event, 0)));
            if (action == AMOTION_EVENT_ACTION_UP ||
                action == AMOTION_EVENT_ACTION_CANCEL)
            {
              latch_drag_active_ = false;
              latch_drag_id_ = -1;
              pad_active_ = false;
            }
            return 1;
          }
        }
      }
    }
  }

  /* A second finger ends a captured contact (modifier wheel) as a cancel, so
   * the wheel never keeps a contact whose release it will not see, and the
   * multi-finger gesture below starts clean. */
  if (touch_captured_ && count >= 2) {
    touch_captured_ = false;
    pushEvent(std::make_unique<GHOST_EventTouch>(
        getMilliSeconds(),
        window_,
        GHOST_TEventTouchData{
            0, uint64_t(touch_captured_id_), cursor_x_, cursor_y_, GHOST_TTouchPhase::Cancel}));
    touch_captured_id_ = -1;
  }

  /* Three-finger drag: "Move the view" (Shift + middle mouse). Two fingers already orbit, so the
   * third finger is what buys the viewport a dedicated pan. Finish immediately when one of the
   * three fingers is lifted so a following two-finger gesture starts with clean state. */
  if (count >= 3) {
    if (!touch_pan_active_) {
      touchCancelPending();
    }
    float cx = 0.0f, cy = 0.0f;
    for (int i = 0; i < 3; i++) {
      cx += ghost_android_scale_input(AMotionEvent_getX(event, i));
      cy += ghost_android_scale_input(AMotionEvent_getY(event, i));
    }
    const int32_t x = int32_t(cx / 3.0f);
    const int32_t y = int32_t(cy / 3.0f);
    cursor_x_ = x;
    cursor_y_ = y;
    pushEvent(std::make_unique<GHOST_EventCursor>(
        getMilliSeconds(), GHOST_kEventCursorMove, window_, x, y, GHOST_TABLET_DATA_NONE));

    if (action == AMOTION_EVENT_ACTION_POINTER_UP || action == AMOTION_EVENT_ACTION_UP ||
        action == AMOTION_EVENT_ACTION_CANCEL)
    {
      touchEndPan();
    }
    else if (!touch_pan_active_) {
      /* Shift goes down before the button: a keymap item is matched against the modifiers the
       * press itself carries, so pressing it afterwards would still select the orbit binding. */
      touchSendShift(true);
      touchSendButton(GHOST_kButtonMaskMiddle, GHOST_kEventButtonDown);
      touch_pan_active_ = true;
    }
    gesture_active_ = false;
    return 1;
  }

  touchEndPan();

  /* Two fingers: either a pan or a zoom, decided once and then held for the
   * rest of the gesture. Both used to be emitted on every frame, so the jitter
   * between two fingers zoomed the view while they were being dragged to
   * scroll it. A gesture is never a click, so drop any press still waiting to
   * be classified. */
  if (count >= 2) {
    touchCancelPending();
    const float x0 = ghost_android_scale_input(AMotionEvent_getX(event, 0)),
                y0 = ghost_android_scale_input(AMotionEvent_getY(event, 0));
    const float x1 = ghost_android_scale_input(AMotionEvent_getX(event, 1)),
                y1 = ghost_android_scale_input(AMotionEvent_getY(event, 1));
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    const float dist = std::hypot(x1 - x0, y1 - y0);

    if (!gesture_active_) {
      gesture_active_ = true;
      gesture_kind_ = GestureKind::Undecided;
      gesture_start_x_ = cx;
      gesture_start_y_ = cy;
      gesture_start_dist_ = dist;
      gesture_prev_x_ = cx;
      gesture_prev_y_ = cy;
      gesture_prev_dist_ = dist;
      return 1;
    }

    if (gesture_kind_ == GestureKind::Undecided) {
      /* Both readings grow together at the start of any two-finger touch, so
       * wait until one of them is clearly ahead. Emitting both in the meantime
       * is what made scrolling a panel zoom it as well. */
      const float moved = std::hypot(cx - gesture_start_x_, cy - gesture_start_y_);
      const float spread = std::fabs(dist - gesture_start_dist_);
      if (moved < GESTURE_DECIDE_PX && spread < GESTURE_DECIDE_PX) {
        gesture_prev_x_ = cx;
        gesture_prev_y_ = cy;
        gesture_prev_dist_ = dist;
        return 1;
      }
      gesture_kind_ = (spread > moved) ? GestureKind::Zoom : GestureKind::Pan;
    }

    if (gesture_kind_ == GestureKind::Pan) {
      pushEvent(std::make_unique<GHOST_EventTrackpad>(getMilliSeconds(),
                                                      window_,
                                                      GHOST_kTrackpadEventScroll,
                                                      int32_t(cx),
                                                      int32_t(cy),
                                                      /* Report the physical finger delta; the
                                                       * inverted flag below is what makes the
                                                       * view follow the fingers. Negating here
                                                       * too only fixes the consumers that ignore
                                                       * the flag, inverting all the others. */
                                                      int32_t(cx - gesture_prev_x_),
                                                      int32_t(cy - gesture_prev_y_),
                                                      /* Direct touch is natural scrolling, as
                                                       * macOS reports it. */
                                                      true));
    }
    else {
      pushEvent(std::make_unique<GHOST_EventTrackpad>(getMilliSeconds(),
                                                      window_,
                                                      GHOST_kTrackpadEventMagnify,
                                                      int32_t(cx),
                                                      int32_t(cy),
                                                      int32_t(dist - gesture_prev_dist_),
                                                      0,
                                                      false));
    }
    gesture_prev_x_ = cx;
    gesture_prev_y_ = cy;
    gesture_prev_dist_ = dist;
    return 1;
  }

  gesture_active_ = false;

  const bool hover_exit = action == AMOTION_EVENT_ACTION_HOVER_EXIT;
  const GHOST_TabletData tablet = hover_exit ? GHOST_TABLET_DATA_NONE :
                                              tablet_from_event(event);
  int32_t x = int32_t(ghost_android_scale_input(AMotionEvent_getX(event, 0)));
  int32_t y = int32_t(ghost_android_scale_input(AMotionEvent_getY(event, 0)));
  meta_state_ = AMotionEvent_getMetaState(event) | latched_meta_;

  /* Touch capture (modifier wheel): a finger that lands on a captured control
   * belongs to it for the whole contact and is reported as touch events only,
   * never as emulated mouse input. This is the contract the SDL backend
   * implements and the wheel is written against; without it the wheel saw
   * only the delayed, slop-gated emulated button -- its Favorites button
   * highlighted under the parked cursor instead of opening the menu, latched
   * buttons looked stuck selected, and dragging its handle jumped by the
   * slop and orbited the viewport at the same time. A stylus is never
   * captured: the wheel ignores pen input by design. */
  if (!hover_exit && tablet.Active == GHOST_kTabletModeNone) {
    if (action == AMOTION_EVENT_ACTION_DOWN && window_->shouldCaptureTouch(x, y)) {
      touch_captured_ = true;
      touch_captured_id_ = AMotionEvent_getPointerId(event, 0);
      touchCancelPending();
    }
    if (touch_captured_) {
      /* In trackpad mode the cursor stays where it was: tapping a control
       * must not drag the relative cursor onto the control itself. */
      if (!window_->isTouchTrackpad()) {
        cursor_x_ = x;
        cursor_y_ = y;
      }
      const GHOST_TTouchPhase phase = action == AMOTION_EVENT_ACTION_DOWN ?
                                          GHOST_TTouchPhase::Down :
                                      action == AMOTION_EVENT_ACTION_UP ?
                                          GHOST_TTouchPhase::Up :
                                      action == AMOTION_EVENT_ACTION_CANCEL ?
                                          GHOST_TTouchPhase::Cancel :
                                          GHOST_TTouchPhase::Motion;
      pushEvent(std::make_unique<GHOST_EventTouch>(
          getMilliSeconds(),
          window_,
          GHOST_TEventTouchData{0, uint64_t(touch_captured_id_), x, y, phase}));
      if (phase == GHOST_TTouchPhase::Up || phase == GHOST_TTouchPhase::Cancel) {
        touch_captured_ = false;
        touch_captured_id_ = -1;
      }
      return 1;
    }
  }

  /* Trackpad mode (Shelby, 27/12/2026): one finger moves the cursor by
   * delta, Winlator-style, and clicks land at the cursor -- a short tap is a
   * left click there, holding still is a right click there (timed in
   * touchLongPressCheck), dragging only moves the cursor. Captured controls
   * above and two/three-finger gestures keep their usual paths, and a
   * stylus stays absolute. The finger's landing point never teleports the
   * cursor: the first contact only anchors. */
  if (!hover_exit && tablet.Active == GHOST_kTabletModeNone && window_->isTouchTrackpad()) {
    touch_tablet_ = tablet;
    switch (action) {
      case AMOTION_EVENT_ACTION_DOWN:
        hover_exit_pending_ = false;
        touch_pending_ = true;
        touch_down_time_ = getMilliSeconds();
        touch_down_x_ = x;
        touch_down_y_ = y;
        pad_drag_dist_ = 0.0f;
        /* Float finger position: x/y above are truncated to int after the
         * render-scale division, which quantizes a slow drag into 0/1px
         * steps and starves the relative cursor (run #24 report: the
         * marker barely moved). The fraction must survive into the delta. */
        anchorRelative(ghost_android_scale_input(AMotionEvent_getX(event, 0)),
                       ghost_android_scale_input(AMotionEvent_getY(event, 0)));
        return 1;
      case AMOTION_EVENT_ACTION_MOVE:
        if (!pad_active_) {
          anchorRelative(ghost_android_scale_input(AMotionEvent_getX(event, 0)),
                         ghost_android_scale_input(AMotionEvent_getY(event, 0)));
          return 1;
        }
        relativeCursorMove(ghost_android_scale_input(AMotionEvent_getX(event, 0)),
                           ghost_android_scale_input(AMotionEvent_getY(event, 0)));
        if (touch_pending_ && pad_drag_dist_ > float(TOUCH_SLOP_PX)) {
          /* It travelled: a cursor drag, not a tap waiting to click. */
          touch_pending_ = false;
        }
        return 1;
      case AMOTION_EVENT_ACTION_UP:
      case AMOTION_EVENT_ACTION_CANCEL:
        if (touch_pending_ && action == AMOTION_EVENT_ACTION_UP) {
          /* Short tap without travelling: left click at the cursor. */
          touch_pending_ = false;
          touchSendButton(GHOST_kButtonMaskLeft, GHOST_kEventButtonDown);
        }
        touch_pending_ = false;
        if (touch_button_down_) {
          touchSendButton(touch_button_, GHOST_kEventButtonUp);
        }
        pad_active_ = false;
        return 1;
      default:
        return 1;
    }
  }

  /* A pointer that leaves proximity simply stops sending events, so reporting its last
   * position keeps the button under it highlighted and its tooltip on screen forever.
   * Park it outside the window instead, which is what actually happened. Not while a
   * button is held, so losing range mid-drag doesn't fling the cursor. */
  if (hover_exit && !touch_button_down_ && !stylus_button_down_) {
    hover_exit_pending_ = true;
    hover_exit_time_ = getMilliSeconds();
  }
  cursor_x_ = x;
  cursor_y_ = y;

  touch_tablet_ = tablet;

  /* Cursor tracks the tip whether touching or hovering (S Pen proximity).
   * Finger motion is marked as touch so the window manager and the modifier
   * wheel do not treat the parked finger position as mouse hover after the
   * finger lifts (buttons stayed highlighted/selected). */
  pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                GHOST_kEventCursorMove,
                                                window_,
                                                x,
                                                y,
                                                tablet,
                                                false,
                                                0,
                                                0,
                                                tablet.Active == GHOST_kTabletModeNone));

  /* S Pen side button: independent right-click, in hover or contact. */
  const bool side = (AMotionEvent_getButtonState(event) &
                     AMOTION_EVENT_BUTTON_STYLUS_PRIMARY) != 0;
  if (side != stylus_button_down_) {
    stylus_button_down_ = side;
    buttons_.set(GHOST_kButtonMaskRight, side);
    pushEvent(std::make_unique<GHOST_EventButton>(
        getMilliSeconds(),
        side ? GHOST_kEventButtonDown : GHOST_kEventButtonUp,
        window_,
        GHOST_kButtonMaskRight,
        tablet));
  }

  /* A stylus has its own buttons, so its tip maps straight to the left button.
   * A finger cannot express a right-click, so the button is chosen from how long
   * the press is held (see touchLongPressCheck). */
  const bool is_stylus = tablet.Active != GHOST_kTabletModeNone;

  switch (action) {
    case AMOTION_EVENT_ACTION_DOWN:
      /* Contact followed, so the exit was the tip touching down, not a departure. */
      hover_exit_pending_ = false;
      if (is_stylus) {
        touchSendButton(GHOST_kButtonMaskLeft, GHOST_kEventButtonDown);
      }
      else {
        touch_pending_ = true;
        touch_down_time_ = getMilliSeconds();
        touch_down_x_ = x;
        touch_down_y_ = y;
      }
      return 1;

    case AMOTION_EVENT_ACTION_MOVE:
      /* Base touch (Shelby, 26/12/2026): a drag that starts moving right away
       * is the middle button, so one finger orbits the viewport instead of
       * drawing a box selection. Holding still briefly first (past
       * TOUCH_HOLD_DRAG_MS, before the long-press right-click) makes it the
       * left button, which is what the transform gizmo, sliders and editor
       * borders need. A tap stays a left click, a still hold a right click. */
      if (touch_pending_ && (abs(x - touch_down_x_) > TOUCH_SLOP_PX ||
                             abs(y - touch_down_y_) > TOUCH_SLOP_PX))
      {
        touch_pending_ = false;
        /* Press where the finger landed, not where it has already travelled to. The
         * press position is what Blender measures its own drag threshold from and what
         * decides which widget was pressed, so reporting the current point would both
         * start the drag over and aim it at whatever has since slid under the finger.
         * The cursor is put back afterwards, so the press is bracketed by the move it
         * belongs to. */
        pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                      GHOST_kEventCursorMove,
                                                      window_,
                                                      touch_down_x_,
                                                      touch_down_y_,
                                                      tablet,
                                                      false,
                                                      0,
                                                      0,
                                                      true));
        touchSendButton(getMilliSeconds() - touch_down_time_ >= TOUCH_HOLD_DRAG_MS ?
                            GHOST_kButtonMaskLeft :
                            GHOST_kButtonMaskMiddle,
                        GHOST_kEventButtonDown);
        pushEvent(std::make_unique<GHOST_EventCursor>(
            getMilliSeconds(), GHOST_kEventCursorMove, window_, x, y, tablet, false, 0, 0, true));
      }
      return 1;

    case AMOTION_EVENT_ACTION_UP:
    case AMOTION_EVENT_ACTION_CANCEL:
      /* Released before the long-press elapsed: a plain tap, press and release. */
      if (touch_pending_) {
        touch_pending_ = false;
        touchSendButton(GHOST_kButtonMaskLeft, GHOST_kEventButtonDown);
      }
      if (touch_button_down_) {
        touchSendButton(touch_button_, GHOST_kEventButtonUp);
      }
      /* A lifted finger leaves no hover behind: clear it so the button under
       * the tap does not stay highlighted as if still selected. After the
       * release, so a popup the tap opened keeps its anchor position. */
      if (!is_stylus) {
        pushEvent(std::make_unique<GHOST_Event>(
            getMilliSeconds(), GHOST_kEventCursorHoverClear, window_));
      }
      return 1;

    default:
      return 1;
  }
}

void GHOST_SystemAndroid::anchorRelative(float finger_x, float finger_y)
{
  pad_last_x_ = finger_x;
  pad_last_y_ = finger_y;
  uint32_t width = 0, height = 0;
  getMainDisplayDimensions(width, height);
  cursor_fx_ = cursor_x_ >= 0 ? float(cursor_x_) : float(width / 2);
  cursor_fy_ = cursor_y_ >= 0 ? float(cursor_y_) : float(height / 2);
  pad_active_ = true;
}

void GHOST_SystemAndroid::relativeCursorMove(float finger_x, float finger_y)
{
  const float dx = finger_x - pad_last_x_;
  const float dy = finger_y - pad_last_y_;
  pad_last_x_ = finger_x;
  pad_last_y_ = finger_y;
  pad_drag_dist_ += std::hypot(dx, dy);
  /* Acceleration (run #25): near 1:1 even when slow, so a slow continuous
   * drag moves proportionally with no dead zone -- the old stepped curve
   * started at 0.6x on already render-scaled deltas and the marker felt
   * stuck. A fast swipe still crosses the screen without re-lifting. */
  const float speed = std::hypot(dx, dy);
  const float gain = std::clamp(0.95f + speed * 0.045f, 0.95f, 2.4f);
  uint32_t width = 0, height = 0;
  getMainDisplayDimensions(width, height);
  cursor_fx_ = std::clamp(cursor_fx_ + dx * gain, 0.0f, float(std::max(width, 1u) - 1));
  cursor_fy_ = std::clamp(cursor_fy_ + dy * gain, 0.0f, float(std::max(height, 1u) - 1));
  const int32_t new_x = int32_t(std::lround(cursor_fx_));
  const int32_t new_y = int32_t(std::lround(cursor_fy_));
  if (new_x == cursor_x_ && new_y == cursor_y_) {
    /* Sub-pixel remainder stays accumulated in cursor_fx_/fy_; emitting a
     * motion event for an unchanged pixel only costs a redraw. */
    return;
  }
  cursor_x_ = new_x;
  cursor_y_ = new_y;
  /* Motion only, marked as touch like every other finger motion, so no
   * hover is left behind when the finger lifts. */
  pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                GHOST_kEventCursorMove,
                                                window_,
                                                cursor_x_,
                                                cursor_y_,
                                                GHOST_TABLET_DATA_NONE,
                                                false,
                                                0,
                                                0,
                                                true));
}

void GHOST_SystemAndroid::latchDragCursor(float x, float y)
{
  /* Relative since run #24 (both modes): the first call only anchors, so
   * the cursor parts from where it was instead of jumping to where the
   * dragging finger landed -- the known limit of the latched drag. The
   * latched press is already in Blender's event state, so the motion that
   * follows is a drag with the button held. */
  if (!pad_active_) {
    anchorRelative(x, y);
    return;
  }
  relativeCursorMove(x, y);
}

void GHOST_SystemAndroid::touchSendButton(GHOST_TButton mask, GHOST_TEventType type)
{
  const bool down = type == GHOST_kEventButtonDown;
  buttons_.set(mask, down);
  touch_button_ = mask;
  touch_button_down_ = down;
  pushEvent(std::make_unique<GHOST_EventButton>(getMilliSeconds(),
                                                type,
                                                window_,
                                                mask,
                                                touch_tablet_,
                                                touch_tablet_.Active == GHOST_kTabletModeNone));
}

void GHOST_SystemAndroid::touchSendShift(bool down)
{
  if (touch_shift_active_ == down) {
    return;
  }
  touch_shift_active_ = down;
  /* The window manager re-reads getModifierKeys() on every button event (see touch_shift_active_)
   * and injects a matching press or release whenever it disagrees with the event state, so the
   * synthetic key event only survives if meta_state_ tells the same story. */
  if (down) {
    meta_state_ |= AMETA_SHIFT_ON;
  }
  else {
    meta_state_ &= ~AMETA_SHIFT_ON;
  }
  pushEvent(std::make_unique<GHOST_EventKey>(getMilliSeconds(),
                                             down ? GHOST_kEventKeyDown : GHOST_kEventKeyUp,
                                             window_,
                                             GHOST_kKeyLeftShift,
                                             false));
}

void GHOST_SystemAndroid::touchEndPan()
{
  if (!touch_pan_active_) {
    return;
  }
  touch_pan_active_ = false;
  touchSendButton(GHOST_kButtonMaskMiddle, GHOST_kEventButtonUp);
  /* Release Shift only after the button, so the release the operator is waiting for still
   * carries the modifier its press was matched with. */
  touchSendShift(false);
}

void GHOST_SystemAndroid::hoverExitCheck()
{
  /* Long enough that a touch-down always arrives first, short enough that a
   * tooltip does not outlive the stylus by anything noticeable. */
  const uint64_t park_delay_ms = 100;
  if (!hover_exit_pending_ || touch_button_down_ || stylus_button_down_) {
    return;
  }
  if (getMilliSeconds() - hover_exit_time_ < park_delay_ms) {
    return;
  }
  hover_exit_pending_ = false;
  cursor_x_ = cursor_y_ = -1;
  pushEvent(std::make_unique<GHOST_EventCursor>(
      getMilliSeconds(), GHOST_kEventCursorMove, window_, -1, -1, GHOST_TABLET_DATA_NONE));
}

void GHOST_SystemAndroid::touchLongPressCheck()
{
  if (!touch_pending_ || getMilliSeconds() - touch_down_time_ < TOUCH_LONG_PRESS_MS) {
    return;
  }
  /* Moving, so it is a drag that has not yet travelled far enough to be called one, not a hold.
   * Anything aimed at a small target is approached slowly -- an editor border above all -- and
   * turning that into a right click half a second in is what made a border impossible to drag
   * with a finger while a stylus, whose press is sent on contact, had no trouble. Leave the press
   * pending: the slop decides, or the finger lifts and it becomes a tap. */
  if (window_ && window_->isTouchTrackpad()) {
    /* The cursor sits away from the finger by design; travel is what tells
     * a hold from a slow drag here. */
    if (pad_drag_dist_ > float(TOUCH_LONG_PRESS_MOVE_PX)) {
      return;
    }
  }
  else if (abs(cursor_x_ - touch_down_x_) > TOUCH_LONG_PRESS_MOVE_PX ||
           abs(cursor_y_ - touch_down_y_) > TOUCH_LONG_PRESS_MOVE_PX)
  {
    return;
  }
  /* Held in place long enough: emit a right-click instead. */
  touch_pending_ = false;
  touchSendButton(GHOST_kButtonMaskRight, GHOST_kEventButtonDown);
}

void GHOST_SystemAndroid::touchCancelPending()
{
  touch_pending_ = false;
  pad_active_ = false;
  if (touch_button_down_) {
    touchSendButton(touch_button_, GHOST_kEventButtonUp);
  }
}

static GHOST_TKey convertAndroidKey(int32_t keycode)
{
  if (keycode >= AKEYCODE_A && keycode <= AKEYCODE_Z) {
    return GHOST_TKey(GHOST_kKeyA + (keycode - AKEYCODE_A));
  }
  if (keycode >= AKEYCODE_0 && keycode <= AKEYCODE_9) {
    return GHOST_TKey(GHOST_kKey0 + (keycode - AKEYCODE_0));
  }
  switch (keycode) {
    case AKEYCODE_SPACE:
      return GHOST_kKeySpace;
    case AKEYCODE_ENTER:
      return GHOST_kKeyEnter;
    case AKEYCODE_DEL:
      return GHOST_kKeyBackSpace;
    case AKEYCODE_FORWARD_DEL:
      return GHOST_kKeyDelete;
    case AKEYCODE_TAB:
      return GHOST_kKeyTab;
    case AKEYCODE_ESCAPE:
    case AKEYCODE_BACK:
      return GHOST_kKeyEsc;
    case AKEYCODE_DPAD_LEFT:
      return GHOST_kKeyLeftArrow;
    case AKEYCODE_DPAD_RIGHT:
      return GHOST_kKeyRightArrow;
    case AKEYCODE_DPAD_UP:
      return GHOST_kKeyUpArrow;
    case AKEYCODE_DPAD_DOWN:
      return GHOST_kKeyDownArrow;
    default:
      return GHOST_kKeyUnknown;
  }
}

int32_t GHOST_SystemAndroid::handleKeyEvent(AInputEvent *event)
{
  meta_state_ = AKeyEvent_getMetaState(event) | latched_meta_;
  const GHOST_TKey key = convertAndroidKey(AKeyEvent_getKeyCode(event));
  if (key == GHOST_kKeyUnknown) {
    return 0;
  }
  const bool down = AKeyEvent_getAction(event) == AKEY_EVENT_ACTION_DOWN;
  const bool repeat = AKeyEvent_getRepeatCount(event) > 0;
  pushEvent(std::make_unique<GHOST_EventKey>(
      getMilliSeconds(), down ? GHOST_kEventKeyDown : GHOST_kEventKeyUp, window_, key, repeat));
  return 1;
}

/* Byte length of the UTF-8 character starting at a lead byte. */
static int utf8_char_len(unsigned char lead)
{
  if (lead < 0x80) {
    return 1;
  }
  if ((lead >> 5) == 0x6) {
    return 2;
  }
  if ((lead >> 4) == 0xE) {
    return 3;
  }
  if ((lead >> 3) == 0x1E) {
    return 4;
  }
  return 1;
}

void GHOST_SystemAndroid::handleTextInput(const char *utf8_string)
{
  if (!utf8_string) {
    return;
  }
  std::scoped_lock lock(java_input_mutex_);
  java_text_.push_back(utf8_string);
}

void GHOST_SystemAndroid::handleJavaKeyEvent(int32_t keycode, int32_t action, int32_t meta_state)
{
  std::scoped_lock lock(java_input_mutex_);
  java_keys_.push_back({keycode, action, meta_state});
}

void GHOST_SystemAndroid::handleOpenMainFile(const char *path)
{
  if (!path || !path[0]) {
    return;
  }
  std::scoped_lock lock(java_input_mutex_);
  java_open_files_.push_back(path);
}

void GHOST_SystemAndroid::handleBallClick(int32_t button)
{
  std::scoped_lock lock(java_input_mutex_);
  java_ball_events_.push_back({button, 0});
}

void GHOST_SystemAndroid::handleBallArm(int32_t button, bool armed)
{
  std::scoped_lock lock(java_input_mutex_);
  java_ball_events_.push_back({button, armed ? 1 : 2});
}

void GHOST_SystemAndroid::handleModifier(int32_t modifier, bool down)
{
  std::scoped_lock lock(java_input_mutex_);
  java_modifier_events_.push_back({modifier, down});
}

void GHOST_SystemAndroid::drainJavaInput()
{
  std::vector<std::string> text;
  std::vector<JavaKeyEvent> keys;
  std::vector<std::string> open_files;
  std::vector<JavaBallEvent> ball_events;
  std::vector<JavaModifierEvent> modifier_events;
  {
    std::scoped_lock lock(java_input_mutex_);
    if (java_text_.empty() && java_keys_.empty() && java_open_files_.empty() &&
        java_ball_events_.empty() && java_modifier_events_.empty())
    {
      return;
    }
    text.swap(java_text_);
    keys.swap(java_keys_);
    open_files.swap(java_open_files_);
    ball_events.swap(java_ball_events_);
    modifier_events.swap(java_modifier_events_);
  }
  for (const JavaModifierEvent &ev : modifier_events) {
    /* Modifier wheel latch (0=ctrl, 1=alt, 2=shift): mirror into meta_state_
     * and latched_meta_ so motion events do not clear it, and emit the key
     * event Blender matches bindings against. */
    const int32_t bit = ev.modifier == 0 ? AMETA_CTRL_ON :
                        ev.modifier == 1 ? AMETA_ALT_ON : AMETA_SHIFT_ON;
    const GHOST_TKey key = ev.modifier == 0 ? GHOST_kKeyLeftControl :
                           ev.modifier == 1 ? GHOST_kKeyLeftAlt : GHOST_kKeyLeftShift;
    if (ev.down) {
      latched_meta_ |= bit;
      meta_state_ |= bit;
    }
    else {
      latched_meta_ &= ~bit;
      meta_state_ &= ~bit;
    }
    if (window_) {
      pushEvent(std::make_unique<GHOST_EventKey>(
          getMilliSeconds(), ev.down ? GHOST_kEventKeyDown : GHOST_kEventKeyUp, window_, key, false));
    }
  }
  for (const JavaBallEvent &ev : ball_events) {
    if (!window_) {
      break;
    }
    if (ev.kind == 1) { /* Arm hold-to-drag; button fires only on pad drag. */
      drag_armed_button_ = ev.button;
      continue;
    }
    if (ev.kind == 2) { /* Disarm; release a held drag button. */
      if (drag_button_down_) {
        drag_button_down_ = false;
        const GHOST_TButton mask = drag_armed_button_ == 2 ? GHOST_kButtonMaskMiddle :
                                                             GHOST_kButtonMaskLeft;
        buttons_.set(mask, false);
        pushEvent(std::make_unique<GHOST_EventButton>(
            getMilliSeconds(), GHOST_kEventButtonUp, window_, mask, GHOST_TABLET_DATA_NONE));
      }
      drag_armed_button_ = -1;
      continue;
    }
    /* Click where the touchpad left the cursor. */
    pushEvent(std::make_unique<GHOST_EventCursor>(getMilliSeconds(),
                                                  GHOST_kEventCursorMove,
                                                  window_,
                                                  cursor_x_,
                                                  cursor_y_,
                                                  GHOST_TABLET_DATA_NONE));
    const GHOST_TButton mask = ev.button == 1 ? GHOST_kButtonMaskRight : GHOST_kButtonMaskLeft;
    buttons_.set(mask, true);
    pushEvent(std::make_unique<GHOST_EventButton>(
        getMilliSeconds(), GHOST_kEventButtonDown, window_, mask, GHOST_TABLET_DATA_NONE));
    buttons_.set(mask, false);
    pushEvent(std::make_unique<GHOST_EventButton>(
        getMilliSeconds(), GHOST_kEventButtonUp, window_, mask, GHOST_TABLET_DATA_NONE));
  }
  for (const std::string &path : open_files) {
    /* wm_window.cc drops events without a window; before the surface exists there is
     * nothing to attach this to. */
    if (!window_) {
      break;
    }
    /* #GHOST_EventString frees its data, so `strdup` is the matching allocator. */
    pushEvent(std::make_unique<GHOST_EventString>(
        getMilliSeconds(),
        GHOST_kEventOpenMainFile,
        window_,
        static_cast<GHOST_TEventDataPtr>(strdup(path.c_str()))));
  }
  for (const std::string &string : text) {
    dispatchTextInput(string.c_str());
  }
  for (const JavaKeyEvent &key : keys) {
    dispatchJavaKeyEvent(key.keycode, key.action, key.meta_state);
  }
}

void GHOST_SystemAndroid::dispatchTextInput(const char *utf8_string)
{
  if (!window_ || !utf8_string) {
    return;
  }
  for (const char *p = utf8_string; *p;) {
    const int len = utf8_char_len((unsigned char)*p);
    char buf[6] = {0};
    for (int i = 0; i < len && p[i]; i++) {
      buf[i] = p[i];
    }
    /* utf8_buf drives insertion; key only needs a valid keyboard type. */
    const unsigned char c = (unsigned char)buf[0];
    GHOST_TKey key = GHOST_kKeyA;
    if (c == '\n' || c == '\r') {
      key = GHOST_kKeyEnter;
    }
    else if (c >= 'a' && c <= 'z') {
      key = GHOST_TKey(GHOST_kKeyA + (c - 'a'));
    }
    else if (c >= 'A' && c <= 'Z') {
      key = GHOST_TKey(GHOST_kKeyA + (c - 'A'));
    }
    else if (c >= '0' && c <= '9') {
      key = GHOST_TKey(GHOST_kKey0 + (c - '0'));
    }
    pushEvent(std::make_unique<GHOST_EventKey>(
        getMilliSeconds(), GHOST_kEventKeyDown, window_, key, false, buf));
    pushEvent(std::make_unique<GHOST_EventKey>(
        getMilliSeconds(), GHOST_kEventKeyUp, window_, key, false));
    p += len;
  }
}

void GHOST_SystemAndroid::dispatchJavaKeyEvent(int32_t keycode, int32_t action, int32_t meta_state)
{
  if (!window_) {
    return;
  }
  meta_state_ = meta_state | latched_meta_;
  const GHOST_TKey key = convertAndroidKey(keycode);
  if (key == GHOST_kKeyUnknown) {
    return;
  }
  const bool down = action == AKEY_EVENT_ACTION_DOWN;
  pushEvent(std::make_unique<GHOST_EventKey>(
      getMilliSeconds(), down ? GHOST_kEventKeyDown : GHOST_kEventKeyUp, window_, key, false));
}

GHOST_TSuccess GHOST_SystemAndroid::getModifierKeys(GHOST_ModifierKeys &keys) const
{
  const bool shift = (meta_state_ & AMETA_SHIFT_ON) != 0;
  const bool ctrl = (meta_state_ & AMETA_CTRL_ON) != 0;
  const bool alt = (meta_state_ & AMETA_ALT_ON) != 0;
  const bool os = (meta_state_ & AMETA_META_ON) != 0;
  keys.set(GHOST_kModifierKeyLeftShift, shift);
  keys.set(GHOST_kModifierKeyRightShift, shift);
  keys.set(GHOST_kModifierKeyLeftControl, ctrl);
  keys.set(GHOST_kModifierKeyRightControl, ctrl);
  keys.set(GHOST_kModifierKeyLeftAlt, alt);
  keys.set(GHOST_kModifierKeyRightAlt, alt);
  keys.set(GHOST_kModifierKeyLeftOS, os);
  keys.set(GHOST_kModifierKeyRightOS, os);
  return GHOST_kSuccess;
}

GHOST_TSuccess GHOST_SystemAndroid::getButtons(GHOST_Buttons &buttons) const
{
  buttons = buttons_;
  return GHOST_kSuccess;
}

GHOST_TCapabilityFlag GHOST_SystemAndroid::getCapabilities() const
{
  return GHOST_TCapabilityFlag(GHOST_CAPABILITY_FLAG_ALL &
                               ~(GHOST_kCapabilityCursorWarp | GHOST_kCapabilityWindowPosition |
                                 GHOST_kCapabilityCursorRGBA | GHOST_kCapabilityClipboardImage));
}

/* Attach the glue thread to the JVM once and return its env. */
static JNIEnv *android_jni_env(android_app *app)
{
  if (!app || !app->activity || !app->activity->vm) {
    return nullptr;
  }
  JavaVM *vm = app->activity->vm;
  JNIEnv *env = nullptr;
  if (vm->GetEnv((void **)&env, JNI_VERSION_1_6) == JNI_OK) {
    return env;
  }
  return vm->AttachCurrentThread(&env, nullptr) == JNI_OK ? env : nullptr;
}

/* Fetch the ClipboardManager for the activity, or null. */
static jobject android_clipboard_manager(JNIEnv *env, jobject activity)
{
  jclass activity_class = env->GetObjectClass(activity);
  jmethodID get_service = env->GetMethodID(
      activity_class, "getSystemService", "(Ljava/lang/String;)Ljava/lang/Object;");
  jstring name = env->NewStringUTF("clipboard");
  jobject manager = env->CallObjectMethod(activity, get_service, name);
  env->DeleteLocalRef(name);
  return manager;
}

char *GHOST_SystemAndroid::getClipboard(bool /*selection*/) const
{
  JNIEnv *env = android_jni_env(app_);
  if (!env) {
    return nullptr;
  }
  jobject activity = app_->activity->clazz;
  jobject manager = android_clipboard_manager(env, activity);
  if (!manager) {
    return nullptr;
  }
  jclass manager_class = env->GetObjectClass(manager);
  jmethodID get_clip = env->GetMethodID(
      manager_class, "getPrimaryClip", "()Landroid/content/ClipData;");
  jobject clip = env->CallObjectMethod(manager, get_clip);
  if (!clip) {
    return nullptr;
  }
  jclass clip_class = env->GetObjectClass(clip);
  jmethodID get_item = env->GetMethodID(
      clip_class, "getItemAt", "(I)Landroid/content/ClipData$Item;");
  jobject item = env->CallObjectMethod(clip, get_item, 0);
  if (!item) {
    return nullptr;
  }
  jclass item_class = env->GetObjectClass(item);
  jmethodID coerce = env->GetMethodID(
      item_class, "coerceToText", "(Landroid/content/Context;)Ljava/lang/CharSequence;");
  jobject text = env->CallObjectMethod(item, coerce, activity);
  if (!text) {
    return nullptr;
  }
  jmethodID to_string = env->GetMethodID(
      env->GetObjectClass(text), "toString", "()Ljava/lang/String;");
  jstring str = (jstring)env->CallObjectMethod(text, to_string);
  const char *utf = env->GetStringUTFChars(str, nullptr);
  char *result = strdup(utf);
  env->ReleaseStringUTFChars(str, utf);
  return result;
}

void GHOST_SystemAndroid::putClipboard(const char *buffer, bool /*selection*/) const
{
  JNIEnv *env = android_jni_env(app_);
  if (!env || !buffer) {
    return;
  }
  jobject manager = android_clipboard_manager(env, app_->activity->clazz);
  if (!manager) {
    return;
  }
  jclass clip_data_class = env->FindClass("android/content/ClipData");
  jmethodID new_plain = env->GetStaticMethodID(
      clip_data_class,
      "newPlainText",
      "(Ljava/lang/CharSequence;Ljava/lang/CharSequence;)Landroid/content/ClipData;");
  jstring label = env->NewStringUTF("blender");
  jstring text = env->NewStringUTF(buffer);
  jobject clip = env->CallStaticObjectMethod(clip_data_class, new_plain, label, text);
  jmethodID set_clip = env->GetMethodID(
      env->GetObjectClass(manager), "setPrimaryClip", "(Landroid/content/ClipData;)V");
  env->CallVoidMethod(manager, set_clip, clip);
  env->DeleteLocalRef(label);
  env->DeleteLocalRef(text);
}

GHOST_TSuccess GHOST_SystemAndroid::getCursorPosition(int32_t &x, int32_t &y) const
{
  x = cursor_x_;
  y = cursor_y_;
  return GHOST_kSuccess;
}

GHOST_TSuccess GHOST_SystemAndroid::setCursorPosition(int32_t /*x*/, int32_t /*y*/)
{
  /* Touch input has no warpable cursor. */
  return GHOST_kFailure;
}

uint16_t GHOST_SystemAndroid::getDPIHint()
{
  /* Blender's desktop workspace needs substantially more logical room than a mobile UI. Do not
   * pass Android's 450-DPI phone density through directly; use the Android Blender profile. */
  const uint32_t divisor = GHOST_android_render_scale_divisor();
  return uint16_t(std::max(96u, GHOST_android_ui_dpi() / divisor));
}

/* Call a no-arg void method on the BlenderActivity instance. */
static GHOST_TSuccess android_call_activity_void(android_app *app, const char *method)
{
  if (!app || !app->activity || !app->activity->clazz) {
    return GHOST_kFailure;
  }
  JNIEnv *env = android_jni_env(app);
  if (!env) {
    return GHOST_kFailure;
  }
  jobject activity = app->activity->clazz;
  jmethodID mid = env->GetMethodID(env->GetObjectClass(activity), method, "()V");
  if (!mid) {
    env->ExceptionClear();
    return GHOST_kFailure;
  }
  env->CallVoidMethod(activity, mid);
  return GHOST_kSuccess;
}

static bool android_call_activity_bool_string(android_app *app,
                                              const char *method,
                                              const char *argument)
{
  if (!app || !app->activity || !app->activity->clazz || !argument) {
    return false;
  }
  JNIEnv *env = android_jni_env(app);
  if (!env) {
    return false;
  }
  jobject activity = app->activity->clazz;
  jmethodID mid = env->GetMethodID(env->GetObjectClass(activity), method, "(Ljava/lang/String;)Z");
  if (!mid) {
    env->ExceptionClear();
    return false;
  }
  jstring arg = env->NewStringUTF(argument);
  if (!arg) {
    env->ExceptionClear();
    return false;
  }
  const bool result = env->CallBooleanMethod(activity, mid, arg) == JNI_TRUE;
  env->DeleteLocalRef(arg);
  return result;
}

/* Hand a URL to the device's browser. Declared where it is used rather than in a
 * header, since the window manager cannot include GHOST's private headers. */
extern "C" bool GHOST_android_open_url(const char *url)
{
  return android_call_activity_bool_string(g_android_app, "openUrl", url);
}

GHOST_TSuccess GHOST_SystemAndroid::popupOnScreenKeyboard(GHOST_IWindow * /*window*/)
{
  return android_call_activity_void(app_, "showKeyboard");
}

GHOST_TSuccess GHOST_SystemAndroid::hideOnScreenKeyboard(GHOST_IWindow * /*window*/)
{
  return android_call_activity_void(app_, "hideKeyboard");
}

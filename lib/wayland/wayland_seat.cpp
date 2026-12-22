#include "wayland/wayland_seat.h"

#include "core/input/shortcut_keysym.h"
#include "core/log.h"
#include "cursor-shape-v1-client-protocol.h"
#include "tablet-unstable-v2-client-protocol.h"

#include <algorithm>
#include <clocale>
#include <cstring>
#include <linux/input-event-codes.h>
#include <sys/mman.h>
#include <unistd.h>
#include <xkbcommon/xkbcommon-compose.h>
#include <xkbcommon/xkbcommon-names.h>
#include <xkbcommon/xkbcommon.h>

namespace {

  const wl_keyboard_listener kKeyboardListener = {
      .keymap = &WaylandSeat::handleKeyboardKeymap,
      .enter = &WaylandSeat::handleKeyboardEnter,
      .leave = &WaylandSeat::handleKeyboardLeave,
      .key = &WaylandSeat::handleKeyboardKey,
      .modifiers = &WaylandSeat::handleKeyboardModifiers,
      .repeat_info = &WaylandSeat::handleKeyboardRepeatInfo,
  };

  const wl_seat_listener kSeatListener = {
      .capabilities = &WaylandSeat::handleSeatCapabilities,
      .name = &WaylandSeat::handleSeatName,
  };

  const wl_pointer_listener kPointerListener = {
      .enter = &WaylandSeat::handlePointerEnter,
      .leave = &WaylandSeat::handlePointerLeave,
      .motion = &WaylandSeat::handlePointerMotion,
      .button = &WaylandSeat::handlePointerButton,
      .axis = &WaylandSeat::handlePointerAxis,
      .frame = &WaylandSeat::handlePointerFrame,
      .axis_source = &WaylandSeat::handlePointerAxisSource,
      .axis_stop = &WaylandSeat::handlePointerAxisStop,
      .axis_discrete = &WaylandSeat::handlePointerAxisDiscrete,
      .axis_value120 = &WaylandSeat::handlePointerAxisValue120,
      .axis_relative_direction = [](void*, wl_pointer*, std::uint32_t, std::uint32_t) {},
  };

  const wl_touch_listener kTouchListener = {
      .down = &WaylandSeat::handleTouchDown,
      .up = &WaylandSeat::handleTouchUp,
      .motion = &WaylandSeat::handleTouchMotion,
      .frame = &WaylandSeat::handleTouchFrame,
      .cancel = &WaylandSeat::handleTouchCancel,
      .shape = [](void*, wl_touch*, std::int32_t, std::int32_t, std::int32_t) {},
      .orientation = [](void*, wl_touch*, std::int32_t, std::int32_t) {},
  };

  const zwp_tablet_seat_v2_listener kTabletSeatListener = {
      .tablet_added = &WaylandSeat::handleTabletAdded,
      .tool_added = &WaylandSeat::handleTabletToolAdded,
      .pad_added = &WaylandSeat::handleTabletPadAdded,
  };

  const zwp_tablet_v2_listener kTabletListener = {
      .name = [](void*, zwp_tablet_v2*, const char*) {},
      .id = [](void*, zwp_tablet_v2*, std::uint32_t, std::uint32_t) {},
      .path = [](void*, zwp_tablet_v2*, const char*) {},
      .done = [](void*, zwp_tablet_v2*) {},
      .removed = &WaylandSeat::handleTabletRemoved,
  };

  const zwp_tablet_tool_v2_listener kTabletToolListener = {
      .type = [](void*, zwp_tablet_tool_v2*, std::uint32_t) {},
      .hardware_serial = [](void*, zwp_tablet_tool_v2*, std::uint32_t, std::uint32_t) {},
      .hardware_id_wacom = [](void*, zwp_tablet_tool_v2*, std::uint32_t, std::uint32_t) {},
      .capability = [](void*, zwp_tablet_tool_v2*, std::uint32_t) {},
      .done = [](void*, zwp_tablet_tool_v2*) {},
      .removed = &WaylandSeat::handleTabletToolRemoved,
      .proximity_in = &WaylandSeat::handleTabletToolProximityIn,
      .proximity_out = &WaylandSeat::handleTabletToolProximityOut,
      .down = &WaylandSeat::handleTabletToolDown,
      .up = &WaylandSeat::handleTabletToolUp,
      .motion = &WaylandSeat::handleTabletToolMotion,
      .pressure = [](void*, zwp_tablet_tool_v2*, std::uint32_t) {},
      .distance = [](void*, zwp_tablet_tool_v2*, std::uint32_t) {},
      .tilt = [](void*, zwp_tablet_tool_v2*, wl_fixed_t, wl_fixed_t) {},
      .rotation = [](void*, zwp_tablet_tool_v2*, wl_fixed_t) {},
      .slider = [](void*, zwp_tablet_tool_v2*, std::int32_t) {},
      .wheel = [](void*, zwp_tablet_tool_v2*, wl_fixed_t, std::int32_t) {},
      .button = [](void*, zwp_tablet_tool_v2*, std::uint32_t, std::uint32_t, std::uint32_t) {},
      .frame = &WaylandSeat::handleTabletToolFrame,
  };

  constexpr Logger kLog("seat");

  constexpr float kAxisValue120PerStep = 120.0F;
  // libinput reports one wheel detent as 15 degrees of rotation.
  constexpr float kLegacyWheelAxisUnitsPerStep = 15.0F;
  // Frames normally arrive with their events. The main loop drains Wayland
  // before ticking timers, so a ready frame still wins when the deadline wakes it.
  constexpr auto kTabletFinalFrameTimeout = std::chrono::milliseconds(100);

} // namespace

void WaylandSeat::bind(wl_seat* seat) {
  if (m_seat == seat) {
    return;
  }
  if (m_seat != nullptr) {
    cleanup();
  }
  m_seat = seat;
  if (seat != nullptr) {
    m_lastUserActivitySteady = SteadyClock::now();
    wl_seat_add_listener(seat, &kSeatListener, this);
    bindTabletSeat();
  }
}

void WaylandSeat::bumpUserActivity() noexcept { m_lastUserActivitySteady = SteadyClock::now(); }

double WaylandSeat::userIdleSeconds() const noexcept {
  const auto now = SteadyClock::now();
  const auto dur = std::chrono::duration<double>(now - m_lastUserActivitySteady);
  return std::max(0.0, dur.count());
}

void WaylandSeat::setCursorShapeManager(wp_cursor_shape_manager_v1* manager) { m_cursorShapeManager = manager; }

void WaylandSeat::setTabletManager(zwp_tablet_manager_v2* manager) {
  if (manager != m_tabletManager) {
    releaseTabletSeat();
    m_tabletManager = manager;
    bindTabletSeat();
  }
}

void WaylandSeat::bindTabletSeat() {
  if (m_tabletManager == nullptr || m_seat == nullptr || m_tabletSeat != nullptr) {
    return;
  }

  m_tabletSeat = zwp_tablet_manager_v2_get_tablet_seat(m_tabletManager, m_seat);
  zwp_tablet_seat_v2_add_listener(m_tabletSeat, &kTabletSeatListener, this);
  kLog.info("tablet-v2: bound");
}

void WaylandSeat::clearPointingSource(PointerSource source, wl_surface* surface) {
  if (m_currentPointingEvent.source == source && (surface == nullptr || m_currentPointingEvent.surface == surface)) {
    m_currentPointingEvent = {};
  }
  if (!m_lastSerialIsKeyboard
      && m_lastSerialSource == source
      && (surface == nullptr || m_lastSerialSurface == surface)) {
    m_lastSerial = 0;
    m_lastSerialSurface = nullptr;
  }
}

void WaylandSeat::dispatchPointerEvent(const PointerEvent& event) {
  if (event.type == PointerEvent::Type::Cancel) {
    clearPointingSource(event.source, event.surface);
  } else if (event.type == PointerEvent::Type::Leave) {
    if (m_currentPointingEvent.source == event.source && m_currentPointingEvent.surface == event.surface) {
      m_currentPointingEvent = {};
    }
    // A normal departure can follow a valid release in the same batch.
    // Keep its serial available for activation after the callback unwinds.
  } else {
    bumpUserActivity();
    m_currentPointingEvent = event;
    m_lastInputSource = event.source.isMouse() ? InputSource::Pointer
        : event.source.isTouch()               ? InputSource::Touch
                                               : InputSource::Tablet;
    if (event.serial != 0) {
      m_lastSerial = event.serial;
      m_lastSerialSource = event.source;
      m_lastSerialIsKeyboard = false;
      m_lastSerialSurface = event.surface;
    }
  }
  if (m_pointerEventCallback) {
    m_pointerEventCallback(event);
  }
}

PointerEvent WaylandSeat::currentPointingEvent() const noexcept {
  if (m_currentPointingEvent.surface != nullptr) {
    return m_currentPointingEvent;
  }
  if (m_dispatchedPointerSurface == nullptr || m_dispatchedPointerSurface != m_lastPointerSurface) {
    return {};
  }
  return PointerEvent{
      .type = PointerEvent::Type::Motion,
      .surface = m_dispatchedPointerSurface,
      .sx = m_lastPointerX,
      .sy = m_lastPointerY,
  };
}

bool WaylandSeat::canUsePointingRelease(const PointerEvent& release) const noexcept {
  if (release.type != PointerEvent::Type::Button
      || release.pressed
      || release.surface == nullptr
      || release.serial == 0
      || m_lastSerialIsKeyboard
      || release.serial != m_lastSerial
      || release.surface != m_lastSerialSurface
      || release.source != m_lastSerialSource) {
    return false;
  }
  const auto& current = m_currentPointingEvent;
  // A completed touch or tablet contact can leave before a menu reply arrives.
  // Cancellation and surface/tool retirement revoke its serial in place.
  return (current.surface == release.surface && current.source == release.source)
      || (!release.source.isMouse() && current.surface == nullptr);
}

wl_surface* WaylandSeat::activationInputSurface() const noexcept {
  if (m_lastSerialIsKeyboard) {
    return m_lastSerialSurface == m_lastKeyboardSurface ? m_lastKeyboardSurface : nullptr;
  }
  const auto pointing = currentPointingEvent();
  return pointing.surface == m_lastSerialSurface && pointing.source == m_lastSerialSource ? pointing.surface : nullptr;
}

void WaylandSeat::setPointerEventCallback(PointerEventCallback callback) {
  m_pointerEventCallback = std::move(callback);
}

void WaylandSeat::setKeyboardEventCallback(KeyboardEventCallback callback) {
  m_keyboardEventCallback = std::move(callback);
}

void WaylandSeat::setKeyboardFocusCallback(KeyboardFocusCallback callback) {
  m_keyboardFocusCallback = std::move(callback);
}

void WaylandSeat::setKeyboardModifiersCallback(KeyboardModifiersCallback callback) {
  m_keyboardModifiersCallback = std::move(callback);
}

void WaylandSeat::setLockKeysChangeCallback(LockKeysChangeCallback callback) {
  m_lockKeysChangeCallback = std::move(callback);
}

void WaylandSeat::setKeyboardLayoutChangeCallback(KeyboardLayoutChangeCallback callback) {
  m_keyboardLayoutChangeCallback = std::move(callback);
}

void WaylandSeat::notifyLayoutIfChanged() {
  std::string current = currentLayoutName();
  if (current == m_lastLayoutName) {
    return;
  }
  m_lastLayoutName = std::move(current);
  if (m_keyboardLayoutChangeCallback) {
    m_keyboardLayoutChangeCallback();
  }
}

void WaylandSeat::setCursorShape(std::uint32_t serial, std::uint32_t shape) {
  if (m_cursorShapeDevice == nullptr || serial == 0 || serial != m_pointerEnterSerial) {
    return;
  }
  // Repeated set_shape on the same enter serial makes Hyprland bounce pointer
  // enter/leave, which blinks settings hover/focus (#4005).
  if (serial == m_lastCursorShapeSerial && shape == m_lastCursorShape) {
    return;
  }
  m_lastCursorShapeSerial = serial;
  m_lastCursorShape = shape;
  wp_cursor_shape_device_v1_set_shape(m_cursorShapeDevice, serial, shape);
}

void WaylandSeat::clearMouseFocus() {
  m_lastPointerSurface = nullptr;
  m_hasPointerPosition = false;
  m_pointerEnterSerial = 0;
  m_lastCursorShape = 0;
  m_lastCursorShapeSerial = 0;
}

void WaylandSeat::cancelMouse() {
  auto* surface = std::exchange(m_dispatchedPointerSurface, nullptr);
  clearMouseFocus();
  m_pendingPointerEvents.clear();
  m_pendingAxisDetents.fill({});
  m_axisGestureSerial.fill(0);
  m_pendingAxisSource = 0;
  discardFrameEvents(nullptr, PointerSource{});
  if (surface != nullptr) {
    dispatchPointerEvent(PointerEvent{.type = PointerEvent::Type::Cancel, .surface = surface});
  } else {
    clearPointingSource({});
  }
}

void WaylandSeat::cancelTouch() {
  auto* surface = std::exchange(m_dispatchedTouchSurface, nullptr);
  m_activeTouchId = -1;
  m_touchSurface = nullptr;
  m_pendingTouchEvents.clear();
  constexpr PointerSource source{PointerSource::Kind::Touch};
  discardFrameEvents(nullptr, source);
  if (surface != nullptr) {
    dispatchPointerEvent(PointerEvent{.type = PointerEvent::Type::Cancel, .surface = surface, .source = source});
  } else {
    clearPointingSource(source);
  }
}

void WaylandSeat::forgetSurface(wl_surface* surface, bool cancelCapture) {
  if (surface == nullptr) {
    return;
  }
  if (m_lastPointerSurface == surface) {
    setCursorShape(m_pointerEnterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT);
    clearMouseFocus();
    m_pendingAxisDetents.fill({});
    m_axisGestureSerial.fill(0);
    m_pendingAxisSource = 0;
  }
  if (m_lastKeyboardSurface == surface) {
    m_lastKeyboardSurface = nullptr;
    m_repeatActive = false;
  }
  if (m_lastSerialSurface == surface) {
    m_lastSerialSurface = nullptr;
    m_lastSerial = 0;
  }
  if (m_currentPointingEvent.surface == surface) {
    m_currentPointingEvent = {};
  }
  std::erase_if(m_pendingPointerEvents, [surface](const PointerEvent& event) { return event.surface == surface; });
  std::erase_if(m_pendingTouchEvents, [surface](const PointerEvent& event) { return event.surface == surface; });
  discardFrameEvents(surface);
  if (m_touchSurface == surface) {
    m_touchSurface = nullptr;
    m_activeTouchId = -1;
  }
  if (m_dispatchedPointerSurface == surface) {
    m_dispatchedPointerSurface = nullptr;
    if (cancelCapture) {
      dispatchPointerEvent(PointerEvent{.type = PointerEvent::Type::Cancel, .surface = surface});
    }
  }
  if (m_dispatchedTouchSurface == surface) {
    m_dispatchedTouchSurface = nullptr;
    if (cancelCapture) {
      dispatchPointerEvent(
          PointerEvent{
              .type = PointerEvent::Type::Cancel,
              .surface = surface,
              .source = {PointerSource::Kind::Touch},
          }
      );
    }
  }

  std::vector<zwp_tablet_tool_v2*> tools;
  for (const auto& [tool, state] : m_tabletTools) {
    if (state.surface == surface) {
      tools.push_back(tool);
    }
  }
  for (auto* tool : tools) {
    if (auto it = m_tabletTools.find(tool); it != m_tabletTools.end() && it->second.surface == surface) {
      cancelTabletTool(tool, it->second, cancelCapture);
    }
  }
}

void WaylandSeat::releaseTabletSeat() {
  // Detach the old protocol objects before invoking application cancellation callbacks.
  auto tools = std::exchange(m_tabletTools, {});
  auto tablets = std::exchange(m_tablets, {});
  auto* tabletSeat = std::exchange(m_tabletSeat, nullptr);
  for (auto& [tool, state] : tools) {
    clearPointingSource({PointerSource::Kind::Tablet, tool});
    cancelTabletTool(tool, state);
    zwp_tablet_tool_v2_destroy(tool);
  }
  for (auto* tablet : tablets) {
    zwp_tablet_v2_destroy(tablet);
  }
  if (tabletSeat != nullptr) {
    zwp_tablet_seat_v2_destroy(tabletSeat);
  }
}

void WaylandSeat::releasePointer() {
  if (auto* device = std::exchange(m_cursorShapeDevice, nullptr); device != nullptr) {
    wp_cursor_shape_device_v1_destroy(device);
  }
  if (auto* pointer = std::exchange(m_pointer, nullptr); pointer != nullptr) {
    if (wl_pointer_get_version(pointer) >= WL_POINTER_RELEASE_SINCE_VERSION) {
      wl_pointer_release(pointer);
    } else {
      wl_pointer_destroy(pointer);
    }
  }
}

void WaylandSeat::releaseTouch() {
  if (auto* touch = std::exchange(m_touch, nullptr); touch != nullptr) {
    if (wl_touch_get_version(touch) >= WL_TOUCH_RELEASE_SINCE_VERSION) {
      wl_touch_release(touch);
    } else {
      wl_touch_destroy(touch);
    }
  }
}

void WaylandSeat::releaseKeyboard() {
  if (auto* keyboard = std::exchange(m_keyboard, nullptr); keyboard != nullptr) {
    if (wl_keyboard_get_version(keyboard) >= WL_KEYBOARD_RELEASE_SINCE_VERSION) {
      wl_keyboard_release(keyboard);
    } else {
      wl_keyboard_destroy(keyboard);
    }
  }
  m_repeatActive = false;
  m_repeatRate = 0;
  m_lastKeyboardSurface = nullptr;
  if (m_lastSerialIsKeyboard) {
    m_lastSerial = 0;
    m_lastSerialSurface = nullptr;
    m_lastSerialIsKeyboard = false;
  }
  if (m_composeState != nullptr) {
    xkb_compose_state_unref(m_composeState);
    m_composeState = nullptr;
  }
  if (m_composeTable != nullptr) {
    xkb_compose_table_unref(m_composeTable);
    m_composeTable = nullptr;
  }
  if (m_xkbState != nullptr) {
    xkb_state_unref(m_xkbState);
    m_xkbState = nullptr;
  }
  if (m_xkbKeymap != nullptr) {
    xkb_keymap_unref(m_xkbKeymap);
    m_xkbKeymap = nullptr;
  }
  m_xkbKeymapData.clear();
  if (m_xkbContext != nullptr) {
    xkb_context_unref(m_xkbContext);
    m_xkbContext = nullptr;
  }
}

void WaylandSeat::cleanup() {
  m_seat = nullptr;
  releasePointer();
  releaseTouch();
  releaseKeyboard();
  cancelMouse();
  cancelTouch();
  releaseTabletSeat();
  m_lastSerial = 0;
  m_lastSerialSurface = nullptr;
  m_currentPointingEvent = {};
  m_lastInputSource = InputSource::None;
}

void WaylandSeat::handleSeatCapabilities(void* data, wl_seat* seat, std::uint32_t caps) {
  auto* self = static_cast<WaylandSeat*>(data);

  if (self->m_seat != seat) {
    return;
  }
  const bool hasKeyboard = (caps & WL_SEAT_CAPABILITY_KEYBOARD) != 0;

  if (hasKeyboard && self->m_keyboard == nullptr) {
    if (self->m_xkbContext == nullptr) {
      self->m_xkbContext = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    }
    self->m_keyboard = wl_seat_get_keyboard(seat);
    wl_keyboard_add_listener(self->m_keyboard, &kKeyboardListener, self);
    kLog.info("keyboard: bound");
  } else if (!hasKeyboard && self->m_keyboard != nullptr) {
    auto* focus = self->m_lastKeyboardSurface;
    self->releaseKeyboard();
    kLog.info("keyboard: released");
    if (const auto callback = self->m_keyboardFocusCallback; focus != nullptr && callback) {
      callback(focus, false);
      if (self->m_seat != seat) {
        return;
      }
    }
  }

  const bool hasPointer = (caps & WL_SEAT_CAPABILITY_POINTER) != 0;

  if (hasPointer && self->m_pointer == nullptr) {
    self->m_pointer = wl_seat_get_pointer(seat);
    wl_pointer_add_listener(self->m_pointer, &kPointerListener, self);
    kLog.info("pointer: bound");

    if (self->m_cursorShapeManager != nullptr) {
      self->m_cursorShapeDevice = wp_cursor_shape_manager_v1_get_pointer(self->m_cursorShapeManager, self->m_pointer);
      kLog.info("pointer: cursor-shape-v1 available");
    }
  } else if (!hasPointer && self->m_pointer != nullptr) {
    self->releasePointer();
    self->cancelMouse();
    kLog.info("pointer: released");
    if (self->m_seat != seat) {
      return;
    }
  }

  const bool hasTouch = (caps & WL_SEAT_CAPABILITY_TOUCH) != 0;

  if (hasTouch && self->m_touch == nullptr) {
    self->m_touch = wl_seat_get_touch(seat);
    wl_touch_add_listener(self->m_touch, &kTouchListener, self);
    kLog.info("touch: bound");
  } else if (!hasTouch && self->m_touch != nullptr) {
    self->releaseTouch();
    self->cancelTouch();
    kLog.info("touch: released");
  }
}

void WaylandSeat::handleSeatName(void* /*data*/, wl_seat* /*seat*/, const char* /*name*/) {}

void WaylandSeat::handlePointerEnter(
    void* data, wl_pointer* /*pointer*/, std::uint32_t serial, wl_surface* surface, std::int32_t sx, std::int32_t sy
) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_lastPointerSurface = surface;
  self->m_pointerEnterSerial = serial;
  self->m_lastPointerX = wl_fixed_to_double(sx);
  self->m_lastPointerY = wl_fixed_to_double(sy);
  self->m_hasPointerPosition = true;
  self->m_pendingPointerEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Enter,
          .serial = serial,
          .surface = surface,
          .sx = self->m_lastPointerX,
          .sy = self->m_lastPointerY,
      }
  );
}

void WaylandSeat::handlePointerLeave(void* data, wl_pointer* /*pointer*/, std::uint32_t serial, wl_surface* surface) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_cursorShapeDevice != nullptr
      && self->m_pointerEnterSerial != 0
      && self->m_lastPointerSurface == surface) {
    wp_cursor_shape_device_v1_set_shape(
        self->m_cursorShapeDevice, self->m_pointerEnterSerial, WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_DEFAULT
    );
  }
  if (self->m_lastPointerSurface != surface) {
    return;
  }
  self->clearMouseFocus();
  self->m_pendingPointerEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Leave,
          .serial = serial,
          .surface = surface,
      }
  );
}

void WaylandSeat::handlePointerMotion(
    void* data, wl_pointer* /*pointer*/, std::uint32_t time, std::int32_t sx, std::int32_t sy
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_lastPointerSurface == nullptr) {
    return;
  }
  self->m_lastPointerX = wl_fixed_to_double(sx);
  self->m_lastPointerY = wl_fixed_to_double(sy);
  self->m_hasPointerPosition = true;
  self->m_pendingPointerEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Motion,
          .surface = self->m_lastPointerSurface,
          .sx = self->m_lastPointerX,
          .sy = self->m_lastPointerY,
          .time = time,
      }
  );
}

void WaylandSeat::handlePointerButton(
    void* data, wl_pointer* /*pointer*/, std::uint32_t serial, std::uint32_t time, std::uint32_t button,
    std::uint32_t state
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_lastPointerSurface == nullptr) {
    return;
  }
  self->m_pendingPointerEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Button,
          .serial = serial,
          .surface = self->m_lastPointerSurface,
          .sx = self->m_hasPointerPosition ? self->m_lastPointerX : 0.0,
          .sy = self->m_hasPointerPosition ? self->m_lastPointerY : 0.0,
          .time = time,
          .button = button,
          .pressed = (state == WL_POINTER_BUTTON_STATE_PRESSED),
      }
  );
}

void WaylandSeat::handlePointerAxis(
    void* data, wl_pointer* /*pointer*/, std::uint32_t time, std::uint32_t axis, std::int32_t value
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_lastPointerSurface == nullptr) {
    return;
  }
  PointerEvent event{
      .type = PointerEvent::Type::Axis,
      .surface = self->m_lastPointerSurface,
      .sx = self->m_hasPointerPosition ? self->m_lastPointerX : 0.0,
      .sy = self->m_hasPointerPosition ? self->m_lastPointerY : 0.0,
      .time = time,
      .axis = axis,
      .axisSource = self->m_pendingAxisSource,
      .axisValue = wl_fixed_to_double(value),
      .axisGestureSerial = axis < self->m_axisGestureSerial.size() ? self->m_axisGestureSerial[axis] : 0,
  };

  // axis_discrete/axis_value120 arrive before the axis event they describe, and
  // the protocol couples each of them to exactly one axis event of the same
  // axis within the frame. Claim whatever was stashed for this axis.
  if (axis < self->m_pendingAxisDetents.size()) {
    AxisDetent& detent = self->m_pendingAxisDetents[axis];
    if (detent.valid) {
      event.axisDiscrete = detent.discrete;
      event.axisValue120 = detent.value120;
      event.axisLines = detent.lines;
      detent = {};
    }
  }

  self->m_pendingPointerEvents.push_back(event);
}

void WaylandSeat::handlePointerAxisSource(void* data, wl_pointer* /*pointer*/, std::uint32_t axisSource) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_pendingAxisSource = axisSource;
}

void WaylandSeat::handlePointerAxisStop(
    void* data, wl_pointer* /*pointer*/, std::uint32_t /*time*/, std::uint32_t axis
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (axis < self->m_axisGestureSerial.size()) {
    ++self->m_axisGestureSerial[axis];
  }
}

void WaylandSeat::handlePointerAxisDiscrete(
    void* data, wl_pointer* /*pointer*/, std::uint32_t axis, std::int32_t discrete
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (axis >= self->m_pendingAxisDetents.size()) {
    return;
  }
  AxisDetent& detent = self->m_pendingAxisDetents[axis];
  detent.valid = true;
  detent.discrete = discrete;
  if (detent.lines == 0.0F) {
    detent.lines = static_cast<float>(discrete);
  }
}

void WaylandSeat::handlePointerAxisValue120(
    void* data, wl_pointer* /*pointer*/, std::uint32_t axis, std::int32_t value120
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (axis >= self->m_pendingAxisDetents.size()) {
    return;
  }
  AxisDetent& detent = self->m_pendingAxisDetents[axis];
  detent.valid = true;
  detent.value120 = value120;
  detent.lines = static_cast<float>(value120) / kAxisValue120PerStep;
}

WaylandSeat::PointingFrame::PointingFrame(
    PointingFrame*& activeFrame, std::vector<PointerEvent>& pending, PointerSource source
)
    : active(activeFrame), previous(activeFrame), events(std::exchange(pending, {})), source(source) {
  activeFrame = this;
}

WaylandSeat::PointingFrame::~PointingFrame() { active = previous; }

void WaylandSeat::discardFrameEvents(wl_surface* surface, std::optional<PointerSource> source) {
  for (auto* frame = m_activePointingFrame; frame != nullptr; frame = frame->previous) {
    if (source && *source != frame->source) {
      continue;
    }
    for (auto& event : frame->events) {
      if (surface == nullptr || event.surface == surface) {
        event.surface = nullptr;
      }
    }
  }
}

void WaylandSeat::handlePointerFrame(void* data, wl_pointer* pointer) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (pointer != self->m_pointer) {
    return;
  }
  PointingFrame frame(self->m_activePointingFrame, self->m_pendingPointerEvents, {});
  self->m_pendingAxisSource = 0;
  // Detents never carry across a frame; drop any the compositor left uncoupled.
  self->m_pendingAxisDetents.fill({});

  for (auto event : frame.events) {
    if (event.surface == nullptr) {
      continue;
    }
    if (event.type == PointerEvent::Type::Enter) {
      self->m_dispatchedPointerSurface = event.surface;
    } else if (self->m_dispatchedPointerSurface != event.surface) {
      continue;
    } else if (event.type == PointerEvent::Type::Leave) {
      self->m_dispatchedPointerSurface = nullptr;
    }
    if (event.type == PointerEvent::Type::Axis
        && event.axisLines == 0.0F
        && (event.axisSource == WL_POINTER_AXIS_SOURCE_WHEEL || event.axisSource == WL_POINTER_AXIS_SOURCE_WHEEL_TILT)
        && event.axisValue != 0.0) {
      // Some compositors send wheel-source axis events without discrete/value120.
      // Normalize those legacy wheel deltas into logical wheel steps centrally.
      event.axisLines = static_cast<float>(event.axisValue / kLegacyWheelAxisUnitsPerStep);
    }

    self->dispatchPointerEvent(event);
  }
}

void WaylandSeat::handleTouchDown(
    void* data, wl_touch* /*touch*/, std::uint32_t serial, std::uint32_t time, wl_surface* surface, std::int32_t id,
    std::int32_t x, std::int32_t y
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_activeTouchId != -1) {
    return;
  }
  self->m_activeTouchId = id;
  self->m_touchSurface = surface;
  self->m_touchX = wl_fixed_to_double(x);
  self->m_touchY = wl_fixed_to_double(y);
  self->m_pendingTouchEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Enter,
          .serial = serial,
          .surface = surface,
          .sx = self->m_touchX,
          .sy = self->m_touchY,
          .time = time,
          .source = {PointerSource::Kind::Touch},
      }
  );
  self->m_pendingTouchEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Button,
          .serial = serial,
          .surface = surface,
          .sx = self->m_touchX,
          .sy = self->m_touchY,
          .time = time,
          .button = BTN_LEFT,
          .pressed = true,
          .source = {PointerSource::Kind::Touch},
      }
  );
}

void WaylandSeat::handleTouchUp(
    void* data, wl_touch* /*touch*/, std::uint32_t serial, std::uint32_t time, std::int32_t id
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (id != self->m_activeTouchId || self->m_touchSurface == nullptr) {
    return;
  }
  auto* surface = self->m_touchSurface;
  self->m_pendingTouchEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Button,
          .serial = serial,
          .surface = surface,
          .sx = self->m_touchX,
          .sy = self->m_touchY,
          .time = time,
          .button = BTN_LEFT,
          .pressed = false,
          .source = {PointerSource::Kind::Touch},
      }
  );
  self->m_pendingTouchEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Leave,
          .serial = serial,
          .surface = surface,
          .source = {PointerSource::Kind::Touch},
      }
  );
  self->m_activeTouchId = -1;
  self->m_touchSurface = nullptr;
}

void WaylandSeat::handleTouchMotion(
    void* data, wl_touch* /*touch*/, std::uint32_t time, std::int32_t id, std::int32_t x, std::int32_t y
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (id != self->m_activeTouchId || self->m_touchSurface == nullptr) {
    return;
  }
  self->m_touchX = wl_fixed_to_double(x);
  self->m_touchY = wl_fixed_to_double(y);
  self->m_pendingTouchEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Motion,
          .surface = self->m_touchSurface,
          .sx = self->m_touchX,
          .sy = self->m_touchY,
          .time = time,
          .source = {PointerSource::Kind::Touch},
      }
  );
}

void WaylandSeat::handleTouchFrame(void* data, wl_touch* touch) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (touch != self->m_touch) {
    return;
  }
  PointingFrame frame(self->m_activePointingFrame, self->m_pendingTouchEvents, {PointerSource::Kind::Touch});

  for (const auto& event : frame.events) {
    if (event.surface == nullptr) {
      continue;
    }
    if (event.type == PointerEvent::Type::Enter) {
      self->m_dispatchedTouchSurface = event.surface;
    } else if (self->m_dispatchedTouchSurface != event.surface) {
      continue;
    } else if (event.type == PointerEvent::Type::Leave) {
      self->m_dispatchedTouchSurface = nullptr;
    }
    // Preserve a stable snapshot while callbacks can invalidate queued events.
    self->dispatchPointerEvent(PointerEvent{event});
  }
}

void WaylandSeat::handleTouchCancel(void* data, wl_touch* /*touch*/) { static_cast<WaylandSeat*>(data)->cancelTouch(); }

void WaylandSeat::handleTabletAdded(void* data, zwp_tablet_seat_v2* /*tabletSeat*/, zwp_tablet_v2* tablet) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_tablets.push_back(tablet);
  zwp_tablet_v2_add_listener(tablet, &kTabletListener, self);
  kLog.info("tablet-v2: tablet added");
}

void WaylandSeat::handleTabletRemoved(void* data, zwp_tablet_v2* tablet) {
  auto* self = static_cast<WaylandSeat*>(data);
  std::erase(self->m_tablets, tablet);
  std::vector<zwp_tablet_tool_v2*> tools;
  for (const auto& [tool, state] : self->m_tabletTools) {
    if (state.tablet == tablet) {
      tools.push_back(tool);
    }
  }
  for (auto* tool : tools) {
    if (auto it = self->m_tabletTools.find(tool); it != self->m_tabletTools.end() && it->second.tablet == tablet) {
      self->cancelTabletTool(tool, it->second);
    }
  }
  zwp_tablet_v2_destroy(tablet);
  kLog.info("tablet-v2: tablet removed");
}

void WaylandSeat::handleTabletToolAdded(void* data, zwp_tablet_seat_v2* /*tabletSeat*/, zwp_tablet_tool_v2* tool) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_tabletTools.try_emplace(tool);
  zwp_tablet_tool_v2_add_listener(tool, &kTabletToolListener, self);
  kLog.info("tablet-v2: tool added");
}

void WaylandSeat::handleTabletPadAdded(void* /*data*/, zwp_tablet_seat_v2* /*tabletSeat*/, zwp_tablet_pad_v2* pad) {
  // Noctalia currently has no tablet-pad UI behavior. Release the object
  // immediately rather than keeping an event source with no listeners.
  zwp_tablet_pad_v2_destroy(pad);
}

void WaylandSeat::cancelTabletTool(zwp_tablet_tool_v2* tool, TabletToolState& state, bool cancelCapture) {
  auto* surface = state.surface;
  state = {};
  if (cancelCapture) {
    dispatchTabletCancel(tool, surface);
  }
}

void WaylandSeat::dispatchTabletCancel(zwp_tablet_tool_v2* tool, wl_surface* surface) {
  if (surface != nullptr) {
    dispatchPointerEvent(
        PointerEvent{
            .type = PointerEvent::Type::Cancel,
            .surface = surface,
            .source = {PointerSource::Kind::Tablet, tool},
        }
    );
  }
}

void WaylandSeat::handleTabletToolRemoved(void* data, zwp_tablet_tool_v2* tool) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->clearPointingSource({PointerSource::Kind::Tablet, tool});
  auto removed = self->m_tabletTools.extract(tool);
  if (!removed.empty()) {
    self->cancelTabletTool(tool, removed.mapped());
  }
  zwp_tablet_tool_v2_destroy(tool);
  kLog.info("tablet-v2: tool removed");
}

void WaylandSeat::handleTabletToolProximityIn(
    void* data, zwp_tablet_tool_v2* tool, std::uint32_t serial, zwp_tablet_v2* tablet, wl_surface* surface
) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end()) {
    return;
  }
  if (it->second.surface != nullptr) {
    self->cancelTabletTool(tool, it->second);
    it = self->m_tabletTools.find(tool);
    if (it == self->m_tabletTools.end() || it->second.surface != nullptr) {
      return;
    }
  }
  self->clearPointingSource({PointerSource::Kind::Tablet, tool});
  auto& state = it->second;
  state.tablet = tablet;
  state.surface = surface;
  state.proximitySerial = serial;
}

void WaylandSeat::queueTabletDown(TabletToolState& state, zwp_tablet_tool_v2* tool) {
  if (!state.pendingDown || !state.hasPosition) {
    return;
  }
  state.pendingDown = false;
  if (std::exchange(state.needsPresenceEnter, false)) {
    state.pendingEvents.push_back(
        PointerEvent{
            .type = PointerEvent::Type::Enter,
            .surface = state.surface,
            .sx = state.x,
            .sy = state.y,
            .source = {PointerSource::Kind::Tablet, tool},
        }
    );
  }
  state.pendingEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Button,
          .serial = state.downSerial,
          .surface = state.surface,
          .sx = state.x,
          .sy = state.y,
          .button = BTN_LEFT,
          .pressed = true,
          .source = {PointerSource::Kind::Tablet, tool},
      }
  );
}

void WaylandSeat::handleTabletToolMotion(void* data, zwp_tablet_tool_v2* tool, std::int32_t x, std::int32_t y) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end() || it->second.surface == nullptr || it->second.leaving) {
    return;
  }
  auto& state = it->second;
  state.x = wl_fixed_to_double(x);
  state.y = wl_fixed_to_double(y);
  const bool firstPosition = !std::exchange(state.hasPosition, true);
  const bool restoringPresence = std::exchange(state.needsPresenceEnter, false);
  const bool entered = firstPosition || restoringPresence;
  state.pendingEvents.push_back(
      PointerEvent{
          .type = entered ? PointerEvent::Type::Enter : PointerEvent::Type::Motion,
          .serial = entered && !restoringPresence ? state.proximitySerial : 0,
          .surface = state.surface,
          .sx = state.x,
          .sy = state.y,
          .source = {PointerSource::Kind::Tablet, tool},
      }
  );
  self->queueTabletDown(state, tool);
}

void WaylandSeat::handleTabletToolDown(void* data, zwp_tablet_tool_v2* tool, std::uint32_t serial) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end() || it->second.surface == nullptr || it->second.leaving || it->second.tipDown) {
    return;
  }
  auto& state = it->second;
  state.tipDown = true;
  state.pendingDown = true;
  state.downSerial = serial;
  self->queueTabletDown(state, tool);
}

void WaylandSeat::handleTabletToolUp(void* data, zwp_tablet_tool_v2* tool) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end() || !it->second.tipDown) {
    return;
  }
  auto& state = it->second;
  state.tipDown = false;
  if (std::exchange(state.pendingDown, false) || !state.hasPosition) {
    return;
  }
  state.pendingEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Button,
          // tablet-v2 up has no serial. Keep the serial of this contact for release actions.
          .serial = state.downSerial,
          .surface = state.surface,
          .sx = state.x,
          .sy = state.y,
          .button = BTN_LEFT,
          .source = {PointerSource::Kind::Tablet, tool},
      }
  );
  self->awaitTabletFrame(state, tool);
}

void WaylandSeat::awaitTabletFrame(TabletToolState& state, zwp_tablet_tool_v2* tool) {
  // A normal release needs its frame. Discard an incomplete batch rather than activating the capture.
  state.finalFrameTimeout.start(kTabletFinalFrameTimeout, [this, tool] {
    if (auto it = m_tabletTools.find(tool); it != m_tabletTools.end()) {
      auto& state = it->second;
      if (state.leaving) {
        cancelTabletTool(tool, state);
        return;
      }
      // Drop the entire unfinished contact batch, including unframed motion.
      // The last framed position still belongs to this proximity session.
      state.pendingEvents.clear();
      state.tipDown = false;
      state.pendingDown = false;
      state.downSerial = 0;
      state.hasPosition = state.framedPosition.has_value();
      state.needsPresenceEnter = true;
      if (state.framedPosition) {
        state.x = state.framedPosition->first;
        state.y = state.framedPosition->second;
      }
      dispatchTabletCancel(tool, state.surface);
    }
  });
}

void WaylandSeat::handleTabletToolProximityOut(void* data, zwp_tablet_tool_v2* tool) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end() || it->second.surface == nullptr || it->second.leaving) {
    return;
  }
  auto& state = it->second;
  if (state.tipDown) {
    self->cancelTabletTool(tool, state);
    return;
  }

  // A real up and proximity-out may share a frame. If that frame never arrives,
  // discard its events and cancel the still-held application capture.
  state.leaving = true;
  state.pendingEvents.push_back(
      PointerEvent{
          .type = PointerEvent::Type::Leave,
          .surface = state.surface,
          .source = {PointerSource::Kind::Tablet, tool},
      }
  );
  self->awaitTabletFrame(state, tool);
}

void WaylandSeat::handleTabletToolFrame(void* data, zwp_tablet_tool_v2* tool, std::uint32_t time) {
  auto* self = static_cast<WaylandSeat*>(data);
  auto it = self->m_tabletTools.find(tool);
  if (it == self->m_tabletTools.end()) {
    return;
  }
  const auto serial = it->second.proximitySerial;
  it->second.finalFrameTimeout.stop();
  if (it->second.hasPosition) {
    it->second.framedPosition.emplace(it->second.x, it->second.y);
  }
  auto events = std::exchange(it->second.pendingEvents, {});
  for (auto& event : events) {
    // Event callbacks can destroy a surface or retire the tool while a frame is being delivered.
    it = self->m_tabletTools.find(tool);
    if (it == self->m_tabletTools.end()
        || it->second.surface != event.surface
        || it->second.proximitySerial != serial) {
      return;
    }
    if (event.type == PointerEvent::Type::Leave) {
      it->second = {};
    }
    event.time = time;
    self->dispatchPointerEvent(event);
  }
}

void WaylandSeat::handleKeyboardKeymap(
    void* data, wl_keyboard* /*keyboard*/, std::uint32_t format, int fd, std::uint32_t size
) {
  auto* self = static_cast<WaylandSeat*>(data);

  if (format != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) {
    close(fd);
    return;
  }

  void* buf = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  close(fd);
  if (buf == MAP_FAILED) {
    kLog.warn("keyboard: failed to mmap keymap");
    return;
  }

  if (size == self->m_xkbKeymapData.size() && std::memcmp(buf, self->m_xkbKeymapData.data(), size) == 0) {
    munmap(buf, size);
    return;
  }
  std::string keymapData(static_cast<const char*>(buf), size);

  auto* keymap = xkb_keymap_new_from_string(
      self->m_xkbContext, static_cast<const char*>(buf), XKB_KEYMAP_FORMAT_TEXT_V1, XKB_KEYMAP_COMPILE_NO_FLAGS
  );
  munmap(buf, size);

  if (keymap == nullptr) {
    kLog.warn("keyboard: failed to compile keymap");
    return;
  }

  auto* state = xkb_state_new(keymap);
  if (state == nullptr) {
    xkb_keymap_unref(keymap);
    kLog.warn("keyboard: failed to create xkb state");
    return;
  }

  if (self->m_xkbState != nullptr) {
    xkb_state_unref(self->m_xkbState);
  }
  if (self->m_xkbKeymap != nullptr) {
    xkb_keymap_unref(self->m_xkbKeymap);
  }
  self->m_xkbKeymap = keymap;
  self->m_xkbState = state;
  self->m_xkbKeymapData = std::move(keymapData);

  // (Re)create compose state for dead key / intl layout support
  if (self->m_composeState != nullptr) {
    xkb_compose_state_unref(self->m_composeState);
    self->m_composeState = nullptr;
  }
  if (self->m_composeTable != nullptr) {
    xkb_compose_table_unref(self->m_composeTable);
    self->m_composeTable = nullptr;
  }
  self->m_composeTable =
      xkb_compose_table_new_from_locale(self->m_xkbContext, setlocale(LC_CTYPE, nullptr), XKB_COMPOSE_COMPILE_NO_FLAGS);
  if (self->m_composeTable != nullptr) {
    self->m_composeState = xkb_compose_state_new(self->m_composeTable, XKB_COMPOSE_STATE_NO_FLAGS);
  }

  kLog.debug("keyboard: keymap loaded");
  self->notifyLayoutIfChanged();
}

void WaylandSeat::handleKeyboardEnter(
    void* data, wl_keyboard* /*keyboard*/, std::uint32_t serial, wl_surface* surface, wl_array* /*keys*/
) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_repeatActive = false;
  self->m_lastSerial = serial;
  self->m_lastSerialSurface = surface;
  self->m_lastSerialIsKeyboard = true;
  self->m_lastKeyboardSurface = surface;
  const auto callback = self->m_keyboardFocusCallback;
  if (callback) {
    callback(surface, true);
  }
}

void WaylandSeat::handleKeyboardLeave(
    void* data, wl_keyboard* /*keyboard*/, std::uint32_t /*serial*/, wl_surface* surface
) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_repeatActive = false;
  if (self->m_lastKeyboardSurface == surface) {
    self->m_lastKeyboardSurface = nullptr;
  }
  const auto callback = self->m_keyboardFocusCallback;
  if (callback) {
    callback(surface, false);
  }
}

void WaylandSeat::handleKeyboardKey(
    void* data, wl_keyboard* /*keyboard*/, std::uint32_t serial, std::uint32_t /*time*/, std::uint32_t key,
    std::uint32_t state
) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_lastSerial = serial;
  self->m_lastSerialSurface = self->m_lastKeyboardSurface;
  self->m_lastSerialIsKeyboard = true;
  self->m_lastInputSource = InputSource::Keyboard;
  if (self->m_xkbState == nullptr || !self->m_keyboardEventCallback) {
    return;
  }

  const std::uint32_t xkbKeycode = key + 8; // evdev → XKB
  auto sym = static_cast<std::uint32_t>(xkb_state_key_get_one_sym(self->m_xkbState, xkbKeycode));
  auto utf32 = static_cast<std::uint32_t>(xkb_state_key_get_utf32(self->m_xkbState, xkbKeycode));

  const std::uint32_t mods = self->keyboardModifiers();

  const bool pressed = (state == WL_KEYBOARD_KEY_STATE_PRESSED);

  // Feed through compose state for dead key / intl layout support
  if (pressed && self->m_composeState != nullptr) {
    xkb_compose_state_feed(self->m_composeState, static_cast<xkb_keysym_t>(sym));
    const auto status = xkb_compose_state_get_status(self->m_composeState);
    if (status == XKB_COMPOSE_COMPOSED) {
      sym = static_cast<std::uint32_t>(xkb_compose_state_get_one_sym(self->m_composeState));
      utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(static_cast<xkb_keysym_t>(sym)));
      xkb_compose_state_reset(self->m_composeState);
    } else if (status == XKB_COMPOSE_COMPOSING) {
      // Send dead key visual as preedit preview.
      // xkb_keysym_to_utf32 returns 0 for dead key syms, so get the keysym name,
      // strip the "dead_" prefix, and look up the base (spacing) keysym instead.
      utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(static_cast<xkb_keysym_t>(sym)));
      if (utf32 == 0) {
        char symName[64];
        if (xkb_keysym_get_name(static_cast<xkb_keysym_t>(sym), symName, sizeof(symName)) > 0) {
          constexpr const char kDeadPrefix[] = "dead_";
          if (std::strncmp(symName, kDeadPrefix, 5) == 0) {
            const xkb_keysym_t baseSym = xkb_keysym_from_name(symName + 5, XKB_KEYSYM_NO_FLAGS);
            if (baseSym != XKB_KEY_NoSymbol) {
              utf32 = static_cast<std::uint32_t>(xkb_keysym_to_utf32(baseSym));
            }
          }
        }
      }
      if (utf32 != 0) {
        self->bumpUserActivity();
        self->m_keyboardEventCallback(
            KeyboardEvent{
                .sym = sym,
                .utf32 = utf32,
                .key = key,
                .modifiers = mods,
                .pressed = true,
                .preedit = true,
            }
        );
      }
      return;
    } else if (status == XKB_COMPOSE_CANCELLED) {
      xkb_compose_state_reset(self->m_composeState);
    }
    // XKB_COMPOSE_NOTHING → pass through normally
  }

  // Prefer Latin letter for Ctrl/Alt/Super shortcuts (active layout may be non-Latin).
  if ((mods & (KeyMod::Ctrl | KeyMod::Alt | KeyMod::Super)) != 0) {
    if (const auto latin = input::latinShortcutKeysym(self->m_xkbKeymap, xkbKeycode); latin.has_value()) {
      sym = *latin;
    }
  }

  // Set up repeat state BEFORE dispatching, so the callback can authoritatively
  // cancel it via stopKeyRepeat() if the key press causes a state transition
  // (e.g. lockscreen unlock) that makes the held key irrelevant.
  const bool keyRepeats = self->m_xkbKeymap == nullptr || xkb_keymap_key_repeats(self->m_xkbKeymap, xkbKeycode) != 0;
  if (pressed && self->m_repeatRate > 0 && keyRepeats) {
    self->m_repeatKey =
        KeyboardEvent{.sym = sym, .utf32 = utf32, .key = key, .modifiers = mods, .pressed = true, .repeat = true};
    self->m_repeatActive = true;
    self->m_repeatInDelay = true;
    self->m_repeatNextFire = SteadyClock::now() + std::chrono::milliseconds(self->m_repeatDelayMs);
  } else if (!pressed && self->m_repeatKey.key == key) {
    self->m_repeatActive = false;
  }

  self->bumpUserActivity();
  self->m_keyboardEventCallback(
      KeyboardEvent{
          .sym = sym,
          .utf32 = utf32,
          .key = key,
          .modifiers = mods,
          .pressed = pressed,
      }
  );
}

void WaylandSeat::handleKeyboardModifiers(
    void* data, wl_keyboard* /*keyboard*/, std::uint32_t /*serial*/, std::uint32_t modsDepressed,
    std::uint32_t modsLatched, std::uint32_t modsLocked, std::uint32_t group
) {
  auto* self = static_cast<WaylandSeat*>(data);
  if (self->m_xkbState != nullptr) {
    xkb_state_update_mask(self->m_xkbState, modsDepressed, modsLatched, modsLocked, 0, 0, group);
    if (self->m_keyboardModifiersCallback) {
      self->m_keyboardModifiersCallback(self->keyboardModifiers());
    }
  }
  if (self->m_lockKeysChangeCallback) {
    const LockKeysState current = self->lockKeysState();
    if (current != self->m_lastLockKeysState) {
      self->m_lastLockKeysState = current;
      self->m_lockKeysChangeCallback();
    }
  }
  self->notifyLayoutIfChanged();
}

void WaylandSeat::handleKeyboardRepeatInfo(
    void* data, wl_keyboard* /*keyboard*/, std::int32_t rate, std::int32_t delay
) {
  auto* self = static_cast<WaylandSeat*>(data);
  self->m_repeatRate = rate;
  self->m_repeatDelayMs = delay;
}

int WaylandSeat::repeatPollTimeoutMs() const {
  if (!m_repeatActive || m_repeatRate <= 0) {
    return -1;
  }
  const auto now = SteadyClock::now();
  if (now >= m_repeatNextFire) {
    return 0;
  }
  const auto ms = std::chrono::ceil<std::chrono::milliseconds>(m_repeatNextFire - now).count();
  return static_cast<int>(std::min<long long>(ms, std::numeric_limits<int>::max()));
}

void WaylandSeat::stopKeyRepeat() { m_repeatActive = false; }

void WaylandSeat::repeatTick() {
  if (!m_repeatActive || m_repeatRate <= 0 || !m_keyboardEventCallback) {
    return;
  }
  const auto now = SteadyClock::now();
  if (now < m_repeatNextFire) {
    return;
  }
  bumpUserActivity();
  m_keyboardEventCallback(m_repeatKey);
  m_repeatInDelay = false;
  const auto intervalMs = std::chrono::milliseconds(1000 / m_repeatRate);
  m_repeatNextFire = now + intervalMs;
}

std::string WaylandSeat::currentLayoutName() const {
  if (m_xkbState == nullptr || m_xkbKeymap == nullptr) {
    return {};
  }

  const xkb_layout_index_t layout = xkb_state_serialize_layout(m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE);
  if (layout == XKB_LAYOUT_INVALID) {
    return {};
  }

  const xkb_layout_index_t layoutCount = xkb_keymap_num_layouts(m_xkbKeymap);
  if (layout >= layoutCount) {
    return {};
  }

  const char* name = xkb_keymap_layout_get_name(m_xkbKeymap, layout);
  if (name == nullptr) {
    return {};
  }

  return name;
}

std::vector<std::string> WaylandSeat::layoutNames() const {
  std::vector<std::string> layouts;
  if (m_xkbKeymap == nullptr) {
    return layouts;
  }

  const xkb_layout_index_t layoutCount = xkb_keymap_num_layouts(m_xkbKeymap);
  layouts.reserve(layoutCount);
  for (xkb_layout_index_t i = 0; i < layoutCount; ++i) {
    const char* name = xkb_keymap_layout_get_name(m_xkbKeymap, i);
    if (name != nullptr && name[0] != '\0') {
      layouts.emplace_back(name);
    }
  }

  return layouts;
}

std::uint32_t WaylandSeat::keyboardModifiers() const noexcept {
  if (m_xkbState == nullptr) {
    return 0;
  }
  std::uint32_t mods = 0;
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_SHIFT, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Shift;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Ctrl;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_ALT, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Alt;
  }
  if (xkb_state_mod_name_is_active(m_xkbState, XKB_MOD_NAME_LOGO, XKB_STATE_MODS_EFFECTIVE) > 0) {
    mods |= KeyMod::Super;
  }
  return mods;
}

WaylandSeat::LockKeysState WaylandSeat::lockKeysState() const {
  LockKeysState state{};
  if (m_xkbState == nullptr) {
    return state;
  }

  state.capsLock = xkb_state_led_name_is_active(m_xkbState, XKB_LED_NAME_CAPS) != 0;
  state.numLock = xkb_state_led_name_is_active(m_xkbState, XKB_LED_NAME_NUM) != 0;
  state.scrollLock = xkb_state_led_name_is_active(m_xkbState, XKB_LED_NAME_SCROLL) != 0;
  return state;
}

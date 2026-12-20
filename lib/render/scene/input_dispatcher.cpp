#include "render/scene/input_dispatcher.h"

#include "core/input/keybind_matcher.h"
#include "render/scene/input_area.h"
#include "render/scene/node.h"
#include "wayland/text_input_service.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace {
  constexpr float kTouchScrollSlop = 8.0F;
  // A scroll gesture keeps its target until the pointer moves or the wheel rests this long. Slow
  // notch-by-notch wheel scrolling leaves several hundred ms between notches, so a short gap would
  // let a slider that scrolled under a still pointer take over the page scroll.
  constexpr auto kAxisGestureGap = std::chrono::milliseconds(1000);

  bool nodeVisibleInScene(const Node* node) {
    for (const Node* current = node; current != nullptr; current = current->parent()) {
      if (!current->visible()) {
        return false;
      }
    }
    return true;
  }

  bool isTabFocusTarget(const InputArea* area) {
    return area != nullptr && area->enabled() && area->focusable() && area->tabStop() && nodeVisibleInScene(area);
  }

  void collectTabFocusTargets(Node* node, std::vector<InputArea*>& out) {
    if (node == nullptr || !node->visible() || node->excludeSubtreeFromTabOrder()) {
      return;
    }
    if (auto* area = dynamic_cast<InputArea*>(node); isTabFocusTarget(area)) {
      out.push_back(area);
    }
    for (const auto& child : node->children()) {
      collectTabFocusTargets(child.get(), out);
    }
  }

  bool nodeAttachedToRoot(const Node* node, const Node* root) {
    if (node == nullptr || root == nullptr) {
      return false;
    }
    for (const auto* current = node; current != nullptr; current = current->parent()) {
      if (current == root) {
        return true;
      }
    }
    return false;
  }

  InputArea* inputAreaAcceptingButton(InputArea* area, std::uint32_t button) {
    for (Node* node = area; node != nullptr; node = node->parent()) {
      auto* candidate = dynamic_cast<InputArea*>(node);
      if (candidate != nullptr && candidate->enabled() && candidate->acceptsButton(button)) {
        return candidate;
      }
    }
    return nullptr;
  }

} // namespace

InputDispatcher::~InputDispatcher() { m_lifetime.reset(); }

void InputDispatcher::setSceneRoot(Node* root) {
  if (root != m_sceneRoot) {
    cancelPointerCapture();
    if (m_hoveredArea != nullptr) {
      clearHover();
      updateCursor(m_lastSerial);
    }
  }
  if (root == nullptr && m_focusedArea != nullptr) {
    clearTextInputFocus(m_focusedArea);
    m_focusedArea->dispatchFocusLoss();
    m_focusedArea = nullptr;
  }

  m_sceneRoot = root;
  if (m_sceneRoot != nullptr) {
    syncPointerHover();
  }
}

void InputDispatcher::setHoverChangeCallback(HoverChangeCallback callback) {
  m_hoverChangeCallback = std::move(callback);
}

void InputDispatcher::setFocusChangeCallback(FocusChangeCallback callback) {
  m_focusChangeCallback = std::move(callback);
}

void InputDispatcher::setCursorShapeCallback(CursorShapeCallback callback) {
  m_cursorShapeCallback = std::move(callback);
}

void InputDispatcher::setTextInputContext(
    wl_surface* surface, TextInputService* service, bool keyboardFocusActivation, wl_surface* keyboardFocusParentSurface
) {
  if ((m_textInputSurface != surface || m_textInputService != service) && m_focusedArea != nullptr) {
    clearTextInputFocus(m_focusedArea);
  }
  m_textInputSurface = surface;
  m_textInputService = service;
  m_textInputKeyboardFocusActivation = keyboardFocusActivation;
  m_textInputKeyboardFocusParentSurface = keyboardFocusParentSurface;
  syncTextInputFocus();
}

void InputDispatcher::pointerEnter(float x, float y, std::uint32_t serial, PointerSource source) {
  if (source.isMouse()) {
    m_lastSerial = serial;
    m_axisGestureArea = nullptr;
  }
  pointerMotion(x, y, serial, source);
}

void InputDispatcher::clearHover() {
  if (auto* old = std::exchange(m_hoveredArea, nullptr)) {
    old->dispatchLeave();
    if (m_hoverChangeCallback) {
      m_hoverChangeCallback(old, nullptr);
    }
  }
}

void InputDispatcher::pointerLeave(PointerSource source) {
  const bool owned = pointerCaptured(source) || (source.isTouch() && m_touchGesture.pending);
  if (source.isMouse()) {
    m_hasPointerPosition = false;
    m_axisGestureArea = nullptr;
  }
  if (owned) {
    cancelPointerCapture();
  }
  if (m_hoverSource == source) {
    clearHover();
  }
  if (source.isMouse()) {
    updateCursor(m_lastSerial);
    m_lastSerial = 0;
  } else if (owned) {
    syncPointerHover();
  }
}

void InputDispatcher::pointerMotion(float x, float y, std::uint32_t serial, PointerSource source) {
  if (source.isMouse()) {
    if (m_lastSerial == 0) {
      m_lastSerial = serial;
    }
    // Replaying a stationary mouse position before an axis event keeps its scroll target.
    if (!m_hasPointerPosition || x != m_lastPointerX || y != m_lastPointerY) {
      m_axisGestureArea = nullptr;
    }
    m_lastPointerX = x;
    m_lastPointerY = y;
    m_hasPointerPosition = true;
  }
  pruneDetachedAreas();
  if (!acceptsPointer(source)) {
    return;
  }

  if (m_touchGesture.pending) {
    const float dx = x - m_touchGesture.pressX;
    const float dy = y - m_touchGesture.pressY;
    if (std::max(std::abs(dx), std::abs(dy)) < kTouchScrollSlop) {
      return;
    }

    InputArea* area = std::abs(dy) >= std::abs(dx) ? m_touchGesture.verticalArea : m_touchGesture.horizontalArea;
    auto gesture = std::exchange(m_touchGesture, {});
    const auto axis = std::abs(dy) >= std::abs(dx) ? InputArea::TouchScrollAxis::Vertical
                                                   : InputArea::TouchScrollAxis::Horizontal;
    if (area != nullptr && area->enabled() && nodeVisibleInScene(area) && area->touchScrollAxis() == axis
        && nodeAttachedToRoot(gesture.pressArea, area)) {
      m_capturedArea = area;
      m_captureSource = source;
      m_captureButton = gesture.button;
      trackArea(area);
      float localX = 0.0F;
      float localY = 0.0F;
      Node::mapFromScene(area, gesture.pressX, gesture.pressY, localX, localY);
      area->dispatchPress(
          localX, localY, gesture.button, true, gesture.pressX, gesture.pressY, gesture.serial, gesture.time
      );
    } else {
      dispatchPointerButton(
          gesture.pressX, gesture.pressY, gesture.button, true, gesture.serial, gesture.time, source, false,
          gesture.pressArea
      );
    }
  }

  if (pointerCaptured(source) || source.isMouse() || !m_hasPointerPosition) {
    if (!pointerCaptured()) {
      m_hoverSource = source;
    }
    updateHover(x, y, source.isMouse() ? m_lastSerial : 0);
  }
}

bool InputDispatcher::pointerButton(
    float x, float y, std::uint32_t button, bool pressed, std::uint32_t serial, std::uint32_t time, PointerSource source
) {
  return dispatchPointerButton(x, y, button, pressed, serial, time, source, source.isTouch());
}

bool InputDispatcher::dispatchPointerButton(
    float x, float y, std::uint32_t button, bool pressed, std::uint32_t serial, std::uint32_t time,
    PointerSource source, bool deferTouchScroll, InputArea* retainedTarget
) {
  // Deferred presses must never transfer to a new control, including during focus callbacks.
  const bool replay = retainedTarget != nullptr;
  std::shared_ptr<void> replayLifetime;
  if (replay) {
    replayLifetime = std::make_shared<int>(0);
    retainedTarget->observeDestruction(replayLifetime, [&retainedTarget](InputArea*) { retainedTarget = nullptr; });
  }
  const auto eligibleReplay = [&] {
    return !replay || (retainedTarget != nullptr && isAttachedToScene(retainedTarget)
                       && inputAreaAcceptingButton(findInputAreaAt(x, y), button) == retainedTarget);
  };
  pruneDetachedAreas();
  if (!eligibleReplay()) {
    return false;
  }
  if (m_cancelingPointerCapture || !acceptsPointer(source)) {
    return true;
  }
  if (m_touchGesture.pending) {
    if (pressed || button != m_touchGesture.button) {
      return true;
    }
    auto gesture = std::exchange(m_touchGesture, {});
    if (!dispatchPointerButton(
            gesture.pressX, gesture.pressY, button, true, gesture.serial, gesture.time, source, false,
            gesture.pressArea
        )) {
      return false;
    }
  }
  if ((pressed && pointerCaptured()) || (!pressed && (!pointerCaptured() || button != m_captureButton))) {
    return false;
  }

  if (source.isMouse()) {
    m_lastPointerX = x;
    m_lastPointerY = y;
    m_hasPointerPosition = true;
    if (pressed) {
      m_axisGestureArea = nullptr;
    }
  }

  InputArea* target = m_capturedArea;
  if (pressed) {
    target = inputAreaAcceptingButton(findInputAreaAt(x, y), button);
  }

  if (deferTouchScroll && pressed && target != nullptr) {
    InputArea* verticalArea = nullptr;
    InputArea* horizontalArea = nullptr;
    for (Node* node = target->parent(); node != nullptr; node = node->parent()) {
      auto* area = dynamic_cast<InputArea*>(node);
      if (area == nullptr || !area->enabled()) {
        continue;
      }
      if (verticalArea == nullptr && area->touchScrollAxis() == InputArea::TouchScrollAxis::Vertical) {
        verticalArea = area;
      } else if (horizontalArea == nullptr && area->touchScrollAxis() == InputArea::TouchScrollAxis::Horizontal) {
        horizontalArea = area;
      }
      if (verticalArea != nullptr && horizontalArea != nullptr) {
        break;
      }
    }
    if (verticalArea != nullptr || horizontalArea != nullptr) {
      m_touchGesture = TouchScrollGesture{
          .pending = true,
          .pressX = x,
          .pressY = y,
          .button = button,
          .serial = serial,
          .time = time,
          .pressArea = target,
          .verticalArea = verticalArea,
          .horizontalArea = horizontalArea,
      };
      trackArea(target);
      if (verticalArea != nullptr) {
        trackArea(verticalArea);
      }
      if (horizontalArea != nullptr) {
        trackArea(horizontalArea);
      }
      return true;
    }
  }

  if (target != nullptr) {
    if (pressed && m_capturedArea == nullptr) {
      if (target != m_focusedArea && m_focusedArea != nullptr && target->focusable()) {
        setFocus(nullptr);
        pruneDetachedAreas();
        target = inputAreaAcceptingButton(findInputAreaAt(x, y), button);
        if (target == nullptr || !eligibleReplay()) {
          return false;
        }
      }
      if (target->focusable()) {
        setFocus(target);
        if (!eligibleReplay()) {
          return false;
        }
      }
    }

    float localX = 0.0F;
    float localY = 0.0F;
    Node::mapFromScene(target, x, y, localX, localY);
    if (pressed) {
      m_capturedArea = target;
      m_captureSource = source;
      m_captureButton = button;
      trackArea(target);
    } else {
      m_capturedArea = nullptr;
    }
    target->dispatchPress(localX, localY, button, pressed, x, y, serial, time);
    if (m_capturedArea == nullptr) {
      if (m_hasPointerPosition) {
        syncPointerHover();
      } else if (!pressed) {
        pointerMotion(x, y, 0, source);
      }
    }
    if (!pressed
        && m_focusedArea == target
        && target->textInputClient() == nullptr
        && !target->retainsFocusOnPointerRelease()) {
      setFocus(nullptr);
    }
    return true;
  }

  if (pressed) {
    setFocus(nullptr);
  }
  return false;
}

void InputDispatcher::syncPointerHover() {
  if (!m_hasPointerPosition || m_capturedArea != nullptr || m_touchGesture.pending) {
    return;
  }
  m_hoverSource = {};
  updateHover(m_lastPointerX, m_lastPointerY, m_lastSerial);
}

bool InputDispatcher::pointerAxis(
    float x, float y, std::uint32_t axis, std::uint32_t axisSource, double value, std::int32_t discrete,
    std::int32_t value120, float lines, std::uint32_t axisGestureSerial
) {
  pruneDetachedAreas();
  if (!acceptsPointer({})) {
    return true;
  }
  const auto now = std::chrono::steady_clock::now();
  // A pause longer than the gesture gap ends the scroll gesture: the next axis event hit-tests
  // afresh.
  if (m_axisGestureArea != nullptr && now - m_lastAxisTime > kAxisGestureGap) {
    m_axisGestureArea = nullptr;
  }
  m_lastAxisTime = now;

  InputArea* target = m_axisGestureArea;
  if (target == nullptr) {
    target = m_capturedArea != nullptr ? m_capturedArea : findInputAreaAt(x, y);
  }
  if (target == nullptr) {
    return false;
  }
  const bool mayAnchor = m_axisGestureArea == nullptr && m_capturedArea == nullptr;

  bool consumedAny = false;
  for (Node* node = target; node != nullptr; node = node->parent()) {
    auto* area = dynamic_cast<InputArea*>(node);
    if (area == nullptr || !area->enabled()) {
      continue;
    }

    float localX = 0.0F;
    float localY = 0.0F;
    Node::mapFromScene(area, x, y, localX, localY);
    const bool consumed =
        area->dispatchAxis(localX, localY, axis, axisSource, value, discrete, value120, lines, axisGestureSerial);

    if (!consumed) {
      continue;
    }

    consumedAny = true;
    if (!area->propagateEvents()) {
      break;
    }
  }
  if (mayAnchor && consumedAny) {
    m_axisGestureArea = target;
    trackArea(target);
  }
  return consumedAny;
}

void InputDispatcher::cancelPointerCapture() {
  m_touchGesture = {};
  m_axisGestureArea = nullptr;
  cancelCapturedArea();
}

void InputDispatcher::cancelPointerCaptureUnder(const Node& subtree) {
  if (nodeAttachedToRoot(m_touchGesture.pressArea, &subtree)
      || nodeAttachedToRoot(m_touchGesture.verticalArea, &subtree)
      || nodeAttachedToRoot(m_touchGesture.horizontalArea, &subtree)) {
    m_touchGesture = {};
  }
  if (nodeAttachedToRoot(m_axisGestureArea, &subtree)) {
    m_axisGestureArea = nullptr;
  }
  if (nodeAttachedToRoot(m_capturedArea, &subtree)) {
    cancelCapturedArea();
  }
  if (nodeAttachedToRoot(m_hoveredArea, &subtree)) {
    clearHover();
    updateCursor(m_hasPointerPosition ? m_lastSerial : 0);
  }
}

void InputDispatcher::cancelCapturedArea() {
  if (m_capturedArea == nullptr || m_cancelingPointerCapture) {
    return;
  }
  m_cancelingPointerCapture = true;
  m_capturedArea->dispatchCancel();
  m_capturedArea = nullptr;
  m_cancelingPointerCapture = false;
  updateCursor(m_hasPointerPosition ? m_lastSerial : 0);
}

InputArea* InputDispatcher::firstTabFocusUnder(Node* subtree) const {
  if (subtree == nullptr) {
    return nullptr;
  }
  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(subtree, order);
  return order.empty() ? nullptr : order.front();
}

InputArea* InputDispatcher::lastTabFocusUnder(Node* subtree) const {
  if (subtree == nullptr) {
    return nullptr;
  }
  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(subtree, order);
  return order.empty() ? nullptr : order.back();
}

bool InputDispatcher::cycleTabFocusInSubtree(Node* subtree, bool reverse) {
  if (subtree == nullptr) {
    return false;
  }
  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(subtree, order);
  if (order.empty()) {
    return false;
  }

  auto it = std::ranges::find(order, m_focusedArea);
  if (it == order.end()) {
    setFocus(reverse ? order.back() : order.front());
    return true;
  }

  if (reverse) {
    if (it == order.begin()) {
      setFocus(order.back());
    } else {
      setFocus(*std::prev(it));
    }
  } else if (std::next(it) == order.end()) {
    setFocus(order.front());
  } else {
    setFocus(*std::next(it));
  }
  return true;
}

void InputDispatcher::keyEvent(
    std::uint32_t sym, std::uint32_t utf32, std::uint32_t modifiers, bool pressed, bool preedit
) {
  pruneDetachedAreas();
  if (pressed && !preedit) {
    if (KeybindMatcher::matches(KeybindAction::TabPrevious, sym, modifiers) && cycleTabFocus(true)) {
      return;
    }

    if (KeybindMatcher::matches(KeybindAction::TabNext, sym, modifiers) && cycleTabFocus(false)) {
      return;
    }
  }
  if (m_focusedArea != nullptr) {
    m_focusedArea->dispatchKey(sym, utf32, modifiers, pressed, preedit);
  }
}

bool InputDispatcher::cycleTabFocus(bool reverse) {
  if (m_sceneRoot == nullptr) {
    return false;
  }

  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(m_sceneRoot, order);
  if (order.empty()) {
    return false;
  }

  auto it = std::ranges::find(order, m_focusedArea);
  if (it == order.end()) {
    setFocus(reverse ? order.back() : order.front());
    return true;
  }

  if (reverse) {
    if (it == order.begin()) {
      setFocus(order.back());
    } else {
      setFocus(*std::prev(it));
    }
  } else if (std::next(it) == order.end()) {
    setFocus(order.front());
  } else {
    setFocus(*std::next(it));
  }
  return true;
}

void InputDispatcher::stashTabFocus() {
  TabFocusSnapshot snapshot = captureTabFocus();
  m_stashedTabFocusIndex = snapshot.index;
  m_stashedTabFocusKey = std::move(snapshot.key);
}

InputDispatcher::TabFocusSnapshot InputDispatcher::captureTabFocus() const {
  TabFocusSnapshot snapshot;
  if (m_sceneRoot == nullptr || m_focusedArea == nullptr) {
    return snapshot;
  }

  if (!m_focusedArea->tabFocusKey().empty()) {
    snapshot.key = std::string(m_focusedArea->tabFocusKey());
    return snapshot;
  }

  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(m_sceneRoot, order);
  if (order.empty()) {
    return snapshot;
  }

  const auto it = std::ranges::find(order, m_focusedArea);
  if (it == order.end()) {
    return snapshot;
  }
  snapshot.index = static_cast<std::size_t>(std::distance(order.begin(), it));
  return snapshot;
}

void InputDispatcher::restoreStashedTabFocus() {
  TabFocusSnapshot snapshot{
      .index = m_stashedTabFocusIndex,
      .key = std::move(m_stashedTabFocusKey),
  };
  m_stashedTabFocusIndex.reset();
  m_stashedTabFocusKey.reset();
  restoreTabFocus(std::move(snapshot));
}

void InputDispatcher::restoreTabFocus(TabFocusSnapshot snapshot) {
  if (m_sceneRoot == nullptr) {
    return;
  }

  std::vector<InputArea*> order;
  order.reserve(32);
  collectTabFocusTargets(m_sceneRoot, order);
  if (order.empty()) {
    return;
  }

  if (snapshot.key.has_value()) {
    const auto it = std::ranges::find_if(order, [key = *snapshot.key](const InputArea* area) {
      return area != nullptr && area->tabFocusKey() == key;
    });
    if (it != order.end()) {
      setFocus(*it);
    }
    return;
  }

  if (!snapshot.index.has_value()) {
    return;
  }

  const std::size_t index = std::min(*snapshot.index, order.size() - 1);
  setFocus(order[index]);
}

void InputDispatcher::setFocus(InputArea* area, bool preserveTextInput) {
  if (area == m_focusedArea) {
    return;
  }
  InputArea* const old = m_focusedArea;
  const bool transferred = preserveTextInput
      && m_textInputService != nullptr
      && old != nullptr
      && area != nullptr
      && m_textInputService->transferFocusedClient(m_textInputSurface, old->textInputClient(), area->textInputClient());
  if (m_focusedArea != nullptr) {
    if (!transferred) {
      clearTextInputFocus(m_focusedArea);
    }
    m_focusedArea->dispatchFocusLoss();
  }
  m_focusedArea = area;
  if (m_focusedArea != nullptr) {
    trackArea(m_focusedArea);
    m_focusedArea->dispatchFocusGain();
    if (!transferred) {
      syncTextInputFocus();
    }
  }
  if (m_focusChangeCallback) {
    m_focusChangeCallback(old, m_focusedArea);
  }
}

InputArea* InputDispatcher::inputAreaAt(float x, float y) { return findInputAreaAt(x, y); }

InputArea* InputDispatcher::findInputAreaAt(float x, float y) {
  if (m_sceneRoot == nullptr) {
    return nullptr;
  }

  auto* hitNode = Node::hitTest(m_sceneRoot, x, y);
  if (hitNode == nullptr) {
    return nullptr;
  }

  for (auto* node = hitNode; node != nullptr; node = node->parent()) {
    auto* area = dynamic_cast<InputArea*>(node);
    if (area != nullptr && area->enabled()) {
      return area;
    }
  }

  return nullptr;
}

void InputDispatcher::updateHover(float x, float y, std::uint32_t serial) {
  pruneDetachedAreas();

  // Callers only forward the capture owner's motion while hover is frozen.
  if (m_capturedArea != nullptr) {
    float localX = 0.0F;
    float localY = 0.0F;
    Node::mapFromScene(m_capturedArea, x, y, localX, localY);
    m_capturedArea->dispatchMotion(localX, localY);
    updateCursor(serial);
    return;
  }

  auto* area = findInputAreaAt(x, y);

  if (area != m_hoveredArea) {
    auto* old = m_hoveredArea;
    if (old != nullptr) {
      old->dispatchLeave();
    }
    m_hoveredArea = area;
    if (m_hoverChangeCallback) {
      m_hoverChangeCallback(old, m_hoveredArea);
    }
    if (m_hoveredArea != nullptr) {
      trackArea(m_hoveredArea);
      float localX = 0.0F;
      float localY = 0.0F;
      Node::mapFromScene(m_hoveredArea, x, y, localX, localY);
      m_hoveredArea->dispatchEnter(localX, localY);
    }
  } else if (m_hoveredArea != nullptr) {
    float localX = 0.0F;
    float localY = 0.0F;
    Node::mapFromScene(m_hoveredArea, x, y, localX, localY);
    m_hoveredArea->dispatchMotion(localX, localY);
  }

  updateCursor(serial);
}

bool InputDispatcher::isAttachedToScene(const InputArea* area) const { return nodeAttachedToRoot(area, m_sceneRoot); }

void InputDispatcher::pruneDetachedAreas() {
  if (m_capturedArea != nullptr && !isAttachedToScene(m_capturedArea)) {
    cancelPointerCapture();
  }
  if (m_touchGesture.pending && !isAttachedToScene(m_touchGesture.pressArea)) {
    m_touchGesture = {};
  }
  if (m_touchGesture.verticalArea != nullptr && !isAttachedToScene(m_touchGesture.verticalArea)) {
    m_touchGesture.verticalArea = nullptr;
  }
  if (m_touchGesture.horizontalArea != nullptr && !isAttachedToScene(m_touchGesture.horizontalArea)) {
    m_touchGesture.horizontalArea = nullptr;
  }
  if (m_axisGestureArea != nullptr && !isAttachedToScene(m_axisGestureArea)) {
    m_axisGestureArea = nullptr;
  }
  if (!isAttachedToScene(m_hoveredArea) && m_hoveredArea != nullptr) {
    auto* old = m_hoveredArea;
    old->dispatchLeave();
    m_hoveredArea = nullptr;
    if (m_hoverChangeCallback) {
      m_hoverChangeCallback(old, nullptr);
    }
    updateCursor(m_lastSerial);
  }

  if (!isAttachedToScene(m_focusedArea)) {
    if (m_focusedArea != nullptr) {
      clearTextInputFocus(m_focusedArea);
      m_focusedArea->dispatchFocusLoss();
    }
    m_focusedArea = nullptr;
  }
}

void InputDispatcher::trackArea(InputArea* area) {
  area->observeDestruction(m_lifetime, [this](InputArea* a) {
    const bool ownedCursor = m_hoveredArea == a || m_capturedArea == a;
    if (m_capturedArea == a) {
      m_capturedArea = nullptr;
    }
    if (m_touchGesture.pressArea == a) {
      m_touchGesture = {};
    }
    if (m_touchGesture.verticalArea == a) {
      m_touchGesture.verticalArea = nullptr;
    }
    if (m_touchGesture.horizontalArea == a) {
      m_touchGesture.horizontalArea = nullptr;
    }
    if (m_axisGestureArea == a) {
      m_axisGestureArea = nullptr;
    }
    if (m_hoveredArea == a) {
      m_hoveredArea = nullptr;
      if (m_hoverChangeCallback) {
        m_hoverChangeCallback(a, nullptr);
      }
    }
    if (m_focusedArea == a) {
      clearTextInputFocus(a);
      m_focusedArea = nullptr;
    }
    if (ownedCursor) {
      updateCursor(m_lastSerial);
    }
  });
}

void InputDispatcher::clearTextInputFocus(InputArea* area) {
  if (m_textInputService == nullptr || area == nullptr) {
    return;
  }
  if (auto* client = area->textInputClient(); client != nullptr) {
    m_textInputService->clearFocusedClient(client);
  }
}

void InputDispatcher::syncTextInputFocus() {
  if (m_textInputService == nullptr || m_textInputSurface == nullptr || m_focusedArea == nullptr) {
    return;
  }
  if (auto* client = m_focusedArea->textInputClient(); client != nullptr) {
    m_textInputService->setFocusedClient(
        m_textInputSurface, client, m_textInputKeyboardFocusActivation, m_textInputKeyboardFocusParentSurface
    );
  }
}

void InputDispatcher::updateCursor(std::uint32_t serial) {
  if (!m_cursorShapeCallback || serial == 0) {
    return;
  }

  std::uint32_t shape = 1; // Default arrow

  InputArea* cursorAuthority = pointerCaptured({}) ? m_capturedArea : m_hoverSource.isMouse() ? m_hoveredArea : nullptr;
  if (cursorAuthority != nullptr) {
    auto areaShape = cursorAuthority->cursorShape();
    if (areaShape != 0) {
      shape = areaShape;
    }
  }

  m_cursorShapeCallback(serial, shape);
}

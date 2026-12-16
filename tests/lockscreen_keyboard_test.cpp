#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/lockscreen/lockscreen_keyboard.h"
#include "shell/lockscreen/lockscreen_login_box.h"
#include "tests/test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/label.h"

#include <functional>
#include <print>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

namespace {

  bool g_ok = true;

  void expect(bool condition, const std::string& message) {
    if (!condition) {
      std::println(stderr, "lockscreen_keyboard_test: FAIL: {}", message);
      g_ok = false;
    }
  }

} // namespace

int main() {
  Node root;
  InputDispatcher input;
  input.setSceneRoot(&root);
  LockscreenKeyboard keyboard(root, input);
  std::size_t keyCount = 0;
  std::function<void(Node&)> checkFocus = [&](Node& node) {
    if (auto* button = dynamic_cast<Button*>(&node)) {
      ++keyCount;
      expect(!button->inputArea()->focusable(), "OSK key is not keyboard-focusable");
      expect(!button->inputArea()->tabStop(), "OSK key is not a tab stop");
    }
    for (const auto& child : node.children()) {
      checkFocus(*child);
    }
  };
  checkFocus(root);
  expect(keyCount > 0, "keyboard constructed focus-tested keys");

  // Exercise the real OSK button callbacks through the same capture boundary as LockSurface.
  keyboard.show();
  root.setSize(100, 100);
  std::vector<Button*> keys;
  auto placeKeys = [&](auto&& visit, Node& node) -> void {
    if (!node.visible()) {
      return;
    }
    if (auto* button = dynamic_cast<Button*>(&node)) {
      for (const auto& child : button->children()) {
        const auto* label = dynamic_cast<const Label*>(child.get());
        if (label != nullptr && (label->text() == "q" || label->text() == "⌫" || label->text() == "ENTER")) {
          button->setPosition(static_cast<float>(keys.size()) * 25.0F, 0);
          button->setSize(20, 20);
          button->inputArea()->setSize(20, 20);
          keys.push_back(button);
          return;
        }
      }
      button->setVisible(false);
      return;
    }
    for (const auto& child : node.children()) {
      visit(visit, *child);
    }
  };
  placeKeys(placeKeys, root);
  TEST_CHECK(keys.size() == 3);
  std::vector<LockscreenKeyboardAction> keyActions;
  keyboard.setActionCallback([&keyActions](auto action) { keyActions.push_back(action); });
  constexpr PointerSource pen{PointerSource::Kind::Tablet};
  for (std::size_t i = 0; i < keys.size(); ++i) {
    const float x = static_cast<float>(i) * 25.0F + 5.0F;
    TEST_CHECK(input.inputAreaAt(x, 5) == keys[i]->inputArea());
    TEST_CHECK(input.pointerButton(x, 5, BTN_LEFT, true, 10, 1, pen));
    input.pointerLeave(pen);
    TEST_CHECK(!input.pointerButton(x, 5, BTN_LEFT, false, 0, 2, pen));
    TEST_CHECK(keyActions.empty());
    for (const auto source : {PointerSource{}, PointerSource{PointerSource::Kind::Touch}, pen}) {
      TEST_CHECK(input.pointerButton(x, 5, BTN_LEFT, true, 11, 3, source));
      keyboard.hide();
      keyboard.show();
      TEST_CHECK(!input.pointerButton(x, 5, BTN_LEFT, false, 0, 4, source));
      TEST_CHECK(input.pointerButton(x, 5, BTN_LEFT, true, 12, 5, source));
      keyboard.reset();
      keyboard.show();
      TEST_CHECK(!input.pointerButton(x, 5, BTN_LEFT, false, 0, 6, source));
      TEST_CHECK(keyActions.empty());
    }
  }
  TEST_CHECK(input.pointerButton(5, 5, BTN_LEFT, true, 11, 3, pen));
  TEST_CHECK(input.pointerButton(5, 5, BTN_LEFT, false, 0, 4, pen));
  TEST_CHECK(keyActions.size() == 1 && keyActions.front().character == 'q');

  LockscreenKeyboardModel model;
  std::vector<LockscreenKeyboardAction> actions;
  model.setActionCallback([&actions](LockscreenKeyboardAction action) { actions.push_back(action); });

  expect(!model.visible(), "default state is hidden");
  expect(!model.symbolMode(), "default state uses letters");
  expect(!model.oneShotShift(), "default Shift is off");

  model.show();
  model.hide();
  expect(!model.visible(), "hide clears visibility");
  model.show();
  model.toggleShift();
  expect(model.oneShotShift(), "Shift turns on");
  model.typeCharacter('a');
  expect(
      actions.back().type == LockscreenKeyboardActionType::Character && actions.back().character == 'A',
      "Shift uppercases one character"
  );
  expect(!model.oneShotShift(), "Shift turns off after one character");

  model.toggleShift();
  model.toggleShift();
  expect(!model.oneShotShift(), "second Shift tap cancels Shift");

  model.showSymbols();
  expect(model.symbolMode(), "symbol mode turns on");
  model.typeCharacter('@');
  expect(actions.back().character == '@', "symbol character action is preserved");
  model.typeCharacter('<');
  expect(actions.back().character == '<', "less-than character action is preserved");
  model.typeCharacter('>');
  expect(actions.back().character == '>', "greater-than character action is preserved");
  model.showLetters();
  expect(!model.symbolMode(), "ABC returns to letters");
  model.typeCharacter('b');
  expect(
      actions.back().type == LockscreenKeyboardActionType::Character && actions.back().character == 'b',
      "letter character emits its semantic action"
  );

  model.backspace();
  expect(actions.back().type == LockscreenKeyboardActionType::Backspace, "Backspace emits its semantic action");
  model.submit();
  expect(actions.back().type == LockscreenKeyboardActionType::Submit, "Submit emits its semantic action");

  model.show();
  model.showSymbols();
  model.reset();
  expect(!model.visible() && !model.symbolMode() && !model.oneShotShift(), "reset restores all default state");

  std::unordered_map<std::string, WidgetSettingValue> settings;
  lockscreen_login_box::normalizeSettings(settings);
  expect(!std::get<bool>(settings.at("show_osk_button")), "normalization defaults OSK button off");
  settings.clear();
  lockscreen_login_box::applyAllDefaultSettings(settings);
  expect(!std::get<bool>(settings.at("show_osk_button")), "new settings default OSK button off");
  expect(!lockscreen_login_box::resolveStyle(settings).showOskButton, "resolved default hides OSK button");
  settings["show_osk_button"] = true;
  expect(lockscreen_login_box::resolveStyle(settings).showOskButton, "explicit setting shows OSK button");

  return g_ok ? 0 : 1;
}

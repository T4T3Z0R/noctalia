#include "shell/lockscreen/lockscreen_keyboard.h"

#include "render/core/renderer.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "ui/builders.h"
#include "ui/controls/button.h"
#include "ui/controls/flex.h"
#include "ui/palette.h"
#include "ui/style.h"

#include <algorithm>
#include <cmath>
#include <string>
#include <utility>

void LockscreenKeyboardModel::setActionCallback(ActionCallback callback) { m_actionCallback = std::move(callback); }

void LockscreenKeyboardModel::show() noexcept { m_visible = true; }

void LockscreenKeyboardModel::hide() noexcept { m_visible = false; }

void LockscreenKeyboardModel::reset() noexcept {
  m_visible = false;
  m_symbolMode = false;
  m_oneShotShift = false;
}

void LockscreenKeyboardModel::toggleShift() noexcept {
  if (!m_symbolMode) {
    m_oneShotShift = !m_oneShotShift;
  }
}

void LockscreenKeyboardModel::showSymbols() noexcept {
  m_symbolMode = true;
  m_oneShotShift = false;
}

void LockscreenKeyboardModel::showLetters() noexcept {
  m_symbolMode = false;
  m_oneShotShift = false;
}

char LockscreenKeyboardModel::characterForKey(char character) const noexcept {
  return m_oneShotShift && character >= 'a' && character <= 'z' ? static_cast<char>(character - 'a' + 'A') : character;
}

void LockscreenKeyboardModel::typeCharacter(char character) {
  const char typed = characterForKey(character);
  if (!m_symbolMode && character >= 'a' && character <= 'z') {
    m_oneShotShift = false;
  }
  if (m_actionCallback) {
    m_actionCallback({LockscreenKeyboardActionType::Character, typed});
  }
}

void LockscreenKeyboardModel::backspace() {
  if (m_actionCallback) {
    m_actionCallback({LockscreenKeyboardActionType::Backspace});
  }
}

void LockscreenKeyboardModel::submit() {
  if (m_actionCallback) {
    m_actionCallback({LockscreenKeyboardActionType::Submit});
  }
}

namespace {

  Button* addKey(Flex& row, std::string text, float grow, std::function<void()> onClick) {
    auto key = ui::button({
        .text = std::move(text),
        .fontSize = Style::fontSizeBody,
        .variant = ButtonVariant::Secondary,
        .onClick = std::move(onClick),
        .configure = [grow](Button& button) {
          button.setFlexGrow(grow);
          button.setMinWidth(0.0F);
          button.inputArea()->setFocusable(false);
          button.setTabStop(false);
        },
    });
    auto* result = key.get();
    row.addChild(std::move(key));
    return result;
  }

  Flex* addRow(Flex& parent) {
    auto row = ui::flex(
        FlexDirection::Horizontal,
        {
            .align = FlexAlign::Stretch,
            .justify = FlexJustify::Center,
            .gap = Style::spaceXs,
            .widthPolicy = FlexSizePolicy::Fill,
            .heightPolicy = FlexSizePolicy::Fill,
            .flexGrow = 1.0F,
        }
    );
    auto* result = row.get();
    parent.addChild(std::move(row));
    return result;
  }

} // namespace

LockscreenKeyboard::LockscreenKeyboard(Node& parent, InputDispatcher& input) : m_input(input) {
  auto root = ui::flex(
      FlexDirection::Vertical,
      {
          .out = &m_root,
          .align = FlexAlign::Stretch,
          .justify = FlexJustify::Center,
          .gap = Style::spaceXs,
          .paddingV = Style::spaceSm,
          .paddingH = Style::spaceSm,
          .fill = colorSpecFromRole(ColorRole::Surface, Style::lockscreenKeyboardOverlayAlpha),
          .widthPolicy = FlexSizePolicy::Fill,
          .heightPolicy = FlexSizePolicy::Fill,
          .visible = false,
          .participatesInLayout = false,
          .configure = [](Flex& flex) { flex.setZIndex(8); },
      }
  );

  m_root->addChild(ui::flex(FlexDirection::Vertical, {.out = &m_letterRows, .gap = Style::spaceXs, .flexGrow = 1.0F}));
  addCharacterRow(*m_letterRows, "qwertyuiop");
  addCharacterRow(*m_letterRows, "asdfghjkl");
  auto* letterControls = addRow(*m_letterRows);
  m_shiftButton = addKey(*letterControls, "⇧", 1.4F, [this] {
    m_model.toggleShift();
    syncState();
  });
  for (const char character : std::string_view{"zxcvbnm"}) {
    addCharacterKey(*letterControls, character);
  }
  addKey(*letterControls, "⌫", 1.4F, [this] { m_model.backspace(); });
  addControlRow(*m_letterRows, false);

  m_root->addChild(
      ui::flex(
          FlexDirection::Vertical, {.out = &m_symbolRows, .gap = Style::spaceXs, .flexGrow = 1.0F, .visible = false}
      )
  );
  addCharacterRow(*m_symbolRows, "1234567890");
  addCharacterRow(*m_symbolRows, "!@#$%^&*()");
  addCharacterRow(*m_symbolRows, "-_=+[]{}\\|");
  addCharacterRow(*m_symbolRows, ";:'\",.<>/?`~");
  addControlRow(*m_symbolRows, true);

  parent.addChild(std::move(root));
}

void LockscreenKeyboard::setActionCallback(LockscreenKeyboardModel::ActionCallback callback) {
  m_model.setActionCallback(std::move(callback));
}

void LockscreenKeyboard::show() {
  m_model.show();
  syncState();
}

void LockscreenKeyboard::hide() {
  m_input.cancelPointerCaptureUnder(*m_root);
  m_model.hide();
  syncState();
}

void LockscreenKeyboard::reset() {
  m_input.cancelPointerCaptureUnder(*m_root);
  m_model.reset();
  syncState();
}

void LockscreenKeyboard::setEnabled(bool enabled) {
  if (!enabled && m_root->hitTestVisible()) {
    m_input.cancelPointerCaptureUnder(*m_root);
  }
  m_root->setHitTestVisible(enabled);
}

bool LockscreenKeyboard::acceptsActions() const noexcept {
  return m_model.visible() && m_root->visible() && m_root->hitTestVisible();
}

void LockscreenKeyboard::arrange(Renderer& renderer, const LayoutRect& rect) {
  const bool shortKeys = rect.height < 240.0F;
  const bool narrowKeys = rect.width < 540.0F;
  const float paddingV = shortKeys ? Style::spaceXs : Style::spaceSm;
  const float paddingH = narrowKeys ? Style::spaceXs : Style::spaceSm;
  const float rowGap = shortKeys ? 2.0F : Style::spaceXs;
  m_root->setPadding(paddingV, paddingH);
  for (Flex* rows : {m_letterRows, m_symbolRows}) {
    const auto rowCount = static_cast<float>(rows->children().size());
    const float keyHeight =
        std::min(52.0F, std::floor((rect.height - 2.0F * paddingV - (rowCount - 1.0F) * rowGap) / rowCount));
    rows->setGap(rowGap);
    for (const auto& row : rows->children()) {
      static_cast<Flex&>(*row).setGap(narrowKeys ? 2.0F : Style::spaceXs);
      for (const auto& key : row->children()) {
        auto& button = static_cast<Button&>(*key);
        button.setControlHeight(keyHeight);
        button.setFontSize(shortKeys || narrowKeys ? Style::fontSizeCaption : Style::fontSizeBody);
        button.setPadding(shortKeys ? 1.0F : Style::spaceSm, narrowKeys ? 2.0F : Style::spaceSm);
      }
    }
  }
  m_root->arrange(renderer, rect);
}

void LockscreenKeyboard::addCharacterKey(Flex& row, char character) {
  auto* key = addKey(row, std::string(1, character), 1.0F, [this, character] {
    m_model.typeCharacter(character);
    syncState();
  });
  if (character >= 'a' && character <= 'z') {
    m_letterKeys.emplace_back(key, character);
  }
}

void LockscreenKeyboard::addCharacterRow(Flex& parent, std::string_view characters) {
  auto* row = addRow(parent);
  for (const char character : characters) {
    addCharacterKey(*row, character);
  }
}

void LockscreenKeyboard::addControlRow(Flex& parent, bool symbols) {
  auto* row = addRow(parent);
  addKey(*row, symbols ? "ABC" : "?123", 1.5F, [this, symbols] {
    m_input.cancelPointerCaptureUnder(symbols ? *m_symbolRows : *m_letterRows);
    if (symbols) {
      m_model.showLetters();
    } else {
      m_model.showSymbols();
    }
    syncState();
  });
  if (!symbols) {
    addKey(*row, ",", 1.0F, [this] { m_model.typeCharacter(','); });
  }
  addKey(*row, "SPACE", 4.0F, [this] { m_model.typeCharacter(' '); });
  if (!symbols) {
    addKey(*row, ".", 1.0F, [this] { m_model.typeCharacter('.'); });
  }
  if (symbols) {
    addKey(*row, "⌫", 1.5F, [this] { m_model.backspace(); });
  }
  addKey(*row, "ENTER", 1.8F, [this] { m_model.submit(); });
}

void LockscreenKeyboard::syncState() {
  m_root->setVisible(m_model.visible());
  m_letterRows->setVisible(!m_model.symbolMode());
  m_symbolRows->setVisible(m_model.symbolMode());
  m_shiftButton->setSelected(m_model.oneShotShift());
  for (const auto& [key, character] : m_letterKeys) {
    const char label = m_model.characterForKey(character);
    key->setText(std::string_view(&label, 1));
  }
}

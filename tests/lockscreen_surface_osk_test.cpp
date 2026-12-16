#include "core/ui_phase.h"
#include "render/core/renderer.h"
#include "shell/lockscreen/lock_surface.h"
#include "tests/test_check.h"
#include "ui/controls/button.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "wayland/wayland_connection.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <vector>
#include <wayland-client-protocol.h>

namespace {
  constexpr PointerSource kTouch{PointerSource::Kind::Touch};
  constexpr PointerSource kPen{PointerSource::Kind::Tablet};

  class MeasureRenderer final : public Renderer {
  public:
    float scale = 1.0F;

    TextMetrics measureText(
        std::string_view text, float size, const TextFont&, float maxWidth, int, TextAlign, TextEllipsize, bool
    ) override {
      const float natural = size * 0.5F * static_cast<float>(text.size());
      const float width = maxWidth > 0.0F ? std::min(natural, maxWidth) : natural;
      return {.width = width, .right = width, .bottom = size, .lineCount = 1};
    }
    TextMetrics measureFont(float size, const TextFont&) override { return {.bottom = size}; }
    TextMetrics measureGlyph(char32_t, float size) override { return {.width = size, .right = size, .bottom = size}; }
    void measureTextCursorStops(
        std::string_view, float size, const std::vector<std::size_t>& offsets, std::vector<float>& stops,
        const TextFont&
    ) override {
      stops.clear();
      for (std::size_t offset : offsets) {
        stops.push_back(static_cast<float>(offset) * size * 0.5F);
      }
    }
    void measureTextCursorStopsWrapped(
        std::string_view, float, const std::vector<std::size_t>&, float, std::vector<TextCursorStop>&, const TextFont&
    ) override {}
    TextureManager& textureManager() override { std::abort(); }
    float renderScale() const noexcept override { return scale; }
  };

  Button* findKey(Node& root, std::string_view label) {
    if (!root.visible()) {
      return nullptr;
    }
    if (auto* button = dynamic_cast<Button*>(&root);
        button != nullptr && button->label() != nullptr && button->label()->text() == label) {
      return button;
    }
    for (const auto& child : root.children()) {
      if (auto* key = findKey(*child, label); key != nullptr) {
        return key;
      }
    }
    return nullptr;
  }

  struct TestConfigDir {
    std::string path;

    TestConfigDir() {
      auto pattern = (std::filesystem::temp_directory_path() / "noctalia-lockscreen-osk-XXXXXX").string();
      const char* directory = ::mkdtemp(pattern.data());
      TEST_CHECK(directory != nullptr);
      path = directory;
      TEST_CHECK(::setenv("NOCTALIA_CONFIG_HOME", (path + "/config").c_str(), 1) == 0);
      TEST_CHECK(::setenv("NOCTALIA_STATE_HOME", (path + "/state").c_str(), 1) == 0);
      TEST_CHECK(::setenv("NOCTALIA_DATA_HOME", (path + "/data").c_str(), 1) == 0);
      TEST_CHECK(::setenv("XDG_CONFIG_DIRS", (path + "/system").c_str(), 1) == 0);
    }

    ~TestConfigDir() { std::filesystem::remove_all(path); }
  };

  struct TestOutputs {
    WaylandConnection connection;
    // These are identity placeholders for the output selector. No protocol calls use them.
    std::array<int, 2> identities{};
    std::vector<WaylandOutput>& outputs = const_cast<std::vector<WaylandOutput>&>(connection.outputs());

    ~TestOutputs() { outputs.clear(); }
  };
} // namespace

struct LockSurfaceOskTest {
  MeasureRenderer renderer;
  std::uint32_t serial = 0;

  void layout(LockSurface& surface, const WaylandOutput& output) {
    renderer.scale = output.configuredScale();
    {
      UiPhaseScope phase(UiPhase::Update);
      surface.updateCopy();
    }
    UiPhaseScope phase(UiPhase::Layout);
    surface.layoutScene(renderer, output.effectiveLogicalWidth(), output.effectiveLogicalHeight());
  }

  static Button& key(LockSurface& surface, std::string_view label) {
    auto* button = findKey(surface.m_root, label);
    TEST_CHECK(button != nullptr);
    return *button;
  }

  PointerEvent press(LockSurface& surface, Button& button, PointerSource source) {
    float x = 0;
    float y = 0;
    Node::mapToScene(button.inputArea(), button.width() * 0.5F, button.height() * 0.5F, x, y);
    TEST_CHECK(surface.m_inputDispatcher.inputAreaAt(x, y) == button.inputArea());
    const PointerEvent event{
        .type = PointerEvent::Type::Button,
        .serial = ++serial,
        .sx = x,
        .sy = y,
        .button = BTN_LEFT,
        .pressed = true,
        .source = source,
    };
    surface.onPointerEvent(event);
    TEST_CHECK(surface.m_inputDispatcher.pointerCaptured(source) && button.pressed());
    return event;
  }

  void release(LockSurface& surface, PointerEvent event) {
    event.pressed = false;
    event.serial = ++serial;
    surface.onPointerEvent(event);
    TEST_CHECK(!surface.m_inputDispatcher.pointerCaptured());
  }

  void click(LockSurface& surface, Button& button, PointerSource source = kTouch) {
    release(surface, press(surface, button, source));
  }

  void open(LockSurface& surface, const WaylandOutput& output) {
    TEST_CHECK(!surface.m_osk->visible());
    layout(surface, output);
    click(surface, *surface.m_oskButton);
    TEST_CHECK(surface.m_osk->visible());
    layout(surface, output);
  }

  void checkGeometry(LockSurface& surface, const WaylandOutput& output, std::string_view firstKey) {
    auto& button = key(surface, firstKey);
    click(surface, button);
    auto* keyboard = button.parent()->parent()->parent();
    TEST_NEAR(keyboard->width(), output.effectiveLogicalWidth(), 0.01F);
    TEST_NEAR(keyboard->y() + keyboard->height(), output.effectiveLogicalHeight(), 0.01F);
    TEST_CHECK(surface.m_loginPanel->y() + surface.m_loginPanel->height() <= keyboard->y());
    TEST_CHECK(surface.m_passwordField->width() >= 64.0F);
    TEST_CHECK(button.height() >= 24.0F);
    TEST_CHECK(surface.m_authPanel->visible() && surface.m_authPanel->y() >= 0);
    TEST_CHECK(surface.m_authPanel->y() + surface.m_authPanel->height() <= surface.m_loginPanel->y());
  }

  void run() {
    TestConfigDir testDir;
    ConfigService config;
    TestOutputs display;
    // Supply compositor-style logical dimensions without connecting to a display server.
    auto& outputs = display.outputs;
    outputs = {
        {.connectorName = "DP-1",
         .output = reinterpret_cast<wl_output*>(display.identities.data()),
         .width = 1920,
         .height = 1080,
         .logicalWidth = 1920,
         .logicalHeight = 1080,
         .done = true},
        {.connectorName = "DP-2",
         .output = reinterpret_cast<wl_output*>(&display.identities[1]),
         .scale = 2,
         .width = 450,
         .height = 600,
         .logicalWidth = 480,
         .logicalHeight = 360,
         .transform = WL_OUTPUT_TRANSFORM_90,
         .done = true,
         .configuredScaleNumerator = 150},
    };
    LockSurface main(display.connection, &config);
    LockSurface shortOutput(display.connection, &config);
    main.setOutputKey("DP-1");
    shortOutput.setOutputKey("DP-2");
    main.setLockedState(true);
    shortOutput.setLockedState(true);
    layout(main, outputs[0]);
    TEST_CHECK(!main.m_oskButton->visible());

    auto settings = config.config().lockscreenWidgets;
    settings.enabled = true;
    for (const auto& output : outputs) {
      settings.widgets.push_back({
          .id = lockscreen_login_box::widgetIdForOutput(output.connectorName),
          .type = "login_box",
          .outputName = output.connectorName,
          .cx = 600,
          .cy = 900,
          .boxWidth = 780,
          .settings = {{std::string(lockscreen_login_box::kShowOskButtonKey), true}},
      });
    }
    TEST_CHECK(config.setLockscreenWidgetsState(settings));
    ConfigService reopened;
    TEST_CHECK(reopened.config().lockscreenWidgets.widgets.size() == 2);
    for (const auto& widget : reopened.config().lockscreenWidgets.widgets) {
      TEST_CHECK(lockscreen_login_box::resolveStyle(widget.settings).showOskButton);
    }
    main.onConfigChanged();
    shortOutput.onConfigChanged();
    open(main, outputs[0]);
    open(shortOutput, outputs[1]);
    main.setPromptState("user", "seed", "Try again", true, false);
    shortOutput.setPromptState("user", "", "Try again", true, false);
    shortOutput.setKeyboardIndicators(false, true, true, "English");
    layout(main, outputs[0]);
    layout(shortOutput, outputs[1]);
    TEST_CHECK(shortOutput.m_authLabel->text() == "Try again");

    std::string password = "seed";
    int submissions = 0;
    main.setOnPasswordChanged([&](const std::string& value) {
      password = value;
      main.setPromptState("user", value, "", false, false);
    });
    main.setOnLogin([&] { ++submissions; });
    checkGeometry(shortOutput, outputs[1], "q");
    TEST_CHECK(main.m_passwordField->value() == "seed");
    click(shortOutput, key(shortOutput, "?123"));
    layout(shortOutput, outputs[1]);
    checkGeometry(shortOutput, outputs[1], "1");
    auto resized = outputs[1];
    resized.logicalWidth = 1024;
    resized.logicalHeight = 600;
    layout(shortOutput, resized);
    checkGeometry(shortOutput, resized, "1");
    resized.logicalWidth = 320;
    resized.logicalHeight = 280;
    layout(shortOutput, resized);
    checkGeometry(shortOutput, resized, "1");
    TEST_CHECK(findKey(main.m_root, "q") != nullptr && findKey(main.m_root, "1") == nullptr);
    click(shortOutput, *shortOutput.m_oskButton);
    TEST_CHECK(main.m_osk->visible() && !shortOutput.m_osk->visible());

    // Drive the real controls before any intervening layout can hide stale input.
    for (const auto& [label, source] :
         std::array<std::pair<std::string_view, PointerSource>, 3>{{{"q", kTouch}, {"⌫", kPen}, {"ENTER", {}}}}) {
      const auto unlock = press(main, key(main, label), source);
      main.setLockedState(false);
      main.setLockedState(true);
      open(main, outputs[0]);
      release(main, unlock);

      const auto blackout = press(main, key(main, label), source);
      main.setBlackout(true);
      main.setBlackout(false);
      open(main, outputs[0]);
      release(main, blackout);

      const auto auth = press(main, key(main, label), source);
      main.setPromptState("user", password, "", false, true);
      TEST_CHECK(!main.m_inputDispatcher.pointerCaptured() && !main.m_osk->acceptsActions());
      main.setPromptState("user", password, "Try again", true, false);
      release(main, auth);

      for (bool disableLoginBox : {false, true}) {
        const auto disabled = press(main, key(main, label), source);
        auto& widget = settings.widgets.front();
        widget.enabled = !disableLoginBox;
        widget.settings[std::string(lockscreen_login_box::kShowOskButtonKey)] = disableLoginBox;
        TEST_CHECK(config.setLockscreenWidgetsState(settings));
        // Admission uses current configuration even with old layout and control state.
        main.handleOskAction({LockscreenKeyboardActionType::Character, 'x'});
        TEST_CHECK(password == "seed" && submissions == 0);
        main.onConfigChanged();
        TEST_CHECK(!main.m_inputDispatcher.pointerCaptured() && !main.m_osk->visible());
        widget.enabled = true;
        widget.settings[std::string(lockscreen_login_box::kShowOskButtonKey)] = true;
        TEST_CHECK(config.setLockscreenWidgetsState(settings));
        main.onConfigChanged();
        open(main, outputs[0]);
        release(main, disabled);
      }
      TEST_CHECK(password == "seed" && main.m_passwordField->value() == "seed" && submissions == 0);
    }

    // Invoke the production mode control while another contact is captured in the old rows.
    const auto letter = press(main, key(main, "q"), kPen);
    auto* mode = key(main, "?123").inputArea();
    mode->dispatchPress(1, 1, BTN_LEFT, true, 0, 0, ++serial, 0);
    mode->dispatchPress(1, 1, BTN_LEFT, false, 0, 0, ++serial, 0);
    layout(main, outputs[0]);
    click(main, key(main, "ABC"));
    layout(main, outputs[0]);
    release(main, letter);
    TEST_CHECK(password == "seed" && submissions == 0);

    main.m_passwordField->setEnabled(false);
    main.handleOskAction({LockscreenKeyboardActionType::Backspace});
    main.handleOskAction({LockscreenKeyboardActionType::Submit});
    TEST_CHECK(password == "seed" && submissions == 0);
    main.m_passwordField->setEnabled(true);

    click(main, key(main, "⇧"));
    TEST_CHECK(findKey(main.m_root, "q") == nullptr);
    click(main, key(main, "Q"));
    TEST_CHECK(password == "seedQ");
    click(main, key(main, "q"), kPen);
    TEST_CHECK(password == "seedQq");
    main.onKeyboardEvent({.sym = 'p', .utf32 = 'p', .pressed = true});
    TEST_CHECK(password == "seedQqp" && !main.m_passwordField->passwordRevealed());
    TEST_CHECK(main.m_inputDispatcher.focusedArea() == main.m_passwordField->inputArea());
    click(main, key(main, "⌫"));
    TEST_CHECK(password == "seedQq");
    settings.widgets.front().settings[std::string(lockscreen_login_box::kShowLoginButtonKey)] = false;
    TEST_CHECK(config.setLockscreenWidgetsState(settings));
    main.onConfigChanged();
    layout(main, outputs[0]);
    TEST_CHECK(!main.m_loginButton->visible());
    click(main, key(main, "ENTER"));
    TEST_CHECK(submissions == 1);
  }
};

int main() {
  LockSurfaceOskTest test;
  test.run();
}

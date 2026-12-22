#include "render/animation/motion_service.h"
#include "render/scene/input_area.h"
#include "shell/bar/bar.h"
#include "shell/dock/dock.h"
#include "shell/dock/dock_instance.h"
#include "shell/panel/panel_manager.h"
#include "shell/wayland/layer_surface.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"

#include <linux/input-event-codes.h>
#include <memory>

struct AutoHideInputTest {
  WaylandConnection connection;
  PanelManager panelManager;
  Bar bar;
  Dock dock;
  BarInstance* barInstance = nullptr;
  shell::dock::DockInstance* dockInstance = nullptr;
  // Opaque routing keys only. Neither key is a mapped Wayland surface.
  int barKey = 0;
  int dockKey = 0;
  int penKey = 0;
  int otherPenKey = 0;
  wl_surface* barSurface = reinterpret_cast<wl_surface*>(&barKey);
  wl_surface* dockSurface = reinterpret_cast<wl_surface*>(&dockKey);
  PointerSource touch{PointerSource::Kind::Touch};
  PointerSource pen{PointerSource::Kind::Tablet, reinterpret_cast<zwp_tablet_tool_v2*>(&penKey)};
  PointerSource otherPen{PointerSource::Kind::Tablet, reinterpret_cast<zwp_tablet_tool_v2*>(&otherPenKey)};

  template <typename Instance> void prepare(Instance& instance) {
    instance.surface = std::make_unique<LayerSurface>(connection, LayerSurfaceConfig{});
    instance.sceneRoot = std::make_unique<Node>();
    instance.sceneRoot->setSize(100.0F, 100.0F);
    instance.slideRoot = instance.sceneRoot.get();
    instance.inputDispatcher.setSceneRoot(instance.sceneRoot.get());
    instance.hideOpacity = 0.0F;
  }

  AutoHideInputTest() {
    auto barInst = std::make_unique<BarInstance>();
    prepare(*barInst);
    barInst->barConfig.autoHide = true;
    barInst->barConfig.autoHideDelayMs = 0;
    barInst->barConfig.compositorBlur = false;
    barInstance = barInst.get();
    bar.m_surfaceMap.emplace(barSurface, barInstance);
    bar.m_instances.push_back(std::move(barInst));

    auto dockInst = std::make_unique<shell::dock::DockInstance>();
    prepare(*dockInst);
    dockInst->config.autoHide = true;
    dockInst->config.autoHideRevealDelayMs = 0;
    dockInst->config.compositorBlur = false;
    dockInstance = dockInst.get();
    dock.m_surfaceMap.emplace(dockSurface, dockInstance);
    dock.m_instances.push_back(std::move(dockInst));
  }

  void event(PointerEvent::Type type, PointerSource source, bool pressed = false) {
    const auto send = [&](auto& host, wl_surface* surface) {
      host.onPointerEvent(
          PointerEvent{
              .type = type,
              .surface = surface,
              .sx = 10.0,
              .sy = 10.0,
              .button = BTN_LEFT,
              .pressed = pressed,
              .source = source,
          }
      );
    };
    send(bar, barSurface);
    send(dock, dockSurface);
  }

  void visible(bool expected) const {
    TEST_CHECK(barInstance->hideOpacity == (expected ? 1.0F : 0.0F));
    TEST_CHECK(dockInstance->hideOpacity == (expected ? 1.0F : 0.0F));
  }

  void run() {
    using Type = PointerEvent::Type;
    visible(false);
    // Empty trigger strip, with no widget capture.
    event(Type::Enter, touch);
    visible(true);
    event(Type::Button, touch, true);
    event(Type::Button, touch);
    event(Type::Leave, touch);
    visible(false);

    event(Type::Enter, pen);
    visible(true);
    event(Type::Leave, pen);
    visible(false);

    // Distinct tools, duplicate enter and a touch cancellation.
    event(Type::Enter, pen);
    event(Type::Enter, pen);
    event(Type::Enter, otherPen);
    event(Type::Enter, touch);
    event(Type::Cancel, touch);
    event(Type::Leave, pen);
    visible(true);
    event(Type::Leave, otherPen);
    visible(false);

    // Establish existing mouse hover without needing a mapped compositor or
    // the dock's initialized mouse magnification services.
    barInstance->pointerInside = true;
    dockInstance->pointerInside = true;
    bar.m_hoveredInstance = barInstance;
    dock.m_hoveredInstance = dockInstance;
    event(Type::Enter, touch);
    event(Type::Leave, touch);
    visible(true);
    event(Type::Enter, pen);
    event(Type::Leave, {});
    visible(true);
    event(Type::Leave, pen);
    visible(false);

    // A real dispatcher capture must not be disturbed by a competing source.
    const auto mountArea = [](auto& instance) {
      auto area = std::make_unique<InputArea>();
      area->setSize(100.0F, 100.0F);
      instance.sceneRoot->addChild(std::move(area));
    };
    mountArea(*barInstance);
    mountArea(*dockInstance);
    event(Type::Enter, touch);
    event(Type::Button, touch, true);
    TEST_CHECK(barInstance->inputDispatcher.pointerCaptured(touch));
    TEST_CHECK(dockInstance->inputDispatcher.pointerCaptured(touch));
    event(Type::Enter, pen);
    event(Type::Leave, pen);
    visible(true);
    TEST_CHECK(barInstance->inputDispatcher.pointerCaptured(touch));
    TEST_CHECK(dockInstance->inputDispatcher.pointerCaptured(touch));
    event(Type::Cancel, touch);
    visible(false);

    event(Type::Enter, touch);
    event(Type::Button, touch, true);
    barInstance->attachedPopupCount = 1;
    dock.m_popupOwnerInstance = dockInstance;
    event(Type::Leave, touch);
    visible(true);
    TEST_CHECK(!barInstance->inputDispatcher.pointerInteractionActive());
    TEST_CHECK(!dockInstance->inputDispatcher.pointerInteractionActive());
    barInstance->attachedPopupCount = 0;
    dock.m_popupOwnerInstance = nullptr;
    // Use the ordinary departure path after the visibility constraint clears.
    event(Type::Enter, touch);
    event(Type::Leave, touch);
    visible(false);

    // The existing suppression callback still keeps the bar visible.
    bar.setAutoHideSuppressionCallback([](const BarInstance&) { return true; });
    event(Type::Enter, touch);
    event(Type::Leave, touch);
    TEST_CHECK(barInstance->hideOpacity == 1.0F);
    TEST_CHECK(dockInstance->hideOpacity == 0.0F);
    bar.setAutoHideSuppressionCallback({});
    bar.reevaluateAutoHide();
    visible(false);

    // A fresh nonmouse entry cancels a scheduled ordinary bar hide.
    barInstance->barConfig.autoHideDelayMs = 500;
    event(Type::Enter, touch);
    event(Type::Leave, touch);
    TEST_CHECK(barInstance->autoHideDelayTimer.active());
    event(Type::Enter, pen);
    TEST_CHECK(!barInstance->autoHideDelayTimer.active());
    event(Type::Leave, pen);
    TEST_CHECK(barInstance->autoHideDelayTimer.active());
    barInstance->autoHideDelayTimer.stop();
    barInstance->barConfig.autoHideDelayMs = 0;
    bar.reevaluateAutoHide();
    visible(false);

    event(Type::Enter, touch);
    barInstance->barConfig.smartAutoHide = true;
    dockInstance->config.smartAutoHide = true;
    barInstance->smartAutoHidePinnedVisible = true;
    dockInstance->smartAutoHidePinnedVisible = true;
    event(Type::Leave, touch);
    visible(true);
  }
};

int main() {
  MotionService::instance().setEnabled(false);
  {
    AutoHideInputTest fixture;
    fixture.run();
  }
  MotionService::instance().setEnabled(true);
}

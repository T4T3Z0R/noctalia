#include "core/deferred_call.h"
#include "render/scene/input_area.h"
#include "shell/desktop/editor/desktop_widgets_editor.h"
#include "tests/test_check.h"
#include "wayland/wayland_seat.h"

#include <linux/input-event-codes.h>
#include <memory>

struct DesktopWidgetsEditorDragTest {
  using DragMode = DesktopWidgetsEditor::DragMode;
  using Overlay = DesktopWidgetsEditor::OverlaySurface;
  static constexpr PointerSource touch{PointerSource::Kind::Touch};
  static constexpr PointerSource pen{PointerSource::Kind::Tablet};

  // Use the real editor, body callback, scene nodes and dispatcher. The headless
  // overlay has no native LayerSurface or renderer; scene retirement is driven
  // via the same pre-replacement method used by rebuildScene().
  struct Fixture {
    explicit Fixture(DesktopWidgetsEditorProfile profile) : editor(profile) {
      editor.m_open = true;
      editor.m_snapshot.grid.visible = false;
      DesktopWidgetState state;
      state.id = "fixture-clock";
      state.outputName = "fixture-output";
      state.cx = 30.0F;
      state.cy = 30.0F;
      editor.m_snapshot.widgets.push_back(state);
      original = state;

      auto overlay = std::make_unique<Overlay>();
      overlay->outputName = state.outputName;
      overlay->sceneRebuildRequested = false;
      surface = overlay.get();
      editor.m_surfaces.push_back(std::move(overlay));
      buildScene();
    }

    void buildScene() {
      auto root = std::make_unique<Node>();
      root->setSize(200.0F, 200.0F);
      auto area = std::make_unique<InputArea>();
      area->setSize(40.0F, 40.0F);
      area->setPosition(10.0F, 10.0F);
      auto* body = area.get();
      editor.bindWidgetDrag(*body, original.id);
      root->addChild(std::move(area));
      surface->views.clear();
      auto& view = surface->views[original.id];
      view.bodyArea = body;
      view.transformNode = body;
      view.intrinsicWidth = 40.0F;
      view.intrinsicHeight = 40.0F;
      surface->inputDispatcher.setSceneRoot(nullptr);
      surface->sceneRoot = std::move(root);
      surface->inputDispatcher.setSceneRoot(surface->sceneRoot.get());
      surface->sceneRebuildRequested = false;
    }

    void event(PointerEvent::Type type, PointerSource source, double x, double y, bool pressed = false) {
      TEST_CHECK(editor.dispatchPointerEvent(
          *surface,
          PointerEvent{
              .type = type,
              .serial = 1,
              .sx = x,
              .sy = y,
              .button = BTN_LEFT,
              .pressed = pressed,
              .source = source,
          }
      ));
    }

    void press(PointerSource source) {
      event(PointerEvent::Type::Enter, source, 30.0, 30.0);
      event(PointerEvent::Type::Button, source, 30.0, 30.0, true);
      TEST_CHECK(editor.m_drag.mode == DragMode::Move);
      TEST_CHECK(surface->inputDispatcher.pointerCaptured(source));
    }

    const DesktopWidgetState& state() const { return editor.m_snapshot.widgets.front(); }

    DesktopWidgetsEditor editor;
    Overlay* surface = nullptr;
    DesktopWidgetState original;
  };

  static void drainDeferred() {
    for (auto& callback : DeferredCall::takePending()) {
      callback();
    }
  }

  static void run(DesktopWidgetsEditorProfile profile) {
    {
      Fixture f(profile);
      auto* root = f.surface->sceneRoot.get();
      TEST_CHECK(f.editor.m_selectedWidgetId.empty());
      f.press(touch);
      // The selection is immediate, but an ordinary frame must not replace
      // the captured body. Previously the deferred callback requested it.
      drainDeferred();
      TEST_CHECK(f.editor.m_selectedWidgetId == f.original.id);
      TEST_CHECK(!f.surface->sceneRebuildRequested);
      TEST_CHECK(f.surface->sceneRoot.get() == root);
      TEST_CHECK(f.surface->inputDispatcher.pointerCaptured(touch));
      f.event(PointerEvent::Type::Motion, touch, 60.0, 70.0);
      TEST_CHECK(f.state().cx == 60.0F && f.state().cy == 70.0F);
      const auto moved = f.state();
      f.event(PointerEvent::Type::Motion, {}, 90.0, 90.0);
      f.event(PointerEvent::Type::Button, pen, 90.0, 90.0, true);
      f.event(PointerEvent::Type::Button, {}, 90.0, 90.0);
      TEST_CHECK(f.state() == moved && f.surface->inputDispatcher.pointerCaptured(touch));
      f.event(PointerEvent::Type::Button, touch, 60.0, 70.0);
      TEST_CHECK(f.editor.m_drag.mode == DragMode::None);
      TEST_CHECK(!f.surface->inputDispatcher.pointerCaptured());
      TEST_CHECK(f.surface->sceneRebuildRequested && f.state() == moved);
      f.editor.prepareSceneReplacement(*f.surface);
      TEST_CHECK(f.state() == moved);
    }
    {
      Fixture f(profile);
      f.press(pen);
      f.event(PointerEvent::Type::Motion, pen, 60.0, 70.0);
      TEST_CHECK(f.state() != f.original);
      bool canceled = false;
      f.surface->views.at(f.original.id).bodyArea->setOnCancel([&] {
        canceled = true;
        TEST_CHECK(f.editor.m_drag.mode == DragMode::None);
        TEST_CHECK(f.state() == f.original);
      });
      f.editor.requestLayout();
      TEST_CHECK(f.surface->sceneRebuildRequested);
      f.editor.prepareSceneReplacement(*f.surface);
      TEST_CHECK(canceled && !f.surface->inputDispatcher.pointerCaptured());
      TEST_CHECK(f.state() == f.original && f.editor.m_drag.mode == DragMode::None);
      f.buildScene();
      // The old release must not mutate the snapshot or capture a new body.
      f.event(PointerEvent::Type::Button, pen, 30.0, 30.0);
      TEST_CHECK(f.state() == f.original && !f.surface->inputDispatcher.pointerCaptured());
      f.press({});
      f.event(PointerEvent::Type::Cancel, {}, 60.0, 70.0);
      TEST_CHECK(f.editor.m_drag.mode == DragMode::None && f.state() == f.original);
    }
    {
      Fixture f(profile);
      f.press(touch);
      f.event(PointerEvent::Type::Motion, touch, 60.0, 70.0);
      TEST_CHECK(f.state() != f.original);
      f.surface->inputDispatcher.cancelPointerCapture();
      // A missing owner must terminate the drag, not swallow input forever.
      f.event(PointerEvent::Type::Button, touch, 60.0, 70.0);
      TEST_CHECK(f.editor.m_drag.mode == DragMode::None && f.state() == f.original);
    }
    {
      Fixture f(profile);
      f.press(pen);
      f.event(PointerEvent::Type::Motion, pen, 60.0, 70.0);
      f.editor.onOutputChange();
      TEST_CHECK(f.editor.m_drag.mode == DragMode::None && f.state() == f.original);
      TEST_CHECK(!f.surface->inputDispatcher.pointerCaptured());
      f.buildScene();
      f.press(touch);
      f.event(PointerEvent::Type::Motion, touch, 60.0, 70.0);
      const auto saved = f.editor.close();
      TEST_CHECK(saved.widgets.front() == f.original);
    }
  }
};

int main() {
  DesktopWidgetsEditorDragTest::run(DesktopWidgetsEditorProfile::desktop());
  DesktopWidgetsEditorDragTest::run(DesktopWidgetsEditorProfile::lockscreen());
}

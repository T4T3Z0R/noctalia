#include "core/deferred_call.h"
#include "notification/notification_manager.h"
#include "render/scene/input_area.h"
#include "shell/notification/notification_toast.h"
#include "shell/wayland/layer_surface.h"
#include "tests/test_check.h"
#include "ui/controls/input.h"
#include "wayland/wayland_connection.h"

#include <linux/input-event-codes.h>
#include <memory>
#include <utility>

struct NotificationToastActionTest {
  using Instance = NotificationToast::Instance;

  struct Fixture {
    WaylandConnection connection;
    NotificationManager manager;
    std::unique_ptr<NotificationToast> toast = std::make_unique<NotificationToast>();
    uint32_t id = 0;
    Instance* instance = nullptr;
    int requests = 0;
    int actions = 0;
    int replies = 0;
    std::string action;
    std::string text;
    std::string token;

    Fixture() {
      toast->m_notifications = &manager;
      id = manager.addOrReplace(
          NotificationRequest{
              .appName = "toast-test",
              .summary = "original",
              .sender = ":1.42",
              .timeout = 0,
              .transient = true,
              .actions = {"default", "Open", "archive", "Archive", "inline-reply", "Reply"},
          }
      );
      // Keep history persistence out of the action-only deferred queue.
      TEST_CHECK(manager.history().empty());
      TEST_CHECK(DeferredCall::takePending().empty());
      NotificationToast::PopupEntry entry;
      entry.notificationId = id;
      toast->m_entries.push_back(std::move(entry));
      addInstance();
      manager.setActionInvokeCallback(
          [this](uint32_t invoked, const std::string& key, const std::string& activation, const std::string& sender) {
            TEST_CHECK(invoked == id && sender == ":1.42");
            ++actions;
            action = key;
            token = activation;
          }
      );
      manager.setReplyCallback(
          [this](uint32_t invoked, const std::string& reply, const std::string& activation, const std::string& sender) {
            TEST_CHECK(invoked == id && sender == ":1.42");
            ++replies;
            text = reply;
            token = activation;
          }
      );
    }

    void addInstance() {
      auto inst = std::make_unique<Instance>();
      // A real host, scene and dispatcher; the surface is not mapped. The
      // fake token requester below models reentrant Wayland event dispatch.
      inst->surface = std::make_unique<LayerSurface>(connection, LayerSurfaceConfig{});
      inst->sceneRoot = std::make_unique<Node>();
      inst->sceneRoot->setSize(100.0F, 100.0F);
      auto area = std::make_unique<InputArea>();
      area->setSize(100.0F, 100.0F);
      inst->cards.resize(1);
      inst->cards.front().cardNode = area.get();
      inst->sceneRoot->addChild(std::move(area));
      inst->inputDispatcher.setSceneRoot(inst->sceneRoot.get());
      instance = inst.get();
      toast->m_instances.push_back(std::move(inst));
    }

    void retire() {
      // The output-retirement path erases the owning instance, not just its card.
      toast->m_instances.clear();
      instance = nullptr;
    }

    void replace() {
      TEST_CHECK(
          manager.addOrReplace(
              NotificationRequest{
                  .replacesId = id,
                  .appName = "toast-test",
                  .summary = "replacement",
                  .sender = ":1.42",
                  .timeout = 0,
                  .transient = true,
                  .actions = {"default", "Open", "archive", "Archive", "inline-reply", "Reply"},
              }
          )
          == id
      );
    }

    void
    click(std::string key, std::optional<std::string> reply = std::nullopt, std::function<void()> duringToken = {}) {
      auto* area = static_cast<InputArea*>(instance->cards.front().cardNode);
      area->setOnClick([this, key = std::move(key), reply = std::move(reply),
                        duringToken = std::move(duringToken)](const InputArea::PointerData&) {
        toast->deferAction(*instance, id, key, reply, [this, duringToken](wl_surface*) {
          ++requests;
          if (duringToken) {
            duringToken();
          }
          return "fixture-token";
        });
      });
      toast->onPointerEvent(PointerEvent{.type = PointerEvent::Type::Enter, .sx = 20, .sy = 20});
      for (const bool pressed : {true, false}) {
        TEST_CHECK(toast->onPointerEvent(
            PointerEvent{
                .type = PointerEvent::Type::Button,
                .sx = 20,
                .sy = 20,
                .button = BTN_LEFT,
                .pressed = pressed,
            }
        ));
      }
      TEST_CHECK(requests == 0 && actions == 0 && replies == 0);
    }
  };

  static void drain(std::size_t expected = 1) {
    auto callbacks = DeferredCall::takePending();
    TEST_CHECK(callbacks.size() == expected);
    for (auto& callback : callbacks) {
      callback();
    }
  }

  static void run() {
    for (const std::string key : {"default", "archive", "inline-reply"}) {
      const auto reply = key == "inline-reply" ? std::optional<std::string>("copied reply") : std::nullopt;
      {
        Fixture f;
        f.click(key, reply);
        f.click(key, reply);
        drain(2);
        TEST_CHECK(f.requests == 1);
        TEST_CHECK(f.actions + f.replies == 1);
        TEST_CHECK(f.token == "fixture-token");
        if (reply) {
          TEST_CHECK(f.replies == 1 && f.text == *reply);
        } else {
          TEST_CHECK(f.actions == 1 && f.action == key);
        }
      }
      {
        Fixture f;
        f.click(key, reply);
        f.retire();
        f.addInstance(); // A replacement surface must not inherit a pending action.
        drain();
        TEST_CHECK(f.requests == 0 && f.actions == 0 && f.replies == 0);
      }
      {
        Fixture f;
        f.click(key, reply, [&f] { f.retire(); });
        drain();
        TEST_CHECK(f.requests == 1 && f.actions == 0 && f.replies == 0);
        TEST_CHECK(f.manager.all().size() == 1);
      }
      {
        Fixture f;
        f.click(key, reply, [&f] { f.replace(); });
        drain();
        TEST_CHECK(f.requests == 1 && f.actions == 0 && f.replies == 0);
      }
      {
        Fixture f;
        f.click(key, reply, [&f] { f.toast.reset(); });
        drain();
        TEST_CHECK(f.requests == 1 && f.actions == 0 && f.replies == 0);
      }
    }
    {
      Fixture f;
      f.click("default");
      f.toast.reset();
      drain();
      TEST_CHECK(f.requests == 0 && f.actions == 0);
    }
    {
      Fixture f;
      f.click("default");
      TEST_CHECK(f.manager.close(f.id, CloseReason::Expired));
      drain();
      TEST_CHECK(f.requests == 0 && f.actions == 0);
    }
    {
      Fixture f;
      f.click("default", std::nullopt, [&f] { TEST_CHECK(f.manager.close(f.id, CloseReason::Expired)); });
      drain();
      TEST_CHECK(f.requests == 1 && f.actions == 0);
    }
    {
      Fixture f;
      // Multiple outputs can have different drafts. Send must copy the
      // originating input's text, not the first input from another output.
      const auto setDraft = [](Instance& inst, const std::string& value) {
        auto input = std::make_unique<Input>();
        input->setValue(value);
        inst.cards.front().inlineReplyInput = input.get();
        inst.cards.front().cardNode->addChild(std::move(input));
      };
      setDraft(*f.instance, "other output");
      f.addInstance();
      setDraft(*f.instance, "clicked output");
      f.toast->submitInlineReply(*f.instance, f.id, {});
      f.instance->cards.front().inlineReplyInput->setValue("edited after click");
      TEST_CHECK(f.replies == 0);
      drain();
      TEST_CHECK(f.replies == 1 && f.text == "clicked output" && f.token.empty());
    }
  }
};

int main() { NotificationToastActionTest::run(); }

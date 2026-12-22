#include "core/timer_manager.h"
#include "render/scene/input_area.h"
#include "render/scene/input_dispatcher.h"
#include "render/scene/node.h"
#include "shell/auto_hide_pointer_presence.h"
#include "tablet-test-server-protocol.h"
#include "tests/test_check.h"
#include "wayland/wayland_connection.h"

#include <array>
#include <chrono>
#include <cstdlib>
#include <linux/input-event-codes.h>
#include <memory>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <utility>
#include <wayland-client.h>
#include <wayland-server.h>

namespace {
  using namespace std::chrono_literals;

  struct Scene {
    Node root;
    InputDispatcher input;
    InputArea* area;
    int clicks = 0;
    int releases = 0;
    int cancels = 0;
    int motions = 0;
    InputArea::PointerData click;
    InputArea::PointerData release;
    std::uint32_t cursorSerial = 0;

    Scene() {
      root.setSize(100, 100);
      auto child = std::make_unique<InputArea>();
      child->setSize(100, 100);
      child->setOnClick([this](const auto& data) {
        ++clicks;
        click = data;
      });
      child->setOnPress([this](const auto& data) {
        if (!data.pressed) {
          ++releases;
          release = data;
        }
      });
      child->setOnCancel([this] { ++cancels; });
      child->setOnMotion([this](const auto&) { ++motions; });
      area = static_cast<InputArea*>(root.addChild(std::move(child)));
      input.setSceneRoot(&root);
      input.setCursorShapeCallback([this](std::uint32_t serial, std::uint32_t) { cursorSerial = serial; });
    }

    void event(const PointerEvent& event) {
      const auto x = static_cast<float>(event.sx);
      const auto y = static_cast<float>(event.sy);
      switch (event.type) {
      case PointerEvent::Type::Enter:
        input.pointerEnter(x, y, event.serial, event.source);
        break;
      case PointerEvent::Type::Leave:
      case PointerEvent::Type::Cancel:
        input.pointerLeave(event.source);
        break;
      case PointerEvent::Type::Motion:
        input.pointerMotion(x, y, event.serial, event.source);
        break;
      case PointerEvent::Type::Button:
        input.pointerButton(x, y, event.button, event.pressed, event.serial, event.time, event.source);
        break;
      case PointerEvent::Type::Axis:
        break;
      }
    }
  };

  class Peer {
  public:
    explicit Peer(std::uint32_t seatVersion = 8) : m_seatVersion(seatVersion) {
      TEST_CHECK(m_server != nullptr);
      m_seat = addSeat();
      m_output = wl_global_create(m_server, &wl_output_interface, 1, this, bindOutput);
      TEST_CHECK(m_output != nullptr);
      TEST_CHECK(wl_global_create(m_server, &wl_compositor_interface, 1, this, bindCompositor));
      TEST_CHECK(wl_global_create(m_server, &zwp_tablet_manager_v2_interface, 1, this, bindTabletManager));
      int sockets[2];
      TEST_CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) == 0);
      TEST_CHECK(wl_client_create(m_server, sockets[0]) != nullptr);
      TEST_CHECK(setenv("WAYLAND_SOCKET", std::to_string(sockets[1]).c_str(), 1) == 0);
      {
        std::jthread server([this](const std::stop_token& stop) {
          while (!stop.stop_requested()) {
            serve(5);
          }
        });
        TEST_CHECK(connection.connect());
      }
      for (auto& surface : surfaces) {
        surface = wl_compositor_create_surface(connection.compositor());
      }
      pump();
      TEST_CHECK(m_surfaces[0] && m_surfaces[1] && m_pointer && m_touch && m_tools[0] && m_tools[1]);
      TEST_CHECK(connection.outputs().size() == 1);
      connection.registerSurfaceOutput(surfaces[1], connection.outputs().front().output);
    }

    ~Peer() {
      connection.setPointerEventCallback({});
      connection.setOutputLifecycleCallbacks({}, {});
      for (auto* surface : surfaces) {
        if (surface != nullptr) {
          wl_surface_destroy(surface);
        }
      }
      wl_display_destroy_clients(m_server);
      wl_display_destroy(m_server);
    }

    WaylandConnection connection;
    std::array<wl_surface*, 2> surfaces{};
    int tabletSeats = 0;
    int retiredTabletSeats = 0;

    void pump() {
      // Allow both registry events and the requests they generate to cross the socket.
      for (int i = 0; i < 3; ++i) {
        TEST_CHECK(wl_display_flush(connection.display()) >= 0);
        serve(0);
        pollfd fd{.fd = wl_display_get_fd(connection.display()), .events = POLLIN, .revents = 0};
        if (::poll(&fd, 1, 0) > 0) {
          TEST_CHECK(wl_display_dispatch(connection.display()) >= 0);
        }
      }
    }

    void mouseEnter(std::size_t surface, int x, bool endFrame = true) {
      wl_pointer_send_enter(m_pointer, 10, m_surfaces.at(surface), wl_fixed_from_int(x), wl_fixed_from_int(x));
      if (endFrame) {
        wl_pointer_send_frame(m_pointer);
      }
    }

    void mouseLeave(std::size_t surface, bool endFrame = true) {
      wl_pointer_send_leave(m_pointer, 11, m_surfaces.at(surface));
      if (endFrame) {
        wl_pointer_send_frame(m_pointer);
      }
    }

    void mouseButton(std::uint32_t serial, bool pressed, bool endFrame = true) {
      wl_pointer_send_button(m_pointer, serial, serial, BTN_LEFT, pressed);
      if (endFrame) {
        wl_pointer_send_frame(m_pointer);
      }
    }

    void mouseMotion(int x) {
      wl_pointer_send_motion(m_pointer, 13, wl_fixed_from_int(x), wl_fixed_from_int(x));
      wl_pointer_send_frame(m_pointer);
    }

    void touchDown(std::size_t surface, bool endFrame = true) {
      wl_touch_send_down(m_touch, 20, 20, m_surfaces.at(surface), 0, wl_fixed_from_int(30), wl_fixed_from_int(30));
      if (endFrame) {
        wl_touch_send_frame(m_touch);
      }
    }

    void touchUp() {
      wl_touch_send_up(m_touch, 21, 21, 0);
      wl_touch_send_frame(m_touch);
    }

    void keyboardEnter(std::size_t surface) {
      wl_array keys;
      wl_array_init(&keys);
      wl_keyboard_send_enter(m_keyboard, 25, m_surfaces.at(surface), &keys);
    }

    void proximityIn(std::size_t tool, std::size_t surface, std::uint32_t serial) {
      zwp_tablet_tool_v2_send_proximity_in(m_tools.at(tool), serial, m_tablet, m_surfaces.at(surface));
    }

    void motion(std::size_t tool, int x) {
      zwp_tablet_tool_v2_send_motion(m_tools.at(tool), wl_fixed_from_int(x), wl_fixed_from_int(x));
    }

    void down(std::size_t tool, std::uint32_t serial) { zwp_tablet_tool_v2_send_down(m_tools.at(tool), serial); }
    void up(std::size_t tool) { zwp_tablet_tool_v2_send_up(m_tools.at(tool)); }
    void out(std::size_t tool) { zwp_tablet_tool_v2_send_proximity_out(m_tools.at(tool)); }
    void frame(std::size_t tool) { zwp_tablet_tool_v2_send_frame(m_tools.at(tool), 100); }
    void removeTool(std::size_t tool) { zwp_tablet_tool_v2_send_removed(m_tools.at(tool)); }

    void replaceSeat() {
      auto* old = m_seat;
      m_seat = addSeat();
      pump();
      wl_global_destroy(old);
      pump();
    }

    void setInputCapabilities(bool enabled) {
      wl_seat_send_capabilities(m_seatResource, enabled ? allCapabilities : 0);
      pump();
    }

    void destroySurface(std::size_t index) {
      auto*& surface = surfaces.at(index);
      connection.unregisterSurface(surface);
      wl_surface_destroy(surface);
      surface = nullptr;
    }

    enum InputDevice { Pointer, Touch, Keyboard, InputDeviceCount };
    std::array<int, InputDeviceCount> liveInputs{};
    std::array<int, InputDeviceCount> releasedInputs{};

    void removeOutput() {
      wl_global_destroy(m_output);
      m_output = nullptr;
      pump();
    }

  private:
    static constexpr std::uint32_t allCapabilities =
        WL_SEAT_CAPABILITY_POINTER | WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD;

    static Peer& owner(wl_resource* resource) { return *static_cast<Peer*>(wl_resource_get_user_data(resource)); }
    static void destroy(wl_client*, wl_resource* resource) { wl_resource_destroy(resource); }

    template <InputDevice Device> static void releaseInput(wl_client*, wl_resource* resource) {
      auto& self = owner(resource);
      ++self.releasedInputs[Device];
      --self.liveInputs[Device];
      wl_resource_destroy(resource);
    }

    void serve(int timeout) {
      TEST_CHECK(wl_event_loop_dispatch(wl_display_get_event_loop(m_server), timeout) >= 0);
      wl_display_flush_clients(m_server);
    }

    wl_global* addSeat() {
      auto* seat = wl_global_create(m_server, &wl_seat_interface, m_seatVersion, this, bindSeat);
      TEST_CHECK(seat != nullptr);
      return seat;
    }

    static void bindCompositor(wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
      static const struct wl_compositor_interface implementation{
          .create_surface = [](wl_client* client, wl_resource* resource, std::uint32_t id) {
            auto& self = owner(resource);
            static const struct wl_surface_interface surfaceImpl{.destroy = destroy};
            auto* surface = wl_resource_create(client, &wl_surface_interface, 1, id);
            wl_resource_set_implementation(surface, &surfaceImpl, &self, nullptr);
            self.m_surfaces.at(self.m_createdSurfaces++) = surface;
          },
      };
      wl_resource_set_implementation(
          wl_resource_create(client, &wl_compositor_interface, 1, id), &implementation, data, nullptr
      );
    }

    static void bindOutput(wl_client* client, void*, std::uint32_t, std::uint32_t id) {
      auto* output = wl_resource_create(client, &wl_output_interface, 1, id);
      wl_output_send_mode(output, WL_OUTPUT_MODE_CURRENT, 100, 100, 60000);
    }

    static void bindSeat(wl_client* client, void* data, std::uint32_t version, std::uint32_t id) {
      static const struct wl_seat_interface implementation{
          .get_pointer =
              [](wl_client* client, wl_resource* resource, std::uint32_t id) {
                auto& self = owner(resource);
                self.m_pointer =
                    wl_resource_create(client, &wl_pointer_interface, wl_resource_get_version(resource), id);
                static const struct wl_pointer_interface pointerImpl{.release = releaseInput<Pointer>};
                wl_resource_set_implementation(self.m_pointer, &pointerImpl, &self, nullptr);
                ++self.liveInputs[Pointer];
              },
          .get_keyboard =
              [](wl_client* client, wl_resource* resource, std::uint32_t id) {
                auto& self = owner(resource);
                self.m_keyboard =
                    wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(resource), id);
                static const struct wl_keyboard_interface keyboardImpl{.release = releaseInput<Keyboard>};
                wl_resource_set_implementation(self.m_keyboard, &keyboardImpl, &self, nullptr);
                ++self.liveInputs[Keyboard];
              },
          .get_touch =
              [](wl_client* client, wl_resource* resource, std::uint32_t id) {
                auto& self = owner(resource);
                self.m_touch = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(resource), id);
                static const struct wl_touch_interface touchImpl{.release = releaseInput<Touch>};
                wl_resource_set_implementation(self.m_touch, &touchImpl, &self, nullptr);
                ++self.liveInputs[Touch];
              },
          .release = destroy,
      };
      auto* seat = wl_resource_create(client, &wl_seat_interface, static_cast<int>(version), id);
      wl_resource_set_implementation(seat, &implementation, data, nullptr);
      owner(seat).m_seatResource = seat;
      wl_seat_send_capabilities(seat, allCapabilities);
    }

    static void bindTabletManager(wl_client* client, void* data, std::uint32_t, std::uint32_t id) {
      static const struct zwp_tablet_manager_v2_interface implementation{
          .get_tablet_seat =
              [](wl_client* client, wl_resource* manager, std::uint32_t id, wl_resource* seat) {
                auto& self = owner(manager);
                TEST_CHECK(seat != nullptr && &owner(seat) == &self);
                static const struct zwp_tablet_seat_v2_interface seatImpl{
                    .destroy = [](wl_client* client, wl_resource* resource) {
                      ++owner(resource).retiredTabletSeats;
                      destroy(client, resource);
                    },
                };
                static const struct zwp_tablet_v2_interface tabletImpl{.destroy = destroy};
                static const struct zwp_tablet_tool_v2_interface toolImpl{.destroy = destroy};
                auto* tabletSeat = wl_resource_create(client, &zwp_tablet_seat_v2_interface, 1, id);
                wl_resource_set_implementation(tabletSeat, &seatImpl, &self, nullptr);
                ++self.tabletSeats;
                self.m_tablet = wl_resource_create(client, &zwp_tablet_v2_interface, 1, 0);
                wl_resource_set_implementation(self.m_tablet, &tabletImpl, &self, nullptr);
                zwp_tablet_seat_v2_send_tablet_added(tabletSeat, self.m_tablet);
                for (auto& tool : self.m_tools) {
                  tool = wl_resource_create(client, &zwp_tablet_tool_v2_interface, 1, 0);
                  wl_resource_set_implementation(tool, &toolImpl, &self, nullptr);
                  zwp_tablet_seat_v2_send_tool_added(tabletSeat, tool);
                }
              },
          .destroy = destroy,
      };
      wl_resource_set_implementation(
          wl_resource_create(client, &zwp_tablet_manager_v2_interface, 1, id), &implementation, data, nullptr
      );
    }

    wl_display* m_server = wl_display_create();
    std::uint32_t m_seatVersion;
    wl_global* m_seat = nullptr;
    wl_global* m_output = nullptr;
    wl_resource* m_seatResource = nullptr;
    wl_resource* m_pointer = nullptr;
    wl_resource* m_touch = nullptr;
    wl_resource* m_keyboard = nullptr;
    wl_resource* m_tablet = nullptr;
    std::array<wl_resource*, 2> m_surfaces{};
    std::array<wl_resource*, 2> m_tools{};
    std::size_t m_createdSurfaces = 0;
  };
} // namespace

static void testTabletInput() {
  Peer peer;
  std::array<Scene, 2> scenes;
  auto& first = scenes[0];
  auto& second = scenes[1];
  peer.connection.setPointerEventCallback([&](const PointerEvent& event) {
    for (std::size_t i = 0; i < scenes.size(); ++i) {
      if (event.targets(peer.surfaces[i])) {
        scenes[i].event(event);
      }
    }
  });

  // The mouse stays on A as the pen operates B. Both releases use the initiating press data.
  peer.mouseEnter(0, 12);
  peer.mouseButton(12, true);
  peer.proximityIn(0, 1, 30);
  peer.motion(0, 54);
  peer.down(0, 31);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(first.input.pointerCaptured() && second.input.pointerCaptured());
  TEST_CHECK(peer.connection.lastPointerSurface() == peer.surfaces[0]);
  TEST_CHECK(peer.connection.lastPointerX() == 12 && peer.connection.pointerEnterSerial() == 10);
  TEST_CHECK(first.cursorSerial == 10 && second.cursorSerial == 0);
  peer.mouseMotion(16);
  peer.mouseButton(13, false);
  peer.up(0);
  peer.out(0);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(first.clicks == 1 && first.click.sceneX == 12 && first.click.serial == 12);
  TEST_CHECK(first.release.sceneX == 16 && first.release.serial == 13);
  TEST_CHECK(second.clicks == 1 && second.click.sceneX == 54 && second.click.serial == 31);
  TEST_CHECK(second.release.serial == 31);

  // Touch retains its own coordinates and completes its drag while tablet motion is present.
  peer.touchDown(0);
  peer.proximityIn(0, 0, 32);
  peer.motion(0, 60);
  peer.down(0, 33);
  peer.frame(0);
  peer.up(0);
  peer.out(0);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(first.input.pointerCaptured() && first.cancels == 0 && first.clicks == 1);
  peer.touchUp();
  peer.pump();
  TEST_CHECK(first.clicks == 2 && first.click.sceneX == 30 && first.click.serial == 20);
  TEST_CHECK(first.release.sceneX == 30 && first.release.serial == 21);

  // Two tools in proximity on one surface, with mouse hover leaving during the first tool's drag.
  peer.proximityIn(0, 0, 40);
  peer.motion(0, 25);
  peer.down(0, 41);
  peer.frame(0);
  peer.pump();
  const auto motions = first.motions;
  peer.mouseLeave(0);
  peer.proximityIn(1, 0, 42);
  peer.motion(1, 85);
  peer.down(1, 43);
  peer.frame(1);
  peer.out(1);
  peer.pump();
  TEST_CHECK(first.motions == motions && first.area->pressed() && first.cancels == 0);
  peer.motion(0, 28);
  peer.frame(0);
  peer.up(0);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(first.clicks == 3 && first.click.serial == 41);
  TEST_CHECK(peer.connection.lastInputSerial() == 41);

  // Active-tip proximity loss cancels immediately, even without the final frame.
  peer.down(0, 44);
  peer.frame(0);
  peer.pump();
  peer.out(0);
  peer.pump();
  TEST_CHECK(first.cancels == 1 && !first.area->pressed() && first.clicks == 3 && first.releases == 3);
  TEST_CHECK(peer.connection.lastInputSerial() == 0);

  // New proximity without coordinates cannot use the last position or create a ghost click.
  peer.proximityIn(0, 0, 50);
  peer.down(0, 51);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(!first.input.pointerCaptured() && peer.connection.lastInputSerial() == 0);
  peer.motion(0, 42);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(first.input.pointerCaptured());
  peer.up(0);
  peer.out(0);
  peer.removeTool(0); // Retire a tool while its final up/leave frame is pending.
  peer.pump();
  TEST_CHECK(first.cancels == 2 && first.clicks == 3 && first.releases == 3);

  // A clean-looking proximity-out with an undelivered release also times out as cancellation.
  peer.proximityIn(1, 0, 60);
  peer.motion(1, 20);
  peer.down(1, 61);
  peer.frame(1);
  peer.pump();
  peer.up(1);
  peer.out(1);
  peer.pump();
  std::this_thread::sleep_for(120ms);
  TimerManager::instance().tick();
  TEST_CHECK(first.cancels == 3 && first.clicks == 3 && first.releases == 3);
  peer.frame(1); // A late frame cannot replay the discarded release.
  peer.pump();
  TEST_CHECK(first.clicks == 3 && first.releases == 3);

  // Replacing the selected seat retires the prior tablet seat and rebinds input.
  peer.proximityIn(1, 1, 70);
  peer.motion(1, 20);
  peer.down(1, 71);
  peer.frame(1);
  peer.pump();
  peer.replaceSeat();
  TEST_CHECK(peer.tabletSeats == 2 && peer.retiredTabletSeats == 1);
  TEST_CHECK(second.cancels == 1 && !second.input.pointerCaptured() && second.clicks == 1);

  // Output removal cancels before teardown, which unregisters the surface.
  peer.connection.setOutputLifecycleCallbacks({}, [&](wl_output*) {
    peer.connection.unregisterSurface(peer.surfaces[1]);
    wl_surface_destroy(peer.surfaces[1]);
    peer.surfaces[1] = nullptr;
  });
  peer.proximityIn(0, 1, 80);
  peer.motion(0, 20);
  peer.down(0, 81);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(second.input.pointerCaptured() && peer.connection.lastPointerOutput() != nullptr);
  peer.up(0);
  peer.removeOutput();
  TEST_CHECK(second.cancels == 2 && !second.input.pointerCaptured());
  TEST_CHECK(peer.connection.lastPointerOutput() == nullptr && peer.connection.lastInputSerial() == 0);
  peer.frame(0);
  peer.pump();
  TEST_CHECK(second.clicks == 1 && second.releases == 1);

  // A host can destroy its surface with the output still present. Scene teardown cancels
  // the capture, and unregistering the surface discards the tool's unfinished frame.
  peer.proximityIn(1, 0, 90);
  peer.motion(1, 30);
  peer.down(1, 91);
  peer.frame(1);
  peer.pump();
  TEST_CHECK(first.input.pointerCaptured());
  first.input.setSceneRoot(nullptr);
  peer.up(1);
  peer.pump();
  peer.connection.unregisterSurface(peer.surfaces[0]);
  wl_surface_destroy(peer.surfaces[0]);
  peer.surfaces[0] = nullptr;
  peer.frame(1);
  peer.pump();
  TEST_CHECK(first.cancels == 4 && first.clicks == 3 && first.releases == 3);
  TEST_CHECK(peer.connection.currentPointingEvent().surface == nullptr && peer.connection.lastInputSerial() == 0);
}

namespace {
  void testIncompleteTabletRelease() {
    Peer peer;
    Scene scene;
    AutoHidePointerPresence presence;
    peer.connection.setPointerEventCallback([&](const PointerEvent& event) {
      if (event.type == PointerEvent::Type::Enter) {
        presence.enter(event.source);
      } else if (event.type == PointerEvent::Type::Leave || event.type == PointerEvent::Type::Cancel) {
        presence.leave(event.source);
      }
      scene.event(event);
    });
    peer.proximityIn(0, 0, 100);
    peer.motion(0, 24);
    peer.down(0, 101);
    peer.frame(0);
    peer.pump();
    TEST_CHECK(scene.input.pointerCaptured());
    TEST_CHECK(presence.active());

    peer.motion(0, 65);
    peer.up(0);
    peer.pump();
    std::this_thread::sleep_for(120ms);
    TimerManager::instance().tick();
    TEST_CHECK(scene.cancels == 1 && scene.releases == 0 && scene.clicks == 0);
    TEST_CHECK(!scene.input.pointerCaptured() && peer.connection.lastInputSerial() == 0);
    TEST_CHECK(!presence.active());

    peer.frame(0);
    peer.pump();
    TEST_CHECK(scene.releases == 0 && scene.clicks == 0);
    TEST_CHECK(!presence.active());

    // No new proximity-in or motion is needed for a stationary subsequent contact.
    peer.down(0, 102);
    peer.frame(0);
    peer.pump();
    TEST_CHECK(scene.input.pointerCaptured());
    TEST_CHECK(presence.active());
    peer.up(0);
    peer.pump();
    peer.frame(0);
    std::this_thread::sleep_for(120ms);
    // The main loop dispatches readable Wayland frames before expired timers.
    peer.pump();
    TimerManager::instance().tick();
    TEST_CHECK(scene.cancels == 1 && scene.releases == 1 && scene.clicks == 1);
    TEST_CHECK(scene.click.sceneX == 24 && scene.release.sceneX == 24 && scene.release.serial == 102);

    // A second interrupted contact can recover through motion alone.
    peer.down(0, 103);
    peer.frame(0);
    peer.pump();
    peer.up(0);
    peer.pump();
    std::this_thread::sleep_for(120ms);
    TimerManager::instance().tick();
    TEST_CHECK(!presence.active());

    peer.motion(0, 40);
    peer.frame(0);
    peer.pump();
    TEST_CHECK(presence.active());
    TEST_CHECK(scene.clicks == 1 && scene.releases == 1);
    TEST_CHECK(peer.connection.lastInputSerial() == 0);

    // Departure of one tool must not remove another tool's presence.
    peer.proximityIn(1, 0, 104);
    peer.motion(1, 50);
    peer.frame(1);
    peer.pump();
    peer.out(0);
    peer.frame(0);
    peer.pump();
    TEST_CHECK(presence.active());
    peer.out(1);
    peer.frame(1);
    peer.pump();
    TEST_CHECK(!presence.active());
  }

  void testFrameInvalidation(PointerSource::Kind source, bool retireSeat) {
    Peer peer;
    int entered = 0;
    int buttons = 0;
    int cancels = 0;
    bool invalidate = true;
    peer.connection.setPointerEventCallback([&](const PointerEvent& event) {
      if (event.type == PointerEvent::Type::Button) {
        ++buttons;
      } else if (event.type == PointerEvent::Type::Cancel) {
        ++cancels;
      } else if (event.type == PointerEvent::Type::Enter) {
        ++entered;
        if (std::exchange(invalidate, false)) {
          if (retireSeat) {
            peer.replaceSeat();
          } else {
            peer.destroySurface(0);
          }
        }
      }
    });
    switch (source) {
    case PointerSource::Kind::Touch:
      peer.touchDown(0, false);
      peer.touchUp();
      break;
    case PointerSource::Kind::Mouse:
      peer.mouseEnter(0, 20, false);
      peer.mouseButton(102, true);
      break;
    case PointerSource::Kind::Tablet:
      peer.proximityIn(0, 0, 101);
      peer.motion(0, 20);
      peer.down(0, 102);
      peer.frame(0);
      break;
    }
    peer.pump();
    TEST_CHECK(entered == 1 && buttons == 0 && cancels == (retireSeat ? 1 : 0));
    TEST_CHECK(peer.connection.currentPointingEvent().surface == nullptr && peer.connection.lastInputSerial() == 0);

    switch (source) {
    case PointerSource::Kind::Touch:
      peer.touchDown(1);
      break;
    case PointerSource::Kind::Mouse:
      peer.mouseEnter(1, 30);
      peer.mouseButton(103, true);
      break;
    case PointerSource::Kind::Tablet:
      peer.proximityIn(0, 1, 103);
      peer.motion(0, 30);
      peer.down(0, 104);
      peer.frame(0);
      break;
    }
    peer.pump();
    TEST_CHECK(entered == 2 && buttons == 1);
    TEST_CHECK(peer.connection.currentPointingEvent().surface == peer.surfaces[1]);
  }

  void testFrameAcrossSurfaces() {
    Peer peer;
    int entered = 0;
    int buttons = 0;
    peer.connection.setPointerEventCallback([&](const PointerEvent& event) {
      if (event.type == PointerEvent::Type::Enter) {
        ++entered;
        if (event.surface == peer.surfaces[0]) {
          peer.destroySurface(0);
        }
      } else if (event.type == PointerEvent::Type::Button) {
        ++buttons;
        TEST_CHECK(event.surface == peer.surfaces[1]);
      }
    });
    peer.mouseEnter(0, 20, false);
    peer.mouseLeave(0, false);
    peer.mouseEnter(1, 35, false);
    peer.mouseButton(105, true);
    peer.pump();
    TEST_CHECK(entered == 2 && buttons == 1 && peer.connection.lastInputSerial() == 105);
  }

  void testSeatResources() {
    Peer peer;
    const std::array ones{1, 1, 1};
    TEST_CHECK(peer.liveInputs == ones);
    for (int i = 1; i <= 3; ++i) {
      peer.replaceSeat();
      const std::array released{i, i, i};
      TEST_CHECK(peer.releasedInputs == released && peer.liveInputs == ones);
      TEST_CHECK(peer.tabletSeats == i + 1 && peer.retiredTabletSeats == i);
    }

    peer.keyboardEnter(0);
    peer.pump();
    TEST_CHECK(peer.connection.lastKeyboardSurface() == peer.surfaces[0] && peer.connection.lastInputSerial() == 25);
    peer.setInputCapabilities(false);
    const std::array zeros{0, 0, 0};
    const std::array released{4, 4, 4};
    TEST_CHECK(peer.releasedInputs == released && peer.liveInputs == zeros);
    TEST_CHECK(peer.connection.lastKeyboardSurface() == nullptr && peer.connection.lastInputSerial() == 0);
    peer.setInputCapabilities(true);
    TEST_CHECK(peer.liveInputs == ones);
  }

  void testLegacySeatResources() {
    Peer peer(2);
    peer.keyboardEnter(0);
    peer.pump();
    peer.setInputCapabilities(false);
    const std::array zeros{0, 0, 0};
    const std::array ones{1, 1, 1};
    // Older resource versions have no release request; local proxies still retire.
    TEST_CHECK(peer.releasedInputs == zeros && peer.liveInputs == ones);
    TEST_CHECK(
        wl_display_get_error(peer.connection.display()) == 0 && peer.connection.lastKeyboardSurface() == nullptr
    );
  }

  void testPointingContext() {
    Peer peer;
    int released = 0;
    PointerEvent release;
    peer.connection.setPointerEventCallback([&](const PointerEvent& event) {
      if (event.type == PointerEvent::Type::Button && !event.pressed) {
        ++released;
        release = event;
        const auto pointing = peer.connection.currentPointingEvent();
        TEST_CHECK(pointing.surface == event.surface && pointing.sx == event.sx);
        TEST_CHECK(peer.connection.activationInputSurface() == event.surface);
        TEST_CHECK(peer.connection.lastInputSerial() == event.serial);
        TEST_CHECK(peer.connection.canUsePointingRelease(event));
      }
    });
    peer.mouseEnter(0, 18);
    peer.touchDown(1);
    peer.touchUp();
    peer.pump();
    const auto mouse = peer.connection.currentPointingEvent();
    TEST_CHECK(mouse.surface == peer.surfaces[0] && mouse.sx == 18 && mouse.source.isMouse());
    TEST_CHECK(peer.connection.activationInputSurface() == nullptr && peer.connection.lastInputSerial() == 21);
    const auto touchRelease = release;
    TEST_CHECK(peer.connection.canUsePointingRelease(touchRelease));

    peer.mouseButton(26, false, false);
    peer.mouseLeave(0);
    peer.pump();
    TEST_CHECK(peer.connection.currentPointingEvent().surface == nullptr);
    TEST_CHECK(peer.connection.activationInputSurface() == nullptr && peer.connection.lastInputSerial() == 26);
    TEST_CHECK(!peer.connection.canUsePointingRelease(touchRelease));
    TEST_CHECK(!peer.connection.canUsePointingRelease(release));

    peer.proximityIn(0, 1, 31);
    peer.motion(0, 29);
    peer.down(0, 32);
    peer.frame(0);
    peer.up(0);
    peer.out(0);
    peer.frame(0);
    peer.pump();
    TEST_CHECK(peer.connection.currentPointingEvent().surface == nullptr);
    TEST_CHECK(peer.connection.activationInputSurface() == nullptr && peer.connection.lastInputSerial() == 32);
    const auto penRelease = release;
    TEST_CHECK(peer.connection.canUsePointingRelease(penRelease));
    TEST_CHECK(released == 3);

    peer.proximityIn(0, 1, 33);
    peer.motion(0, 29);
    peer.down(0, 34);
    peer.frame(0);
    peer.out(0);
    peer.pump();
    TEST_CHECK(released == 3 && !peer.connection.canUsePointingRelease(penRelease));

    peer.proximityIn(1, 1, 35);
    peer.motion(1, 29);
    peer.down(1, 36);
    peer.frame(1);
    peer.up(1);
    peer.out(1);
    peer.frame(1);
    peer.pump();
    TEST_CHECK(released == 4 && peer.connection.canUsePointingRelease(release));
    peer.removeTool(1);
    peer.pump();
    TEST_CHECK(!peer.connection.canUsePointingRelease(release));

    peer.touchDown(1);
    peer.touchUp();
    peer.pump();
    TEST_CHECK(released == 5 && peer.connection.canUsePointingRelease(release));
    peer.destroySurface(1);
    TEST_CHECK(!peer.connection.canUsePointingRelease(release));
  }
} // namespace

int main() {
  testTabletInput();
  testIncompleteTabletRelease();
  for (const auto source : {PointerSource::Kind::Mouse, PointerSource::Kind::Touch, PointerSource::Kind::Tablet}) {
    testFrameInvalidation(source, false);
    testFrameInvalidation(source, true);
  }
  testFrameAcrossSurfaces();
  testSeatResources();
  testLegacySeatResources();
  testPointingContext();
}

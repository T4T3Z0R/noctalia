#include "shell/auto_hide_pointer_presence.h"
#include "tests/test_check.h"

int main() {
  AutoHidePointerPresence presence;
  const PointerSource touch{PointerSource::Kind::Touch};
  int penKey = 0;
  int otherKey = 0;
  const PointerSource pen{PointerSource::Kind::Tablet, reinterpret_cast<zwp_tablet_tool_v2*>(&penKey)};
  const PointerSource other{PointerSource::Kind::Tablet, reinterpret_cast<zwp_tablet_tool_v2*>(&otherKey)};

  TEST_CHECK(!presence.active());
  presence.enter({});
  TEST_CHECK(!presence.active());
  presence.enter(touch);
  presence.enter(touch);
  TEST_CHECK(presence.active());
  presence.leave(touch);
  TEST_CHECK(!presence.active());
  presence.enter(pen);
  presence.enter(other);
  presence.enter(touch);
  presence.leave({});
  presence.leave(other);
  presence.leave(other);
  presence.leave(touch);
  TEST_CHECK(presence.active());
  presence.leave(pen);
  TEST_CHECK(!presence.active());
  presence.enter(touch);
  presence.enter(other);
  presence.clear();
  TEST_CHECK(!presence.active());
}

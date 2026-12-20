#include "core/deferred_call.h"
#include "shell/lockscreen/lock_screen.h"
#include "tests/test_check.h"

#include <chrono>
#include <cstdlib>
#include <memory>
#include <thread>

using namespace std::chrono_literals;

struct LockScreenAuthenticationTest {
  static void begin(LockScreen& screen, const char* password, std::chrono::milliseconds timeout = 3s) {
    screen.m_locked = true;
    screen.m_password = password;
    screen.tryAuthenticate(timeout);
    TEST_CHECK(screen.m_authenticating);
  }

  static void drain() {
    auto callbacks = DeferredCall::takePending();
    TEST_CHECK(callbacks.size() == 1);
    for (auto& callback : callbacks) {
      callback();
    }
  }

  static void run() {
    TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "normal", 1) == 0);
    {
      auto screen = std::make_unique<LockScreen>();
      TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "no-reply", 1) == 0);
      const auto start = std::chrono::steady_clock::now();
      begin(*screen, "fixture-password", 300ms);
      screen->m_authWorker.join();
      TEST_CHECK(std::chrono::steady_clock::now() - start >= 300ms);
      drain();
      TEST_CHECK(!screen->m_authenticating && screen->m_locked && screen->m_statusIsError);
      TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "normal", 1) == 0);
      begin(*screen, "wrong-password");
      screen->m_authWorker.join();
      drain();
      TEST_CHECK(!screen->m_authenticating && screen->m_locked && screen->m_statusIsError);
      // A completed result must not reach a destroyed lockscreen.
      begin(*screen, "fixture-password");
      screen->m_authWorker.join();
      screen.reset();
      drain();
    }
    {
      LockScreen screen;
      begin(screen, "fixture-password");
      screen.m_authWorker.join();
      screen.invalidatePendingAuthentication();
      drain();
      TEST_CHECK(screen.m_locked && !screen.m_unlocking && !screen.m_authenticating);
    }
    TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "no-reply", 1) == 0);
    auto screen = std::make_unique<LockScreen>();
    begin(*screen, "fixture-password", 30s);
    std::this_thread::sleep_for(100ms);
    const auto start = std::chrono::steady_clock::now();
    screen.reset();
    TEST_CHECK(std::chrono::steady_clock::now() - start < 3s);
    drain();
  }
};

int main(int argc, char** argv) {
  TEST_CHECK(argc == 2);
  TEST_CHECK(argv[1][0] == '/');
  TEST_CHECK(::setenv("NOCTALIA_PAM_HELPER_PATH", argv[1], 1) == 0);
  LockScreenAuthenticationTest::run();
}

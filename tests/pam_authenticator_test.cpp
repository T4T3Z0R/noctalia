#include "auth/pam_authenticator.h"
#include "auth/pam_helper_protocol.h"
#include "tests/test_check.h"

#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <string>
#include <sys/wait.h>
#include <thread>

using namespace std::chrono_literals;

namespace {
  const PamAuthenticator::Messages kMessages{
      .startFailed = "start failed", .userUnavailable = "user unavailable", .authenticationFailed = "retry"};

  void noChildren() {
    int status = 0;
    TEST_CHECK(::waitpid(-1, &status, WNOHANG) == -1 && errno == ECHILD);
  }
} // namespace

int main(int argc, char** argv) {
  TEST_CHECK(argc == 2);
  TEST_CHECK(argv[1][0] == '/');
  TEST_CHECK(::setenv("NOCTALIA_PAM_HELPER_PATH", argv[1], 1) == 0);
  const PamAuthenticator auth;
  for (const char* mode : {"no-read", "no-reply", "partial-reply", "reply-no-exit"}) {
    TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", mode, 1) == 0);
    const std::string password = std::string_view(mode) == "no-read"
        ? std::string(pam_helper::kMaxPasswordBytes, 'x')
        : "fixture-password";
    const auto start = std::chrono::steady_clock::now();
    const auto result = auth.authenticateCurrentUser(password, kMessages, {}, 300ms);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    TEST_CHECK(!result.success && result.message == kMessages.authenticationFailed);
    TEST_CHECK(elapsed >= 300ms && elapsed < 3s);
    noChildren();
    TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "normal", 1) == 0);
    TEST_CHECK(auth.authenticateCurrentUser("fixture-password", kMessages, {}, 3s).success);
    noChildren();
  }
  for (const char* mode : {"wrong-version", "wrong-exit", "close-input"}) {
    TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", mode, 1) == 0);
    const std::string password = std::string_view(mode) == "close-input"
        ? std::string(pam_helper::kMaxPasswordBytes, 'x')
        : "fixture-password";
    TEST_CHECK(!auth.authenticateCurrentUser(password, kMessages, {}, 3s).success);
    noChildren();
  }
  TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "normal", 1) == 0);
  TEST_CHECK(!auth.authenticateCurrentUser("wrong-password", kMessages, {}, 3s).success);
  noChildren();
  TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "no-reply", 1) == 0);
  const auto start = std::chrono::steady_clock::now();
  std::stop_source stop;
  std::jthread canceller([&stop] {
    std::this_thread::sleep_for(100ms);
    stop.request_stop();
  });
  TEST_CHECK(!auth.authenticateCurrentUser("fixture-password", kMessages, stop.get_token(), 30s).success);
  TEST_CHECK(std::chrono::steady_clock::now() - start < 3s);
  noChildren();
  TEST_CHECK(::setenv("NOCTALIA_TEST_PAM_SCENARIO", "normal", 1) == 0);
  TEST_CHECK(auth.authenticateCurrentUser("fixture-password", kMessages, {}, 3s).success);
  noChildren();
}

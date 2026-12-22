#include "auth/pam_helper_protocol.h"

#include <cstdlib>
#include <string>
#include <string_view>

namespace {
  [[noreturn]] void stall() {
    for (;;) {
      ::pause();
    }
  }
} // namespace

int main() {
  const char* scenario = std::getenv("NOCTALIA_TEST_PAM_SCENARIO");
  const std::string_view mode = scenario != nullptr ? scenario : "";
  if (mode == "no-read") {
    stall();
  }
  if (mode == "close-input") {
    return pam_helper::kExitProtocolError;
  }
  std::uint8_t version = 0;
  std::uint32_t length = 0;
  if (!pam_helper::readAll(STDIN_FILENO, &version, sizeof(version))
      || version != pam_helper::kProtocolVersion
      || !pam_helper::readAll(STDIN_FILENO, &length, sizeof(length))
      || length > pam_helper::kMaxPasswordBytes) {
    return pam_helper::kExitProtocolError;
  }
  std::string password(length, '\0');
  if (!pam_helper::readAll(STDIN_FILENO, password.data(), password.size())) {
    return pam_helper::kExitProtocolError;
  }
  if (mode == "no-reply") {
    stall();
  }
  const std::uint8_t replyVersion = mode == "wrong-version" ? 2 : pam_helper::kProtocolVersion;
  if (!pam_helper::writeAll(STDOUT_FILENO, &replyVersion, sizeof(replyVersion))) {
    return pam_helper::kExitProtocolError;
  }
  if (mode == "wrong-version") {
    return pam_helper::kExitProtocolError;
  }
  if (mode == "partial-reply") {
    stall();
  }
  const bool success = password == "fixture-password";
  const auto status = static_cast<std::uint8_t>(success ? pam_helper::Status::Success : pam_helper::Status::Failed);
  const std::int32_t pamRc = success ? 0 : 7;
  if (!pam_helper::writeAll(STDOUT_FILENO, &status, sizeof(status))
      || !pam_helper::writeAll(STDOUT_FILENO, &pamRc, sizeof(pamRc))) {
    return pam_helper::kExitProtocolError;
  }
  if (mode == "reply-no-exit") {
    stall();
  }
  if (mode == "wrong-exit") {
    return pam_helper::kExitFailure;
  }
  return success ? pam_helper::kExitSuccess : pam_helper::kExitFailure;
}

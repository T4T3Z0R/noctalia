#pragma once

#include <chrono>
#include <stop_token>
#include <string>
#include <string_view>

class PamAuthenticator {
public:
  struct [[nodiscard]] Result {
    bool success = false;
    std::string message;
  };

  // Pre-translated texts: authentication runs off the main thread.
  struct Messages {
    std::string startFailed;
    std::string userUnavailable;
    std::string authenticationFailed;
  };

  static constexpr auto kDefaultTimeout = std::chrono::seconds(60);

  Result authenticateCurrentUser(
      std::string_view password, const Messages& messages, std::stop_token stop = {},
      std::chrono::milliseconds timeout = kDefaultTimeout
  ) const;
  static std::string currentUsername();
};

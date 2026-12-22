#include "auth/pam_authenticator.h"

#include "auth/pam_helper_protocol.h"
#include "core/log.h"

#include <array>
#include <cerrno>
#include <chrono>
#include <climits>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <pwd.h>
#include <security/pam_appl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

#ifndef NOCTALIA_PAM_HELPER
#error "NOCTALIA_PAM_HELPER must be defined"
#endif

namespace {

  constexpr Logger kLog("pam");

  constexpr const char* kHelperName = "noctalia-pam-helper";

  void closeFd(int& fd) {
    if (fd >= 0) {
      (void)::close(fd);
      fd = -1;
    }
  }

  void closePipe(int (&pipeFds)[2]) {
    closeFd(pipeFds[0]);
    closeFd(pipeFds[1]);
  }

  [[nodiscard]] bool moveFdAboveStdio(int& fd) {
    if (fd > STDERR_FILENO) {
      return true;
    }

    int movedFd = -1;
    do {
      movedFd = ::fcntl(fd, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
    } while (movedFd < 0 && errno == EINTR);
    if (movedFd < 0) {
      return false;
    }

    closeFd(fd);
    fd = movedFd;
    return true;
  }

  [[nodiscard]] bool createPipe(int (&pipeFds)[2]) {
    if (::pipe2(pipeFds, O_CLOEXEC) != 0 || !moveFdAboveStdio(pipeFds[0]) || !moveFdAboveStdio(pipeFds[1])) {
      closePipe(pipeFds);
      return false;
    }
    return true;
  }

  using Clock = std::chrono::steady_clock;

  struct Deadline {
    Clock::time_point end;
    std::stop_token stop;

    bool active() const { return !stop.stop_requested() && Clock::now() < end; }

    int pollMillis() const {
      // Check cancellation even when the helper produces no I/O.
      const auto remaining = std::chrono::ceil<std::chrono::milliseconds>(end - Clock::now()).count();
      return remaining <= 0 ? 0 : static_cast<int>(remaining < 50 ? remaining : 50);
    }
  };

  bool setNonBlocking(int fd) {
    const int flags = ::fcntl(fd, F_GETFL);
    return flags >= 0 && ::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
  }

  // Both parent pipe endpoints are nonblocking; the helper keeps blocking stdio.
  template <typename Byte, typename Transfer>
  bool
  transferAll(int fd, Byte* bytes, std::size_t remaining, short events, const Deadline& deadline, Transfer transfer) {
    while (remaining > 0 && deadline.active()) {
      const ssize_t n = transfer(fd, bytes, remaining);
      if (n > 0) {
        bytes += static_cast<std::size_t>(n);
        remaining -= static_cast<std::size_t>(n);
      } else if (n < 0 && errno == EINTR) {
        continue;
      } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        pollfd descriptor{.fd = fd, .events = events, .revents = 0};
        if (::poll(&descriptor, 1, deadline.pollMillis()) < 0 && errno != EINTR) {
          return false;
        }
      } else {
        return false;
      }
    }
    return remaining == 0 && deadline.active();
  }

  bool writeAll(int fd, const void* data, std::size_t len, const Deadline& deadline) {
    return transferAll(fd, static_cast<const char*>(data), len, POLLOUT, deadline, ::write);
  }

  bool readAll(int fd, void* data, std::size_t len, const Deadline& deadline) {
    return transferAll(fd, static_cast<char*>(data), len, POLLIN, deadline, ::read);
  }

  // A single deadline also covers a helper that replies but never exits.
  pid_t waitForHelper(pid_t pid, int& status, const Deadline& deadline) {
    while (deadline.active()) {
      const pid_t result = ::waitpid(pid, &status, WNOHANG);
      if (result == pid || (result < 0 && errno != EINTR)) {
        return result;
      }
      (void)::poll(nullptr, 0, deadline.pollMillis());
    }
    return 0;
  }

  void reapHelper(pid_t pid) {
    int status = 0;
    while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }

  void terminateHelper(pid_t pid) {
    // The child has its own process group. Never signal a reaped PID.
    (void)::kill(-pid, SIGKILL);
    if (::kill(pid, SIGKILL) != 0 && errno != ESRCH) {
      kLog.warn("could not terminate PAM helper: {}", std::strerror(errno));
    }
    // Reaping normally completes promptly after SIGKILL. Do not keep the UI
    // busy indefinitely if the kernel or a more privileged helper prevents it.
    const Deadline cleanup{Clock::now() + std::chrono::seconds(1), {}};
    int status = 0;
    if (waitForHelper(pid, status, cleanup) == 0) {
      kLog.warn("PAM helper did not exit after termination; awaiting reap separately");
      std::thread(reapHelper, pid).detach();
    }
  }

  [[nodiscard]] bool sendPassword(int fd, std::string_view password, const Deadline& deadline) {
    sigset_t pipeMask;
    sigset_t previousMask;
    sigset_t pendingMask;
    if (::sigemptyset(&pipeMask) != 0
        || ::sigaddset(&pipeMask, SIGPIPE) != 0
        || ::pthread_sigmask(SIG_BLOCK, &pipeMask, &previousMask) != 0) {
      return false;
    }

    if (::sigpending(&pendingMask) != 0) {
      (void)::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
      return false;
    }
    const int wasPending = ::sigismember(&pendingMask, SIGPIPE);
    if (wasPending < 0) {
      (void)::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr);
      return false;
    }

    const auto len = static_cast<std::uint32_t>(password.size());
    errno = 0;
    const bool sent = writeAll(fd, &pam_helper::kProtocolVersion, sizeof(pam_helper::kProtocolVersion), deadline)
        && writeAll(fd, &len, sizeof(len), deadline)
        && (len == 0 || writeAll(fd, password.data(), len, deadline));
    const int writeError = errno;

    bool restoreSafe = true;
    if (!sent && writeError == EPIPE && wasPending == 0) {
      const timespec timeout{};
      int receivedSignal = -1;
      do {
        receivedSignal = ::sigtimedwait(&pipeMask, nullptr, &timeout);
      } while (receivedSignal < 0 && errno == EINTR);
      restoreSafe = receivedSignal == SIGPIPE || (receivedSignal < 0 && errno == EAGAIN);
    }

    if (!restoreSafe || ::pthread_sigmask(SIG_SETMASK, &previousMask, nullptr) != 0) {
      return false;
    }
    return sent;
  }

  struct HelperReply {
    std::uint8_t version = 0;
    pam_helper::Status status = pam_helper::Status::Failed;
    int pamRc = PAM_SUCCESS;
  };

  // Reads the version first; the rest only when it matches.
  [[nodiscard]] bool readReply(int fd, HelperReply& reply, const Deadline& deadline) {
    if (!readAll(fd, &reply.version, sizeof(reply.version), deadline)
        || reply.version != pam_helper::kProtocolVersion) {
      return false;
    }
    std::uint8_t status = 0;
    std::int32_t pamRc = 0;
    if (!readAll(fd, &status, sizeof(status), deadline)
        || status > static_cast<std::uint8_t>(pam_helper::kLastStatus)
        || !readAll(fd, &pamRc, sizeof(pamRc), deadline)) {
      return false;
    }
    reply.status = static_cast<pam_helper::Status>(status);
    reply.pamRc = pamRc;
    return true;
  }

  // NOCTALIA_PAM_HELPER_PATH replaces the lookup, so a shell built elsewhere
  // (e.g. by Nix on another distribution) can pair with a helper built against
  // the host's libpam. Otherwise a helper next to the binary (build tree,
  // bundle) wins over the installed one, so a dev build never talks to an
  // older installed helper. Logs why nothing was found.
  [[nodiscard]] std::string resolveHelperPath() {
    if (const char* envPath = std::getenv("NOCTALIA_PAM_HELPER_PATH"); envPath != nullptr) {
      if (*envPath != '/') {
        kLog.error("NOCTALIA_PAM_HELPER_PATH must be an absolute path, got {}", envPath);
        return {};
      }
      if (::access(envPath, X_OK) != 0) {
        kLog.error("NOCTALIA_PAM_HELPER_PATH={} is not executable: {}", envPath, std::strerror(errno));
        return {};
      }
      return envPath;
    }

    std::array<char, PATH_MAX> exe{};
    const ssize_t n = ::readlink("/proc/self/exe", exe.data(), exe.size() - 1);
    if (n > 0) {
      std::string path(exe.data(), static_cast<std::size_t>(n));
      const auto slash = path.rfind('/');
      if (slash != std::string::npos) {
        path.resize(slash + 1);
        path += kHelperName;
        if (::access(path.c_str(), X_OK) == 0) {
          return path;
        }
      }
    }
    if (::access(NOCTALIA_PAM_HELPER, X_OK) == 0) {
      return NOCTALIA_PAM_HELPER;
    }
    kLog.error("{} not found (expected at {})", kHelperName, NOCTALIA_PAM_HELPER);
    return {};
  }

} // namespace

PamAuthenticator::Result PamAuthenticator::authenticateCurrentUser(
    std::string_view password, const Messages& messages, std::stop_token stop, std::chrono::milliseconds timeout
) const {
  // PAM runs in a separate helper executable: the helper cannot inherit locked
  // library state from the shell's other threads, and distributions can grant
  // it the privileges their PAM stack needs without extending them to the shell.
  const auto fail = [&messages] { return Result{.success = false, .message = messages.startFailed}; };

  const Deadline deadline{Clock::now() + timeout, std::move(stop)};
  if (!deadline.active() || password.size() > pam_helper::kMaxPasswordBytes) {
    return fail();
  }

  const std::string helperPath = resolveHelperPath();
  if (helperPath.empty()) {
    return fail();
  }

  int inPipe[2] = {-1, -1};
  int outPipe[2] = {-1, -1};
  if (!createPipe(inPipe)) {
    return fail();
  }
  if (!createPipe(outPipe)) {
    closePipe(inPipe);
    return fail();
  }

  if (!setNonBlocking(inPipe[1]) || !setNonBlocking(outPipe[0])) {
    closePipe(inPipe);
    closePipe(outPipe);
    return fail();
  }

  const char* helperArgv[] = {kHelperName, nullptr};

  const pid_t pid = ::fork();
  if (pid < 0) {
    closePipe(inPipe);
    closePipe(outPipe);
    return fail();
  }

  if (pid == 0) {
    // Keep this path async-signal-safe until execv().
    if (::setpgid(0, 0) != 0 || ::dup2(inPipe[0], STDIN_FILENO) < 0 || ::dup2(outPipe[1], STDOUT_FILENO) < 0) {
      ::_exit(127);
    }
    (void)::close(inPipe[0]);
    (void)::close(inPipe[1]);
    (void)::close(outPipe[0]);
    (void)::close(outPipe[1]);
    ::execv(helperPath.c_str(), const_cast<char* const*>(helperArgv));
    ::_exit(127);
  }

  (void)::setpgid(pid, pid);
  closeFd(inPipe[0]);
  closeFd(outPipe[1]);

  const bool sentOk = sendPassword(inPipe[1], password, deadline);
  closeFd(inPipe[1]);

  // Read even if sending failed: a helper that rejects our protocol version
  // replies with its own before closing stdin.
  HelperReply reply;
  const bool readOk = readReply(outPipe[0], reply, deadline);
  closeFd(outPipe[0]);

  int status = 0;
  const pid_t waitResult = waitForHelper(pid, status, deadline);
  if (waitResult == 0) {
    terminateHelper(pid);
  }
  if (!deadline.active()) {
    kLog.warn("PAM helper transaction cancelled or timed out");
    return Result{.success = false, .message = messages.authenticationFailed};
  }

  const bool exited = waitResult == pid && WIFEXITED(status);
  const int exitCode = exited ? WEXITSTATUS(status) : -1;
  const bool succeeded = reply.status == pam_helper::Status::Success;
  const bool statusOk = readOk
      && (exitCode == pam_helper::kExitSuccess || exitCode == pam_helper::kExitFailure)
      && ((exitCode == pam_helper::kExitSuccess) == succeeded);
  if (reply.version != 0 && reply.version != pam_helper::kProtocolVersion) {
    kLog.error(
        "pam helper {} speaks protocol {}, expected {}; restart noctalia after an upgrade", helperPath, reply.version,
        pam_helper::kProtocolVersion
    );
    return fail();
  }
  if (!sentOk || !statusOk) {
    kLog.warn(
        "pam helper {} failed (sent={} read={} waited={} exited={} status={})", helperPath, sentOk, readOk,
        waitResult == pid, exited, exitCode
    );
    return fail();
  }

  const char* pamError = pam_strerror(nullptr, reply.pamRc);
  switch (reply.status) {
  case pam_helper::Status::Success:
    kLog.debug("authentication succeeded");
    return Result{.success = true, .message = {}};
  case pam_helper::Status::UserUnavailable:
    kLog.error("pam helper could not resolve the current user");
    return Result{.success = false, .message = messages.userUnavailable};
  case pam_helper::Status::StartFailed:
    kLog.error("pam_start failed rc={} ({})", reply.pamRc, pamError != nullptr ? pamError : "");
    return Result{.success = false, .message = messages.startFailed};
  case pam_helper::Status::Failed:
    break;
  }

  kLog.warn("authentication failed rc={} ({})", reply.pamRc, pamError != nullptr ? pamError : "");
  return Result{.success = false, .message = pamError != nullptr ? pamError : messages.authenticationFailed};
}

std::string PamAuthenticator::currentUsername() {
  const uid_t uid = getuid();
  passwd pwd{};
  passwd* result = nullptr;
  std::vector<char> buf(4096);

  while (true) {
    const int rc = getpwuid_r(uid, &pwd, buf.data(), buf.size(), &result);
    if (rc == 0 && result != nullptr) {
      return std::string(result->pw_name != nullptr ? result->pw_name : "");
    }
    if (rc != ERANGE) {
      return {};
    }
    buf.resize(buf.size() * 2);
    if (buf.size() > 1 << 20) {
      return {};
    }
  }
}

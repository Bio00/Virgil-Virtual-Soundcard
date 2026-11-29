#include "awdl.h"

#include "virgil/log.h"
#include "virgil/platform.h"

#if defined(__APPLE__)
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#endif

namespace virgil {

#if defined(__APPLE__)
namespace {
constexpr const char* kIf = "awdl0";

// Reads (and with set, changes) IFF_UP of kIf. Returns false on error
// (errno set): no such interface, or not root.
bool if_up(bool* up, const bool* set) {
  const int s = socket(AF_INET, SOCK_DGRAM, 0);
  if (s < 0) return false;
  ifreq r;
  std::memset(&r, 0, sizeof r);
  std::strncpy(r.ifr_name, kIf, IFNAMSIZ - 1);
  bool ok = ioctl(s, SIOCGIFFLAGS, &r) == 0;
  if (ok) {
    *up = (r.ifr_flags & IFF_UP) != 0;
    if (set && *set != *up) {
      if (*set)
        r.ifr_flags = short(r.ifr_flags | IFF_UP);
      else
        r.ifr_flags = short(r.ifr_flags & ~IFF_UP);
      ok = ioctl(s, SIOCSIFFLAGS, &r) == 0;
    }
  }
  const int saved = errno;
  close(s);
  errno = saved;
  return ok;
}
}  // namespace

void AwdlGuard::enforce(bool want) {
  bool up = false;
  if (want) {
    const bool down = false;
    if (!if_up(&up, &down)) {
      if (!failed_logged_)
        VIRGIL_LOG_WARN("pause_awdl: could not turn off %s (%s); AirDrop/AWDL stays on", kIf, std::strerror(errno));
      failed_logged_ = true;
      return;
    }
    failed_logged_ = false;
    if (!up) return;  // already down (by us, by the user, or no AWDL)
    if (!paused_) {
      VIRGIL_LOG_INFO("pause_awdl: turned off %s (AirDrop, AirPlay to nearby devices, Sidecar) while Virgil runs",
                      kIf);
      paused_ = true;
      next_log_ms_ = mono_ns() / 1000000 + 60000;
      return;
    }
    // macOS turned it back on: down again, logged at most once a minute.
    ++reraised_;
    const int64_t now = mono_ns() / 1000000;
    if (now >= next_log_ms_) {
      VIRGIL_LOG_INFO("pause_awdl: macOS turned %s back on %llu time(s); turned off again", kIf,
                      (unsigned long long)reraised_);
      reraised_ = 0;
      next_log_ms_ = now + 60000;
    }
    return;
  }
  if (!paused_) return;
  const bool on = true;
  if (if_up(&up, &on))
    VIRGIL_LOG_INFO("pause_awdl: turned %s back on", kIf);
  else
    VIRGIL_LOG_WARN("pause_awdl: could not turn %s back on (%s)", kIf, std::strerror(errno));
  paused_ = false;
  reraised_ = 0;
}
#else
void AwdlGuard::enforce(bool) {}
#endif

}  // namespace virgil

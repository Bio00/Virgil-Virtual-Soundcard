#include "event_mode.h"

#include <cctype>
#include <sstream>

#include "virgil/log.h"
#include "virgil/platform.h"

#if defined(__APPLE__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <net/if.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>

extern char** environ;
#endif

namespace virgil {

bool event_valid_ifname(const std::string& n) {
  if (n.empty() || n.size() > 15 || !std::isalpha((unsigned char)n[0])) return false;
  size_t i = 0;
  while (i < n.size() && std::isalpha((unsigned char)n[i])) ++i;
  if (i == n.size()) return false;  // needs a number: en0, utun3
  for (; i < n.size(); ++i)
    if (!std::isdigit((unsigned char)n[i])) return false;
  return true;
}

bool event_valid_gateway(const std::string& g) {
  if (g.empty() || g.size() > 64) return false;
  for (char c : g)
    if (!(std::isxdigit((unsigned char)c) || c == '.' || c == ':' || c == '%' || std::isalnum((unsigned char)c)))
      return false;
  return g.find("link#") == std::string::npos;
}

static std::vector<std::string> words(const std::string& line) {
  std::istringstream is(line);
  std::vector<std::string> w;
  for (std::string t; is >> t;) w.push_back(t);
  return w;
}

std::vector<EventRoute> event_parse_default_routes(const std::string& out, bool v6, const std::string& ifname) {
  std::vector<EventRoute> r;
  if (!event_valid_ifname(ifname)) return r;
  std::istringstream is(out);
  for (std::string line; std::getline(is, line);) {
    const auto w = words(line);
    // Destination Gateway Flags Netif [Expire]
    if (w.size() < 4 || w[0] != "default" || w[3] != ifname) continue;
    if (w[2].find('G') == std::string::npos) continue;  // no router
    if (!event_valid_gateway(w[1]) || w[1][0] == 'l') continue;
    EventRoute e;
    e.v6 = v6;
    e.scoped = w[2].find('I') != std::string::npos;
    e.ifname = ifname;
    e.gateway = w[1];
    r.push_back(e);
  }
  return r;
}

bool event_has_unscoped_default(const std::string& out) {
  std::istringstream is(out);
  for (std::string line; std::getline(is, line);) {
    const auto w = words(line);
    if (w.size() >= 4 && w[0] == "default" && w[2].find('G') != std::string::npos &&
        w[2].find('I') == std::string::npos)
      return true;
  }
  return false;
}

std::string event_parse_wifi_device(const std::string& out) {
  std::istringstream is(out);
  bool wifi = false;
  for (std::string line; std::getline(is, line);) {
    if (line.rfind("Hardware Port:", 0) == 0) {
      wifi = line.find("Wi-Fi") != std::string::npos || line.find("AirPort") != std::string::npos;
    } else if (wifi && line.rfind("Device:", 0) == 0) {
      const auto w = words(line.substr(7));
      if (!w.empty() && event_valid_ifname(w[0])) return w[0];
      wifi = false;
    }
  }
  return "";
}

bool event_parse_wifi_on(const std::string& out) {
  const size_t c = out.find("): ");
  if (c == std::string::npos) return false;
  return out.compare(c + 3, 2, "On") == 0;
}

std::string event_state_line(const EventRoute& r) {
  return std::string("route ") + (r.v6 ? "6 " : "4 ") + (r.scoped ? "1 " : "0 ") + r.ifname + " " + r.gateway;
}
std::string event_state_line_wifi(const std::string& d) { return "wifi " + d; }

#if defined(__APPLE__)
namespace {

constexpr const char* kStateFile = "/Library/Application Support/Virgil/event-state";

// Runs a program with a fixed path and an argument vector (never a shell),
// returns its exit status (-1 if it could not run or took over 10 s) and, if
// asked, its output. The child gets only stdin (/dev/null), stdout and
// stderr: none of the daemon's sockets or files (POSIX_SPAWN_CLOEXEC_DEFAULT).
int run(const char* path, const std::vector<std::string>& args, std::string* out = nullptr) {
  std::vector<char*> argv;
  argv.push_back(const_cast<char*>(path));
  for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str()));
  argv.push_back(nullptr);
  int fds[2] = {-1, -1};
  if (pipe(fds) != 0) return -1;
  posix_spawn_file_actions_t fa;
  posix_spawn_file_actions_init(&fa);
  posix_spawn_file_actions_addopen(&fa, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 1);
  posix_spawn_file_actions_adddup2(&fa, fds[1], 2);
  posix_spawnattr_t attr;
  posix_spawnattr_init(&attr);
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
  pid_t pid = 0;
  const int rc = posix_spawn(&pid, path, &fa, &attr, argv.data(), environ);
  posix_spawn_file_actions_destroy(&fa);
  posix_spawnattr_destroy(&attr);
  close(fds[1]);
  if (rc != 0) {
    close(fds[0]);
    return -1;
  }
  std::string text;
  const long long deadline = mono_ns() / 1000000 + 10000;
  bool timed_out = false;
  for (;;) {
    const long long left = deadline - mono_ns() / 1000000;
    if (left <= 0) {
      timed_out = true;
      break;
    }
    pollfd p = {fds[0], POLLIN, 0};
    const int pr = poll(&p, 1, int(left));
    if (pr < 0 && errno == EINTR) continue;
    if (pr <= 0) {
      timed_out = pr == 0;
      break;
    }
    char buf[4096];
    const ssize_t n = read(fds[0], buf, sizeof buf);
    if (n <= 0) break;
    if (text.size() < (1u << 20)) text.append(buf, size_t(n));
  }
  close(fds[0]);
  if (timed_out) kill(pid, SIGKILL);
  int st = 0;
  waitpid(pid, &st, 0);
  if (out) *out = text;
  return !timed_out && WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

std::vector<std::string> route_args(const char* verb, const EventRoute& r) {
  std::vector<std::string> a = {"-n", verb, r.v6 ? "-inet6" : "-inet", "default", r.gateway};
  if (r.scoped) {
    a.push_back("-ifscope");
    a.push_back(r.ifname);
  }
  return a;
}

std::vector<EventRoute> current_routes(const std::string& ifname) {
  std::vector<EventRoute> all;
  std::string o4, o6;
  if (run("/usr/sbin/netstat", {"-rn", "-f", "inet"}, &o4) == 0)
    for (auto& r : event_parse_default_routes(o4, false, ifname)) all.push_back(r);
  if (run("/usr/sbin/netstat", {"-rn", "-f", "inet6"}, &o6) == 0)
    for (auto& r : event_parse_default_routes(o6, true, ifname)) all.push_back(r);
  return all;
}

std::string wifi_device() {
  std::string o;
  if (run("/usr/sbin/networksetup", {"-listallhardwareports"}, &o) != 0) return "";
  return event_parse_wifi_device(o);
}

bool wifi_is_on(const std::string& dev) {
  std::string o;
  return run("/usr/sbin/networksetup", {"-getairportpower", dev}, &o) == 0 && event_parse_wifi_on(o);
}

long long now_ms() { return mono_ns() / 1000000; }

bool has_route(const EventRoute& r) {
  for (const auto& c : current_routes(r.ifname))
    if (c.v6 == r.v6 && c.scoped == r.scoped && c.gateway == r.gateway) return true;
  return false;
}

// Puts a default route back. True when nothing is left to do: the interface
// has a default route of that kind again (ours, or a newer one from macOS),
// or, for an unscoped one, another interface has taken its place. The routes
// are read again: the exit status of /sbin/route is not relied on.
bool restore_route(const EventRoute& r) {
  run("/sbin/route", route_args("add", r));
  for (const auto& c : current_routes(r.ifname))
    if (c.v6 == r.v6 && c.scoped == r.scoped) return true;
  if (r.scoped) return false;
  std::string o;
  return run("/usr/sbin/netstat", {"-rn", "-f", r.v6 ? "inet6" : "inet"}, &o) == 0 && event_has_unscoped_default(o);
}

bool restore_wifi(const std::string& dev) {
  return run("/usr/sbin/networksetup", {"-setairportpower", dev, "on"}) == 0 && wifi_is_on(dev);
}

}  // namespace

bool EventGuard::save_state() const {
  if (removed_.empty() && wifi_device_.empty()) {
    unlink(kStateFile);
    return true;
  }
  std::string text = "# virgild event mode: what to put back if virgild did not\n";
  for (const auto& r : removed_) text += event_state_line(r) + "\n";
  if (!wifi_device_.empty()) text += event_state_line_wifi(wifi_device_) + "\n";
  const std::string tmp = std::string(kStateFile) + ".new";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd < 0) return false;
  const ssize_t w = write(fd, text.data(), text.size());
  const bool synced = fsync(fd) == 0;
  close(fd);
  if (w == ssize_t(text.size()) && synced && rename(tmp.c_str(), kStateFile) == 0) return true;
  unlink(tmp.c_str());
  return false;
}

void EventGuard::release_routes() {
  std::vector<EventRoute> left;
  for (const auto& r : removed_) {
    // An adapter that is gone has nothing to put back.
    if (if_nametoindex(r.ifname.c_str()) == 0) continue;
    if (restore_route(r))
      VIRGIL_LOG_INFO("event mode: default route via %s is back (%s)", r.gateway.c_str(), r.v6 ? "IPv6" : "IPv4");
    else
      left.push_back(r);
  }
  removed_.swap(left);
  save_state();
}

void EventGuard::release_wifi() {
  if (wifi_device_.empty() || !restore_wifi(wifi_device_)) return;
  VIRGIL_LOG_INFO("event mode: Wi-Fi (%s) switched back on", wifi_device_.c_str());
  wifi_device_.clear();
  save_state();
}

void EventGuard::release() {
  release_routes();
  release_wifi();
  if (!removed_.empty() || !wifi_device_.empty()) {
    if (!release_failed_logged_) VIRGIL_LOG_WARN("event mode: not everything could be put back yet; retrying");
    release_failed_logged_ = true;
    return;
  }
  release_failed_logged_ = false;
  offline_logged_ = false;
  reraised_ = 0;
}

void EventGuard::apply(const Config& cfg, const std::string& ifname) {
  const long long now = now_ms();
  if (now < next_check_ms_) return;
  next_check_ms_ = now + 15000;
  if (geteuid() != 0) {
    if (!route_failed_logged_)
      VIRGIL_LOG_WARN("event mode: needs root (virgild runs as root as a service); nothing changed");
    route_failed_logged_ = true;
    return;
  }

  if (cfg.event_no_default_route && event_valid_ifname(ifname)) {
    for (const auto& r : current_routes(ifname)) {
      // Written down before it is taken out, so a crash still leaves the way back.
      const bool first = removed_.empty();
      bool known = false;
      for (const auto& k : removed_)
        if (k.v6 == r.v6 && k.scoped == r.scoped && k.gateway == r.gateway && k.ifname == r.ifname) known = true;
      if (!known) {
        removed_.push_back(r);
        if (!save_state()) {  // no way back on disk: do not change anything
          removed_.pop_back();
          if (!route_failed_logged_)
            VIRGIL_LOG_WARN("event mode: could not write %s; the route is left as it is", kStateFile);
          route_failed_logged_ = true;
          continue;
        }
      }
      run("/sbin/route", route_args("delete", r));
      if (has_route(r)) {
        if (!route_failed_logged_)
          VIRGIL_LOG_WARN("event mode: could not remove the %s default route via %s on %s", r.v6 ? "IPv6" : "IPv4",
                          r.gateway.c_str(), r.ifname.c_str());
        route_failed_logged_ = true;
        continue;
      }
      if (!known && first)
        VIRGIL_LOG_INFO("event mode: no internet route out of %s while Virgil runs (Dante, PTP and mDNS on its "
                        "subnet are not affected)", ifname.c_str());
      if (!known)
        VIRGIL_LOG_INFO("event mode: removed the %s default route via %s on %s", r.v6 ? "IPv6" : "IPv4",
                        r.gateway.c_str(), r.ifname.c_str());
      else
        ++reraised_;  // configd or a router advertisement brought it back
    }
    if (reraised_ && now >= next_log_ms_) {
      VIRGIL_LOG_INFO("event mode: macOS brought a default route back on %s %u time(s); removed again", ifname.c_str(),
                      reraised_);
      reraised_ = 0;
      next_log_ms_ = now + 60000;
    }
    // Is the Mac left with no route to anywhere? Say so once, it is not an error.
    if (!offline_logged_ && !removed_.empty()) {
      std::string o;
      // A scoped default (flag I) is used only by programs bound to that
      // interface: the Mac is offline unless an unscoped one is left.
      const bool other = run("/usr/sbin/netstat", {"-rn", "-f", "inet"}, &o) == 0 && event_has_unscoped_default(o);
      if (!other)
        VIRGIL_LOG_INFO("event mode: this Mac now has no default route: no internet until Virgil stops (for Wi-Fi to "
                        "carry it, Wi-Fi must be above the Dante adapter in the network service order)");
      offline_logged_ = true;
    }
  }

  if (cfg.event_wifi_off && wifi_device_.empty()) {
    const std::string dev = wifi_device();
    if (dev.empty() || dev == ifname) {
      if (!wifi_failed_logged_)
        VIRGIL_LOG_WARN("event mode: Wi-Fi not switched off (%s)", dev.empty() ? "no Wi-Fi found" : "Dante runs on it");
      wifi_failed_logged_ = true;
    } else if (wifi_is_on(dev)) {
      wifi_device_ = dev;
      if (!save_state()) {
        wifi_device_.clear();
        if (!wifi_failed_logged_) VIRGIL_LOG_WARN("event mode: could not write %s; Wi-Fi is left on", kStateFile);
        wifi_failed_logged_ = true;
      } else if (run("/usr/sbin/networksetup", {"-setairportpower", dev, "off"}) == 0) {
        VIRGIL_LOG_INFO("event mode: Wi-Fi (%s) switched off while Virgil runs%s", dev.c_str(),
                        cfg.remote_access ? "; the remote web panel is not reachable over Wi-Fi meanwhile" : "");
      } else {
        wifi_device_.clear();
        save_state();
        if (!wifi_failed_logged_) VIRGIL_LOG_WARN("event mode: could not switch Wi-Fi off");
        wifi_failed_logged_ = true;
      }
    }  // already off: nothing to undo
  } else if (!cfg.event_wifi_off) {
    release_wifi();
  }
  if (!cfg.event_no_default_route && !removed_.empty()) release_routes();
}

void EventGuard::enforce(const Config& cfg, const std::string& ifname, bool active) {
  // What a previous run left comes first: applying now would write the state
  // file anew and forget it.
  if (recover_pending_) {
    if (now_ms() < next_recover_ms_) return;
    recover_pending_ = !recover(next_recover_ms_ != 0);
    next_recover_ms_ = now_ms() + 30000;
    if (recover_pending_) return;
  }
  if (active && cfg.event_mode) {
    apply(cfg, ifname);
  } else if ((!removed_.empty() || !wifi_device_.empty()) && now_ms() >= next_release_ms_) {
    release();
    next_release_ms_ = removed_.empty() && wifi_device_.empty() ? 0 : now_ms() + 30000;
    next_check_ms_ = 0;
  }
}

bool EventGuard::recover(bool quiet) {
  std::ifstream f(kStateFile);
  if (!f) {
    if (access(kStateFile, F_OK) != 0) return true;
    if (!quiet) VIRGIL_LOG_WARN("event mode: cannot read %s (run as root)", kStateFile);
    return false;
  }
  if (!quiet) VIRGIL_LOG_WARN("event mode: undoing what a previous run left (%s)", kStateFile);
  std::vector<std::string> failed;
  for (std::string line; std::getline(f, line);) {
    const auto w = words(line);
    if (w.size() == 5 && w[0] == "route" && (w[1] == "4" || w[1] == "6") && (w[2] == "0" || w[2] == "1") &&
        event_valid_ifname(w[3]) && event_valid_gateway(w[4])) {
      EventRoute r;
      r.v6 = w[1] == "6";
      r.scoped = w[2] == "1";
      r.ifname = w[3];
      r.gateway = w[4];
      // An adapter that is gone has nothing to put back.
      if (if_nametoindex(r.ifname.c_str()) == 0) continue;
      if (!restore_route(r)) failed.push_back(line);
    } else if (w.size() == 2 && w[0] == "wifi" && event_valid_ifname(w[1])) {
      // Early at boot the Wi-Fi interface may not be there yet: keep the line.
      if (!restore_wifi(w[1])) failed.push_back(line);
    }
  }
  f.close();
  if (failed.empty()) {
    unlink(kStateFile);
    return true;
  }
  std::string text = "# virgild event mode: what to put back if virgild did not\n";
  for (const auto& l : failed) text += l + "\n";
  const std::string tmp = std::string(kStateFile) + ".new";
  const int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
  if (fd >= 0) {
    const bool ok = write(fd, text.data(), text.size()) == ssize_t(text.size());
    fsync(fd);
    close(fd);
    if (!ok || rename(tmp.c_str(), kStateFile) != 0) unlink(tmp.c_str());
  }
  if (!quiet)
    VIRGIL_LOG_WARN("event mode: %u item(s) could not be put back yet; retrying", unsigned(failed.size()));
  return false;
}

std::string EventGuard::describe(const Config& cfg, const std::string& ifname) {
  std::ostringstream o;
  o << "event mode " << (cfg.event_mode ? "ON" : "OFF (nothing would be done)") << ", interface "
    << (ifname.empty() ? "(none given: use -i enN)" : ifname) << "\n";
  o << "  pause AWDL:       " << (cfg.pause_awdl || cfg.event_pause_awdl ? "yes" : "no") << "\n";
  o << "  no default route: " << (cfg.event_no_default_route ? "yes" : "no") << "\n";
  if (cfg.event_no_default_route) {
    const auto routes = event_valid_ifname(ifname) ? current_routes(ifname) : std::vector<EventRoute>();
    if (routes.empty()) o << "    no default route leaves by " << ifname << " now: nothing to remove\n";
    for (const auto& r : routes)
      o << "    would run: /sbin/route " << [&] {
        std::string s;
        for (const auto& a : route_args("delete", r)) s += a + " ";
        return s;
      }() << "\n";
  }
  o << "  Wi-Fi off:        " << (cfg.event_wifi_off ? "yes" : "no") << "\n";
  if (cfg.event_wifi_off) {
    const std::string dev = wifi_device();
    o << "    Wi-Fi device " << (dev.empty() ? "not found" : dev) << (dev.empty() ? "" : wifi_is_on(dev) ? ", on now" : ", already off")
      << "\n";
  }
  return o.str();
}

#else
void EventGuard::enforce(const Config&, const std::string&, bool) {}
bool EventGuard::recover(bool) { return true; }
std::string EventGuard::describe(const Config&, const std::string&) { return "event mode is for macOS only\n"; }
void EventGuard::apply(const Config&, const std::string&) {}
void EventGuard::release() {}
void EventGuard::release_routes() {}
void EventGuard::release_wifi() {}
bool EventGuard::save_state() const { return true; }
#endif

}  // namespace virgil

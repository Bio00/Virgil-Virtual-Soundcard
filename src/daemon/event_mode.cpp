#include "event_mode.h"

#include <cctype>
#include <sstream>

#include "virgil/log.h"
#include "virgil/platform.h"

#if defined(__APPLE__) || defined(__linux__)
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
#elif defined(_WIN32)
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <iphlpapi.h>
#include <netioapi.h>
#include <wlanapi.h>

#include <cstdio>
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
  return std::string("route ") + (r.v6 ? "6 " : "4 ") + (r.scoped ? "1 " : "0 ") + r.ifname + " " + r.gateway +
         (r.metric ? " " + std::to_string(r.metric) : std::string());
}
std::string event_state_line_wifi(const std::string& d) { return "wifi " + d; }

#if defined(__APPLE__)
namespace {

constexpr const char* kOs = "macOS";
constexpr const char* kStateFile = "/Library/Application Support/Virgil/event-state";

// Runs a program with a fixed path and an argument vector (never a shell),
// returns its exit status (-1 if it could not run or took over 10 s) and, if
// asked, its output. The child gets only stdin (/dev/null), stdout and
// stderr: none of the daemon's sockets or files.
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
#if defined(__APPLE__)
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#elif defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
  posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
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

// The state file: what to put back, written atomically.
bool state_write(const std::string& text) {
  if (text.empty()) {
    unlink(kStateFile);
    return true;
  }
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

// 1: read into `text`; 0: there is none; -1: it cannot be read.
int state_read(std::string* text) {
  std::ifstream f(kStateFile);
  if (!f) return access(kStateFile, F_OK) != 0 ? 0 : -1;
  text->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return 1;
}

bool iface_gone(const std::string& name) { return if_nametoindex(name.c_str()) == 0; }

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

bool privileged() { return geteuid() == 0; }
bool can_manage(const std::string& ifname) { return event_valid_ifname(ifname); }
bool delete_route(const EventRoute& r) {
  run("/sbin/route", route_args("delete", r));
  return !has_route(r);
}
// Is a default route left that any program can use?
bool has_other_default() {
  std::string o;
  return run("/usr/sbin/netstat", {"-rn", "-f", "inet"}, &o) == 0 && event_has_unscoped_default(o);
}
bool wifi_carries(const std::string& dev, const std::string& ifname) { return dev == ifname; }
bool wifi_off(const std::string& dev) { return run("/usr/sbin/networksetup", {"-setairportpower", dev, "off"}) == 0; }
bool valid_route(const EventRoute& r) { return event_valid_ifname(r.ifname) && event_valid_gateway(r.gateway); }
bool valid_wifi(const std::string& d) { return event_valid_ifname(d); }

}  // namespace

#elif defined(__linux__)
namespace {

constexpr const char* kOs = "Linux";
// The service's state folder (StateDirectory=virgil); a folder that is not
// writable means nothing is changed at all.
constexpr const char* kStateFile = "/var/lib/virgil/event-state";

// Runs a program with a fixed path and an argument vector (never a shell),
// returns its exit status (-1 if it could not run or took over 10 s) and, if
// asked, its output. The child gets only stdin (/dev/null), stdout and
// stderr: none of the daemon's sockets or files.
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
#if defined(__APPLE__)
  posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT);
#elif defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
  posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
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

// The state file: what to put back, written atomically.
bool state_write(const std::string& text) {
  if (text.empty()) {
    unlink(kStateFile);
    return true;
  }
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

// 1: read into `text`; 0: there is none; -1: it cannot be read.
int state_read(std::string* text) {
  std::ifstream f(kStateFile);
  if (!f) return access(kStateFile, F_OK) != 0 ? 0 : -1;
  text->assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
  return 1;
}

bool iface_gone(const std::string& name) { return if_nametoindex(name.c_str()) == 0; }

const char* tool(const char* a, const char* b) { return access(a, X_OK) == 0 ? a : b; }
const char* ip_tool() { return tool("/usr/sbin/ip", tool("/sbin/ip", "/usr/bin/ip")); }
const char* kNmcli = "/usr/bin/nmcli";

// Linux interface names: enp3s0, eth0.100, br-lan, wlp2s0.
bool linux_ifname(const std::string& n) {
  if (n.empty() || n.size() > 15 || n[0] == '-' || n[0] == '.') return false;
  for (char c : n)
    if (!(std::isalnum((unsigned char)c) || c == '.' || c == '_' || c == '-')) return false;
  return true;
}
bool can_manage(const std::string& ifname) { return linux_ifname(ifname); }
bool valid_route(const EventRoute& r) { return linux_ifname(r.ifname) && event_valid_gateway(r.gateway); }
bool valid_wifi(const std::string& d) { return linux_ifname(d); }

std::vector<std::string> route_args(const char* verb, const EventRoute& r) {
  std::vector<std::string> a = {r.v6 ? "-6" : "-4", "route", verb, "default", "via", r.gateway, "dev", r.ifname};
  if (r.metric) {
    a.push_back("metric");
    a.push_back(std::to_string(r.metric));
  }
  return a;
}

// Lines of `ip route show default`: "default via GW dev IF ... metric N".
std::vector<EventRoute> current_routes(const std::string& ifname) {
  std::vector<EventRoute> all;
  if (!linux_ifname(ifname)) return all;
  for (int v6 = 0; v6 < 2; ++v6) {
    std::string o;
    if (run(ip_tool(), {v6 ? "-6" : "-4", "route", "show", "default", "dev", ifname}, &o) != 0) continue;
    std::istringstream is(o);
    for (std::string line; std::getline(is, line);) {
      const auto w = words(line);
      if (w.empty() || w[0] != "default") continue;
      EventRoute e;
      e.v6 = v6 != 0;
      e.ifname = ifname;
      for (size_t i = 1; i + 1 < w.size(); ++i) {
        if (w[i] == "via") e.gateway = w[i + 1];
        if (w[i] == "metric") e.metric = unsigned(std::strtoul(w[i + 1].c_str(), nullptr, 10));
      }
      if (event_valid_gateway(e.gateway)) all.push_back(e);
    }
  }
  return all;
}

bool has_route(const EventRoute& r) {
  for (const auto& c : current_routes(r.ifname))
    if (c.v6 == r.v6 && c.gateway == r.gateway && c.metric == r.metric) return true;
  return false;
}
bool delete_route(const EventRoute& r) {
  run(ip_tool(), route_args("del", r));
  return !has_route(r);
}
// Back when the interface has a default route of that kind again (ours, or a
// newer one from the network manager).
bool restore_route(const EventRoute& r) {
  run(ip_tool(), route_args("add", r));
  for (const auto& c : current_routes(r.ifname))
    if (c.v6 == r.v6) return true;
  return false;
}
bool has_other_default() {
  std::string o;
  return run(ip_tool(), {"-4", "route", "show", "default"}, &o) == 0 && !o.empty();
}

bool wireless(const std::string& n) { return access(("/sys/class/net/" + n + "/wireless").c_str(), F_OK) == 0; }
// The first wireless interface, only where NetworkManager can switch it.
std::string wifi_device() {
  if (access(kNmcli, X_OK) != 0) return "";
  if (struct if_nameindex* list = if_nameindex()) {
    std::string dev;
    for (auto* i = list; i->if_index != 0 && i->if_name && dev.empty(); ++i)
      if (linux_ifname(i->if_name) && wireless(i->if_name)) dev = i->if_name;
    if_freenameindex(list);
    return dev;
  }
  return "";
}
// `nmcli radio wifi` switches all Wi-Fi, so Dante on any wireless port counts.
bool wifi_carries(const std::string&, const std::string& ifname) { return linux_ifname(ifname) && wireless(ifname); }
bool wifi_is_on(const std::string&) {
  std::string o;
  return run(kNmcli, {"radio", "wifi"}, &o) == 0 && o.rfind("enabled", 0) == 0;
}
bool wifi_off(const std::string& dev) { return run(kNmcli, {"radio", "wifi", "off"}) == 0 && !wifi_is_on(dev); }
bool restore_wifi(const std::string& dev) { return run(kNmcli, {"radio", "wifi", "on"}) == 0 && wifi_is_on(dev); }

// CAP_NET_ADMIN (the service has it) or root: `ip route` says so by failing.
bool privileged() { return true; }

}  // namespace

#elif defined(_WIN32)
namespace {

constexpr const char* kOs = "Windows";
// The state is kept in the registry, which only administrators can write.
constexpr const char* kStateFile = "HKLM\\SOFTWARE\\Virgil\\EventState";
constexpr const char* kKey = "SOFTWARE\\Virgil";
constexpr const char* kValue = "EventState";

bool state_write(const std::string& text) {
  HKEY k;
  if (RegCreateKeyExA(HKEY_LOCAL_MACHINE, kKey, 0, nullptr, 0, KEY_SET_VALUE | KEY_WOW64_64KEY, nullptr, &k,
                      nullptr) != ERROR_SUCCESS)
    return false;
  LONG r = text.empty() ? RegDeleteValueA(k, kValue)
                        : RegSetValueExA(k, kValue, 0, REG_SZ, reinterpret_cast<const BYTE*>(text.c_str()),
                                         DWORD(text.size() + 1));
  if (r == ERROR_FILE_NOT_FOUND) r = ERROR_SUCCESS;
  if (r == ERROR_SUCCESS) RegFlushKey(k);
  RegCloseKey(k);
  return r == ERROR_SUCCESS;
}
int state_read(std::string* text) {
  char buf[8192];
  DWORD size = sizeof buf;
  const LONG r = RegGetValueA(HKEY_LOCAL_MACHINE, kKey, kValue, RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, buf, &size);
  if (r == ERROR_FILE_NOT_FOUND) return 0;
  if (r != ERROR_SUCCESS) return -1;
  *text = buf;
  return 1;
}

// Routes name their adapter by its LUID (a number), the engine by its
// friendly name.
bool parse_luid(const std::string& s, NET_LUID* luid) {
  if (s.empty() || s.size() > 20 || s.find_first_not_of("0123456789") != std::string::npos) return false;
  luid->Value = std::strtoull(s.c_str(), nullptr, 10);
  return true;
}
bool luid_of(const std::string& name, NET_LUID* luid) {
  wchar_t w[IF_MAX_STRING_SIZE + 1];
  if (!MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, w, IF_MAX_STRING_SIZE + 1)) return false;
  return ConvertInterfaceAliasToLuid(w, luid) == NO_ERROR;
}
bool can_manage(const std::string& ifname) {
  NET_LUID l;
  return luid_of(ifname, &l);
}
bool iface_gone(const std::string& s) {
  NET_LUID l;
  NET_IFINDEX i = 0;
  return !parse_luid(s, &l) || ConvertInterfaceLuidToIndex(&l, &i) != NO_ERROR;
}
bool valid_route(const EventRoute& r) {
  NET_LUID l;
  return parse_luid(r.ifname, &l) && event_valid_gateway(r.gateway);
}
bool valid_wifi(const std::string& d) { return d.size() == 36; }

// The default routes with a router on the adapter `luid`.
std::vector<EventRoute> routes_of(const NET_LUID& luid) {
  std::vector<EventRoute> all;
  MIB_IPFORWARD_TABLE2* t = nullptr;
  if (GetIpForwardTable2(AF_UNSPEC, &t) != NO_ERROR) return all;
  for (ULONG i = 0; i < t->NumEntries; ++i) {
    const MIB_IPFORWARD_ROW2& row = t->Table[i];
    if (row.InterfaceLuid.Value != luid.Value || row.DestinationPrefix.PrefixLength != 0) continue;
    const bool v6 = row.NextHop.si_family == AF_INET6;
    const void* a = v6 ? static_cast<const void*>(&row.NextHop.Ipv6.sin6_addr)
                       : static_cast<const void*>(&row.NextHop.Ipv4.sin_addr);
    char text[INET6_ADDRSTRLEN] = "";
    if (!inet_ntop(v6 ? AF_INET6 : AF_INET, const_cast<void*>(a), text, sizeof text)) continue;
    if (std::string(text) == "0.0.0.0" || std::string(text) == "::") continue;
    EventRoute e;
    e.v6 = v6;
    e.ifname = std::to_string(luid.Value);
    e.gateway = text;
    e.metric = row.Metric;
    all.push_back(e);
  }
  FreeMibTable(t);
  return all;
}
std::vector<EventRoute> current_routes(const std::string& ifname) {
  NET_LUID l;
  return luid_of(ifname, &l) ? routes_of(l) : std::vector<EventRoute>();
}
bool route_row(const EventRoute& r, MIB_IPFORWARD_ROW2* row) {
  NET_LUID luid;
  if (!parse_luid(r.ifname, &luid)) return false;
  InitializeIpForwardEntry(row);
  row->InterfaceLuid = luid;
  const ADDRESS_FAMILY af = r.v6 ? AF_INET6 : AF_INET;
  row->DestinationPrefix.Prefix.si_family = af;
  row->DestinationPrefix.PrefixLength = 0;
  row->NextHop.si_family = af;
  void* a = r.v6 ? static_cast<void*>(&row->NextHop.Ipv6.sin6_addr) : static_cast<void*>(&row->NextHop.Ipv4.sin_addr);
  if (inet_pton(af, r.gateway.c_str(), a) != 1) return false;
  row->Metric = r.metric;
  row->Protocol = static_cast<decltype(row->Protocol)>(MIB_IPPROTO_NETMGMT);
  return true;
}
bool has_route(const EventRoute& r) {
  NET_LUID l;
  if (!parse_luid(r.ifname, &l)) return false;
  for (const auto& c : routes_of(l))
    if (c.v6 == r.v6 && c.gateway == r.gateway) return true;
  return false;
}
bool delete_route(const EventRoute& r) {
  MIB_IPFORWARD_ROW2 row;
  if (route_row(r, &row)) DeleteIpForwardEntry2(&row);
  return !has_route(r);
}
bool restore_route(const EventRoute& r) {
  MIB_IPFORWARD_ROW2 row;
  NET_LUID l;
  if (!parse_luid(r.ifname, &l)) return true;
  if (route_row(r, &row)) CreateIpForwardEntry2(&row);
  for (const auto& c : routes_of(l))
    if (c.v6 == r.v6) return true;
  return false;
}
bool has_other_default() {
  MIB_IPFORWARD_TABLE2* t = nullptr;
  if (GetIpForwardTable2(AF_INET, &t) != NO_ERROR) return false;
  bool any = false;
  for (ULONG i = 0; i < t->NumEntries; ++i)
    if (t->Table[i].DestinationPrefix.PrefixLength == 0) any = true;
  FreeMibTable(t);
  return any;
}

// The Wi-Fi radio (software switch), through the WLAN service. The device is
// named by its interface GUID.
struct Wlan {
  HANDLE h = nullptr;
  WLAN_INTERFACE_INFO_LIST* list = nullptr;
  Wlan() {
    DWORD v = 0;
    if (WlanOpenHandle(2, nullptr, &v, &h) != ERROR_SUCCESS) h = nullptr;
    if (h && WlanEnumInterfaces(h, nullptr, &list) != ERROR_SUCCESS) list = nullptr;
  }
  ~Wlan() {
    if (list) WlanFreeMemory(list);
    if (h) WlanCloseHandle(h, nullptr);
  }
};
std::string guid_text(const GUID& g) {
  char b[40];
  std::snprintf(b, sizeof b, "%08lx-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", static_cast<unsigned long>(g.Data1),
                g.Data2, g.Data3, g.Data4[0], g.Data4[1], g.Data4[2], g.Data4[3], g.Data4[4], g.Data4[5], g.Data4[6],
                g.Data4[7]);
  return b;
}
std::string wifi_device() {
  Wlan w;
  return w.list && w.list->dwNumberOfItems ? guid_text(w.list->InterfaceInfo[0].InterfaceGuid) : std::string();
}
// Every radio is left alone when Dante runs on any Wi-Fi adapter.
bool wifi_carries(const std::string&, const std::string& ifname) {
  NET_LUID l;
  return luid_of(ifname, &l) && l.Info.IfType == IF_TYPE_IEEE80211;
}
bool wifi_is_on(const std::string& dev) {
  Wlan w;
  if (!w.list) return false;
  for (DWORD i = 0; i < w.list->dwNumberOfItems; ++i) {
    const GUID& g = w.list->InterfaceInfo[i].InterfaceGuid;
    if (guid_text(g) != dev) continue;
    WLAN_RADIO_STATE* s = nullptr;
    DWORD size = 0;
    if (WlanQueryInterface(w.h, &g, wlan_intf_opcode_radio_state, nullptr, &size, reinterpret_cast<void**>(&s),
                           nullptr) != ERROR_SUCCESS)
      return false;
    bool on = false;
    for (DWORD p = 0; p < s->dwNumberOfPhys; ++p)
      if (s->PhyRadioState[p].dot11SoftwareRadioState == dot11_radio_state_on) on = true;
    WlanFreeMemory(s);
    return on;
  }
  return false;
}
bool set_wifi(const std::string& dev, bool on) {
  Wlan w;
  if (!w.list) return false;
  for (DWORD i = 0; i < w.list->dwNumberOfItems; ++i) {
    const GUID& g = w.list->InterfaceInfo[i].InterfaceGuid;
    if (guid_text(g) != dev) continue;
    WLAN_RADIO_STATE* s = nullptr;
    DWORD size = 0;
    if (WlanQueryInterface(w.h, &g, wlan_intf_opcode_radio_state, nullptr, &size, reinterpret_cast<void**>(&s),
                           nullptr) != ERROR_SUCCESS)
      return false;
    bool ok = s->dwNumberOfPhys > 0;
    for (DWORD p = 0; p < s->dwNumberOfPhys; ++p) {
      WLAN_PHY_RADIO_STATE phy = s->PhyRadioState[p];
      phy.dot11SoftwareRadioState = on ? dot11_radio_state_on : dot11_radio_state_off;
      if (WlanSetInterface(w.h, &g, wlan_intf_opcode_radio_state, sizeof phy, &phy, nullptr) != ERROR_SUCCESS) ok = false;
    }
    WlanFreeMemory(s);
    return ok;
  }
  return false;
}
bool wifi_off(const std::string& dev) { return set_wifi(dev, false); }
bool restore_wifi(const std::string& dev) { return set_wifi(dev, true); }

bool privileged() { return true; }  // the service runs as LocalSystem; a failure is reported

}  // namespace
#endif

#if defined(__APPLE__) || defined(__linux__) || defined(_WIN32)
namespace {
long long now_ms() { return mono_ns() / 1000000; }
}  // namespace

bool EventGuard::save_state() const {
  if (removed_.empty() && wifi_device_.empty()) return state_write("");
  std::string text = "# virgild event mode: what to put back if virgild did not\n";
  for (const auto& r : removed_) text += event_state_line(r) + "\n";
  if (!wifi_device_.empty()) text += event_state_line_wifi(wifi_device_) + "\n";
  return state_write(text);
}

void EventGuard::release_routes() {
  std::vector<EventRoute> left;
  for (const auto& r : removed_) {
    // An adapter that is gone has nothing to put back.
    if (iface_gone(r.ifname)) continue;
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
  if (!privileged()) {
    if (!route_failed_logged_)
      VIRGIL_LOG_WARN("event mode: needs root (virgild runs as root as a service); nothing changed");
    route_failed_logged_ = true;
    return;
  }

  if (cfg.event_no_default_route && can_manage(ifname)) {
    for (const auto& r : current_routes(ifname)) {
      // Written down before it is taken out, so a crash still leaves the way back.
      const bool first = removed_.empty();
      bool known = false;
      for (const auto& k : removed_)
        if (k.v6 == r.v6 && k.scoped == r.scoped && k.gateway == r.gateway && k.ifname == r.ifname &&
            k.metric == r.metric) known = true;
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
      if (!delete_route(r)) {
        if (!route_failed_logged_)
          VIRGIL_LOG_WARN("event mode: could not remove the %s default route via %s on %s", r.v6 ? "IPv6" : "IPv4",
                          r.gateway.c_str(), ifname.c_str());
        route_failed_logged_ = true;
        continue;
      }
      if (!known && first)
        VIRGIL_LOG_INFO("event mode: no internet route out of %s while Virgil runs (Dante, PTP and mDNS on its "
                        "subnet are not affected)", ifname.c_str());
      if (!known)
        VIRGIL_LOG_INFO("event mode: removed the %s default route via %s on %s", r.v6 ? "IPv6" : "IPv4",
                        r.gateway.c_str(), ifname.c_str());
      else
        ++reraised_;  // configd or a router advertisement brought it back
    }
    if (reraised_ && now >= next_log_ms_) {
      VIRGIL_LOG_INFO("event mode: %s brought a default route back on %s %u time(s); removed again", kOs,
                      ifname.c_str(), reraised_);
      reraised_ = 0;
      next_log_ms_ = now + 60000;
    }
    // Is the Mac left with no route to anywhere? Say so once, it is not an error.
    if (!offline_logged_ && !removed_.empty()) {
      // macOS: a scoped default (flag I) is used only by programs bound to
      // that interface, so only an unscoped one counts.
      if (!has_other_default())
        VIRGIL_LOG_INFO("event mode: this computer now has no default route: no internet until Virgil stops (another "
                        "network must rank above the Dante adapter to carry it)");
      offline_logged_ = true;
    }
  }

  if (cfg.event_wifi_off && wifi_device_.empty()) {
    const std::string dev = wifi_device();
    if (dev.empty() || wifi_carries(dev, ifname)) {
      if (!wifi_failed_logged_)
        VIRGIL_LOG_WARN("event mode: Wi-Fi not switched off (%s)", dev.empty() ? "no Wi-Fi found" : "Dante runs on it");
      wifi_failed_logged_ = true;
    } else if (wifi_is_on(dev)) {
      wifi_device_ = dev;
      if (!save_state()) {
        wifi_device_.clear();
        if (!wifi_failed_logged_) VIRGIL_LOG_WARN("event mode: could not write %s; Wi-Fi is left on", kStateFile);
        wifi_failed_logged_ = true;
      } else if (wifi_off(dev)) {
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
  std::string state;
  const int have = state_read(&state);
  if (have == 0) return true;
  if (have < 0) {
    if (!quiet) VIRGIL_LOG_WARN("event mode: cannot read %s (run as root)", kStateFile);
    return false;
  }
  if (!quiet) VIRGIL_LOG_WARN("event mode: undoing what a previous run left (%s)", kStateFile);
  std::vector<std::string> failed;
  std::istringstream f(state);
  for (std::string line; std::getline(f, line);) {
    const auto w = words(line);
    if ((w.size() == 5 || w.size() == 6) && w[0] == "route" && (w[1] == "4" || w[1] == "6") &&
        (w[2] == "0" || w[2] == "1")) {
      EventRoute r;
      r.v6 = w[1] == "6";
      r.scoped = w[2] == "1";
      r.ifname = w[3];
      r.gateway = w[4];
      if (w.size() == 6) r.metric = unsigned(std::strtoul(w[5].c_str(), nullptr, 10));
      if (!valid_route(r)) continue;
      // An adapter that is gone has nothing to put back.
      if (iface_gone(r.ifname)) continue;
      if (!restore_route(r)) failed.push_back(line);
    } else if (w.size() == 2 && w[0] == "wifi" && valid_wifi(w[1])) {
      // Early at boot the Wi-Fi interface may not be there yet: keep the line.
      if (!restore_wifi(w[1])) failed.push_back(line);
    }
  }
  std::string left;
  if (!failed.empty()) left = "# virgild event mode: what to put back if virgild did not\n";
  for (const auto& l : failed) left += l + "\n";
  state_write(left);
  if (!quiet && !failed.empty())
    VIRGIL_LOG_WARN("event mode: %zu item(s) could not be put back yet; kept in %s", failed.size(), kStateFile);
  return failed.empty();
}

std::string EventGuard::describe(const Config& cfg, const std::string& ifname) {
  std::ostringstream o;
  o << "event mode " << (cfg.event_mode ? "ON" : "OFF (nothing would be done)") << ", interface "
    << (ifname.empty() ? "(none given: use -i NAME)" : ifname) << "\n";
  o << "  pause AWDL:       " << (cfg.pause_awdl || cfg.event_pause_awdl ? "yes" : "no") << "\n";
  o << "  no default route: " << (cfg.event_no_default_route ? "yes" : "no") << "\n";
  if (cfg.event_no_default_route) {
    const auto routes = can_manage(ifname) ? current_routes(ifname) : std::vector<EventRoute>();
    if (routes.empty()) o << "    no default route leaves by " << ifname << " now: nothing to remove\n";
    for (const auto& r : routes)
      o << "    would remove the " << (r.v6 ? "IPv6" : "IPv4") << " default route via " << r.gateway << "\n";
  }
  o << "  Wi-Fi off:        " << (cfg.event_wifi_off ? "yes" : "no") << "\n";
  if (cfg.event_wifi_off) {
    const std::string dev = wifi_device();
    o << "    Wi-Fi device " << (dev.empty() ? "not found" : dev) << (dev.empty() ? "" : wifi_is_on(dev) ? ", on now" : ", already off")
      << "\n";
  }
  return o.str();
}
#else  // other systems
void EventGuard::enforce(const Config&, const std::string&, bool) {}
bool EventGuard::recover(bool) { return true; }
std::string EventGuard::describe(const Config&, const std::string&) { return "event mode is not available on this system\n"; }
void EventGuard::apply(const Config&, const std::string&) {}
void EventGuard::release() {}
void EventGuard::release_routes() {}
void EventGuard::release_wifi() {}
bool EventGuard::save_state() const { return true; }
#endif

}  // namespace virgil

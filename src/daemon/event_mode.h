// "Event mode" ([event] in the configuration): while the audio engine
// runs, keeps things away from the Dante interface that can hold Virgil's
// network threads (the kernel's send() blocking for milliseconds is a
// dropout at a low transmit latency):
//   no_default_route  removes the default routes (IPv4 and IPv6) that go out
//                     of the Dante interface, so background programs (licence
//                     checks, updates, cloud sync) cannot send over it. The
//                     subnet route is never touched: Dante, PTP and mDNS keep
//                     working. Needs the Dante network to be reachable
//                     without a router (a flat network).
//   wifi_off          switches Wi-Fi off. Off by default: a Wi-Fi mixing app
//                     or the remote web panel may need it.
//   pause_awdl        see awdl.h (handled there).
// Linux does the same with `ip route` and NetworkManager (the service has
// CAP_NET_ADMIN), Windows with the IP Helper API and the WLAN service; there
// the route's ifname is the adapter's LUID and the state is in the registry.
// Every change is reversible. Before changing anything the guard writes what
// it is about to undo to a file only root can write; the next start of
// virgild (or `virgild --event-restore`, which the uninstaller runs) puts
// things back after a crash. Nothing here changes the saved network
// configuration: only routes in the running kernel and the Wi-Fi power state.
#pragma once

#include <string>
#include <vector>

#include "virgil/config.h"

namespace virgil {

// A default route as `netstat -rn` lists it.
struct EventRoute {
  bool v6 = false;
  bool scoped = false;     // flag I: tied to its interface (ifscope)
  std::string ifname;
  std::string gateway;     // numeric, e.g. 10.0.200.1 or fe80::1%en18
  unsigned metric = 0;     // Linux and Windows: put back with the same metric
};

// Interface names the guard will pass to a command: letters then digits.
bool event_valid_ifname(const std::string& name);
// A gateway as the guard will pass it to a command: digits, hex, '.', ':', '%'.
bool event_valid_gateway(const std::string& gw);
// The default routes of `netstat -rn -f inet|inet6` output that leave by
// `ifname` and have a router (not the "link#" ones).
std::vector<EventRoute> event_parse_default_routes(const std::string& netstat_out, bool v6,
                                                   const std::string& ifname);
// The device of the Wi-Fi hardware port in `networksetup -listallhardwareports`.
std::string event_parse_wifi_device(const std::string& ports_out);
// "Wi-Fi Power (en0): On" -> true; anything else (Off, errors) -> false.
bool event_parse_wifi_on(const std::string& power_out);
// Is there a default route that is not tied to an interface (no I flag)?
bool event_has_unscoped_default(const std::string& netstat_out);
// The undo lines for a state file, and back (one item per line).
std::string event_state_line(const EventRoute& r);
std::string event_state_line_wifi(const std::string& device);

class EventGuard {
 public:
  ~EventGuard() { enforce(Config(), "", false); }
  // Call about once a second while running. `active` is whether the engine
  // runs; `ifname` the Dante interface it is bound to. With active false or
  // event_mode off, everything this guard changed is put back.
  void enforce(const Config& cfg, const std::string& ifname, bool active);
  // Puts back what a previous (crashed) virgild left in the state file.
  // Returns false if some item could not be put back yet (kept in the file).
  static bool recover(bool quiet = false);
  void set_recover_pending(bool pending) { recover_pending_ = pending; }
  // What enforce() would do now, as text; changes nothing.
  static std::string describe(const Config& cfg, const std::string& ifname);

 private:
  void apply(const Config& cfg, const std::string& ifname);
  // Puts back what this guard changed; what cannot be put back yet is kept
  // (here and in the state file) and tried again.
  void release();
  void release_routes();
  void release_wifi();
  bool save_state() const;

  std::vector<EventRoute> removed_;   // routes this guard took out
  std::string wifi_device_;           // Wi-Fi this guard switched off
  bool wifi_failed_logged_ = false;
  bool route_failed_logged_ = false;
  bool offline_logged_ = false;
  bool recover_pending_ = false;
  long long next_recover_ms_ = 0;
  long long next_release_ms_ = 0;
  bool release_failed_logged_ = false;
  long long next_check_ms_ = 0;
  long long next_log_ms_ = 0;
  unsigned reraised_ = 0;
};

}  // namespace virgil

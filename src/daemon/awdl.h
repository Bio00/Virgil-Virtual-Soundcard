// Pausing Apple Wireless Direct Link (awdl0: AirDrop, AirPlay to nearby
// devices, Sidecar, Universal Control) while Virgil runs ([device]
// pause_awdl = true). With many Apple devices around (an audience), AWDL
// changes the routing table several times a second and the Wi-Fi driver
// hops channels for it; the kernel's network stack then holds Virgil's
// Dante threads for milliseconds, which at a low transmit latency is a
// dropout. macOS turns awdl0 back on now and then (AirDrop, Continuity):
// enforce() puts it down again. No-op on other systems.
#pragma once

#include <cstdint>

namespace virgil {

class AwdlGuard {
 public:
  ~AwdlGuard() { enforce(false); }
  // Call about once a second. want = true: awdl0 is kept down; false: it is
  // put back up if this guard took it down (never touched otherwise).
  void enforce(bool want);
  bool paused() const { return paused_; }

 private:
  bool paused_ = false;          // this guard put awdl0 down
  bool failed_logged_ = false;   // could not change it (logged once)
  uint64_t reraised_ = 0;        // times macOS turned it back on since the last log line
  int64_t next_log_ms_ = 0;
};

}  // namespace virgil

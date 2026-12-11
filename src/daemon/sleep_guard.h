// Keeping the Mac from idle-sleeping while Virgil is on the Dante network
// ([device] prevent_idle_sleep, on by default). Core Audio holds such an
// assertion only while an app runs IO on the device; Dante flows with no app
// playing or recording would stop when the Mac goes to sleep. The display may
// still sleep, and closing the lid still sleeps. No-op on other systems.
#pragma once

#include <cstdint>

namespace virgil {

class SleepGuard {
 public:
  ~SleepGuard() { enforce(false); }
  // want = true: the assertion is held (taken once); false: released.
  void enforce(bool want);
  bool held() const { return held_; }

 private:
  bool held_ = false;
  bool failed_logged_ = false;
  uint32_t id_ = 0;  // IOPMAssertionID
};

}  // namespace virgil

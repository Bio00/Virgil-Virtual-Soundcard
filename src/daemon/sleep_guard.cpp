#include "sleep_guard.h"

#include "virgil/log.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#endif

namespace virgil {

void SleepGuard::enforce(bool want) {
#if defined(__APPLE__)
  if (want == held_) return;
  if (want) {
    IOPMAssertionID id = kIOPMNullAssertionID;
    const IOReturn r = IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
                                                   CFSTR("Virgil is on the Dante network"), &id);
    if (r != kIOReturnSuccess) {
      if (!failed_logged_) VIRGIL_LOG_WARN("could not keep the Mac awake (IOKit error 0x%x)", unsigned(r));
      failed_logged_ = true;
      return;
    }
    id_ = id;
    held_ = true;
    VIRGIL_LOG_INFO("prevent_idle_sleep: the Mac will not idle-sleep while Virgil runs");
  } else {
    IOPMAssertionRelease(IOPMAssertionID(id_));
    held_ = false;
  }
#else
  (void)want;
  (void)failed_logged_;
  (void)id_;
#endif
}

}  // namespace virgil

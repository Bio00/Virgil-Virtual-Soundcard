#include "virgil/work_interval.h"

#if defined(__APPLE__)
#include <AudioToolbox/AudioWorkInterval.h>
#include <mach/mach_time.h>
#include <os/workgroup.h>

namespace virgil {
namespace {
const mach_timebase_info_data_t& timebase() {
  static const mach_timebase_info_data_t tb = [] {
    mach_timebase_info_data_t t{};
    mach_timebase_info(&t);
    return t;
  }();
  return tb;
}
}  // namespace

WorkInterval::WorkInterval(const char* name) {
  if (__builtin_available(macOS 11.0, *)) {
    os_workgroup_interval_t wg = AudioWorkIntervalCreate(name, OS_CLOCK_MACH_ABSOLUTE_TIME, nullptr);
    if (!wg) {
      error_ = -1;
      return;
    }
    static_assert(sizeof(os_workgroup_join_token_s) <= sizeof(token_), "join token buffer too small");
    const int r = os_workgroup_join(wg, reinterpret_cast<os_workgroup_join_token_t>(token_));
    if (r != 0) {
      os_release(wg);
      error_ = r;
      return;
    }
    wg_ = wg;
  } else {
    error_ = -2;
  }
}

WorkInterval::~WorkInterval() {
  if (!wg_) return;
  end();
  if (__builtin_available(macOS 11.0, *)) {
    auto wg = static_cast<os_workgroup_t>(wg_);
    os_workgroup_leave(wg, reinterpret_cast<os_workgroup_join_token_t>(token_));
    os_release(wg);
  }
}

void WorkInterval::begin(int64_t deadline_ns) {
  if (!wg_) return;
  if (running_) end();
  if (__builtin_available(macOS 11.0, *)) {
    const auto& tb = timebase();
    const uint64_t now = mach_absolute_time();
    const uint64_t ticks = uint64_t(double(deadline_ns > 0 ? deadline_ns : 1) * tb.denom / tb.numer);
    running_ = os_workgroup_interval_start(static_cast<os_workgroup_interval_t>(wg_), now, now + (ticks ? ticks : 1),
                                           nullptr) == 0;
  }
}

void WorkInterval::end() {
  if (!wg_ || !running_) return;
  if (__builtin_available(macOS 11.0, *))
    (void)os_workgroup_interval_finish(static_cast<os_workgroup_interval_t>(wg_), nullptr);
  running_ = false;
}

}  // namespace virgil
#else
namespace virgil {
WorkInterval::WorkInterval(const char*) { error_ = -2; }
WorkInterval::~WorkInterval() {}
void WorkInterval::begin(int64_t) {}
void WorkInterval::end() {}
}  // namespace virgil
#endif

// The calling thread's own Audio Workgroup interval (macOS 11+; [device]
// audio_workgroup). Apple's advice for real-time threads with a cadence of
// their own (AudioToolbox/AudioWorkInterval.h, case 3): create a work
// interval, join it, and mark the start and deadline of every cycle, so the
// scheduler knows when the work is due. A no-op elsewhere or when it could
// not be made. Create, use and destroy it on the same thread.
#pragma once

#include <cstdint>

namespace virgil {

class WorkInterval {
 public:
  // Joins the calling thread to a new work interval named `name`; ok() says
  // whether that worked (error() why not).
  explicit WorkInterval(const char* name);
  ~WorkInterval();
  WorkInterval(const WorkInterval&) = delete;
  WorkInterval& operator=(const WorkInterval&) = delete;

  bool ok() const { return wg_ != nullptr; }
  int error() const { return error_; }
  // A cycle starts now and is due `deadline_ns` from now. Real-time safe.
  void begin(int64_t deadline_ns);
  // The cycle's work is done. Real-time safe.
  void end();

 private:
  void* wg_ = nullptr;
  alignas(8) unsigned char token_[64] = {};  // os_workgroup_join_token_s (40 bytes)
  bool running_ = false;
  int error_ = 0;
};

}  // namespace virgil

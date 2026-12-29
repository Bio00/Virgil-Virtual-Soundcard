#include "sleep_guard.h"

#include "virgil/log.h"

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/pwr_mgt/IOPMLib.h>
#elif defined(_WIN32)
#include <windows.h>
#elif defined(__linux__)
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char** environ;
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
#elif defined(_WIN32)
  // A power request, as `powercfg /requests` lists it; works from a service.
  if (want == held_) return;
  if (want) {
    wchar_t reason[] = L"Virgil is on the Dante network";
    REASON_CONTEXT context = {};
    context.Version = POWER_REQUEST_CONTEXT_VERSION;
    context.Flags = POWER_REQUEST_CONTEXT_SIMPLE_STRING;
    context.Reason.SimpleReasonString = reason;
    const HANDLE h = PowerCreateRequest(&context);
    if (h == INVALID_HANDLE_VALUE || !PowerSetRequest(h, PowerRequestSystemRequired)) {
      if (!failed_logged_) VIRGIL_LOG_WARN("could not keep the PC awake (error %lu)", GetLastError());
      failed_logged_ = true;
      if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
      return;
    }
    handle_ = h;
    held_ = true;
    VIRGIL_LOG_INFO("prevent_idle_sleep: the PC will not idle-sleep while Virgil runs");
  } else {
    PowerClearRequest(handle_, PowerRequestSystemRequired);
    CloseHandle(handle_);
    handle_ = nullptr;
    held_ = false;
  }
#elif defined(__linux__)
  // `systemd-inhibit --what=idle ... cat`, with cat reading a pipe this
  // process holds: closing it (or dying) ends cat and with it the lock.
  if (held_ && want && waitpid(pid_, nullptr, WNOHANG) != 0) {  // it gave up
    close(fd_);
    held_ = false;
    if (!failed_logged_) VIRGIL_LOG_WARN("could not keep the computer awake (systemd-inhibit refused)");
    failed_logged_ = true;
  }
  if (failed_logged_ || want == held_) return;
  if (want) {
    const char* tool = access("/usr/bin/systemd-inhibit", X_OK) == 0 ? "/usr/bin/systemd-inhibit" : "/bin/systemd-inhibit";
    int fds[2];
    if (access(tool, X_OK) != 0 || pipe2(fds, O_CLOEXEC) != 0) {
      VIRGIL_LOG_WARN("could not keep the computer awake (no systemd-inhibit)");
      failed_logged_ = true;
      return;
    }
    const char* argv[] = {tool,           "--what=idle",  "--who=Virgil", "--why=Virgil is on the Dante network",
                          "--mode=block", "/bin/cat",     nullptr};
    posix_spawn_file_actions_t fa;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_adddup2(&fa, fds[0], 0);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
#if defined(__GLIBC__) && __GLIBC_PREREQ(2, 34)
    posix_spawn_file_actions_addclosefrom_np(&fa, 3);
#endif
    pid_t pid = 0;
    const int rc = posix_spawn(&pid, tool, &fa, nullptr, const_cast<char**>(argv), environ);
    posix_spawn_file_actions_destroy(&fa);
    close(fds[0]);
    if (rc != 0) {
      close(fds[1]);
      VIRGIL_LOG_WARN("could not keep the computer awake (systemd-inhibit did not start)");
      failed_logged_ = true;
      return;
    }
    pid_ = pid;
    fd_ = fds[1];
    held_ = true;
    VIRGIL_LOG_INFO("prevent_idle_sleep: the computer will not idle-sleep while Virgil runs");
  } else {
    close(fd_);
    waitpid(pid_, nullptr, 0);
    held_ = false;
  }
#else
  (void)want;
  (void)failed_logged_;
#endif
}

}  // namespace virgil

// Event mode and the idle-sleep guard on the real system, for CI (needs
// administrator rights; it takes the default route off the interface given).
//   virgil_event_live crash <interface>      apply, then die without undoing
//                                            (virgild --event-restore undoes)
//   virgil_event_live roundtrip <interface>  apply, then undo as on a stop
//   virgil_event_live awake                  take the idle-sleep lock and hold
//                                            it for 8 s
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>

#include "event_mode.h"
#include "sleep_guard.h"
#include "virgil/config.h"

static void wait_ms(int ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

int main(int argc, char** argv) {
  const std::string mode = argc > 1 ? argv[1] : "";
  if (mode == "awake") {
    virgil::SleepGuard g;
    g.enforce(true);
    wait_ms(1000);
    g.enforce(true);  // notices a lock that was refused
    std::printf("held: %s\n", g.held() ? "yes" : "no");
    std::fflush(stdout);
    wait_ms(7000);
    return g.held() ? 0 : 1;
  }
  if (argc < 3) return 2;
  virgil::Config cfg;
  cfg.event_mode = true;
  cfg.event_no_default_route = true;
  virgil::EventGuard g;
  std::fputs(virgil::EventGuard::describe(cfg, argv[2]).c_str(), stdout);
  g.enforce(cfg, argv[2], true);
  std::fflush(stdout);
  if (mode == "crash") std::_Exit(0);  // no destructor: what was taken out stays out
  g.enforce(cfg, argv[2], false);
  return 0;
}

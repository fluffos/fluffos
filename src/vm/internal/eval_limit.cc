#include "base/std.h"

#include "eval_limit.h"
#include "posix_timers.h"
#include "vm/internal/hooks.h"

volatile int outoftime = 0;
uint64_t max_eval_cost;

void init_eval() {
#ifdef __linux__
  init_posix_timers();
#else
  debug_message("WARNING: Platform doesn't support eval limit!\n");
#endif
}

void set_eval(uint64_t etime) {
  // Clear BEFORE arming: the timer is one-shot, and a short one can expire
  // (its SIGVTALRM handled, on this thread or a worker) before the clear
  // would run -- erasing the only expiry and leaving evaluation unmetered.
  outoftime = 0;
#ifdef __linux__
  posix_eval_timer_set(etime);
#endif
  hooks_on_set_eval();
}

int64_t get_eval() {
#ifdef __linux__
  return posix_eval_timer_get() + hooks_eval_credit();
#else
  return max_eval_cost;
#endif
}

EvalLimitSnapshot eval_limit_save() {
  EvalLimitSnapshot snap{};
#ifdef __linux__
  snap.timer_ns = posix_eval_timer_disarm_ns();
#endif
  snap.outoftime = outoftime;
  snap.hook_state = hooks_save_and_clear_eval_state();
  return snap;
}

void eval_limit_restore(const EvalLimitSnapshot& snap) {
#ifdef __linux__
  // Disarm any timer from the nested eval before restoring outoftime or
  // hook state so a late SIGVTALRM cannot clobber the outer state.
  posix_eval_timer_disarm_ns();
#endif
  hooks_restore_eval_state(snap.hook_state);
  if (snap.outoftime) {
    outoftime = snap.outoftime;
  } else if (snap.timer_ns > 0) {
    outoftime = 0;
#ifdef __linux__
    posix_eval_timer_set_ns(snap.timer_ns);
#endif
  } else {
    outoftime = 0;
  }
}

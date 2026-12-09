#include "base/std.h"

#include "eval_limit.h"
#include "posix_timers.h"
#include "vm/internal/hooks.h"

volatile sig_atomic_t outoftime = 0;
uint64_t max_eval_cost;

void init_eval() {
#ifdef __linux__
  init_posix_timers();
#else
  debug_message("WARNING: Platform doesn't support eval limit!\n");
#endif
}

void set_eval(uint64_t etime) {
  // posix_eval_timer_set() atomically disarms/drains any expiring prior timer
  // and clears outoftime = 0 before re-arming.
#ifdef __linux__
  posix_eval_timer_set(etime);
#else
  outoftime = 0;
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
  int fired = 0;
  snap.timer_ns = posix_eval_timer_disarm_and_drain_ns(&fired);
  snap.outoftime = (outoftime || fired) ? 1 : 0;
#else
  snap.outoftime = outoftime ? 1 : 0;
#endif
  snap.hook_state = hooks_save_and_clear_eval_state();
  return snap;
}

void eval_limit_restore(const EvalLimitSnapshot& snap) {
  hooks_restore_eval_state(snap.hook_state);
#ifdef __linux__
  posix_eval_timer_restore_ns(snap.outoftime ? 0 : snap.timer_ns, &outoftime,
                              snap.outoftime ? 1 : 0);
#else
  outoftime = snap.outoftime ? 1 : 0;
#endif
}

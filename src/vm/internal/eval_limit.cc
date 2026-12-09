#include "base/std.h"

#include "eval_limit.h"
#include "posix_timers.h"
#include "vm/internal/hooks.h"

#include <chrono>

volatile sig_atomic_t outoftime = 0;
uint64_t max_eval_cost;

namespace {

int64_t g_eval_hard_deadline_ns = 0;

int64_t eval_steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

}  // namespace

void init_eval() {
#ifdef __linux__
  init_posix_timers();
#else
  debug_message("WARNING: Platform doesn't support eval limit!\n");
#endif
}

int64_t eval_limit_set_hard_deadline_ns(int64_t deadline_ns) {
  int64_t const prev = g_eval_hard_deadline_ns;
  g_eval_hard_deadline_ns = deadline_ns;
  return prev;
}

bool eval_limit_hard_deadline_expired() {
  return g_eval_hard_deadline_ns > 0 && eval_steady_now_ns() >= g_eval_hard_deadline_ns;
}

bool eval_limit_clamp_timer_ns(uint64_t requested_ns, uint64_t* out_ns) {
  if (g_eval_hard_deadline_ns <= 0) {
    *out_ns = requested_ns;
    return true;
  }
  int64_t const rem_ns = g_eval_hard_deadline_ns - eval_steady_now_ns();
  if (rem_ns <= 0) {
    *out_ns = 0;
    return false;
  }
  uint64_t const rem_u = static_cast<uint64_t>(rem_ns);
  *out_ns = (requested_ns == 0 || requested_ns > rem_u) ? rem_u : requested_ns;
  return true;
}

void set_eval(uint64_t etime) {
  // posix_eval_timer_set() atomically disarms/drains any expiring prior timer
  // and clears outoftime = 0 before re-arming (clamped to any active hard deadline).
#ifdef __linux__
  posix_eval_timer_set(etime);
#else
  outoftime = eval_limit_hard_deadline_expired() ? 1 : 0;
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
  int fired = 0;
#ifdef __linux__
  snap.timer_ns = posix_eval_timer_disarm_and_drain_ns(&fired);
#endif
  snap.outoftime = (outoftime || fired) ? 1 : 0;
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

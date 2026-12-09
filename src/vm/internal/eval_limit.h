#ifndef EVAL_LIMIT_H
#define EVAL_LIMIT_H

#include <csignal>
#include <cstdint>

#include "vm/internal/hooks.h"

// Use to indicate VM execution limits are met. this variable is accessed through signal handler, so
// it must be volatile.
extern volatile sig_atomic_t outoftime;

// TODO: we should simply remove this variable and directly read from RC.
// Stores the current maximum eval cost, this is only changed through set_eval_limit efun and
// through runtime config.
extern uint64_t max_eval_cost;

// Initialization for eval limit
void init_eval();

// Set evaluation deadline to given microseconds.
void set_eval(uint64_t time);

// Get remaining microseconds, if no, 0.
int64_t get_eval();

struct EvalLimitSnapshot {
  uint64_t timer_ns = 0;
  sig_atomic_t outoftime = 0;
  HookEvalState hook_state{};
};

// Atomically pause and snapshot eval timer, outoftime, and hook eval state
// for a nested isolated evaluation (e.g., debugger eval / logpoint / condition).
EvalLimitSnapshot eval_limit_save();
void eval_limit_restore(const EvalLimitSnapshot& snap);

// Optional monotonic hard deadline (steady_clock ns since epoch, 0 = none).
// While active, set_eval() / posix_eval_timer_set() clamp to the remaining
// window and force outoftime = 1 once expired so inner catch()/defer()/hooks
// cannot extend a bounded evaluation (e.g., non-stopping BP conditions).
int64_t eval_limit_set_hard_deadline_ns(int64_t deadline_ns);
extern int64_t g_eval_hard_deadline_ns;
bool eval_limit_hard_deadline_expired_slow();
inline bool eval_limit_hard_deadline_expired() {
  return g_eval_hard_deadline_ns > 0 && eval_limit_hard_deadline_expired_slow();
}
bool eval_limit_clamp_timer_ns(uint64_t requested_ns, uint64_t* out_ns);

#endif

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
// for a nested isolated evaluation (e.g., pausing in the debugger or running valid_debugger()).
EvalLimitSnapshot eval_limit_save();
void eval_limit_restore(const EvalLimitSnapshot& snap);

#endif

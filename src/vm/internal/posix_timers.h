#ifndef POSIX_TIMERS_H
#define POSIX_TIMERS_H

#include <csignal>
#include <cstdint>

void init_posix_timers(void);
void posix_eval_timer_set(uint64_t micros);
uint64_t posix_eval_timer_get(void);
uint64_t posix_eval_timer_disarm_and_drain_ns(int* out_fired);
void posix_eval_timer_restore_ns(uint64_t nanos, volatile sig_atomic_t* outoftime_flag,
                                 sig_atomic_t desired_outoftime);

#endif

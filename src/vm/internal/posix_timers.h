#ifndef POSIX_TIMERS_H
#define POSIX_TIMERS_H

#include <cstdint>

void init_posix_timers(void);
void posix_eval_timer_set(uint64_t micros);
uint64_t posix_eval_timer_get(void);
uint64_t posix_eval_timer_disarm_ns(void);
void posix_eval_timer_set_ns(uint64_t nanos);

#endif

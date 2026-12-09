// Timer implementation with POSIX timer, only works on linux
#ifdef __linux__

#include "base/std.h"

#include "vm/internal/posix_timers.h"

#include <cerrno>
#include <csignal>
#include <cstdio>   // for perror()
#include <cstdlib>  // for exit()
#include <pthread.h>
#include <sys/signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "vm/internal/eval_limit.h"

static timer_t eval_timer_id;
/*
 * SIGALRM handler.
 */
void sigalrm_handler(int sig, siginfo_t* si, void* uc) {
  if (!si->si_value.sival_ptr) {
    outoftime = 1;
  }
} /* sigalrm_handler() */
/* Called by main() to initialize all timers (currently only eval_cost) */
void init_posix_timers(void) {
  struct sigevent sev;
  struct sigaction sa;
  /* This mimics the behavior of setitimer in uvalarm.c */
  memset(&sev, 0, sizeof(sev));
  sev.sigev_signo = SIGVTALRM;
#ifdef SIGEV_THREAD_ID
  sev.sigev_notify = SIGEV_THREAD_ID;
  sev._sigev_un._tid = static_cast<pid_t>(syscall(SYS_gettid));
#else
  sev.sigev_notify = SIGEV_SIGNAL;
#endif
  sev.sigev_value.sival_ptr = NULL;

  int i = -1;
  /* Only CLOCK_REALTIME is standard, so fall back to it.
   *
   * CLOCK_MONOTONIC_COARSE was tried first here, and never once succeeded:
   * the kernel's posix-timer clock table has no coarse entries, so
   * timer_create() rejects it with EOPNOTSUPP (verified) and every boot paid
   * a failing syscall to learn that. It would be the wrong clock anyway --
   * coarse clocks advance a tick at a time, which for the eval-cost timer
   * would quantize the budget the whole interpreter is metered against. */
#if defined(CLOCK_MONOTONIC)
  i = timer_create(CLOCK_MONOTONIC, &sev, &eval_timer_id);
#endif
  if (i < 0) {
    i = timer_create(CLOCK_REALTIME, &sev, &eval_timer_id);
  }
#ifdef SIGEV_THREAD_ID
  if (i < 0 && sev.sigev_notify != SIGEV_SIGNAL) {
    sev.sigev_notify = SIGEV_SIGNAL;
    sev._sigev_un._tid = 0;
#if defined(CLOCK_MONOTONIC)
    i = timer_create(CLOCK_MONOTONIC, &sev, &eval_timer_id);
#endif
    if (i < 0) {
      i = timer_create(CLOCK_REALTIME, &sev, &eval_timer_id);
    }
  }
#endif
  if (i < 0) {
    perror("init_posix_timers: timer_create");
    exit(-1);
  }

  sa.sa_sigaction = sigalrm_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO;

  i = sigaction(SIGVTALRM, &sa, NULL);
  if (i < 0) {
    perror("init_posix_timers: sigaction");
    exit(-1);
  }
}

/* Set the eval_timer to the given number of microseconds */
void posix_eval_timer_set(uint64_t micros) {
  struct itimerspec it;

  it.it_interval.tv_sec = 0;
  it.it_interval.tv_nsec = 0;

  it.it_value.tv_sec = micros / 1000000;
  it.it_value.tv_nsec = micros % 1000000 * 1000;

  timer_settime(eval_timer_id, 0, &it, NULL);
}

/* Return the number of microseconds remaining on the eval_timer */
uint64_t posix_eval_timer_get(void) {
  struct itimerspec it;

  if (timer_gettime(eval_timer_id, &it) < 0) {
    return 100;
  }

  return it.it_value.tv_sec * static_cast<uint64_t>(1000000) + it.it_value.tv_nsec / 1000;
}

uint64_t posix_eval_timer_disarm_and_drain_ns(int* out_fired) {
  if (out_fired) {
    *out_fired = 0;
  }
  sigset_t mask;
  sigset_t oldmask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGVTALRM);
  pthread_sigmask(SIG_BLOCK, &mask, &oldmask);

  struct itimerspec zero{};
  struct itimerspec old_it{};
  int const rc = timer_settime(eval_timer_id, 0, &zero, &old_it);
  uint64_t const rem_ns =
      (rc < 0) ? 0
               : (static_cast<uint64_t>(old_it.it_value.tv_sec) * 1000000000ull +
                  static_cast<uint64_t>(old_it.it_value.tv_nsec));

  struct timespec zero_ts{};
  int sig = 0;
  while ((sig = sigtimedwait(&mask, nullptr, &zero_ts)) == SIGVTALRM ||
         (sig < 0 && errno == EINTR)) {
    if (sig == SIGVTALRM && out_fired) {
      *out_fired = 1;
    }
  }
  pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
  return rem_ns;
}

void posix_eval_timer_restore_ns(uint64_t nanos, volatile sig_atomic_t* outoftime_flag,
                                 sig_atomic_t desired_outoftime) {
  sigset_t mask;
  sigset_t oldmask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGVTALRM);
  pthread_sigmask(SIG_BLOCK, &mask, &oldmask);

  struct itimerspec zero{};
  timer_settime(eval_timer_id, 0, &zero, NULL);

  struct timespec zero_ts{};
  int sig = 0;
  while ((sig = sigtimedwait(&mask, nullptr, &zero_ts)) == SIGVTALRM ||
         (sig < 0 && errno == EINTR)) {
  }

  *outoftime_flag = desired_outoftime;
  if (!desired_outoftime && nanos > 0) {
    struct itimerspec it{};
    it.it_value.tv_sec = static_cast<time_t>(nanos / 1000000000ull);
    it.it_value.tv_nsec = static_cast<long>(nanos % 1000000000ull);
    timer_settime(eval_timer_id, 0, &it, NULL);
  }
  pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
}

#endif  // __linux__

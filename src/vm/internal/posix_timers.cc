// Timer implementation with POSIX timer, only works on linux
#ifdef __linux__

#include "base/std.h"

#include "vm/internal/posix_timers.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>   // for perror()
#include <cstdlib>  // for exit()
#include <limits>
#include <pthread.h>
#include <sys/signal.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include "vm/internal/eval_limit.h"

#if defined(SIGEV_THREAD_ID) && !defined(sigev_notify_thread_id) && defined(__GLIBC__)
#define sigev_notify_thread_id _sigev_un._tid
#endif

static timer_t eval_timer_id;
static bool eval_timer_initialized = false;
static bool eval_timer_thread_directed = false;
static volatile sig_atomic_t eval_timer_armed = 0;

static struct itimerspec nanos_to_itimerspec(uint64_t nanos) {
  struct itimerspec it{};
  uint64_t sec = nanos / 1000000000ull;
  uint64_t nsec = nanos % 1000000000ull;
  constexpr uint64_t kMaxTimeSec = static_cast<uint64_t>(std::numeric_limits<time_t>::max());
  if (sec > kMaxTimeSec) {
    sec = kMaxTimeSec;
    nsec = 999999999ull;
  }
  it.it_value.tv_sec = static_cast<time_t>(sec);
  it.it_value.tv_nsec = static_cast<long>(nsec);
  return it;
}

/*
 * SIGALRM handler.
 */
void sigalrm_handler(int sig, siginfo_t* si, void* uc) {
  if (si && si->si_code == SI_TIMER && !si->si_value.sival_ptr) {
    outoftime = 1;
    eval_timer_armed = 0;
  }
} /* sigalrm_handler() */
/* Called by main() to initialize all timers (currently only eval_cost) */
void init_posix_timers(void) {
  struct sigevent sev;
  struct sigaction sa;
  /* This mimics the behavior of setitimer in uvalarm.c */
  memset(&sev, 0, sizeof(sev));
  sev.sigev_signo = SIGVTALRM;
#if defined(SIGEV_THREAD_ID) && defined(sigev_notify_thread_id)
  sev.sigev_notify = SIGEV_THREAD_ID;
  sev.sigev_notify_thread_id = static_cast<pid_t>(syscall(SYS_gettid));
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
#if defined(SIGEV_THREAD_ID) && defined(sigev_notify_thread_id)
  if (i < 0 && sev.sigev_notify != SIGEV_SIGNAL) {
    sev.sigev_notify = SIGEV_SIGNAL;
    sev.sigev_notify_thread_id = 0;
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
  eval_timer_thread_directed = (sev.sigev_notify != SIGEV_SIGNAL);

  sa.sa_sigaction = sigalrm_handler;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = SA_SIGINFO;

  i = sigaction(SIGVTALRM, &sa, NULL);
  if (i < 0) {
    perror("init_posix_timers: sigaction");
    exit(-1);
  }
  sigset_t unblock_mask;
  sigemptyset(&unblock_mask);
  sigaddset(&unblock_mask, SIGVTALRM);
  pthread_sigmask(SIG_UNBLOCK, &unblock_mask, nullptr);
  eval_timer_armed = 0;
  eval_timer_initialized = true;
}

/* Set the eval_timer to the given number of microseconds */
void posix_eval_timer_set(uint64_t micros) {
  constexpr uint64_t kMaxUsForNs = std::numeric_limits<uint64_t>::max() / 1000ull;
  uint64_t const requested_ns = (micros < kMaxUsForNs ? micros : kMaxUsForNs) * 1000ull;
  posix_eval_timer_restore_ns(requested_ns, &outoftime, 0);
}

/* Return the number of microseconds remaining on the eval_timer */
uint64_t posix_eval_timer_get(void) {
  if (!eval_timer_initialized) {
    return 100;
  }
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
  if (!eval_timer_initialized) {
    return 0;
  }
  sigset_t mask;
  sigset_t oldmask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGVTALRM);
  pthread_sigmask(SIG_BLOCK, &mask, &oldmask);

  bool const was_armed = (eval_timer_armed != 0);
  eval_timer_armed = 0;

  // Drain before disarming: on Linux >= 6.13 timer_settime() bumps
  // it_signal_seq, causing later sigtimedwait() calls to drop signals
  // already queued from an earlier expiry.
  bool fired = false;
  struct timespec zero_ts{};
  siginfo_t si{};
  int sig = 0;
  while ((sig = sigtimedwait(&mask, &si, &zero_ts)) == SIGVTALRM ||
         (sig < 0 && errno == EINTR)) {
    if (sig == SIGVTALRM && si.si_code == SI_TIMER && !si.si_value.sival_ptr) {
      fired = true;
    }
  }

  struct itimerspec zero{};
  struct itimerspec old_it{};
  int const rc = timer_settime(eval_timer_id, 0, &zero, &old_it);
  uint64_t const rem_ns =
      (rc < 0) ? 0
               : (static_cast<uint64_t>(old_it.it_value.tv_sec) * 1000000000ull +
                  static_cast<uint64_t>(old_it.it_value.tv_nsec));

  while ((sig = sigtimedwait(&mask, &si, &zero_ts)) == SIGVTALRM ||
         (sig < 0 && errno == EINTR)) {
    if (sig == SIGVTALRM && si.si_code == SI_TIMER && !si.si_value.sival_ptr) {
      fired = true;
    }
  }

  // On Linux, an active unexpired one-shot timer always reports >= 1 ns
  // remaining; {0, 0} while was_armed means it fired in the disarm window
  // (even if it_signal_seq++ suppressed sigtimedwait).
  if (was_armed && (rc < 0 || rem_ns == 0)) {
    fired = true;
  }

  if (out_fired && fired) {
    *out_fired = 1;
  }
  pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
  return fired ? 0 : rem_ns;
}

void posix_eval_timer_restore_ns(uint64_t nanos, volatile sig_atomic_t* outoftime_flag,
                                 sig_atomic_t desired_outoftime) {
  if (!eval_timer_initialized) {
    *outoftime_flag = desired_outoftime;
    return;
  }
  if (eval_timer_thread_directed) {
    if (eval_timer_armed == 0) {
      *outoftime_flag = desired_outoftime;
      if (!desired_outoftime && nanos > 0) {
        struct itimerspec const it = nanos_to_itimerspec(nanos);
        eval_timer_armed = 1;
        std::atomic_signal_fence(std::memory_order_seq_cst);
        if (timer_settime(eval_timer_id, 0, &it, NULL) < 0) {
          eval_timer_armed = 0;
        }
      }
      return;
    }
    if (!desired_outoftime && nanos > 0) {
      struct itimerspec const it = nanos_to_itimerspec(nanos);
      struct itimerspec old_it{};
      *outoftime_flag = 0;
      eval_timer_armed = 1;
      std::atomic_signal_fence(std::memory_order_seq_cst);
      if (timer_settime(eval_timer_id, 0, &it, &old_it) == 0) {
        std::atomic_signal_fence(std::memory_order_seq_cst);
        // Require old_it > 1 ns: on Linux < 6.13, TIMER_RETRY during concurrent
        // expiry can report old_it == {0, 1} while delivering the stale signal
        // before returning to user space.
        if ((old_it.it_value.tv_sec != 0 || old_it.it_value.tv_nsec > 1) &&
            eval_timer_armed != 0 && *outoftime_flag == 0) {
          return;
        }
      }
    }
  }

  sigset_t mask;
  sigset_t oldmask;
  sigemptyset(&mask);
  sigaddset(&mask, SIGVTALRM);
  pthread_sigmask(SIG_BLOCK, &mask, &oldmask);

  struct itimerspec zero{};
  if (timer_settime(eval_timer_id, 0, &zero, NULL) < 0) {
    perror("posix_eval_timer_restore_ns: timer_settime");
  }
  eval_timer_armed = 0;

  struct timespec zero_ts{};
  int sig = 0;
  while ((sig = sigtimedwait(&mask, nullptr, &zero_ts)) == SIGVTALRM ||
         (sig < 0 && errno == EINTR)) {
  }

  *outoftime_flag = desired_outoftime;
  if (!desired_outoftime && nanos > 0) {
    struct itimerspec const it = nanos_to_itimerspec(nanos);
    eval_timer_armed = 1;
    std::atomic_signal_fence(std::memory_order_seq_cst);
    if (timer_settime(eval_timer_id, 0, &it, NULL) < 0) {
      eval_timer_armed = 0;
    }
  }
  pthread_sigmask(SIG_SETMASK, &oldmask, nullptr);
}

#endif  // __linux__

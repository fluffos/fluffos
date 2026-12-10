#include "base/std.h"

#include "mainlib.h"

#include <clocale>  // for setlocale, LC_ALL
#ifdef HAVE_SIGNAL_H
#include <csignal>  //  for signal, SIG_DFL, SIGABRT, etc
#endif
#include <cstddef>  // for size_t
#include <cstdio>   // for fprintf, stderr, printf, etc
#include <cstdlib>  // for exit
#ifdef HAVE_SYS_RESOURCE_H
#include <sys/resource.h>  // for getrlimit
#endif
#ifdef TIME_WITH_SYS_TIME
#include <sys/time.h>
#include <ctime>
#else
#ifdef HAVE_SYS_TIME_H
#include <sys/time.h>
#else
#include <time.h>
#endif
#endif
#include <unistd.h>
#ifdef __linux__
#include <csignal>
#include <pthread.h>
#endif
#ifdef HAVE_JEMALLOC
#define JEMALLOC_MANGLE
#include <jemalloc/jemalloc.h>  // for mallctl
#endif
#include <unicode/uversion.h>

#include "base/internal/crash_handler.h"  // for install_crash_handler, etc
#include "base/internal/tracing.h"
#include "thirdparty/scope_guard/scope_guard.hpp"
#include "packages/core/dns.h"  // for init_dns_event_base.
#include "vm/vm.h"              // for push_constant_string, etc
#include "vm/internal/base/vm_stack.h"
#include "comm.h"               // for init_user_conn
#include "backend.h"            // for backend();
#include "debugger/debug_hook.h"  // for lpc_debugger_init()

// from lexer_utils.cc
extern void print_all_predefines();

namespace {
inline void print_sep() { debug_message("%s\n", std::string(72, '=').c_str()); }

void incrase_fd_rlimit() {
#ifndef _WIN32
  // try to bump FD limits.
  struct rlimit rlim;
  rlim.rlim_cur = 65535;
  rlim.rlim_max = rlim.rlim_cur;
  if (setrlimit(RLIMIT_NOFILE, &rlim)) {
    // ignore this error.
  }
#endif
}

void print_rlimit() {
#ifndef _WIN32
  // try to bump FD limits.
  {
    struct rlimit rlim;
    rlim.rlim_cur = 65535;
    rlim.rlim_max = rlim.rlim_cur;
    if (setrlimit(RLIMIT_NOFILE, &rlim)) {
      // ignore this error.
    }
  }

  struct rlimit rlim;
  if (getrlimit(RLIMIT_CORE, &rlim)) {
    perror("Error reading RLIMIT_CORE: ");
    exit(1);
  } else {
    debug_message("Core Dump: %s, ", (rlim.rlim_cur == 0 ? "No" : "Yes"));
  }

  if (getrlimit(RLIMIT_NOFILE, &rlim)) {
    perror("Error reading RLIMIT_NOFILE: ");
    exit(1);
  } else {
    debug_message("Max FD: %lu.\n", rlim.rlim_cur);
  }
#endif
}

void print_commandline(int argc, char** argv) {
  debug_message("Full Command Line: ");
  for (int i = 0; i < argc; i++) {
    debug_message("%s ", argv[i]);
  }
  debug_message("\n");
}

void print_version_and_time() {
  /* Print current time */
  {
    time_t const tm = get_current_time();
    char buf[256] = {};
    debug_message("Boot Time: %s", ctime_r(&tm, buf));
  }

  /* Print FluffOS version */
  debug_message("Version: %s (%s)\n", PROJECT_VERSION, ARCH);

#ifdef HAVE_JEMALLOC
  /* Print jemalloc version */
  {
    const char* ver;
    size_t resultlen = sizeof(ver);
    mallctl("version", &ver, &resultlen, nullptr, 0);
    debug_message("jemalloc Version: %s\n", ver);
  }
#else
  debug_message("Jemalloc is disabled, this is not suitable for production.\n");
#endif
  debug_message("ICU Version: %s\n", U_ICU_VERSION);

  debug_message("Backtrace support: %s.\n", crash_handler_backtrace_support());
}

void sig_cld(int sig) {
  /*FIXME: restore this
   int status;
   while (wait3(&status, WNOHANG, NULL) > 0) {
   ;
   }*/
}

/* send this signal when the machine is about to reboot.  The script
 which restarts the MUD should take an exit code of 1 to mean don't
 restart
 */
void sig_usr1(int /*sig*/) {
  push_constant_string("Host machine shutting down");
  push_undefined();
  push_undefined();
  apply_master_ob(APPLY_CRASH, 3);
  debug_message("Received SIGUSR1, calling exit(-1)\n");
  exit(-1);
}

/* Abort evaluation */
void sig_usr2(int /*sig*/) {
  debug_message("Received SIGUSR2, current eval aborted.\n");
  outoftime = 1;
}

/*
 * Actually, doing all this stuff from a signal is probably illegal
 * -Beek
 */
void attempt_shutdown(int sig) {
  const char* msg = "Unkonwn signal!";
  switch (sig) {
    case SIGTERM:
      msg = "SIGTERM: Process terminated";
      break;
    case SIGINT:
      msg = "SIGINT: Process interrupted";
      break;
  }

  // Reverse all traps
  signal(SIGTERM, SIG_DFL);
  signal(SIGINT, SIG_DFL);

  // Print backtrace
  print_native_stacktrace();

  // Attempt to call crash()
  fatal(msg);
}

void init_locale() {
  // Preserve the runtime's historical C-locale behavior explicitly at startup,
  // rather than as a side effect of compiling the first LPC file. Numeric and
  // time efuns and byte-wise case conversion must not depend on the environment.
  // LPC's UTF-8 handling is independent of the C library locale.
  setlocale(LC_ALL, "C");
}

void init_tz() {
#ifndef _WIN32
  tzset();
#else
  _tzset();
#endif
}
}  // namespace

// Return the argument at the given position, start from 0.
std::string get_argument(unsigned int pos, int argc, char** argv) {
  int argpos = 0;
  for (int i = 1; i < argc; i++) {
    if (argv[i][0] != '-') {
      if (argpos == pos) {
        return std::string(argv[i]);
      }
      argpos++;
    }
  }
  return "";
}

void init_win32() {
#ifdef _WIN32
  WSADATA wsa_data;
  int err = WSAStartup(0x0202, &wsa_data);
  if (err != 0) {
    /* Tell the user that we could not find a usable */
    /* Winsock DLL.                                  */
    printf("WSAStartup failed with error: %d\n", err);
    exit(-1);
  }

  // try to get UTF-8 output
  SetConsoleOutputCP(65001);
#endif
}

struct event_base* init_main(std::string_view config_file) {
#ifdef _WIN32
  init_win32();
#endif

  read_config(config_file.data());

  reset_debug_message_fp();

  // Make sure mudlib dir is correct.
  auto* root = CONFIG_STR(__MUD_LIB_DIR__);
  debug_message("Execution root: %s\n", root);
  if (chdir(root) == -1) {
    debug_message("Bad mudlib directory: '%s'.\n", root);
    exit(-1);
  }

  debug_message("Initializing internal stuff ....\n");

  // Initialize libevent, This should be done before executing LPC.
  auto* base = init_backend();
  init_dns_event_base(base);

  // Initialize VM layer
  vm_init();

  return base;
}

void setup_signal_handlers() {
  signal(SIGTERM, attempt_shutdown);
  signal(SIGINT, attempt_shutdown);

#ifndef _WIN32
  // User signal
  signal(SIGUSR1, sig_usr1);
  signal(SIGUSR2, sig_usr2);

  // shutdown
  signal(SIGHUP, startshutdownMudOS);

  // for external events?
  signal(SIGCHLD, sig_cld);

  /*
   * we use nonblocking socket, must ignore SIGPIPE.
   */
  if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
    debug_perror("can't ignore signal SIGPIPE", nullptr);
    exit(5);
  }
#endif
}

extern "C" {
int driver_main(int argc, char** argv);
}

int driver_main(int argc, char** argv) {
  // Emit a starter config to stdout and exit, before any startup output.
  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--generate-config") == 0) {
      print_config_template();
      return 0;
    }
  }

#ifdef __linux__
  // Block SIGVTALRM before spawning background threads (e.g., jemalloc) so
  // they inherit the mask if the eval timer falls back to SIGEV_SIGNAL.
  // init_posix_timers() unblocks it on the main thread.
  {
    sigset_t vtalrm_mask;
    sigemptyset(&vtalrm_mask);
    sigaddset(&vtalrm_mask, SIGVTALRM);
    pthread_sigmask(SIG_BLOCK, &vtalrm_mask, nullptr);
  }
#endif

#ifdef HAVE_JEMALLOC
  {
    bool var = true;
    size_t const varlen = sizeof(var);
    mallctl("background_thread", nullptr, nullptr, &var, varlen);
  }
#endif

  init_locale();
  init_tz();
  incrase_fd_rlimit();

  print_sep();
  print_commandline(argc, argv);
  print_version_and_time();
  print_rlimit();
  print_sep();

  // register crash handlers
  if (!install_crash_handler()) {
    debug_message("Warning: Signal handler installation failed, not backtrace on crash!\n");
  }

  // First look for '--tracing' to decide if enable tracing from driver start.
  std::string trace_log;

  for (int i = 1; i < argc; i++) {
    if (argv[i][0] != '-') {
      continue;
    }

    if (strcmp(argv[i], "--tracing") == 0) {
      if (i + 1 >= argc) {
        debug_message("--tracing require an argument");
        exit(-1);
      }
      trace_log = argv[i + 1];
      break;
    }
  }

  DEFER {
    try {
      Tracer::collect();
    } catch (...) {
    }
  };

  if (!trace_log.empty()) {
    debug_message("Saving tracing log to: %s\n", trace_log.c_str());
    Tracer::start(trace_log.c_str());
  }

  Tracer::setThreadName("FluffOS Main");
  ScopedTracer const main_tracer(__PRETTY_FUNCTION__);

  // Set debug log level first.
  for (int i = 1; i < argc; i++) {
    if (argv[i][0] != '-') {
      continue;
    }
    switch (argv[i][1]) {
      case 'd':
        if (argv[i][2]) {
          debug_level_set(&argv[i][2]);
          debug_message("Debug log enabled: %s\n", &argv[i][2]);
        } else {
          debug_level |= DBG_DEFAULT;
          debug_message("Debug log enabled: %s\n", "default");
        }
        continue;
    }
  }
  debug_message("Final Debug Level: %d\n", debug_level);

  auto config_file = get_argument(0, argc, argv);
  if (config_file.empty()) {
    debug_message("Usage: %s config_file\n", argv[0]);
    exit(-1);
  }

  auto* base = init_main(config_file);

  debug_message("==== Runtime Config Table ====\n");
  print_rc_table();
  debug_message("==============================\n");

  // from lexer_utils.cc
  debug_message("==== LPC Predefines ====\n");
  print_all_predefines();
  debug_message("========================\n");

  // Start running.
  vm_start();

  for (int i = 1; i < argc; i++) {
    if (argv[i][0] != '-') {
      continue;
    } /*
       * Look at flags. ignore those already been tested.
       */
    switch (argv[i][1]) {
      case 'f': {
        ScopedTracer _tracer("Driver Flag: calling master::flag", EventCategory::DEFAULT,
                             [=] { return json{std::string(argv[i] + 2)}; });

        debug_message("Calling master::flag(\"%s\")...\n", argv[i] + 2);

        push_constant_string(argv[i] + 2);
        auto ret = safe_apply_master_ob(APPLY_FLAG, 1);
        if (ret == (svalue_t*)-1 || ret == nullptr || MudOS_is_being_shut_down) {
          debug_message("Shutdown by master object.\n");
          return -1;
        }
      }
        continue;
      case 'd':
        continue;
      case '-':
        if (strcmp(argv[i], "--tracing") == 0) {
          i++;
          continue;
        }
        // fall-through
      default:
        debug_message("Unknown flag: %s\n", argv[i]);
        exit(-1);
    }
  }
  if (MudOS_is_being_shut_down) {
    exit(1);
  }

  // Initialize user connection socket
  if (!init_user_conn()) {
    exit(1);
  }

  // Source-level debugger endpoint (no-op unless "debugger port" is set).
  lpc_debugger_init();

  debug_message("Initializations complete.\n\n");
  setup_signal_handlers();
  backend(base);

  return 0;
}

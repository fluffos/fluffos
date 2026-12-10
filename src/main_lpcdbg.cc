// lpcdbg — standalone terminal & gdb-TUI debugger for FluffOS plain-TCP DAP.

#include "lpcdbg/session.h"
#include "lpcdbg/tui.h"

#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <argparse/argparse.hpp>

#ifdef _WIN32
#include <io.h>
namespace {
bool stream_is_tty(FILE* fp) {
  int fd = _fileno(fp);
  return fd >= 0 && _isatty(fd) != 0;
}
}  // namespace
#else
#include <unistd.h>
namespace {
bool stream_is_tty(FILE* fp) {
  int fd = ::fileno(fp);
  return fd >= 0 && ::isatty(fd) != 0;
}
}  // namespace
#endif

namespace {

bool parse_port_strict(std::string_view sv, int& port) {
  if (sv.empty() || sv.size() > 5) return false;
  int val = 0;
  for (char c : sv) {
    if (c < '0' || c > '9') return false;
    val = val * 10 + (c - '0');
  }
  if (val < 1 || val > 65535) return false;
  port = val;
  return true;
}

bool parse_target_endpoint(std::string_view target, std::string& host, int& port) {
  if (target.empty()) return false;

  // `[ipv6]:port`
  if (target.front() == '[') {
    size_t close = target.find(']');
    if (close == std::string_view::npos || close <= 1 || close + 2 >= target.size() ||
        target[close + 1] != ':') {
      return false;
    }
    if (!parse_port_strict(target.substr(close + 2), port)) {
      return false;
    }
    host = std::string(target.substr(1, close - 1));
    return true;
  }

  size_t colon = target.rfind(':');
  if (colon != std::string_view::npos) {
    // Reject unbracketed IPv6 addresses containing multiple colons.
    if (target.find(':') != colon) {
      return false;
    }
    if (!parse_port_strict(target.substr(colon + 1), port)) {
      return false;
    }
    host = colon == 0 ? "127.0.0.1" : std::string(target.substr(0, colon));
    return true;
  }

  // bare `port`
  return parse_port_strict(target, port);
}

}  // namespace

int main(int argc, char** argv) {
#ifndef _WIN32
  std::signal(SIGPIPE, SIG_IGN);
#endif

  try {
    argparse::ArgumentParser program("lpcdbg", "1.0");
    program.add_description("FluffOS interactive gdb-TUI and CLI debugger over plain-TCP DAP");

    program.add_argument("target")
        .nargs(argparse::nargs_pattern::optional)
        .default_value(std::string(""))
        .help("Target [host:]port, [ipv6]:port, or port (default 127.0.0.1:4711)");

    program.add_argument("-H", "--host")
        .default_value(std::string("127.0.0.1"))
        .help("Debugger host to connect to");

    program.add_argument("-p", "--port")
        .scan<'d', int>()
        .default_value(4711)
        .help("Debugger TCP port (1-65535)");

    program.add_argument("-t", "--token")
        .default_value(std::string(""))
        .help("Shared debugger password (prefer LPCDBG_TOKEN env var on shared hosts)");

    program.add_argument("--local-root")
        .default_value(std::string(""))
        .help("Local mudlib path passed as DAP localRoot for path display/mapping (sources are read via DAP)");

    program.add_argument("--tui").flag().help("Force gdb-TUI split layout");
    program.add_argument("--no-tui").flag().help("Run in plain line CLI mode without TUI");

    program.add_argument("-ex", "--eval-command")
        .append()
        .default_value(std::vector<std::string>{})
        .help("Execute a debugger command after attaching (repeatable)");

    program.add_argument("-x", "--command")
        .default_value(std::string(""))
        .help("Execute debugger commands from a script file");

    program.add_argument("--batch")
        .flag()
        .help("Run -ex/-x commands without interactive prompt and exit");

    program.add_argument("--timeout")
        .scan<'d', int>()
        .default_value(10000)
        .help("DAP request/wait timeout in milliseconds (1-3600000)");

    try {
      program.parse_args(argc, argv);
    } catch (const std::exception& err) {
      std::cerr << lpcdbg::sanitize_cli_text(err.what()) << "\n" << program;
      return 1;
    }

    lpcdbg::SessionOptions opts;
    opts.host = program.get<std::string>("--host");
    opts.port = program.get<int>("--port");
    opts.token = program.get<std::string>("--token");
    if (opts.token.empty()) {
      if (const char* env_tok = std::getenv("LPCDBG_TOKEN")) {
        opts.token = env_tok;
      }
    }
    opts.local_root = program.get<std::string>("--local-root");
    opts.timeout_ms = program.get<int>("--timeout");

    std::string target = program.get<std::string>("target");
    if (!target.empty() && !parse_target_endpoint(target, opts.host, opts.port)) {
      std::cerr << "lpcdbg: invalid target '" << lpcdbg::sanitize_cli_text(target)
                << "' (expected [host:]port, [ipv6]:port, or port 1-65535)\n";
      return 1;
    }
    if (opts.host.empty()) {
      std::cerr << "lpcdbg: host cannot be empty\n";
      return 1;
    }
    if (opts.port < 1 || opts.port > 65535) {
      std::cerr << "lpcdbg: invalid port " << opts.port << " (expected 1-65535)\n";
      return 1;
    }
    if (opts.timeout_ms < 1 || opts.timeout_ms > 3600000) {
      std::cerr << "lpcdbg: invalid timeout " << opts.timeout_ms << " ms (expected 1-3600000)\n";
      return 1;
    }

    bool force_tui = program.get<bool>("--tui");
    bool no_tui = program.get<bool>("--no-tui");
    bool batch = program.get<bool>("--batch");
    if (force_tui && no_tui) {
      std::cerr << "lpcdbg: --tui and --no-tui are mutually exclusive\n";
      return 1;
    }

    auto eval_cmds = program.get<std::vector<std::string>>("--eval-command");
    std::string script_file = program.get<std::string>("--command");
    bool is_tty = stream_is_tty(stdin) && stream_is_tty(stdout);

#ifdef _WIN32
    const bool start_in_tui = false;
    (void)force_tui;
    (void)no_tui;
#else
    const bool start_in_tui = is_tty && !batch && (force_tui || !no_tui);
#endif
    lpcdbg::DebugSession session(std::move(opts));
    session.set_eager_source_fetch(start_in_tui);

    std::string err;
    if (!session.connect_and_attach(err)) {
      std::cerr << "lpcdbg: " << lpcdbg::sanitize_cli_text(err) << "\n";
      return 1;
    }

    if (batch || !is_tty) {
      return lpcdbg::run_batch_or_pipe(session, eval_cmds, script_file, batch);
    }

    return lpcdbg::run_interactive(session, start_in_tui, eval_cmds, script_file);
  } catch (const std::exception& e) {
    std::cerr << "lpcdbg: fatal error: " << lpcdbg::sanitize_cli_text(e.what()) << "\n";
    return 1;
  }
}

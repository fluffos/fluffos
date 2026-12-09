// lpcdbg — standalone terminal & gdb-TUI debugger for FluffOS plain-TCP DAP.

#include "lpcdbg/session.h"
#include "lpcdbg/tui.h"

#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

#include <argparse/argparse.hpp>

#ifdef _WIN32
#include <io.h>
#define isatty _isatty
#define fileno _fileno
#else
#include <unistd.h>
#endif

namespace {

bool parse_target_endpoint(const std::string& target, std::string& host, int& port) {
  if (target.empty()) return false;

  // `[ipv6]:port`
  if (target.front() == '[') {
    size_t close = target.find(']');
    if (close == std::string::npos || close + 2 >= target.size() || target[close + 1] != ':') {
      return false;
    }
    host = target.substr(1, close - 1);
    try {
      port = std::stoi(target.substr(close + 2));
    } catch (...) {
      return false;
    }
    return port > 0 && port <= 65535;
  }

  // `host:port`
  size_t colon = target.rfind(':');
  if (colon != std::string::npos) {
    host = target.substr(0, colon);
    if (host.empty()) host = "127.0.0.1";
    try {
      port = std::stoi(target.substr(colon + 1));
    } catch (...) {
      return false;
    }
    return port > 0 && port <= 65535;
  }

  // bare `port`
  try {
    port = std::stoi(target);
  } catch (...) {
    return false;
  }
  return port > 0 && port <= 65535;
}

}  // namespace

int main(int argc, char** argv) {
  argparse::ArgumentParser program("lpcdbg", "1.0");
  program.add_description("FluffOS interactive gdb-TUI and CLI debugger over plain-TCP DAP");

  program.add_argument("target")
      .nargs(argparse::nargs_pattern::optional)
      .default_value(std::string(""))
      .help("Target [host:]port or port (default 127.0.0.1:4711)");

  program.add_argument("-H", "--host")
      .default_value(std::string("127.0.0.1"))
      .help("Debugger host to connect to");

  program.add_argument("-p", "--port")
      .scan<'i', int>()
      .default_value(4711)
      .help("Debugger TCP port");

  program.add_argument("-t", "--token")
      .default_value(std::string(""))
      .help("Shared debugger password (falls back to LPCDBG_TOKEN env var)");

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
      .scan<'i', int>()
      .default_value(10000)
      .help("DAP request/wait timeout in milliseconds");

  try {
    program.parse_args(argc, argv);
  } catch (const std::exception& err) {
    std::cerr << err.what() << "\n" << program;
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
    std::cerr << "lpcdbg: invalid target '" << target << "' (expected [host:]port or port)\n";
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

  bool is_tty = (isatty(fileno(stdin)) != 0) && (isatty(fileno(stdout)) != 0);
  lpcdbg::DebugSession session(opts);
  if (batch || !is_tty || no_tui) {
    session.set_line_sink([](const lpcdbg::OutputLine& ol) { std::cout << ol.text << "\n" << std::flush; });
  }

  std::string err;
  if (!session.connect_and_attach(err)) {
    std::cerr << "lpcdbg: " << err << "\n";
    return 1;
  }

  if (batch || !is_tty) {
    return lpcdbg::run_batch_or_pipe(session, eval_cmds, script_file, batch);
  }

  if (!eval_cmds.empty() || !script_file.empty()) {
    int rc = lpcdbg::run_batch_or_pipe(session, eval_cmds, script_file, true, false);
    if (rc != 0 || !session.is_connected()) {
      return rc;
    }
  }

  bool start_in_tui = force_tui || !no_tui;
  return lpcdbg::run_interactive(session, start_in_tui);
}

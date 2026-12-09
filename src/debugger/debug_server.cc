// Debugger session core: lifecycle, the eval-loop instruction hook, the
// stop-the-world loop, and DAP request dispatch.  See DESIGN.md.

#include "base/std.h"

#include <event2/event.h>
#include <libwebsockets.h>

#include <cstring>
#include <ctime>
#include <cstdio>
#include <exception>
#include <string_view>

#include "ghc/filesystem.hpp"

#include "applies_table.autogen.h"
#include "vm/internal/base/efun_args.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/master.h"
#include "vm/internal/simulate.h"
#include "backend.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"

uint32_t g_lpc_debug_flags = 0;

namespace dbg {

Session g_session;
// Immortal (never destroyed): programs alive at exit are never freed, and
// their tables must stay reachable for LeakSanitizer just as the programs
// themselves do -- a static map's destructor would run before the leak check
// and orphan every one of them.
std::unordered_map<const program_t*, lpc_local_names_t**>& g_local_names =
    *new std::unordered_map<const program_t*, lpc_local_names_t**>();

namespace {

// Compares a client token with the configured secret in time independent of
// where they first differ, so response timing doesn't leak the password.
bool token_matches(const std::string& token, const char* secret) {
  std::string_view const sv(secret);
  size_t const n = sv.size();
  unsigned char diff = token.size() == n ? 0 : 1;
  for (size_t i = 0; i < n; i++) {
    diff |= static_cast<unsigned char>(sv[i]) ^
            static_cast<unsigned char>(i < token.size() ? token[i] : 0);
  }
  return diff == 0;
}

bool is_loopback(const char* addr) {
  return !strcmp(addr, "127.0.0.1") || !strcmp(addr, "::1") || !strcmp(addr, "localhost");
}

// Type-tolerant field readers. nlohmann's value<T>() THROWS type_error.302 when
// the stored value is present but of the wrong JSON type (e.g. a client sends
// {"seq":"abc"} or {"command":123}). Several of these reads happen OUTSIDE
// handle_request()'s try/catch boundary -- dispatch_message()'s "type" probe,
// send_response()'s "seq"/"command" echo (which the catch handler itself
// re-invokes), and the catch handler's own diagnostic. A throw from any of
// those crosses the libwebsockets C callback frame and aborts the whole driver
// (round-2's function-try-block does not, and cannot, cover them). Read every
// such field defensively instead.
std::string json_str(const djson& j, const char* key, const char* dflt) {
  if (j.is_object()) {
    auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return dflt;
}

int json_int(const djson& j, const char* key, int dflt) {
  if (j.is_object()) {
    auto it = j.find(key);
    if (it != j.end() && it->is_number_integer()) {
      return it->get<int>();
    }
  }
  return dflt;
}

void send_response(const djson& request, bool success, djson body, const char* message) {
  auto& s = g_session;
  djson resp = {{"seq", s.out_seq++},
                {"type", "response"},
                {"request_seq", json_int(request, "seq", 0)},
                {"command", json_str(request, "command", "")},
                {"success", success}};
  if (!body.is_null()) {
    resp["body"] = body;
  }
  if (message) {
    resp["message"] = message;
  }
  transport_send(resp);
}

djson capabilities() {
  return djson{
      {"supportsConfigurationDoneRequest", true},
      {"supportsExceptionInfoRequest", true},
      {"supportsLoadedSourcesRequest", true},
      {"supportsDelayedStackTraceLoading", true},
      {"supportsVariablePaging", true},
      {"supportsSetVariable", true},
      {"supportsHitConditionalBreakpoints", true},
      {"supportsFunctionBreakpoints", true},
      {"supportsEvaluateForHovers", true},
      {"supportsConditionalBreakpoints", true},
      {"supportsLogPoints", true},
      {"supportsDisassembleRequest", true},
      {"supportsSteppingGranularity", true},
      {"exceptionBreakpointFilters",
       djson::array({djson{{"filter", "uncaught"},
                           {"label", "Uncaught LPC Errors"},
                           {"description", "Break when error() would reach the (mudlib) error "
                                           "handler with no catch() protecting it."},
                           {"default", false}},
                     djson{{"filter", "all"},
                           {"label", "All LPC Errors"},
                           {"description", "Break on every LPC error, including ones a catch() "
                                           "would absorb."},
                           {"default", false}}})},
  };
}

// Arm a one-shot stop at the next executed instruction.
void arm_pause(const char* reason, const char* desc) {
  auto& s = g_session;
  s.pause_pending = true;
  s.pause_reason = reason;
  s.pause_desc = desc;
  update_flags();
}

void arm_step(StepMode mode, bool instruction) {
  auto& s = g_session;
  intptr_t const depth = csp - &control_stack[0];
  if (mode == StepMode::kOut && depth <= 0) {
    s.step_mode = StepMode::kNone;
    s.step_instruction = false;
    s.step_file.clear();
    s.step_line = 0;
    update_flags();
    return;
  }
  s.step_mode = mode;
  s.step_instruction = instruction;
  s.step_depth = depth;
  s.step_file.clear();
  s.step_line = 0;
  if (current_prog) {
    const char* file;
    int line;
    get_explicit_line_number_info(pc + 1, current_prog, &file, &line);
    s.step_file = file ? file : "";
    s.step_line = line;
  }
  update_flags();
}

void handle_request(const djson& msg) try {
  auto& s = g_session;
  std::string cmd = json_str(msg, "command", "");
  // Bind by const reference -- never COPY arguments. nlohmann's parser and
  // destructor are iterative, but its COPY CONSTRUCTOR recurses once per
  // nesting level, so `djson args = msg["arguments"]` on a deeply-nested
  // client value ({"arguments":[[[[...) blows the C stack at a few tens of
  // thousands of levels -- well under the 4 MiB inbound-message cap -- and
  // crashes the driver. Worse, that copy ran BEFORE the attach/auth gate
  // below, so an unauthenticated (merely-connected) client could trigger it:
  // a pre-attach DoS in the same family as the round-2 auth-timeout fix. The
  // ternary binds a reference without materializing (copying into) a temporary
  // only when BOTH operands are const lvalues of the same type, hence the
  // static empty object rather than a `djson::object()` prvalue.
  static const djson empty_args = djson::object();
  const djson& args =
      (msg.contains("arguments") && msg["arguments"].is_object()) ? msg["arguments"] : empty_args;

  if (cmd == "initialize") {
    send_response(msg, true, capabilities(), nullptr);
    return;
  }

  if (cmd == "attach") {
    const char* pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
    if (pw && *pw) {
      std::string token = json_str(args, "token", "");
      if (!token_matches(token, pw)) {
        debug_message("Debugger: attach rejected (bad token).\n");
        s.last_bad_token = time(nullptr);  // throttles the next attempt
        send_response(msg, false, nullptr, "authentication failed");
        transport_kill_client(true);
        return;
      }
    }
    // The mudlib's say, layered on top of the password/loopback gates above
    // (DESIGN.md's security model, D8). Default DENY, like every other
    // sensitive master gate (valid_ffi): an attached debugger reads any file
    // and any object's variables, so a mudlib must opt in by defining
    // master::valid_debugger(). Gated on !s.attached:
    // handle_request() doesn't otherwise reject a redundant second `attach`
    // on an already-attached session, and that path can run from inside the
    // stop loop (a nested eval_instruction(), safe per DESIGN.md §2.1) --
    // there's no reason to double-invoke the veto for it.
    if (!s.attached) {
      vm::CallResult mret =
          vm::Call(vm::Value::str_constant(s.client_addr.c_str())).safe_apply_master(
              APPLY_VALID_DEBUGGER);
      if (mret.status() == vm::CallResult::kNotFound) {
        debug_message(
            "Debugger: attach from %s denied: the master object does not define "
            "valid_debugger(string remote_ip). Define it (returning 1 to allow) to use "
            "the debugger.\n",
            s.client_addr.c_str());
        send_response(msg, false, nullptr,
                      "attach denied: the mud's master object must define valid_debugger()");
        transport_kill_client(true);
        return;
      }
      // An apply that errors, or returns 0 (or a promise), denies.
      if (!master_approved(mret, "valid_debugger")) {
        debug_message("Debugger: attach denied by master::valid_debugger() for %s.\n",
                      s.client_addr.c_str());
        send_response(msg, false, nullptr, "attach denied");
        transport_kill_client(true);
        return;
      }
    }
    s.authed = true;
    s.attached = true;
    s.poll_countdown = kPollEvery;
    update_flags();
    debug_message("Debugger: client attached.\n");
    send_response(msg, true, djson::object(), nullptr);
    send_event("initialized", djson::object());
    return;
  }

  if (cmd == "disconnect") {
    send_response(msg, true, djson::object(), nullptr);
    debug_message("Debugger: client disconnected.\n");
    detach_client(true);
    return;
  }

  if (!s.attached) {
    send_response(msg, false, nullptr, "not attached");
    return;
  }

  // ---- attached-state requests ----
  if (cmd == "configurationDone") {
    send_response(msg, true, djson::object(), nullptr);
  } else if (cmd == "setBreakpoints") {
    send_response(msg, true, set_breakpoints_request(args), nullptr);
  } else if (cmd == "setFunctionBreakpoints") {
    send_response(msg, true, set_function_breakpoints_request(args), nullptr);
  } else if (cmd == "setExceptionBreakpoints") {
    s.break_uncaught = false;
    s.break_all = false;
    if (args.contains("filters")) {
      for (const auto& f : args["filters"]) {
        if (!f.is_string()) {
          continue;  // a non-string filter entry is not one we advertised
        }
        std::string name = f.get<std::string>();
        if (name == "uncaught") {
          s.break_uncaught = true;
        } else if (name == "all") {
          s.break_all = true;
        }
      }
    }
    send_response(msg, true, djson::object(), nullptr);
  } else if (cmd == "threads") {
    send_response(msg, true, build_threads(), nullptr);
  } else if (cmd == "pause") {
    arm_pause("pause", nullptr);
    send_response(msg, true, djson::object(), nullptr);
  } else if (cmd == "continue") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      send_response(msg, true, djson{{"allThreadsContinued", true}}, nullptr);
      s.resume = true;
    }
  } else if (cmd == "next" || cmd == "stepIn" || cmd == "stepOut") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      arm_step(cmd == "next" ? StepMode::kOver
                             : (cmd == "stepIn" ? StepMode::kIn : StepMode::kOut),
               json_str(args, "granularity", "") == "instruction");
      send_response(msg, true, djson::object(), nullptr);
      s.resume = true;
    }
  } else if (cmd == "disassemble") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      std::string err;
      djson body = disassemble_request(args, err);
      if (err.empty()) {
        send_response(msg, true, std::move(body), nullptr);
      } else {
        send_response(msg, false, nullptr, err.c_str());
      }
    }
  } else if (cmd == "stackTrace") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      int const tid = json_arg_int(args, "threadId", 1);
      send_response(msg, true,
                    tid == 1 ? build_stack_trace(json_arg_int(args, "startFrame", 0),
                                                 json_arg_int(args, "levels", 0))
                             : build_coroutine_stack(tid),
                    nullptr);
    }
  } else if (cmd == "scopes") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      send_response(msg, true, build_scopes(json_arg_int(args, "frameId", 0)), nullptr);
    }
  } else if (cmd == "variables") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      send_response(msg, true,
                    build_variables(json_arg_int(args, "variablesReference", 0),
                                    json_arg_int(args, "start", 0),
                                    json_arg_int(args, "count", 0)),
                    nullptr);
    }
  } else if (cmd == "setVariable") {
    if (!s.stopped) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      std::string err;
      djson body = set_variable_request(args, err);
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, body, nullptr);
      }
    }
  } else if (cmd == "evaluate") {
    if (s.stopped) {
      std::string err;
      djson body = evaluate_request(args, err);
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, body, nullptr);
      }
    } else if (!s.in_hook && !args.contains("frameId") && json_str(args, "context", "") != "hover") {
      std::string err;
      djson body = evaluate_object_request(args, err);
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, body, nullptr);
      }
    } else {
      send_response(msg, false, nullptr, "evaluation is available while the VM is stopped");
    }
  } else if (cmd == "exceptionInfo") {
    send_response(msg, true,
                  djson{{"exceptionId", "LPC Error"},
                        {"description", s.last_error},
                        {"breakMode", s.last_error_caught ? "always" : "unhandled"}},
                  nullptr);
  } else if (cmd == "source") {
    std::string path = json_str(args, "path", "");
    if (path.empty() && args.contains("source") && args["source"].is_object()) {
      path = json_str(args["source"], "path", "");
    }
    std::string content, err;
    if (read_mudlib_file(path, content, err)) {
      send_response(msg, true, djson{{"content", content}}, nullptr);
    } else {
      send_response(msg, false, nullptr, err.c_str());
    }
  } else if (cmd == "loadedSources") {
    send_response(msg, true, build_loaded_sources(), nullptr);
  } else if (cmd == "fluffos_objects" || cmd == "fluffos/objects") {
    send_response(msg, true,
                  build_objects_list(json_str(args, "filter", ""), json_arg_int(args, "start", 0),
                                     json_arg_int(args, "count", 0)),
                  nullptr);
  } else if (cmd == "fluffos_object" || cmd == "fluffos/object") {
    send_response(msg, true, build_object_info(json_str(args, "name", "")), nullptr);
  } else if (cmd == "fluffos_files" || cmd == "fluffos/files") {
    send_response(msg, true, build_file_list(json_str(args, "path", "/")), nullptr);
  } else if (cmd == "fluffos_eval" || cmd == "fluffos/eval") {
    if (!s.stopped && s.in_hook) {
      send_response(msg, false, nullptr, "cannot evaluate while an instruction hook is active");
    } else {
      std::string err;
      djson body = (s.stopped && args.contains("frameId")) ? evaluate_request(args, err)
                                                           : evaluate_object_request(args, err);
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, body, nullptr);
      }
    }
  } else {
    send_response(msg, false, nullptr, "unsupported request");
  }
} catch (const std::exception& e) {
  // Last-resort boundary: dispatch runs inside the libwebsockets C callback,
  // so ANY C++ exception unwinding out of here (a JSON type coercion on a
  // malformed argument, a numeric parse, etc.) would cross a C frame and
  // abort the whole driver. A hostile-or-buggy client must never be able to
  // do that; drop the offending request with a best-effort failure response
  // instead. Every branch above builds its response as the LAST statement,
  // so a throw always precedes that branch's send_response -- this cannot
  // double-respond for the same request.
  debug_message("Debugger: request '%s' failed: %s.\n", json_str(msg, "command", "").c_str(),
                e.what());
  send_response(msg, false, nullptr, "internal error handling request");
} catch (const char* e) {
  debug_message("Debugger: request '%s' aborted by LPC error: %s.\n",
                json_str(msg, "command", "").c_str(), e ? e : "");
  send_response(msg, false, nullptr, "internal error handling request");
}

}  // namespace

void send_event(const char* event, djson body) {
  auto& s = g_session;
  djson e = {{"seq", s.out_seq++}, {"type", "event"}, {"event", event}, {"body", std::move(body)}};
  transport_send(e);
}

void update_flags() {
  auto& s = g_session;
  uint32_t f = 0;
  if (s.attached) {
    f |= LPC_DEBUG_ATTACHED;
    if (!s.bp_addrs.empty()) {
      f |= LPC_DEBUG_BREAKPOINTS;
    }
    if (s.step_mode != StepMode::kNone) {
      f |= LPC_DEBUG_STEPPING;
    }
    if (s.pause_pending) {
      f |= LPC_DEBUG_PAUSE_ARMED;
    }
  }
  g_lpc_debug_flags = f;
}

void dispatch_message(const std::string& text) {
  auto& s = g_session;
  if (!s.authed && ++s.pre_auth_msgs > kMaxPreAuthMsgs) {
    debug_message("Debugger: closing client that sent %d messages without attaching.\n",
                  s.pre_auth_msgs);
    transport_kill_client(false);
    return;
  }
  djson msg = djson::parse(text, nullptr, false);
  if (msg.is_discarded() || !msg.is_object()) {
    if (s.bad_msgs_logged++ < kMaxBadMsgLogs) {
      debug_message("Debugger: ignoring unparseable message.\n");
    }
    return;
  }
  if (json_str(msg, "type", "") == "request") {
    handle_request(msg);
  }
}

void on_client_established(struct lws* wsi, bool raw) {
  auto& s = g_session;
  s.client = wsi;
  s.client_raw = raw;
  s.authed = false;
  s.connect_time = time(nullptr);
  s.inbuf.clear();
  s.outq.clear();
  s.outq_bytes = 0;
  s.pre_auth_msgs = 0;
  s.bad_msgs_logged = 0;
  s.pending_close = false;
  char addr[64] = {0};
  lws_get_peer_simple(wsi, addr, sizeof(addr));
  s.client_addr = addr;
  debug_message("Debugger: client connected from %s, waiting for attach.\n", s.client_addr.c_str());
}

void on_client_closed(struct lws* wsi) {
  auto& s = g_session;
  if (wsi != s.client) {
    return;
  }
  s.client = nullptr;
  s.pending_close = false;
  debug_message("Debugger: client connection closed.\n");
  detach_client(false);
}

void detach_client(bool close_socket) {
  auto& s = g_session;
  breakpoints_clear_all();
  s.step_mode = StepMode::kNone;
  s.step_await_coro = 0;
  s.step_file.clear();
  s.step_line = 0;
  s.step_instruction = false;
  s.pause_pending = false;
  s.pause_reason = nullptr;
  s.pause_desc = nullptr;
  s.break_uncaught = false;
  s.break_all = false;
  s.attached = false;
  s.authed = false;
  s.handles.clear();
  eval_cache_clear();  // frees programs only; runs no LPC
  s.prog_ids.clear();
  s.id_progs.clear();
  if (s.stopped) {
    // Never leave the mud frozen because the client went away.
    s.resume = true;
  }
  update_flags();
  if (close_socket && s.client) {
    transport_kill_client(true);
  }
}

// Release what setVariable displaced (Session::displaced). Only safe with no
// LPC on the stack: a detach can happen inside the stop loop, and the paused
// instruction then resumes into these. Called from the main-loop pump, which
// fires from the idle event loop, and at shutdown.
void release_displaced() {
  auto& s = g_session;
  if (s.attached) {
    return;  // still in use by this session
  }
  for (auto& v : s.displaced) {
    free_svalue(&v, "debugger displaced");
  }
  s.displaced.clear();
}

void debugger_tick() {
  auto& s = g_session;
  if (s.client && !s.authed && time(nullptr) - s.connect_time > kAuthTimeoutSecs) {
    debug_message("Debugger: closing client that failed to attach within %ds.\n",
                  kAuthTimeoutSecs);
    transport_kill_client(false);
  }
}

// Stop the world.  Runs inside the instruction hook (or the error hook), so
// the whole driver is parked in eval_instruction(): servicing ONLY the
// debugger's private event base here means no other driver event can fire.
void enter_stopped(const char* reason, int hit_bp_id, const char* desc, const char* text) {
  auto& s = g_session;
  if (s.stopped || !s.attached || !s.client) {
    return;
  }
  // One-shot arms are consumed by stopping.
  s.step_mode = StepMode::kNone;
  s.step_await_coro = 0;
  s.step_file.clear();
  s.step_instruction = false;
  s.pause_pending = false;
  update_flags();

  // The eval limit is a wall-clock POSIX timer (SIGVTALRM -> outoftime); a
  // multi-minute pause would fire it and abort the evaluation on resume.
  // Disarm now (set_eval(0) zeroes it_value = disarmed, and clears
  // outoftime), re-arm a fresh budget on resume.
  s.saved_eval = get_eval();
  set_eval(0);

  djson body = {{"reason", reason}, {"threadId", 1}, {"allThreadsStopped", true}};
  if (hit_bp_id) {
    body["hitBreakpointIds"] = djson::array({hit_bp_id});
  }
  if (desc) {
    body["description"] = desc;
  }
  if (text) {
    body["text"] = text;
  }
  send_event("stopped", std::move(body));

  s.stopped = true;
  s.resume = false;
  while (!s.resume && s.client) {
    transport_wait();
  }
  s.stopped = false;
  s.resume = false;
  s.handles.clear();

  // Fresh full budget: debugging already distorts wall-clock timing, and
  // resuming with a nearly-expired budget would abort the stepped code.
  set_eval(max_eval_cost > 0 ? max_eval_cost : 1000000);
  update_flags();
}

}  // namespace dbg

// ---------------------------------------------------------------------------
// Hook API (called from core driver code; see debug_hook.h)
// ---------------------------------------------------------------------------

void lpc_debugger_init() {
  dbg::TransportConfig cfg;
  cfg.ws_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  cfg.tcp_port = CONFIG_INT(__RC_DEBUGGER_TCP_PORT__);
  if (cfg.ws_port <= 0 && cfg.tcp_port <= 0) {
    return;
  }
  const char* addr = CONFIG_STR(__RC_DEBUGGER_ADDRESS__);
  if (!addr || !*addr) {
    addr = "127.0.0.1";
  }
  const char* pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
  if (!dbg::is_loopback(addr) && (!pw || !*pw)) {
    debug_message(
        "Debugger: REFUSING to listen on non-loopback address %s without a "
        "'debugger password'; debugger disabled.\n",
        addr);
    return;
  }
  cfg.address = addr;
  const char* tls = CONFIG_STR(__RC_DEBUGGER_TLS__);
  if (tls && *tls) {
    if (cfg.ws_port <= 0) {
      debug_message(
          "Debugger: 'debugger tls' only applies to 'debugger port' (not 'debugger tcp port').\n");
    } else {
      // Same syntax and path rules as external_port_N_tls.
      char cert[256] = {0}, key[256] = {0};
      if (sscanf(tls, "cert=%255s key=%255s", cert, key) != 2) {
        debug_message(
            "Debugger: 'debugger tls' must be 'cert=<file> key=<file>'; debugger disabled.\n");
        return;
      }
      std::error_code ec;
      auto const root = ghc::filesystem::u8path(CONFIG_STR(__MUD_LIB_DIR__));
      auto const cert_path = ghc::filesystem::absolute(root / cert, ec);
      auto const key_path = ghc::filesystem::absolute(root / key, ec);
      if (ec || !ghc::filesystem::exists(cert_path, ec) || !ghc::filesystem::exists(key_path, ec)) {
        debug_message("Debugger: 'debugger tls' cert or key file missing; debugger disabled.\n");
        return;
      }
      cfg.tls_cert = cert_path.string();
      cfg.tls_key = key_path.string();
    }
  }
  if (!dbg::transport_init(cfg)) {
    debug_message("Debugger: failed to listen on %s (port %d, tcp port %d); debugger disabled.\n",
                  addr, cfg.ws_port, cfg.tcp_port);
    return;
  }
  auto& s = dbg::g_session;
  s.enabled = true;
  // Pump the private base from the main loop while the VM is idle.
  s.pump_ev = event_new(
      g_event_base, -1, EV_PERSIST,
      [](evutil_socket_t, short, void*) {
        // Main loop, idle: no LPC is on the stack here.
        dbg::release_displaced();
        dbg::transport_pump();
        dbg::debugger_tick();
      },
      nullptr);
  struct timeval tv = {0, 50 * 1000};
  event_add(s.pump_ev, &tv);
  if (cfg.ws_port > 0) {
    debug_message("Debugger: listening on %s:%d (DAP over %s, subprotocol \"dap\").\n", addr,
                  cfg.ws_port, cfg.tls_cert.empty() ? "websocket" : "TLS websocket");
  }
  if (cfg.tcp_port > 0) {
    debug_message("Debugger: listening on %s:%d (DAP over TCP, Content-Length framing).\n", addr,
                  cfg.tcp_port);
  }
}

void lpc_debugger_shutdown() {
  auto& s = dbg::g_session;
  if (!s.enabled) {
    return;
  }
  if (s.attached && s.client) {
    dbg::send_event("terminated", dbg::djson::object());
    dbg::transport_pump();
  }
  dbg::detach_client(true);
  dbg::release_displaced();
  if (s.pump_ev) {
    event_free(s.pump_ev);
    s.pump_ev = nullptr;
  }
  dbg::transport_shutdown();
  s.enabled = false;
}

void lpc_debugger_instruction_hook() {
  auto& s = dbg::g_session;
  if (s.in_hook || s.stopped || s.in_eval) {
    return;
  }
  s.in_hook = true;

  const char* reason = nullptr;
  const char* desc = nullptr;
  int hit_bp = 0;
  uint32_t flags = g_lpc_debug_flags;

  if (flags & LPC_DEBUG_PAUSE_ARMED) {
    reason = s.pause_reason ? s.pause_reason : "pause";
    desc = s.pause_desc;
  }
  std::string bp_error;
  if (!reason && (flags & LPC_DEBUG_BREAKPOINTS)) {
    auto it = s.bp_addrs.find(pc);
    if (it != s.bp_addrs.end()) {
      int const id = it->second;  // `it` may not survive a condition's LPC
      switch (dbg::breakpoint_hit(id, bp_error)) {
        case dbg::BpAction::kStop:
          reason = dbg::is_function_breakpoint(id) ? "function breakpoint" : "breakpoint";
          hit_bp = id;
          break;
        case dbg::BpAction::kStopError:
          // A broken condition or log message stops, with the reason, rather
          // than silently never (or always) stopping.
          reason = "exception";
          desc = "Breakpoint condition failed";
          s.last_error = bp_error;
          s.last_error_caught = true;
          break;
        case dbg::BpAction::kSkip:
          break;
      }
    }
  }
  if (!reason && (flags & LPC_DEBUG_STEPPING) && s.step_mode != dbg::StepMode::kNone) {
    intptr_t d = csp - &control_stack[0];
    bool stop = false;
    if (d < s.step_depth) {
      // Returned (or unwound) past the stepped frame: stop for every mode.
      stop = true;
    } else if (s.step_mode == dbg::StepMode::kIn && d > s.step_depth) {
      stop = true;  // stepped into a callee
    } else if (d == s.step_depth && s.step_mode != dbg::StepMode::kOut && s.step_instruction) {
      stop = true;  // granularity "instruction": every opcode is a step
    } else if (d == s.step_depth && s.step_mode != dbg::StepMode::kOut) {
      const char* file;
      int line;
      get_explicit_line_number_info(pc + 1, current_prog, &file, &line);
      if (line != s.step_line || (!file ? !s.step_file.empty() : s.step_file != file)) {
        stop = true;
      }
    }
    if (stop) {
      reason = "step";
    }
  }

  if (reason) {
    dbg::enter_stopped(reason, hit_bp, desc, bp_error.empty() ? nullptr : bp_error.c_str());
  } else if (flags & LPC_DEBUG_ATTACHED) {
    // Service the transport from inside long evaluations so `pause` can
    // interrupt a runaway loop that never returns to the main event loop.
    if (--s.poll_countdown <= 0) {
      s.poll_countdown = dbg::kPollEvery;
      dbg::transport_pump();
      dbg::debugger_tick();
    }
  }
  s.in_hook = false;
}

void lpc_debugger_on_error(const char* err, int caught) {
  auto& s = dbg::g_session;
  if (!s.attached || s.stopped || s.in_error_hook || s.in_hook || s.in_eval) {
    return;
  }
  if (!(s.break_all || (s.break_uncaught && !caught))) {
    return;
  }
  s.in_error_hook = true;
  s.last_error = err ? err : "";
  s.last_error_caught = caught != 0;
  dbg::enter_stopped("exception", 0, caught ? "Caught LPC error" : "Uncaught LPC error", err);
  s.in_error_hook = false;
}

void lpc_debugger_on_program_loaded(program_t* prog) {
  dbg::eval_cache_clear();
  dbg::breakpoints_on_program_loaded(prog);
}

void lpc_debugger_on_program_freed(program_t* prog) {
  dbg::eval_cache_clear();
  dbg::breakpoints_on_program_freed(prog);
  dbg::program_ids_forget(prog);
  auto it = dbg::g_local_names.find(prog);
  if (it != dbg::g_local_names.end()) {
    lpc_local_names_t** table = it->second;
    for (int i = 0; i < prog->num_functions_defined; i++) {
      lpc_local_names_free(table[i]);
    }
    FREE(table);
    dbg::g_local_names.erase(it);
  }
}

void lpc_debugger_adopt_local_names(program_t* prog, lpc_local_names_t** table) {
  dbg::g_local_names[prog] = table;
}

void lpc_local_names_free(lpc_local_names_t* names) {
  if (!names) {
    return;
  }
  for (int i = 0; i < names->count; i++) {
    if (names->names[i]) {
      free_string(names->names[i]);
    }
  }
  FREE(names);
}

lpc_local_names_t** lpc_debugger_local_names(const program_t* prog) {
  if (dbg::g_local_names.empty()) {
    return nullptr;
  }
  auto it = dbg::g_local_names.find(prog);
  return it == dbg::g_local_names.end() ? nullptr : it->second;
}

int lpc_debugger_attached() { return dbg::g_session.attached ? 1 : 0; }

void lpc_debugger_on_coroutine_parked(uint64_t id, intptr_t async_depth) {
  auto& s = dbg::g_session;
  // Only a step that started inside this body follows it: its baseline is at
  // or above the body's async frame. A step that started in a CALLER (e.g.
  // `next` over `x = f()` where f awaits) keeps its normal rule and stops on
  // the caller's next line, which is right -- f() returned a promise.
  if (s.step_mode == dbg::StepMode::kNone || s.step_mode == dbg::StepMode::kOut ||
      s.step_depth < async_depth) {
    return;
  }
  s.step_await_coro = id;
  s.step_await_mode = s.step_mode;
  s.step_mode = dbg::StepMode::kNone;  // nothing stops until it resumes
  dbg::update_flags();
}

void lpc_debugger_on_coroutine_resumed(uint64_t id) {
  auto& s = dbg::g_session;
  if (s.step_await_coro == 0 || s.step_await_coro != id) {
    return;
  }
  s.step_await_coro = 0;
  // Continue the same step from the restored frame. The resume point is the
  // tail of the `await` statement (its result is still being stored), so the
  // step's line baseline (step_file/step_line, from when it was armed) is
  // kept and only the depth is re-based: it stops when execution leaves the
  // await's line, i.e. on the next line of this body.
  s.step_mode = s.step_await_mode;
  s.step_await_mode = dbg::StepMode::kNone;
  s.step_depth = csp - &control_stack[0];
  dbg::update_flags();
}

void lpc_debugger_on_coroutine_freed(uint64_t id) {
  auto& s = dbg::g_session;
  if (s.step_await_coro == 0 || s.step_await_coro != id) {
    return;
  }
  s.step_await_coro = 0;
  dbg::send_event("output",
                  {{"category", "console"},
                   {"output",
                    "The async function being stepped will not resume (cancelled, or its object "
                    "was destructed or recompiled); continuing.\n"}});
}

int lpc_debugger_held_values(struct svalue_t** out) {
  auto& d = dbg::g_session.displaced;
  *out = d.empty() ? nullptr : d.data();
  return static_cast<int>(d.size());
}

void lpc_debugger_mark_programs(void (*mark)(program_t*)) {
  if (!mark) {
    return;
  }
  for (const auto& [key, prog] : dbg::g_session.eval_cache) {
    mark(prog);
  }
  for (program_t* prog : dbg::g_session.active_eval_progs) {
    mark(prog);
  }
}

int lpc_debugger_wants_local_names() {
  // Deliberately keyed on the raw config value, not g_session.enabled: the
  // documented contract (rc.cc, DESIGN.md §9) is "on whenever 'debugger
  // port' is set", independent of whether the listener actually managed to
  // bind. Keeping this a pure config predicate also makes it exercisable
  // from a unit test without standing up a real socket.
  return CONFIG_INT(__RC_DEBUGGER_PORT__) > 0 || CONFIG_INT(__RC_DEBUGGER_TCP_PORT__) > 0 ? 1 : 0;
}

void lpc_debugger_break() {
  auto& s = dbg::g_session;
  if (!s.attached) {
    return;  // hard requirement: exact no-op when no debugger is attached
  }
  s.pause_pending = true;
  s.pause_reason = "breakpoint";
  s.pause_desc = "debug_break()";
  dbg::update_flags();
}

// ---------------------------------------------------------------------------

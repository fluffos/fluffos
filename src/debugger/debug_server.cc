// Debugger session core: lifecycle, the eval-loop instruction hook, the
// stop-the-world loop, and DAP request dispatch.  See DESIGN.md.

#include "base/std.h"

#include <event2/event.h>

#include <exception>
#include <string_view>

#include "applies_table.autogen.h"
#include "backend.h"
#include "vm/internal/base/efun_args.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/hooks.h"
#include "vm/internal/master.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"
#include "debugger/eval.h"

uint32_t g_lpc_debug_flags = 0;
int g_lpc_debug_poll_countdown = dbg::kPollEvery;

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

void send_response(const djson& request, bool success, djson body, const char* message) {
  auto& s = g_session;
  djson resp = {{"seq", s.out_seq++},
                {"type", "response"},
                {"request_seq", json_arg_int(request, "seq", 0)},
                {"command", json_str(request, "command", "")},
                {"success", success}};
  if (!body.is_null()) {
    resp["body"] = std::move(body);
  }
  if (message) {
    resp["message"] = message;
  }
  transport_send(resp);
}

void maybe_send_invalidated(bool invalidated) {
  auto& s = g_session;
  if (invalidated && s.client_supports_invalidated) {
    send_event("invalidated", {{"areas", djson::array({"variables"})}});
  }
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

bool is_real_frame(const control_stack_t* p) {
  short const kind = frame_kind(p->framekind);
  return kind != FRAME_CATCH && kind != FRAME_FAKE;
}

intptr_t suspended_real_frames() {
  intptr_t n = 0;
  hooks_for_each_suspended_stack(
      nullptr,
      [](control_stack_t* cbase, control_stack_t* csp_inclusive, void* ctx) {
        auto* count = static_cast<intptr_t*>(ctx);
        if (!cbase || !csp_inclusive || csp_inclusive < cbase) {
          return;
        }
        for (const control_stack_t* p = cbase; p <= csp_inclusive; p++) {
          if (is_real_frame(p)) {
            (*count)++;
          }
        }
      },
      &n);
  return n;
}

// 0-based logical frame depth excluding FRAME_CATCH / FRAME_FAKE so `next`
// and `stepOut` treat catch{} / acatch() transparently, counting suspended
// caller stacks when executing inside an LPC hook. Returns -1 if empty.
intptr_t logical_depth_at(const control_stack_t* top) {
  intptr_t n = suspended_real_frames();
  if (top && top >= &control_stack[0]) {
    for (const control_stack_t* p = &control_stack[0]; p <= top; p++) {
      if (is_real_frame(p)) {
        n++;
      }
    }
  }
  return n - 1;
}

intptr_t logical_depth_fast(const control_stack_t* cur) {
  auto& s = g_session;
  if (!cur || cur < &control_stack[0]) {
    invalidate_step_depth_cache();
    return suspended_real_frames() - 1;
  }
  if (s.step_depth_csp == cur && s.step_depth_cbase == control_stack) {
    return s.step_depth_cached;
  }
  bool const cur_real = is_real_frame(cur);
  if (s.step_depth_csp && s.step_depth_cbase == control_stack) {
    if (cur == s.step_depth_csp + 1) {
      s.step_depth_cached += cur_real ? 1 : 0;
      s.step_depth_csp = cur;
      s.step_depth_top_is_real = cur_real;
      return s.step_depth_cached;
    }
    if (cur == s.step_depth_csp - 1) {
      s.step_depth_cached -= s.step_depth_top_is_real ? 1 : 0;
      s.step_depth_csp = cur;
      s.step_depth_top_is_real = cur_real;
      return s.step_depth_cached;
    }
  }
  intptr_t const d = logical_depth_at(cur);
  s.step_depth_csp = cur;
  s.step_depth_cbase = control_stack;
  s.step_depth_cached = d;
  s.step_depth_top_is_real = cur_real;
  return d;
}

// Arm a one-shot stop at the next executed instruction.
// Stepping and pause are mutually exclusive: arming a pause clears any step in flight.
void arm_pause(const char* reason, const char* desc) {
  auto& s = g_session;
  clear_step_state();
  s.pause_reason = reason;
  s.pause_desc = desc;
  if (s.is_resuming()) {
    s.run_state = RunState::kResumingPauseArmed;
  } else if (s.run_state == RunState::kStopped) {
    // Still inside the stop loop. Leaving kStopped would resume the VM before
    // the client continues; remember the pause so continue keeps it.
    s.run_state = RunState::kStoppedPauseArmed;
  } else if (!s.is_stopped()) {
    s.run_state = RunState::kPauseArmed;
  }
  update_flags();
}

void arm_step(StepMode mode, bool instruction) {
  auto& s = g_session;
  intptr_t const depth = logical_depth_at(csp);
  clear_step_state();
  s.pause_reason = nullptr;
  s.pause_desc = nullptr;
  if (mode == StepMode::kOut && depth <= 0) {
    update_flags();
    return;
  }
  s.step_mode = mode;
  s.step_instruction = instruction;
  s.step_depth = depth;
  if (current_prog) {
    const char* file;
    int line;
    char* qpc = s.stopped_post_fetch ? pc : pc + 1;
    char* const end_pc = current_prog->program + current_prog->program_size;
    if (qpc > end_pc) {
      qpc = end_pc;
    }
    get_explicit_line_number_info(qpc, current_prog, &file, &line);
    s.step_file = file ? file : "";
    s.step_line = line;
  }
  update_flags();
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
bool step_pc_same_baseline_slow() {
  auto& s = g_session;
  const char* out_file = nullptr;
  int out_line = 0;
  if (!current_prog || !current_prog->line_info || !current_prog->file_info ||
      !current_prog->program || pc < current_prog->program ||
      pc >= current_prog->program + current_prog->program_size) {
    get_explicit_line_number_info(pc + 1, current_prog, &out_file, &out_line);
    return out_line == s.step_line && (!out_file ? s.step_file.empty() : s.step_file == out_file);
  }
  lpc_file_info_t* fi = current_prog->file_info;
  auto* li_end = reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(fi) + fi[0]);
  unsigned char* lns = current_prog->line_info;
  int const idx = static_cast<int>(pc - current_prog->program);
  int off = idx + 1;
  int run_start = 0;
  int run_end = 0;
  ADDRESS_TYPE abs_line = 0;
  bool found = false;
  while (lns + 1 + sizeof(ADDRESS_TYPE) <= li_end) {
    int const sz = *lns;
    run_start = run_end;
    run_end = run_start + sz;
    if (off <= sz) {
#if !defined(USE_32BIT_ADDRESSES)
      COPY_SHORT(&abs_line, lns + 1);
#else
      COPY4(&abs_line, lns + 1);
#endif
      found = true;
      break;
    }
    off -= sz;
    lns += sizeof(ADDRESS_TYPE) + 1;
  }
  if (!found) {
    get_explicit_line_number_info(pc + 1, current_prog, &out_file, &out_line);
    return out_line == s.step_line && (!out_file ? s.step_file.empty() : s.step_file == out_file);
  }
  int file_idx = 0;
  int line = 0;
  translate_absolute_line(abs_line, &fi[2], &file_idx, &line, &fi[fi[1]]);
  const char* file = (file_idx >= 1 && file_idx <= current_prog->num_strings)
                         ? current_prog->strings[file_idx - 1]
                         : nullptr;
  if (!file) {
    file = current_prog->filename ? current_prog->filename : "";
  }
  s.step_run_prog = current_prog;
  s.step_run_lo = current_prog->program + run_start;
  s.step_run_hi = current_prog->program + run_end;
  s.step_run_same_baseline = (line == s.step_line && s.step_file == file);
  return s.step_run_same_baseline;
}

inline bool step_pc_same_baseline() {
  auto& s = g_session;
  if (s.step_run_prog == current_prog && pc >= s.step_run_lo && pc < s.step_run_hi) {
    return s.step_run_same_baseline;
  }
  return step_pc_same_baseline_slow();
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void fill_bp_cache_slot(BpCacheSlot& slot, const program_t* prog) {
  auto& s = g_session;
  slot.prog = prog;
  auto bit = prog ? s.bp_by_prog.find(const_cast<program_t*>(prog)) : s.bp_by_prog.end();
  if (bit == s.bp_by_prog.end()) {
    slot.lo = nullptr;
    slot.hi = nullptr;
    slot.pc_mask = 0;
    return;
  }
  slot.lo = bit->second.lo;
  slot.hi = bit->second.hi;
  slot.pc_mask = bit->second.pc_mask;
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
bool handle_breakpoint_hit() {
  auto& s = g_session;
  auto it = s.bp_addrs.find(pc);
  if (it == s.bp_addrs.end() || it->second.empty()) {
    return false;
  }

  // Copy matching breakpoint ids out of s.bp_addrs: emitting an output event
  // inside the loop can hit kMaxOutqBytes in transport_send() and synchronously
  // detach_client() -> breakpoints_clear_all(), invalidating s.bp_addrs/s.bp_by_id.
  const std::vector<int>& src_ids = it->second;
  int small_ids[8];
  std::vector<int> spill_ids;
  size_t const id_count = src_ids.size();
  const int* id_ptr = small_ids;
  if (id_count <= std::size(small_ids)) {
    std::copy(src_ids.begin(), src_ids.end(), small_ids);
  } else {
    spill_ids = src_ids;
    id_ptr = spill_ids.data();
  }
  FrameRegs top_frame;
  bool tried_frame = false;
  const FrameRegs* frame_ptr = nullptr;
  auto ensure_frame = [&]() -> const FrameRegs* {
    if (!tried_frame) {
      tried_frame = true;
      if (get_frame_regs(0, top_frame)) {
        frame_ptr = &top_frame;
      }
    }
    return frame_ptr;
  };

  const char* hit_file = nullptr;
  int hit_line = 0;
  bool got_line = false;

  int single_stop = -1;
  std::vector<int> multi_stops;
  auto record_stop = [&](int id) {
    if (single_stop < 0) {
      single_stop = id;
    } else {
      if (multi_stops.empty()) multi_stops.push_back(single_stop);
      multi_stops.push_back(id);
    }
  };

  for (size_t idx = 0; idx < id_count; idx++) {
    int const id = id_ptr[idx];
    auto bit = s.bp_by_id.find(id);
    if (bit == s.bp_by_id.end() || !bit->second) {
      record_stop(id);
      continue;
    }
    SrcBp& bp = *bit->second;
    std::string log_text;
    std::string err_text;
    BpHitAction action = BpHitAction::kStop;
    if (bp.condition_ast) {
      action = evaluate_breakpoint_hit(bp, ensure_frame(), &log_text, &err_text);
    } else if (!bp.log_message.empty()) {
      if (!breakpoint_hit_should_stop(bp)) {
        action = BpHitAction::kSkip;
      } else {
        log_text = format_log_message(bp.log_parts, ensure_frame());
        action = BpHitAction::kLog;
      }
    } else {
      action = breakpoint_hit_should_stop(bp) ? BpHitAction::kStop : BpHitAction::kSkip;
    }

    if (!err_text.empty()) {
      send_event("output", {{"category", "console"}, {"output", err_text + "\n"}});
      if (!s.is_attached()) return false;
    }
    if (action == BpHitAction::kLog) {
      if (!got_line) {
        if (const FrameRegs* fr = ensure_frame()) {
          got_line = true;
          frame_line_info(*fr, &hit_file, &hit_line);
        }
      }
      djson ev = {{"category", "console"}, {"output", log_text + "\n"}};
      if (hit_file) {
        ev["source"] = source_json_for_path(hit_file);
        if (hit_line > 0) ev["line"] = hit_line;
      }
      send_event("output", std::move(ev));
      if (!s.is_attached()) return false;
    } else if (action == BpHitAction::kStop) {
      record_stop(id);
    }
  }
  if (!s.is_attached()) return false;
  if (single_stop >= 0) {
    if (multi_stops.empty()) multi_stops.push_back(single_stop);
    const char* reason =
        is_function_breakpoint(multi_stops[0]) ? "function breakpoint" : "breakpoint";
    enter_stopped(reason, &multi_stops, nullptr, nullptr);
    return true;
  }
  return false;
}

void handle_request(const djson& msg) try {
  auto& s = g_session;
  std::string cmd = json_str(msg, "command", "");
  // Bind by const reference -- never COPY arguments (deeply nested payloads).
  static const djson empty_args = djson::object();
  const djson& args =
      (msg.contains("arguments") && msg["arguments"].is_object()) ? msg["arguments"] : empty_args;

  if (cmd == "initialize") {
    s.client_supports_invalidated = args.contains("supportsInvalidatedEvent") &&
                                    args["supportsInvalidatedEvent"].is_boolean() &&
                                    args["supportsInvalidatedEvent"].get<bool>();
    send_response(msg, true, capabilities(), nullptr);
    return;
  }

  if (cmd == "attach") {
    if (s.is_attached()) {
      send_response(msg, false, nullptr, "already attached");
      return;
    }
    if (s.is_closing()) {
      send_response(msg, false, nullptr, "connection closing");
      return;
    }
    const char* pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
    if (pw && *pw) {
      std::string token = json_str(args, "token", "");
      if (!token_matches(token, pw)) {
        debug_message("Debugger: attach rejected (bad token).\n");
        record_bad_token_ip(s.client_addr);
        send_response(msg, false, nullptr, "authentication failed");
        transport_kill_client(true);
        return;
      }
    }
    {
      EvalLimitSnapshot saved_eval = eval_limit_save();
      set_eval(max_eval_cost > 0 ? max_eval_cost : 1000000);
      DEFER { eval_limit_restore(saved_eval); };

      struct bufferevent* const start_client = s.client;
      vm::CallResult mret = vm::Call(std::string_view(s.client_addr)).safe_apply_master(
          APPLY_VALID_DEBUGGER);
      if (s.client != start_client || s.is_attached() || s.is_closing()) {
        return;
      }
      if (mret.status() == vm::CallResult::kNotFound) {
        debug_message(
            "Debugger: attach from %s denied: the master object does not define "
            "valid_debugger(string remote_ip). Define it (returning 1 to allow) to use "
            "the debugger.\n",
            s.client_addr.c_str());
        record_bad_token_ip(s.client_addr);
        send_response(msg, false, nullptr,
                      "attach denied: the mud's master object must define valid_debugger()");
        transport_kill_client(true);
        return;
      }
      if (!master_approved(mret, "valid_debugger")) {
        debug_message("Debugger: attach denied by master::valid_debugger() for %s.\n",
                      s.client_addr.c_str());
        record_bad_token_ip(s.client_addr);
        send_response(msg, false, nullptr, "attach denied");
        transport_kill_client(true);
        return;
      }
    }
    std::string root = json_str(args, "localRoot", "");
    if (root.empty()) {
      root = json_str(args, "mudlibRoot", "");
    }
    if (root.size() > kMaxSourcePathBytes) {
      send_response(msg, false, nullptr, "localRoot exceeds maximum length");
      return;
    }
    for (char ch : root) {
      unsigned char const uc = static_cast<unsigned char>(ch);
      if (uc < 0x20 || uc == 0x7f) {
        send_response(msg, false, nullptr, "localRoot contains invalid control characters");
        return;
      }
    }
    for (char& ch : root) {
      if (ch == '\\') {
        ch = '/';
      }
    }
    while (root.size() > 1 && root.back() == '/') {
      root.pop_back();
    }
    s.local_root = std::move(root);

    s.conn_state = ClientConnState::kAttached;
    s.was_authed_session = true;
    g_lpc_debug_poll_countdown = kPollEvery;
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

  if (!s.is_attached()) {
    send_response(msg, false, nullptr, "not attached");
    return;
  }

  // ---- attached-state requests ----
  if (cmd == "configurationDone") {
    send_response(msg, true, djson::object(), nullptr);
  } else if (cmd == "setBreakpoints") {
    std::string err;
    djson body = set_breakpoints_request(args, &err);
    if (body.is_null()) {
      send_response(msg, false, nullptr, err.c_str());
    } else {
      send_response(msg, true, std::move(body), nullptr);
    }
  } else if (cmd == "setFunctionBreakpoints") {
    std::string err;
    djson body = set_function_breakpoints_request(args, &err);
    if (body.is_null()) {
      send_response(msg, false, nullptr, err.c_str());
    } else {
      send_response(msg, true, std::move(body), nullptr);
    }
  } else if (cmd == "setExceptionBreakpoints") {
    s.break_uncaught = false;
    s.break_all = false;
    if (args.contains("filters") && args["filters"].is_array()) {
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
    if (!s.is_stopped()) {
      arm_pause("pause", nullptr);
    }
    send_response(msg, true, djson::object(), nullptr);
  } else if (cmd == "continue") {
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      clear_step_state();
      if (s.run_state == RunState::kStoppedPauseArmed) {
        // debug_break() during this stop: stop again on the next instruction.
        s.run_state = RunState::kResumingPauseArmed;
      } else {
        s.pause_reason = nullptr;
        s.pause_desc = nullptr;
        s.run_state = RunState::kResuming;
      }
      update_flags();
      send_response(msg, true, djson{{"allThreadsContinued", true}}, nullptr);
    }
  } else if (cmd == "next" || cmd == "stepIn" || cmd == "stepOut") {
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      bool const keep_break = s.run_state == RunState::kStoppedPauseArmed;
      const char* const saved_reason = s.pause_reason;
      const char* const saved_desc = s.pause_desc;
      arm_step(cmd == "next" ? StepMode::kOver
                             : (cmd == "stepIn" ? StepMode::kIn : StepMode::kOut),
               json_str(args, "granularity", "") == "instruction");
      if (keep_break) {
        // Pause is checked before stepping, matching the old pause_pending
        // flag: the next instruction stops, and the step is still armed.
        s.pause_reason = saved_reason;
        s.pause_desc = saved_desc;
        s.run_state = RunState::kResumingPauseArmed;
        update_flags();
      } else {
        s.run_state = RunState::kResuming;
      }
      send_response(msg, true, djson::object(), nullptr);
    }
  } else if (cmd == "disassemble") {
    if (!s.is_stopped()) {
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
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      int const tid = json_arg_int(args, "threadId", 1);
      int const start_frame = json_arg_int(args, "startFrame", 0);
      int const levels = json_arg_int(args, "levels", 0);
      send_response(msg, true,
                    tid == 1 ? build_stack_trace(start_frame, levels)
                             : build_coroutine_stack(tid, start_frame, levels),
                    nullptr);
    }
  } else if (cmd == "scopes") {
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      send_response(msg, true, build_scopes(json_arg_int(args, "frameId", 0)), nullptr);
    }
  } else if (cmd == "variables") {
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      send_response(msg, true,
                    build_variables(json_arg_int(args, "variablesReference", 0),
                                    json_arg_int(args, "start", 0),
                                    json_arg_int(args, "count", 0)),
                    nullptr);
    }
  } else if (cmd == "setVariable") {
    if (!s.is_stopped()) {
      send_response(msg, false, nullptr, "not stopped");
    } else {
      std::string err;
      bool invalidated = false;
      djson body = set_variable_request(args, err, &invalidated);
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, std::move(body), nullptr);
        maybe_send_invalidated(invalidated);
      }
    }
  } else if (cmd == "evaluate") {
    if (!s.is_stopped() && json_str(args, "context", "") == "hover") {
      send_response(msg, false, nullptr, "hover evaluation is available while the VM is stopped");
    } else {
      std::string err;
      djson body = evaluate_request(args, err, /*allow_frame=*/s.is_stopped());
      if (body.is_null()) {
        send_response(msg, false, nullptr, err.c_str());
      } else {
        send_response(msg, true, std::move(body), nullptr);
      }
    }
  } else if (cmd == "exceptionInfo") {
    send_response(msg, true,
                  djson{{"exceptionId", "LPC Error"},
                        {"description", s.last_error},
                        {"breakMode", s.last_error_caught ? "always" : "unhandled"}},
                  nullptr);
  } else if (cmd == "source") {
    int src_ref = json_arg_int(args, "sourceReference", 0);
    std::string path = json_str(args, "path", "");
    if (args.contains("source") && args["source"].is_object()) {
      if (src_ref <= 0) {
        src_ref = json_arg_int(args["source"], "sourceReference", 0);
      }
      if (path.empty()) {
        path = json_str(args["source"], "path", "");
      }
    }
    if (src_ref > 0) {
      auto it = s.ref_sources.find(src_ref);
      if (it == s.ref_sources.end()) {
        send_response(msg, false, nullptr, "unknown sourceReference");
        return;
      }
      path = it->second;
    } else {
      path = strip_client_root_prefix(path);
    }
    std::string content, err;
    if (read_mudlib_file(path, content, err)) {
      send_response(msg, true, djson{{"content", std::move(content)}}, nullptr);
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
    send_response(msg, true,
                  build_file_list(json_str(args, "path", "/"), json_arg_int(args, "start", 0),
                                  json_arg_int(args, "count", 0)),
                  nullptr);
  } else if (cmd == "fluffos_eval" || cmd == "fluffos/eval") {
    std::string err;
    djson body = evaluate_request(args, err, /*allow_frame=*/s.is_stopped());
    if (body.is_null()) {
      send_response(msg, false, nullptr, err.c_str());
    } else {
      send_response(msg, true, std::move(body), nullptr);
    }
  } else {
    send_response(msg, false, nullptr, "unsupported request");
  }
} catch (const std::exception& e) {
  debug_message("Debugger: request '%s' failed: %s.\n", json_str(msg, "command", "").c_str(),
                e.what());
  send_response(msg, false, nullptr, "internal error handling request");
} catch (const char* e) {
  debug_message("Debugger: request '%s' aborted by LPC error: %s.\n",
                json_str(msg, "command", "").c_str(), e ? e : "");
  send_response(msg, false, nullptr, "internal error handling request");
} catch (...) {
  debug_message("Debugger: request '%s' failed with unknown exception.\n",
                json_str(msg, "command", "").c_str());
  send_response(msg, false, nullptr, "internal error handling request");
}

}  // namespace

void clear_step_state() noexcept {
  auto& s = g_session;
  s.step_mode = StepMode::kNone;
  s.step_await_coro = 0;
  s.step_await_mode = StepMode::kNone;
  s.step_depth = 0;
  s.step_file.clear();
  s.step_line = 0;
  s.step_instruction = false;
  invalidate_step_run_cache();
  invalidate_step_depth_cache();
}

void invalidate_bp_cache() noexcept {
  for (auto& slot : g_session.bp_cache) {
    slot = {};
  }
}

void invalidate_step_run_cache() noexcept {
  auto& s = g_session;
  s.step_run_prog = nullptr;
  s.step_run_lo = nullptr;
  s.step_run_hi = nullptr;
  s.step_run_same_baseline = false;
}

void invalidate_step_depth_cache() noexcept {
  auto& s = g_session;
  s.step_depth_csp = nullptr;
  s.step_depth_cbase = nullptr;
  s.step_depth_cached = -1;
  s.step_depth_top_is_real = false;
}

void send_event(const char* event, djson body) {
  auto& s = g_session;
  djson e = {{"seq", s.out_seq++}, {"type", "event"}, {"event", event}, {"body", std::move(body)}};
  transport_send(e);
}

void update_flags() noexcept {
  auto& s = g_session;
  uint32_t f = 0;
  if (s.is_attached()) {
    f |= LPC_DEBUG_ATTACHED;
    if (!s.bp_addrs.empty()) {
      f |= LPC_DEBUG_BREAKPOINTS;
    }
    if (s.step_mode != StepMode::kNone) {
      f |= LPC_DEBUG_STEPPING;
    }
    if (s.is_pause_armed()) {
      f |= LPC_DEBUG_PAUSE_ARMED;
    }
  }
  g_lpc_debug_flags = f;
}

void dispatch_message(const std::string& text) {
  auto& s = g_session;
  if (!s.is_attached() && ++s.pre_auth_msgs > kMaxPreAuthMsgs) {
    debug_message("Debugger: closing client that sent %d messages without attaching.\n",
                  s.pre_auth_msgs);
    record_bad_token_ip(s.client_addr);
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

void on_client_established(struct bufferevent* bev, const std::string& peer_addr) {
  auto& s = g_session;
  s.client = bev;
  s.conn_state = ClientConnState::kAuthenticating;
  s.was_authed_session = false;
  s.connect_time_ms = monotonic_ms();
  s.inbuf.clear();
  s.frame_state = {};
  s.outq.clear();
  s.pre_auth_msgs = 0;
  s.bad_msgs_logged = 0;
  s.pending_close_since_ms = 0;
  s.client_addr = peer_addr;
  debug_message("Debugger: client connected from %s, waiting for attach.\n", s.client_addr.c_str());
}

void on_client_closed(struct bufferevent* bev) {
  auto& s = g_session;
  if (bev != s.client) {
    return;
  }
  bool const was_authed = s.was_authed_session || s.is_attached();
  std::string const peer = std::move(s.client_addr);
  s.client = nullptr;
  s.conn_state = ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.client_addr.clear();
  s.pending_close_since_ms = 0;
  if (!was_authed && !peer.empty()) {
    record_bad_token_ip(peer);
  }
  debug_message("Debugger: client connection closed.\n");
  detach_client(false);
}

void detach_client(bool close_socket) {
  auto& s = g_session;
  breakpoints_clear_all();
  clear_step_state();
  invalidate_bp_cache();
  s.pause_reason = nullptr;
  s.pause_desc = nullptr;
  s.break_uncaught = false;
  s.break_all = false;
  s.last_error.clear();
  s.last_error_caught = false;
  s.client_supports_invalidated = false;
  s.local_root.clear();
  s.inbuf.clear();
  s.inbuf.shrink_to_fit();
  s.frame_state = {};
  if (s.enabled) {
    s.outq.clear();
  }
  s.handles.clear();
  s.handle_dedup.clear();
  clear_eval_temps();
  release_displaced();
  s.prog_ids.clear();
  s.id_progs.clear();
  s.disasm_cache.clear();
  s.coro_tids.clear();
  s.tid_coros.clear();
  s.source_refs.clear();
  s.ref_sources.clear();
  s.next_source_ref = 1;
  // Never leave the mud frozen because the client went away: exit any active stop loop
  // cleanly without preserving an armed pause.
  s.run_state = s.in_stop_loop() ? RunState::kResuming : RunState::kRunning;
  if (close_socket && s.client) {
    transport_kill_client(true);
    update_flags();
    return;
  }
  if (!s.client) {
    s.conn_state = ClientConnState::kDisconnected;
    s.was_authed_session = false;
  } else if (s.is_attached()) {
    s.conn_state = ClientConnState::kAuthenticating;
    s.was_authed_session = false;
  }
  update_flags();
}

void release_displaced(bool force) {
  auto& s = g_session;
  if (!force && (s.in_stop_loop() || s.in_hook || csp >= &control_stack[0])) {
    return;  // VM stack may hold in-flight lvalues into these containers
  }
  for (auto& v : s.displaced) {
    free_svalue(&v, "debugger displaced");
  }
  s.displaced.clear();
}

void clear_eval_temps() noexcept {
  auto& s = g_session;
  for (auto& v : s.eval_temps) {
    try {
      free_svalue(&v, "debugger eval_temp");
    } catch (...) {
    }
  }
  s.eval_temps.clear();
  s.eval_temp_ptrs.clear();
  s.eval_temp_bytes = 0;
}

void debugger_tick() {
  auto& s = g_session;
  if (s.client && s.is_closing()) {
    if (monotonic_ms() - s.pending_close_since_ms > kPendingCloseTimeoutMs) {
      debug_message("Debugger: closing unresponsive client after drain timeout.\n");
      transport_kill_client(false);
    }
    return;
  }
  if (s.client && s.conn_state == ClientConnState::kAuthenticating &&
      monotonic_ms() - s.connect_time_ms > kAuthTimeoutSecs * 1000LL) {
    record_bad_token_ip(s.client_addr);
    debug_message("Debugger: closing client that failed to attach within %ds.\n",
                  kAuthTimeoutSecs);
    transport_kill_client(false);
  }
}

#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void enter_stopped(const char* reason, const std::vector<int>* hit_bp_ids, const char* desc,
                   const char* text) {
  auto& s = g_session;
  if (s.in_stop_loop() || !s.is_attached() || !s.client || s.is_closing() ||
      s.in_transport_callback) {
    return;
  }
  clear_step_state();
  s.run_state = RunState::kRunning;
  s.pause_reason = nullptr;
  s.pause_desc = nullptr;
  update_flags();

  djson body = {{"reason", reason}, {"threadId", 1}, {"allThreadsStopped", true}};
  if (hit_bp_ids && !hit_bp_ids->empty()) {
    body["hitBreakpointIds"] = *hit_bp_ids;
  }
  if (desc) {
    body["description"] = desc;
  }
  if (text) {
    body["text"] = text;
  }

  // Pause and snapshot the eval timer / outoftime / hook state while stopped.
  EvalLimitSnapshot saved_eval = eval_limit_save();

  struct StoppedGuard {
    Session& sess;
    EvalLimitSnapshot& eval_snap;
    StoppedGuard(Session& target, EvalLimitSnapshot& ev) : sess(target), eval_snap(ev) {
      sess.run_state = RunState::kStopped;
    }
    ~StoppedGuard() {
      sess.run_state = (sess.run_state == RunState::kResumingPauseArmed) ? RunState::kPauseArmed
                                                                         : RunState::kRunning;
      clear_eval_temps();
      sess.handles.clear();
      sess.handle_dedup.clear();
      if (!eval_snap.outoftime && eval_snap.hook_state.exempt == 0) {
        uint64_t const fresh_us = max_eval_cost > 0 ? max_eval_cost : 1000000;
        constexpr uint64_t kMaxUsForNs = UINT64_MAX / 1000ull;
        eval_snap.timer_ns = (fresh_us < kMaxUsForNs ? fresh_us : kMaxUsForNs) * 1000ull;
      }
      eval_limit_restore(eval_snap);
      update_flags();
    }
  } stopped_guard(s, saved_eval);
  send_event("stopped", std::move(body));
  while (s.is_stopped() && s.client && !s.is_closing()) {
    if (!transport_wait()) {
      break;
    }
    debugger_tick();
  }
}

}  // namespace dbg

// ---------------------------------------------------------------------------
// Hook API (called from core driver code; see debug_hook.h)
// ---------------------------------------------------------------------------

void lpc_debugger_init() {
  dbg::TransportConfig cfg;
  cfg.port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  if (cfg.port <= 0) {
    return;
  }
  const char* addr = CONFIG_STR(__RC_DEBUGGER_ADDRESS__);
  if (!addr || !*addr) {
    addr = "127.0.0.1";
  }
  const char* pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
  cfg.require_loopback = (!pw || !*pw);
  cfg.address = addr;
  if (!dbg::transport_init(cfg)) {
    debug_message("Debugger: failed to listen on %s:%d; debugger disabled.\n", addr, cfg.port);
    return;
  }
  auto& s = dbg::g_session;
  s.pump_ev = event_new(
      g_event_base, -1, EV_PERSIST,
      [](evutil_socket_t, short, void*) {
        try {
          // Main loop, idle: no LPC is on the stack here.
          dbg::release_displaced();
          dbg::transport_pump();
          dbg::debugger_tick();
        } catch (...) {
        }
      },
      nullptr);
  if (!s.pump_ev) {
    debug_message("Debugger: failed to allocate main pump event; debugger disabled.\n");
    dbg::transport_shutdown();
    return;
  }
  struct timeval tv = {0, 50 * 1000};
  if (event_add(s.pump_ev, &tv) != 0) {
    debug_message("Debugger: failed to schedule main pump event; debugger disabled.\n");
    event_free(s.pump_ev);
    s.pump_ev = nullptr;
    dbg::transport_shutdown();
    return;
  }
  s.enabled = true;
  debug_message("Debugger: listening on %s:%d (DAP over TCP, Content-Length framing).\n", addr,
                cfg.port);
}

void lpc_debugger_shutdown() {
  auto& s = dbg::g_session;
  if (!s.enabled) {
    return;
  }
  if (s.is_attached() && s.client) {
    dbg::send_event("terminated", dbg::djson::object());
    if (!s.in_transport_callback) {
      dbg::transport_pump();
    }
  }
  dbg::detach_client(true);
  dbg::clear_eval_temps();
  dbg::release_displaced(true);
  if (s.pump_ev) {
    event_free(s.pump_ev);
    s.pump_ev = nullptr;
  }
  dbg::transport_shutdown();
  s.enabled = false;
}

void lpc_debugger_instruction_hook() {
  auto& s = dbg::g_session;
  if (s.in_hook || s.in_stop_loop()) {
    return;
  }
  s.in_hook = true;
  DEFER { dbg::g_session.in_hook = false; };

  uint32_t const flags = g_lpc_debug_flags;

  if (flags & LPC_DEBUG_PAUSE_ARMED) {
    dbg::enter_stopped(s.pause_reason ? s.pause_reason : "pause", nullptr, s.pause_desc, nullptr);
    return;
  }
  if (flags & LPC_DEBUG_BREAKPOINTS) {
    dbg::BpCacheSlot& slot = s.bp_cache[dbg::bp_cache_index(current_prog)];
    if (slot.prog != current_prog) {
      dbg::fill_bp_cache_slot(slot, current_prog);
    }
    if (slot.pc_mask && pc >= slot.lo && pc <= slot.hi &&
        ((slot.pc_mask >> (reinterpret_cast<uintptr_t>(pc) & 63)) & 1)) {
      if (dbg::handle_breakpoint_hit()) {
        return;
      }
    }
  }
  if ((flags & LPC_DEBUG_STEPPING) && s.step_mode != dbg::StepMode::kNone) {
    intptr_t const d = dbg::logical_depth_fast(csp);
    bool stop = false;
    if (d < s.step_depth) {
      stop = true;  // Returned (or unwound) past the stepped frame
    } else if (s.step_mode == dbg::StepMode::kIn && d > s.step_depth) {
      stop = true;  // Stepped into a callee
    } else if (d == s.step_depth && s.step_mode != dbg::StepMode::kOut && s.step_instruction) {
      stop = true;  // Instruction granularity
    } else if (d == s.step_depth && s.step_mode != dbg::StepMode::kOut) {
      if (!dbg::step_pc_same_baseline()) {
        stop = true;
      }
    }
    if (stop) {
      dbg::enter_stopped("step", nullptr, nullptr, nullptr);
      return;
    }
  }
  if (flags & LPC_DEBUG_ATTACHED) {
    if (flags != LPC_DEBUG_ATTACHED) {
      g_lpc_debug_poll_countdown--;
    }
    if (g_lpc_debug_poll_countdown <= 0) {
      g_lpc_debug_poll_countdown = dbg::kPollEvery;
      dbg::transport_pump();
      dbg::debugger_tick();
    }
  }
}

void lpc_debugger_on_error(const char* err, int caught) {
  auto& s = dbg::g_session;
  if (!s.is_attached() || s.in_stop_loop() || s.in_error_hook || s.in_hook) {
    return;
  }
  if (!(s.break_all || (s.break_uncaught && !caught))) {
    return;
  }
  struct ErrorHookGuard {
    dbg::Session& sess;
    bool prev_post_fetch;
    explicit ErrorHookGuard(dbg::Session& target)
        : sess(target), prev_post_fetch(target.stopped_post_fetch) {
      sess.in_error_hook = true;
      sess.stopped_post_fetch = true;
    }
    ~ErrorHookGuard() {
      sess.stopped_post_fetch = prev_post_fetch;
      sess.in_error_hook = false;
    }
  } error_hook_guard(s);
  s.last_error = err ? err : "";
  s.last_error_caught = caught != 0;
  dbg::enter_stopped("exception", nullptr, caught ? "Caught LPC error" : "Uncaught LPC error", err);
}

void lpc_debugger_on_eval_exit() noexcept {
  try {
    auto& s = dbg::g_session;
    dbg::invalidate_step_depth_cache();
    if ((g_lpc_debug_flags & LPC_DEBUG_STEPPING) && s.step_mode != dbg::StepMode::kNone &&
        s.step_await_coro == 0 && dbg::logical_depth_at(csp) < 0) {
      dbg::clear_step_state();
      dbg::update_flags();
    }
  } catch (...) {
    dbg::clear_step_state();
    dbg::update_flags();
  }
}

void lpc_debugger_on_program_loaded(program_t* prog) {
  if (!prog) {
    return;
  }
  if (!dbg::g_session.bps.empty() || !dbg::g_session.fbps.empty()) {
    dbg::breakpoints_on_program_loaded(prog);
  }
}

void lpc_debugger_on_program_freed(program_t* prog) noexcept {
  if (!prog) {
    return;
  }
  auto& s = dbg::g_session;
  try {
    if (!s.bp_by_prog.empty()) {
      dbg::breakpoints_on_program_freed(prog);
    }
  } catch (...) {
    dbg::invalidate_bp_cache();
    dbg::update_flags();
  }
  if (s.step_run_prog == prog) {
    dbg::invalidate_step_run_cache();
  }
  dbg::BpCacheSlot& slot = s.bp_cache[dbg::bp_cache_index(prog)];
  if (slot.prog == prog) {
    slot = {};
  }
  try {
    if (!s.prog_ids.empty() || !s.disasm_cache.empty()) {
      dbg::program_ids_forget(prog);
    }
  } catch (...) {
    (void)prog;
  }
  lpc_local_names_t** table = nullptr;
  try {
    if (!dbg::g_local_names.empty()) {
      auto it = dbg::g_local_names.find(prog);
      if (it != dbg::g_local_names.end()) {
        table = it->second;
        dbg::g_local_names.erase(it);
      }
    }
  } catch (...) {
    table = nullptr;
  }
  if (table) {
    for (int i = 0; i < prog->num_functions_defined; i++) {
      lpc_local_names_free(table[i]);
    }
    try {
      FREE(table);
    } catch (...) {
    }
  }
}

void lpc_debugger_adopt_local_names(program_t* prog, lpc_local_names_t** table) {
  dbg::g_local_names[prog] = table;
}

void lpc_local_names_free(lpc_local_names_t* names) noexcept {
  if (!names) {
    return;
  }
  for (int i = 0; i < names->count; i++) {
    if (names->names[i]) {
      try {
        free_string(names->names[i]);
      } catch (...) {
      }
    }
  }
  try {
    FREE(names);
  } catch (...) {
  }
}

lpc_local_names_t** lpc_debugger_local_names(const program_t* prog) {
  if (dbg::g_local_names.empty()) {
    return nullptr;
  }
  auto it = dbg::g_local_names.find(prog);
  return it == dbg::g_local_names.end() ? nullptr : it->second;
}

int lpc_debugger_attached() { return dbg::g_session.is_attached() ? 1 : 0; }

void lpc_debugger_on_coroutine_parked(uint64_t id, intptr_t async_depth) {
  auto& s = dbg::g_session;
  if (s.step_mode == dbg::StepMode::kNone || s.step_mode == dbg::StepMode::kOut) {
    return;
  }
  intptr_t effective_depth = async_depth;
  if (async_depth >= 0 && csp >= &control_stack[0] + async_depth) {
    effective_depth = dbg::logical_depth_at(&control_stack[0] + async_depth);
  }
  if (s.step_depth < effective_depth) {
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
  s.step_mode = s.step_await_mode;
  s.step_await_mode = dbg::StepMode::kNone;
  intptr_t const depth = dbg::logical_depth_at(csp);
  s.step_depth = depth >= 0 ? depth : 0;
  dbg::invalidate_step_run_cache();
  dbg::invalidate_step_depth_cache();
  dbg::update_flags();
}

void lpc_debugger_on_coroutine_freed(uint64_t id) noexcept {
  auto& s = dbg::g_session;
  if (s.step_await_coro == 0 || s.step_await_coro != id) {
    return;
  }
  dbg::clear_step_state();
  dbg::update_flags();
  try {
    dbg::send_event("output",
                    {{"category", "console"},
                     {"output",
                      "The async function being stepped will not resume (cancelled, or its object "
                      "was destructed or recompiled); continuing.\n"}});
  } catch (...) {
  }
}

void lpc_debugger_mark_values(void (*mark)(svalue_t*)) {
  if (!mark) {
    return;
  }
  for (auto& v : dbg::g_session.displaced) {
    mark(&v);
  }
  for (auto& v : dbg::g_session.eval_temps) {
    mark(&v);
  }
}

int lpc_debugger_wants_local_names() { return CONFIG_INT(__RC_DEBUGGER_PORT__) > 0 ? 1 : 0; }

void lpc_debugger_break() {
  auto& s = dbg::g_session;
  if (!s.is_attached()) {
    return;  // hard requirement: exact no-op when no debugger is attached
  }
  // Also while stopped: evaluate can call debug_break(), and that has to
  // survive continue. The instruction hook will not re-enter the stop loop.
  dbg::arm_pause("breakpoint", "debug_break()");
}

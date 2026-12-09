// Source breakpoints: file:line -> bytecode address resolution over the
// per-program line tables, plus store maintenance across program load/free.
//
// Line-table encoding (produced by switch_to_line() in compiler/internal/
// icode.cc, decoded by find_line() in interpret.cc): prog->line_info is a
// sequence of [uint8 run_len][ADDRESS_TYPE abs_line] entries; a run covers
// the next run_len bytecode bytes and attributes them to absolute line
// abs_line, which translate_absolute_line() maps through prog->file_info to
// an (include-)file index + local line.  The first byte of a run is the first
// opcode generated for that source line, which is exactly where the
// instruction hook's `pc` will point when it is about to execute -- so run
// starts are our breakpoint addresses.

#include "base/std.h"

#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <set>
#include <unordered_set>

#include "vm/internal/base/machine.h"
#include "vm/internal/simulate.h"

#include "debugger/debugger.h"

namespace dbg {

namespace {

// "/std/room.c" | "std/room.lpc" | "/std/room" -> "std/room" (matches the
// driver's extension-blind object identity rules).
std::string strip_ext(std::string s) {
  if (s.size() > 4 && s.compare(s.size() - 4, 4, ".lpc") == 0) {
    s.erase(s.size() - 4);
  } else if (s.size() > 2 && s.compare(s.size() - 2, 2, ".c") == 0) {
    s.erase(s.size() - 2);
  }
  return s;
}

void collect_prog_rec(program_t* p, std::unordered_set<program_t*>& out) {
  if (!p || !out.insert(p).second) {
    return;
  }
  for (int i = 0; i < p->num_inherited; i++) {
    collect_prog_rec(p->inherit[i].prog, out);
  }
}

// Every live program: each object's program plus its transitive inherits,
// and `extra` -- a program no object runs yet (recompile_object() binds the
// new program before swapping it in, so its global initializers can stop).
void collect_programs(std::unordered_set<program_t*>& out, program_t* extra) {
  for (object_t* ob = obj_list; ob; ob = ob->next_all) {
    collect_prog_rec(ob->prog, out);
  }
  collect_prog_rec(extra, out);
}

// File ids (1-based indexes into prog->strings) under which `canon` appears
// in this program's file_info table.  Empty set = program doesn't involve
// that source file.
std::set<int> file_ids_for(program_t* p, const std::string& canon) {
  std::set<int> ids;
  if (!p->file_info || !p->line_info) {
    return ids;
  }
  // file_info words are lpc_file_info_t (int, issue #1359 -- they were
  // unsigned short when this walker was written): fi[1] is the offset, in
  // WORDS, from the table start to the line-number bytes, so the (count,
  // file-id) pairs run from fi[2] up to fi + fi[1].
  lpc_file_info_t* fi = p->file_info;
  auto* li_start = reinterpret_cast<unsigned char*>(fi + fi[1]);
  lpc_file_info_t* e = fi + 2;
  while (reinterpret_cast<unsigned char*>(e) < li_start) {
    int fid = e[1];
    if (fid >= 1 && fid <= p->num_strings && !ids.count(fid)) {
      if (strip_ext(p->strings[fid - 1]) == canon) {
        ids.insert(fid);
      }
    }
    e += 2;
  }
  return ids;
}

struct RunStart {
  int addr;  // bytecode offset of the run's first opcode
  int line;  // local line within the requested file
};

// All run starts in `p` that begin code for a line of one of `fids`' files.
// Consecutive runs for the same (file, line) collapse to their first start
// (>255-byte lines are split into multiple entries by the encoder).
std::vector<RunStart> line_run_starts(program_t* p, const std::set<int>& fids) {
  std::vector<RunStart> out;
  lpc_file_info_t* fi = p->file_info;
  unsigned char* li = p->line_info;
  auto* li_end = reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(fi) + fi[0]);
  int addr = 0;
  int prev_file = -1, prev_line = -1;
  while (li < li_end) {
    int len = *li++;
    ADDRESS_TYPE abs_line;
    memcpy(&abs_line, li, sizeof(ADDRESS_TYPE));
    li += sizeof(ADDRESS_TYPE);
    int fidx = 0, lline = 0;
    // Pass the table's end like find_line() does: a zero count would
    // otherwise walk off the table (see translate_absolute_line()).
    translate_absolute_line(abs_line, &fi[2], &fidx, &lline, &fi[fi[1]]);
    if (fids.count(fidx) && !(fidx == prev_file && lline == prev_line)) {
      out.push_back({addr, lline});
    }
    prev_file = fidx;
    prev_line = lline;
    addr += len;
  }
  return out;
}

// Parses a DAP hitCondition string: an optional comparator (> >= < <= == =
// != %) followed by an integer; a bare integer means >=N (VS Code's typed
// hit-count UI sends the raw text as-is, so this is a debug-adapter-defined
// grammar, not something DAP itself mandates). Empty is valid (no
// condition). Returns false with `err` set on anything else, including
// trailing garbage after the number.
bool parse_hit_condition(const std::string& cond, std::string& op, long& n, std::string& err) {
  if (cond.empty()) {
    op.clear();
    return true;
  }
  size_t i = 0;
  auto skip_ws = [&] {
    while (i < cond.size() && isspace(static_cast<unsigned char>(cond[i]))) {
      i++;
    }
  };
  skip_ws();
  if (cond.compare(i, 2, ">=") == 0) {
    op = ">=";
    i += 2;
  } else if (cond.compare(i, 2, "<=") == 0) {
    op = "<=";
    i += 2;
  } else if (cond.compare(i, 2, "==") == 0) {
    op = "==";
    i += 2;
  } else if (cond.compare(i, 2, "!=") == 0) {
    op = "!=";
    i += 2;
  } else if (i < cond.size() && cond[i] == '>') {
    op = ">";
    i += 1;
  } else if (i < cond.size() && cond[i] == '<') {
    op = "<";
    i += 1;
  } else if (i < cond.size() && cond[i] == '=') {
    op = "==";
    i += 1;
  } else if (i < cond.size() && cond[i] == '%') {
    op = "%";
    i += 1;
  } else {
    op = ">=";  // bare number
  }
  skip_ws();
  size_t digits_start = i;
  if (i < cond.size() && (cond[i] == '-' || cond[i] == '+')) {
    i++;
  }
  size_t num_start = i;
  while (i < cond.size() && isdigit(static_cast<unsigned char>(cond[i]))) {
    i++;
  }
  if (i == num_start) {
    err =
        "hitCondition must be an optional comparator (> >= < <= == = != %) followed by an "
        "integer, e.g. '>= 3' or '5'";
    return false;
  }
  errno = 0;
  char* endp = nullptr;
  n = strtol(cond.c_str() + digits_start, &endp, 10);
  if (errno == ERANGE || endp == cond.c_str() + digits_start) {
    err = "hitCondition integer is out of range";
    return false;
  }
  skip_ws();
  if (i != cond.size()) {
    err = "unexpected trailing text in hitCondition: '" + cond.substr(i) + "'";
    return false;
  }
  if (op == "%" && n <= 0) {
    err = "hitCondition modulo divisor must be positive";
    return false;
  }
  return true;
}

// Does `p` define `fb`'s function (and live in its file, if it names one)?
// Returns the function_table index, or -1. Only the program's OWN defined
// functions count: an inherited function is bound in its defining program.
int defined_function_index(program_t* p, const FuncBp& fb) {
  if (!fb.path.empty() && strip_ext(p->filename ? p->filename : "") != fb.path) {
    return -1;
  }
  for (int i = 0; i < p->num_functions_defined; i++) {
    const function_t& f = p->function_table[i];
    if (!f.funcname || fb.fn != f.funcname || f.address == ADDRESS_MAX) {
      continue;
    }
    if (p->function_flags &&
        (p->function_flags[p->last_inherited + i] & (FUNC_UNDEFINED | FUNC_PROTOTYPE))) {
      continue;
    }
    return i;
  }
  return -1;
}

void register_addr(program_t* p, int offset, int bp_id);

void bind_function(program_t* p, FuncBp& fb) {
  int const i = defined_function_index(p, fb);
  if (i >= 0) {
    register_addr(p, p->function_table[i].address, fb.bp.id);
    fb.bp.verified = true;
  }
}

void register_addr(program_t* p, int offset, int bp_id) {
  auto& s = g_session;
  char* addr = p->program + offset;
  if (s.bp_addrs.emplace(addr, bp_id).second) {
    s.bp_by_prog[p].push_back(addr);
  }
}

// Re-resolve every stored breakpoint against the live program set (plus
// `extra`, see collect_programs()).  Returns per-(path, index) verification
// results via the store itself.
void rebind_all(program_t* extra = nullptr) {
  auto& s = g_session;
  s.bp_addrs.clear();
  s.bp_by_prog.clear();
  // Every SrcBp, valid or not -- breakpoint_hit_should_stop() needs to find
  // it by id. Rebuilt unconditionally since set_breakpoints_request()
  // always replaces a whole canonical path's vector wholesale, which can
  // move every SrcBp in it to a new address.
  s.bp_by_id.clear();
  for (auto& [canon, list] : s.bps) {
    for (auto& bp : list) {
      s.bp_by_id[bp.id] = &bp;
    }
  }
  for (auto& fb : s.fbps) {
    s.bp_by_id[fb.bp.id] = &fb.bp;
  }
  if (s.bps.empty() && s.fbps.empty()) {
    update_flags();
    return;
  }

  std::unordered_set<program_t*> progs;
  collect_programs(progs, extra);

  for (auto& [canon, list] : s.bps) {
    // Gather candidate run starts across every program touching this file.
    std::vector<std::pair<program_t*, RunStart>> runs;
    for (program_t* p : progs) {
      auto fids = file_ids_for(p, canon);
      if (fids.empty()) {
        continue;
      }
      for (const auto& r : line_run_starts(p, fids)) {
        runs.push_back({p, r});
      }
    }
    for (auto& bp : list) {
      bp.verified = false;
      bp.actual_line = bp.req_line;
      if (!bp.hit_condition_valid) {
        continue;  // bad hitCondition syntax: permanently unverified
      }
      if (runs.empty()) {
        continue;
      }
      // Exact line match first; otherwise snap to the nearest following line
      // that has code.
      int best = INT_MAX;
      for (const auto& [p, r] : runs) {
        if (r.line >= bp.req_line && r.line < best) {
          best = r.line;
        }
      }
      if (best == INT_MAX) {
        continue;
      }
      bp.actual_line = best;
      bp.verified = true;
      for (const auto& [p, r] : runs) {
        if (r.line == best) {
          register_addr(p, r.addr, bp.id);
        }
      }
    }
  }

  for (auto& fb : s.fbps) {
    fb.bp.verified = false;
    if (!fb.bp.hit_condition_valid) {
      continue;
    }
    for (program_t* p : progs) {
      bind_function(p, fb);
    }
  }
  update_flags();
}

}  // namespace

std::string canonical_lpc_path(const char* path) {
  if (!path) {
    return "";
  }
  const char* p = path;
  while (*p == '/') {
    p++;
  }
  return strip_ext(p);
}

// DAP setBreakpoints: replace the full breakpoint set for one source file and
// answer with the per-breakpoint verification results, in request order.
djson set_breakpoints_request(const djson& args) {
  auto& s = g_session;

  std::string client_path;
  if (args.contains("source") && args["source"].is_object() &&
      args["source"].contains("path") && args["source"]["path"].is_string()) {
    client_path = args["source"]["path"].get<std::string>();
  }
  std::string canon = canonical_lpc_path(client_path.c_str());

  struct ReqBp {
    int line = 0;
    std::string hit_condition;
    std::string condition;
    std::string log_message;
  };
  auto field_str = [](const djson& obj, const char* key) -> std::string {
    if (!obj.is_object()) {
      return std::string();
    }
    auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string();
  };
  std::vector<ReqBp> reqs;
  if (args.contains("breakpoints") && args["breakpoints"].is_array()) {
    for (const auto& b : args["breakpoints"]) {
      // line MUST go through json_arg_int: a float / oversized-integer literal
      // reaches nlohmann's static_cast<int>(float) UB, which aborts under the
      // sanitizer/CI build and is NOT catchable by dispatch's try/catch.
      reqs.push_back({json_arg_int(b, "line", 0), field_str(b, "hitCondition"),
                      field_str(b, "condition"), field_str(b, "logMessage")});
    }
  } else if (args.contains("lines") && args["lines"].is_array()) {
    for (const auto& l : args["lines"]) {
      reqs.push_back({json_to_int(l, 0), "", "", ""});
    }
  }

  s.bps.erase(canon);
  // Parallel to the new SrcBp list: a per-entry hitCondition parse error, or
  // empty for none. Kept separate from SrcBp itself -- it's only needed
  // once, to build this response.
  std::vector<std::string> hit_errs;
  if (!canon.empty() && !reqs.empty()) {
    auto& list = s.bps[canon];
    for (const auto& req : reqs) {
      SrcBp bp;
      bp.id = s.next_bp_id++;
      bp.req_line = req.line;
      bp.hit_condition = req.hit_condition;
      bp.condition = req.condition;
      bp.log_message = req.log_message;
      std::string op, err;
      long n = 0;
      bp.hit_condition_valid = parse_hit_condition(req.hit_condition, op, n, err);
      if (bp.hit_condition_valid && (!bp.condition.empty() || !bp.log_message.empty()) &&
          !CONFIG_INT(__RC_DEBUGGER_EVAL__)) {
        // Both run LPC; never silently degrade one to an unconditional stop.
        bp.hit_condition_valid = false;
        err = "conditions and logpoints are disabled ('debugger eval : 0')";
      }
      hit_errs.push_back(bp.hit_condition_valid ? "" : err);
      list.push_back(bp);
    }
  }
  rebind_all();

  djson result = djson::array();
  if (!canon.empty()) {
    auto it = s.bps.find(canon);
    if (it != s.bps.end()) {
      for (size_t i = 0; i < it->second.size(); i++) {
        const auto& bp = it->second[i];
        djson entry = {{"id", bp.id},
                       {"verified", bp.verified},
                       {"line", bp.verified ? bp.actual_line : bp.req_line}};
        if (i < hit_errs.size() && !hit_errs[i].empty()) {
          entry["message"] = hit_errs[i];
        }
        result.push_back(entry);
      }
    }
  }
  return djson{{"breakpoints", result}};
}

// DAP setFunctionBreakpoints: replace the whole function-breakpoint set.
// Names are `fn` or `path::fn`; an unresolvable name stays pending (verified
// false) and binds when a program defining it loads.
djson set_function_breakpoints_request(const djson& args) {
  auto& s = g_session;
  s.fbps.clear();
  std::vector<std::string> errs;
  if (args.contains("breakpoints") && args["breakpoints"].is_array()) {
    auto field_str = [](const djson& obj, const char* key) -> std::string {
      if (!obj.is_object()) {
        return std::string();
      }
      auto it = obj.find(key);
      return (it != obj.end() && it->is_string()) ? it->get<std::string>() : std::string();
    };
    for (const auto& b : args["breakpoints"]) {
      FuncBp fb;
      fb.name = field_str(b, "name");
      size_t const sep = fb.name.rfind("::");
      if (sep != std::string::npos) {
        fb.path = canonical_lpc_path(fb.name.substr(0, sep).c_str());
        fb.fn = fb.name.substr(sep + 2);
      } else {
        fb.fn = fb.name;
      }
      fb.bp.id = s.next_bp_id++;
      fb.bp.hit_condition = field_str(b, "hitCondition");
      fb.bp.condition = field_str(b, "condition");
      std::string op, err;
      long n = 0;
      fb.bp.hit_condition_valid = parse_hit_condition(fb.bp.hit_condition, op, n, err);
      if (fb.bp.hit_condition_valid && !fb.bp.condition.empty() && !CONFIG_INT(__RC_DEBUGGER_EVAL__)) {
        fb.bp.hit_condition_valid = false;
        err = "conditions are disabled ('debugger eval : 0')";
      }
      if (fb.fn.empty()) {
        fb.bp.hit_condition_valid = false;  // nothing to bind: permanently unverified
        err = "expected a function name, or path::function";
      }
      errs.push_back(fb.bp.hit_condition_valid ? "" : err);
      s.fbps.push_back(std::move(fb));
    }
  }
  rebind_all();
  djson result = djson::array();
  for (size_t i = 0; i < s.fbps.size(); i++) {
    djson entry = {{"id", s.fbps[i].bp.id}, {"verified", s.fbps[i].bp.verified}};
    if (!errs[i].empty()) {
      entry["message"] = errs[i];
    }
    result.push_back(entry);
  }
  return djson{{"breakpoints", result}};
}

bool is_function_breakpoint(int bp_id) {
  for (const auto& fb : g_session.fbps) {
    if (fb.bp.id == bp_id) {
      return true;
    }
  }
  return false;
}

namespace {

// A logpoint message as an LPC template literal: `{expr}` interpolates,
// `{{`/`}}` escape literal braces, and everything else is literal text
// (backtick, backslash and $ escaped; a newline kept as \n, since a raw one
// inside a template literal collapses).
std::string logpoint_expression(const std::string& msg) {
  std::string e = "`";
  for (size_t i = 0; i < msg.size(); i++) {
    char const c = msg[i];
    if (c == '{') {
      if (i + 1 < msg.size() && msg[i + 1] == '{') {
        e += '{';
        i++;
        continue;
      }
      int depth = 1;
      size_t j = i + 1;
      char quote = 0;
      bool esc = false;
      while (j < msg.size() && depth > 0) {
        char const ch = msg[j];
        if (quote) {
          if (esc) {
            esc = false;
          } else if (ch == '\\') {
            esc = true;
          } else if (ch == quote) {
            quote = 0;
          }
        } else {
          if (ch == '"' || ch == '\'') {
            quote = ch;
          } else if (ch == '{') {
            depth++;
          } else if (ch == '}') {
            depth--;
          }
        }
        j++;
      }
      if (depth == 0) {
        e += "${" + msg.substr(i + 1, j - i - 2) + "}";
        i = j - 1;
        continue;
      }
    } else if (c == '}' && i + 1 < msg.size() && msg[i + 1] == '}') {
      e += '}';
      i++;
      continue;
    }
    if (c == '`' || c == '\\' || c == '$') {
      e += '\\';
    }
    if (c == '\n') {
      e += "\\n";
      continue;
    }
    e += c;
  }
  return e + "`";
}

}  // namespace

BpAction breakpoint_hit(int bp_id, std::string& err) {
  auto& s = g_session;
  auto it = s.bp_by_id.find(bp_id);
  if (it == s.bp_by_id.end() || !it->second) {
    return BpAction::kStop;  // shouldn't happen; fail open rather than never stopping
  }
  SrcBp& bp = *it->second;
  if (!bp.condition.empty()) {
    svalue_t v{};
    if (!evaluate_in_frame(0, bp.condition, &v, err)) {
      err = "breakpoint condition `" + bp.condition + "`: " + err;
      return BpAction::kStopError;
    }
    bool const holds = lpc_value_is_true(&v);
    free_svalue(&v, "breakpoint condition");
    if (!holds) {
      return BpAction::kSkip;
    }
  }
  if (!breakpoint_hit_should_stop(bp_id)) {  // counts the hit
    return BpAction::kSkip;
  }
  if (!bp.log_message.empty()) {
    svalue_t v{};
    if (!evaluate_in_frame(0, logpoint_expression(bp.log_message), &v, err)) {
      err = "logpoint `" + bp.log_message + "`: " + err;
      return BpAction::kStopError;
    }
    std::string line =
        v.type == T_STRING ? std::string(v.u.string, SVALUE_STRLEN(&v)) : std::string("?");
    free_svalue(&v, "logpoint");
    send_event("output", {{"category", "console"}, {"output", line + "\n"}});
    return BpAction::kSkip;
  }
  return BpAction::kStop;
}

bool breakpoint_hit_should_stop(int bp_id) {
  auto& s = g_session;
  auto it = s.bp_by_id.find(bp_id);
  if (it == s.bp_by_id.end() || !it->second) {
    return true;  // shouldn't happen; fail open rather than silently never stopping
  }
  SrcBp& bp = *it->second;
  bp.hit_count++;
  if (bp.hit_condition.empty()) {
    return true;
  }
  std::string op, err;
  long n = 0;
  // Re-parses rather than caching the parsed op/n on SrcBp: this only runs
  // when `pc` already matched a registered breakpoint address, i.e. it's
  // already off the per-instruction hot path, so the cost is negligible
  // and one grammar (parse_hit_condition) stays the single source of truth
  // for both validation (setBreakpoints) and evaluation (here).
  if (!parse_hit_condition(bp.hit_condition, op, n, err)) {
    return true;  // shouldn't happen: a bad condition never gets an address registered
  }
  int count = bp.hit_count;
  if (op == ">=") return count >= n;
  if (op == ">") return count > n;
  if (op == "<=") return count <= n;
  if (op == "<") return count < n;
  if (op == "==") return count == n;
  if (op == "!=") return count != n;
  if (op == "%") return n != 0 && (count % n) == 0;
  return true;
}

void breakpoints_on_program_loaded(program_t* prog) {
  auto& s = g_session;
  if ((s.bps.empty() && s.fbps.empty()) || !prog) {
    return;
  }
  // Only rebind when the new program involves a breakpointed file or defines
  // a function a function breakpoint names (a full rebind walks every live
  // program, so skipping the irrelevant loads matters at boot).
  bool relevant = false;
  for (const auto& [canon, list] : s.bps) {
    if (!file_ids_for(prog, canon).empty()) {
      relevant = true;
      break;
    }
  }
  for (size_t k = 0; !relevant && k < s.fbps.size(); k++) {
    relevant = defined_function_index(prog, s.fbps[k]) >= 0;
  }
  if (!relevant) {
    return;
  }
  // Snapshot what the client was last told, so every breakpoint whose
  // binding changes gets a DAP `breakpoint` event: pending -> verified when
  // its file first loads, and a moved (or vanished) line when a hot reload
  // (recompile_object()) changes the code under it.
  std::map<int, std::pair<bool, int>> before;
  for (const auto& [canon, list] : s.bps) {
    for (const auto& bp : list) {
      before[bp.id] = {bp.verified, bp.verified ? bp.actual_line : bp.req_line};
    }
  }
  for (const auto& fb : s.fbps) {
    before[fb.bp.id] = {fb.bp.verified, 0};
  }
  rebind_all(prog);
  if (!s.attached) {
    return;
  }
  for (const auto& [canon, list] : s.bps) {
    for (const auto& bp : list) {
      int const line = bp.verified ? bp.actual_line : bp.req_line;
      auto const& was = before[bp.id];
      if (was.first != bp.verified || was.second != line) {
        send_event("breakpoint",
                   {{"reason", "changed"},
                    {"breakpoint", {{"id", bp.id}, {"verified", bp.verified}, {"line", line}}}});
      }
    }
  }
  for (const auto& fb : s.fbps) {
    if (before[fb.bp.id].first != fb.bp.verified) {
      send_event("breakpoint",
                 {{"reason", "changed"},
                  {"breakpoint", {{"id", fb.bp.id}, {"verified", fb.bp.verified}}}});
    }
  }
}

void breakpoints_on_program_freed(program_t* prog) {
  auto& s = g_session;
  auto it = s.bp_by_prog.find(prog);
  if (it == s.bp_by_prog.end()) {
    return;
  }
  // The program's bytecode is about to be freed: drop its addresses NOW.
  // Verification state is refreshed lazily on the next load/setBreakpoints.
  for (char* addr : it->second) {
    s.bp_addrs.erase(addr);
  }
  s.bp_by_prog.erase(it);
  update_flags();
}

void breakpoints_clear_all() {
  auto& s = g_session;
  s.bps.clear();
  s.fbps.clear();
  s.bp_addrs.clear();
  s.bp_by_prog.clear();
  s.bp_by_id.clear();
  update_flags();
}

}  // namespace dbg

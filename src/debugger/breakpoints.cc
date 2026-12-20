// Source and function breakpoints: file:line / fn -> bytecode address
// resolution over the per-program line tables, plus store maintenance across
// program load/free.

#include "base/std.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "vm/internal/base/machine.h"
#include "vm/internal/otable.h"
#include "vm/internal/simulate.h"

#include "debugger/debugger.h"
#include "debugger/eval.h"

namespace dbg {

namespace {

// "std/room.c" | "std/room.lpc" | "std/room" -> "std/room"
std::string_view strip_ext_view(std::string_view s) {
  if (s.size() > 4 && s.compare(s.size() - 4, 4, ".lpc") == 0) {
    s.remove_suffix(4);
  } else if (s.size() > 2 && s.compare(s.size() - 2, 2, ".c") == 0) {
    s.remove_suffix(2);
  }
  return s;
}

// "/std/room.lpc" -> "std/room"
std::string_view canonical_prog_path_view(const char* p) {
  if (!p) {
    return {};
  }
  std::string_view sv(p);
  while (!sv.empty() && sv.front() == '/') {
    sv.remove_prefix(1);
  }
  return strip_ext_view(sv);
}

void collect_prog_rec(program_t* p, std::unordered_set<program_t*>& out, const program_t* skip) {
  if (!p || p == skip || !out.insert(p).second) {
    return;
  }
  for (int i = 0; i < p->num_inherited; i++) {
    collect_prog_rec(p->inherit[i].prog, out, skip);
  }
}

void collect_programs(std::unordered_set<program_t*>& out, program_t* extra, const program_t* skip) {
  for (object_t* ob = obj_list; ob; ob = ob->next_all) {
    collect_prog_rec(ob->prog, out, skip);
  }
  collect_prog_rec(extra, out, skip);
}

// Parses a DAP hitCondition string: an optional comparator (> >= < <= == =
// != %) followed by an integer; a bare integer means >=N. Empty is valid.
bool parse_hit_condition(const std::string& cond, HitOp& op, int64_t& n, std::string& err) {
  if (cond.empty()) {
    op = HitOp::kNone;
    n = 0;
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
    op = HitOp::kGe;
    i += 2;
  } else if (cond.compare(i, 2, "<=") == 0) {
    op = HitOp::kLe;
    i += 2;
  } else if (cond.compare(i, 2, "==") == 0) {
    op = HitOp::kEq;
    i += 2;
  } else if (cond.compare(i, 2, "!=") == 0) {
    op = HitOp::kNe;
    i += 2;
  } else if (i < cond.size() && cond[i] == '>') {
    op = HitOp::kGt;
    i += 1;
  } else if (i < cond.size() && cond[i] == '<') {
    op = HitOp::kLt;
    i += 1;
  } else if (i < cond.size() && cond[i] == '=') {
    op = HitOp::kEq;
    i += 1;
  } else if (i < cond.size() && cond[i] == '%') {
    op = HitOp::kMod;
    i += 1;
  } else {
    op = HitOp::kGe;  // bare number
  }
  skip_ws();
  size_t const digits_start = i;
  if (i < cond.size() && (cond[i] == '-' || cond[i] == '+')) {
    i++;
  }
  size_t const num_start = i;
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
  long long const parsed = strtoll(cond.c_str() + digits_start, &endp, 10);
  if (errno == ERANGE || endp == cond.c_str() + digits_start || parsed < INT_MIN ||
      parsed > INT_MAX) {
    err = "hitCondition integer is out of range";
    return false;
  }
  n = parsed;
  skip_ws();
  if (i != cond.size()) {
    err = "unexpected trailing text in hitCondition: '" + cond.substr(i) + "'";
    return false;
  }
  if (op == HitOp::kMod && n <= 0) {
    err = "hitCondition modulo divisor must be positive";
    return false;
  }
  return true;
}

constexpr size_t kBpAddrSetThreshold = 16;

bool register_addr(program_t* p, size_t offset, int bp_id) {
  auto& s = g_session;
  char* addr = p->program + offset;
  auto it = s.bp_addrs.find(addr);
  if (it != s.bp_addrs.end()) {
    auto& ids = it->second;
    auto pit = s.bp_addr_pos.find(addr);
    if (pit != s.bp_addr_pos.end()) {
      if (pit->second.count(bp_id) > 0) {
        return true;
      }
    } else if (std::find(ids.begin(), ids.end(), bp_id) != ids.end()) {
      return true;
    }
    if (ids.size() >= kMaxBpsPerAddr || s.total_bp_bindings >= kMaxTotalBpBindings) {
      return false;
    }
    if (pit != s.bp_addr_pos.end()) {
      pit->second.emplace(bp_id, ids.size());
    } else if (ids.size() + 1 >= kBpAddrSetThreshold) {
      auto& id_pos = s.bp_addr_pos[addr];
      id_pos.reserve(ids.size() + 1);
      for (size_t k = 0; k < ids.size(); k++) {
        id_pos.emplace(ids[k], k);
      }
      id_pos.emplace(bp_id, ids.size());
    }
    ids.push_back(bp_id);
  } else {
    if (s.total_bp_bindings >= kMaxTotalBpBindings) {
      return false;
    }
    auto [ins_it, _] = s.bp_addrs.try_emplace(addr);
    ProgBpEntry& entry = s.bp_by_prog[p];
    if (entry.addrs.empty()) {
      entry.lo = addr;
      entry.hi = addr;
    } else {
      if (addr < entry.lo) entry.lo = addr;
      if (addr > entry.hi) entry.hi = addr;
    }
    entry.pc_mask |= (1ull << (reinterpret_cast<uintptr_t>(addr) & 63));
    size_t const pidx = entry.addrs.size();
    entry.addrs.push_back(addr);
    s.bp_addr_meta[addr] = {p, pidx};
    ins_it->second.push_back(bp_id);
  }

  s.total_bp_bindings++;
  int cur_bound = 1;
  auto bpit = s.bp_by_id.find(bp_id);
  if (bpit != s.bp_by_id.end() && bpit->second) {
    bpit->second->bound_count++;
    cur_bound = bpit->second->bound_count;
  }
  auto& bound = s.bp_bound_addrs[bp_id];
  bound.push_back(addr);
  if (bound.size() > static_cast<size_t>(cur_bound) * 2 + 64) {
    std::unordered_set<char*> seen;
    seen.reserve(static_cast<size_t>(cur_bound) + 4);
    size_t write_idx = 0;
    for (char* a : bound) {
      auto ait = s.bp_addrs.find(a);
      if (ait == s.bp_addrs.end()) {
        continue;
      }
      bool has_id = false;
      if (auto apit = s.bp_addr_pos.find(a); apit != s.bp_addr_pos.end()) {
        has_id = apit->second.count(bp_id) > 0;
      } else {
        has_id = std::find(ait->second.begin(), ait->second.end(), bp_id) != ait->second.end();
      }
      if (has_id && seen.insert(a).second) {
        bound[write_idx++] = a;
      }
    }
    bound.resize(write_idx);
  }
  return true;
}

void unbind_ids(const std::unordered_set<int>& remove_ids) {
  if (remove_ids.empty()) {
    return;
  }
  auto& s = g_session;
  std::unordered_set<program_t*> dirty_progs;
  for (int rid : remove_ids) {
    auto bit = s.bp_bound_addrs.find(rid);
    if (bit == s.bp_bound_addrs.end()) {
      continue;
    }
    std::vector<char*> addrs = std::move(bit->second);
    s.bp_bound_addrs.erase(bit);

    for (char* addr : addrs) {
      auto ait = s.bp_addrs.find(addr);
      if (ait == s.bp_addrs.end()) {
        continue;
      }
      auto& ids = ait->second;
      auto pit = s.bp_addr_pos.find(addr);
      bool removed = false;
      if (pit != s.bp_addr_pos.end()) {
        auto id_it = pit->second.find(rid);
        if (id_it != pit->second.end()) {
          size_t const idx = id_it->second;
          pit->second.erase(id_it);
          int const last_id = ids.back();
          if (idx + 1 < ids.size()) {
            ids[idx] = last_id;
            pit->second[last_id] = idx;
          }
          ids.pop_back();
          removed = true;
        }
      } else {
        for (size_t k = 0; k < ids.size(); k++) {
          if (ids[k] == rid) {
            ids[k] = ids.back();
            ids.pop_back();
            removed = true;
            break;
          }
        }
      }
      if (!removed) {
        continue;
      }
      if (s.total_bp_bindings > 0) {
        s.total_bp_bindings--;
      }
      auto bpit = s.bp_by_id.find(rid);
      if (bpit != s.bp_by_id.end() && bpit->second && bpit->second->bound_count > 0) {
        bpit->second->bound_count--;
      }
      if (pit != s.bp_addr_pos.end() && ids.size() < kBpAddrSetThreshold) {
        s.bp_addr_pos.erase(pit);
      }
      if (ids.empty()) {
        s.bp_addrs.erase(ait);
        s.bp_addr_pos.erase(addr);
        auto mit = s.bp_addr_meta.find(addr);
        if (mit != s.bp_addr_meta.end()) {
          program_t* owner = mit->second.prog;
          size_t const pidx = mit->second.prog_idx;
          s.bp_addr_meta.erase(mit);
          auto pgit = s.bp_by_prog.find(owner);
          if (pgit != s.bp_by_prog.end()) {
            auto& paddrs = pgit->second.addrs;
            if (pidx < paddrs.size() && paddrs[pidx] == addr) {
              char* moved = paddrs.back();
              if (pidx + 1 < paddrs.size()) {
                paddrs[pidx] = moved;
                auto moved_it = s.bp_addr_meta.find(moved);
                if (moved_it != s.bp_addr_meta.end()) {
                  moved_it->second.prog_idx = pidx;
                }
              }
              paddrs.pop_back();
              dirty_progs.insert(owner);
            }
          }
        }
      }
    }
  }
  for (program_t* owner : dirty_progs) {
    auto pgit = s.bp_by_prog.find(owner);
    if (pgit == s.bp_by_prog.end()) {
      continue;
    }
    ProgBpEntry& entry = pgit->second;
    if (entry.addrs.empty()) {
      s.bp_by_prog.erase(pgit);
    } else {
      entry.lo = entry.addrs[0];
      entry.hi = entry.addrs[0];
      entry.pc_mask = 0;
      for (char* a : entry.addrs) {
        if (a < entry.lo) entry.lo = a;
        if (a > entry.hi) entry.hi = a;
        entry.pc_mask |= (1ull << (reinterpret_cast<uintptr_t>(a) & 63));
      }
    }
  }
}

void bind_fbps_in_program(program_t* p, std::vector<djson>* changed_events) {
  auto& s = g_session;
  if (!p || !p->program || !p->function_table || s.fbps_by_fn.empty()) {
    return;
  }
  std::string_view const prog_canon = canonical_prog_path_view(p->filename);
  for (int i = 0; i < p->num_functions_defined; i++) {
    const function_t& f = p->function_table[i];
    if (!f.funcname || f.address == ADDRESS_MAX) {
      continue;
    }
    if (p->function_flags &&
        (p->function_flags[p->last_inherited + i] & (FUNC_UNDEFINED | FUNC_PROTOTYPE))) {
      continue;
    }
    auto mit = s.fbps_by_fn.find(std::string_view(f.funcname));
    if (mit == s.fbps_by_fn.end()) {
      continue;
    }
    for (size_t idx : mit->second) {
      FuncBp& fb = s.fbps[idx];
      if (!fb.bp.is_valid()) {
        continue;
      }
      if (!fb.path.empty() && prog_canon != fb.path) {
        continue;
      }
      bool const was_verified = fb.bp.verified;
      if (register_addr(p, f.address, fb.bp.id)) {
        fb.bp.verified = true;
        if (changed_events && !was_verified && s.is_attached()) {
          changed_events->push_back(
              {{"reason", "changed"}, {"breakpoint", {{"id", fb.bp.id}, {"verified", true}}}});
        }
      }
    }
  }
}

struct RunRef {
  program_t* prog;
  size_t addr;
  int line;
};

template <typename ResolveTarget>
void scan_program_runs(program_t* p, ResolveTarget&& resolve_target) {
  if (!p || !p->file_info || !p->line_info || !p->program) {
    return;
  }
  std::string lookup_key;
  std::vector<std::pair<int, std::vector<RunRef>*>> fid_targets;
  lpc_file_info_t* fi = p->file_info;
  auto* li_start = reinterpret_cast<unsigned char*>(fi + fi[1]);
  for (lpc_file_info_t* e = fi + 2; reinterpret_cast<unsigned char*>(e) < li_start; e += 2) {
    int const fid = e[1];
    if (fid < 1 || fid > p->num_strings) {
      continue;
    }
    bool seen_fid = false;
    for (const auto& ft : fid_targets) {
      if (ft.first == fid) {
        seen_fid = true;
        break;
      }
    }
    if (seen_fid) {
      continue;
    }
    const char* fstr = p->strings[fid - 1];
    if (!fstr) {
      continue;
    }
    std::string_view const stripped = canonical_prog_path_view(fstr);
    lookup_key.assign(stripped.data(), stripped.size());
    if (std::vector<RunRef>* target = resolve_target(lookup_key)) {
      fid_targets.push_back({fid, target});
    }
  }
  if (fid_targets.empty()) {
    return;
  }

  unsigned char* li = p->line_info;
  auto* li_end = reinterpret_cast<unsigned char*>(reinterpret_cast<char*>(fi) + fi[0]);
  size_t addr = 0;
  int prev_file = -1;
  int prev_line = -1;
  while (li + 1 + sizeof(ADDRESS_TYPE) <= li_end) {
    unsigned char const len = *li++;
    ADDRESS_TYPE abs_line;
    memcpy(&abs_line, li, sizeof(ADDRESS_TYPE));
    li += sizeof(ADDRESS_TYPE);
    int fidx = 0;
    int lline = 0;
    translate_absolute_line(abs_line, &fi[2], &fidx, &lline, &fi[fi[1]]);
    if (!(fidx == prev_file && lline == prev_line)) {
      for (const auto& ft : fid_targets) {
        if (ft.first == fidx) {
          ft.second->push_back({p, addr, lline});
          break;
        }
      }
    }
    prev_file = fidx;
    prev_line = lline;
    addr += len;
  }
}

int bind_best_runs(const std::vector<RunRef>& runs, int req_line, int bp_id) {
  auto it = std::lower_bound(runs.begin(), runs.end(), req_line,
                             [](const RunRef& r, int line) { return r.line < line; });
  if (it == runs.end()) {
    return -1;
  }
  int const best = it->line;
  bool bound = false;
  for (; it != runs.end() && it->line == best; ++it) {
    if (register_addr(it->prog, it->addr, bp_id)) {
      bound = true;
    }
  }
  return bound ? best : -1;
}

void bind_source_files(const std::unordered_set<std::string>& canons,
                       program_t* extra = nullptr, const program_t* skip = nullptr) {
  auto& s = g_session;
  std::unordered_set<std::string> active_canons;
  for (const std::string& canon : canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    for (const auto& bp : sit->second) {
      if (bp.is_valid()) {
        active_canons.insert(canon);
        break;
      }
    }
  }
  if (active_canons.empty()) {
    return;
  }

  std::unordered_set<program_t*> progs;
  collect_programs(progs, extra, skip);

  std::unordered_map<std::string, std::unordered_map<program_t*, std::vector<RunRef>>>
      primary_by_canon;
  std::unordered_map<std::string, std::vector<RunRef>> include_by_canon;

  for (program_t* p : progs) {
    std::string_view const prog_canon = canonical_prog_path_view(p->filename);
    scan_program_runs(p, [&](const std::string& key) -> std::vector<RunRef>* {
      if (!active_canons.count(key)) {
        return nullptr;
      }
      if (key == prog_canon) {
        return &primary_by_canon[key][p];
      }
      return &include_by_canon[key];
    });
  }

  for (const std::string& canon : active_canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    program_t* live_primary = nullptr;
    if (extra && extra != skip && canonical_prog_path_view(extra->filename) == canon) {
      live_primary = extra;
    } else if (object_t* ob = ObjectTable::instance().find(canon)) {
      if (!(ob->flags & O_DESTRUCTED) && ob->prog && ob->prog != skip) {
        live_primary = ob->prog;
      }
    }

    auto pit = primary_by_canon.find(canon);
    if (pit != primary_by_canon.end()) {
      for (auto& [prog_p, pruns] : pit->second) {
        std::sort(pruns.begin(), pruns.end(), [](const RunRef& a, const RunRef& b) {
          return a.line < b.line;
        });
      }
    }
    auto iit = include_by_canon.find(canon);
    if (iit != include_by_canon.end()) {
      std::sort(iit->second.begin(), iit->second.end(), [](const RunRef& a, const RunRef& b) {
        return a.line < b.line;
      });
    }

    for (auto& bp : sit->second) {
      bp.rebind_on_free = false;
      if (!bp.is_valid()) {
        continue;
      }
      bool bound_primary = false;
      int live_line = -1;
      int min_primary_line = -1;
      if (pit != primary_by_canon.end()) {
        for (const auto& [prog_p, pruns] : pit->second) {
          int const best_p = bind_best_runs(pruns, bp.req_line, bp.id);
          if (best_p >= 0) {
            bound_primary = true;
            if (prog_p == live_primary) {
              live_line = best_p;
            }
            if (min_primary_line < 0 || best_p < min_primary_line) {
              min_primary_line = best_p;
            }
          }
        }
      }

      int inc_line = -1;
      if (iit != include_by_canon.end() && !iit->second.empty()) {
        inc_line = bind_best_runs(iit->second, bp.req_line, bp.id);
      }

      if (bound_primary) {
        bp.verified = true;
        bp.actual_line = (live_line >= 0) ? live_line : min_primary_line;
      } else if (inc_line >= 0) {
        bp.verified = true;
        bp.actual_line = inc_line;
      }
    }
  }
}

void rebind_source_files(const std::unordered_set<std::string>& canons,
                         program_t* extra = nullptr, const program_t* skip = nullptr) {
  auto& s = g_session;
  std::unordered_set<int> remove_ids;
  for (const std::string& canon : canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    for (auto& bp : sit->second) {
      if (bp.bound_count > 0 || s.bp_bound_addrs.count(bp.id)) {
        remove_ids.insert(bp.id);
      }
      s.bp_by_id[bp.id] = &bp;
      bp.verified = false;
      bp.rebind_on_free = false;
      bp.actual_line = bp.req_line;
    }
  }
  unbind_ids(remove_ids);
  for (const std::string& canon : canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    for (auto& bp : sit->second) {
      bp.bound_count = 0;
    }
  }
  bind_source_files(canons, extra, skip);
  invalidate_bp_cache();
  update_flags();
}

std::map<int, std::pair<bool, int>> snapshot_source_bp_states(
    const std::unordered_set<std::string>& canons) {
  auto& s = g_session;
  std::map<int, std::pair<bool, int>> before;
  for (const std::string& canon : canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    for (const auto& bp : sit->second) {
      before[bp.id] = {bp.verified, bp.verified ? bp.actual_line : bp.req_line};
    }
  }
  return before;
}

void collect_changed_source_bp_events(const std::unordered_set<std::string>& canons,
                                      const std::map<int, std::pair<bool, int>>& before,
                                      std::vector<djson>& events) {
  auto& s = g_session;
  if (!s.is_attached()) {
    return;
  }
  for (const std::string& canon : canons) {
    auto sit = s.bps.find(canon);
    if (sit == s.bps.end()) {
      continue;
    }
    for (const auto& bp : sit->second) {
      int const line = bp.verified ? bp.actual_line : bp.req_line;
      auto it = before.find(bp.id);
      if (it == before.end() || it->second.first != bp.verified || it->second.second != line) {
        events.push_back({{"reason", "changed"},
                          {"breakpoint", {{"id", bp.id}, {"verified", bp.verified}, {"line", line}}}});
      }
    }
  }
}

std::string trim_bp_ws(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

void validate_bp_clauses(SrcBp& bp, const std::string& raw_hit, const std::string& raw_cond,
                         const std::string& raw_log, std::string& err_out) {
  if (raw_hit.size() > kMaxHitConditionBytes) {
    bp.hit_condition_valid = false;
    err_out = "hitCondition exceeds maximum length";
    return;
  }
  bp.hit_condition = raw_hit;
  bp.hit_condition_valid = parse_hit_condition(bp.hit_condition, bp.hit_op, bp.hit_n, err_out);
  if (!bp.hit_condition_valid) {
    return;
  }

  std::string cond = trim_bp_ws(raw_cond);
  if (cond.size() > kMaxConditionBytes) {
    bp.condition_valid = false;
    err_out = "condition exceeds maximum length";
    return;
  }
  bp.condition = std::move(cond);
  if (!bp.condition.empty()) {
    bp.condition_valid = parse_expr(bp.condition, bp.condition_ast, err_out);
    if (!bp.condition_valid) {
      return;
    }
  }

  if (raw_log.size() > kMaxLogMessageBytes) {
    bp.log_message_valid = false;
    err_out = "logMessage exceeds maximum length";
    return;
  }
  bp.log_message = raw_log;
  if (!bp.log_message.empty()) {
    bp.log_message_valid = parse_log_message(bp.log_message, bp.log_parts, err_out);
  }
}

}  // namespace

std::string canonical_lpc_path(const char* path) {
  if (!path) {
    return "";
  }
  std::string const stripped = strip_client_root_prefix(path);
  std::string_view sv(stripped);
  while (!sv.empty() && sv.front() == '/') {
    sv.remove_prefix(1);
  }
  return std::string(strip_ext_view(sv));
}

// DAP setBreakpoints: replace the full breakpoint set for one source file and
// answer with the per-breakpoint verification results, in request order.
djson set_breakpoints_request(const djson& args, std::string* err) {
  auto& s = g_session;

  size_t raw_count = 0;
  bool use_bp_array = false;
  if (args.contains("breakpoints") && args["breakpoints"].is_array()) {
    raw_count = args["breakpoints"].size();
    use_bp_array = true;
  } else if (args.contains("lines") && args["lines"].is_array()) {
    raw_count = args["lines"].size();
  }
  if (raw_count > kMaxBreakpointsPerRequest) {
    if (err) {
      *err = "too many breakpoints in one request";
    }
    return djson();
  }

  std::string client_path;
  int src_ref = 0;
  if (args.contains("source") && args["source"].is_object()) {
    client_path = json_str(args["source"], "path", "");
    if (client_path.empty()) {
      src_ref = json_arg_int(args["source"], "sourceReference", 0);
    }
  }
  if (client_path.empty() && src_ref > 0) {
    auto it = s.ref_sources.find(src_ref);
    if (it != s.ref_sources.end()) {
      client_path = it->second;
    }
  }
  if (client_path.size() > kMaxSourcePathBytes * 2) {
    if (err) {
      *err = "source path exceeds maximum length";
    }
    return djson();
  }
  std::string const canon = canonical_lpc_path(client_path.c_str());
  if (canon.size() > kMaxSourcePathBytes) {
    if (err) {
      *err = "source path exceeds maximum length";
    }
    return djson();
  }

  struct ReqBp {
    int line = 0;
    std::string hit_condition;
    std::string condition;
    std::string log_message;
  };
  std::vector<ReqBp> reqs;
  reqs.reserve(raw_count);
  if (use_bp_array) {
    size_t idx = 0;
    for (const auto& b : args["breakpoints"]) {
      if (idx++ < kMaxBreakpointsPerFile) {
        reqs.push_back({json_arg_int(b, "line", 0), json_str(b, "hitCondition"),
                        json_str(b, "condition"), json_str(b, "logMessage")});
      } else {
        reqs.push_back({json_arg_int(b, "line", 0), "", "", ""});
      }
    }
  } else if (raw_count > 0) {
    for (const auto& l : args["lines"]) {
      reqs.push_back({json_to_int(l, 0), "", "", ""});
    }
  }

  if (canon.empty()) {
    djson result = djson::array();
    for (const auto& req : reqs) {
      result.push_back({{"verified", false}, {"line", req.line}, {"message", "unknown source"}});
    }
    return djson{{"breakpoints", std::move(result)}};
  }

  std::unordered_set<int> old_ids;
  if (auto old_it = s.bps.find(canon); old_it != s.bps.end()) {
    for (const auto& bp : old_it->second) {
      if (bp.bound_count > 0 || s.bp_bound_addrs.count(bp.id)) {
        old_ids.insert(bp.id);
      }
      s.bp_by_id.erase(bp.id);
    }
  }
  unbind_ids(old_ids);
  s.bps.erase(canon);

  size_t total_other = s.fbps.size();
  for (const auto& [k, existing] : s.bps) {
    total_other += existing.size();
  }
  size_t const cap_remaining =
      total_other < kMaxTotalBreakpoints ? (kMaxTotalBreakpoints - total_other) : 0;
  size_t const file_cap = std::min(kMaxBreakpointsPerFile, cap_remaining);
  size_t const accepted = std::min(reqs.size(), file_cap);

  std::vector<std::string> hit_errs;
  if (accepted > 0) {
    auto& list = s.bps[canon];
    list.reserve(accepted);
    for (size_t i = 0; i < accepted; i++) {
      const auto& req = reqs[i];
      SrcBp bp;
      bp.id = s.next_bp_id++;
      bp.req_line = req.line;
      bp.actual_line = req.line;
      bp.canon = canon;
      bp.is_function = false;
      std::string bp_err;
      validate_bp_clauses(bp, req.hit_condition, req.condition, req.log_message, bp_err);
      hit_errs.push_back(bp.is_valid() ? std::string() : std::move(bp_err));
      list.push_back(std::move(bp));
    }
    for (auto& bp : list) {
      s.bp_by_id[bp.id] = &bp;
    }
  }
  bind_source_files({canon});
  invalidate_bp_cache();
  update_flags();

  djson result = djson::array();
  if (accepted > 0) {
    auto it = s.bps.find(canon);
    if (it != s.bps.end()) {
      for (size_t i = 0; i < it->second.size(); i++) {
        const auto& bp = it->second[i];
        djson entry = {{"id", bp.id},
                       {"verified", bp.verified},
                       {"line", bp.verified ? bp.actual_line : bp.req_line}};
        if (i < hit_errs.size() && !hit_errs[i].empty()) {
          entry["message"] = std::move(hit_errs[i]);
        }
        result.push_back(std::move(entry));
      }
    }
  }
  for (size_t i = accepted; i < reqs.size(); i++) {
    result.push_back({{"verified", false},
                      {"line", reqs[i].line},
                      {"message", "breakpoint limit exceeded"}});
  }
  return djson{{"breakpoints", std::move(result)}};
}

// DAP setFunctionBreakpoints: replace the whole function-breakpoint set.
djson set_function_breakpoints_request(const djson& args, std::string* err) {
  auto& s = g_session;
  if (args.contains("breakpoints") && args["breakpoints"].is_array() &&
      args["breakpoints"].size() > kMaxBreakpointsPerRequest) {
    if (err) {
      *err = "too many breakpoints in one request";
    }
    return djson();
  }
  std::unordered_set<int> old_ids;
  for (const auto& fb : s.fbps) {
    if (fb.bp.bound_count > 0 || s.bp_bound_addrs.count(fb.bp.id)) {
      old_ids.insert(fb.bp.id);
    }
    s.bp_by_id.erase(fb.bp.id);
  }
  unbind_ids(old_ids);
  s.fbps.clear();
  s.fbps_by_fn.clear();

  size_t total_src = 0;
  for (const auto& [k, list] : s.bps) {
    total_src += list.size();
  }
  size_t const cap = total_src < kMaxTotalBreakpoints ? (kMaxTotalBreakpoints - total_src) : 0;

  std::vector<std::string> errs;
  size_t overflow_count = 0;
  if (args.contains("breakpoints") && args["breakpoints"].is_array()) {
    size_t const req_n = args["breakpoints"].size();
    s.fbps.reserve(std::min(req_n, cap));
    for (const auto& b : args["breakpoints"]) {
      if (s.fbps.size() >= cap) {
        overflow_count++;
        continue;
      }
      FuncBp fb;
      fb.bp.id = s.next_bp_id++;
      fb.bp.is_function = true;
      std::string raw_name = json_str(b, "name");
      std::string raw_hit = json_str(b, "hitCondition");
      std::string raw_cond = json_str(b, "condition");
      std::string raw_log = json_str(b, "logMessage");
      std::string bp_err;
      if (raw_name.size() > kMaxFuncBpNameBytes) {
        fb.bp.hit_condition_valid = false;
        bp_err = "function breakpoint name exceeds maximum length";
      } else {
        size_t const sep = raw_name.rfind("::");
        if (sep != std::string::npos) {
          fb.path = canonical_lpc_path(raw_name.substr(0, sep).c_str());
          fb.fn = raw_name.substr(sep + 2);
        } else {
          fb.fn = std::move(raw_name);
        }
        if (fb.fn.empty() || (sep != std::string::npos && fb.path.empty())) {
          fb.bp.hit_condition_valid = false;
          bp_err = "expected a function name, or path::function";
        } else {
          validate_bp_clauses(fb.bp, raw_hit, raw_cond, raw_log, bp_err);
        }
      }
      errs.push_back(fb.bp.is_valid() ? std::string() : std::move(bp_err));
      s.fbps.push_back(std::move(fb));
    }
  }
  for (size_t k = 0; k < s.fbps.size(); k++) {
    s.bp_by_id[s.fbps[k].bp.id] = &s.fbps[k].bp;
    if (s.fbps[k].bp.is_valid() && !s.fbps[k].fn.empty()) {
      s.fbps_by_fn[s.fbps[k].fn].push_back(k);
    }
  }
  if (!s.fbps_by_fn.empty()) {
    std::unordered_set<program_t*> progs;
    collect_programs(progs, nullptr, nullptr);
    for (program_t* p : progs) {
      bind_fbps_in_program(p, nullptr);
    }
  }
  invalidate_bp_cache();
  update_flags();

  djson result = djson::array();
  for (size_t i = 0; i < s.fbps.size(); i++) {
    djson entry = {{"id", s.fbps[i].bp.id}, {"verified", s.fbps[i].bp.verified}};
    if (!errs[i].empty()) {
      entry["message"] = std::move(errs[i]);
    }
    result.push_back(std::move(entry));
  }
  for (size_t i = 0; i < overflow_count; i++) {
    result.push_back({{"verified", false}, {"message", "breakpoint limit exceeded"}});
  }
  return djson{{"breakpoints", std::move(result)}};
}

bool is_function_breakpoint(int bp_id) {
  auto it = g_session.bp_by_id.find(bp_id);
  return it != g_session.bp_by_id.end() && it->second && it->second->is_function;
}

bool breakpoint_hit_should_stop(SrcBp& bp) {
  bp.hit_count++;
  if (bp.hit_condition.empty()) {
    return true;
  }
  if (bp.hit_op == HitOp::kUnparsed) {
    std::string err;
    if (!parse_hit_condition(bp.hit_condition, bp.hit_op, bp.hit_n, err)) {
      return true;
    }
  }
  int64_t const count = bp.hit_count;
  int64_t const n = bp.hit_n;
  switch (bp.hit_op) {
    case HitOp::kGe:
      return count >= n;
    case HitOp::kGt:
      return count > n;
    case HitOp::kLe:
      return count <= n;
    case HitOp::kLt:
      return count < n;
    case HitOp::kEq:
      return count == n;
    case HitOp::kNe:
      return count != n;
    case HitOp::kMod:
      return n != 0 && (count % n) == 0;
    default:
      return true;
  }
}

bool breakpoint_hit_should_stop(int bp_id) {
  auto& s = g_session;
  auto it = s.bp_by_id.find(bp_id);
  if (it == s.bp_by_id.end() || !it->second) {
    return true;
  }
  return breakpoint_hit_should_stop(*it->second);
}

BpHitAction evaluate_breakpoint_hit(SrcBp& bp, const FrameRegs* frame, std::string* log_out,
                                    std::string* err_out) {
  if (log_out) log_out->clear();
  if (err_out) err_out->clear();
  if (bp.condition_ast) {
    EvalValue cond_val;
    std::string eval_err;
    if (!eval_expr_ast(*bp.condition_ast, frame, cond_val, eval_err)) {
      if (err_out && bp.error_logs < kMaxBpErrorLogs) {
        bp.error_logs++;
        *err_out = "Breakpoint #" + std::to_string(bp.id) + " condition error: " + eval_err;
      }
      // Pause on runtime condition error (throttled diagnostics above) so broken
      // conditions are immediately visible, matching docs/concepts/general/debugger.md.
      return BpHitAction::kStop;
    }
    if (!eval_is_truthy(cond_val.sv())) {
      return BpHitAction::kSkip;
    }
  }
  if (!breakpoint_hit_should_stop(bp)) {
    return BpHitAction::kSkip;
  }
  if (!bp.log_message.empty()) {
    if (log_out) {
      *log_out = format_log_message(bp.log_parts, frame);
    }
    return BpHitAction::kLog;
  }
  return BpHitAction::kStop;
}

BpHitAction evaluate_breakpoint_hit(int bp_id, const FrameRegs* frame, std::string* log_out,
                                    std::string* err_out) {
  if (log_out) log_out->clear();
  if (err_out) err_out->clear();
  auto& s = g_session;
  auto it = s.bp_by_id.find(bp_id);
  if (it == s.bp_by_id.end() || !it->second) {
    return BpHitAction::kStop;
  }
  return evaluate_breakpoint_hit(*it->second, frame, log_out, err_out);
}

void breakpoints_on_program_loaded(program_t* prog) {
  auto& s = g_session;
  if ((s.bps.empty() && s.fbps_by_fn.empty()) || !prog) {
    return;
  }

  std::vector<djson> changed_events;
  bind_fbps_in_program(prog, &changed_events);

  std::string_view const prog_canon = canonical_prog_path_view(prog->filename);
  std::map<std::string, std::vector<RunRef>> matched_src;
  if (!s.bps.empty()) {
    scan_program_runs(prog, [&s, &matched_src](const std::string& key) -> std::vector<RunRef>* {
      auto sit = s.bps.find(key);
      if (sit == s.bps.end()) {
        return nullptr;
      }
      for (const auto& bp : sit->second) {
        if (bp.is_valid()) {
          return &matched_src[key];
        }
      }
      return nullptr;
    });
  }

  object_t* live_ob =
      !prog_canon.empty() ? ObjectTable::instance().find(std::string(prog_canon)) : nullptr;
  program_t* old_gen =
      (live_ob && !(live_ob->flags & O_DESTRUCTED) && live_ob->prog && live_ob->prog != prog &&
       canonical_prog_path_view(live_ob->prog->filename) == prog_canon)
          ? live_ob->prog
          : nullptr;

  std::unordered_set<int> old_gen_bp_ids;
  if (old_gen && !matched_src.empty()) {
    auto oit = s.bp_by_prog.find(old_gen);
    if (oit != s.bp_by_prog.end()) {
      for (char* addr : oit->second.addrs) {
        auto ait = s.bp_addrs.find(addr);
        if (ait != s.bp_addrs.end()) {
          old_gen_bp_ids.insert(ait->second.begin(), ait->second.end());
        }
      }
    }
  }

  std::unordered_set<std::string> rebind_canons;
  for (auto& [canon, pruns] : matched_src) {
    std::sort(pruns.begin(), pruns.end(), [](const RunRef& a, const RunRef& b) {
      return a.line < b.line;
    });
    if (canon == prog_canon) {
      continue;  // Primary files bind per-generation without clearing existing generations.
    }
    auto bit = s.bps.find(canon);
    if (bit == s.bps.end()) {
      continue;
    }
    for (const auto& bp : bit->second) {
      if (!bp.is_valid() || !bp.verified) {
        continue;
      }
      auto it = std::lower_bound(pruns.begin(), pruns.end(), bp.req_line,
                                 [](const RunRef& r, int line) { return r.line < line; });
      if ((it != pruns.end() && it->line < bp.actual_line) ||
          (!old_gen && (it == pruns.end() || it->line != bp.actual_line))) {
        rebind_canons.insert(canon);
        break;
      }
    }
  }

  if (!rebind_canons.empty()) {
    auto before = snapshot_source_bp_states(rebind_canons);
    rebind_source_files(rebind_canons, prog, nullptr);
    collect_changed_source_bp_events(rebind_canons, before, changed_events);
  }

  if (!old_gen_bp_ids.empty()) {
    // Recompile pre-swap: bind new generation's addresses for header BPs held by
    // old_gen so __INIT can hit moved lines without altering bp.actual_line yet.
    for (const auto& [canon, pruns] : matched_src) {
      if (canon == prog_canon) {
        continue;
      }
      auto bit = s.bps.find(canon);
      if (bit == s.bps.end()) {
        continue;
      }
      for (auto& bp : bit->second) {
        if (!bp.is_valid() || !bp.verified || !old_gen_bp_ids.count(bp.id)) {
          continue;
        }
        auto it = std::lower_bound(pruns.begin(), pruns.end(), bp.req_line,
                                   [](const RunRef& r, int line) { return r.line < line; });
        if (it == pruns.end() || it->line == bp.actual_line) {
          continue;
        }
        int const best = it->line;
        bool bound_pre = false;
        for (; it != pruns.end() && it->line == best; ++it) {
          if (register_addr(prog, it->addr, bp.id)) {
            bound_pre = true;
          }
        }
        if (bound_pre) {
          bp.rebind_on_free = true;
        }
      }
    }
  }

  for (const auto& [canon, pruns] : matched_src) {
    if (rebind_canons.count(canon)) {
      continue;
    }
    auto bit = s.bps.find(canon);
    if (bit == s.bps.end()) {
      continue;
    }
    bool const is_primary = (canon == prog_canon);
    for (auto& bp : bit->second) {
      if (!bp.is_valid()) {
        continue;
      }
      auto it = std::lower_bound(pruns.begin(), pruns.end(), bp.req_line,
                                 [](const RunRef& r, int line) { return r.line < line; });
      if (it == pruns.end()) {
        continue;
      }
      int const best = it->line;
      if (!is_primary && bp.verified && best != bp.actual_line) {
        continue;  // Keep the earlier (closer) binding; rebind_source_files handles removal if needed.
      }
      bool const was_verified = bp.verified;
      int const prev_line = was_verified ? bp.actual_line : bp.req_line;
      bool bound_any = false;
      for (; it != pruns.end() && it->line == best; ++it) {
        if (register_addr(prog, it->addr, bp.id)) {
          bound_any = true;
        }
      }
      if (bound_any) {
        bp.verified = true;
        bp.actual_line = best;
        if ((!was_verified || prev_line != best) && s.is_attached()) {
          changed_events.push_back(
              {{"reason", "changed"},
               {"breakpoint", {{"id", bp.id}, {"verified", true}, {"line", bp.actual_line}}}});
        }
      }
    }
  }

  invalidate_bp_cache();
  update_flags();
  for (auto& ev : changed_events) {
    if (!s.is_attached()) {
      break;
    }
    send_event("breakpoint", std::move(ev));
  }
}

void breakpoints_on_program_freed(program_t* prog) {
  auto& s = g_session;
  auto pit = s.bp_by_prog.find(prog);
  if (pit == s.bp_by_prog.end()) {
    return;
  }

  std::vector<char*> addrs = std::move(pit->second.addrs);
  s.bp_by_prog.erase(pit);

  // Pass 1: unlink all bytecode addresses from this program without allocating, so even if
  // Pass 2 throws std::bad_alloc no dangling char* / BpAddrMeta::prog keys remain.
  for (char* addr : addrs) {
    auto ait = s.bp_addrs.find(addr);
    if (ait == s.bp_addrs.end()) {
      continue;
    }
    for (int id : ait->second) {
      auto bpit = s.bp_by_id.find(id);
      if (bpit != s.bp_by_id.end() && bpit->second) {
        if (--bpit->second->bound_count <= 0) {
          bpit->second->bound_count = 0;
          s.bp_bound_addrs.erase(id);
          bpit->second->free_action = BpFreeAction::kDrop;
        } else if (bpit->second->rebind_on_free && !bpit->second->is_function &&
                   !bpit->second->canon.empty()) {
          bpit->second->rebind_on_free = false;
          bpit->second->free_action = BpFreeAction::kRebind;
        }
      }
    }
    size_t const n = ait->second.size();
    s.total_bp_bindings = (s.total_bp_bindings > n) ? (s.total_bp_bindings - n) : 0;
    s.bp_addrs.erase(ait);
    s.bp_addr_pos.erase(addr);
    s.bp_addr_meta.erase(addr);
  }

  DEFER {
    for (auto& [id, bp] : s.bp_by_id) {
      (void)id;
      if (bp) {
        bp->free_action = BpFreeAction::kNone;
      }
    }
    invalidate_bp_cache();
    update_flags();
  };

  std::unordered_set<std::string> affected_canons;
  std::vector<int> zero_fbp_ids;
  for (auto& [id, bp] : s.bp_by_id) {
    if (!bp) {
      continue;
    }
    BpFreeAction const act = bp->free_action;
    bp->free_action = BpFreeAction::kNone;
    switch (act) {
      case BpFreeAction::kNone:
        break;
      case BpFreeAction::kDrop:
        if (bp->is_function) {
          zero_fbp_ids.push_back(id);
        } else if (!bp->canon.empty()) {
          affected_canons.insert(bp->canon);
        }
        break;
      case BpFreeAction::kRebind:
        if (!bp->is_function && !bp->canon.empty()) {
          affected_canons.insert(bp->canon);
        }
        break;
    }
  }

  if (prog->filename) {
    std::string prog_canon(canonical_prog_path_view(prog->filename));
    if (!prog_canon.empty() && s.bps.count(prog_canon)) {
      affected_canons.insert(std::move(prog_canon));
    }
  }

  std::vector<djson> events;
  if (!affected_canons.empty()) {
    auto before = snapshot_source_bp_states(affected_canons);
    rebind_source_files(affected_canons, nullptr, prog);
    collect_changed_source_bp_events(affected_canons, before, events);
  }

  for (int id : zero_fbp_ids) {
    auto bpit = s.bp_by_id.find(id);
    if (bpit != s.bp_by_id.end() && bpit->second && bpit->second->verified) {
      bpit->second->verified = false;
      if (s.is_attached()) {
        events.push_back(
            {{"reason", "changed"}, {"breakpoint", {{"id", id}, {"verified", false}}}});
      }
    }
  }
  invalidate_bp_cache();
  update_flags();
  for (auto& ev : events) {
    if (!s.is_attached()) {
      break;
    }
    send_event("breakpoint", std::move(ev));
  }
}

void breakpoints_clear_all() {
  auto& s = g_session;
  s.bps.clear();
  s.fbps.clear();
  s.fbps_by_fn.clear();
  s.bp_addrs.clear();
  s.bp_addr_meta.clear();
  s.bp_addr_pos.clear();
  s.bp_bound_addrs.clear();
  s.bp_by_prog.clear();
  s.bp_by_id.clear();
  s.total_bp_bindings = 0;
  invalidate_bp_cache();
  update_flags();
}

}  // namespace dbg

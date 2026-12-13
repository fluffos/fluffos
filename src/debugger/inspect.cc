// Read-only inspection: stack frames, scopes, variables, loaded sources,
// object/file browsing, expression evaluation, and disassembly.

#include "base/std.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <cwctype>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include "ghc/filesystem.hpp"

#include "vm/internal/base/interpret.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/base/mapping.h"
#include "vm/internal/base/promise.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/hooks.h"
#include "vm/internal/otable.h"
#include "vm/internal/simulate.h"
#include "compiler/internal/disassembler.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"
#include "debugger/eval.h"

namespace dbg {

namespace fs = ghc::filesystem;

namespace {

constexpr size_t kStringPreviewCap = 200;
constexpr int kDefaultPage = 1000;
constexpr size_t kMaxSourceBytes = 2u << 20;

bool stack_has_lvalue(const svalue_t* start, const svalue_t* end_inclusive) {
  if (!start || !end_inclusive) {
    return false;
  }
  for (const svalue_t* p = start; p <= end_inclusive; ++p) {
    if ((p->type == T_LVALUE && p->subtype != LVALUE_FOREACH) || p->type == T_LVALUE_BYTE ||
        p->type == T_LVALUE_RANGE || p->type == T_LVALUE_CODEPOINT) {
      return true;
    }
  }
  return false;
}

bool has_inflight_lvalue() {
  if (stack_has_lvalue(start_of_stack, sp)) {
    return true;
  }
  bool found = false;
  hooks_for_each_suspended_stack(
      [](svalue_t* s, svalue_t* e, void* ctx) {
        auto* flag = static_cast<bool*>(ctx);
        if (!*flag && stack_has_lvalue(s, e)) {
          *flag = true;
        }
      },
      nullptr, &found);
  return found;
}

inline int page_end(int size, int start, int count) {
  long long const e = static_cast<long long>(start) + count;
  long long const lim = static_cast<long long>(size);
  return static_cast<int>(e < lim ? e : lim);
}

inline int page_start(int start) { return start < 0 ? 0 : start; }

#ifdef _WIN32
bool win32_final_path_from_handle(HANDLE h, fs::path& out) {
  DWORD const need = GetFinalPathNameByHandleW(h, nullptr, 0, FILE_NAME_NORMALIZED);
  if (need == 0) {
    return false;
  }
  std::wstring buf(need, L'\0');
  DWORD const got = GetFinalPathNameByHandleW(h, &buf[0], need, FILE_NAME_NORMALIZED);
  if (got == 0 || got >= need) {
    return false;
  }
  buf.resize(got);
  std::wstring norm;
  if (buf.compare(0, 8, L"\\\\?\\UNC\\") == 0) {
    norm = L"\\\\" + buf.substr(8);
  } else if (buf.compare(0, 4, L"\\\\?\\") == 0) {
    norm = buf.substr(4);
  } else {
    norm = std::move(buf);
  }
  out = fs::path(norm);
  return true;
}

bool win32_final_path(const fs::path& p, fs::path& out) {
  HANDLE const h = CreateFileW(p.wstring().c_str(), 0,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    return false;
  }
  bool const ok = win32_final_path_from_handle(h, out);
  CloseHandle(h);
  return ok;
}
#endif

fs::path mudlib_root_canonical() {
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  if (ec) {
    return fs::path();
  }
#ifdef _WIN32
  fs::path final_root;
  if (win32_final_path(cwd, final_root)) {
    return final_root;
  }
#endif
  fs::path can = fs::canonical(cwd, ec);
  if (ec) {
    return cwd;
  }
  return can;
}

bool is_within_root(const fs::path& root, const fs::path& cand) {
  if (root.empty()) {
    return false;
  }
  auto rit = root.begin();
  auto cit = cand.begin();
  for (; rit != root.end(); ++rit, ++cit) {
    if (cit == cand.end()) {
      return false;
    }
#ifdef _WIN32
    std::wstring const rw = rit->wstring();
    std::wstring const cw = cit->wstring();
    if (rw.size() != cw.size()) {
      return false;
    }
    for (size_t i = 0; i < rw.size(); i++) {
      if (std::towlower(rw[i]) != std::towlower(cw[i])) {
        return false;
      }
    }
#else
    if (*rit != *cit) {
      return false;
    }
#endif
  }
  return true;
}

#ifdef _WIN32
bool is_win32_reserved_device(std::string_view comp) {
  while (!comp.empty() && (comp.back() == ' ' || comp.back() == '.')) {
    comp.remove_suffix(1);
  }
  size_t const dot = comp.find('.');
  if (dot != std::string_view::npos) {
    comp = comp.substr(0, dot);
  }
  while (!comp.empty() && comp.back() == ' ') {
    comp.remove_suffix(1);
  }
  if (comp.size() < 3 || comp.size() > 4) {
    return false;
  }
  char up[4];
  for (size_t i = 0; i < comp.size(); i++) {
    up[i] = static_cast<char>(std::toupper(static_cast<unsigned char>(comp[i])));
  }
  std::string_view const u(up, comp.size());
  if (u == "CON" || u == "PRN" || u == "AUX" || u == "NUL") {
    return true;
  }
  if ((u.size() == 4) && (u.substr(0, 3) == "COM" || u.substr(0, 3) == "LPT") && u[3] >= '1' &&
      u[3] <= '9') {
    return true;
  }
  return false;
}
#endif

bool prefix_eq(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) {
    return false;
  }
#ifdef _WIN32
  for (size_t i = 0; i < a.size(); i++) {
    if (tolower(static_cast<unsigned char>(a[i])) != tolower(static_cast<unsigned char>(b[i]))) {
      return false;
    }
  }
  return true;
#else
  if (a.size() >= 2 && isalpha(static_cast<unsigned char>(a[0])) && a[1] == ':' &&
      (a.size() == 2 || a[2] == '/')) {
    return tolower(static_cast<unsigned char>(a[0])) == tolower(static_cast<unsigned char>(b[0])) &&
           a.substr(1) == b.substr(1);
  }
  return a == b;
#endif
}

bool try_strip_dir_prefix(std::string_view norm, std::string_view prefix, std::string& out) {
  while (prefix.size() > 1 && prefix.back() == '/') {
    prefix.remove_suffix(1);
  }
  if (prefix.empty() || prefix == "/" || norm.size() < prefix.size()) {
    return false;
  }
  if (!prefix_eq(norm.substr(0, prefix.size()), prefix)) {
    return false;
  }
  if (norm.size() == prefix.size()) {
    out = "/";
    return true;
  }
  if (norm[prefix.size()] == '/') {
    out = std::string(norm.substr(prefix.size()));
    return true;
  }
  return false;
}

djson source_json_for_impl(const char* file) {
  std::string rel = (file && *file) ? file : "";
  while (!rel.empty() && rel.front() == '/') {
    rel.erase(0, 1);
  }
  size_t const slash = rel.rfind('/');
  std::string base = slash == std::string::npos ? rel : rel.substr(slash + 1);
  auto& s = g_session;
  if (!s.local_root.empty()) {
    std::string out_path = s.local_root == "/" ? ("/" + rel) : (s.local_root + "/" + rel);
    return djson{{"name", std::move(base)}, {"path", std::move(out_path)}};
  }
  std::string mud_path = "/" + rel;
  auto it = s.source_refs.find(mud_path);
  if (it != s.source_refs.end()) {
    return djson{
        {"name", std::move(base)}, {"path", std::move(mud_path)}, {"sourceReference", it->second}};
  }
  if (s.source_refs.size() >= kMaxSourceRefs) {
    return djson{{"name", std::move(base)}, {"path", std::move(mud_path)}};
  }
  int const ref = s.next_source_ref++;
  s.source_refs.emplace(mud_path, ref);
  s.ref_sources[ref] = mud_path;
  return djson{{"name", std::move(base)}, {"path", std::move(mud_path)}, {"sourceReference", ref}};
}

lpc_coroutine_t* coroutine_for_tid(int tid) {
  auto it = g_session.tid_coros.find(tid);
  return it == g_session.tid_coros.end() ? nullptr : find_parked_coroutine(it->second);
}

const control_stack_t* enclosing_func_entry(const FrameRegs& f) {
  const control_stack_t* p = f.entry;
  if (p && p >= &control_stack[0] && p <= csp && frame_kind(p->framekind) == FRAME_CATCH) {
    while (p > &control_stack[0] && frame_kind(p->framekind) == FRAME_CATCH) {
      p--;
    }
  }
  return p;
}

bool is_uninitialized_top_frame(const control_stack_t* q) {
  if (q != csp || q <= &control_stack[0]) {
    return false;
  }
  short const kind = frame_kind(q->framekind);
  if (kind == FRAME_FUNCTION) {
    int const findex = static_cast<int>(q->fr.table_index);
    if (!current_prog || findex < 0 || findex >= current_prog->num_functions_defined) {
      return true;
    }
    const function_t& fn = current_prog->function_table[findex];
    if (fn.num_arg == 0 && fn.num_local == 0) {
      return false;
    }
    return q->num_local_variables != fn.num_arg + fn.num_local;
  }
  if (kind == FRAME_FUNP) {
    if (!q->fr.funp) {
      return true;
    }
    return q->num_local_variables !=
           q->fr.funp->f.functional.num_arg + q->fr.funp->f.functional.num_local;
  }
  return false;
}

void frame_slot_counts(const FrameRegs& f, int& num_arg, int& num_local) {
  num_arg = -1;
  num_local = -1;
  switch (frame_kind(f.entry->framekind)) {
    case FRAME_FUNCTION: {
      int const findex = static_cast<int>(f.entry->fr.table_index);
      if (!f.prog || findex < 0 || findex >= f.prog->num_functions_defined) {
        return;
      }
      function_t* fn = &f.prog->function_table[findex];
      num_arg = fn->num_arg;
      num_local = fn->num_local;
      break;
    }
    case FRAME_FUNP:
      if (f.entry->fr.funp) {
        num_arg = f.entry->fr.funp->f.functional.num_arg;
        num_local = f.entry->fr.funp->f.functional.num_local;
      }
      break;
    case FRAME_CATCH: {
      const control_stack_t* enc = enclosing_func_entry(f);
      if (enc && enc != f.entry) {
        short const ek = frame_kind(enc->framekind);
        if (ek == FRAME_FUNCTION && f.prog) {
          int const findex = static_cast<int>(enc->fr.table_index);
          if (findex >= 0 && findex < f.prog->num_functions_defined) {
            const function_t* fn = &f.prog->function_table[findex];
            num_arg = fn->num_arg;
            num_local = fn->num_local;
          }
        } else if (ek == FRAME_FUNP && enc->fr.funp) {
          num_arg = enc->fr.funp->f.functional.num_arg;
          num_local = enc->fr.funp->f.functional.num_local;
        }
      }
      break;
    }
    default:
      break;
  }
}

void frame_func(const FrameRegs& f, std::string& name, int& num_arg, int& num_local);

bool get_frame(int idx, FrameRegs& out) {
  return get_frame_regs(idx, out);
}

void frame_func(const FrameRegs& f, std::string& name, int& num_arg, int& num_local) {
  frame_slot_counts(f, num_arg, num_local);
  switch (frame_kind(f.entry->framekind)) {
    case FRAME_FUNCTION: {
      int const findex = static_cast<int>(f.entry->fr.table_index);
      if (!f.prog || findex < 0 || findex >= f.prog->num_functions_defined) {
        name = "<unknown>";
        return;
      }
      function_t* fn = &f.prog->function_table[findex];
      name = fn->funcname ? fn->funcname : "<unknown>";
      break;
    }
    case FRAME_FUNP:
      name = "<function>";
      break;
    case FRAME_CATCH:
      name = "catch";
      break;
    case FRAME_FAKE:
      name = "<fake>";
      break;
    default:
      name = "<unknown frame>";
      break;
  }
}

void frame_line(const FrameRegs& f, const char** file, int* line) {
  frame_line_info(f, file, line);
}

const char* type_name(const svalue_t* sv) { return type_name_svalue(sv); }

const char* promise_state_name(uint8_t state) {
  switch (state) {
    case PROMISE_PENDING:
      return "pending";
    case PROMISE_FULFILLED:
      return "fulfilled";
    case PROMISE_REJECTED:
      return "rejected";
    case PROMISE_CANCELLED:
      return "cancelled";
    default:
      return "?";
  }
}

std::string preview_string(const svalue_t* sv) {
  if (!sv || !sv->u.string) {
    return "\"\"";
  }
  const char* s = sv->u.string;
  size_t const len = SVALUE_STRLEN(sv);
  std::string out;
  out.reserve(std::min(len, kStringPreviewCap) + 28);
  out += '"';
  if (len > kStringPreviewCap) {
    out.append(s, kStringPreviewCap);
    char tail[64];
    snprintf(tail, sizeof(tail), "\"… (%zu chars)", len);
    out += tail;
  } else {
    out.append(s, len);
    out += '"';
  }
  return out;
}

std::string preview(const svalue_t* sv) { return preview_svalue(sv); }

int slot_count(const FrameRegs& f, bool args, int na, int nl) {
  int const n = args ? na : (nl < 0 ? 0 : nl);
  int const avail = args ? f.nslots : f.nslots - na;
  return n < avail ? n : (avail < 0 ? 0 : avail);
}

const char* local_name_for(const FrameRegs& f, int slot) {
  const control_stack_t* eff = enclosing_func_entry(f);
  if (!eff || frame_kind(eff->framekind) != FRAME_FUNCTION || !f.prog) {
    return nullptr;
  }
  int const findex = static_cast<int>(eff->fr.table_index);
  if (findex < 0 || findex >= f.prog->num_functions_defined) {
    return nullptr;
  }
  function_t* fn = &f.prog->function_table[findex];
  lpc_local_names_t** table = lpc_debugger_local_names(f.prog);
  const lpc_local_names_t* names = table ? table[findex] : nullptr;
  if (!names || slot < 0 || slot >= fn->num_arg + fn->num_local) {
    return nullptr;
  }
  return names->at(slot);
}

int make_handle(VarHandle h) {
  auto& s = g_session;
  HandleKey const key{h.kind, h.frame, h.ptr};
  auto it = s.handle_dedup.find(key);
  if (it != s.handle_dedup.end()) {
    return it->second;
  }
  if (s.handles.size() >= kMaxHandles) {
    return 0;
  }
  s.handles.push_back(h);
  int const id = kHandleBase + static_cast<int>(s.handles.size()) - 1;
  s.handle_dedup.emplace(key, id);
  return id;
}

djson render_var(const std::string& name, svalue_t* sv) {
  return render_var_svalue(name, sv, true);
}

void* compound_handle_ptr(const svalue_t* sv) {
  if (!sv) {
    return nullptr;
  }
  switch (sv->type) {
    case T_ARRAY:
    case T_CLASS:
      return (sv->u.arr && sv->u.arr->size > 0) ? sv->u.arr : nullptr;
    case T_MAPPING:
      return (sv->u.map && MAP_COUNT(sv->u.map) > 0) ? sv->u.map : nullptr;
    case T_BUFFER:
      return (sv->u.buf && sv->u.buf->size > 0) ? sv->u.buf : nullptr;
    case T_OBJECT:
      return (sv->u.ob && !(sv->u.ob->flags & O_DESTRUCTED) && sv->u.ob->prog &&
              sv->u.ob->prog->num_variables_total > 0)
                 ? sv->u.ob
                 : nullptr;
    default:
      return nullptr;
  }
}

void render_globals(object_t* ob, int start, int count, djson& out) {
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog || !ob->variables) {
    return;
  }
  int const total = ob->prog->num_variables_total;
  start = page_start(start);
  int const end = page_end(total, start, count);
  for (int i = start; i < end; i++) {
    char* vname = variable_name(ob->prog, i);
    std::string name = vname ? vname : ("global" + std::to_string(i));
    out.push_back(render_var(name, &ob->variables[i]));
  }
}

struct GlobalScanKey {
  const program_t* prog = nullptr;
  int access = 0;
  bool operator==(const GlobalScanKey& o) const { return prog == o.prog && access == o.access; }
};

struct GlobalScanKeyHash {
  size_t operator()(const GlobalScanKey& k) const {
    return std::hash<const program_t*>{}(k.prog) ^ (static_cast<size_t>(k.access) * 2654435761u);
  }
};

struct GlobalVisitedSet {
  GlobalScanKey small[32]{};
  size_t small_len = 0;
  std::unique_ptr<std::unordered_set<GlobalScanKey, GlobalScanKeyHash>> overflow;

  bool insert(const GlobalScanKey& k) {
    if (!overflow) {
      for (size_t i = 0; i < small_len; i++) {
        if (small[i] == k) return false;
      }
      if (small_len < std::size(small)) {
        small[small_len++] = k;
        return true;
      }
      overflow = std::make_unique<std::unordered_set<GlobalScanKey, GlobalScanKeyHash>>();
      for (size_t i = 0; i < small_len; i++) {
        overflow->insert(small[i]);
      }
    }
    return overflow->insert(k).second;
  }
};

// Verify that `target` sits at `want_offset` in `root`'s inherit graph.
// Guards rebound FP_FUNCTIONAL frames (`bind()`) from mis-indexing an unrelated
// target object's variable table.
bool program_inherits_at(const program_t* root, const program_t* target, int want_offset) {
  if (!root || !target || want_offset < 0) return false;
  if (root == target && want_offset == 0) return true;
  struct InhEntry {
    const program_t* prog;
    int offset;
    bool operator==(const InhEntry& o) const { return prog == o.prog && offset == o.offset; }
  };
  struct InhHash {
    size_t operator()(const InhEntry& e) const {
      return std::hash<const program_t*>{}(e.prog) ^
             (static_cast<size_t>(e.offset) * 2654435761u);
    }
  };
  InhEntry small_seen[32];
  size_t small_len = 0;
  std::unique_ptr<std::unordered_set<InhEntry, InhHash>> overflow_seen;
  auto mark_seen = [&](const InhEntry& e) -> bool {
    if (!overflow_seen) {
      for (size_t i = 0; i < small_len; i++) {
        if (small_seen[i] == e) return false;
      }
      if (small_len < std::size(small_seen)) {
        small_seen[small_len++] = e;
        return true;
      }
      overflow_seen = std::make_unique<std::unordered_set<InhEntry, InhHash>>();
      for (size_t i = 0; i < small_len; i++) overflow_seen->insert(small_seen[i]);
    }
    return overflow_seen->insert(e).second;
  };
  InhEntry small_stack[32];
  size_t small_stack_len = 0;
  std::unique_ptr<std::vector<InhEntry>> overflow_stack;
  auto push_stack = [&](const InhEntry& e) {
    if (!overflow_stack) {
      if (small_stack_len < std::size(small_stack)) {
        small_stack[small_stack_len++] = e;
        return;
      }
      overflow_stack = std::make_unique<std::vector<InhEntry>>();
      overflow_stack->reserve(std::size(small_stack) * 2);
      overflow_stack->assign(small_stack, small_stack + small_stack_len);
    }
    overflow_stack->push_back(e);
  };
  auto pop_stack = [&](InhEntry& out) -> bool {
    if (overflow_stack) {
      if (overflow_stack->empty()) return false;
      out = overflow_stack->back();
      overflow_stack->pop_back();
      return true;
    }
    if (small_stack_len == 0) return false;
    out = small_stack[--small_stack_len];
    return true;
  };
  push_stack({root, 0});
  InhEntry cur{};
  while (pop_stack(cur)) {
    for (int i = 0; i < cur.prog->num_inherited; i++) {
      const auto& inh = cur.prog->inherit[i];
      if (!inh.prog) continue;
      int const off = cur.offset + inh.variable_index_offset;
      if (inh.prog == target && off == want_offset) return true;
      InhEntry next{inh.prog, off};
      if (mark_seen(next)) push_stack(next);
    }
  }
  return false;
}

void scan_prog_globals(program_t* p, const char* shared_name, int offset, int inh_type, bool direct,
                       int& visible_idx, int& hidden_idx, GlobalVisitedSet& visited) {
  if (!p || p->num_variables_total == 0 || visible_idx >= 0) {
    return;
  }
  if (!direct && !visited.insert({p, inh_type & DECL_ACCESS})) {
    return;
  }
  int const first =
      (p->num_inherited > 0)
          ? (p->inherit[p->num_inherited - 1].variable_index_offset +
             p->inherit[p->num_inherited - 1].prog->num_variables_total)
          : 0;
  for (int i = p->num_variables_defined - 1; i >= 0; i--) {
    if (p->variable_table && p->variable_table[i] == shared_name) {
      int t = p->variable_types ? DECL_MODIFY(p->variable_types[i], inh_type) : inh_type;
      if (!direct && p->variable_types && (p->variable_types[i] & DECL_PRIVATE)) {
        t = (t & ~DECL_PRIVATE) | DECL_HIDDEN;
      }
      if (!(t & DECL_HIDDEN)) {
        visible_idx = offset + first + i;
        return;
      }
      if (hidden_idx < 0) {
        hidden_idx = offset + first + i;
      }
    }
  }
  for (int i = p->num_inherited - 1; i >= 0; i--) {
    int t = DECL_MODIFY(inh_type, p->inherit[i].type_mod);
    if (!direct && (p->inherit[i].type_mod & DECL_PRIVATE)) {
      t = (t & ~DECL_PRIVATE) | DECL_HIDDEN;
    }
    scan_prog_globals(p->inherit[i].prog, shared_name, offset + p->inherit[i].variable_index_offset,
                      t, false, visible_idx, hidden_idx, visited);
    if (visible_idx >= 0) {
      return;
    }
  }
}

svalue_t* resolve_global(object_t* ob, const std::string& name, std::string& err,
                       program_t* scope_prog = nullptr, int var_offset = 0) {
  return resolve_global_var(ob, name, err, scope_prog, var_offset);
}

bool parse_index_name(const std::string& name, bool is_class, int& out) {
  std::string_view sv(name);
  std::string_view const prefix = is_class ? "member [" : "[";
  if (sv.size() < prefix.size() + 2 || sv.compare(0, prefix.size(), prefix) != 0 ||
      sv.back() != ']') {
    return false;
  }
  sv.remove_prefix(prefix.size());
  sv.remove_suffix(1);
  if (sv.empty()) {
    return false;
  }
  for (char c : sv) {
    if (!isdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  std::string const digits(sv);
  errno = 0;
  char* endp = nullptr;
  long long const v = strtoll(digits.c_str(), &endp, 10);
  if (errno != 0 || endp != digits.c_str() + digits.size() || v < 0 || v > INT_MAX) {
    return false;
  }
  out = static_cast<int>(v);
  return true;
}

svalue_t* resolve_lvalue(int ref, const std::string& name, std::string& err) {
  auto& s = g_session;
  if (ref < kHandleBase) {
    err = "unknown variablesReference";
    return nullptr;
  }
  int const idx = ref - kHandleBase;
  if (idx >= static_cast<int>(s.handles.size())) {
    err = "unknown variablesReference";
    return nullptr;
  }
  VarHandle h = s.handles[idx];
  switch (h.kind) {
    case VarHandle::kScopeArgs:
    case VarHandle::kScopeLocals: {
      FrameRegs f;
      if (!get_frame(h.frame, f) || !f.fp_) {
        err = "stale frame";
        return nullptr;
      }
      std::string fname;
      int na, nl;
      frame_func(f, fname, na, nl);
      if (na < 0) {
        err = "frame has no variables";
        return nullptr;
      }
      bool const args = (h.kind == VarHandle::kScopeArgs);
      int const n = slot_count(f, args, na, nl);
      const char* prefix = args ? "arg" : "local";
      svalue_t* base = args ? f.fp_ : f.fp_ + na;
      for (int i = 0; i < n; i++) {
        int const slot = args ? i : (na + i);
        const char* real = local_name_for(f, slot);
        std::string candidate = real ? real : (prefix + std::to_string(i));
        if (candidate == name) {
          return &base[i];
        }
      }
      err = "no such variable: " + name;
      return nullptr;
    }
    case VarHandle::kScopeGlobals: {
      FrameRegs f;
      if (!get_frame(h.frame, f)) {
        err = "stale frame";
        return nullptr;
      }
      return resolve_global(f.ob, name, err, f.prog, f.var_offset);
    }
    case VarHandle::kObject:
      return resolve_global(static_cast<object_t*>(h.ptr), name, err);
    case VarHandle::kArray:
    case VarHandle::kClass: {
      auto* arr = static_cast<array_t*>(h.ptr);
      int wanted;
      if (!parse_index_name(name, h.kind == VarHandle::kClass, wanted) || wanted < 0 ||
          wanted >= arr->size) {
        err = "no such element: " + name;
        return nullptr;
      }
      return &arr->item[wanted];
    }
    case VarHandle::kMapping: {
      auto* m = static_cast<mapping_t*>(h.ptr);
      svalue_t* found = nullptr;
      int matches = 0;
      for (unsigned int b = 0; b <= m->table_size; b++) {
        for (mapping_node_t* node = m->table[b]; node; node = node->next) {
          std::string key = preview(&node->values[0]);
          if (key.size() > 60) {
            key.resize(60);
            key += "…";
          }
          if (key == name) {
            matches++;
            found = &node->values[1];
          }
        }
      }
      if (matches == 0) {
        err = "no such key: " + name;
        return nullptr;
      }
      if (matches > 1) {
        err = "key preview '" + name +
              "' is ambiguous (multiple keys render identically); not editable via setVariable";
        return nullptr;
      }
      return found;
    }
    default:
      err = "this variable is not editable";
      return nullptr;
  }
}

bool parse_literal(const std::string& text, svalue_t& out, std::string& err) {
  size_t const b = text.find_first_not_of(" \t\r\n");
  size_t const e = text.find_last_not_of(" \t\r\n");
  if (b == std::string::npos || e == std::string::npos || e < b) {
    err = "empty value";
    return false;
  }
  std::string const t = text.substr(b, e - b + 1);

  if (t.front() == '"') {
    std::string decoded;
    size_t i = 1;
    bool closed = false;
    while (i < t.size()) {
      char const c = t[i++];
      if (c == '"') {
        closed = true;
        break;
      }
      if (c == '\\') {
        if (i >= t.size()) {
          err = "unterminated string literal";
          return false;
        }
        char const n = t[i++];
        switch (n) {
          case 'n':
            decoded += '\n';
            break;
          case 't':
            decoded += '\t';
            break;
          case 'r':
            decoded += '\r';
            break;
          case '"':
            decoded += '"';
            break;
          case '\\':
            decoded += '\\';
            break;
          default:
            decoded += '\\';
            decoded += n;
            break;
        }
      } else {
        decoded += c;
      }
    }
    if (!closed || i != t.size()) {
      err = "malformed string literal";
      return false;
    }
    out.type = T_STRING;
    out.subtype = STRING_MALLOC;
    out.u.string = string_copy(decoded.c_str(), "dbg setVariable");
    return true;
  }

  errno = 0;
  char* endp = nullptr;
  long long const ival = strtoll(t.c_str(), &endp, 10);
  if (errno == 0 && endp == t.c_str() + t.size() && endp != t.c_str()) {
    out.type = T_NUMBER;
    out.subtype = 0;
    out.u.number = static_cast<LPC_INT>(ival);
    return true;
  }

  errno = 0;
  endp = nullptr;
  double const fval = strtod(t.c_str(), &endp);
  if (errno == 0 && endp == t.c_str() + t.size() && endp != t.c_str() && std::isfinite(fval)) {
    out.type = T_REAL;
    out.subtype = 0;
    out.u.real = fval;
    return true;
  }

  err =
      "unsupported value syntax; only an integer, float, or double-quoted string literal is "
      "supported";
  return false;
}

bool sanitize_mudlib_path(const std::string& in, std::string& rel) {
  if (in.empty() || in[0] != '/') {
    return false;
  }
  for (char ch : in) {
    if (ch == '\0' || ch == '\\' || ch == ':') {
      return false;
    }
  }
  std::string cleaned;
  size_t i = 0;
  while (i < in.size()) {
    while (i < in.size() && in[i] == '/') {
      i++;
    }
    size_t j = i;
    while (j < in.size() && in[j] != '/') {
      j++;
    }
    std::string const comp = in.substr(i, j - i);
    if (comp == "..") {
      return false;
    }
#ifdef _WIN32
    if (!comp.empty() && comp != "." && is_win32_reserved_device(comp)) {
      return false;
    }
#endif
    if (!comp.empty() && comp != ".") {
      if (!cleaned.empty()) {
        cleaned += '/';
      }
      cleaned += comp;
    }
    i = j;
  }
  rel = std::move(cleaned);
  return true;
}

}  // namespace

bool is_plain_lpc_value(uint32_t t) { return t != 0 && (t & T_ANY) == t && t != T_REF; }

bool get_frame_regs(int idx, FrameRegs& out) {
  if (idx >= kCoroFrameBase) {
    lpc_coroutine_t* coro = coroutine_for_tid(idx - kCoroFrameBase);
    if (!coro || !coro->prog) {
      return false;
    }
    bool const ob_valid = coro->ob && !(coro->ob->flags & O_DESTRUCTED) &&
                          coro->prog_generation == coro->ob->prog_generation &&
                          coro->ob->prog == coro->object_prog;
    out.synth.framekind = FRAME_FUNCTION;
    out.synth.fr.table_index = coro->table_index;
    out.entry = &out.synth;
    out.prog = coro->prog;
    out.ob = ob_valid ? coro->ob : nullptr;
    out.prev_ob =
        (ob_valid && coro->prev_ob && !(coro->prev_ob->flags & O_DESTRUCTED)) ? coro->prev_ob
                                                                              : nullptr;
    out.is_coro = true;
    out.pc_ = coro->prog->program + coro->pc_offset;
    out.fp_ = coro->frame;
    out.top = true;
    out.pre_fetch = false;
    out.var_offset = coro->variable_index_offset;
    out.nslots = coro->frame_size;
    return true;
  }
  if (idx < 0 || idx >= frame_count()) {
    return false;
  }
  control_stack_t* p = csp - idx;
  out.entry = p;
  out.top = (p == csp);
  out.pre_fetch = out.top && !g_session.stopped_post_fetch;
  if (out.top) {
    out.prog = current_prog;
    out.ob = current_object;
    out.pc_ = pc;
    out.fp_ = fp;
    out.var_offset = variable_index_offset;
  } else {
    out.prog = p[1].prog;
    out.ob = p[1].ob;
    out.pc_ = p[1].pc;
    out.fp_ = p[1].fp;
    out.var_offset = p[1].variable_index_offset;
  }
  if (!out.prog) {
    return false;
  }
  if (!out.fp_ || out.fp_ < start_of_stack || out.fp_ > sp) {
    out.nslots = 0;
  } else {
    ptrdiff_t avail = std::min<ptrdiff_t>(sp - out.fp_ + 1, end_of_stack - out.fp_);
    if (!out.top) {
      control_stack_t* q = p + 1;
      while (q <= csp &&
             (frame_kind(q->framekind) == FRAME_CATCH || frame_kind(q->framekind) == FRAME_FAKE)) {
        q++;
      }
      if (q <= csp && !(q == csp && is_uninitialized_top_frame(q))) {
        svalue_t* callee_fp = (q == csp) ? fp : q[1].fp;
        if (callee_fp >= out.fp_ && callee_fp <= end_of_stack) {
          avail = std::min<ptrdiff_t>(avail, callee_fp - out.fp_);
        }
      }
    }
    out.nslots = static_cast<int>(std::min<ptrdiff_t>(avail, static_cast<ptrdiff_t>(INT_MAX)));
    if (out.top) {
      int na = -1;
      int nl = -1;
      frame_slot_counts(out, na, nl);
      if (is_uninitialized_top_frame(p) || (na >= 0 && nl >= 0 && out.nslots < na + nl)) {
        out.nslots = 0;
      }
    }
  }
  return true;
}

void frame_line_info(const FrameRegs& f, const char** file, int* line) {
  if (!f.pc_ || !f.prog || f.prog == &fake_prog) {
    get_explicit_line_number_info(f.pc_, f.prog, file, line);
    return;
  }
  char* qpc = f.pre_fetch ? f.pc_ + 1 : f.pc_;
  char* const end_pc = f.prog->program + f.prog->program_size;
  if (qpc > end_pc) {
    qpc = end_pc;
  }
  get_explicit_line_number_info(qpc, f.prog, file, line);
}

djson source_json_for_path(const char* file) { return source_json_for_impl(file); }

svalue_t* resolve_frame_local(const FrameRegs& f, std::string_view name) {
  if (!f.fp_ || name.empty()) {
    return nullptr;
  }
  int na = -1;
  int nl = -1;
  frame_slot_counts(f, na, nl);
  if (na < 0) {
    return nullptr;
  }
  const control_stack_t* eff = enclosing_func_entry(f);
  const lpc_local_names_t* slot_names = nullptr;
  if (eff && frame_kind(eff->framekind) == FRAME_FUNCTION && f.prog) {
    int const findex = static_cast<int>(eff->fr.table_index);
    if (findex >= 0 && findex < f.prog->num_functions_defined) {
      lpc_local_names_t** table = lpc_debugger_local_names(f.prog);
      slot_names = table ? table[findex] : nullptr;
    }
  }
  for (int pass = 0; pass < 2; pass++) {
    bool const args = pass == 0;
    int const n = slot_count(f, args, na, nl);
    for (int i = 0; i < n; i++) {
      int const slot = args ? i : na + i;
      if (!is_plain_lpc_value(f.fp_[slot].type)) {
        continue;
      }
      const char* real = slot_names ? slot_names->at(slot) : nullptr;
      if (real) {
        if (name == real) {
          return f.fp_ + slot;
        }
      } else {
        char fallback[24];
        int const flen = snprintf(fallback, sizeof(fallback), "%s%d", args ? "arg" : "local", i);
        if (flen > 0 && static_cast<size_t>(flen) < sizeof(fallback) &&
            name == std::string_view(fallback, static_cast<size_t>(flen))) {
          return f.fp_ + slot;
        }
      }
    }
  }
  return nullptr;
}

svalue_t* resolve_global_var_ptr(object_t* ob, std::string_view name, std::string* err,
                                 program_t* scope_prog, int var_offset) {
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog || !ob->variables) {
    if (err) *err = "object is gone";
    return nullptr;
  }
  const char* shared = nullptr;
  if (name.size() < 256) {
    char buf[256];
    if (!name.empty()) memcpy(buf, name.data(), name.size());
    buf[name.size()] = '\0';
    shared = findstring(buf);
  } else {
    std::string tmp(name);
    shared = findstring(tmp.c_str());
  }
  if (!shared) {
    if (err) *err = "no such variable: " + std::string(name);
    return nullptr;
  }
  int const total = ob->prog->num_variables_total;
  if (scope_prog && scope_prog != ob->prog && var_offset >= 0 &&
      var_offset + scope_prog->num_variables_total <= total &&
      program_inherits_at(ob->prog, scope_prog, var_offset)) {
    int vis = -1;
    int hid = -1;
    GlobalVisitedSet visited;
    scan_prog_globals(scope_prog, shared, var_offset, 0, true, vis, hid, visited);
    int const idx = (vis >= 0) ? vis : hid;
    if (idx >= 0 && idx < total) {
      return &ob->variables[idx];
    }
  }
  int vis = -1;
  int hid = -1;
  GlobalVisitedSet visited;
  scan_prog_globals(ob->prog, shared, 0, 0, true, vis, hid, visited);
  int const idx = (vis >= 0) ? vis : hid;
  if (idx >= 0 && idx < total) {
    return &ob->variables[idx];
  }
  if (err) *err = "no such variable: " + std::string(name);
  return nullptr;
}

svalue_t* resolve_global_var(object_t* ob, const std::string& name, std::string& err,
                             program_t* scope_prog, int var_offset) {
  return resolve_global_var_ptr(ob, name, &err, scope_prog, var_offset);
}

const char* type_name_svalue(const svalue_t* sv) {
  switch (sv->type) {
    case T_NUMBER:
      return "int";
    case T_REAL:
      return "float";
    case T_STRING:
      return "string";
    case T_ARRAY:
      return "array";
    case T_MAPPING:
      return "mapping";
    case T_OBJECT:
      return "object";
    case T_FUNCTION:
      return "function";
    case T_BUFFER:
      return "buffer";
    case T_CLASS:
      return "class";
    case T_PROMISE:
      return "promise";
    case T_REF:
      return "ref";
    default:
      return "mixed";
  }
}

std::string preview_svalue(const svalue_t* sv) {
  char buf[128];
  switch (sv->type) {
    case T_NUMBER:
      return std::to_string(sv->u.number);
    case T_REAL:
      snprintf(buf, sizeof(buf), "%.10g", sv->u.real);
      return buf;
    case T_STRING:
      return preview_string(sv);
    case T_OBJECT:
      if (!sv->u.ob || (sv->u.ob->flags & O_DESTRUCTED)) {
        return "<destructed object>";
      }
      snprintf(buf, sizeof(buf), "OBJ(/%s)", sv->u.ob->obname);
      return buf;
    case T_ARRAY:
      snprintf(buf, sizeof(buf), "({ %d elements })", sv->u.arr ? sv->u.arr->size : 0);
      return buf;
    case T_CLASS:
      snprintf(buf, sizeof(buf), "class (%d members)", sv->u.arr ? sv->u.arr->size : 0);
      return buf;
    case T_MAPPING:
      snprintf(buf, sizeof(buf), "([ %u entries ])", sv->u.map ? MAP_COUNT(sv->u.map) : 0u);
      return buf;
    case T_FUNCTION:
      return "(: function :)";
    case T_BUFFER:
      snprintf(buf, sizeof(buf), "<buffer %u bytes>", sv->u.buf ? sv->u.buf->size : 0u);
      return buf;
    case T_PROMISE:
      snprintf(buf, sizeof(buf), "<promise %s>",
               sv->u.prom ? promise_state_name(sv->u.prom->state) : "?");
      return buf;
    case T_REF:
      return "<reference>";
    default:
      snprintf(buf, sizeof(buf), "<type 0x%x>", sv->type);
      return buf;
  }
}

djson render_var_svalue(const std::string& name, svalue_t* sv, bool allow_handles) {
  int ref = 0;
  if (allow_handles) {
    switch (sv->type) {
      case T_ARRAY:
        if (sv->u.arr && sv->u.arr->size > 0) {
          ref = make_handle({VarHandle::kArray, 0, sv->u.arr});
        }
        break;
      case T_CLASS:
        if (sv->u.arr && sv->u.arr->size > 0) {
          ref = make_handle({VarHandle::kClass, 0, sv->u.arr});
        }
        break;
      case T_MAPPING:
        if (sv->u.map && MAP_COUNT(sv->u.map) > 0) {
          ref = make_handle({VarHandle::kMapping, 0, sv->u.map});
        }
        break;
      case T_BUFFER:
        if (sv->u.buf && sv->u.buf->size > 0) {
          ref = make_handle({VarHandle::kBuffer, 0, sv->u.buf});
        }
        break;
      case T_OBJECT:
        if (sv->u.ob && !(sv->u.ob->flags & O_DESTRUCTED) && sv->u.ob->prog &&
            sv->u.ob->prog->num_variables_total > 0) {
          ref = make_handle({VarHandle::kObject, 0, sv->u.ob});
        }
        break;
      default:
        break;
    }
  }
  djson var = {{"name", name},
               {"value", preview_svalue(sv)},
               {"type", type_name_svalue(sv)},
               {"variablesReference", ref}};
  if (sv->type == T_ARRAY && sv->u.arr) {
    var["indexedVariables"] = sv->u.arr->size;
  } else if (sv->type == T_MAPPING && sv->u.map) {
    var["namedVariables"] = MAP_COUNT(sv->u.map);
  }
  return var;
}

std::string strip_client_root_prefix(const std::string& path) {
  if (path.empty()) {
    return path;
  }
  std::string norm = path;
  for (char& ch : norm) {
    if (ch == '\\') {
      ch = '/';
    }
  }
  std::string stripped;
  if (!g_session.local_root.empty() &&
      try_strip_dir_prefix(norm, g_session.local_root, stripped)) {
    return stripped;
  }
  fs::path const mroot = mudlib_root_canonical();
  if (!mroot.empty()) {
    std::string mstr = mroot.u8string();
    for (char& ch : mstr) {
      if (ch == '\\') {
        ch = '/';
      }
    }
    if (try_strip_dir_prefix(norm, mstr, stripped)) {
      return stripped;
    }
  }
  return path;
}

int frame_count() {
  if (!current_prog || csp < &control_stack[0]) {
    return 0;
  }
  return static_cast<int>(csp - &control_stack[0]) + 1;
}

djson render_frame(int id, const FrameRegs& f) {
  std::string fname;
  int na, nl;
  frame_func(f, fname, na, nl);
  const char* file = nullptr;
  int line = 0;
  frame_line(f, &file, &line);

  djson frame = {{"id", id},
                 {"name", fname + " (/" + (f.ob ? f.ob->obname : "?") + ")"},
                 {"source", source_json_for_path(file)},
                 {"line", line},
                 {"column", 1}};
  short const kind = frame_kind(f.entry->framekind);
  if (f.prog && f.prog != &fake_prog && kind != FRAME_FAKE && f.pc_ != nullptr) {
    char* target_pc = f.pre_fetch ? f.pc_ : (f.pc_ > f.prog->program ? f.pc_ - 1 : f.pc_);
    std::string ip = instruction_reference(f.prog, target_pc);
    if (!ip.empty()) {
      frame["instructionPointerReference"] = std::move(ip);
    }
  }
  if (kind == FRAME_CATCH || kind == FRAME_FAKE) {
    frame["presentationHint"] = "subtle";
  }
  return frame;
}

djson build_stack_trace(int start, int levels) {
  int const total = frame_count();
  if (levels <= 0) {
    levels = total;
  }
  start = page_start(start);
  djson frames = djson::array();
  for (int i = start; i < total && static_cast<int>(frames.size()) < levels; i++) {
    FrameRegs f;
    if (!get_frame(i, f)) {
      continue;
    }
    frames.push_back(render_frame(i, f));
  }
  return djson{{"stackFrames", std::move(frames)}, {"totalFrames", total}};
}

djson build_threads() {
  auto& s = g_session;
  djson threads = djson::array({djson{{"id", 1}, {"name", "LPC"}}});
  std::map<uint64_t, int> seen;
  struct Ctx {
    Session* s;
    std::map<uint64_t, int>* seen;
    djson* threads;
  } ctx{&s, &seen, &threads};
  visit_parked_coroutines(
      [](lpc_coroutine_t* coro, void* p) {
        auto* c = static_cast<Ctx*>(p);
        auto it = c->s->coro_tids.find(coro->id);
        int const tid = it != c->s->coro_tids.end() ? it->second : c->s->next_tid++;
        (*c->seen)[coro->id] = tid;
        std::string fn = "?";
        if (coro->prog && coro->table_index >= 0 &&
            coro->table_index < coro->prog->num_functions_defined &&
            coro->prog->function_table[coro->table_index].funcname) {
          fn = coro->prog->function_table[coro->table_index].funcname;
        }
        std::string ob = coro->ob && !(coro->ob->flags & O_DESTRUCTED) ? coro->ob->obname : "?";
        c->threads->push_back({{"id", tid}, {"name", "async " + fn + "() (/" + ob + ")"}});
      },
      &ctx);
  s.coro_tids = std::move(seen);
  s.tid_coros.clear();
  for (const auto& [id, tid] : s.coro_tids) {
    s.tid_coros[tid] = id;
  }
  return djson{{"threads", std::move(threads)}};
}

djson build_coroutine_stack(int tid, int start, int levels) {
  if (tid < 2 || tid > INT_MAX - kCoroFrameBase) {
    return djson{{"stackFrames", djson::array()}, {"totalFrames", 0}};
  }
  djson frames = djson::array();
  FrameRegs f;
  bool const has_frame = get_frame(kCoroFrameBase + tid, f);
  int const total = has_frame ? 1 : 0;
  start = page_start(start);
  if (has_frame && start == 0) {
    frames.push_back(render_frame(kCoroFrameBase + tid, f));
  }
  return djson{{"stackFrames", std::move(frames)}, {"totalFrames", total}};
}

djson build_scopes(int frame_id) {
  FrameRegs f;
  djson scopes = djson::array();
  if (!get_frame(frame_id, f)) {
    return djson{{"scopes", std::move(scopes)}};
  }
  std::string fname;
  int na, nl;
  frame_func(f, fname, na, nl);
  if (na >= 0) {
    scopes.push_back({{"name", "Arguments"},
                      {"presentationHint", "arguments"},
                      {"variablesReference", make_handle({VarHandle::kScopeArgs, frame_id})},
                      {"namedVariables", slot_count(f, true, na, nl)},
                      {"expensive", false}});
    scopes.push_back({{"name", "Locals"},
                      {"presentationHint", "locals"},
                      {"variablesReference", make_handle({VarHandle::kScopeLocals, frame_id})},
                      {"namedVariables", slot_count(f, false, na, nl)},
                      {"expensive", false}});
  }
  if (f.ob && !(f.ob->flags & O_DESTRUCTED) && f.ob->prog) {
    scopes.push_back({{"name", "Object variables"},
                      {"variablesReference", make_handle({VarHandle::kScopeGlobals, frame_id})},
                      {"namedVariables", f.ob->prog->num_variables_total},
                      {"expensive", false}});
  }
  return djson{{"scopes", std::move(scopes)}};
}

djson build_variables(int ref, int start, int count) {
  auto& s = g_session;
  djson vars = djson::array();
  if (ref < kHandleBase) {
    return djson{{"variables", std::move(vars)}};
  }
  int const idx = ref - kHandleBase;
  if (idx >= static_cast<int>(s.handles.size())) {
    return djson{{"variables", std::move(vars)}};
  }
  if (count <= 0) {
    count = kDefaultPage;
  } else if (count > kMaxPage) {
    count = kMaxPage;
  }
  start = page_start(start);
  VarHandle const h = s.handles[idx];

  switch (h.kind) {
    case VarHandle::kScopeArgs:
    case VarHandle::kScopeLocals: {
      FrameRegs f;
      if (!get_frame(h.frame, f) || !f.fp_) {
        break;
      }
      std::string fname;
      int na, nl;
      frame_func(f, fname, na, nl);
      if (na < 0) {
        break;
      }
      bool const args = (h.kind == VarHandle::kScopeArgs);
      int const n = slot_count(f, args, na, nl);
      const char* prefix = args ? "arg" : "local";
      svalue_t* base = args ? f.fp_ : f.fp_ + na;
      int const end = page_end(n, start, count);
      for (int i = start; i < end; i++) {
        int const slot = args ? i : (na + i);
        const char* real = local_name_for(f, slot);
        std::string name = real ? real : (prefix + std::to_string(i));
        vars.push_back(render_var(name, &base[i]));
      }
      break;
    }
    case VarHandle::kScopeGlobals: {
      FrameRegs f;
      if (get_frame(h.frame, f)) {
        render_globals(f.ob, start, count, vars);
      }
      break;
    }
    case VarHandle::kObject:
      render_globals(static_cast<object_t*>(h.ptr), start, count, vars);
      break;
    case VarHandle::kArray:
    case VarHandle::kClass: {
      auto* arr = static_cast<array_t*>(h.ptr);
      int const end = page_end(arr->size, start, count);
      char nbuf[32];
      for (int i = start; i < end; i++) {
        snprintf(nbuf, sizeof(nbuf), (h.kind == VarHandle::kClass) ? "member [%d]" : "[%d]", i);
        vars.push_back(render_var(nbuf, &arr->item[i]));
      }
      break;
    }
    case VarHandle::kMapping: {
      auto* m = static_cast<mapping_t*>(h.ptr);
      long long seen = 0;
      long long const end = static_cast<long long>(start) + count;
      for (unsigned int b = 0; b <= m->table_size && seen < end; b++) {
        for (mapping_node_t* node = m->table[b]; node && seen < end; node = node->next) {
          if (seen >= start) {
            std::string key = preview(&node->values[0]);
            if (key.size() > 60) {
              key.resize(60);
              key += "…";
            }
            vars.push_back(render_var(key, &node->values[1]));
          }
          seen++;
        }
      }
      break;
    }
    case VarHandle::kBuffer: {
      auto* buf = static_cast<buffer_t*>(h.ptr);
      int const buf_total = static_cast<int>(std::min<size_t>(buf->size, static_cast<size_t>(INT_MAX)));
      int const end = page_end(buf_total, start, count);
      char nbuf[32];
      for (int i = start; i < end; i++) {
        snprintf(nbuf, sizeof(nbuf), "[%d]", i);
        vars.push_back(djson{{"name", nbuf},
                             {"value", std::to_string(buf->item[i])},
                             {"type", "int"},
                             {"variablesReference", 0}});
      }
      break;
    }
  }
  return djson{{"variables", std::move(vars)}};
}

djson set_variable_request(const djson& args, std::string& err, bool* invalidated) {
  if (invalidated) {
    *invalidated = false;
  }
  if (has_inflight_lvalue()) {
    err = "cannot modify variables while an lvalue assignment is in progress";
    return djson();
  }
  int const ref = json_arg_int(args, "variablesReference", 0);
  std::string const name = json_str(args, "name");
  std::string const value_text = json_str(args, "value");

  svalue_t* target = resolve_lvalue(ref, name, err);
  if (!target) {
    return djson();
  }
  if (!is_plain_lpc_value(target->type)) {
    err = (target->type == T_REF) ? "reference variables cannot be overwritten directly"
                                  : "internal VM slot cannot be overwritten";
    return djson();
  }

  svalue_t new_val{};
  if (!parse_literal(value_text, new_val, err)) {
    return djson();
  }

  bool const old_owned_storage = (target->type != T_NUMBER && target->type != T_REAL);
  bool const old_is_container =
      (target->type == T_ARRAY || target->type == T_CLASS || target->type == T_MAPPING ||
       target->type == T_BUFFER || target->type == T_OBJECT);
  if (old_owned_storage) {
    if (g_session.displaced.size() >= kMaxDisplaced) {
      free_svalue(&new_val, "dbg setVariable");
      err = "too many displaced values pending; resume execution first";
      return djson();
    }
    svalue_t keep;
    assign_svalue_no_free(&keep, target);
    g_session.displaced.push_back(keep);
  }

  assign_svalue(target, &new_val);
  free_svalue(&new_val, "dbg setVariable");

  djson result{{"value", preview(target)}, {"type", type_name(target)}, {"variablesReference", 0}};

  if (old_is_container) {
    g_session.handles.clear();
    g_session.handle_dedup.clear();
    if (invalidated) {
      *invalidated = true;
    }
  }

  return result;
}

djson build_loaded_sources() {
  std::unordered_set<program_t*> seen;
  djson sources = djson::array();
  for (object_t* ob = obj_list; ob; ob = ob->next_all) {
    program_t* p = ob->prog;
    if (!p || !seen.insert(p).second) {
      continue;
    }
    sources.push_back(source_json_for_path(p->filename));
  }
  return djson{{"sources", std::move(sources)}};
}

djson build_objects_list(const std::string& filter, int start, int count) {
  if (filter.size() > MAX_OBJECT_NAME_SIZE + 32) {
    return djson{{"objects", djson::array()}, {"total", 0}};
  }
  if (count <= 0) {
    count = kDefaultPage;
  } else if (count > kMaxPage) {
    count = kMaxPage;
  }
  start = page_start(start);
  long long const hi = static_cast<long long>(start) + count;
  djson objects = djson::array();
  long long matched = 0;
  for (object_t* ob = obj_list; ob; ob = ob->next_all) {
    if (!ob->obname) {
      continue;
    }
    if (!filter.empty() && std::string_view(ob->obname).find(filter) == std::string_view::npos) {
      continue;
    }
    if (matched >= start && matched < hi) {
      objects.push_back({{"name", std::string("/") + ob->obname},
                         {"program", ob->prog ? std::string("/") + ob->prog->filename : ""},
                         {"clone", (ob->flags & O_CLONE) != 0}});
    }
    matched++;
    if (filter.empty() && matched >= hi) {
      return djson{{"objects", std::move(objects)},
                   {"total", static_cast<int>(ObjectTable::instance().size())}};
    }
  }
  return djson{{"objects", std::move(objects)}, {"total", static_cast<int>(matched)}};
}

djson build_object_info(const std::string& name) {
  const char* n = name.c_str();
  while (*n == '/') {
    n++;
  }
  object_t* ob = ObjectTable::instance().find(n);
  if (!ob || (ob->flags & O_DESTRUCTED)) {
    return djson{{"found", false}};
  }
  djson info = {{"found", true},
                {"name", std::string("/") + ob->obname},
                {"program", ob->prog ? std::string("/") + ob->prog->filename : ""},
                {"clone", (ob->flags & O_CLONE) != 0}};
  if (ob->prog) {
    djson inherits = djson::array();
    for (int i = 0; i < ob->prog->num_inherited; i++) {
      inherits.push_back(std::string("/") + ob->prog->inherit[i].prog->filename);
    }
    info["inherits"] = std::move(inherits);
    info["functions"] = ob->prog->num_functions_defined;
    info["generation"] = ob->prog_generation;
    if (!(ob->flags & O_CLONE)) {
      size_t const family = ObjectTable::instance().children_count(ob->obname);
      info["clones"] = static_cast<int>(family > 0 ? family - 1 : 0);
    }
    djson globals = djson::array();
    if (ob->variables) {
      int const total = ob->prog->num_variables_total;
      for (int i = 0; i < total; i++) {
        char* vname = variable_name(ob->prog, i);
        svalue_t* sv = &ob->variables[i];
        globals.push_back({{"name", vname ? vname : ""},
                           {"value", preview(sv)},
                           {"type", type_name(sv)}});
      }
    }
    info["variables"] = std::move(globals);
  }
  return info;
}

djson build_file_list(const std::string& path, int start, int count) {
  constexpr int kMaxFileScan = 50000;
  std::string rel;
  djson entries = djson::array();
  if (!sanitize_mudlib_path(path, rel)) {
    return djson{{"error", "invalid path"},
                 {"files", std::move(entries)},
                 {"total", 0},
                 {"truncated", false}};
  }
  if (count <= 0) {
    count = kDefaultPage;
  } else if (count > kMaxPage) {
    count = kMaxPage;
  }
  start = page_start(start);
  long long const hi = static_cast<long long>(start) + count;

  fs::path const root = mudlib_root_canonical();
  std::error_code ec;
  fs::path const req = rel.empty() ? root : (root / fs::u8path(rel));
#ifdef _WIN32
  fs::path canon_dir;
  if (!win32_final_path(req, canon_dir) || !is_within_root(root, canon_dir) ||
      !fs::is_directory(canon_dir, ec) || ec) {
    return djson{{"error", "cannot open directory"},
                 {"files", std::move(entries)},
                 {"total", 0},
                 {"truncated", false}};
  }
#else
  fs::path const canon_dir = fs::canonical(req, ec);
  if (ec || !is_within_root(root, canon_dir) || !fs::is_directory(canon_dir, ec)) {
    return djson{{"error", "cannot open directory"},
                 {"files", std::move(entries)},
                 {"total", 0},
                 {"truncated", false}};
  }
#endif
  long long matched = 0;
  int scanned = 0;
  bool truncated = false;
  for (fs::directory_iterator it(canon_dir, ec); !ec && it != fs::directory_iterator();
       it.increment(ec)) {
    if (++scanned > kMaxFileScan) {
      truncated = true;
      break;
    }
    std::error_code sec;
    fs::file_status st = it->symlink_status(sec);
    if (sec) {
      continue;
    }
    fs::path resolved = it->path();
#ifdef _WIN32
    DWORD const attrs = GetFileAttributesW(resolved.wstring().c_str());
    bool const is_reparse =
        (attrs != INVALID_FILE_ATTRIBUTES) && ((attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0);
    if (fs::is_symlink(st) || is_reparse) {
      if (!win32_final_path(it->path(), resolved) || !is_within_root(root, resolved)) {
        continue;  // skip broken reparse points or links escaping the mudlib root
      }
      std::error_code cec;
      st = fs::status(resolved, cec);
      if (cec) {
        continue;
      }
    }
#else
    if (fs::is_symlink(st)) {
      std::error_code cec;
      resolved = fs::canonical(it->path(), cec);
      if (cec || !is_within_root(root, resolved)) {
        continue;  // skip broken symlinks or symlinks escaping the mudlib root
      }
      st = fs::status(resolved, cec);
      if (cec) {
        continue;
      }
    }
#endif
    bool const is_dir = fs::is_directory(st);
    int64_t size = 0;
    if (!is_dir && fs::is_regular_file(st)) {
      uintmax_t const fsz = fs::file_size(resolved, sec);
      if (!sec && fsz <= static_cast<uintmax_t>(INT64_MAX)) {
        size = static_cast<int64_t>(fsz);
      }
    }
    if (matched >= start && matched < hi) {
      entries.push_back({{"name", it->path().filename().u8string()},
                         {"directory", is_dir},
                         {"size", size}});
    }
    matched++;
  }
  return djson{{"files", std::move(entries)},
               {"total", static_cast<int>(matched)},
               {"truncated", truncated}};
}

bool read_mudlib_file(const std::string& path, std::string& out, std::string& err) {
  std::string rel;
  if (!sanitize_mudlib_path(path, rel)) {
    err = "invalid path";
    return false;
  }
  fs::path const root = mudlib_root_canonical();
#ifdef _WIN32
  fs::path const req = root / fs::u8path(rel);
  HANDLE const h = CreateFileW(req.wstring().c_str(), GENERIC_READ,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
  if (h == INVALID_HANDLE_VALUE) {
    err = "cannot open file";
    return false;
  }
  DEFER { CloseHandle(h); };
  fs::path final_p;
  if (GetFileType(h) != FILE_TYPE_DISK || !win32_final_path_from_handle(h, final_p) ||
      !is_within_root(root, final_p)) {
    err = "cannot open file";
    return false;
  }
  LARGE_INTEGER fsz{};
  if (!GetFileSizeEx(h, &fsz) || fsz.QuadPart < 0) {
    err = "cannot open file";
    return false;
  }
  if (static_cast<uintmax_t>(fsz.QuadPart) > kMaxSourceBytes) {
    err = "file too large";
    return false;
  }
  out.clear();
  out.reserve(static_cast<size_t>(fsz.QuadPart));
  char buf[65536];
  for (;;) {
    DWORD got = 0;
    if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
      out.clear();
      err = "cannot open file";
      return false;
    }
    if (got == 0) {
      break;
    }
    if (out.size() + static_cast<size_t>(got) > kMaxSourceBytes) {
      out.clear();
      err = "file too large";
      return false;
    }
    out.append(buf, static_cast<size_t>(got));
  }
  return true;
#else
  std::error_code ec;
  fs::path const canon = fs::canonical(root / fs::u8path(rel), ec);
  if (ec || !is_within_root(root, canon)) {
    err = "cannot open file";
    return false;
  }
  int const fd = open(canon.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  if (fd < 0) {
    err = "cannot open file";
    return false;
  }
  struct stat st{};
  if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    close(fd);
    err = "cannot open file";
    return false;
  }
  if (st.st_size < 0 || static_cast<uintmax_t>(st.st_size) > kMaxSourceBytes) {
    close(fd);
    err = "file too large";
    return false;
  }
  FILE* fp = fdopen(fd, "rb");
  if (!fp) {
    close(fd);
    err = "cannot open file";
    return false;
  }
  DEFER { std::fclose(fp); };
  out.clear();
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[65536];
  for (;;) {
    errno = 0;
    size_t const n = std::fread(buf, 1, sizeof(buf), fp);
    if (n > 0) {
      if (out.size() + n > kMaxSourceBytes) {
        out.clear();
        err = "file too large";
        return false;
      }
      out.append(buf, n);
    }
    if (n < sizeof(buf)) {
      if (std::ferror(fp)) {
        if (errno == EINTR) {
          std::clearerr(fp);
          continue;
        }
        out.clear();
        err = "cannot open file";
        return false;
      }
      break;
    }
  }
  return true;
#endif
}

// ---------------------------------------------------------------------------
// Expression evaluation (pure C++ safe evaluator; eval.cc)
// ---------------------------------------------------------------------------

namespace {

size_t estimate_svalue_bytes(const svalue_t* sv, int depth = 0, size_t cap = kMaxEvalTempBytes) {
  if (!sv || cap == 0) return 0;
  size_t total = sizeof(svalue_t);
  switch (sv->type) {
    case T_STRING:
      total += sv->u.string ? static_cast<size_t>(SVALUE_STRLEN(sv)) + 1 : 0;
      break;
    case T_BUFFER:
      total += sv->u.buf ? sizeof(buffer_t) + sv->u.buf->size : 0;
      break;
    case T_ARRAY:
    case T_CLASS:
      if (sv->u.arr) {
        total += sizeof(array_t) + static_cast<size_t>(sv->u.arr->size) * sizeof(svalue_t);
        if (depth < 3 && total < cap) {
          int const n = sv->u.arr->size;
          for (int i = 0; i < n && total < cap; i++) {
            total += estimate_svalue_bytes(&sv->u.arr->item[i], depth + 1, cap - total);
          }
        }
      }
      break;
    case T_MAPPING:
      if (sv->u.map) {
        mapping_t* m = sv->u.map;
        unsigned int const count = MAP_COUNT(m);
        total += sizeof(mapping_t) +
                 (static_cast<size_t>(m->table_size) + 1) * sizeof(mapping_node_t*) +
                 static_cast<size_t>(count) * sizeof(mapping_node_t);
        if (count > 0 && depth < 3 && total < cap) {
          unsigned int seen = 0;
          for (unsigned int b = 0; b <= m->table_size && total < cap && seen < count; b++) {
            for (mapping_node_t* node = m->table[b]; node && total < cap; node = node->next) {
              seen++;
              total += estimate_svalue_bytes(&node->values[0], depth + 1, cap - total);
              if (total < cap) {
                total += estimate_svalue_bytes(&node->values[1], depth + 1, cap - total);
              }
            }
          }
        }
      }
      break;
    case T_OBJECT:
      if (sv->u.ob && !(sv->u.ob->flags & O_DESTRUCTED) && sv->u.ob->prog) {
        total += sizeof(object_t) +
                 static_cast<size_t>(sv->u.ob->prog->num_variables_total) * sizeof(svalue_t);
      }
      break;
    default:
      break;
  }
  return std::min(total, cap);
}

}  // namespace

djson evaluate_request(const djson& args, std::string& err, bool allow_frame) {
  std::string const expr = json_str(args, "expression");
  FrameRegs f;
  const FrameRegs* frame_ptr = nullptr;
  if (allow_frame) {
    if (args.contains("frameId") && !args["frameId"].is_null()) {
      int const frame_id = json_arg_int(args, "frameId", -1);
      if (!get_frame_regs(frame_id, f)) {
        err = "no such frame";
        return djson();
      }
      frame_ptr = &f;
    } else if (frame_count() > 0 && get_frame_regs(0, f)) {
      frame_ptr = &f;
    }
  }

  EvalValue result_val;
  if (!eval_expr_text(expr, frame_ptr, result_val, err)) {
    return djson();
  }

  svalue_t& sv = result_val.mut_sv();
  void* const compound_ptr = compound_handle_ptr(&sv);
  bool const can_try_pin = (g_session.is_stopped() && allow_frame && compound_ptr != nullptr);
  bool const already_pinned = can_try_pin && (g_session.eval_temp_ptrs.count(compound_ptr) > 0);
  size_t const est_bytes =
      (can_try_pin && !already_pinned && g_session.eval_temps.size() < kMaxEvalTemps)
          ? estimate_svalue_bytes(&sv, 0, kMaxEvalTempBytes + 1)
          : 0;
  bool const can_pin =
      can_try_pin &&
      (already_pinned ||
       (g_session.eval_temps.size() < kMaxEvalTemps && est_bytes <= kMaxEvalTempBytes &&
        g_session.eval_temp_bytes <= kMaxEvalTempBytes - est_bytes));
  djson var = render_var_svalue(expr, &sv, can_pin);
  int const vref = json_arg_int(var, "variablesReference", 0);
  if (vref > 0 && compound_ptr != nullptr &&
      g_session.eval_temp_ptrs.insert(compound_ptr).second) {
    g_session.eval_temps.push_back(result_val.release());
    g_session.eval_temp_bytes += est_bytes;
  }

  djson body = {{"result", std::move(var["value"])},
                {"type", std::move(var["type"])},
                {"variablesReference", vref}};
  if (var.contains("indexedVariables")) {
    body["indexedVariables"] = var["indexedVariables"];
  }
  if (var.contains("namedVariables")) {
    body["namedVariables"] = var["namedVariables"];
  }
  return body;
}

// ---------------------------------------------------------------------------
// Disassembly (DESIGN.md 18.6)
// ---------------------------------------------------------------------------

namespace {

uint64_t program_base(program_t* prog) {
  auto& s = g_session;
  auto it = s.prog_ids.find(prog);
  uint32_t id;
  if (it != s.prog_ids.end()) {
    id = it->second;
  } else {
    id = s.next_prog_id++;
    s.prog_ids[prog] = id;
    s.id_progs[id] = prog;
  }
  return static_cast<uint64_t>(id) << 32;
}

std::string hex_address(uint64_t a) {
  char buf[32];
  snprintf(buf, sizeof(buf), "0x%llx", static_cast<unsigned long long>(a));
  return buf;
}

}  // namespace

std::string instruction_reference(program_t* prog, const char* addr) {
  if (!prog || !addr || addr < prog->program || addr >= prog->program + prog->program_size) {
    return std::string();
  }
  return hex_address(program_base(prog) + kDisasmOffsetBias +
                     static_cast<uint64_t>(addr - prog->program));
}

void program_ids_forget(const program_t* prog) {
  auto& s = g_session;
  if (!s.disasm_cache.empty()) {
    s.disasm_cache.erase(prog);
  }
  if (!s.prog_ids.empty()) {
    auto it = s.prog_ids.find(prog);
    if (it != s.prog_ids.end()) {
      s.id_progs.erase(it->second);
      s.prog_ids.erase(it);
    }
  }
}

djson disassemble_request(const djson& args, std::string& err) {
  auto& s = g_session;
  std::string const ref = json_str(args, "memoryReference");
  if (ref.empty() || std::isspace(static_cast<unsigned char>(ref[0])) || ref[0] == '-' ||
      ref[0] == '+') {
    err = "bad memoryReference";
    return nullptr;
  }
  char* end = nullptr;
  errno = 0;
  unsigned long long const base = strtoull(ref.c_str(), &end, 16);
  if (errno != 0 || !end || end != ref.c_str() + ref.size()) {
    err = "bad memoryReference";
    return nullptr;
  }
  uint32_t const pid = static_cast<uint32_t>(base >> 32);
  int64_t const aoff = static_cast<int64_t>(base & 0xffffffffull) -
                       static_cast<int64_t>(kDisasmOffsetBias) +
                       static_cast<int64_t>(json_arg_int(args, "offset", 0));
  int const raw_ioff = json_arg_int(args, "instructionOffset", 0);
  int const ioff = std::max(-0x20000000, std::min(raw_ioff, 0x20000000));
  int const count = std::max(0, std::min(json_arg_int(args, "instructionCount", 0), 10000));
  auto it = s.id_progs.find(pid);
  if (it == s.id_progs.end()) {
    err = "unknown memoryReference (the program was freed or never shown)";
    return nullptr;
  }
  program_t* prog = it->second;
  uint64_t const pbase = static_cast<uint64_t>(pid) << 32;

  auto it_cache = s.disasm_cache.find(prog);
  if (it_cache == s.disasm_cache.end()) {
    if (s.disasm_cache.size() >= kDisasmCacheMaxProgs) {
      s.disasm_cache.clear();
    }
    it_cache = s.disasm_cache.emplace(prog, disassemble_program_rows_vec(prog)).first;
  }
  const std::vector<DisasmRow>& rows = it_cache->second;
  int64_t const nrows = static_cast<int64_t>(rows.size());
  int64_t at = 0;
  if (nrows > 0 && aoff > 0) {
    auto uit = std::upper_bound(
        rows.begin(), rows.end(), static_cast<size_t>(aoff),
        [](size_t val, const DisasmRow& row) { return val < row.addr; });
    if (uit != rows.begin()) {
      at = static_cast<int64_t>((uit - 1) - rows.begin());
    }
  }

  djson out = djson::array();
  const char* last_file = nullptr;
  int last_line = -1;
  for (int64_t k = 0; k < count; k++) {
    int64_t const i = at + ioff + k;
    if (i < 0) {
      uint64_t const pre = (-i < static_cast<int64_t>(kDisasmOffsetBias))
                               ? (kDisasmOffsetBias - static_cast<uint64_t>(-i))
                               : static_cast<uint64_t>(k);
      out.push_back({{"address", hex_address(pbase + pre)},
                     {"instruction", ""},
                     {"presentationHint", "invalid"}});
      continue;
    }
    if (i >= nrows) {
      uint64_t const post = kDisasmOffsetBias + static_cast<uint64_t>(prog->program_size) +
                            static_cast<uint64_t>(i - nrows);
      out.push_back({{"address", hex_address(pbase + post)},
                     {"instruction", ""},
                     {"presentationHint", "invalid"}});
      continue;
    }
    const DisasmRow& r = rows[static_cast<size_t>(i)];
    std::string text = r.mnemonic;
    if (!r.operands.empty()) {
      text += ' ';
      text += r.operands;
    }
    djson ins = {{"address", hex_address(pbase + kDisasmOffsetBias + r.addr)},
                 {"instructionBytes", r.bytes},
                 {"instruction", std::move(text)}};
    if (r.sym && *r.sym) {
      ins["symbol"] = r.sym;
    }
    if (r.file && r.line > 0) {
      if (r.file != last_file || r.line != last_line) {
        ins["location"] = source_json_for_path(r.file);
        ins["line"] = r.line;
        last_file = r.file;
        last_line = r.line;
      }
    }
    out.push_back(std::move(ins));
  }
  return djson{{"instructions", std::move(out)}};
}

}  // namespace dbg

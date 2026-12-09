// Read-only inspection: stack frames, scopes, variables, loaded sources,
// object/file browsing, expression evaluation, and disassembly.

#include "base/std.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>
#include <unordered_map>
#include <unordered_set>

#include "ghc/filesystem.hpp"

#include "vm/internal/apply.h"
#include "vm/internal/base/interpret.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/base/mapping.h"
#include "vm/internal/base/promise.h"
#include "vm/internal/base/value.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/hooks.h"
#include "vm/internal/master.h"
#include "vm/internal/otable.h"
#include "vm/internal/simul_efun.h"
#include "vm/internal/simulate.h"
#include "compiler/internal/compiler.h"
#include "compiler/internal/disassembler.h"
#include "compiler/internal/lexer.h"
#include "base/internal/scratchpad.h"
#include "packages/core/heartbeat.h"
#include "applies_table.autogen.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"

#ifdef DEBUG
extern int stack_in_use_as_temporary;  // interpret.cc (foreach temporaries)
#endif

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

fs::path mudlib_root_canonical() {
  std::error_code ec;
  fs::path cwd = fs::current_path(ec);
  if (ec) {
    return fs::path();
  }
  fs::path can = fs::canonical(cwd, ec);
  return ec ? cwd : can;
}

bool is_within_root(const fs::path& root, const fs::path& cand) {
  if (root.empty()) {
    return false;
  }
  auto rit = root.begin();
  auto cit = cand.begin();
  for (; rit != root.end(); ++rit, ++cit) {
    if (cit == cand.end() || *rit != *cit) {
      return false;
    }
  }
  return true;
}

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

djson source_json_for(const char* file) {
  std::string rel = (file && *file) ? file : "";
  while (!rel.empty() && rel.front() == '/') {
    rel.erase(0, 1);
  }
  size_t const slash = rel.rfind('/');
  std::string const base = slash == std::string::npos ? rel : rel.substr(slash + 1);
  auto& s = g_session;
  if (!s.local_root.empty()) {
    std::string out_path = s.local_root == "/" ? ("/" + rel) : (s.local_root + "/" + rel);
    return djson{{"name", base}, {"path", std::move(out_path)}};
  }
  std::string const mud_path = "/" + rel;
  auto it = s.source_refs.find(mud_path);
  if (it != s.source_refs.end()) {
    return djson{{"name", base}, {"path", mud_path}, {"sourceReference", it->second}};
  }
  if (s.source_refs.size() >= kMaxSourceRefs) {
    return djson{{"name", base}, {"path", mud_path}};
  }
  int const ref = s.next_source_ref++;
  s.source_refs.emplace(mud_path, ref);
  s.ref_sources[ref] = mud_path;
  return djson{{"name", base}, {"path", mud_path}, {"sourceReference", ref}};
}

// A frame to inspect: a live control-stack frame, or the single saved frame
// of a parked async function (a coroutine thread, DESIGN.md 18.4).
struct FrameRegs {
  control_stack_t* entry = nullptr;
  program_t* prog = nullptr;
  object_t* ob = nullptr;
  char* pc_ = nullptr;
  svalue_t* fp_ = nullptr;
  bool top = false;
  bool pre_fetch = false;
  int var_offset = 0;
  int nslots = INT_MAX;
  control_stack_t synth{};
  FrameRegs() = default;
  FrameRegs(const FrameRegs&) = delete;
  FrameRegs& operator=(const FrameRegs&) = delete;
};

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

bool is_plain_lpc_value(uint32_t t) {
  return t != 0 && (t & T_ANY) == t && t != T_REF;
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

void frame_func(const FrameRegs& f, std::string& name, int& num_arg, int& num_local);

bool get_frame(int idx, FrameRegs& out) {
  if (idx >= kCoroFrameBase) {
    lpc_coroutine_t* coro = coroutine_for_tid(idx - kCoroFrameBase);
    if (!coro || !coro->prog) {
      return false;
    }
    out.synth.framekind = FRAME_FUNCTION;
    out.synth.fr.table_index = coro->table_index;
    out.entry = &out.synth;
    out.prog = coro->prog;
    out.ob = coro->ob;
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
      std::string ignored;
      int na = -1;
      int nl = -1;
      frame_func(out, ignored, na, nl);
      if (is_uninitialized_top_frame(p) || (na >= 0 && nl >= 0 && out.nslots < na + nl)) {
        out.nslots = 0;
      }
    }
  }
  return true;
}

void frame_func(const FrameRegs& f, std::string& name, int& num_arg, int& num_local) {
  num_arg = -1;
  num_local = -1;
  switch (frame_kind(f.entry->framekind)) {
    case FRAME_FUNCTION: {
      int const findex = static_cast<int>(f.entry->fr.table_index);
      if (!f.prog || findex < 0 || findex >= f.prog->num_functions_defined) {
        name = "<unknown>";
        return;
      }
      function_t* fn = &f.prog->function_table[findex];
      name = fn->funcname ? fn->funcname : "<unknown>";
      num_arg = fn->num_arg;
      num_local = fn->num_local;
      break;
    }
    case FRAME_FUNP:
      name = "<function>";
      num_arg = f.entry->fr.funp->f.functional.num_arg;
      num_local = f.entry->fr.funp->f.functional.num_local;
      break;
    case FRAME_CATCH: {
      name = "catch";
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
    case FRAME_FAKE:
      name = "<fake>";
      break;
    default:
      name = "<unknown frame>";
      break;
  }
}

void frame_line(const FrameRegs& f, const char** file, int* line) {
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

std::string preview_string(const svalue_t* sv) {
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

const char* type_name(const svalue_t* sv) {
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

std::string preview(const svalue_t* sv) {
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
      snprintf(buf, sizeof(buf), "({ %d elements })", sv->u.arr->size);
      return buf;
    case T_CLASS:
      snprintf(buf, sizeof(buf), "class (%d members)", sv->u.arr->size);
      return buf;
    case T_MAPPING:
      snprintf(buf, sizeof(buf), "([ %u entries ])", MAP_COUNT(sv->u.map));
      return buf;
    case T_FUNCTION:
      return "(: function :)";
    case T_BUFFER:
      snprintf(buf, sizeof(buf), "<buffer %u bytes>", sv->u.buf->size);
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
  int ref = 0;
  switch (sv->type) {
    case T_ARRAY:
      if (sv->u.arr->size > 0) {
        ref = make_handle({VarHandle::kArray, 0, sv->u.arr});
      }
      break;
    case T_CLASS:
      if (sv->u.arr->size > 0) {
        ref = make_handle({VarHandle::kClass, 0, sv->u.arr});
      }
      break;
    case T_MAPPING:
      if (MAP_COUNT(sv->u.map) > 0) {
        ref = make_handle({VarHandle::kMapping, 0, sv->u.map});
      }
      break;
    case T_BUFFER:
      if (sv->u.buf->size > 0) {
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
  djson var = {{"name", name},
               {"value", preview(sv)},
               {"type", type_name(sv)},
               {"variablesReference", ref}};
  if (sv->type == T_ARRAY) {
    var["indexedVariables"] = sv->u.arr->size;
  } else if (sv->type == T_MAPPING) {
    var["namedVariables"] = MAP_COUNT(sv->u.map);
  }
  return var;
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
  const program_t* prog;
  int access;
  bool operator==(const GlobalScanKey& o) const { return prog == o.prog && access == o.access; }
};

struct GlobalScanKeyHash {
  size_t operator()(const GlobalScanKey& k) const {
    return std::hash<const program_t*>{}(k.prog) ^ (static_cast<size_t>(k.access) * 2654435761u);
  }
};

void scan_prog_globals(program_t* p, const char* shared_name, int offset, int inh_type, bool direct,
                       int& visible_idx, int& hidden_idx,
                       std::unordered_set<GlobalScanKey, GlobalScanKeyHash>& visited) {
  if (!p || p->num_variables_total == 0 || visible_idx >= 0) {
    return;
  }
  if (!direct && !visited.insert({p, inh_type & DECL_ACCESS}).second) {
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
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog || !ob->variables) {
    err = "object is gone";
    return nullptr;
  }
  const char* shared = findstring(name.c_str());
  if (!shared) {
    err = "no such variable: " + name;
    return nullptr;
  }
  int const total = ob->prog->num_variables_total;
  if (scope_prog && scope_prog != ob->prog && var_offset >= 0 &&
      var_offset + scope_prog->num_variables_total <= total) {
    int vis = -1;
    int hid = -1;
    std::unordered_set<GlobalScanKey, GlobalScanKeyHash> visited;
    scan_prog_globals(scope_prog, shared, var_offset, 0, true, vis, hid, visited);
    int const idx = (vis >= 0) ? vis : hid;
    if (idx >= 0 && idx < total) {
      return &ob->variables[idx];
    }
  }
  int vis = -1;
  int hid = -1;
  std::unordered_set<GlobalScanKey, GlobalScanKeyHash> visited;
  scan_prog_globals(ob->prog, shared, 0, 0, true, vis, hid, visited);
  int const idx = (vis >= 0) ? vis : hid;
  if (idx >= 0 && idx < total) {
    return &ob->variables[idx];
  }
  err = "no such variable: " + name;
  return nullptr;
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
  if (b == std::string::npos) {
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
      "supported here (for arrays, mappings, objects or functions, assign through the debug "
      "console)";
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
    if (!comp.empty() && comp != ".") {
      if (!cleaned.empty()) {
        cleaned += '/';
      }
      cleaned += comp;
    }
    i = j;
  }
  rel = cleaned;
  return true;
}

}  // namespace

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
                 {"source", source_json_for(file)},
                 {"line", line},
                 {"column", 1}};
  short const kind = frame_kind(f.entry->framekind);
  if (f.prog && f.prog != &fake_prog && kind != FRAME_FAKE && f.pc_ != nullptr) {
    char* target_pc = f.pre_fetch ? f.pc_ : (f.pc_ > f.prog->program ? f.pc_ - 1 : f.pc_);
    std::string const ip = instruction_reference(f.prog, target_pc);
    if (!ip.empty()) {
      frame["instructionPointerReference"] = ip;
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
  s.coro_tids = seen;
  s.tid_coros.clear();
  for (const auto& [id, tid] : seen) {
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
  if (has_frame && start == 0 && (levels <= 0 || levels >= 1)) {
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
      int seen = 0;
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
      int const end = page_end(static_cast<int>(buf->size), start, count);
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
    release_stop_pinned();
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
    sources.push_back(source_json_for(p->filename));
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
  int matched = 0;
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
  return djson{{"objects", std::move(objects)}, {"total", matched}};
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

djson build_file_list(const std::string& path) {
  std::string rel;
  djson entries = djson::array();
  if (!sanitize_mudlib_path(path, rel)) {
    return djson{{"error", "invalid path"}, {"files", std::move(entries)}};
  }
  fs::path const root = mudlib_root_canonical();
  std::error_code ec;
  fs::path const req = rel.empty() ? root : (root / fs::u8path(rel));
  fs::path const canon_dir = fs::canonical(req, ec);
  if (ec || !is_within_root(root, canon_dir) || !fs::is_directory(canon_dir, ec)) {
    return djson{{"error", "cannot open directory"}, {"files", std::move(entries)}};
  }
  for (fs::directory_iterator it(canon_dir, ec); !ec && it != fs::directory_iterator();
       it.increment(ec)) {
    std::error_code cec;
    fs::path const target = fs::canonical(it->path(), cec);
    if (cec || !is_within_root(root, target)) {
      continue;  // skip broken symlinks or symlinks escaping the mudlib root
    }
    std::error_code sec;
    bool const is_dir = fs::is_directory(target, sec);
    int64_t size = 0;
    if (!is_dir && fs::is_regular_file(target, sec)) {
      uintmax_t const fsz = fs::file_size(target, sec);
      if (!sec && fsz <= static_cast<uintmax_t>(INT64_MAX)) {
        size = static_cast<int64_t>(fsz);
      }
    }
    entries.push_back({{"name", it->path().filename().u8string()},
                       {"directory", is_dir},
                       {"size", size}});
  }
  return djson{{"files", std::move(entries)}};
}

bool read_mudlib_file(const std::string& path, std::string& out, std::string& err) {
  std::string rel;
  if (!sanitize_mudlib_path(path, rel)) {
    err = "invalid path";
    return false;
  }
  fs::path const root = mudlib_root_canonical();
  std::error_code ec;
  fs::path const canon = fs::canonical(root / fs::u8path(rel), ec);
  if (ec || !is_within_root(root, canon) || !fs::is_regular_file(canon, ec)) {
    err = "cannot open file";
    return false;
  }
  uintmax_t const sz = fs::file_size(canon, ec);
  if (ec) {
    err = "cannot open file";
    return false;
  }
  if (sz > kMaxSourceBytes) {
    err = "file too large";
    return false;
  }
  fs::ifstream f(canon, std::ios::binary);
  if (!f) {
    err = "cannot open file";
    return false;
  }
  out.clear();
  out.reserve(static_cast<size_t>(sz));
  char buf[65536];
  while (f.read(buf, sizeof(buf)) || f.gcount() > 0) {
    size_t const got = static_cast<size_t>(f.gcount());
    if (out.size() + got > kMaxSourceBytes) {
      out.clear();
      err = "file too large";
      return false;
    }
    out.append(buf, got);
    if (!f) {
      break;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Expression evaluation (DESIGN.md section 18.5)
// ---------------------------------------------------------------------------

namespace {

constexpr size_t kEvalCacheMax = 128;
constexpr size_t kEvalCacheExprCap = kMaxEvalExprBytes;

std::string trim_ascii(const std::string& s) {
  size_t const b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) {
    return "";
  }
  size_t const e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string parse_ident_at(const std::string& s, size_t& pos) {
  if (pos >= s.size() || !(isalpha(static_cast<unsigned char>(s[pos])) || s[pos] == '_')) {
    return "";
  }
  size_t const start = pos++;
  while (pos < s.size() && (isalnum(static_cast<unsigned char>(s[pos])) || s[pos] == '_')) {
    pos++;
  }
  return s.substr(start, pos - start);
}

bool parse_quoted_string_at(const std::string& s, size_t& pos, std::string& out) {
  if (pos >= s.size() || s[pos] != '"') {
    return false;
  }
  pos++;
  out.clear();
  while (pos < s.size()) {
    char const c = s[pos++];
    if (c == '"') {
      return true;
    }
    if (c == '\\' && pos < s.size()) {
      char const n = s[pos++];
      switch (n) {
        case 'n':
          out += '\n';
          break;
        case 't':
          out += '\t';
          break;
        case 'r':
          out += '\r';
          break;
        case '"':
          out += '"';
          break;
        case '\\':
          out += '\\';
          break;
        default:
          out += c;
          out += n;
          break;
      }
      continue;
    }
    out += c;
  }
  return false;
}

bool svalue_same_slot(const svalue_t* a, const svalue_t* b) {
  if (a->type != b->type || a->subtype != b->subtype) {
    return false;
  }
  switch (a->type) {
    case T_NUMBER:
      return a->u.number == b->u.number;
    case T_REAL:
      return memcmp(&a->u.real, &b->u.real, sizeof(a->u.real)) == 0;
    case T_STRING:
      return a->u.string == b->u.string;
    case T_OBJECT:
      return a->u.ob == b->u.ob;
    case T_ARRAY:
    case T_CLASS:
      return a->u.arr == b->u.arr;
    case T_MAPPING:
      return a->u.map == b->u.map;
    case T_BUFFER:
      return a->u.buf == b->u.buf;
    case T_FUNCTION:
      return a->u.fp == b->u.fp;
    case T_PROMISE:
      return a->u.prom == b->u.prom;
    case T_REF:
      return a->u.ref == b->u.ref;
    default:
      return false;
  }
}

void pin_handles_for_eval() {
  auto& s = g_session;
  for (auto& h : s.handles) {
    if (h.pinned) {
      continue;
    }
    h.pinned = true;
    svalue_t sv{};
    switch (h.kind) {
      case VarHandle::kArray:
      case VarHandle::kClass: {
        auto* arr = static_cast<array_t*>(h.ptr);
        if (arr && s.stop_pinned_ptrs.insert(arr).second) {
          arr->ref++;
          sv.type = (h.kind == VarHandle::kClass) ? T_CLASS : T_ARRAY;
          sv.u.arr = arr;
          s.stop_pinned.push_back(sv);
        }
        break;
      }
      case VarHandle::kMapping: {
        auto* m = static_cast<mapping_t*>(h.ptr);
        if (m && s.stop_pinned_ptrs.insert(m).second) {
          m->ref++;
          sv.type = T_MAPPING;
          sv.u.map = m;
          s.stop_pinned.push_back(sv);
        }
        break;
      }
      case VarHandle::kBuffer: {
        auto* buf = static_cast<buffer_t*>(h.ptr);
        if (buf && s.stop_pinned_ptrs.insert(buf).second) {
          buf->ref++;
          sv.type = T_BUFFER;
          sv.u.buf = buf;
          s.stop_pinned.push_back(sv);
        }
        break;
      }
      case VarHandle::kObject: {
        auto* ob = static_cast<object_t*>(h.ptr);
        if (ob && !(ob->flags & O_DESTRUCTED) && s.stop_pinned_ptrs.insert(ob).second) {
          sv.type = T_OBJECT;
          sv.u.ob = ob;
          add_ref(ob, "debugger eval pin");
          s.stop_pinned.push_back(sv);
        }
        break;
      }
      case VarHandle::kScopeGlobals: {
        FrameRegs f;
        if (get_frame(h.frame, f) && f.ob && !(f.ob->flags & O_DESTRUCTED) &&
            s.stop_pinned_ptrs.insert(f.ob).second) {
          sv.type = T_OBJECT;
          sv.u.ob = f.ob;
          add_ref(f.ob, "debugger eval pin");
          s.stop_pinned.push_back(sv);
        }
        break;
      }
      default:
        break;
    }
  }
}

template <typename Fn>
bool run_caught(Fn&& fn, std::string& err, bool* eval_timed_out = nullptr) {
  if (eval_timed_out) {
    *eval_timed_out = false;
  }
  if (csp >= control_stack_last - 3 || sp + 16 >= end_of_stack) {
    err = "call stack too deep to evaluate";
    return false;
  }
  error_context_t econ;
#ifdef DEBUG
  int const saved_temporaries = stack_in_use_as_temporary;
#endif
  int const saved_too_deep = too_deep_error;
  int const saved_max_eval = max_eval_error;
  int const saved_outoftime = outoftime;
  object_t* const saved_restrict = hook_get_restrict_destruct();
  vm::Value restrict_pin = saved_restrict ? vm::Value::addref(saved_restrict) : vm::Value();
  int const saved_num_objects = hook_get_num_objects_this_thread();
  int const saved_num_error = hook_get_num_error();
  int const saved_num_mudlib_error = hook_get_num_mudlib_error();
  DEFER {
    hook_set_restrict_destruct(
        (saved_restrict && !(saved_restrict->flags & O_DESTRUCTED)) ? saved_restrict : nullptr);
    hook_set_num_objects_this_thread(saved_num_objects);
    hook_set_num_error(saved_num_error);
    hook_set_num_mudlib_error(saved_num_mudlib_error);
  };
  too_deep_error = 0;
  max_eval_error = 0;
  vm::Value saved_catch = vm::Value::take(&catch_value);
  catch_value = const1;
  DEFER {
    free_svalue(&catch_value, "debugger eval restore");
    catch_value = saved_catch.release();
  };
  // Isolate FRAME_CATCH behind a FRAME_FAKE barrier so restore_context()'s
  // `refp->csp >= econ.save_csp` sweep only kills refs created inside fn(),
  // keeping the paused frame's own live ref_t and MAP_LOCKED intact.
  push_control_stack(FRAME_FAKE);
  csp->num_local_variables = csp > control_stack ? (csp - 1)->num_local_variables : 0;
  save_context(&econ);
  push_control_stack(FRAME_CATCH);
  csp->num_local_variables = csp > control_stack ? (csp - 1)->num_local_variables : 0;
  bool ok = true;
  try {
    fn();
    pop_control_stack();
  } catch (const char*) {
    restore_context(&econ);
#ifdef DEBUG
    stack_in_use_as_temporary = saved_temporaries;
#endif
    ok = false;
    if (catch_value.type == T_STRING) {
      err = catch_value.u.string;
      if (!err.empty() && err[0] == '*') {
        err.erase(0, 1);
      }
      while (!err.empty() && err.back() == '\n') {
        err.pop_back();
      }
    } else {
      err = "error";
    }
    free_svalue(&catch_value, "debugger eval");
    catch_value = const1;
  } catch (...) {
    restore_context(&econ);
#ifdef DEBUG
    stack_in_use_as_temporary = saved_temporaries;
#endif
    ok = false;
    err = "internal error";
    free_svalue(&catch_value, "debugger eval");
    catch_value = const1;
  }
  pop_context(&econ);
  pop_control_stack();  // pops the FRAME_FAKE barrier
  if (!ok) {
    if (eval_timed_out && (max_eval_error || outoftime || eval_limit_hard_deadline_expired())) {
      *eval_timed_out = true;
    }
    eval_note_caught_error();
    eval_budget_reset();
  }
  if (saved_too_deep) {
    too_deep_error = saved_too_deep;
  }
  if (saved_max_eval) {
    max_eval_error = saved_max_eval;
  }
  if (saved_outoftime) {
    outoftime = saved_outoftime;
  }
  return ok;
}

std::string_view object_key_view(const program_t* p) {
  std::string_view n = (p && p->filename) ? p->filename : "";
  if (n.size() > 4 && n.compare(n.size() - 4, 4, ".lpc") == 0) {
    n.remove_suffix(4);
  } else if (n.size() > 2 && n.compare(n.size() - 2, 2, ".c") == 0) {
    n.remove_suffix(2);
  }
  return n;
}

std::string object_key_for(const program_t* p) { return std::string(object_key_view(p)); }

bool prog_inherits(const program_t* p, const program_t* target,
                   std::unordered_map<const program_t*, bool>& memo) {
  if (!p || !target) {
    return false;
  }
  if (p == target) {
    return true;
  }
  if (auto it = memo.find(p); it != memo.end()) {
    return it->second;
  }
  memo[p] = false;
  for (int i = 0; i < p->num_inherited; i++) {
    if (prog_inherits(p->inherit[i].prog, target, memo)) {
      memo[p] = true;
      return true;
    }
  }
  return false;
}

void frame_slots(const FrameRegs& f, std::vector<std::string>& names,
                 std::vector<svalue_t*>& slots) {
  std::string fname;
  int na, nl;
  frame_func(f, fname, na, nl);
  if (na < 0 || !f.fp_) {
    return;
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
  std::unordered_set<std::string> seen;
  for (int pass = 0; pass < 2; pass++) {
    bool const args = pass == 0;
    int const n = slot_count(f, args, na, nl);
    for (int i = 0; i < n; i++) {
      int const slot = args ? i : na + i;
      if (!is_plain_lpc_value(f.fp_[slot].type)) {
        continue;  // raw T_REF / internal lvalue / error-handler slots cannot cross __dbg_eval
      }
      const char* real = slot_names ? slot_names->at(slot) : nullptr;
      std::string name = real ? real : ((args ? "arg" : "local") + std::to_string(i));
      if (!seen.insert(name).second) {
        name = "__dbg_slot" + std::to_string(slot);
      }
      names.push_back(std::move(name));
      slots.push_back(f.fp_ + slot);
    }
  }
}

bool resolve_hover_path(const FrameRegs& f, const std::string& raw_expr, const svalue_t*& out_sv,
                        svalue_t& temp_byte, std::string& err) {
  constexpr size_t kMaxHoverExprBytes = 4096;
  constexpr size_t kMaxHoverSteps = 64;
  if (raw_expr.size() > kMaxHoverExprBytes) {
    err = "hover expression too long";
    return false;
  }
  std::string const expr = trim_ascii(raw_expr);
  size_t pos = 0;
  std::string const base = parse_ident_at(expr, pos);
  if (base.empty()) {
    err = "hover shows plain variables and member paths";
    return false;
  }
  std::vector<std::string> names;
  std::vector<svalue_t*> slots;
  frame_slots(f, names, slots);
  const svalue_t* cur = nullptr;
  for (size_t i = 0; i < names.size() && !cur; i++) {
    if (names[i] == base) {
      cur = slots[i];
    }
  }
  if (!cur) {
    std::string ignored;
    cur = resolve_global(f.ob, base, ignored, f.prog, f.var_offset);
  }
  if (!cur) {
    err = "not a variable here";
    return false;
  }

  auto skip_spaces = [&] {
    while (pos < expr.size() && (expr[pos] == ' ' || expr[pos] == '\t')) {
      pos++;
    }
  };
  size_t steps = 0;
  while (pos < expr.size()) {
    if (++steps > kMaxHoverSteps) {
      err = "hover path too deep";
      return false;
    }
    if (expr[pos] == '[') {
      pos++;
      skip_spaces();
      if (pos < expr.size() && expr[pos] == '"') {
        std::string key;
        if (!parse_quoted_string_at(expr, pos, key)) {
          err = "hover shows plain variables and member paths";
          return false;
        }
        skip_spaces();
        if (pos >= expr.size() || expr[pos] != ']') {
          err = "hover shows plain variables and member paths";
          return false;
        }
        pos++;
        if (cur->type != T_MAPPING || !cur->u.map) {
          err = "string index requires a mapping";
          return false;
        }
        svalue_t* v = find_string_in_mapping(cur->u.map, key.c_str());
        if (v == &const0u) {
          err = "no such mapping key";
          return false;
        }
        cur = v;
      } else {
        size_t const num_start = pos;
        if (pos < expr.size() && expr[pos] == '-') {
          pos++;
        }
        size_t const digits = pos;
        while (pos < expr.size() && isdigit(static_cast<unsigned char>(expr[pos]))) {
          pos++;
        }
        if (pos == digits) {
          err = "hover shows plain variables and member paths";
          return false;
        }
        errno = 0;
        char* endp = nullptr;
        long long const idx = strtoll(expr.substr(num_start, pos - num_start).c_str(), &endp, 10);
        if (errno != 0) {
          err = "index out of range";
          return false;
        }
        skip_spaces();
        if (pos >= expr.size() || expr[pos] != ']') {
          err = "hover shows plain variables and member paths";
          return false;
        }
        pos++;
        if ((cur->type == T_ARRAY || cur->type == T_CLASS) && cur->u.arr) {
          if (idx < 0 || idx >= cur->u.arr->size) {
            err = "index out of range";
            return false;
          }
          cur = &cur->u.arr->item[idx];
        } else if (cur->type == T_BUFFER && cur->u.buf) {
          if (idx < 0 || idx >= static_cast<long long>(cur->u.buf->size)) {
            err = "index out of range";
            return false;
          }
          temp_byte = const0;
          temp_byte.type = T_NUMBER;
          temp_byte.subtype = 0;
          temp_byte.u.number = cur->u.buf->item[idx];
          cur = &temp_byte;
        } else if (cur->type == T_MAPPING && cur->u.map) {
          svalue_t key{};
          key.type = T_NUMBER;
          key.u.number = static_cast<LPC_INT>(idx);
          svalue_t* v = find_in_mapping(cur->u.map, key);
          if (v == &const0u) {
            err = "no such mapping key";
            return false;
          }
          cur = v;
        } else {
          err = "cannot index value";
          return false;
        }
      }
    } else if (expr[pos] == '.') {
      pos++;
      std::string const key = parse_ident_at(expr, pos);
      if (key.empty()) {
        err = "hover shows plain variables and member paths";
        return false;
      }
      if (cur->type != T_MAPPING || !cur->u.map) {
        err = "member lookup requires a mapping";
        return false;
      }
      svalue_t* v = find_string_in_mapping(cur->u.map, key.c_str());
      if (v == &const0u) {
        err = "no such mapping key";
        return false;
      }
      cur = v;
    } else if (pos + 1 < expr.size() && expr[pos] == '-' && expr[pos + 1] == '>') {
      pos += 2;
      std::string const member = parse_ident_at(expr, pos);
      if (member.empty()) {
        err = "hover shows plain variables and member paths";
        return false;
      }
      if (cur->type != T_OBJECT || !cur->u.ob || (cur->u.ob->flags & O_DESTRUCTED)) {
        err = "-> lookup requires a live object";
        return false;
      }
      std::string ignored;
      svalue_t* v = resolve_global(cur->u.ob, member, ignored);
      if (!v) {
        err = "no such object variable";
        return false;
      }
      cur = v;
    } else {
      err = "hover shows plain variables and member paths";
      return false;
    }
  }
  out_sv = cur;
  return true;
}

program_t* compile_eval_program(object_t* ob, program_t* expected_prog, const program_t* ctx_prog,
                                int ctx_idx, const std::vector<std::string>& names, int frame_id,
                                const FrameRegs* orig_frame, const std::string& expr,
                                int* runtime_index, bool* cached, std::string& err) {
  *cached = false;
  if (current_file != nullptr) {
    err = "cannot compile expression while LPC compilation is in progress";
    return nullptr;
  }
  if (trim_ascii(expr).empty()) {
    err = "empty expression";
    return nullptr;
  }
  if (expr.size() > kMaxEvalExprBytes) {
    err = "expression exceeds maximum length";
    return nullptr;
  }
  auto& s = g_session;
  std::string const base = object_key_for(expected_prog);
  bool base_safe = !base.empty();
  for (unsigned char ch : base) {
    if (ch == '"' || ch == '\\' || ch == '\r' || ch == '\n' || ch == '\0') {
      base_safe = false;
      break;
    }
  }
  object_t* holder = base_safe ? ObjectTable::instance().find(base) : nullptr;
  bool const inherit = holder && !(holder->flags & O_DESTRUCTED) && holder->prog == expected_prog;

  EvalCacheKey key{expected_prog, ctx_prog, ctx_idx, inherit, names, expr};
  bool const cacheable = expr.size() <= kEvalCacheExprCap;
  if (cacheable) {
    auto hit = s.eval_cache.find(key);
    if (hit != s.eval_cache.end()) {
      *runtime_index = hit->second.runtime_index;
      *cached = true;
      return hit->second.prog;
    }
  }

  std::string src;
  if (inherit) {
    src += "inherit \"/" + base + "\";\n";
  }
  src += "mixed *__dbg_eval(";
  for (size_t i = 0; i < names.size(); i++) {
    src += (i ? ", mixed " : "mixed ") + names[i];
  }
  src += ") {\n  return ({ (\n" + expr + "\n  )";
  for (const auto& n : names) {
    src += ", " + n;
  }
  src += " });\n}\n";

  if (cacheable && s.eval_cache.size() >= kEvalCacheMax) {
    eval_cache_clear();
  }
  bool const prev_quiet = compiler_diags_quiet;
  bool const prev_eval = g_compile.debugger_eval;
  compiler_diags_quiet = true;
  g_compile.debugger_eval = true;
  bool entered_compile = false;
  DEFER {
    if (entered_compile) {
      compiler_drop_arena_state();
      scratch_default_arena().reset();
    }
    compiler_diags_quiet = prev_quiet;
    g_compile.debugger_eval = prev_eval;
    if (inherit_file) {
      FREE(inherit_file);
      inherit_file = nullptr;
    }
    inherit_file_source.clear();
  };
  program_t* prog = nullptr;
  std::string thrown;
  bool const ran = run_caught(
      [&] {
        entered_compile = true;
        prog = compile_file(src, "__debugger_eval");
      },
      thrown);
  if (!prog) {
    if (entered_compile) {
      for (const auto& d : compiler_diags) {
        if (!d.is_warning) {
          err = std::string(d.message.data(), d.message.size());
          break;
        }
      }
    }
    if (err.empty()) {
      err = ran ? "the expression does not compile" : thrown;
    }
    return nullptr;
  }

  int found_idx = -1;
  int dbg_eval_count = 0;
  int const expected_vars = inherit ? expected_prog->num_variables_total : 0;
  bool const inherit_ok =
      inherit ? (prog->num_inherited == 1 && prog->inherit[0].prog == expected_prog)
              : (prog->num_inherited == 0);
  bool valid_eval_prog =
      (inherit_ok && prog->num_variables_defined == 0 && prog->num_variables_total == expected_vars);
  if (valid_eval_prog) {
    for (int i = 0; i < prog->num_functions_defined; i++) {
      const char* fname = prog->function_table[i].funcname;
      if (fname && strcmp(fname, "__dbg_eval") == 0) {
        found_idx = prog->last_inherited + i;
        dbg_eval_count++;
      } else if (!fname || strcmp(fname, APPLY___INIT) != 0) {
        valid_eval_prog = false;
        break;
      }
    }
    if (valid_eval_prog) {
      valid_eval_prog = (dbg_eval_count == 1 && found_idx >= 0);
    }
  }
  if (!valid_eval_prog) {
    free_prog(&prog);
    err = "expression is not valid in debugger evaluation";
    return nullptr;
  }

  if ((ob->flags & O_DESTRUCTED) || ob->prog != expected_prog) {
    free_prog(&prog);
    err = "the target object is gone";
    return nullptr;
  }
  if (orig_frame) {
    FrameRegs fcheck;
    if (!get_frame(frame_id, fcheck) || fcheck.fp_ != orig_frame->fp_ ||
        fcheck.prog != orig_frame->prog || fcheck.nslots < orig_frame->nslots) {
      free_prog(&prog);
      err = "frame is gone";
      return nullptr;
    }
  }

  if (cacheable) {
    s.eval_cache[std::move(key)] = {prog, found_idx};
    *cached = true;
  }
  *runtime_index = found_idx;
  return prog;
}

bool eval_compiled_in_object(object_t* ob, const program_t* ctx_prog, int ctx_idx,
                             const std::vector<std::string>& names,
                             const std::vector<svalue_t*>& slots, int frame_id,
                             const FrameRegs* orig_frame, const std::string& expr, svalue_t* out,
                             std::string& err, bool* wrote_back, bool* timed_out = nullptr) {
  if (wrote_back) {
    *wrote_back = false;
  }
  if (timed_out) {
    *timed_out = false;
  }
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog) {
    err = "the target object is gone";
    return false;
  }
  if (sp + static_cast<ptrdiff_t>(slots.size()) + 16 >= end_of_stack) {
    err = "evaluation stack full";
    return false;
  }
  if (csp >= control_stack_last - 3) {
    err = "call stack too deep to evaluate";
    return false;
  }
  if (has_inflight_lvalue()) {
    err = "cannot evaluate while an lvalue assignment is in progress";
    return false;
  }

  vm::Value ob_pin = vm::Value::addref(ob);
  program_t* const expected_prog = ob->prog;
  program_t* ctx_pin = const_cast<program_t*>(ctx_prog);
  if (ctx_pin) {
    reference_prog(ctx_pin, "debugger eval ctx");
    g_session.active_eval_progs.push_back(ctx_pin);
  }
  DEFER {
    if (ctx_pin) {
      auto it = std::find(g_session.active_eval_progs.rbegin(), g_session.active_eval_progs.rend(),
                          ctx_pin);
      if (it != g_session.active_eval_progs.rend()) {
        g_session.active_eval_progs.erase(std::next(it).base());
      }
      free_prog(&ctx_pin);
    }
  };

  bool const prev_in_eval = g_session.in_eval;
  g_session.in_eval = true;
  DEFER { g_session.in_eval = prev_in_eval; };

  save_command_giver(command_giver);
  DEFER { restore_command_giver(); };

  object_t* const saved_hb = g_current_heartbeat_obj;
  vm::Value hb_pin = saved_hb ? vm::Value::addref(saved_hb) : vm::Value();
  g_current_heartbeat_obj = nullptr;
  DEFER {
    g_current_heartbeat_obj =
        (saved_hb && !(saved_hb->flags & O_DESTRUCTED)) ? saved_hb : nullptr;
  };

  DebugEvalVmState vm_state{};
  debug_eval_save_vm_state(&vm_state);
  g_session.saved_vm_values.push_back(vm_state.parked_owner);
  vm_state.parked_owner = const0;
  DEFER {
    if (!g_session.saved_vm_values.empty()) {
      vm_state.parked_owner = g_session.saved_vm_values.back();
      g_session.saved_vm_values.pop_back();
    }
    debug_eval_restore_vm_state(&vm_state);
  };

  EvalLimitSnapshot saved_eval = eval_limit_save();
  bool const non_stopping_hook = !g_session.stopped && g_session.in_hook;
  int64_t const eval_start_ns = non_stopping_hook ? steady_now_ns() : 0;
  bool const outer_metered =
      non_stopping_hook && saved_eval.hook_state.exempt == 0 && saved_eval.hook_state.credit <= 0;
  if (non_stopping_hook) {
    bool const hit_expired =
        g_session.bp_hit_deadline_ns > 0 && eval_start_ns >= g_session.bp_hit_deadline_ns;
    if ((outer_metered && saved_eval.outoftime) || hit_expired) {
      if (hit_expired) {
        g_lpc_debug_poll_countdown = 1;
      }
      eval_limit_restore(saved_eval);
      err = "breakpoint evaluation budget exhausted";
      return false;
    }
  }
  uint64_t eval_budget = max_eval_cost > 0 ? max_eval_cost : 1000000;
  if (non_stopping_hook) {
    if (eval_budget > kMaxNonStoppingBpEvalUs) {
      eval_budget = kMaxNonStoppingBpEvalUs;
    }
    if (g_session.bp_hit_deadline_ns > 0) {
      int64_t const rem_hit_ns = g_session.bp_hit_deadline_ns - eval_start_ns;
      uint64_t const rem_hit_us = std::max<uint64_t>(1, static_cast<uint64_t>(rem_hit_ns) / 1000);
      if (eval_budget > rem_hit_us) {
        eval_budget = rem_hit_us;
      }
    }
    if (outer_metered && saved_eval.timer_ns > 0) {
      uint64_t const rem_outer_us =
          saved_eval.timer_ns > UINT64_MAX - 999ull ? UINT64_MAX / 1000ull
                                                    : (saved_eval.timer_ns + 999ull) / 1000ull;
      if (eval_budget > rem_outer_us) {
        eval_budget = rem_outer_us;
      }
    }
  }
  int64_t const prev_hard_deadline =
      non_stopping_hook ? eval_limit_set_hard_deadline_ns(
                              eval_start_ns + static_cast<int64_t>(eval_budget) * 1000LL)
                        : 0;
  set_eval(eval_budget);
  DEFER {
    if (non_stopping_hook) {
      eval_limit_set_hard_deadline_ns(prev_hard_deadline);
      int64_t const elapsed_ns = steady_now_ns() - eval_start_ns;
      if (elapsed_ns > 0 && saved_eval.timer_ns > 0 && !saved_eval.outoftime) {
        uint64_t const spent = static_cast<uint64_t>(elapsed_ns);
        if (spent >= saved_eval.timer_ns) {
          saved_eval.timer_ns = 0;
          saved_eval.outoftime = 1;
        } else {
          saved_eval.timer_ns -= spent;
        }
      }
      // Do not shift g_hook_t0 for automated non-stopping condition/logpoint evals
      // so hook wall-clock budgets still bound them.
      saved_eval.hook_state.saved_at_ns = 0;
      if (elapsed_ns >= 5000000) {
        g_lpc_debug_poll_countdown = 1;
      }
    }
    eval_limit_restore(saved_eval);
  };

  int runtime_index = -1;
  bool cached = false;
  program_t* prog = compile_eval_program(ob, expected_prog, ctx_prog, ctx_idx, names, frame_id,
                                         orig_frame, expr, &runtime_index, &cached, err);
  if (!prog) {
    return false;
  }
  if (outoftime || eval_limit_hard_deadline_expired() ||
      (non_stopping_hook && g_session.bp_hit_deadline_ns > 0 &&
       steady_now_ns() >= g_session.bp_hit_deadline_ns)) {
    if (!cached) {
      free_prog(&prog);
    }
    if (timed_out) {
      *timed_out = true;
    }
    if (non_stopping_hook) {
      g_lpc_debug_poll_countdown = 1;
      err = "breakpoint evaluation budget exhausted";
    } else {
      err = "Too long evaluation. Execution aborted.";
    }
    return false;
  }
  if ((ob->flags & O_DESTRUCTED) || ob->prog != expected_prog) {
    if (!cached) {
      free_prog(&prog);
    }
    err = "the target object is gone";
    return false;
  }
  if (!slots.empty() && orig_frame) {
    FrameRegs fcheck;
    if (!get_frame(frame_id, fcheck) || fcheck.fp_ != orig_frame->fp_ ||
        fcheck.nslots < orig_frame->nslots) {
      if (!cached) {
        free_prog(&prog);
      }
      err = "frame is gone";
      return false;
    }
  }

  program_t* active_prog = prog;
  if (cached) {
    reference_prog(active_prog, "debugger eval");
  }
  g_session.active_eval_progs.push_back(active_prog);
  DEFER {
    g_session.active_eval_progs.pop_back();
    free_prog(&active_prog);
  };

  svalue_t result{};
  result.type = T_NUMBER;
  bool const ok = run_caught(
      [&] {
        for (svalue_t* v : slots) {
          push_svalue(v);
        }
        push_control_stack(FRAME_FUNCTION | FRAME_OB_CHANGE);
        caller_type = ORIGIN_DRIVER;
        csp->num_local_variables = static_cast<int>(slots.size());
        current_prog = prog;
        previous_ob = current_object;
        current_object = ob;
        function_t* fn = setup_new_frame(runtime_index);
        call_program(current_prog, fn->address);
        result = *sp--;
      },
      err, timed_out);
  if (!ok) {
    return false;
  }
  if (result.type != T_ARRAY || result.u.arr->size != static_cast<int>(slots.size()) + 1) {
    free_svalue(&result, "debugger eval");
    err = "internal: unexpected evaluation result";
    return false;
  }
  assign_svalue_no_free(out, &result.u.arr->item[0]);

  if (!slots.empty() && orig_frame) {
    FrameRegs f2;
    if (get_frame(frame_id, f2) && f2.fp_ == orig_frame->fp_ && f2.nslots >= orig_frame->nslots &&
        f2.ob && !(f2.ob->flags & O_DESTRUCTED)) {
      for (size_t i = 0; i < slots.size(); i++) {
        svalue_t* now = &result.u.arr->item[i + 1];
        svalue_t* slot = slots[i];
        if (!is_plain_lpc_value(slot->type) || svalue_same_slot(now, slot)) {
          continue;
        }
        if (slot->type != T_NUMBER && slot->type != T_REAL) {
          if (g_session.displaced.size() >= kMaxDisplaced) {
            continue;
          }
          svalue_t keep;
          assign_svalue_no_free(&keep, slot);
          g_session.displaced.push_back(keep);
        }
        assign_svalue(slot, now);
        if (wrote_back) {
          *wrote_back = true;
        }
      }
    }
  }
  free_svalue(&result, "debugger eval");
  return true;
}

djson format_eval_response(svalue_t&& value, bool allow_handles) {
  bool const is_compound =
      value.type == T_ARRAY || value.type == T_CLASS || value.type == T_MAPPING ||
      value.type == T_BUFFER || value.type == T_OBJECT;
  if (allow_handles && is_compound && g_session.stop_pinned.size() < kMaxHandles) {
    djson var = render_var("", &value);
    int const ref = var.contains("variablesReference") ? var["variablesReference"].get<int>() : 0;
    if (ref != 0) {
      g_session.stop_pinned.push_back(value);
      int const hidx = ref - kHandleBase;
      if (hidx >= 0 && hidx < static_cast<int>(g_session.handles.size())) {
        g_session.handles[hidx].pinned = true;
      }
      void* pinned_ptr = nullptr;
      switch (value.type) {
        case T_ARRAY:
        case T_CLASS:
          pinned_ptr = value.u.arr;
          break;
        case T_MAPPING:
          pinned_ptr = value.u.map;
          break;
        case T_BUFFER:
          pinned_ptr = value.u.buf;
          break;
        case T_OBJECT:
          pinned_ptr = value.u.ob;
          break;
        default:
          break;
      }
      if (pinned_ptr) {
        g_session.stop_pinned_ptrs.insert(pinned_ptr);
      }
      djson body = {{"result", var["value"]},
                    {"type", var["type"]},
                    {"variablesReference", ref}};
      if (var.contains("indexedVariables")) {
        body["indexedVariables"] = var["indexedVariables"];
      }
      if (var.contains("namedVariables")) {
        body["namedVariables"] = var["namedVariables"];
      }
      return body;
    }
  }
  djson body = {{"result", preview(&value)},
                {"type", type_name(&value)},
                {"variablesReference", 0}};
  free_svalue(&value, "debugger eval");
  return body;
}

bool prog_inherits_key(const program_t* p, std::string_view key,
                       std::unordered_map<const program_t*, bool>& memo) {
  if (!p || key.empty()) {
    return false;
  }
  if (auto it = memo.find(p); it != memo.end()) {
    return it->second;
  }
  memo[p] = false;
  for (int i = 0; i < p->num_inherited; i++) {
    const program_t* inh = p->inherit[i].prog;
    if (inh && (object_key_view(inh) == key || prog_inherits_key(inh, key, memo))) {
      memo[p] = true;
      return true;
    }
  }
  return false;
}

}  // namespace

void eval_cache_clear() {
  std::map<EvalCacheKey, EvalCacheEntry> dying;
  dying.swap(g_session.eval_cache);
  for (auto& [key, entry] : dying) {
    program_t* p = entry.prog;
    free_prog(&p);
  }
}

void eval_cache_evict_program(const program_t* target) {
  if (!target || g_session.eval_cache.empty()) {
    return;
  }
  std::unordered_map<const program_t*, bool> memo;
  std::vector<program_t*> dying;
  for (auto it = g_session.eval_cache.begin(); it != g_session.eval_cache.end();) {
    if (it->first.ob_prog == target || it->first.ctx_prog == target ||
        prog_inherits(it->second.prog, target, memo)) {
      dying.push_back(it->second.prog);
      it = g_session.eval_cache.erase(it);
    } else {
      ++it;
    }
  }
  for (program_t* p : dying) {
    free_prog(&p);
  }
}

void eval_cache_on_program_loaded(const program_t* prog) {
  if (!prog || g_session.eval_cache.empty()) {
    return;
  }
  std::string_view const loaded_key = object_key_view(prog);
  if (simul_efun_ob && simul_efun_ob->prog &&
      (simul_efun_ob->prog == prog ||
       (!loaded_key.empty() && object_key_view(simul_efun_ob->prog) == loaded_key))) {
    eval_cache_clear();
    return;
  }
  if (loaded_key.empty()) {
    return;
  }
  std::unordered_map<const program_t*, bool> memo;
  std::vector<program_t*> dying;
  for (auto it = g_session.eval_cache.begin(); it != g_session.eval_cache.end();) {
    bool const match_ob =
        (it->first.ob_prog != prog && object_key_view(it->first.ob_prog) == loaded_key);
    bool const match_ctx =
        (it->first.ctx_prog && it->first.ctx_prog != prog &&
         object_key_view(it->first.ctx_prog) == loaded_key);
    bool const match_inh =
        (it->first.ob_prog != prog && prog_inherits_key(it->second.prog, loaded_key, memo));
    if (match_ob || match_ctx || match_inh) {
      dying.push_back(it->second.prog);
      it = g_session.eval_cache.erase(it);
    } else {
      ++it;
    }
  }
  for (program_t* p : dying) {
    free_prog(&p);
  }
}

bool evaluate_in_frame(int frame_id, const std::string& expr, svalue_t* out, std::string& err,
                       bool* wrote_back, bool* timed_out) {
  if (wrote_back) {
    *wrote_back = false;
  }
  if (timed_out) {
    *timed_out = false;
  }
  FrameRegs f;
  if (!get_frame(frame_id, f)) {
    err = "no such frame";
    return false;
  }
  const control_stack_t* eff = enclosing_func_entry(f);
  int const ctx_idx = (eff && frame_kind(eff->framekind) == FRAME_FUNCTION)
                          ? static_cast<int>(eff->fr.table_index)
                          : -1;
  std::vector<std::string> names;
  std::vector<svalue_t*> slots;
  frame_slots(f, names, slots);
  return eval_compiled_in_object(f.ob, f.prog, ctx_idx, names, slots, frame_id, &f, expr, out, err,
                                 wrote_back, timed_out);
}

bool lpc_value_is_true(const svalue_t* v) {
  if (!v) {
    return false;
  }
  if (v->type == T_NUMBER && v->u.number == 0) {
    return false;
  }
  if (v->type == T_REAL && v->u.real == 0.0) {
    return false;
  }
  return true;
}

djson evaluate_request(const djson& args, std::string& err, bool* invalidated) {
  if (invalidated) {
    *invalidated = false;
  }
  std::string const expr = json_str(args, "expression");
  std::string const context = json_str(args, "context");
  int const frame_id = json_arg_int(args, "frameId", 0);

  if (context == "hover") {
    FrameRegs f;
    if (!get_frame(frame_id, f)) {
      err = "no such frame";
      return djson();
    }
    const svalue_t* target = nullptr;
    svalue_t temp_byte = const0;
    if (!resolve_hover_path(f, expr, target, temp_byte, err)) {
      return djson();
    }
    djson var = render_var(expr, const_cast<svalue_t*>(target));
    return djson{{"result", var["value"]},
                 {"type", var["type"]},
                 {"variablesReference", var["variablesReference"]}};
  }

  if (!CONFIG_INT(__RC_DEBUGGER_EVAL__)) {
    err = "expression evaluation is disabled ('debugger eval : 0')";
    return djson();
  }
  pin_handles_for_eval();
  svalue_t value{};
  bool wrote_back = false;
  if (!evaluate_in_frame(frame_id, expr, &value, err, &wrote_back)) {
    return djson();
  }
  if (invalidated) {
    *invalidated = wrote_back || (context == "repl");
  }
  return format_eval_response(std::move(value), g_session.stopped);
}

djson evaluate_object_request(const djson& args, std::string& err, bool* invalidated) {
  if (invalidated) {
    *invalidated = false;
  }
  if (!CONFIG_INT(__RC_DEBUGGER_EVAL__)) {
    err = "expression evaluation is disabled ('debugger eval : 0')";
    return djson();
  }
  std::string const expr = json_str(args, "expression");
  std::string const obj_name = json_str(args, "object");
  std::string const context = json_str(args, "context");
  object_t* ob = obj_name.empty() ? master_ob : find_object2(obj_name.c_str());
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog) {
    err = "target object not found";
    return djson();
  }
  if (g_session.stopped) {
    pin_handles_for_eval();
  }
  svalue_t value{};
  if (!eval_compiled_in_object(ob, ob->prog, -1, {}, {}, 0, nullptr, expr, &value, err, nullptr)) {
    return djson();
  }
  if (invalidated && g_session.stopped && context != "watch") {
    *invalidated = true;
  }
  return format_eval_response(std::move(value), g_session.stopped);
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
  char* end = nullptr;
  errno = 0;
  unsigned long long const base = strtoull(ref.c_str(), &end, 16);
  if (ref.empty() || ref[0] == '-' || errno != 0 || !end || *end != '\0') {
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
        ins["location"] = source_json_for(r.file);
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

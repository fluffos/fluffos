// Read-only inspection: stack frames, scopes, variables, loaded sources,
// object/file browsing.  Frame walking mirrors dump_trace()/get_svalue_trace()
// (src/vm/internal/trace.cc): the TOP frame's live registers are the globals
// (current_prog/current_object/pc/fp); every lower frame at csp entry `p`
// reads its registers from p[1], because push_control_stack() saves the
// CALLER's state.
//
// While the VM is stopped nothing can mutate or free LPC values, so variable
// handles borrow raw pointers; the table is cleared on resume (debug_server),
// which is what DAP specifies for variablesReference lifetimes anyway.

#include "base/std.h"

#include <dirent.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <unordered_set>

#include "vm/internal/base/machine.h"
#include "vm/internal/base/mapping.h"
#include "vm/internal/base/promise.h"  // parked coroutines (coroutine threads)
#include "vm/internal/simulate.h"
#include "vm/internal/otable.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/base/vm_stack.h"  // sp, push_svalue
#include "vm/internal/base/value.h"     // vm::Value
#include "vm/internal/apply.h"          // ORIGIN_DRIVER
#include "vm/internal/master.h"         // master_ob
#include "compiler/internal/compiler.h"  // compile_file, g_compile, compiler_diags
#include "compiler/internal/disassembler.h"  // disassemble_program_rows

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"

#ifdef DEBUG
extern int stack_in_use_as_temporary;  // interpret.cc (foreach temporaries)
#endif

namespace dbg {

namespace {

constexpr size_t kStringPreviewCap = 200;
constexpr int kDefaultPage = 1000;
constexpr size_t kMaxSourceBytes = 2u << 20;

// Half-open page end for a [start, end) paging loop over a container of `size`
// elements. The DAP `variables` request carries client-controlled `start`/
// `count` ints straight from JSON; a negative `start` (e.g. {"start":-1}) would
// otherwise drive the render loops below to index BEFORE element 0 -- an
// out-of-bounds read whose bytes get serialized straight back to the client --
// and a huge `start` would overflow `start + count` (signed UB). Callers must
// pass an already-non-negative `start` (clamp via the sibling helper); this
// computes `end` in wide arithmetic so it never exceeds `size` and never
// overflows.
inline int page_end(int size, int start, int count) {
  long long e = static_cast<long long>(start) + count;
  long long lim = static_cast<long long>(size);
  return static_cast<int>(e < lim ? e : lim);
}

// Clamp a client-supplied paging `start` to a sane non-negative value.
inline int page_start(int start) { return start < 0 ? 0 : start; }

// A frame to inspect: a live control-stack frame, or the single saved frame
// of a parked async function (a coroutine thread, DESIGN.md 18.4). Filled in
// place by get_frame() and never copied -- for a coroutine `entry` points at
// `synth`, this struct's own synthetic control-stack entry.
struct FrameRegs {
  control_stack_t* entry = nullptr;  // identity: framekind + fr live here
  program_t* prog = nullptr;         // live registers of this frame:
  object_t* ob = nullptr;
  char* pc_ = nullptr;
  svalue_t* fp_ = nullptr;
  bool top = false;
  int nslots = INT_MAX;  // valid slots at fp_ (a parked frame saved only so many)
  control_stack_t synth{};
  FrameRegs() = default;
  FrameRegs(const FrameRegs&) = delete;
  FrameRegs& operator=(const FrameRegs&) = delete;
};

lpc_coroutine_t* coroutine_for_tid(int tid) {
  auto it = g_session.tid_coros.find(tid);
  return it == g_session.tid_coros.end() ? nullptr : find_parked_coroutine(it->second);
}

bool get_frame(int idx, FrameRegs& out) {
  if (idx >= kCoroFrameBase) {
    lpc_coroutine_t* coro = coroutine_for_tid(idx - kCoroFrameBase);
    if (!coro || !coro->prog) {
      return false;
    }
    out.synth.framekind = FRAME_FUNCTION;
    out.synth.fr.table_index = coro->table_index;
    out.entry = &out.synth;
    out.prog = coro->prog;  // the DEFINING program, which table_index indexes
    out.ob = coro->ob;
    out.pc_ = coro->prog->program + coro->pc_offset;  // next opcode, like a top frame
    out.fp_ = coro->frame;
    out.top = true;
    out.nslots = coro->frame_size;
    return true;
  }
  if (idx < 0 || idx >= frame_count()) {
    return false;
  }
  control_stack_t* p = csp - idx;
  out.entry = p;
  out.top = (p == csp);
  if (out.top) {
    out.prog = current_prog;
    out.ob = current_object;
    out.pc_ = pc;
    out.fp_ = fp;
  } else {
    out.prog = p[1].prog;
    out.ob = p[1].ob;
    out.pc_ = p[1].pc;
    out.fp_ = p[1].fp;
  }
  return out.prog != nullptr;
}

// Function name and arg/local counts for a frame (num_arg == -1 for frames
// with no LPC variables: catch / fake).  Mirrors get_trace_details().
void frame_func(const FrameRegs& f, std::string& name, int& num_arg, int& num_local) {
  num_arg = -1;
  num_local = -1;
  switch (frame_kind(f.entry->framekind)) {
    case FRAME_FUNCTION: {
      function_t* fn = &f.prog->function_table[f.entry->fr.table_index];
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

// For the top frame `pc` points AT the opcode about to execute, but
// find_line() expects a mid-instruction pointer (return addresses, error
// pcs); query pc+1 so the first instruction of a line reports that line.
void frame_line(const FrameRegs& f, const char** file, int* line) {
  get_explicit_line_number_info(f.top ? f.pc_ + 1 : f.pc_, f.prog, file, line);
}

std::string preview_string(const svalue_t* sv) {
  const char* s = sv->u.string;
  size_t len = SVALUE_STRLEN(sv);
  std::string out = "\"";
  if (len > kStringPreviewCap) {
    out.append(s, kStringPreviewCap);
    char tail[64];
    snprintf(tail, sizeof(tail), "\"… (%zu chars)", len);
    out += tail;
  } else {
    out.append(s, len);
    out += "\"";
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
      // State only. The settled value or rejection reason lives in
      // prom->result; it is deliberately not expanded (no handle kind for it).
      snprintf(buf, sizeof(buf), "<promise %s>",
               sv->u.prom ? promise_state_name(sv->u.prom->state) : "?");
      return buf;
    case T_REF:
      // A `ref` parameter / foreach ref variable. Not dereferenced: the
      // target may be a byte/codepoint/range lvalue box or already invalid.
      return "<reference>";
    default:
      snprintf(buf, sizeof(buf), "<type 0x%x>", sv->type);
      return buf;
  }
}

// Real name for frame slot `slot` (0..num_arg-1 = arguments, num_arg.. =
// locals), if the compiler captured one (DESIGN.md §9, gated on "debugger
// port" being set at COMPILE time); nullptr means fall back to the
// argN/localN index name -- either "debugger port" was 0 when this program
// compiled, this is a FRAME_FUNP frame (lambdas: rule_func() is the only
// capture site), or the slot belonged to a for/switch-scoped local whose
// block had already closed by the time the function finished compiling
// (see the "Scoping honesty" note in the design doc).
// How many argument (or local) slots of frame `f` can be read: all of them for
// a live frame, never more than a parked frame actually saved.
int slot_count(const FrameRegs& f, bool args, int na, int nl) {
  int n = args ? na : (nl < 0 ? 0 : nl);
  int const avail = args ? f.nslots : f.nslots - na;
  return n < avail ? n : (avail < 0 ? 0 : avail);
}

const char* local_name_for(const FrameRegs& f, int slot) {
  if (frame_kind(f.entry->framekind) != FRAME_FUNCTION) {
    return nullptr;
  }
  int const findex = f.entry->fr.table_index;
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
  s.handles.push_back(h);
  return kHandleBase + static_cast<int>(s.handles.size()) - 1;
}

// A DAP variable for one svalue; compound values get a child handle so the
// client can expand them lazily.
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

// Object globals: names resolved through the recursive inherited-variable
// walk (variable_name), values straight out of ob->variables -- the same
// pairing debug_info(2, ob) uses.
void render_globals(object_t* ob, int start, int count, djson& out) {
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog || !ob->variables) {
    return;
  }
  int total = ob->prog->num_variables_total;
  start = page_start(start);
  int end = page_end(total, start, count);
  for (int i = start; i < end; i++) {
    char* vname = variable_name(ob->prog, i);
    std::string name = vname ? vname : ("global" + std::to_string(i));
    out.push_back(render_var(name, &ob->variables[i]));
  }
}

// Resolve an object global by its display name (variable_name() over the
// inherited layout, same pairing render_globals() uses).
svalue_t* resolve_global(object_t* ob, const std::string& name, std::string& err) {
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog || !ob->variables) {
    err = "object is gone";
    return nullptr;
  }
  int total = ob->prog->num_variables_total;
  for (int i = 0; i < total; i++) {
    char* vname = variable_name(ob->prog, i);
    if (vname && name == vname) {
      return &ob->variables[i];
    }
  }
  err = "no such variable: " + name;
  return nullptr;
}

// Inverse of build_variables()'s array/class naming ("[3]" / "member [3]").
bool parse_index_name(const std::string& name, bool is_class, int& out) {
  std::string s = name;
  const std::string prefix = is_class ? "member [" : "[";
  if (s.compare(0, prefix.size(), prefix) != 0 || s.empty() || s.back() != ']') {
    return false;
  }
  s = s.substr(prefix.size(), s.size() - prefix.size() - 1);
  if (s.empty()) {
    return false;
  }
  for (char c : s) {
    if (!isdigit(static_cast<unsigned char>(c))) {
      return false;
    }
  }
  // Bounds-checked on purpose: std::stoi throws std::out_of_range for a
  // digit run that overflows an int (e.g. "[99999999999]" or even
  // "[3000000000]"). This runs inside the libwebsockets C callback, where an
  // exception unwinding through the C frame would abort the whole driver.
  // An out-of-range subscript simply isn't a valid element, so reject it
  // cleanly and let the caller return "no such element".
  errno = 0;
  char* endp = nullptr;
  long v = strtol(s.c_str(), &endp, 10);
  if (errno != 0 || endp != s.c_str() + s.size() || v < 0 || v > INT_MAX) {
    return false;
  }
  out = static_cast<int>(v);
  return true;
}

// Re-walks the same container cases build_variables() renders, returning a
// pointer to the ONE child matching `name` instead of the whole page --
// setVariable's DAP contract identifies the target by the exact `name` a
// prior `variables` response rendered for this same variablesReference.
// Only reachable while stopped (debug_server.cc gates the request), so
// nothing can mutate the frozen world out from under this lookup.
svalue_t* resolve_lvalue(int ref, const std::string& name, std::string& err) {
  auto& s = g_session;
  int idx = ref - kHandleBase;
  if (idx < 0 || idx >= static_cast<int>(s.handles.size())) {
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
      bool args = (h.kind == VarHandle::kScopeArgs);
      int n = slot_count(f, args, na, nl);
      const char* prefix = args ? "arg" : "local";
      svalue_t* base = args ? f.fp_ : f.fp_ + na;
      for (int i = 0; i < n; i++) {
        int slot = args ? i : (na + i);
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
      return resolve_global(f.ob, name, err);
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
      // Keys are matched against the same (truncated) preview text
      // build_variables() renders as the DAP `name` -- exact for typical
      // int/string keys, but not a true identity: a preview collision
      // (two keys rendering identically, or a >60-char key indistinguishable
      // from its truncation) is rejected rather than risking a write to the
      // wrong entry.
      auto* m = static_cast<mapping_t*>(h.ptr);
      svalue_t* found = nullptr;
      int matches = 0;
      for (unsigned int b = 0; b < m->table_size; b++) {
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

// Deliberately minimal: integer, float, or a double-quoted string literal
// (with the common \\ \" \n \t \r escapes) -- never arrays/mappings/objects/
// function literals, which would need the compiler (phase 3's `evaluate`).
bool parse_literal(const std::string& text, svalue_t& out, std::string& err) {
  size_t b = text.find_first_not_of(" \t\r\n");
  size_t e = text.find_last_not_of(" \t\r\n");
  if (b == std::string::npos) {
    err = "empty value";
    return false;
  }
  std::string t = text.substr(b, e - b + 1);

  if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
    std::string decoded;
    for (size_t i = 1; i + 1 < t.size(); i++) {
      char c = t[i];
      if (c == '\\' && i + 2 < t.size()) {
        char n = t[i + 1];
        switch (n) {
          case 'n':
            decoded += '\n';
            i++;
            break;
          case 't':
            decoded += '\t';
            i++;
            break;
          case 'r':
            decoded += '\r';
            i++;
            break;
          case '"':
            decoded += '"';
            i++;
            break;
          case '\\':
            decoded += '\\';
            i++;
            break;
          default:
            decoded += c;
            break;
        }
      } else {
        decoded += c;
      }
    }
    out.type = T_STRING;
    out.subtype = STRING_MALLOC;
    out.u.string = string_copy(decoded.c_str(), "dbg setVariable");
    return true;
  }

  char* endp = nullptr;
  long long ival = strtoll(t.c_str(), &endp, 10);
  if (endp == t.c_str() + t.size() && endp != t.c_str()) {
    out.type = T_NUMBER;
    out.subtype = 0;
    out.u.number = static_cast<LPC_INT>(ival);
    return true;
  }

  endp = nullptr;
  double fval = strtod(t.c_str(), &endp);
  if (endp == t.c_str() + t.size() && endp != t.c_str()) {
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
  // Reject any ".." component; collapse duplicate slashes as we go.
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
    std::string comp = in.substr(i, j - i);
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

// The driver chdir()s into "mudlib directory" at boot (mainlib.cc), so the
// mudlib root is the current directory -- exactly how the file efuns resolve
// paths. (Prefixing the configured directory again broke a relative one such
// as "../lib", which resolved to "../lib/../lib/...".)
std::string mudlib_real_path(const std::string& rel) {
  std::string real = ".";
  if (!rel.empty()) {
    real += "/";
    real += rel;
  }
  return real;
}

}  // namespace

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
  const char* file;
  int line;
  frame_line(f, &file, &line);

  std::string path = std::string("/") + file;
  std::string base = path.substr(path.rfind('/') + 1);
  djson frame = {{"id", id},
                 {"name", fname + " (/" + (f.ob ? f.ob->obname : "?") + ")"},
                 {"source", {{"name", base}, {"path", path}}},
                 {"line", line},
                 {"column", 1}};
  // A caller's saved pc is its return address: point into the call instead.
  std::string const ip = instruction_reference(f.prog, f.top ? f.pc_ : f.pc_ - 1);
  if (!ip.empty()) {
    frame["instructionPointerReference"] = ip;
  }
  short kind = frame_kind(f.entry->framekind);
  if (kind == FRAME_CATCH || kind == FRAME_FAKE) {
    frame["presentationHint"] = "subtle";
  }
  return frame;
}

djson build_stack_trace(int start, int levels) {
  int total = frame_count();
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
  return djson{{"stackFrames", frames}, {"totalFrames", total}};
}

// Every parked async function is a DAP thread (DESIGN.md 18.4): thread 1 is
// the VM, and each parked coroutine gets a stable thread id for as long as it
// stays parked.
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
  s.coro_tids = seen;  // forget coroutines that resumed or went away
  s.tid_coros.clear();
  for (const auto& [id, tid] : seen) {
    s.tid_coros[tid] = id;
  }
  return djson{{"threads", threads}};
}

// stackTrace for a coroutine thread: its one parked frame.
djson build_coroutine_stack(int tid) {
  djson frames = djson::array();
  FrameRegs f;
  if (get_frame(kCoroFrameBase + tid, f)) {
    frames.push_back(render_frame(kCoroFrameBase + tid, f));
  }
  return djson{{"stackFrames", frames}, {"totalFrames", static_cast<int>(frames.size())}};
}

djson build_scopes(int frame_id) {
  FrameRegs f;
  djson scopes = djson::array();
  if (!get_frame(frame_id, f)) {
    return djson{{"scopes", scopes}};
  }
  std::string fname;
  int na, nl;
  frame_func(f, fname, na, nl);
  if (na >= 0) {
    scopes.push_back({{"name", "Arguments"},
                      {"presentationHint", "arguments"},
                      {"variablesReference", make_handle({VarHandle::kScopeArgs, frame_id})},
                      {"namedVariables", na},
                      {"expensive", false}});
    scopes.push_back({{"name", "Locals"},
                      {"presentationHint", "locals"},
                      {"variablesReference", make_handle({VarHandle::kScopeLocals, frame_id})},
                      {"namedVariables", nl < 0 ? 0 : nl},
                      {"expensive", false}});
  }
  if (f.ob && !(f.ob->flags & O_DESTRUCTED) && f.ob->prog) {
    scopes.push_back({{"name", "Object variables"},
                      {"variablesReference", make_handle({VarHandle::kScopeGlobals, frame_id})},
                      {"namedVariables", f.ob->prog->num_variables_total},
                      {"expensive", false}});
  }
  return djson{{"scopes", scopes}};
}

djson build_variables(int ref, int start, int count) {
  auto& s = g_session;
  djson vars = djson::array();
  int idx = ref - kHandleBase;
  if (idx < 0 || idx >= static_cast<int>(s.handles.size())) {
    return djson{{"variables", vars}};
  }
  if (count <= 0) {
    count = kDefaultPage;
  }
  start = page_start(start);
  VarHandle h = s.handles[idx];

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
      bool args = (h.kind == VarHandle::kScopeArgs);
      int n = slot_count(f, args, na, nl);
      const char* prefix = args ? "arg" : "local";
      svalue_t* base = args ? f.fp_ : f.fp_ + na;
      int end = page_end(n, start, count);
      for (int i = start; i < end; i++) {
        int slot = args ? i : (na + i);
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
      int end = page_end(arr->size, start, count);
      for (int i = start; i < end; i++) {
        const char* prefix = (h.kind == VarHandle::kClass) ? "member " : "";
        vars.push_back(render_var(prefix + std::string("[") + std::to_string(i) + "]",
                                  &arr->item[i]));
      }
      break;
    }
    case VarHandle::kMapping: {
      auto* m = static_cast<mapping_t*>(h.ptr);
      int seen = 0;
      long long end = static_cast<long long>(start) + count;
      for (unsigned int b = 0; b < m->table_size && seen < end; b++) {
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
      int end = page_end(static_cast<int>(buf->size), start, count);
      for (int i = start; i < end; i++) {
        djson var = {{"name", "[" + std::to_string(i) + "]"},
                     {"value", std::to_string(buf->item[i])},
                     {"type", "int"},
                     {"variablesReference", 0}};
        vars.push_back(var);
      }
      break;
    }
  }
  return djson{{"variables", vars}};
}

djson set_variable_request(const djson& args, std::string& err) {
  int ref = json_arg_int(args, "variablesReference", 0);
  std::string name = args.value("name", "");
  std::string value_text = args.value("value", "");

  svalue_t* target = resolve_lvalue(ref, name, err);
  if (!target) {
    return djson();
  }

  svalue_t new_val{};
  if (!parse_literal(value_text, new_val, err)) {
    return djson();
  }

  // Whatever `target` holds right now is about to be freed by assign_svalue().
  // If it owns heap storage (i.e. it's anything other than a plain int/float),
  // freeing it can leave a dangling variablesReference: the handle table
  // borrows raw pointers INTO live LPC values on the premise that "while
  // stopped nothing mutates or frees LPC values" (see the file header), and a
  // write is the one operation that breaks that premise. Example: the client
  // expands a local array `a` (handle H borrows a->u.arr), then writes a scalar
  // over `a` (or over a parent element that aliased it); assign_svalue() frees
  // the array, and the next variables/setVariable on H reads array_t::size /
  // mapping_t::table off freed storage -- a heap-use-after-free (memory
  // disclosure or crash). A plain int/float owns nothing, so a scalar->scalar
  // write can dangle nothing and must NOT disturb sibling handles (the common
  // "edit several variables in one scope" workflow relies on them surviving).
  bool old_owned_storage = (target->type != T_NUMBER && target->type != T_REAL);
  if (old_owned_storage) {
    // Keep the displaced value alive until detach (Session::displaced): the
    // paused VM may hold an lvalue into it.
    svalue_t keep;
    assign_svalue_no_free(&keep, target);
    g_session.displaced.push_back(keep);
  }

  assign_svalue(target, &new_val);
  free_svalue(&new_val, "dbg setVariable");

  // Build the response before any handle invalidation -- `target` itself stays
  // valid (a live slot in an array/frame/mapping/object we only wrote
  // through); it now holds the new scalar.
  djson result{{"value", preview(target)}, {"type", type_name(target)}, {"variablesReference", 0}};

  // Drop every handle if the overwrite freed heap storage. This is
  // conservative -- it also invalidates handles that didn't alias the freed
  // value -- but aliasing can't be determined cheaply, a stale ref then just
  // fails the bounds check cleanly, and a DAP client re-fetches handles via
  // scopes/variables after a structural change anyway. The new value is always
  // a scalar (parse_literal only makes int/float/string), so the response
  // needs no fresh handle of its own.
  if (old_owned_storage) {
    g_session.handles.clear();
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
    std::string path = std::string("/") + p->filename;
    sources.push_back({{"name", path.substr(path.rfind('/') + 1)}, {"path", path}});
  }
  return djson{{"sources", sources}};
}

djson build_objects_list(const std::string& filter, int start, int count) {
  if (count <= 0) {
    count = kDefaultPage;
  }
  start = page_start(start);
  long long hi = static_cast<long long>(start) + count;
  djson objects = djson::array();
  int matched = 0;
  for (object_t* ob = obj_list; ob; ob = ob->next_all) {
    if (!ob->obname) {
      continue;
    }
    if (!filter.empty() && !strstr(ob->obname, filter.c_str())) {
      continue;
    }
    if (matched >= start && matched < hi) {
      objects.push_back({{"name", std::string("/") + ob->obname},
                         {"program", ob->prog ? std::string("/") + ob->prog->filename : ""},
                         {"clone", (ob->flags & O_CLONE) != 0}});
    }
    matched++;
  }
  return djson{{"objects", objects}, {"total", matched}};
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
    info["inherits"] = inherits;
    info["functions"] = ob->prog->num_functions_defined;
    info["generation"] = ob->prog_generation;
    if (!(ob->flags & O_CLONE)) {
      info["clones"] = static_cast<int>(ObjectTable::instance().children(ob->obname).size());
    }
    // Global values as previews only: this request is legal while the VM is
    // RUNNING, so no handles (handles exist only while stopped).
    djson globals = djson::array();
    if (ob->variables) {
      int total = ob->prog->num_variables_total;
      for (int i = 0; i < total; i++) {
        char* vname = variable_name(ob->prog, i);
        svalue_t* sv = &ob->variables[i];
        globals.push_back({{"name", vname ? vname : ""},
                           {"value", preview(sv)},
                           {"type", type_name(sv)}});
      }
    }
    info["variables"] = globals;
  }
  return info;
}

djson build_file_list(const std::string& path) {
  std::string rel;
  djson entries = djson::array();
  if (!sanitize_mudlib_path(path, rel)) {
    return djson{{"error", "invalid path"}, {"files", entries}};
  }
  std::string real = mudlib_real_path(rel);
  DIR* d = opendir(real.c_str());
  if (!d) {
    return djson{{"error", "cannot open directory"}, {"files", entries}};
  }
  struct dirent* de;
  while ((de = readdir(d))) {
    if (!strcmp(de->d_name, ".") || !strcmp(de->d_name, "..")) {
      continue;
    }
    struct stat st;
    std::string full = real + "/" + de->d_name;
    bool is_dir = false;
    int64_t size = 0;
    if (stat(full.c_str(), &st) == 0) {
      is_dir = S_ISDIR(st.st_mode);
      size = st.st_size;
    }
    entries.push_back({{"name", de->d_name}, {"directory", is_dir}, {"size", size}});
  }
  closedir(d);
  return djson{{"files", entries}};
}

bool read_mudlib_file(const std::string& path, std::string& out, std::string& err) {
  std::string rel;
  if (!sanitize_mudlib_path(path, rel)) {
    err = "invalid path";
    return false;
  }
  std::string const real = mudlib_real_path(rel);
  // Size check BEFORE reading: this runs on the main thread, and reading a
  // huge file just to reject it would stall the mud.
  struct stat st;
  if (stat(real.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) {
    err = "cannot open file";
    return false;
  }
  if (static_cast<uint64_t>(st.st_size) > kMaxSourceBytes) {
    err = "file too large";
    return false;
  }
  std::ifstream f(real, std::ios::binary);
  if (!f) {
    err = "cannot open file";
    return false;
  }
  std::ostringstream ss;
  ss << f.rdbuf();
  out = ss.str();
  if (out.size() > kMaxSourceBytes) {  // grew between the stat and the read
    err = "file too large";
    return false;
  }
  return true;
}


// ---------------------------------------------------------------------------
// Expression evaluation (DESIGN.md section 18.5): watch / debug console,
// conditional breakpoints and logpoints.
//
// An expression is compiled into a throwaway PROGRAM (no object) that
// inherits the stopped object's own program and defines
//   mixed *__dbg_eval(<the frame's arguments and locals, by name>)
//       { return ({ (EXPR), <the same names> }); }
// and that function runs with current_object = the stopped object, the way a
// functional closure runs its program's code against its owner. The object's
// globals therefore resolve by name and live (no copies), its functions and
// every efun/simul_efun are callable as in its own source, inherited private
// names are usable (g_compile.debugger_eval), and the returned array carries
// the locals' final values so `i = 5` writes back. When inheriting would not
// reach the object's very program (a virtual object, replace_program(), a
// master copy that is gone), the program inherits nothing: locals only.
// ---------------------------------------------------------------------------

namespace {

constexpr size_t kEvalCacheMax = 128;

std::string trim_ascii(const std::string& s) {
  size_t b = s.find_first_not_of(" \t\r\n");
  if (b == std::string::npos) {
    return "";
  }
  size_t e = s.find_last_not_of(" \t\r\n");
  return s.substr(b, e - b + 1);
}

std::string parse_ident_at(const std::string& s, size_t& pos) {
  if (pos >= s.size() || !(isalpha(static_cast<unsigned char>(s[pos])) || s[pos] == '_')) {
    return "";
  }
  size_t start = pos++;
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
        if (arr) {
          arr->ref++;
          sv.type = (h.kind == VarHandle::kClass) ? T_CLASS : T_ARRAY;
          sv.u.arr = arr;
          s.displaced.push_back(sv);
        }
        break;
      }
      case VarHandle::kMapping: {
        auto* m = static_cast<mapping_t*>(h.ptr);
        if (m) {
          m->ref++;
          sv.type = T_MAPPING;
          sv.u.map = m;
          s.displaced.push_back(sv);
        }
        break;
      }
      case VarHandle::kBuffer: {
        auto* buf = static_cast<buffer_t*>(h.ptr);
        if (buf) {
          buf->ref++;
          sv.type = T_BUFFER;
          sv.u.buf = buf;
          s.displaced.push_back(sv);
        }
        break;
      }
      case VarHandle::kObject: {
        auto* ob = static_cast<object_t*>(h.ptr);
        if (ob && !(ob->flags & O_DESTRUCTED)) {
          sv.type = T_OBJECT;
          sv.u.ob = ob;
          add_ref(ob, "debugger eval pin");
          s.displaced.push_back(sv);
        }
        break;
      }
      case VarHandle::kScopeGlobals: {
        FrameRegs f;
        if (get_frame(h.frame, f) && f.ob && !(f.ob->flags & O_DESTRUCTED)) {
          sv.type = T_OBJECT;
          sv.u.ob = f.ob;
          add_ref(f.ob, "debugger eval pin");
          s.displaced.push_back(sv);
        }
        break;
      }
      default:
        break;
    }
  }
}

// Runs `fn` inside a catch frame, so an error is CAUGHT (its text comes back
// in `err`) rather than reported to the mudlib's error handler, and the VM is
// restored exactly. The caller owns the eval budget; outer error/budget flags
// are preserved so evaluating inside an exception stop does not clobber them.
template <typename Fn>
bool run_caught(Fn&& fn, std::string& err) {
  if (csp >= control_stack_last - 2 || sp + 16 >= end_of_stack) {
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
  too_deep_error = 0;
  max_eval_error = 0;
  svalue_t saved_catch = catch_value;
  catch_value = const1;
  save_context(&econ);
  push_control_stack(FRAME_CATCH);
  csp->num_local_variables = csp > control_stack ? (csp - 1)->num_local_variables : 0;
  bool ok = true;
  try {
    fn();
    pop_control_stack();  // the catch frame (fn's own frames are popped)
  } catch (const char*) {
    restore_context(&econ);
#ifdef DEBUG
    stack_in_use_as_temporary = saved_temporaries;
#endif
    ok = false;
    if (catch_value.type == T_STRING) {
      err = catch_value.u.string;
      if (!err.empty() && err[0] == '*') {
        err.erase(0, 1);  // the driver's "system error" marker
      }
      while (!err.empty() && err.back() == '\n') {
        err.pop_back();
      }
    } else {
      err = "error";
    }
    free_svalue(&catch_value, "debugger eval");
    catch_value = const1;
  }
  pop_context(&econ);
  free_svalue(&catch_value, "debugger eval restore");
  catch_value = saved_catch;
  eval_note_caught_error();
  eval_budget_reset();  // the debugger owns this budget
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

// "clone/dap_fixture.lpc" -> "clone/dap_fixture" (the object-table key).
std::string object_key_for(const program_t* p) {
  std::string n = p && p->filename ? p->filename : "";
  if (n.size() > 4 && n.compare(n.size() - 4, 4, ".lpc") == 0) {
    n.erase(n.size() - 4);
  } else if (n.size() > 2 && n.compare(n.size() - 2, 2, ".c") == 0) {
    n.erase(n.size() - 2);
  }
  return n;
}

// The frame's argument and local slots, with the names an expression uses for
// them: the captured source name, else argN / localN (as `variables` shows).
void frame_slots(const FrameRegs& f, std::vector<std::string>& names,
                 std::vector<svalue_t*>& slots) {
  std::string fname;
  int na, nl;
  frame_func(f, fname, na, nl);
  if (na < 0 || !f.fp_) {
    return;
  }
  std::unordered_set<std::string> seen;
  for (int pass = 0; pass < 2; pass++) {
    bool const args = pass == 0;
    int const n = slot_count(f, args, na, nl);
    for (int i = 0; i < n; i++) {
      int const slot = args ? i : na + i;
      const char* real = local_name_for(f, slot);
      std::string name = real ? real : ((args ? "arg" : "local") + std::to_string(i));
      if (!seen.insert(name).second) {
        name = "__dbg_slot" + std::to_string(slot);  // a shadowed duplicate
      }
      names.push_back(name);
      slots.push_back(f.fp_ + slot);
    }
  }
}

bool resolve_hover_path(const FrameRegs& f, const std::string& raw_expr, const svalue_t*& out_sv,
                        svalue_t& temp_byte, std::string& err) {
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
    cur = resolve_global(f.ob, base, ignored);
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
  while (pos < expr.size()) {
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
        size_t num_start = pos;
        if (pos < expr.size() && expr[pos] == '-') {
          pos++;
        }
        size_t digits = pos;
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

// Compiles (or reuses) the eval program; *runtime_index is __dbg_eval's.
program_t* compile_eval_program(object_t* ob, const program_t* ctx_prog, int ctx_idx,
                                const std::vector<std::string>& names, const std::string& expr,
                                int* runtime_index, std::string& err) {
  if (trim_ascii(expr).empty()) {
    err = "empty expression";
    return nullptr;
  }
  auto& s = g_session;
  std::string const base = object_key_for(ob->prog);
  object_t* holder = base.empty() ? nullptr : ObjectTable::instance().find(base);
  bool const inherit = holder && !(holder->flags & O_DESTRUCTED) && holder->prog == ob->prog;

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

  char keybuf[64];
  snprintf(keybuf, sizeof(keybuf), "%p/%p/%d/", static_cast<const void*>(ob->prog),
           static_cast<const void*>(ctx_prog), ctx_idx);
  std::string const key = keybuf + src;
  auto hit = s.eval_cache.find(key);
  program_t* prog = hit != s.eval_cache.end() ? hit->second : nullptr;
  if (!prog) {
    if (s.eval_cache.size() >= kEvalCacheMax) {
      eval_cache_clear();
    }
    bool const prev_quiet = compiler_diags_quiet;
    bool const prev_eval = g_compile.debugger_eval;
    compiler_diags_quiet = true;
    g_compile.debugger_eval = true;
    DEFER {
      compiler_diags_quiet = prev_quiet;
      g_compile.debugger_eval = prev_eval;
    };
    std::string thrown;
    bool const ran = run_caught([&] { prog = compile_file(src, "__debugger_eval"); }, thrown);
    if (!prog) {
      for (const auto& d : compiler_diags) {
        if (!d.is_warning) {
          err = std::string(d.message.data(), d.message.size());
          break;
        }
      }
      if (err.empty()) {
        err = ran ? "the expression does not compile" : thrown;
      }
      return nullptr;
    }
    s.eval_cache[key] = prog;
  }
  for (int i = 0; i < prog->num_functions_defined; i++) {
    if (prog->function_table[i].funcname &&
        !strcmp(prog->function_table[i].funcname, "__dbg_eval")) {
      *runtime_index = prog->last_inherited + i;
      return prog;
    }
  }
  err = "internal: __dbg_eval not found";
  return nullptr;
}

bool eval_compiled_in_object(object_t* ob, const program_t* ctx_prog, int ctx_idx,
                             const std::vector<std::string>& names,
                             const std::vector<svalue_t*>& slots, int frame_id,
                             const FrameRegs* orig_frame, const std::string& expr, svalue_t* out,
                             std::string& err, bool* wrote_back) {
  if (wrote_back) {
    *wrote_back = false;
  }
  if (!ob || (ob->flags & O_DESTRUCTED) || !ob->prog) {
    err = "the target object is gone";
    return false;
  }
  int runtime_index = -1;
  program_t* prog = compile_eval_program(ob, ctx_prog, ctx_idx, names, expr, &runtime_index, err);
  if (!prog) {
    return false;
  }
  if (sp + static_cast<ptrdiff_t>(slots.size()) + 16 >= end_of_stack) {
    err = "evaluation stack full";
    return false;
  }

  // Pin prog and ob across evaluation: evaluated LPC may load/destruct objects,
  // which clears eval_cache while __dbg_eval is still executing.
  program_t* active_prog = prog;
  reference_prog(active_prog, "debugger eval");
  g_session.active_eval_progs.push_back(active_prog);
  DEFER {
    g_session.active_eval_progs.pop_back();
    free_prog(&active_prog);
  };
  vm::Value ob_pin = vm::Value::addref(ob);

  bool const prev_in_eval = g_session.in_eval;
  g_session.in_eval = true;
  DEFER { g_session.in_eval = prev_in_eval; };

  save_command_giver(command_giver);
  DEFER { restore_command_giver(); };

  // Its own budget: the mud's evaluation limit. While stopped the VM's timer
  // is disarmed; from a breakpoint condition it is the running evaluation's,
  // whose remaining budget is put back afterwards; while idle it disarms.
  int64_t const outer_budget = get_eval();
  set_eval(max_eval_cost > 0 ? max_eval_cost : 1000000);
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
        result = *sp--;  // take the returned array
      },
      err);
  uint64_t restore_budget = 0;
  if (!g_session.stopped) {
    if (g_session.in_hook) {
      restore_budget = outer_budget > 0 ? static_cast<uint64_t>(outer_budget) : 1;
    } else if (outer_budget > 0) {
      restore_budget = static_cast<uint64_t>(outer_budget);
    }
  }
  set_eval(restore_budget);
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
    if (get_frame(frame_id, f2) && f2.fp_ == orig_frame->fp_ && f2.ob &&
        !(f2.ob->flags & O_DESTRUCTED)) {
      // Write back the locals the expression changed (`i = 5`). A displaced
      // compound value is kept alive like setVariable's (Session::displaced).
      for (size_t i = 0; i < slots.size(); i++) {
        svalue_t* now = &result.u.arr->item[i + 1];
        svalue_t* slot = slots[i];
        if (svalue_same_slot(now, slot)) {
          continue;
        }
        if (slot->type != T_NUMBER && slot->type != T_REAL) {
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
  if (allow_handles) {
    g_session.displaced.push_back(value);
    djson var = render_var("", &g_session.displaced.back());
    djson body = {{"result", var["value"]},
                  {"type", var["type"]},
                  {"variablesReference", var["variablesReference"]}};
    if (var.contains("indexedVariables")) {
      body["indexedVariables"] = var["indexedVariables"];
    }
    if (var.contains("namedVariables")) {
      body["namedVariables"] = var["namedVariables"];
    }
    send_event("invalidated", {{"areas", djson::array({"variables"})}});
    return body;
  }
  djson body = {{"result", preview(&value)},
                {"type", type_name(&value)},
                {"variablesReference", 0}};
  free_svalue(&value, "debugger eval");
  return body;
}

}  // namespace

void eval_cache_clear() {
  std::map<std::string, program_t*> dying;
  dying.swap(g_session.eval_cache);
  for (auto& [key, prog] : dying) {
    program_t* p = prog;
    free_prog(&p);
  }
}

bool evaluate_in_frame(int frame_id, const std::string& expr, svalue_t* out, std::string& err,
                       bool* wrote_back) {
  if (wrote_back) {
    *wrote_back = false;
  }
  FrameRegs f;
  if (!get_frame(frame_id, f)) {
    err = "no such frame";
    return false;
  }
  std::vector<std::string> names;
  std::vector<svalue_t*> slots;
  frame_slots(f, names, slots);
  return eval_compiled_in_object(f.ob, f.prog, static_cast<int>(f.entry->fr.table_index), names,
                                 slots, frame_id, &f, expr, out, err, wrote_back);
}

bool lpc_value_is_true(const svalue_t* v) { return !(v->type == T_NUMBER && v->u.number == 0); }

djson evaluate_request(const djson& args, std::string& err) {
  std::string const expr = args.contains("expression") && args["expression"].is_string()
                               ? args["expression"].get<std::string>()
                               : "";
  std::string const context =
      args.contains("context") && args["context"].is_string() ? args["context"].get<std::string>()
                                                              : "";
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
  if (!evaluate_in_frame(frame_id, expr, &value, err)) {
    return djson();
  }
  return format_eval_response(std::move(value), g_session.stopped);
}

djson evaluate_object_request(const djson& args, std::string& err) {
  if (!CONFIG_INT(__RC_DEBUGGER_EVAL__)) {
    err = "expression evaluation is disabled ('debugger eval : 0')";
    return djson();
  }
  std::string const expr = args.contains("expression") && args["expression"].is_string()
                               ? args["expression"].get<std::string>()
                               : "";
  std::string const obj_name = args.contains("object") && args["object"].is_string()
                                   ? args["object"].get<std::string>()
                                   : "";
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
  return hex_address(program_base(prog) + static_cast<uint64_t>(addr - prog->program));
}

void program_ids_forget(const program_t* prog) {
  auto& s = g_session;
  auto it = s.prog_ids.find(prog);
  if (it != s.prog_ids.end()) {
    s.id_progs.erase(it->second);
    s.prog_ids.erase(it);
  }
}

djson disassemble_request(const djson& args, std::string& err) {
  auto& s = g_session;
  std::string const ref = args.contains("memoryReference") && args["memoryReference"].is_string()
                              ? args["memoryReference"].get<std::string>()
                              : std::string();
  char* end = nullptr;
  errno = 0;
  unsigned long long const base = strtoull(ref.c_str(), &end, 16);
  if (ref.empty() || ref[0] == '-' || errno != 0 || !end || *end != '\0') {
    err = "bad memoryReference";
    return nullptr;
  }
  // Decompose before applying the signed byte offset so an offset past 0 or
  // near INT64_MAX cannot carry into the program-id bits or trigger signed UB.
  uint32_t const pid = static_cast<uint32_t>(base >> 32);
  int64_t const aoff =
      static_cast<int64_t>(base & 0xffffffffull) + static_cast<int64_t>(json_arg_int(args, "offset", 0));
  int const ioff = json_arg_int(args, "instructionOffset", 0);
  int const count = std::max(0, std::min(json_arg_int(args, "instructionCount", 0), 10000));
  auto it = s.id_progs.find(pid);
  if (it == s.id_progs.end()) {
    err = "unknown memoryReference (the program was freed or never shown)";
    return nullptr;
  }
  program_t* prog = it->second;
  uint64_t const pbase = static_cast<uint64_t>(pid) << 32;

  djson const rows = disassemble_program_rows(prog);
  int64_t const nrows = static_cast<int64_t>(rows.size());
  // The row containing the anchor: the last one starting at or before it.
  int64_t at = 0;
  for (int64_t i = 0; i < nrows; i++) {
    if (rows[i].value("a", static_cast<int64_t>(0)) > aoff) {
      break;
    }
    at = i;
  }

  djson out = djson::array();
  std::string last_file;
  int last_line = -1;
  for (int64_t k = 0; k < count; k++) {
    int64_t const i = at + ioff + k;
    if (i < 0 || i >= nrows) {
      // DAP: always return instructionCount entries; fill outside the
      // program with invalid ones at unique, ordered addresses.
      uint64_t const a = i < 0 ? pbase - static_cast<uint64_t>(-i)
                               : pbase + prog->program_size + static_cast<uint64_t>(i - nrows);
      out.push_back({{"address", hex_address(a)}, {"instruction", ""},
                     {"presentationHint", "invalid"}});
      continue;
    }
    const djson& r = rows[i];
    std::string text = r.value("m", "");
    std::string const ops = r.value("o", "");
    if (!ops.empty()) {
      text += " " + ops;
    }
    std::string bytes = r.value("x", "");
    while (!bytes.empty() && bytes.back() == ' ') {
      bytes.pop_back();
    }
    djson ins = {{"address", hex_address(pbase + r.value("a", static_cast<uint64_t>(0)))},
                 {"instructionBytes", bytes},
                 {"instruction", text}};
    if (r.contains("sym")) {
      ins["symbol"] = r["sym"];
    }
    if (r.contains("f") && r.contains("l")) {
      std::string const file = r["f"].get<std::string>();
      int const line = r["l"].get<int>();
      if (file != last_file || line != last_line) {
        std::string path = "/" + file;
        ins["location"] = {{"name", path.substr(path.rfind('/') + 1)}, {"path", path}};
        ins["line"] = line;
        last_file = file;
        last_line = line;
      }
    }
    out.push_back(std::move(ins));
  }
  return djson{{"instructions", out}};
}

}  // namespace dbg

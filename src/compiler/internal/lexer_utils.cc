/*
 * File: lexer_utils.cc
 *
 * Combines the lexer's global state and non-scanning helpers (identifier
 * hash table, the base-buffer install (lpc_lex_set_source), pushed-buffer/include
 * bookkeeping, heredoc body matching, pragma/error-context handling) with
 * the standalone-preprocessor support helpers (predefines registry,
 * include-path resolution). Originally two separate
 * files -- lex.c/lex.cc (renamed to lex_util.cc once the Flex migration in
 * lexer.l left only this residual state+helpers behind) and lexer_utils.cc --
 * merged here since both serve the same "lexer support" role. See
 * the compiler README (src/compiler/internal/README.md).
 */

#include "base/std.h"

#include <sys/stat.h>

#include "compiler/internal/lexer_utils.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/lexer_scan.h"
#include "compiler/internal/lexer_rules_pp.h"

#include <cstdio>    // for EOF
#include <fcntl.h>   // for O_RDONLY etc
#include <cstdlib>   // for exit(), FIXME
#include <cctype>    // for isspace
#include <unistd.h>  // for read(), FIXME
#include <vector>
#include <algorithm>  // for std::sort
#include <sstream>
#include <string>
#include <unordered_map>
#include <unicode/ustring.h>
#include <fmt/format.h>

#include "vm/vm.h"
#include "efuns.autogen.h"
#include "vm/internal/base/program.h"
#include "vm/internal/base/svalue.h"
#include "vm/internal/base/vm_stack.h"
#include "compiler.h"
#include "keyword.h"
#include "options.autogen.h"
#include "base/internal/file.h"

#include "compiler/internal/grammar_rules.h"
#include "grammar.autogen.h"

#include "base/internal/scratchpad.h"

#include "symbol.h"

#ifdef _WIN32
#include <io.h>
#endif

// FIXME: in master.h
extern struct object_t* master_ob;
#include "packages/core/file.h"

// The include-path master apply (init_include_path) pushes its argument
// onto the VM stack; safe_apply_master_ob pops it.
void push_malloced_string(const char* p);

#define NELEM(a) (sizeof(a) / sizeof((a)[0]))

// The `current_line` macro's fallback storage (see lexer.h): holds the
// value when no scanner/buffer is live -- loaded by end_new_file() with
// the final native value so post-compile readers see what the legacy
// global held.
int lpc_lex_line_fallback = 0;
int current_line_base;  /* number of lines from other files */
int current_line_saved; /* last line in this file where line num
                           info was saved */
int total_lines;        /* Used to compute average compiled lines/s */
const char* current_file;
int current_file_id;
static const char* main_filename = nullptr;

/* Bit flags for pragmas in effect */
int pragmas;

int num_parse_error; /* Number of errors in the parser. */
/* Warnings reported so far in this compile. yyerror() has always stopped after
 * 5, but yywarn() had no cap at all, and every report echoes its source line --
 * so one file could emit warnings without bound. See kMaxParseWarnings. */
int num_parse_warn;

lpc_predef_t* lpc_predefs = nullptr;

static void push_arena_string(ScratchString& s, int kind, void* yyscanner);

int lex_fatal;

// One level of the #include stack -- pure metadata now. The included
// file's CONTENT is a pushed Flex buffer (lpc_lex_push_string_buffer with
// LPC_BUF_INCLUDE), so the parent's resume position is kept by Flex's own
// buffer stack; what remains here is what the pop must restore for
// diagnostics and the per-file line accounting (save_file_info /
// current_line_base arithmetic). `file` is a shared string owned by the
// entry until its pop.
struct IncState {
  int line;
  const char* file;
  int file_id;
};

static std::vector<IncState> inc_stack;

/* prevent unbridled recursion */
#define MAX_INCLUDE_DEPTH 32

/* If more than this is needed, the code needs help :-) */
#define MAX_FUNCTION_DEPTH 10

static function_context_t function_context_stack[MAX_FUNCTION_DEPTH];
static int last_function_context;
function_context_t* current_function_context = nullptr;
// Every push_function_context() call is matched by exactly one
// pop_function_context() call from the grammar (one per closing `(: :)`),
// but a push past MAX_FUNCTION_DEPTH is a silent no-op (see
// push_function_context()) -- the grammar has no way to know a given push
// didn't happen. Track how many pushes were skipped so pop_function_context()
// can consume that budget first instead of walking past the real stack.
// Closing brackets reduce innermost-first, i.e. in the exact reverse order
// pushes were attempted, so the pops that correspond to failed (deepest)
// pushes always arrive before the pops that correspond to real ones.
static int failed_function_context_pushes = 0;

int arrow_efun, evaluate_efun, this_efun, to_float_efun, to_int_efun, to_buffer_efun, new_efun;

/*
 * The number of arguments stated below, are used by the compiler.
 * If min == max, then no information has to be coded about the
 * actual number of arguments. Otherwise, the actual number of arguments
 * will be stored in the byte after the instruction.
 * A maximum value of -1 means unlimited maximum value.
 *
 * If an argument has type 0 (T_INVALID) specified, then no checks will
 * be done at run time.
 *
 * The argument types are currently not checked by the compiler,
 * only by the runtime.
 */

static keyword_t reswords[] = {
#ifdef DEBUG
    {"__TREE__", L_TREE, 0},
#endif
    /* async/await (issue #1319) */
    {"acatch", L_ACATCH, 0},
#ifdef ARRAY_RESERVED_WORD
    {"array", L_ARRAY, 0},
#endif
    {"asm", 0, 0},
    {"async", L_TYPE_MODIFIER, FUNC_ASYNC},
    {"await", L_AWAIT, 0},
    {"break", L_BREAK, 0},
    {"buffer", L_BASIC_TYPE, TYPE_BUFFER},
    {"case", L_CASE, 0},
    {"catch", L_CATCH, 0},
#ifdef STRUCT_CLASS
    {"class", L_CLASS, 0},
#endif
    {"continue", L_CONTINUE, 0},
    {"default", L_DEFAULT, 0},
    {"do", L_DO, 0},
    {"efun", L_EFUN, 0},
    {"else", L_ELSE, 0},
    {"float", L_BASIC_TYPE, TYPE_REAL},
    {"for", L_FOR, 0},
    {"foreach", L_FOREACH, 0},
    {"function", L_BASIC_TYPE, TYPE_FUNCTION},
    {"if", L_IF, 0},
    {"in", L_IN, 0},
    {"inherit", L_INHERIT, 0},
    {"int", L_BASIC_TYPE, TYPE_NUMBER},
    {"mapping", L_BASIC_TYPE, TYPE_MAPPING},
    {"mixed", L_BASIC_TYPE, TYPE_ANY},
    {"new", L_NEW, 0},
    {"nomask", L_TYPE_MODIFIER, DECL_NOMASK},
#ifdef SENSIBLE_MODIFIERS
    {"nosave", L_TYPE_MODIFIER, DECL_NOSAVE},
#endif
    {"object", L_BASIC_TYPE, TYPE_OBJECT},
    {"parse_command", L_PARSE_COMMAND, 0},
    {"private", L_TYPE_MODIFIER, DECL_PRIVATE},
    {"promise", L_PROMISE, 0},
    {"protected", L_TYPE_MODIFIER, DECL_PROTECTED},
#ifdef SENSIBLE_MODIFIERS
    {"public", L_TYPE_MODIFIER, DECL_PUBLIC},
#else
    {"public", L_TYPE_MODIFIER, DECL_VISIBLE},
#endif
#ifdef REF_RESERVED_WORD
    {"ref", L_REF, 0},
#endif
    {"return", L_RETURN, 0},
    {"sscanf", L_SSCANF, 0},
#ifndef SENSIBLE_MODIFIERS
    {"static", L_TYPE_MODIFIER, DECL_NOSAVE | DECL_PROTECTED},
#endif
    {"string", L_BASIC_TYPE, TYPE_STRING},
#ifdef STRUCT_STRUCT
    {"struct", L_CLASS, 0},
#endif
    {"switch", L_SWITCH, 0},
    {"time_expression", L_TIME_EXPRESSION, 0},
    {"varargs", L_TYPE_MODIFIER, FUNC_VARARGS},
    {"void", L_BASIC_TYPE, TYPE_VOID},
    {"while", L_WHILE, 0},
};

// Used to determine valid ID chars (variable name function name etc)
#define isalunum(c) (uisalnum(c) || (c) == '_')

static ident_hash_elem_t** ident_hash_table;
static ident_hash_elem_t** ident_hash_head;
static ident_hash_elem_t** ident_hash_tail;

static ident_hash_elem_t* ident_dirty_list = nullptr;

instr_t instrs[MAX_INSTRS];

static ident_hash_elem_t* quick_alloc_ident_entry(void);

int lookup_predef(const char* name) {
  unsigned int x;

  for (x = 0; x < size_of_predefs; x++) {
    if (strcmp(name, predefs[x].word) == 0) {
      return x;
    }
  }

  return -1;
}

// Non-static: called directly from lexer.l's native $N and open-paren rules
// (Phase 6), in addition to the legacy helpers still in this file.
void lexerror(const char* s) {
  // %-quote: `s` is arbitrary compile-time text -- macro names, #error
  // payloads, include filenames -- so it must NOT be yyerror's format
  // string (a '%' in the source would be consumed as a conversion,
  // reading garbage varargs; ASan-confirmed crash on `#error %s%n`,
  // flagged by CodeQL cpp/tainted-format-string).
  yyerror("%s", s);
  lex_fatal++;
}

// Called from lexer.l's "\n" rule and the other newline-consuming actions.
// LINE counting is native now (%option yylineno: Flex counts newlines in
// matched text and through yyinput() into the current buffer's own
// counter -- see lexer.h's current_line macro); what remains here is the
// total-lines statistic and the line-boundary purge of dead expansion
// frames (see the linger policy at purge_exhausted_expansions).
static void purge_exhausted_expansions();
void lpc_lex_newline(void* /*yyscanner*/) {
  total_lines++;
  purge_exhausted_expansions();
}

typedef struct {
  const char* name;
  int value;
} pragma_t;

static pragma_t our_pragmas[] = {{"strict_types", PRAGMA_STRICT_TYPES},
                                 {"save_types", PRAGMA_SAVE_TYPES},
                                 {"warnings", PRAGMA_WARNINGS},
                                 {"optimize", PRAGMA_OPTIMIZE},
                                 {"show_error_context", PRAGMA_ERROR_CONTEXT},
                                 {nullptr, 0}};

void handle_pragma(char* str) {
  int i;
  int no_flag;

  if (!*str) {
    yywarn("Unknown #pragma, ignored.");
    return;
  }

  // Ignore trailing whitespaces
  char* p = &str[strlen(str) - 1];
  while (p >= str && iswspace(*p)) {
    *p-- = '\0';
  }
  if (!*str) {
    yywarn("Unknown #pragma, ignored.");
    return;
  }

  if (strncmp(str, "no_", 3) == 0) {
    str += 3;
    no_flag = 1;
  } else {
    no_flag = 0;
  }

  for (i = 0; our_pragmas[i].name; i++) {
    if (strcmp(our_pragmas[i].name, str) == 0) {
      if (no_flag) {
        pragmas &= ~our_pragmas[i].value;
      } else {
        pragmas |= our_pragmas[i].value;
      }
      return;
    }
  }
  yywarn("Unknown #pragma, ignored.");
}

// The scanner whose buffers feed the CURRENT compile -- the compiler is
// deliberately non-reentrant (see compiler.h), so a single slot suffices.
// Set by start_new_file(), cleared by end_new_file(); consulted by the
// error-context snippet below, whose callers (lexerror/yyerror paths)
// don't carry a scanner.
static void* active_scanner = nullptr;

void* lpc_lex_active_scanner(void) { return active_scanner; }

void lpc_lex_scanner_destroyed(void* yyscanner) {
  // Ownership discipline: whoever yylex_destroy()s a scanner clears the
  // active pointer if it was theirs. An aborted compile skips
  // end_new_file(), and current_line reads (via
  // innermost_real_buffer_index) would otherwise dereference the
  // destroyed scanner's guts on the NEXT compile -- a real ASan
  // use-after-free pinned by CompileEntry.FatalAbortThenRecompile.
  if (active_scanner == yyscanner) {
    active_scanner = nullptr;
  }
}

// Native-position logic (current_line, diagnostic snippets, the legacy
// error-context block) lives further down, built on lexer.l's raw
// buffer-introspection primitives.
// ---------------------------------------------------------------------------
// Native-position logic, built on lexer.l's raw buffer-introspection
// primitives (lpc_lex_buffer_count/lineno/extents -- the generated
// scanner's buffer types are private to that translation unit, so lexer.l
// exposes accessors and ALL policy lives here).
// ---------------------------------------------------------------------------

namespace {
// Buffer-stack indices of the LIVE include-content buffers, innermost
// last -- maintained by lpc_lex_note_buffer_push/pop and cleared with
// pushed_kind_stack. A buffer's index here is its position on Flex's
// buffer stack (base buffer = 0, so these are all >= 1).
std::vector<int> include_buffer_indices;
}  // namespace

// Index of the innermost REAL frame on the buffer stack: the top-most
// INCLUDE buffer, else the base buffer (0). Splice buffers' positions are
// synthetic; an out-of-range index (the transient window while a
// push/pop is half-done) is skipped the same way the old full-stack walk
// skipped it. -1 = no buffers.
//
// O(1) via include_buffer_indices (maintained by the buffer push/pop
// notes below) instead of walking the whole buffer stack: this sits
// behind every `current_line` read -- YY_USER_ACTION touches it per
// matched token -- and a deep macro chain stacks one splice buffer per
// nesting level, so the walk made every token O(live depth) and a
// 60000-deep chain effectively hung the compile.
static int innermost_real_buffer_index(void* yyscanner) {
  int count = lpc_lex_buffer_count(yyscanner);
  if (count <= 0) {
    return -1;
  }
  for (auto it = include_buffer_indices.rbegin(); it != include_buffer_indices.rend(); ++it) {
    const int i = *it;
    if (i < count && lpc_lex_buffer_lineno(yyscanner, i) != nullptr) {
      return i;
    }
  }
  return 0;
}

// The storage behind the `current_line` macro (lexer.h): a reference to the
// innermost real frame's native line counter, falling back to
// lpc_lex_line_fallback when no scanner or buffer is live.
// Look ahead k bytes (0 = the next one) WITHOUT consuming anything, walking
// down the buffer stack exactly as lpc_lex_getc() walks it when a splice
// drains -- but without popping, since a peek must leave the input alone.
//
// This exists so the raw readers can classify a construct before consuming
// it. Deciding whether a "'" opens a character literal takes several bytes
// of lookahead ('\101', '\x41'), and an earlier version of this did it by
// reading those bytes and pushing them back into a private buffer. That
// buffer could still hold bytes when the reader stopped -- at the ')' that
// ends an argument list, at the newline that ends a directive -- and those
// bytes were then gone from the input for good ("int x" scanned as "nt x").
// Nothing here is ever removed from the stream before it is classified, so
// there is nothing that can be left behind.
//
// The top buffer's next byte lives in `held`: Flex writes a NUL over it at
// the current position and keeps the original there. Lower buffers had
// theirs written back when they were switched away from, so they read
// straight out of the buffer.
int lpc_lex_peek(void* yyscanner, int k) {
  int count = lpc_lex_buffer_count(yyscanner);
  for (int i = count - 1; i >= 0 && k >= 0; --i) {
    const char* base = nullptr;
    const char* limit = nullptr;
    const char* pos = nullptr;
    char held = 0;
    if (!lpc_lex_buffer_extents(yyscanner, i, &base, &limit, &pos, &held)) {
      continue;
    }
    ptrdiff_t avail = limit - pos;
    if (avail <= 0) {
      continue;  // drained: lpc_lex_getc() would pop it and read the parent
    }
    if (k < avail) {
      bool const is_top = (i == count - 1);
      char c = (is_top && k == 0) ? (held != 0 ? held : *pos) : pos[k];
      return static_cast<unsigned char>(c);
    }
    k -= static_cast<int>(avail);
  }
  return 0;
}

int& lpc_lex_current_line_ref(void) {
  void* yyscanner = active_scanner;
  if (yyscanner == nullptr) {
    return lpc_lex_line_fallback;
  }
  int idx = innermost_real_buffer_index(yyscanner);
  if (idx < 0) {
    return lpc_lex_line_fallback;
  }
  int* lineno = lpc_lex_buffer_lineno(yyscanner, idx);
  return lineno != nullptr ? *lineno : lpc_lex_line_fallback;
}

// The current physical line's text in the innermost real frame -- the
// same frame `current_line` reads, so Diagnostic line/column/snippet stay
// mutually consistent: while a splice is scanning, this is the INVOCATION
// line in the real file. Bounded by what's still resident in that buffer
// (bulk chunks for the base buffer, the whole file for an include).
std::string lpc_lex_current_source_line(void) {
  if (active_scanner == nullptr) {
    return "";
  }
  int idx = innermost_real_buffer_index(active_scanner);
  if (idx < 0) {
    return "";
  }
  const char* base;
  const char* limit;
  const char* pos;
  char held;
  if (!lpc_lex_buffer_extents(active_scanner, idx, &base, &limit, &pos, &held)) {
    return "";
  }
  // Treat a NUL as a line boundary alongside '\n': flex's yyinput() NULs
  // every byte it consumes ("preserve yytext" semantics), so the newline
  // that terminated a preceding directive line -- consumed via yyinput()
  // -- survives only as a NUL residue. (Raw reads leave the same residue
  // mid-line in rarer cases -- a macro's collected arguments -- where
  // this yields a left-truncated snippet; acceptable.)
  const char* start = pos;
  while (start > base && start[-1] != '\n' && start[-1] != '\0') {
    start--;
  }
  std::string content(start, static_cast<size_t>(pos - start));
  if (pos < limit) {
    // The byte AT the live scan position may be the held-out NUL; resolve
    // it BEFORE deciding whether the line continues -- if the held char
    // is the line's newline, the line ends exactly here (walking on and
    // substituting later would splice the next line into the snippet).
    char c0 = *pos;
    if (held != 0 && c0 == '\0') {
      c0 = held;
    }
    if (c0 != '\n' && c0 != '\0') {
      content += c0;
      for (const char* q = pos + 1; q < limit && *q != '\n' && *q != '\0'; ++q) {
        content += *q;
      }
    }
  }
  // Strip a trailing CR (CRLF sources) but preserve leading whitespace:
  // the caret column must align with the text as printed.
  if (!content.empty() && content.back() == '\r') {
    content.pop_back();
  }
  return content;
}

// Legacy " snippet + caret at scan position" block for prepare_logs()'s
// runtime path (apply.cc trace warnings). Reads the CURRENT buffer, like
// the old ring version read around outp.
std::string lpc_lex_error_context_block(void) {
  if (active_scanner == nullptr) {
    return "";
  }
  int count = lpc_lex_buffer_count(active_scanner);
  if (count <= 0) {
    return "";
  }
  const char* base;
  const char* limit;
  const char* pos;
  char held;
  if (!lpc_lex_buffer_extents(active_scanner, count - 1, &base, &limit, &pos, &held)) {
    return "";
  }
  const char* start = pos;
  while (start > base && start[-1] != '\n' && start[-1] != '\0') {
    start--;
  }
  const char* end = pos;
  while (end < limit && *end != '\n' && (*end != '\0' || end == pos)) {
    end++;
  }
  auto size = end - start;
  if (size <= 0) {
    return "";
  }
  bool truncated = false;
  if (size > 120) {
    size = 117;
    truncated = true;
  }
  std::string content(start, static_cast<size_t>(size));
  if (held != 0 && pos >= start && pos < start + size && content[pos - start] == '\0') {
    content[pos - start] = held;
  }
  if (truncated) content += "...";
  // Trim like the legacy ring version did (leading indentation dropped).
  size_t first = content.find_first_not_of(" \t\r");
  size_t last = content.find_last_not_of(" \t\r");
  content = (first == std::string::npos) ? "" : content.substr(first, last - first + 1);
  if (content.empty()) {
    return "";
  }
  std::string block = "  " + content + "\n";
  block += "  " + std::string(truncated ? content.size() : static_cast<size_t>(pos - start), ' ') +
           "^\n";
  return block;
}

std::vector<std::string> prepare_logs(const char* error_file, int line, const char* what, int flag,
                                      bool include_error_context) {
  std::vector<std::string> logs;
  logs.emplace_back(fmt::format(FMT_STRING("/{}:{}: {}: {}\n"), error_file, line,
                                flag ? "warning" : "error", what));

  if (include_error_context) {
    std::string block = lpc_lex_error_context_block();
    if (!block.empty()) {
      logs.emplace_back(std::move(block));
    }
  }

  return logs;
}

void push_function_context() {
  function_context_t* fc;
  parse_node_t* node;

  if (last_function_context == MAX_FUNCTION_DEPTH - 1) {
    lexerror("Function pointers nested too deep.");
    ++failed_function_context_pushes;
    return;
  }
  fc = &function_context_stack[++last_function_context];
  fc->num_parameters = 0;
  fc->num_locals = 0;
  node = new_node_no_line();
  node->l.expr = node;
  node->r.expr = nullptr;
  node->kind = 0;
  fc->values_list = node;
  fc->bindable = 0;
  fc->entry_num_locals = max_num_locals;
  fc->parent = current_function_context;
  fc->saved_keep_errors = context & KEEP_ERRORS_CONTEXT;
  context &= ~KEEP_ERRORS_CONTEXT;

  current_function_context = fc;
}

void pop_function_context() {
  // Closing brackets past the depth cap reduce first (innermost-first) and
  // correspond to pushes that silently no-op'd -- consume that budget
  // before touching the real stack, so the pop that actually matches the
  // deepest SUCCESSFUL push is the first one to walk current_function_context.
  if (failed_function_context_pushes > 0) {
    --failed_function_context_pushes;
    return;
  }
  context = (context & ~KEEP_ERRORS_CONTEXT) | current_function_context->saved_keep_errors;
  current_function_context = current_function_context->parent;
  last_function_context--;
}

// Resolves the identifier lexer.l's identifier rule just matched to a
// token: macro expansion (rescan-driven, below), reserved word, known
// defined name, or a fresh L_IDENTIFIER. (The old "(: name" lookahead
// duties moved into the grammar with 9.2.)
// ---------------------------------------------------------------------------
// Pushed-buffer bookkeeping. The kind stack below runs parallel to Flex's
// pushed-buffer stack (see lexer.h's LpcPushedBufferKind): EXPANSION pops
// own the innermost live provenance frame ("during expansion of macro
// 'F' ..." diagnostics); INCLUDE pops restore current_file/current_line
// and close the per-file line accounting; PLAIN pops (probed-but-unused
// bytes, heredoc array synthesis, "(:" re-splices) need nothing.
// ---------------------------------------------------------------------------

namespace {
struct ExpansionFrame {
  // Arena strings: frames are per-compile transients (cleared in
  // start_new_file before the next compile touches the arena; their text
  // is COPIED into Diagnostic std::strings at capture time).
  ScratchString name;
  ScratchString def_file;
  int def_line;
  int invocation_line;    // real-file line of the macro USE
  int invocation_column;  // 1-based start column of the name token
  bool live;              // false once its buffer popped; lingers until a line boundary
};
std::vector<ExpansionFrame> expansion_frames;

// Indices (into expansion_frames) of the LIVE frames, innermost last.
// Lets a buffer pop mark its frame dead in O(1) instead of scanning past
// however many dead frames linger on the current line, and makes the
// depth cap count actual nesting depth rather than frames-per-line
// (sequential macro uses on one line used to trip "nested too deep").
// Frame indices stay valid for a live frame's whole life: frames are only
// removed by the dead-tail purge (which never reaches past a live frame)
// or cleared wholesale between compiles.
std::vector<size_t> live_expansion_stack;

// Names of the live frames with multiplicity: the self-reference guard
// lookup, O(1) per identifier instead of a scan over every live frame
// (quadratic over a deep chain). Keyed by std::string, not views into
// the frames -- ScratchString's SSO means frame reallocation moves short
// names. Entries are erased at count 0, so presence == guarded.
std::unordered_map<std::string, int> live_guard_counts;

// Parallel to the stack of pushed buffers: LpcPushedBufferKind values.
std::vector<char> pushed_kind_stack;

// True while an aborted or reset compile force-pops its leftover buffers:
// those pops are cleanup, not a file reaching its end, so they must not
// report the file's unclosed conditionals.
bool unwinding_buffers = false;

struct UnwindingBuffersScope {
  bool const outer = unwinding_buffers;  // nests: restore, don't clear
  UnwindingBuffersScope() { unwinding_buffers = true; }
  ~UnwindingBuffersScope() { unwinding_buffers = outer; }
};
}  // namespace

static void pop_include_state(int ending_line);

int lpc_lex_pushed_depth(void) { return static_cast<int>(pushed_kind_stack.size()); }

int lpc_lex_buffer_kind_at(int i) {
  if (i < 0 || i >= static_cast<int>(pushed_kind_stack.size())) return -1;
  return pushed_kind_stack[static_cast<size_t>(i)];
}

int lpc_lex_top_buffer_kind(void) {
  return pushed_kind_stack.empty() ? -1 : pushed_kind_stack.back();
}

void lpc_lex_note_buffer_push(int kind) {
  pushed_kind_stack.push_back(static_cast<char>(kind));
  if (kind == LPC_BUF_INCLUDE) {
    // The note runs after the flex push, so the new buffer's stack index
    // is exactly the pushed count (base buffer = 0).
    include_buffer_indices.push_back(static_cast<int>(pushed_kind_stack.size()));
  }
}

void lpc_lex_note_buffer_pop(int ending_lineno) {
  if (pushed_kind_stack.empty()) return;
  char kind = pushed_kind_stack.back();
  pushed_kind_stack.pop_back();
  if (kind == LPC_BUF_EXPANSION) {
    // Mark the innermost live frame dead -- frames and expansion buffers
    // nest LIFO, so it is this buffer's frame. (Empty-guarded for the
    // leftover-buffer unwind in start_new_file, which clears the frame
    // bookkeeping before lpc_lex_reset pops an aborted compile's stack.)
    if (!live_expansion_stack.empty()) {
      ExpansionFrame& f = expansion_frames[live_expansion_stack.back()];
      live_expansion_stack.pop_back();
      f.live = false;
      auto it = live_guard_counts.find(std::string(f.name.data(), f.name.size()));
      if (it != live_guard_counts.end() && --it->second == 0) {
        live_guard_counts.erase(it);
      }
    }
  } else if (kind == LPC_BUF_INCLUDE) {
    if (!unwinding_buffers) {
      // The included file genuinely ran dry. Checked before
      // pop_include_state so the diagnostic still names that file.
      lpc_lex_close_file_conditionals();
    }
    if (!include_buffer_indices.empty()) {
      include_buffer_indices.pop_back();
    }
    pop_include_state(ending_lineno);
  }
}

// True when `name` is the guard of a LIVE expansion buffer: rescanning a
// macro's own name anywhere within its expansion (including nested
// expansions pushed on top) resolves it as a plain identifier -- the
// buffer-lifetime self-reference guard that supersedes the old
// per-occurrence blue paint. Dead (lingering, diagnostics-only) frames
// deliberately do NOT guard.
static bool lpc_lex_name_guarded(std::string_view name) {
  if (live_guard_counts.empty()) return false;
  return live_guard_counts.find(std::string(name)) != live_guard_counts.end();
}

// Pushes a frame for an expansion buffer about to be pushed. Zero-length
// expansions push nothing (no buffer, no frame). The invocation position
// (the macro USE, clang's "expansion location") is the live real-frame
// line plus the name token's start column, snapshotted by YY_USER_ACTION
// when the identifier matched (argument collection in between doesn't
// disturb it -- raw reads run no user action).
static void push_expansion_frame(std::string_view name, const PpMacro& m, int invocation_column) {
  live_expansion_stack.push_back(expansion_frames.size());
  ++live_guard_counts[std::string(name)];
  expansion_frames.push_back(ExpansionFrame{ScratchString(name),
                                            ScratchString(std::string_view(m.def_file)), m.def_line,
                                            current_line, invocation_column, true});
}

// Dead frames deliberately LINGER instead of vanishing at their buffer's
// pop: a token's bytes are all consumed before its rule action (or the
// parser's action on its lookahead) runs, so an error on a splice's final
// token would otherwise fire with its frame already gone (found by
// Diagnostics.ExpansionChainNote: a one-token expansion body lost its
// note every time). Splices never contain newlines (folded at #define,
// argument newlines collapsed), so the newline ending the line is the
// natural hard boundary where dead frames are purged (see
// lpc_lex_yy_input) -- provenance granularity within the line, exactly
// like current_line itself.
static void purge_exhausted_expansions() {
  while (!expansion_frames.empty() && !expansion_frames.back().live) {
    expansion_frames.pop_back();
  }
}

std::vector<LpcExpansionSite> lpc_lex_expansion_chain(void) {
  // Deep chains (the nesting cap is 65535) must not turn one diagnostic
  // into tens of thousands of "expanded from" notes: keep the innermost
  // and outermost few sites and elide the middle with a marker entry
  // (def_line -1; the renderer prints its name as a plain note). The
  // OUTERMOST site must stay the vector's LAST element -- column
  // attribution reads chain.back().
  constexpr size_t kChainKeepEachEnd = 16;
  const size_t total = expansion_frames.size();
  std::vector<LpcExpansionSite> out;
  size_t emitted = 0;
  for (auto it = expansion_frames.rbegin(); it != expansion_frames.rend(); ++it, ++emitted) {
    if (total > (2 * kChainKeepEachEnd) && emitted == kChainKeepEachEnd) {
      const size_t elided = total - (2 * kChainKeepEachEnd);
      out.push_back(LpcExpansionSite{
          "(" + std::to_string(elided) + " deeper macro expansions elided)", std::string(), -1,
          it->invocation_line, it->invocation_column});
      std::advance(it, static_cast<ptrdiff_t>(elided) - 1);
      emitted += elided - 1;
      continue;
    }
    // Diagnostic capture: copy the arena frame text into the persistent
    // std::string site (diags outlive the compile/arena).
    out.push_back(LpcExpansionSite{std::string(it->name.data(), it->name.size()),
                                   std::string(it->def_file.data(), it->def_file.size()),
                                   it->def_line, it->invocation_line, it->invocation_column});
  }
  return out;
}

int lpc_lex_include_depth(void) { return static_cast<int>(inc_stack.size()); }

std::vector<std::pair<std::string, int>> lpc_lex_include_stack(void) {
  std::vector<std::pair<std::string, int>> out;
  for (auto it = inc_stack.rbegin(); it != inc_stack.rend(); ++it) {
    // The entry's line was saved AFTER the #include line's terminating
    // newline was consumed (see lpc_lex_handle_include's preconditions),
    // so the directive itself sits one line earlier.
    out.emplace_back(it->file != nullptr ? it->file : "?", it->line - 1);
  }
  return out;
}

// The bookkeeping half of an #include buffer's pop (the buffer itself is
// popped by lpc_lex_pop_pushed_buffer's yypop_buffer_state): restore the
// including file's identity and close this file's line accounting --
// verbatim the arithmetic of the legacy ring-based include pop, minus the
// ring/stream restoration that Flex's buffer stack now does for free.
static void pop_include_state(int ending_line) {
  if (inc_stack.empty()) return;
  IncState p = inc_stack.back();
  inc_stack.pop_back();

  save_file_info(current_file_id, ending_line - current_line_saved);
  current_line_saved = p.line - 1;
  /* add the lines from this file, and readjust to be relative
     to the file we're returning to */
  current_line_base += ending_line - current_line_saved;
  free_string(current_file);

  current_file = p.file;
  current_file_id = p.file_id;
  // No current_line restore: the parent buffer's native counter froze at
  // p.line when the include was pushed and resumes by itself.
}

// Returns the resolved token, or LPC_TOKEN_RESCAN after consuming a
// macro reference (expansion pushed as a buffer, no token produced --
// the identifier rule falls through and its yylex() frame keeps
// scanning). The YYLTYPE parameter is kept for signature parallelism
// with the other lexer.l helpers; nothing here writes locations.
int lpc_lex_resolve_identifier(union YYSTYPE* yylval_param, struct YYLTYPE* /*yylloc_param*/,
                               void* yyscanner) {
  compiler_context_t* yyextra = reinterpret_cast<compiler_context_t*>(yyget_extra(yyscanner));
  // Copy yytext up front, before ANY lpc_lex_getc(): a getc can pop the
  // splice buffer that yytext points into (freeing it), so every later
  // use of the identifier's spelling must go through this copy.
  const ScratchString text(yyget_text(yyscanner));
  if (g_compile.pp_active && !yyextra->suppress_expansion && !lpc_lex_name_guarded(text)) {
    // (A name guarded by a live expansion buffer resolves as a plain
    // identifier -- self-reference termination, C-preprocessor style.)
    const PpMacro* found = pp_find_macro(std::string_view(text.data(), text.size()));
    if (found != nullptr) {
      const PpMacro& m = *found;
      if (live_expansion_stack.size() >= kLpcMaxExpansionNesting) {
        lexerror("Macro expansion nested too deep");
      } else if (!m.is_function_like) {
        // __LINE__ expands from the live scan position; __FILE__/__DIR__
        // from the object being compiled (see lpc_lex_builtin_macro).
        // Any other object-like macro pushes its RAW body as a fresh Flex
        // buffer -- nested macro references are resolved when the rescan
        // reaches them, right here, one buffer per level (no textual
        // pre-expansion pass). The frame pushed alongside doubles as the
        // self-reference guard for the buffer's lifetime.
        //
        // A buffer push is safe here (an earlier attempt was reverted,
        // see this file's git history): a bare reference to a
        // function-like macro can end a body with its "(args)" following
        // in the PARENT input (`#define APPLY F` + `APPLY(3)`), and the
        // argument collector reads through lpc_lex_getc(), which drains
        // the expansion buffer and pops through to the parent.
        ScratchString expanded;
        bool is_builtin = lpc_lex_builtin_macro(text, &expanded);
        if (!is_builtin) {
          expanded.assign(m.body.data(), m.body.size());
        }

        if (!expanded.empty()) {
          if (!is_builtin) {
            push_expansion_frame(text, m, yyextra->token_start_column + 1);
          }
          push_arena_string(expanded, /*is_expansion=*/!is_builtin, yyscanner);
        }
        // No token produced: the identifier rule falls through and this
        // yylex() frame keeps scanning the pushed body (or the parent
        // input, for an empty expansion). Iterative on purpose -- a
        // recursive yylex() here would burn one C-stack frame per nesting
        // level and cap chains at a few thousand.
        return LPC_TOKEN_RESCAN;
      } else {
        int saved_total = total_lines;
        // Characters are read THROUGH Flex (lpc_lex_getc: its buffer,
        // in-memory buffers) rather than from raw `outp` -- no rewind/flush
        // choreography, no desync with the DFA's prefetch, and a splice
        // buffer ending mid-collection is popped through transparently.
        // Every probed byte is recorded for the no-parenthesis restore
        // below, which pushes the text back as a fresh splice buffer
        // rather than rewinding a pointer (a saved outp would dangle
        // across a refill_buffer() memmove -- a latent corruption in the
        // old raw-read version).
        ScratchString consumed_text;

        // Everything pulled from the stream is recorded for the
        // no-parenthesis restore below, which pushes the text back as a
        // fresh splice buffer rather than rewinding a pointer (a saved outp
        // would dangle across a refill_buffer() memmove -- a latent
        // corruption in the old raw-read version). `unit` collects one
        // lexical unit's raw spelling for the classifier.
        struct ArgSrc {
          void* yyscanner;
          ScratchString* consumed;
          ScratchString unit;

          int peek(int k) const { return lpc_lex_peek(yyscanner, k); }
          void advance() {
            int gc = lpc_lex_getc(yyscanner);
            if (gc > 0) keep(gc);
          }
          void keep(int c) {
            unit += static_cast<char>(c);
            *consumed += static_cast<char>(c);
          }
        };
        ArgSrc src{yyscanner, &consumed_text, ScratchString()};

        // Strings, character literals and comments are recognised by the
        // shared classifier (lexer_scan.h) rather than by a private copy of
        // those rules: this reader used to have its own, and it disagreed
        // with the DFA about an apostrophe -- one in a comment inside an
        // argument list opened a character literal that ran to end of file
        // (#1362). Line counting stays here, because only this caller knows
        // which of the bytes it consumes will be handed back to be counted
        // again (current_line is native; see the restore below).
        auto next_unit = [&]() -> lpc_lex::UnitInfo {
          src.unit.clear();
          return lpc_lex::scan_one_unit(src);
        };

        char c = '\0';
        for (;;) {
          lpc_lex::UnitInfo u = next_unit();
          total_lines += u.newlines;  // line counting itself is native (yyinput)
          if (u.unit == lpc_lex::Unit::kEof) {
            c = '\0';
            break;
          }
          if (u.unit == lpc_lex::Unit::kBlockComment || u.unit == lpc_lex::Unit::kLineComment) {
            // A comment sits where whitespace may: MES /* why */ (x) is an
            // invocation. On end of file inside one, fall through to the
            // no-parenthesis path, which restores the text and lets the
            // ordinary scan report the unterminated comment.
            if (u.unterminated) {
              c = '\0';
              break;
            }
            continue;
          }
          char first = src.unit.empty() ? '\0' : src.unit[0];
          if (u.unit == lpc_lex::Unit::kOrdinary &&
              (first == ' ' || first == '\t' || first == '\n' || first == '\r')) {
            continue;
          }
          c = first;
          break;
        }

        if (c == '(') {
          ScratchVector<ScratchString> args;
          ScratchString arg;
          int depth = 0;
          for (;;) {
            lpc_lex::UnitInfo u = next_unit();
            total_lines += u.newlines;  // line counting itself is native
            if (u.unit == lpc_lex::Unit::kEof) {
              lexerror("End of file in macro arguments");
              break;
            }
            if (u.unit == lpc_lex::Unit::kBlockComment || u.unit == lpc_lex::Unit::kLineComment) {
              if (u.unterminated) {
                lexerror("End of file in a comment");
                break;
              }
              // A comment is whitespace, and one space of it (C, and what
              // the driver already does for a comment inside a macro BODY).
              arg += ' ';
              continue;
            }
            if (u.unit != lpc_lex::Unit::kOrdinary) {
              // A string, template or character literal: raw spelling, which
              // cannot be altered and inside which nothing is punctuation.
              if (u.unterminated) {
                lexerror("End of file in macro arguments");
                break;
              }
              arg += src.unit;
              continue;
            }
            char ch = src.unit[0];
            if (ch == '(') {
              depth++;
              arg += ch;
            } else if (ch == ')') {
              if (depth == 0) {
                args.emplace_back(trim(arg));
                break;
              }
              depth--;
              arg += ch;
            } else if (ch == ',' && depth == 0) {
              args.emplace_back(trim(arg));
              arg.clear();
            } else {
              // A raw newline in an argument was already counted above --
              // but a copy of this text may be spliced back and rescanned,
              // where lexer.l's \n rule would count it AGAIN (found as a
              // real __LINE__ drift by MultiLineMacroArgKeepsLineCount).
              // Collapse it to a space here: the count stays with the
              // consumption (right, because an UNUSED parameter's text
              // never reappears at all), and splices carry no newlines.
              // Text inside a literal is kept verbatim by the branch above
              // -- a string's bytes can't be altered; a raw newline inside
              // a quoted macro argument still double-counts, an accepted
              // pathological corner.
              arg += (ch == '\n') ? ' ' : ch;
            }
          }

          // C argument semantics: # and ## operands receive the RAW
          // argument spelling; every other parameter reference receives
          // the argument's complete macro expansion (pre-expanded here
          // textually -- the one sanctioned textual-expansion use left,
          // exactly C's "arguments are fully expanded first" step; it is
          // what lets SECOND(1, SECOND(2, 3))'s inner SECOND expand even
          // while the outer SECOND's buffer guards the name).
          ScratchVector<ScratchString> expanded_args;
          expanded_args.reserve(args.size());
          for (const auto& a : args) {
            expanded_args.push_back(lpc_lex_expand_string(a));
          }
          ScratchString expanded = substitute(m.body, m.params, args, &expanded_args);

          if (!expanded.empty()) {
            push_expansion_frame(text, m, yyextra->token_start_column + 1);
            push_arena_string(expanded, /*is_expansion=*/1, yyscanner);
          }
          // See the object-like branch: no token, scanning continues in
          // the caller's own yylex() frame.
          return LPC_TOKEN_RESCAN;
        } else {
          // No '(' follows: not an invocation. Put every probed byte back
          // (see consumed_text's comment) and let the identifier resolve
          // as a plain symbol; the pushed-back bytes are scanned next.
          //
          // Only total_lines is rewound. current_line is the CURRENT
          // BUFFER's yylineno (lexer.h), which yyinput() already advanced
          // for every newline probed above -- and the pushed-back copy is
          // scanned as its own buffer, whose count is discarded when it
          // pops, so a rewind here loses those lines outright and every
          // __LINE__, diagnostic and traceback below this point is short by
          // that many. total_lines is a plain global with no such per-buffer
          // reset, so the rescan really does re-add its share.
          total_lines = saved_total;
          if (!consumed_text.empty()) {
            push_arena_string(consumed_text, /*is_expansion=*/0, yyscanner);
          }
        }
      }
    }
  }

  ident_hash_elem_t* ihe;
  if ((ihe = lookup_ident(text.c_str()))) {
    if (ihe->token & IHE_RESWORD) {
      yylval_param->number = ihe->sem_value;
      return ihe->token & TOKEN_MASK;
    }
    yylval_param->ihe = ihe;
    return L_DEFINED_NAME;
  }
  yylval_param->string = scratch_new_string(std::string_view(text));
  return L_IDENTIFIER;
}

// Called from lexer.l's SC_HEREDOC_TERM rules once the "@"/"@@" prefix and
// the terminator identifier have already been recognized natively (the
// terminator is supplied by the LPC source at compile time, so matching
// the *body* against it can't be a static Flex pattern). The body is read
// line-by-line THROUGH Flex via lpc_lex_getc() -- no raw `outp` access,
// no rewind/flush choreography at the call sites. Handles both forms:
// "@TERM ... TERM" (one string token, built directly) and
// "@@TERM ... TERM" (an array of line strings: splices `({ ... })` and
// splices `"l1", "l2", })` for normal rescanning -- Robocoder's "@@"
// block). On a recoverable error (bad UTF-8, oversized block), lexerror()
// just logs and returns; those paths -- and the "@@" splice hand-off --
// produce NO token and return LPC_TOKEN_RESCAN so the heredoc rule's
// action falls through and its own yylex() frame keeps scanning. (They
// used to `return yylex()` recursively: error reporting stops after a
// few parse errors but scanning does NOT, so a crafted file of
// back-to-back malformed heredocs nested one C-stack frame per block.)
// The shared tail of lexer.l's two heredoc-start rules (newline-terminated
// and content-follows forms): validate the accumulated terminator and
// hand off to the body reader. On an empty terminator, reports and
// resumes the top-level scan.
int lpc_lex_start_heredoc(union YYSTYPE* yylval_param, struct YYLTYPE* yylloc_param,
                          void* yyscanner) {
  compiler_context_t* ctx = yyget_extra(yyscanner);
  if (ctx->heredoc_terminator.empty()) {
    lexerror("Illegal terminator");
    return LPC_TOKEN_RESCAN;
  }
  return parseHeredoc(ctx->heredoc_terminator.c_str(), ctx->heredoc_is_array, yylval_param,
                      yylloc_param, yyscanner);
}

int parseHeredoc(const char* terminator, int is_array, union YYSTYPE* yylval_param,
                 struct YYLTYPE* yylloc_param, void* yyscanner) {
  const size_t termlen = strlen(terminator);
  // Legacy capacity: NUMCHUNKS chunks of MAXCHUNK bytes == DEFMAX total.
  const size_t max_block = DEFMAX;

  ScratchString text;                  // text form: raw body, newlines included
  ScratchVector<ScratchString> lines;  // array form: raw body lines
  size_t total = 0;

  for (;;) {
    // One physical line; trailing CR stripped (CRLF input).
    ScratchString line;
    int c;
    while ((c = lpc_lex_getc(yyscanner)) > 0 && c != '\n') {
      line += static_cast<char>(c);
    }
    bool saw_newline = (c == '\n');
    if (!line.empty() && line.back() == '\r') {
      line.pop_back();
    }

    // Terminator line? Matches the legacy check: the line starts with the
    // terminator and the next character is not part of a longer
    // identifier (so "ENDING" does not close "END").
    if (line.size() >= termlen && line.compare(0, termlen, terminator) == 0 &&
        (line.size() == termlen ||
         (!uisalnum(static_cast<unsigned char>(line[termlen])) && line[termlen] != '_'))) {
      if (line.size() == termlen) {
        // Lone terminator: its line is fully consumed here (and its
        // newline already counted natively at the lpc_lex_getc read).
      } else {
        // Trailing content after the terminator: push it (and the line's
        // newline, which is then counted at rescan) back for normal
        // scanning.
        ScratchString rest = line.substr(termlen);
        if (saw_newline) {
          rest += '\n';
        }
        push_arena_string(rest, 0, yyscanner);
      }
      break;
    }

    if (c <= 0) {
      lexerror(is_array ? "End of file in array block" : "End of file in text block");
      return YYEOF;
    }

    // Body-line newlines are counted natively at the lpc_lex_getc reads.
    total += line.size() + 1;
    if (total > max_block) {
      if (is_array) {
        lexerror("Array block exceeded maximum length");
        return YYerror;
      }
      lexerror("Text block exceeded maximum length");
      return LPC_TOKEN_RESCAN;
    }

    if (is_array) {
      lines.push_back(std::move(line));
    } else {
      text += line;
      text += '\n';
    }
  }

  if (is_array) {
    // Splice the whole array literal -- `({ "l1", "l2", })` with '"' and
    // '\\' escaped -- for normal rescanning ('(' and '{' are ordinary
    // tokens the grammar pairs, since 9.1). Element separators
    // deliberately carry no newline: each body line was already counted
    // above, so the splice must not make the rescan count those lines
    // again.
    ScratchString splice("({ ");
    splice.reserve(total + lines.size() * 4 + 6);
    for (const auto& l : lines) {
      splice += '"';
      for (char ch : l) {
        if (ch == '"' || ch == '\\') {
          splice += '\\';
        }
        splice += ch;
      }
      splice += "\", ";
    }
    splice += "})";
    if (splice.size() >= DEFMAX - 10) {
      lexerror("Array block exceeded maximum length");
      return YYerror;
    }
    push_arena_string(splice, 0, yyscanner);
    return LPC_TOKEN_RESCAN;
  }

  if (!u8_validate(text.c_str())) {
    lexerror("Bad UTF-8 string in string block");
    return LPC_TOKEN_RESCAN;
  }
  yylval_param->string = scratch_new_string(std::string_view(text));
  return L_STRING;
}

// Shared "illegal character" fallback: reports (in DEBUG builds) and
// returns the same placeholder token the original inline `badlex:` label
// did. Called both from yylex_inner()'s remaining catch-all default case
// and from lexer.l-triggered helpers whose own lookahead determined the
// input isn't well-formed (e.g. a '#' not at the start of a line).
int lpc_lex_badlex(unsigned char c, void* yyscanner) {
  // Reported UNCONDITIONALLY: the legacy version gated this behind
  // #ifdef DEBUG and silently substituted ' ' in release builds, hiding
  // real input corruption from users -- and making every diagnostic test
  // that provokes an illegal character pass only in Debug builds (found
  // when a local RelWithDebInfo run failed seven of them).
  char buff[100];

  if (isprint(c)) {
    sprintf(buff, "Illegal character '%c' (0x%02x)", static_cast<char>(c),
            static_cast<unsigned>(c));
  } else {
    sprintf(buff, "Illegal character 0x%02x", static_cast<unsigned>(c));
  }
  yyerror(yyscanner, buff);
  return ' ';
}

// Called from lexer.l's <<EOF>> rule, only at genuine end of the top-level
// file (include buffers pop in the <<EOF>> rule itself before this is
// ever reached). Returns -1, the compile loop's end-of-tokens signal.
int parseMainEof(union YYSTYPE* yylval_param, void* yyscanner) {
  if (g_compile.pp_active && !g_compile.conds.empty()) {
    // Name the outermost level left open, as the end of an #include does.
    yyerror("Missing #endif (for the conditional opened at line %d)", g_compile.conds.front().line);
    // Recover the session: leaving the conditional stack non-empty would
    // make lpc_lex_emitting() false forever, silently skipping ALL input
    // of any later chunk fed through the same (e.g. REPL) session.
    g_compile.conds.clear();
  }
  return -1;
}

void end_new_file() {
  // Freeze the final line value into the macro's fallback storage before
  // the active-scanner slot clears (post-compile readers -- fatal()'s
  // "during compilation of" note, test harnesses -- expect the legacy
  // global's last-value semantics).
  lpc_lex_line_fallback = current_line;
  // An aborted compile can leave include metadata stacked (the matching
  // Flex buffers are torn down by lpc_lex_reset / yylex_destroy); unwind
  // it so current_file ends up back at the main file's identity.
  while (!inc_stack.empty()) {
    free_string(current_file);
    current_file = inc_stack.back().file;
    current_file_id = inc_stack.back().file_id;
    inc_stack.pop_back();
  }
  if (main_filename) {
    free_string(const_cast<char*>(main_filename));
    main_filename = nullptr;
  }
  active_scanner = nullptr;
}

// Read fd's entire content straight into an arena block shaped for
// in-place scanning: room reserved for a trailing-newline fixup plus the
// two yy_scan_buffer sentinels. Returns the block and its body length
// (newline applied, sentinels written); {nullptr,0} on read error.
// Push an arena ScratchString's contents as a splice buffer, in place
// when its bytes actually live on the arena. THE SSO TRAP (ASan-caught):
// a short basic_string keeps its bytes INSIDE the object -- for a stack
// local that memory dies at return, so scanning it in place is
// stack-use-after-return. Detect SSO portably (data() inside the object)
// and fall back to the copying push for those few bytes.
static void push_arena_string(ScratchString& s, int kind, void* yyscanner) {
  s += '\0';
  s += '\0';
  const void* d = s.data();
  bool sso = d >= static_cast<const void*>(&s) && d < static_cast<const void*>(&s + 1);
  if (sso) {
    lpc_lex_push_string_buffer(s.data(), s.size() - 2, kind, yyscanner);
  } else {
    lpc_lex_push_prepared_buffer(s.data(), s.size(), kind, yyscanner);
  }
}

std::pair<char*, size_t> scratch_slurp_fd_prepared(int fd) {
  if (fd < 0) {
    // On Windows UCRT, passing an invalid fd to _fstat/_read invokes the CRT
    // invalid-parameter handler instead of returning -1 / EBADF.
    return {nullptr, 0};
  }
  struct stat st{};
  size_t hint = (fstat(fd, &st) == 0 && st.st_size > 0) ? static_cast<size_t>(st.st_size) : 8192;
  char* base = static_cast<char*>(scratch_raw_allocate(hint + 3, 1));
  size_t len = 0;
  for (;;) {
    if (len == hint) {
      // Grew past the fstat hint (rare: proc files, races). Double into a
      // fresh arena block; the old one is left to the bulk free.
      size_t hint2 = hint * 2;
      char* bigger = static_cast<char*>(scratch_raw_allocate(hint2 + 3, 1));
      memcpy(bigger, base, len);
      base = bigger;
      hint = hint2;
    }
    ssize_t n = read(fd, base + len, hint - len);
    if (n < 0) return {nullptr, 0};
    if (n == 0) break;
    len += static_cast<size_t>(n);
  }
  if (len == 0 || base[len - 1] != '\n') base[len++] = '\n';
  base[len] = 0;
  base[len + 1] = 0;
  return {base, len};
}

// ---------------------------------------------------------------------------
// Flex allocator hookup (%option noyyalloc/noyyfree/noyyrealloc in
// lexer.l). One allocator serves two lifetimes, so every block carries a
// 16-byte tag header saying which side owns it:
//   kind 1 (malloc): scanner guts (yyguts_t) and the buffer STACK array
//     -- they live across compiles and may be yyrealloc'd, so they must
//     never touch the arena.
//   kind 2 (arena):  per-compile yy_buffer_state structs -- allocated
//     inside the window lexer.l's buffer-install helpers open around
//     yy_scan_buffer (lpc_flex_alloc_arena), reclaimed wholesale at
//     scratch_destroy (yyfree on them is a no-op). lpc_lex_teardown()
//     deletes every live buffer BEFORE the arena reset so no code ever
//     touches a stale struct.
// These are plain functions over public types (size_t/void*), so they
// live here rather than in lexer.l's trailer -- the generated scanner
// only needs their symbols.
// ---------------------------------------------------------------------------

namespace {
struct LpcYyHdr {
  uint64_t kind;  // 1 = malloc, 2 = arena
  uint64_t size;  // payload bytes (for defensive realloc copies)
};
}  // namespace

// The arena window flag: set by lexer.l's yy_scan_buffer call sites.
bool lpc_flex_alloc_arena = false;

void* yyalloc(size_t size, void* /*yyscanner*/) {
  LpcYyHdr* h;
  if (lpc_flex_alloc_arena) {
    h = static_cast<LpcYyHdr*>(scratch_raw_allocate(size + sizeof(LpcYyHdr), 16));
    h->kind = 2;
  } else {
    h = static_cast<LpcYyHdr*>(malloc(size + sizeof(LpcYyHdr)));
    h->kind = 1;
  }
  h->size = size;
  return h + 1;
}

void yyfree(void* ptr, void* /*yyscanner*/) {
  if (ptr == nullptr) return;
  LpcYyHdr* h = static_cast<LpcYyHdr*>(ptr) - 1;
  if (h->kind == 1) free(h);
  /* kind 2: arena memory, reclaimed at scratch_destroy. */
}

void* yyrealloc(void* ptr, size_t size, void* yyscanner) {
  if (ptr == nullptr) return yyalloc(size, yyscanner);
  LpcYyHdr* h = static_cast<LpcYyHdr*>(ptr) - 1;
  if (h->kind == 1) {
    h = static_cast<LpcYyHdr*>(realloc(h, size + sizeof(LpcYyHdr)));
    h->size = size;
    return h + 1;
  }
  /* Arena block (shouldn't happen: only the malloc-side buffer stack is
   * ever realloc'd) -- defensive copy-out to malloc. */
  LpcYyHdr* nh = static_cast<LpcYyHdr*>(malloc(size + sizeof(LpcYyHdr)));
  nh->kind = 1;
  nh->size = size;
  memcpy(nh + 1, ptr, h->size < size ? h->size : size);
  return nh + 1;
}

// Copying splice push for callers whose text is NOT scannable in place
// (persistent macro bodies, string_views over foreign memory): one arena
// copy plus sentinels, then lexer.l's in-place push -- still no flex
// text allocation.
void lpc_lex_push_string_buffer(const char* text, size_t len, int kind, void* yyscanner) {
  char* base = static_cast<char*>(scratch_raw_allocate(len + 2, 1));
  memcpy(base, text, len);
  base[len] = 0;
  base[len + 1] = 0;
  lpc_lex_push_prepared_buffer(base, len + 2, kind, yyscanner);
}

// Pop one pushed buffer: record the ending line for the kind-dispatched
// bookkeeping (include accounting / expansion-frame death), then let
// Flex pop the buffer itself.
void lpc_lex_pop_pushed_buffer(void* yyscanner) {
  int ending_lineno = lpc_lex_buffer_count(yyscanner) > 0 ? yyget_lineno(yyscanner) : 0;
  lpc_lex_note_buffer_pop(ending_lineno);
  yypop_buffer_state(yyscanner);
}

// The shared <<EOF>> decision for lexer.l's construct EOF rules (comment,
// string, char literal, heredoc): a drained macro-expansion splice is popped
// and the construct simply continues into the parent's bytes; returns 0 when
// the construct must end here, which it handles itself (its "End of file in
// ..." error). An #include'd file is such an edge, like a #if expression: a
// construct cannot run past the end of the file it began in (as in C) --
// letting it continue into the includer carried a header's dead-branch
// directive, and its open comment, into live code.
int lpc_lex_pop_splice_if_any(void* yyscanner) {
  if (lpc_lex_pushed_depth() > 0 && lpc_lex_top_buffer_kind() != LPC_BUF_IF_EXPR &&
      lpc_lex_top_buffer_kind() != LPC_BUF_INCLUDE) {
    lpc_lex_pop_pushed_buffer(yyscanner);
    return 1;
  }
  return 0;
}

void lpc_lex_teardown_active(void) {
  if (active_scanner != nullptr) {
    UnwindingBuffersScope unwinding;
    lpc_lex_teardown(active_scanner);
  }
  pushed_kind_stack.clear();
  include_buffer_indices.clear();
}

static void start_new_file_prepared(char* prepared_base, size_t prepared_body, void* yyscanner,
                                    bool keep_macros);

void start_new_file(std::string_view source, void* yyscanner, bool keep_macros) {
  // Prepare an arena block from the caller's view: copy + trailing-'\n'
  // guarantee + the two yy_scan_buffer sentinels.
  bool add_nl = !source.empty() && source.back() != '\n';
  size_t body = source.size() + (add_nl ? 1 : 0);
  char* base = static_cast<char*>(scratch_raw_allocate(body + 2, 1));
  if (!source.empty()) memcpy(base, source.data(), source.size());
  if (add_nl) base[source.size()] = '\n';
  base[body] = 0;
  base[body + 1] = 0;
  start_new_file_prepared(base, body, yyscanner, keep_macros);
}

bool start_new_file_fd(int fd, void* yyscanner, bool keep_macros) {
  // Zero-copy main file: read(2) lands the bytes directly in the arena
  // block that flex scans in place.
  auto [base, body] = scratch_slurp_fd_prepared(fd);
  if (base == nullptr) {
    return false;
  }
  start_new_file_prepared(base, body, yyscanner, keep_macros);
  return true;
}

static void start_new_file_prepared(char* prepared_base, size_t prepared_body, void* yyscanner,
                                    bool keep_macros) {
  if (!main_filename && current_file) {
    main_filename = make_shared_string(current_file);
  }

  // Preprocessor state reset -- NO allocation: conds clear (capacity
  // retained); the user macro table clears unless the caller keeps it
  // across REPL chunks. Predefines live in the shared fallback table and
  // never needed copying here (the old per-compile session heap-copied
  // the whole predefine registry).
  g_compile.conds.clear();
  if (!keep_macros) {
    g_compile.macros.clear();
  }
  g_compile.pp_active = true;

  // Fresh diagnostics per compile / per REPL chunk -- same boundary on
  // which num_parse_error is effectively reset by the callers. Stale
  // expansion frames from an aborted compile must not haunt the next.
  compiler_diags.clear();
  expansion_frames.clear();
  // Cleared BEFORE lpc_lex_reset below unwinds any leftover buffers: its
  // LPC_BUF_EXPANSION pops must find nothing live to mark (the frames
  // they'd refer to are gone).
  live_expansion_stack.clear();
  live_guard_counts.clear();
  compiler_current_load_reason = std::move(compiler_next_load_reason);
  compiler_next_load_reason.clear();
  // One-shot context a previous ABORTED compile may have left queued
  // (its consuming report never happened) -- must not haunt this one.
  compiler_pending_notes.clear();
  compiler_pending_fixits.clear();
  rule_clear_operand_ranges();
  compiler_directive_start_line = 0;
  g_compile.class_def_cooldown = 0;

  // lpc_lex_reset pops any pushed buffers an aborted compile left stacked
  // (it walks lpc_lex_pushed_depth(), so the kind stack must still be
  // intact here); afterwards clear the bookkeeping defensively in case
  // the stacks ever disagreed. Any include metadata still stacked at this
  // point (end_new_file normally unwound it) only needs its shared
  // strings released -- current_file already holds the NEW compile's
  // identity and must not be touched.
  {
    UnwindingBuffersScope unwinding;
    lpc_lex_reset(yyscanner);
  }
  pushed_kind_stack.clear();
  include_buffer_indices.clear();
  for (auto& is : inc_stack) {
    free_string(const_cast<char*>(is.file));
  }
  inc_stack.clear();
  last_function_context = -1;
  current_function_context = nullptr;
  failed_function_context_pushes = 0;
  active_scanner = yyscanner;
  pragmas = DEFAULT_PRAGMAS;
  current_line = 1;
  current_line_base = 0;
  current_line_saved = 0;

  // Install the main file's content as THE base buffer, scanned in
  // place from the arena. The view path copied once (external memory
  // can't be scribbled on); the fd path (start_new_file_fd) read the
  // bytes straight into this prepared block -- zero copy.
  lpc_lex_set_source(prepared_base, prepared_body + 2, yyscanner);

  // Push the configured global include file exactly like a real
  // `#include "..."` / `#include <...>` appearing before the file's first
  // line (the config value already carries its quoting/angle delimiters):
  // its content becomes a pushed buffer scanned before the main file's
  // first byte.
  const char* glf = CONFIG_STR(__GLOBAL_INCLUDE_FILE__);
  if (glf != nullptr && strlen(glf) != 0) {
    lpc_lex_handle_include(glf, yyscanner);
  }
}

const char* query_instr_name(int instr) {
  const char* name;
  static char num_buf[20];

  // The param is clearly wrong, however to be safe, we just return something here.
  if (instr < 0 || instr >= (sizeof(instrs) / sizeof(instrs[0]))) {
    sprintf(num_buf, "op_invalid");
    return num_buf;
  }

  name = instrs[instr].name;

  if (name) {
    if (name[0] == '_') {
      name++;
    }
    return name;
  } else {
    sprintf(num_buf, "op%d", instr);
    return num_buf;
  }
}

const char* main_file_name() { return main_filename ? main_filename : current_file; }

/* identifier hash table stuff, size must be an even power of two */
#define IDENT_HASH_SIZE 1024
#define IdentHash(s) (std::hash<std::string_view>{}(std::string_view(s)) & (IDENT_HASH_SIZE - 1))

/* The identifier table is hashed for speed.  The hash chains are circular
 * linked lists, so that we can rotate them, since identifier lookup is
 * rather irregular (i.e. we're likely to be asked about the same one
 * quite a number of times in a row).  This isn't as fast as moving entries
 * to the front but is done this way for two reasons:
 *
 * 1. this allows us to keep permanent identifiers consecutive and clean
 *    up faster
 * 2. it would only be faster in cases where two identifiers with the same
 *    hash value are used often within close proximity in the source.
 *    This should be rare, esp since the hash table is fairly sparse.
 *
 * ident_hash_table[hash] points to our current position (last lookup)
 * ident_hash_head[hash] points to the first permanent identifier
 * ident_hash_tail[hash] points to the last one
 * ident_dirty_list is a linked list of identifiers that need to be cleaned
 * when we're done; this happens if you define a global or function with
 * the same name as an efun or sefun.
 */

#define CHECK_ELEM(x, y, z)                               \
  if (!strcmp((x)->name, (y))) {                          \
    if (((x)->token & IHE_RESWORD) || ((x)->sem_value)) { \
      z                                                   \
    } else                                                \
      return 0;                                           \
  }

ident_hash_elem_t* lookup_ident(const char* name) {
  int h = IdentHash(name);
  ident_hash_elem_t *hptr, *hptr2;

  if ((hptr = ident_hash_table[h])) {
    CHECK_ELEM(hptr, name, return hptr;);
    hptr2 = hptr->next;
    while (hptr2 != hptr) {
      CHECK_ELEM(hptr2, name, ident_hash_table[h] = hptr2; return hptr2;);
      hptr2 = hptr2->next;
    }
  }
  return nullptr;
}

ident_hash_elem_t* find_or_add_perm_ident(const char* name) {
  int h = IdentHash(name);
  ident_hash_elem_t *hptr, *hptr2;

  if ((hptr = ident_hash_table[h])) {
    if (!strcmp(hptr->name, name)) {
      return hptr;
    }
    hptr2 = hptr->next;
    while (hptr2 != hptr) {
      if (!strcmp(hptr2->name, name)) {
        return hptr2;
      }
      hptr2 = hptr2->next;
    }
    hptr = reinterpret_cast<ident_hash_elem_t*>(
        DMALLOC(sizeof(ident_hash_elem_t), TAG_PERM_IDENT, "find_or_add_perm_ident:1"));
    hptr->next = ident_hash_head[h]->next;
    ident_hash_head[h]->next = hptr;
    if (ident_hash_head[h] == ident_hash_tail[h]) {
      ident_hash_tail[h] = hptr;
    }
  } else {
    hptr = (ident_hash_table[h] = reinterpret_cast<ident_hash_elem_t*>(
                DMALLOC(sizeof(ident_hash_elem_t), TAG_PERM_IDENT, "find_or_add_perm_ident:2")));
    ident_hash_head[h] = hptr;
    ident_hash_tail[h] = hptr;
    hptr->next = hptr;
  }
  hptr->name = name;
  hptr->token = 0;
  hptr->sem_value = 0;
  hptr->dn.simul_num = -1;
  hptr->dn.local_num = -1;
  hptr->dn.global_num = -1;
  hptr->dn.efun_num = -1;
  hptr->dn.function_num = -1;
  hptr->dn.class_num = -1;
  return hptr;
}

typedef struct lname_linked_buf_s {
  struct lname_linked_buf_s* next;
  char block[4096];
} lname_linked_buf_t;

// A name that cannot fit in a whole block (identifiers are only capped at
// YYLMAX ~64KB) gets its own allocation here instead of being overlaid onto
// lname_linked_buf_t::block -- that struct's block is a fixed 4096-byte
// array, so writing more than 4096 bytes into it is a real overrun even
// when the backing DMALLOC is sized larger. This header has no trailing
// array; the name data is the `len` bytes placed immediately after it.
typedef struct lname_big_buf_s {
  struct lname_big_buf_s* next;
} lname_big_buf_t;

lname_linked_buf_t* lnamebuf = nullptr;
static lname_big_buf_t* lname_big_list = nullptr;

int lb_index = 4096;

static char* alloc_local_name(const char* name) {
  size_t len = strlen(name) + 1;
  char* res;

  if (len > sizeof(lnamebuf->block)) {
    auto* big = reinterpret_cast<lname_big_buf_t*>(
        DMALLOC(sizeof(lname_big_buf_t) + len, TAG_COMPILER, "alloc_local_name"));
    big->next = lname_big_list;
    lname_big_list = big;
    res = reinterpret_cast<char*>(big + 1);
    memcpy(res, name, len);
    return res;
  }

  if (lb_index + len > sizeof(lnamebuf->block)) {
    lname_linked_buf_t* new_buf;
    new_buf = reinterpret_cast<lname_linked_buf_t*>(
        DMALLOC(sizeof(lname_linked_buf_t), TAG_COMPILER, "alloc_local_name"));
    new_buf->next = lnamebuf;
    lnamebuf = new_buf;
    lb_index = 0;
  }
  res = &(lnamebuf->block[lb_index]);
  memcpy(res, name, len);
  lb_index += len;
  return res;
}

int num_free = 0;

typedef struct ident_hash_elem_list_s {
  struct ident_hash_elem_list_s* next;
  ident_hash_elem_t items[128];
} ident_hash_elem_list_t;

ident_hash_elem_list_t* ihe_list = nullptr;

void free_unused_identifiers() {
  ident_hash_elem_list_t *ihel, *next;
  lname_linked_buf_t *lnb, *lnbn;
  lname_big_buf_t *lbb, *lbbn;
  int i;

  /* clean up dirty idents */
  while (ident_dirty_list) {
    if (ident_dirty_list->dn.function_num != -1) {
      ident_dirty_list->dn.function_num = -1;
      ident_dirty_list->sem_value--;
    }
    if (ident_dirty_list->dn.global_num != -1) {
      ident_dirty_list->dn.global_num = -1;
      ident_dirty_list->sem_value--;
    }
    if (ident_dirty_list->dn.class_num != -1) {
      ident_dirty_list->dn.class_num = -1;
      ident_dirty_list->sem_value--;
    }
    ident_dirty_list = ident_dirty_list->next_dirty;
  }

  for (i = 0; i < IDENT_HASH_SIZE; i++) {
    if ((ident_hash_table[i] = ident_hash_head[i])) {
      ident_hash_tail[i]->next = ident_hash_head[i];
    }
  }

  ihel = ihe_list;
  while (ihel) {
    next = ihel->next;
    FREE(ihel);
    ihel = next;
  }
  ihe_list = nullptr;
  num_free = 0;

  lnb = lnamebuf;
  while (lnb) {
    lnbn = lnb->next;
    FREE(lnb);
    lnb = lnbn;
  }
  lnamebuf = nullptr;
  lb_index = 4096;

  lbb = lname_big_list;
  while (lbb) {
    lbbn = lbb->next;
    FREE(lbb);
    lbb = lbbn;
  }
  lname_big_list = nullptr;
}

static ident_hash_elem_t* quick_alloc_ident_entry() {
  if (num_free) {
    num_free--;
    return &(ihe_list->items[num_free]);
  } else {
    ident_hash_elem_list_t* ihel;
    ihel = reinterpret_cast<ident_hash_elem_list_t*>(
        DMALLOC(sizeof(ident_hash_elem_list_t), TAG_COMPILER, "quick_alloc_ident_entry"));
    ihel->next = ihe_list;
    ihe_list = ihel;
    num_free = 127;
    return &(ihe_list->items[127]);
  }
}

ident_hash_elem_t* find_or_add_ident(const char* name, int flags) {
  int h = IdentHash(name);
  ident_hash_elem_t *hptr, *hptr2;

  if ((hptr = ident_hash_table[h])) {
    if (!strcmp(hptr->name, name)) {
      if ((hptr->token & IHE_PERMANENT) && (flags & FOA_GLOBAL_SCOPE) &&
          (hptr->dn.function_num == -1) && (hptr->dn.global_num == -1) &&
          (hptr->dn.class_num == -1)) {
        hptr->next_dirty = ident_dirty_list;
        ident_dirty_list = hptr;
      }
      return hptr;
    }
    hptr2 = hptr->next;
    while (hptr2 != hptr) {
      if (!strcmp(hptr2->name, name)) {
        if ((hptr2->token & IHE_PERMANENT) && (flags & FOA_GLOBAL_SCOPE) &&
            (hptr2->dn.function_num == -1) && (hptr2->dn.global_num == -1) &&
            (hptr2->dn.class_num == -1)) {
          hptr2->next_dirty = ident_dirty_list;
          ident_dirty_list = hptr2;
        }
        ident_hash_table[h] = hptr2; /* rotate */
        return hptr2;
      }
      hptr2 = hptr2->next;
    }
  }

  hptr = quick_alloc_ident_entry();
  if (!(hptr2 = ident_hash_tail[h]) && !(hptr2 = ident_hash_table[h])) {
    ident_hash_table[h] = hptr->next = hptr;
  } else {
    hptr->next = hptr2->next;
    hptr2->next = hptr;
  }

  if (flags & FOA_NEEDS_MALLOC) {
    hptr->name = alloc_local_name(name);
  } else {
    hptr->name = name;
  }
  hptr->token = 0;
  hptr->sem_value = 0;
  hptr->dn.simul_num = -1;
  hptr->dn.local_num = -1;
  hptr->dn.global_num = -1;
  hptr->dn.efun_num = -1;
  hptr->dn.function_num = -1;
  hptr->dn.class_num = -1;
  return hptr;
}

static void add_keyword_t(const char* name, keyword_t* entry) {
  int h = IdentHash(name);

  if (ident_hash_table[h]) {
    entry->next = ident_hash_head[h]->next;
    ident_hash_head[h]->next = reinterpret_cast<ident_hash_elem_t*>(entry);
    if (ident_hash_head[h] == ident_hash_tail[h]) {
      ident_hash_tail[h] = reinterpret_cast<ident_hash_elem_t*>(entry);
    }
  } else {
    ident_hash_head[h] = reinterpret_cast<ident_hash_elem_t*>(entry);
    ident_hash_tail[h] = reinterpret_cast<ident_hash_elem_t*>(entry);
    ident_hash_table[h] = reinterpret_cast<ident_hash_elem_t*>(entry);
    entry->next = reinterpret_cast<ident_hash_elem_t*>(entry);
  }
  entry->token |= IHE_RESWORD;
}

void init_identifiers() {
  unsigned int i;
  ident_hash_elem_t* ihe;

  /* allocate all three tables together */
  ident_hash_table = reinterpret_cast<ident_hash_elem_t**>(DCALLOC(
      IDENT_HASH_SIZE * 3, sizeof(ident_hash_elem_t*), TAG_IDENT_TABLE, "init_identifiers"));
  ident_hash_head = &ident_hash_table[IDENT_HASH_SIZE];
  ident_hash_tail = &ident_hash_table[2 * IDENT_HASH_SIZE];

  /* clean all three tables */
  for (i = 0; i < IDENT_HASH_SIZE * 3; i++) {
    ident_hash_table[i] = nullptr;
  }
  /* add the reserved words */
  for (i = 0; i < NELEM(reswords); i++) {
    add_keyword_t(reswords[i].word, &reswords[i]);
  }
  /* add the efuns */
  for (i = 0; i < size_of_predefs; i++) {
    if (predefs[i].word[0] == '_') {
      predefs[i].word++;
      if (strcmp(predefs[i].word, "call_other") == 0) {
        arrow_efun = i;
      }
      if (strcmp(predefs[i].word, "evaluate") == 0) {
        evaluate_efun = i;
      }
      if (strcmp(predefs[i].word, "this_object") == 0) {
        this_efun = i;
      }
      if (strcmp(predefs[i].word, "to_int") == 0) {
        to_int_efun = i;
      }
      if (strcmp(predefs[i].word, "to_float") == 0) {
        to_float_efun = i;
      }
      if (strcmp(predefs[i].word, "to_buffer") == 0) {
        to_buffer_efun = i;
      }
      if (strcmp(predefs[i].word, "new") == 0) {
        new_efun = i;
      }
      continue;
    }

    ihe = find_or_add_perm_ident(predefs[i].word);
    ihe->token |= IHE_EFUN;
    ihe->sem_value++;
    ihe->dn.efun_num = i;
  }
}

// ---------------------------------------------------------------------------
// Predefines registry & include-path resolution
// (originally lexer_utils.cc, standalone-preprocessor support helpers)
// ---------------------------------------------------------------------------

namespace {

// Predefines registry
std::unordered_map<std::string, PredefMacro> predefines;

std::vector<std::string> inc_list;
std::vector<std::string> inc_path;
unsigned predefines_version = 1;

std::string merge(std::string_view name) {
  if (name.empty()) return "";

  std::string dest;
  if (name[0] == '/') {
    // Absolute path from mudlib root
    dest = "";
  } else {
    // Start with current_file's directory
    dest = current_file ? current_file : "";
    size_t last_slash = dest.rfind('/');
    if (last_slash != std::string::npos) {
      dest = dest.substr(0, last_slash);
    } else {
      dest = "";
    }
  }

  // Now process components of name
  size_t pos = 0;
  while (pos < name.size()) {
    // Skip any leading slashes in the remaining part of name
    while (pos < name.size() && name[pos] == '/') {
      pos++;
      dest.clear();  // An absolute component clears the destination
    }
    if (pos >= name.size()) break;

    size_t next_slash = name.find('/', pos);
    std::string_view component = (next_slash == std::string_view::npos)
                                     ? name.substr(pos)
                                     : name.substr(pos, next_slash - pos);

    if (component == "..") {
      if (!dest.empty()) {
        size_t last_slash = dest.rfind('/');
        if (last_slash != std::string::npos) {
          dest = dest.substr(0, last_slash);
        } else {
          dest.clear();
        }
      }
    } else if (component == "." || component.empty()) {
      // Do nothing
    } else {
      if (!dest.empty()) {
        dest += '/';
      }
      dest += component;
    }

    if (next_slash == std::string_view::npos) break;
    pos = next_slash + 1;
  }
  return dest;
}

}  // namespace

// ---------------------------------------------------------------------------
// Predefines Implementation
// ---------------------------------------------------------------------------

void add_predefine(std::string_view name, int nargs, std::string_view exps) {
  predefines_version++;
  PredefMacro m;
  m.is_function_like = (nargs >= 0);
  m.nargs = nargs;
  m.body = exps;
  predefines[std::string(name)] = std::move(m);
}

void add_quoted_predefine(std::string_view def, std::string_view val) {
  predefines_version++;
  std::string quoted;
  quoted.reserve(val.size() + 2);
  quoted += '"';
  quoted += val;
  quoted += '"';
  add_predefine(def, -1, quoted);
}

unsigned get_predefines_version() { return predefines_version; }

const std::unordered_map<std::string, PredefMacro>& get_predefines() { return predefines; }

void add_predefines() {
  int i;
  lpc_predef_t* tmpf;

  add_predefine("MUDOS", -1, "");
  add_predefine("FLUFFOS", -1, "");

#define _STR_HELPER(x) #x
#define _STR(x) _STR_HELPER(x)

#ifdef PACKAGE_DB
  add_predefine("__PACKAGE_DB__", -1, "");
#endif
#ifdef USE_MYSQL
  add_predefine("__USE_MYSQL__", -1, _STR(USE_MYSQL));
#endif
#ifdef USE_POSTGRES
  add_predefine("__USE_POSTGRES__", -1, _STR(USE_POSTGRES));
#endif
#ifdef USE_SQLITE3
  add_predefine("__USE_SQLITE3__", -1, _STR(USE_SQLITE3));
#endif
#ifdef DEFAULT_DB
  add_predefine("__DEFAULT_DB__", -1, _STR(DEFAULT_DB));
#endif

  add_predefine("__GET_CHAR_IS_BUFFERED__", -1, "");
  add_predefine("__DSLIB__", -1, "");
#ifdef PACKAGE_DWLIB
  add_predefine("__DWLIB__", -1, "");
#endif
#ifdef PACKAGE_FFI
  add_predefine("__PACKAGE_FFI__", -1, "");
#endif

  // Adding version
  add_quoted_predefine("__VERSION__", PROJECT_VERSION);

  add_predefine("__PORT__", -1, std::to_string(external_port[0].port).c_str());
  for (i = 0; i < static_cast<int>(sizeof(option_defs) / sizeof(const char*)); i += 2) {
    add_predefine(option_defs[i], -1, option_defs[i + 1]);
  }
  add_quoted_predefine("__ARCH__", ARCH);
  add_quoted_predefine("__COMPILER__", COMPILER);
  add_quoted_predefine("__CXXFLAGS__", CXXFLAGS);
#ifdef __EMSCRIPTEN__
  // The WebAssembly/browser target: lets mudlibs (and the testsuite)
  // adapt to its capability differences, e.g. the reduced ICU charset
  // set (UTF-8/UTF-16/Latin-1/ASCII only).
  add_predefine("__WASM__", -1, "");
#endif

  /* Backwards Compat */
  add_quoted_predefine("MUD_NAME", CONFIG_STR(__MUD_NAME__));
#ifdef F_ED
  add_predefine("HAS_ED", -1, "");
#endif
#ifdef F_PRINTF
  add_predefine("HAS_PRINTF", -1, "");
#endif
#if (defined(RUSAGE) || defined(GET_PROCESS_STATS) || defined(TIMES))
  add_predefine("HAS_RUSAGE", -1, "");
#endif
  add_predefine("HAS_DEBUG_LEVEL", -1, "");
#ifdef DEBUG
  add_predefine("__DEBUG__", -1, "");
#endif
  for (tmpf = lpc_predefs; tmpf; tmpf = tmpf->next) {
    std::string_view flag = tmpf->flag;
    size_t eq = flag.find('=');
    if (eq == std::string_view::npos) {
      add_predefine(flag, -1, "");
    } else {
      add_predefine(flag.substr(0, eq), -1, flag.substr(eq + 1));
    }
  }
  add_predefine("SIZEOFINT", -1, std::to_string(sizeof(LPC_INT)));
  add_predefine("MAX_INT", -1, std::to_string(LPC_INT_MAX));
  add_predefine("MIN_INT", -1, std::to_string(LPC_INT_MIN));

  {
    // %f of DBL_MAX produces 309+ characters; use a dynamically sized buffer.
    int needed = std::snprintf(nullptr, 0, "%" LPC_FLOAT_FMTSTR_P, LPC_FLOAT_MAX);
    std::string max_float(needed + 1, '\0');
    std::snprintf(max_float.data(), max_float.size(), "%" LPC_FLOAT_FMTSTR_P, LPC_FLOAT_MAX);
    max_float.resize(needed);
    add_predefine("MAX_FLOAT", -1, max_float);

    needed = std::snprintf(nullptr, 0, "%" LPC_FLOAT_FMTSTR_P, LPC_FLOAT_MIN);
    std::string min_float(needed + 1, '\0');
    std::snprintf(min_float.data(), min_float.size(), "%" LPC_FLOAT_FMTSTR_P, LPC_FLOAT_MIN);
    min_float.resize(needed);
    add_predefine("MIN_FLOAT", -1, min_float);
  }

  // Following compile time configs are now always true
  add_predefine("__CACHE_STATS__", -1, "");
  add_predefine("__STRING_STATS__", -1, "");
  add_predefine("__CLASS_STATS__", -1, "");
  add_predefine("__ARRAY_STATS__", -1, "");
  add_predefine("__CALLOUT_HANDLES__", -1, "");
  add_predefine("__ARGUMENTS_IN_TRACEBACK__", -1, "");
  add_predefine("__LOCALS_IN_TRACEBACK__", -1, "");
  add_predefine("__DEBUG_MACRO__", -1, "");

  // Following compile time configs has been changed into runtime configs.
  if (CONFIG_INT(__RC_SANE_EXPLODE_STRING__)) {
    add_predefine("__SANE_EXPLODE_STRING__", -1, "");
  }
  if (CONFIG_INT(__RC_REVERSIBLE_EXPLODE_STRING__)) {
    add_predefine("__REVERSIBLE_EXPLODE_STRING__", -1, "");
  }
  if (CONFIG_INT(__RC_SANE_SORTING__)) {
    add_predefine("__SANE_SORTING__", -1, "");
  }
  if (CONFIG_INT(__RC_CALL_OTHER_TYPE_CHECK__)) {
    add_predefine("__CALL_OTHER_TYPE_CHECK__", -1, "");
  }
  if (CONFIG_INT(__RC_CALL_OTHER_WARN__)) {
    add_predefine("__CALL_OTHER_WARN__", -1, "");
  }
  if (CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__)) {
    add_predefine("__MUDLIB_ERROR_HANDLER__", -1, "");
  }
  if (CONFIG_INT(__RC_NO_RESETS__)) {
    add_predefine("__NO_RESETS__", -1, "");
  }
  if (CONFIG_INT(__RC_LAZY_RESETS__)) {
    add_predefine("__LAZY_RESETS__", -1, "");
  }
  if (CONFIG_INT(__RC_RANDOMIZED_RESETS__)) {
    add_predefine("__RANDOMIZED_RESETS__", -1, "");
  }
  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    add_predefine("__THIS_PLAYER_IN_CALL_OUT__", -1, "");
  }
  if (CONFIG_INT(__RC_TRACE__)) {
    add_predefine("__TRACE__", -1, "");
  }
  if (CONFIG_INT(__RC_TRACE_CODE__)) {
    add_predefine("__TRACE_CODE__", -1, "");
  }
  if (CONFIG_INT(__RC_INTERACTIVE_CATCH_TELL__)) {
    add_predefine("__INTERACTIVE_CATCH_TELL__", -1, "");
  }
  if (CONFIG_INT(__RC_RECEIVE_SNOOP__)) {
    add_predefine("__RECEIVE_SNOOP__", -1, "");
  }
  if (CONFIG_INT(__RC_SNOOP_SHADOWED__)) {
    add_predefine("__SNOOP_SHADOWED__", -1, "");
  }
  if (CONFIG_INT(__RC_REVERSE_DEFER__)) {
    add_predefine("__REVERSE_DEFER__", -1, "");
  }
  if (CONFIG_INT(__RC_HAS_CONSOLE__)) {
    add_predefine("__HAS_CONSOLE__", -1, "");
  }
  if (CONFIG_INT(__RC_NONINTERACTIVE_STDERR_WRITE__)) {
    add_predefine("__NONINTERACTIVE_STDERR_WRITE__", -1, "");
  }
  if (CONFIG_INT(__RC_TRAP_CRASHES__)) {
    add_predefine("__TRAP_CRASHES__", -1, "");
  }
  if (CONFIG_INT(__RC_OLD_TYPE_BEHAVIOR__)) {
    add_predefine("__OLD_TYPE_BEHAVIOR__", -1, "");
  }
  if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__)) {
    add_predefine("__OLD_RANGE_BEHAVIOR__", -1, "");
  }
  if (CONFIG_INT(__RC_WARN_OLD_RANGE_BEHAVIOR__)) {
    add_predefine("__WARN_OLD_RANGE_BEHAVIOR__", -1, "");
  }
  if (CONFIG_INT(__RC_SUPPRESS_ARGUMENT_WARNINGS__)) {
    add_predefine("__SUPPRESS_ARGUMENT_WARNINGS__", -1, "");
  }
}

void print_all_predefines() {
  std::vector<std::string> results;
  for (const auto& pair : predefines) {
    results.push_back(pair.first);
  }
  std::sort(results.begin(), results.end());
  for (const auto& name : results) {
    debug_message("#define %s %s\n", name.c_str(), predefines[name].body.c_str());
  }
}

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_all_defines() {
  // No-op: include paths are stored in std::vector<std::string> and managed automatically
}
#endif

void set_inc_list(const char* list) {
  inc_list.clear();
  std::istringstream ss(list);
  for (std::string path; std::getline(ss, path, ':');) {
    if (path.empty()) continue;
    if (path[0] == '/') path.erase(path.begin());
    if (!legal_path(path.c_str())) {
      debug_message("'include dirs' must give paths without any '..'\n");
      exit(-1);
    }
    inc_list.push_back(std::move(path));
  }
  inc_path = inc_list;
}

void init_include_path() {
  // No VM context: keep the config-file include path (inc_list) as-is --
  // there is no master object to ask, and no eval stack to push onto.
  if (!compiler_vm_context) {
    inc_path = inc_list;
    return;
  }

  push_malloced_string(add_slash(current_file));
  svalue_t* ret = safe_apply_master_ob(APPLY_GET_INCLUDE_PATH, 1);

  if (!ret || ret == reinterpret_cast<svalue_t*>(-1)) {
    return;
  }
  if (ret->type != T_ARRAY) {
    debug_message("'master::get_include_path' must return 'string *'\n");
    return;
  }
  array_t* arr = ret->u.arr;
  if (!arr->size) {
    debug_message("got empty include path for 'master::get_include_path(%s)'\n", current_file);
    return;
  }

  std::vector<std::string> path;
  path.reserve(arr->size);
  for (int i = 0; i < arr->size; i++) {
    if (arr->item[i].type != T_STRING) {
      debug_message("'master::get_include_path(%s)' must return 'string *'\n", current_file);
      return;
    }
    const char* elem = arr->item[i].u.string;
    if (!strcmp(elem, ":DEFAULT:")) {
      path.insert(path.end(), inc_list.begin(), inc_list.end());
      continue;
    }
    const char* check = (elem[0] == '/') ? &elem[1] : elem;
    if (!legal_path(check)) {
      debug_message(
          "'master::get_include_path(%s)' returns invalid value '%s', must give paths without "
          "any '..'\n",
          current_file, elem);
      return;
    }
    /* Kept exactly as the master spelled it: inc_open() hands each candidate
     * built from it to valid_read(), and a mudlib may key its include policy
     * on that spelling. The name recorded for the program is normalized
     * there instead. */
    path.emplace_back(elem);
  }
  inc_path = std::move(path);
}

void deinit_include_path() { inc_path = inc_list; }

std::pair<int, std::string> inc_open(std::string_view name, bool check_local) {
  std::string buf;

  if (check_local) {
    buf = merge(name);
    vm::Value tmpv = check_valid_path(buf.c_str(), master_ob, "include", 0);
    if (tmpv.is(T_STRING)) {
      int fd = open(tmpv->u.string, O_RDONLY);
      if (fd != -1) {
#ifdef _WIN32
        _setmode(fd, _O_BINARY);
#endif
        return {fd, buf};
      }
    }
  }

  for (size_t p = name.find('.'); p != std::string_view::npos; p = name.find('.', p + 1)) {
    if (p + 1 < name.size() && name[p + 1] == '.') {
      return {-1, ""};
    }
  }
  for (const auto& path : inc_path) {
    buf.clear();
    buf.append(path);
    /* A mudlib that spells its include dirs with a trailing slash
     * ("/std/object/include/") is not an error; joining blindly just made
     * "/std/object/include//header.h". */
    if (!buf.empty() && buf.back() != '/') {
      buf += '/';
    }
    buf.append(name);
    vm::Value tmpv = check_valid_path(buf.c_str(), master_ob, "include", 0);
    if (tmpv.is(T_STRING)) {
      int fd = open(tmpv->u.string, O_RDONLY);
      if (fd != -1) {
#ifdef _WIN32
        _setmode(fd, _O_BINARY);
#endif
        /* The resolved name becomes current_file and, through add_slash(),
         * an include_list() entry, so it takes the root-relative form a
         * configured include dir produces. A master::get_include_path()
         * directory is spelled absolute ("/std/include"), and keeping its
         * slash came back out of add_slash() as "//std/include/foo.h", a
         * path stat() cannot open. */
        buf.erase(0, buf.find_first_not_of('/'));
        return {fd, buf};
      }
    }
  }
  return {-1, ""};
}

bool lpc_lex_handle_include(std::string_view rest, void* yyscanner) {
  ScratchString name_expr(trim(rest));
  if (name_expr.empty()) {
    lexerror("Bad #include directive");
    return false;
  }
  if (name_expr[0] != '"' && name_expr[0] != '<') {
    name_expr = lpc_lex_expand_string(name_expr);
    name_expr = ScratchString(trim(name_expr));
  }
  if (name_expr.size() >= 2 && (name_expr[0] == '"' || name_expr[0] == '<')) {
    char delim = name_expr[0] == '"' ? '"' : '>';
    // Scan to the CLOSING delimiter -- it is not necessarily the last
    // character of the line: real mudlibs write
    //   #include <mudlib.h> /* trailing comment */
    // and everything after the close is ignored (historical behavior).
    // Assuming last-char-is-delimiter swallowed the comment into the
    // filename and broke such includes.
    size_t close_pos = name_expr.find(delim, 1);
    if (close_pos == ScratchString::npos) {
      lexerror("Bad #include directive");
      return false;
    }
    std::string filename(name_expr.substr(1, close_pos - 1));

    if (inc_stack.size() >= MAX_INCLUDE_DEPTH) {
      lexerror("#include nested too deeply");
      return false;
    }

    /* master::include_file(compiled, from, path) -- the master may
       translate the include to another path (string return), supply the
       included text itself (array-of-strings return), or deny the
       inclusion (any other return). No return value / a missing apply /
       no master keeps the default behavior; so does returning `path`
       unchanged, which preserves the "..."-vs-<...> search semantics.
       Same mid-compile master-apply precedent as get_include_path: the
       master's implementation must not trigger a compile. */
    bool check_local = delim == '"';
    std::string inline_source;
    bool have_inline_source = false;
    if (compiler_vm_context && master_ob) {
      push_malloced_string(add_slash(main_file_name()));
      push_malloced_string(add_slash(current_file));
      push_malloced_string(string_copy(filename.c_str(), "include_file"));
      svalue_t* ret = safe_apply_master_ob(APPLY_INCLUDE_FILE, 3);
      if (ret && ret != reinterpret_cast<svalue_t*>(-1)) {
        if (ret->type == T_STRING) {
          if (filename != ret->u.string) {
            // A translated path resolves like a quoted include: absolute
            // from the mudlib root, or relative to the including file,
            // with the configured include dirs as fallback.
            filename = ret->u.string;
            check_local = true;
          }
        } else if (ret->type == T_ARRAY) {
          array_t* arr = ret->u.arr;
          for (int i = 0; i < arr->size; i++) {
            if (arr->item[i].type != T_STRING) {
              lexerror(("master::include_file: content for '" + filename +
                        "' must be an array of strings")
                           .c_str());
              return false;
            }
            inline_source += arr->item[i].u.string;
            inline_source += '\n';
          }
          have_inline_source = true;
        } else {
          lexerror(("#include of '" + filename + "' denied by master::include_file").c_str());
          return false;
        }
      }
    }

    if (have_inline_source) {
      // Same file-identity/line bookkeeping as the on-disk branch below,
      // with the include spelling standing in for the resolved path; the
      // master-supplied text is copied to an arena block shaped for
      // in-place scanning (trailing newline + the two flex sentinels).
      size_t body = inline_source.size();
      bool add_nl = body == 0 || inline_source.back() != '\n';
      if (add_nl) body++;
      char* base = static_cast<char*>(scratch_raw_allocate(body + 2, 1));
      if (!inline_source.empty()) memcpy(base, inline_source.data(), inline_source.size());
      if (add_nl) base[inline_source.size()] = '\n';
      base[body] = 0;
      base[body + 1] = 0;

      int resume_line = current_line;
      inc_stack.push_back(IncState{resume_line, current_file, current_file_id});

      int directive_line = resume_line - 1;
      save_file_info(current_file_id, directive_line - current_line_saved);
      current_line_base += directive_line;
      current_line_saved = 0;
      current_file = make_shared_string(filename.c_str());
      current_file_id = add_program_file(filename.c_str(), 0);
      lpc_lex_push_prepared_buffer(base, body + 2, LPC_BUF_INCLUDE, yyscanner);
      return true;
    }

    auto [fd, resolved] = inc_open(filename, check_local);
    if (fd != -1) {
      // Slurp the whole file and push it as a Flex buffer: the parent's
      // resume position (base ring or an outer include's buffer) is kept
      // by Flex's own buffer stack, so only the file-identity/line
      // bookkeeping remains here -- and it must mirror the legacy push
      // exactly for the per-file line-number arithmetic to close against
      // pop_include_state().
      //
      // Precondition established by the caller (lexer.l's directive rule):
      // the directive's terminating newline has been consumed and
      // counted, so current_line is already the line AFTER the #include.
      // Zero-copy include: the file is read straight into an arena block
      // (trailing newline guaranteed -- so a directive or line comment on
      // the include's last line still terminates) and scanned in place.
      auto [inc_base, inc_len] = scratch_slurp_fd_prepared(fd);
      close(fd);
      if (inc_base == nullptr) {
        lexerror("Cannot read #include file");
        return false;
      }

      // The parent buffer's native line counter freezes at resume_line
      // (the line AFTER the directive) for the whole include and resumes
      // by itself at the pop -- only the per-file accounting is manual.
      int resume_line = current_line;
      inc_stack.push_back(IncState{resume_line, current_file, current_file_id});

      int directive_line = resume_line - 1;
      save_file_info(current_file_id, directive_line - current_line_saved);
      current_line_base += directive_line;
      current_line_saved = 0;
      current_file = make_shared_string(resolved.c_str());
      current_file_id = add_program_file(resolved.c_str(), 0);
      lpc_lex_push_prepared_buffer(inc_base, inc_len + 2, LPC_BUF_INCLUDE, yyscanner);
      return true;
    } else {
      lexerror(("Cannot #include " + filename).c_str());
      return false;
    }
  } else {
    lexerror("Bad #include directive");
    return false;
  }
}

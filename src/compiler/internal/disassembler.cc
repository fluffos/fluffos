#include "base/std.h"

#include "compiler/internal/disassembler.h"

#include "vm/vm.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/icode.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

// --------------------------------------------------------------------------
// JSON-native dumps: the ONE opcode switch in disassemble() emits through a
// DisSink with two backends -- text (the exact legacy dump format) and a
// nlohmann::json model (lpcc --json bytecode envelope). There is no second
// decoder to drift; the text output is a rendering of the same emissions.
// --------------------------------------------------------------------------
// Monotonic forward line-number lookup over prog->line_info/file_info:
// disassemble() advances in increasing address order, so keeping one cursor
// avoids re-scanning prog->line_info from 0 on every opcode (O(I + L) total
// instead of O(I * L)). Falls back to get_explicit_line_number_info() outside
// normal forward progression or when line tables are absent.
struct DisasmLineCursor {
  const program_t* prog = nullptr;
  const unsigned char* li = nullptr;
  const unsigned char* li_end = nullptr;
  const lpc_file_info_t* fi_begin = nullptr;
  const lpc_file_info_t* fi_end = nullptr;
  int run_start = 0;
  int run_end = 0;
  ADDRESS_TYPE cur_abs = 0;
  ADDRESS_TYPE last_abs = 0;
  const char* cur_file = nullptr;
  int cur_line = 0;
  bool initialized = false;
  bool valid = false;
  bool have_run = false;
  bool have_translated = false;

  void init(const program_t* p) {
    initialized = true;
    prog = p;
    have_run = false;
    have_translated = false;
    valid = (p && p->line_info && p->file_info && p->program);
    if (!valid) {
      return;
    }
    const lpc_file_info_t* fi = p->file_info;
    li = p->line_info;
    li_end = reinterpret_cast<const unsigned char*>(reinterpret_cast<const char*>(fi) + fi[0]);
    fi_begin = fi + 2;
    fi_end = fi + fi[1];
    run_start = 0;
    run_end = 0;
    advance_run();
  }

  bool advance_run() {
    if (!valid || li >= li_end) {
      have_run = false;
      return false;
    }
    int const sz = *li++;
    if (li + sizeof(ADDRESS_TYPE) > li_end) {
      have_run = false;
      return false;
    }
    ADDRESS_TYPE abs_line;
#if !defined(USE_32BIT_ADDRESSES)
    COPY_SHORT(&abs_line, li);
#else
    COPY4(&abs_line, li);
#endif
    li += sizeof(ADDRESS_TYPE);
    run_start = run_end;
    run_end = run_start + sz;
    cur_abs = abs_line;
    have_run = true;
    return true;
  }

  void lookup(char* p, program_t* target_prog, const char** ret_file, int* ret_line) {
    if (!valid || target_prog != prog || !p) {
      get_explicit_line_number_info(p, target_prog, ret_file, ret_line);
      return;
    }
    ptrdiff_t const off = p - prog->program;
    if (off < 0 || off > prog->program_size || (off < run_start && off > 0)) {
      get_explicit_line_number_info(p, prog, ret_file, ret_line);
      return;
    }
    while (have_run && off > run_end) {
      if (!advance_run()) {
        break;
      }
    }
    if (!have_run) {
      get_explicit_line_number_info(p, prog, ret_file, ret_line);
      return;
    }
    if (!have_translated || cur_abs != last_abs) {
      int file_idx = 0;
      translate_absolute_line(cur_abs, const_cast<lpc_file_info_t*>(fi_begin), &file_idx,
                              &cur_line, const_cast<lpc_file_info_t*>(fi_end));
      const char* f = (file_idx >= 1 && file_idx <= prog->num_strings)
                          ? prog->strings[file_idx - 1]
                          : nullptr;
      cur_file = f ? f : prog->filename;
      last_abs = cur_abs;
      have_translated = true;
    }
    *ret_file = cur_file;
    *ret_line = cur_line;
  }
};

struct DisSink {
  FILE* f = nullptr;             // text backend (legacy format) when non-null
  nlohmann::json* fns = nullptr; // json backend: array of function objects
  nlohmann::json* cur = nullptr; // current function's "instructions" array
  std::vector<DisasmRow>* flat_rows = nullptr;  // flat C++ backend for debugger
  const char* pending_sym = nullptr;            // first-row function symbol for flat_rows
  const char* src_file = nullptr;  // current source position (json/flat rows
  int src_line = 0;                // carry it natively, no trailing annots)
  DisasmLineCursor line_cursor;
};

static void disassemble(DisSink& sink, char* code /*code*/, int /*start*/ start, int /*end*/ end,
                        program_t* prog /*prog*/, int depth = 0);
static const char* disassem_string(const char* /*str*/);
static void dump_line_numbers(FILE* /*f*/, program_t* /*prog*/);

void dump_prog_details(program_t* prog, FILE* f, int flags) {
  int i, j;

  fprintf(f, "\n;;; %s\n\n", prog->filename);

  fprintf(f, "Globals:\n");
  for (i = 0; i < prog->num_variables_total; i++) {
    fprintf(f, "%4d: %s\n", i, variable_name(prog, i));
  }

  int variable_runtime_index = 0;
  if (prog->num_inherited > 0) {
    variable_runtime_index = prog->inherit[prog->num_inherited - 1].variable_index_offset +
                             prog->inherit[prog->num_inherited - 1].prog->num_variables_total;
  }
  fprintf(f, "VARIABLES defined:\n");
  for (i = 0; i < prog->num_variables_defined; i++) {
    char buf[255];
    auto end = &buf[sizeof(buf) - 1];
    set_type_name_foreign(1);
    get_type_name(&buf[0], end, prog->variable_types[i]);
    set_type_name_foreign(0);
    fprintf(f, "%4d: %s%s\n", variable_runtime_index + i, buf, prog->variable_table[i]);
  }
  fprintf(f, "STRINGS:\n");
  for (i = 0; i < prog->num_strings; i++) {
    fprintf(f, "%4d: ", i);
    for (j = 0; j < 32; j++) {
      char c;

      if (!(c = prog->strings[i][j])) {
        break;
      } else if (c == '\n') {
        fprintf(f, "\\n");
      } else {
        fputc(c, f);
      }
    }
    fputc('\n', f);
  }

  if (flags & 1) {
    fprintf(f, "DISASSEMBLY:\n");
    DisSink sink;
    sink.f = f;
    disassemble(sink, prog->program, 0, prog->program_size, prog);
  } else {
    fprintf(f, "PROGRAM:");
    for (i = 0; i < prog->program_size; i++) {
      if (i % 16 == 0) {
        fprintf(f, "\n\t%04x: ", static_cast<unsigned int>(i));
      }
      fprintf(f, "%02d ", static_cast<unsigned char>(prog->program[i]));
    }
    fputc('\n', f);
  }
  if (flags & 2) {
    fprintf(f, "\n;;;  *** Line Number Info ***\n");
    dump_line_numbers(f, prog);
  }

  for (int i = 0; i < prog->num_inherited; i++) {
    dump_prog_details(prog->inherit[i].prog, f, flags);
  }
}

/* Current flags:
 * 1 - do disassembly
 * 2 - dump line number table
 */
// One row of the FUNCTIONS table, computed once for the text and json
// renderers (single source for the flag-char encodings).
struct FnTabRow {
  int index;
  const char* name;
  bool inherited;
  char smods[4];
  char sflags[8];
  // inherited kind:
  int inh_low = 0, inh_fio = 0, inh_vio = 0;
  // defined kind:
  int offset = 0, locals = 0, args = 0, def_args = 0;
  std::string defmap;
};

static void fn_table_rows(program_t* prog, std::vector<FnTabRow>& rows) {
  int num_funcs_total = prog->last_inherited + prog->num_functions_defined;
  for (int i = 0; i < num_funcs_total; i++) {
    FnTabRow r;
    int flags;
    int runtime_index;
    function_t* func_entry = find_func_entry(prog, i);
    int low, high, mid;

    r.index = i;
    r.name = func_entry->funcname;

    flags = prog->function_flags[i];
    if (flags & FUNC_ALIAS) {
      runtime_index = flags & ~FUNC_ALIAS;
      r.sflags[4] = 'a';
    } else {
      runtime_index = i;
      r.sflags[4] = '-';
    }

    flags = prog->function_flags[runtime_index];

    // One access-level char, most restrictive modifier wins.
    r.smods[0] = (flags & DECL_HIDDEN)      ? 'h'
                 : (flags & DECL_PRIVATE)   ? 'p'
                 : (flags & DECL_PROTECTED) ? 'P'
                 : (flags & DECL_PUBLIC)    ? '+'
                                            : '-';
    r.smods[1] = (flags & DECL_NOMASK) ? 'm' : '-';
    r.smods[2] = (flags & DECL_NOSAVE) ? 's' : '-';
    r.smods[3] = '\0';

    r.sflags[0] = (flags & FUNC_INHERITED) ? 'i' : '-';
    r.sflags[1] = (flags & FUNC_UNDEFINED) ? 'u' : '-';
    r.sflags[2] = (flags & FUNC_STRICT_TYPES) ? 's' : '-';
    r.sflags[3] = (flags & FUNC_PROTOTYPE) ? 'p' : '-';
    r.sflags[5] = (flags & FUNC_TRUE_VARARGS) ? 'V' : '-';
    r.sflags[6] = (flags & FUNC_VARARGS) ? 'v' : '-';
    r.sflags[7] = '\0';

    r.inherited = (flags & FUNC_INHERITED) != 0;
    if (r.inherited) {
      low = 0;
      high = prog->num_inherited - 1;
      while (high > low) {
        mid = (low + high + 1) / 2;
        if (prog->inherit[mid].function_index_offset > runtime_index) {
          high = mid - 1;
        } else {
          low = mid;
        }
      }
      r.inh_low = low;
      r.inh_fio = runtime_index - prog->inherit[low].function_index_offset;
      r.inh_vio = prog->inherit[low].variable_index_offset;
    } else {
      r.offset = runtime_index - prog->last_inherited;
      r.locals = func_entry->num_local;
      r.args = func_entry->num_arg;
      r.def_args = func_entry->num_arg - func_entry->min_arg;
      for (int j = 0; j < func_entry->num_arg; j++) {
        if (func_entry->default_args_findex[j] != 0) {
          r.defmap += fmt::format(FMT_STRING(" {}:{}"), j, func_entry->default_args_findex[j]);
        }
      }
    }
    rows.push_back(std::move(r));
  }
}

void dump_prog(program_t* prog, FILE* f, int flags) {
  int i;

  fprintf(f, "NAME: /%s\n", prog->filename);
  fprintf(f, "INHERITS:\n");
  fprintf(f, "      name                    fio    vio\n");
  fprintf(f, "      ----------------        ---    ---\n");

  for (i = 0; i < prog->num_inherited; i++) {
    fprintf(f, "\t%-20s  %5d  %5d\n", prog->inherit[i].prog->filename,
            prog->inherit[i].function_index_offset, prog->inherit[i].variable_index_offset);
  }
  fprintf(f, "FUNCTIONS:\n");
  fprintf(f,
          "      name                      offset  mods   flags   fio  vio # locals  # args # def "
          "args\n");
  fprintf(f,
          "      ------------------------- ------  ----  -------  ---  --- --------  ------ "
          "----------\n");
  std::vector<FnTabRow> rows;
  fn_table_rows(prog, rows);
  for (const auto& r : rows) {
    if (r.inherited) {
      fprintf(f, "%4d: %-24s  %6d  %4s  %7s  %3d %3d\n", r.index, r.name, r.inh_low, r.smods,
              r.sflags, r.inh_fio, r.inh_vio);
    } else {
      fprintf(f, "%4d: %-24s  %6d  %4s  %7s             %7d   %5d %10d", r.index, r.name, r.offset,
              r.smods, r.sflags, r.locals, r.args, r.def_args);
      fprintf(f, " %s\n", r.defmap.c_str());
    }
  }

  dump_prog_details(prog, f, flags);
}

static const char* disassem_string(const char* str) {
  static char buf[30 * 2 + 1];
  char* b;
  int i;

  if (!str) {
    return "0";
  }

  b = buf;
  for (i = 0; i < 29; i++) {
    if (!str[i]) {
      break;
    }
    if (str[i] == '\n') {
      *b++ = '\\';
      *b++ = 'n';
    } else {
      *b++ = str[i];
    }
  }
  *b++ = 0;
  return buf;
}

#define NUM_FUNS (prog->num_functions_defined + prog->last_inherited)
#define NUM_FUNS_D prog->num_functions_defined
#define VARS prog->variable_names
#define NUM_VARS prog->num_variables_total
#define STRS prog->strings
#define NUM_STRS prog->num_strings
#define CLSS prog->classes

static const char* pushes[] = {"string", "number", "global", "local"};

static std::string function_sig_string(program_t* prog, int idx) {
  char buf[255];
  auto end = &buf[sizeof(buf) - 1];
  std::string out;

  const auto& funp = prog->function_table[idx];
  auto funflags = prog->function_flags[prog->last_inherited + idx];

  buf[0] = '\0';
  get_type_modifiers(&buf[0], end, funflags);
  out += buf;

  set_type_name_foreign(1);
  get_type_name(&buf[0], end, funp.type);
  set_type_name_foreign(0);
  out += buf;
  out += funp.funcname;

  out += "(";
  lpc_type_t* types;
  if (prog->type_start && prog->type_start[idx] != INDEX_START_NONE) {
    types = &prog->argument_types[prog->type_start[idx]];
  } else {
    types = nullptr;
  }
  if (funp.num_arg > 0) {
    if (types) {
      for (int i = 0; i < funp.num_arg; i++) {
        set_type_name_foreign(1);
        auto p = get_type_name(buf, end, types[i]);
        set_type_name_foreign(0);
        *(p - 1) = '\0';  // get rid of last space
        if (i != 0) out += ",";
        out += buf;
      }
    } else {
      out += fmt::format(FMT_STRING("args: {}"), funp.num_arg);
      if (funp.min_arg != funp.num_arg) {
        out += fmt::format(FMT_STRING(" min args: {}"), funp.min_arg);
      }
    }
  }
  out += ")";
  return out;
}

static void disassemble(DisSink& sink, char* code, int start, int end, program_t* prog, int depth) {
  extern int num_simul_efun;
  short instr;
  int i, j;
  LPC_INT iarg;
  unsigned short sarg;
  unsigned int offset;
  char *pc, buff[2048];
  int next_func;

  if (!code || !prog || start < 0 || end < start || depth > 64) {
    return;
  }

  std::vector<std::pair<uint32_t, int>> offsets;
  if (start == 0 && NUM_FUNS_D > 0 && prog->function_table && prog->function_flags) {
    offsets.reserve(static_cast<size_t>(NUM_FUNS_D));
    for (i = 0; i < NUM_FUNS_D; i++) {
      int const ri = i + prog->last_inherited;
      uint32_t const addr = (prog->function_flags[ri] & FUNC_NO_CODE)
                                ? (static_cast<uint32_t>(end) + 1u)
                                : static_cast<uint32_t>(prog->function_table[i].address);
      offsets.emplace_back(addr, i);
    }
    std::sort(offsets.begin(), offsets.end(),
              [](const std::pair<uint32_t, int>& a, const std::pair<uint32_t, int>& b) {
                return a.first < b.first || (a.first == b.first && a.second < b.second);
              });
    next_func = 0;
  } else {
    next_func = -1;
  }

  pc = code + start;
  const char* const code_end = code + end;
  auto has_bytes = [&](size_t n) -> bool {
    return pc <= code_end && static_cast<size_t>(code_end - pc) >= n;
  };
  if (!sink.line_cursor.initialized && start == 0) {
    sink.line_cursor.init(prog);
  }

  const char* last_file = nullptr;
  int last_line = 0;

  while (pc < code_end) {
    if ((next_func >= 0) &&
        (static_cast<uint32_t>(pc - code) >= offsets[static_cast<size_t>(next_func)].first)) {
      if (next_func > 0) {
        if (sink.f && last_file && last_line > 0) {
          fprintf(sink.f, "; %s:%d\n", last_file, last_line);
        }
        last_file = nullptr;
        last_line = 0;
      }
      int const func_idx = offsets[static_cast<size_t>(next_func)].second;
      const char* func_name = prog->function_table[func_idx].funcname;
      if (sink.flat_rows) {
        sink.pending_sym = func_name;
      }
      if (sink.f || sink.fns) {
        std::string sig = function_sig_string(prog, func_idx);
        if (sink.f) {
          fprintf(sink.f, "\n;; Function: %s\n", sig.c_str());
        }
        if (sink.fns) {
          sink.fns->push_back({{"sig", std::move(sig)},
                               {"name", func_name},
                               {"instructions", nlohmann::json::array()}});
          sink.cur = &sink.fns->back()["instructions"];
        }
      }

      next_func++;
      if (next_func >= static_cast<int>(offsets.size())) {
        next_func = -1;
      }
    }

    auto saved_pc = pc;
    /* pc is char* (signed on x86-64): a plain *pc++ sign-extends opcodes
     * >= 128 (F_AWAIT/F_ACATCH/F_END_ACATCH live up there), so every case
     * label for them becomes dead and the listing desyncs on the operand
     * bytes. */
    instr = EXTRACT_UCHAR(pc++);
    buff[0] = 0;
    sarg = 0;

    {
      const char* new_file = nullptr;
      int new_line = 0;
      sink.line_cursor.lookup(pc, prog, &new_file, &new_line);
      if (last_file != new_file || last_line != new_line) {
        if (sink.f && last_file && last_line > 0) {
          fprintf(sink.f, "; %s:%d\n", last_file, last_line);
        }
        last_file = new_file;
        last_line = new_line;
      }
      sink.src_file = new_file;
      sink.src_line = new_line;
    }

    size_t iaddr = (pc - 1) - code;
    if (sink.f) {
      fflush(sink.f);
      fprintf(sink.f, "%04tx: ", (pc - 1) - code);  // Address
    }

    switch (instr) {
      case F_PUSH: {
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        char* p = buff;
        char* const buff_end = buff + sizeof(buff) - 1;
        auto append = [&](auto format_str, auto&&... args) {
          if (p >= buff_end) return;
          p = fmt::format_to_n(p, buff_end - p, format_str, args...).out;
        };
        append(FMT_STRING("push "));
        i = EXTRACT_UCHAR(pc++);
        while (i--) {
          if (!has_bytes(1)) {
            append(FMT_STRING("<truncated>"));
            pc = const_cast<char*>(code_end);
            break;
          }
          j = EXTRACT_UCHAR(pc++);
          append(FMT_STRING("{} {}"), pushes[(j & PUSH_WHAT) >> 6], j & PUSH_MASK);
          if (i) {
            append(FMT_STRING(", "));
          } else {
            break;
          }
        }
        *p = '\0';
        break;
      }
        /* Single numeric arg */
      case F_BRANCH_NE:
      case F_BRANCH_GE:
      case F_BRANCH_LE:
      case F_BRANCH_EQ:
      case F_BRANCH:
      case F_BRANCH_WHEN_ZERO:
      case F_BRANCH_WHEN_NON_ZERO:
#ifdef F_LOR
      case F_LOR:
      case F_LAND:
#endif
#ifdef F_NULLISH
      case F_NULLISH:
#endif
      case F_LOR_EQ:
      case F_LAND_EQ:
      case F_NULLISH_EQ:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        offset = (pc - code) + sarg;
        sprintf(buff, "%04x (%04x)", static_cast<unsigned>(sarg), static_cast<unsigned>(offset));
        pc += 2;
        break;

      case F_NEXT_FOREACH:
      case F_BBRANCH_LT:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        offset = (pc - code) - sarg;
        sprintf(buff, "%04x (%04x)", static_cast<unsigned>(sarg), static_cast<unsigned>(offset));
        pc += 2;
        break;
      case F_FOREACH: {
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int flags = EXTRACT_UCHAR(pc++);
        const char *left = "local", *right = "local";

        if (flags & FOREACH_LEFT_GLOBAL) {
          left = "global";
        }
        if (flags & FOREACH_RIGHT_GLOBAL) {
          right = "global";
        }
        if (flags & FOREACH_REF) {
          if (flags & FOREACH_MAPPING) {
            right = "ref";
          } else {
            left = "ref";
          }
        }

        if (flags & FOREACH_MAPPING) {
          size_t const lsz = (flags & FOREACH_LEFT_GLOBAL) ? 2 : 1;
          size_t const rsz = (flags & FOREACH_RIGHT_GLOBAL) ? 2 : 1;
          if (!has_bytes(lsz + rsz)) {
            snprintf(buff, sizeof(buff), "<truncated>");
            pc = const_cast<char*>(code_end);
            break;
          }
          unsigned short lidx = 0;
          unsigned short ridx = 0;
          if (flags & FOREACH_LEFT_GLOBAL) {
            LOAD2(lidx, pc);
          } else {
            lidx = EXTRACT_UCHAR(pc++);
          }
          if (flags & FOREACH_RIGHT_GLOBAL) {
            LOAD2(ridx, pc);
          } else {
            ridx = EXTRACT_UCHAR(pc++);
          }
          snprintf(buff, sizeof(buff), "(mapping) %s %u, %s %u", left, static_cast<unsigned>(lidx),
                   right, static_cast<unsigned>(ridx));
        } else if (flags & FOREACH_RIGHT_GLOBAL) {
          left = "global";
          if (!has_bytes(2)) {
            snprintf(buff, sizeof(buff), "<truncated>");
            pc = const_cast<char*>(code_end);
            break;
          }
          unsigned short lidx = 0;
          LOAD2(lidx, pc);
          snprintf(buff, sizeof(buff), "(array | string) %s %u", left,
                   static_cast<unsigned>(lidx));
        } else {
          if (!has_bytes(1)) {
            snprintf(buff, sizeof(buff), "<truncated>");
            pc = const_cast<char*>(code_end);
            break;
          }
          snprintf(buff, sizeof(buff), "(array | string) %s %u", left,
                   static_cast<unsigned>(EXTRACT_UCHAR(pc++)));
        }
        break;
      }

      case F_BBRANCH_WHEN_ZERO:
      case F_BBRANCH_WHEN_NON_ZERO:
      case F_BBRANCH:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        offset = (pc - code) - sarg;
        sprintf(buff, "%04x (%04x)", static_cast<unsigned>(sarg), static_cast<unsigned>(offset));
        pc += 2;
        break;

#ifdef F_JUMP
      case F_JUMP:
#endif
#ifdef F_JUMP_WHEN_ZERO
      case F_JUMP_WHEN_ZERO:
      case F_JUMP_WHEN_NON_ZERO:
#endif
      case F_CATCH:
      case F_ACATCH:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        sprintf(buff, "%04x", static_cast<unsigned>(sarg));
        pc += 2;
        break;

      case F_AGGREGATE:
      case F_AGGREGATE_ASSOC:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        sprintf(buff, "%d", sarg);
        pc += 2;
        break;

      case F_MAKE_REF:
      case F_KILL_REFS:
      case F_MEMBER:
      case F_MEMBER_LVALUE:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        sprintf(buff, "%d", EXTRACT_UCHAR(pc++));
        break;

      case F_MAP_MEMBER:
      case F_MAP_MEMBER_LVALUE:
      case F_MAP_MEMBER_OPTIONAL:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        sprintf(buff, "%d", sarg);
        pc += 2;
        break;
      case F_MAP_INDEX_OPTIONAL:
        /* no operand */
        break;

      case F_EXPAND_VARARGS: {
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int which = EXTRACT_UCHAR(pc++);
        if (which) {
          sprintf(buff, "%d from top of stack", which);
        } else {
          strcpy(buff, "top of stack");
        }
      } break;

      case F_NEW_EMPTY_CLASS:
      case F_NEW_CLASS: {
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const which = EXTRACT_UCHAR(pc++);
        if (CLSS && which < prog->num_classes && STRS && CLSS[which].classname < NUM_STRS &&
            STRS[CLSS[which].classname]) {
          snprintf(buff, sizeof(buff), "%s", STRS[CLSS[which].classname]);
        } else {
          snprintf(buff, sizeof(buff), "<invalid class %d>", which);
        }
        break;
      }

      case F_CALL_FUNCTION_BY_ADDRESS: {
        if (!has_bytes(sizeof(short) + 1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        pc += sizeof(short);
        const uint8_t args = EXTRACT_UCHAR(pc++);
        if (sarg < NUM_FUNS) {
          snprintf(buff, sizeof(buff), "%s, pushed_args:%d", function_name(prog, sarg), args);
        } else {
          sprintf(buff, "<out of range %d>", sarg);
        }
      } break;

      case F_CALL_INHERITED: {
        if (!has_bytes(4)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const inh = EXTRACT_UCHAR(pc++);
        COPY_SHORT(&sarg, pc);
        pc += 3;
        program_t* newprog =
            (prog->inherit && inh < prog->num_inherited) ? prog->inherit[inh].prog : nullptr;
        if (!newprog) {
          snprintf(buff, sizeof(buff), "<invalid inherit %d>", inh);
        } else if (sarg < (newprog->num_functions_defined + newprog->last_inherited)) {
          snprintf(buff, sizeof(buff), "%30s::%-12s %5d", newprog->filename,
                   function_name(newprog, sarg), sarg);
        } else {
          snprintf(buff, sizeof(buff), "<out of range in %30s - %d>", newprog->filename, sarg);
        }
        break;
      }
      case F_GLOBAL_LVALUE:
      case F_ASSIGN_GLOBAL:
      case F_VOID_ASSIGN_GLOBAL:
      case F_GLOBAL: {
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        unsigned short iarg_u;
        LOAD2(iarg_u, pc);
        if (iarg_u < NUM_VARS) {
          snprintf(buff, sizeof(buff), "%s(%u)", variable_name(prog, iarg_u),
                   static_cast<unsigned>(iarg_u));
        } else {
          sprintf(buff, "<out of range %u >", static_cast<unsigned>(iarg_u));
        }
        break;
      }
      case F_LOOP_INCR:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        sprintf(buff, "LV%d", EXTRACT_UCHAR(pc));
        pc++;
        break;
      case F_LOCAL_OP:
      case F_INDEX_LOCAL_OP: {
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const op = EXTRACT_UCHAR(pc++);
        snprintf(buff, sizeof(buff), "%s LV%d", query_instr_name(op), EXTRACT_UCHAR(pc));
        pc++;
        break;
      }
      case F_INDEX_OP:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        snprintf(buff, sizeof(buff), "%s", query_instr_name(EXTRACT_UCHAR(pc++)));
        break;
      case F_MEMBER_OP:
      case F_MEMBER_INDEX_OP: {
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const op = EXTRACT_UCHAR(pc++);
        snprintf(buff, sizeof(buff), "%s member %d", query_instr_name(op), EXTRACT_UCHAR(pc));
        pc++;
        break;
      }
      case F_MAP_MEMBER_OP:
      case F_MAP_MEMBER_INDEX_OP: {
        if (!has_bytes(3)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const op = EXTRACT_UCHAR(pc++);
        COPY_SHORT(&sarg, pc);
        pc += 2;
        snprintf(buff, sizeof(buff), "%s key %d", query_instr_name(op), sarg);
        break;
      }
      case F_GLOBAL_OP:
      case F_INDEX_GLOBAL_OP: {
        if (!has_bytes(3)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        int const op = EXTRACT_UCHAR(pc++);
        unsigned short iarg_u;
        LOAD2(iarg_u, pc);
        if (iarg_u < NUM_VARS) {
          snprintf(buff, sizeof(buff), "%s %s(%u)", query_instr_name(op),
                   variable_name(prog, iarg_u), static_cast<unsigned>(iarg_u));
        } else {
          snprintf(buff, sizeof(buff), "%s <out of range %u >", query_instr_name(op),
                   static_cast<unsigned>(iarg_u));
        }
        break;
      }
      case F_WHILE_DEC:
        if (!has_bytes(3)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc + 1);
        offset = (pc + 1 - code) - sarg;
        sprintf(buff, "LV%d--, branch %04x (%04x)", EXTRACT_UCHAR(pc), static_cast<unsigned>(sarg),
                static_cast<unsigned>(offset));
        pc += 3;
        break;
      case F_TRANSFER_LOCAL:
      case F_LOCAL:
      case F_LOCAL_LVALUE:
      case F_VOID_ASSIGN_LOCAL:
      case F_ASSIGN_LOCAL:
      case F_REF:
      case F_REF_LVALUE:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        sprintf(buff, "LV%d", EXTRACT_UCHAR(pc));
        pc++;
        break;
      case F_LOOP_COND_NUMBER:
        if (!has_bytes(3 + sizeof(LPC_INT))) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        i = EXTRACT_UCHAR(pc++);
        COPY_INT(&iarg, pc);
        pc += sizeof(LPC_INT);
        COPY_SHORT(&sarg, pc);
        offset = (pc - code) - sarg;
        pc += 2;
        sprintf(buff, "LV%d < %" LPC_INT_FMTSTR_P " branch back %04x (%04x)", i, iarg, sarg,
                offset);
        break;
      case F_LOOP_COND_LOCAL:
        if (!has_bytes(4)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        i = EXTRACT_UCHAR(pc++);
        iarg = EXTRACT_UCHAR(pc++); /* local index is an unsigned byte */
        COPY_SHORT(&sarg, pc);
        offset = (pc - code) - sarg;
        pc += 2;
        sprintf(buff, "LV%d < LV%" LPC_INT_FMTSTR_P " bbranch_when_non_zero %04x (%04x)", i, iarg,
                sarg, offset);
        break;
      case F_STRING:
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        if (sarg < NUM_STRS && STRS) {
          sprintf(buff, "\"%s\"", disassem_string(STRS[sarg]));
        } else {
          sprintf(buff, "<out of range %d>", sarg);
        }
        pc += 2;
        break;
      case F_SHORT_STRING:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        if (EXTRACT_UCHAR(pc) < NUM_STRS && STRS) {
          sprintf(buff, "\"%s\"", disassem_string(STRS[EXTRACT_UCHAR(pc)]));
        } else {
          sprintf(buff, "<out of range %d>", EXTRACT_UCHAR(pc));
        }
        pc++;
        break;
      case F_SIMUL_EFUN:
        if (!has_bytes(3)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&sarg, pc);
        if (sarg >= num_simul_efun || !simuls[sarg].func) {
          snprintf(buff, sizeof(buff), "<invalid %d> %u", sarg,
                   static_cast<unsigned>(EXTRACT_UCHAR(pc + 2)));
        } else {
          snprintf(buff, sizeof(buff), "\"%s\" args: %u", simuls[sarg].func->funcname,
                   static_cast<unsigned>(EXTRACT_UCHAR(pc + 2)));
        }
        pc += 3;
        break;

      case F_FUNCTION_CONSTRUCTOR:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        switch (EXTRACT_UCHAR(pc++)) {
          case FP_SIMUL:
            if (!has_bytes(2)) {
              snprintf(buff, sizeof(buff), "<truncated>");
              pc = const_cast<char*>(code_end);
              break;
            }
            LOAD_SHORT(sarg, pc);
            snprintf(buff, sizeof(buff), "<simul_efun> \"%s\"",
                     (sarg < num_simul_efun && simuls[sarg].func) ? simuls[sarg].func->funcname
                                                                  : "<removed>");
            break;
          case FP_EFUN:
            if (!has_bytes(2)) {
              snprintf(buff, sizeof(buff), "<truncated>");
              pc = const_cast<char*>(code_end);
              break;
            }
            LOAD_SHORT(sarg, pc);
            snprintf(buff, sizeof(buff), "<efun> %s", query_instr_name(sarg));
            break;
          case FP_LOCAL:
            if (!has_bytes(2)) {
              snprintf(buff, sizeof(buff), "<truncated>");
              pc = const_cast<char*>(code_end);
              break;
            }
            LOAD_SHORT(sarg, pc);
            if (sarg < NUM_FUNS) {
              snprintf(buff, sizeof(buff), "<local_fun> %s", function_name(prog, sarg));
            } else {
              sprintf(buff, "<local_fun> <out of range %d>", sarg);
            }
            break;
          case FP_FUNCTIONAL:
          case FP_FUNCTIONAL | FP_NOT_BINDABLE: {
            if (!has_bytes(3)) {
              snprintf(buff, sizeof(buff), "<truncated>");
              pc = const_cast<char*>(code_end);
              break;
            }
            uint8_t num_args = EXTRACT_UCHAR(pc++);
            uint16_t size;
            LOAD_SHORT(size, pc);
            sprintf(buff, "<functional, %d args>: Code size: %d,", num_args, size);
            break;
          }
          case FP_ANONYMOUS:
          case FP_ANONYMOUS | FP_NOT_BINDABLE:
            if (!has_bytes(4)) {
              snprintf(buff, sizeof(buff), "<truncated>");
              pc = const_cast<char*>(code_end);
              break;
            }
            COPY_SHORT(&sarg, &pc[2]);
            snprintf(buff, sizeof(buff),
                     "<anonymous function, %u args, %u locals, ends at "
                     "%04tu>\nCode:",
                     static_cast<unsigned>(EXTRACT_UCHAR(pc)),
                     static_cast<unsigned>(EXTRACT_UCHAR(pc + 1)), (pc + 4 + sarg - code));
            pc += 4;
            break;
        }
        break;
      case F_SHORT_INT: {
        short iarg_tmp;

        if (!has_bytes(sizeof(iarg_tmp))) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_SHORT(&iarg_tmp, pc);
        sprintf(buff, "short %d", iarg_tmp);
        pc += sizeof(iarg_tmp);
        break;
      };
      case F_NUMBER: {
        LPC_INT iarg_tmp;

        if (!has_bytes(sizeof(LPC_INT))) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_INT(&iarg_tmp, pc);
        sprintf(buff, "%" LPC_INT_FMTSTR_P, iarg_tmp);
        pc += sizeof(LPC_INT);
        break;
      }
      case F_REAL: {
        LPC_FLOAT farg;

        if (!has_bytes(sizeof(LPC_FLOAT))) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        COPY_FLOAT(&farg, pc);
        sprintf(buff, "%" LPC_FLOAT_FMTSTR_P, farg);
        pc += sizeof(LPC_FLOAT);
        break;
      }
      case F_SSCANF:
      case F_PARSE_COMMAND:
      case F_BYTE:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        sprintf(buff, "%d", EXTRACT_UCHAR(pc));
        pc++;
        break;

      case F_NBYTE:
        if (!has_bytes(1)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        sprintf(buff, "-%d", EXTRACT_UCHAR(pc));
        pc++;
        break;

      case F_SWITCH: {
        unsigned char ttype;
        unsigned short stable, etable, def;
        unsigned int addr;
        char* aptr;
        char* parg;

        if (!has_bytes(7)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        ttype = EXTRACT_UCHAR(pc);
        COPY_SHORT(&stable, pc + 1);
        COPY_SHORT(&etable, pc + 3);
        COPY_SHORT(&def, pc + 5);
        addr = static_cast<unsigned int>(pc - code);
        aptr = pc;
        unsigned int const tstart = addr + stable;
        unsigned int const tend = addr + etable;
        if (addr + 7 > tstart || tstart > tend || tend > static_cast<unsigned int>(end)) {
          snprintf(buff, sizeof(buff), "<invalid switch table>");
          pc = const_cast<char*>(code_end);
          break;
        }

        nlohmann::json swrow;
        if (sink.fns && sink.cur != nullptr) {
          swrow = {{"a", iaddr}, {"m", "switch"}, {"cases", nlohmann::json::array()}};
          if (sink.src_line > 0 && sink.src_file != nullptr) {
            swrow["f"] = sink.src_file;
            swrow["l"] = sink.src_line;
          }
        }
        if (sink.f) fprintf(sink.f, "switch\n");
        if (sink.f) {
          fprintf(sink.f, "      type: %02x table: %04x-%04x deflt: %04x\n",
                  static_cast<unsigned>(ttype), tstart, tend, addr + def);
        }
        if (sink.fns && sink.cur != nullptr) {
          swrow["type"] = ttype;
          swrow["tstart"] = tstart;
          swrow["tend"] = tend;
          swrow["deflt"] = addr + def;
          sink.cur->push_back(std::move(swrow));
        }
        if (sink.flat_rows) {
          DisasmRow row;
          row.addr = iaddr;
          row.mnemonic = "switch";
          if (sink.src_line > 0 && sink.src_file != nullptr) {
            row.file = sink.src_file;
            row.line = sink.src_line;
          }
          if (sink.pending_sym && *sink.pending_sym) {
            row.sym = sink.pending_sym;
          }
          sink.pending_sym = nullptr;
          sink.flat_rows->push_back(std::move(row));
        }
        disassemble(sink, code, static_cast<int>(addr + 7), static_cast<int>(tstart), prog,
                    depth + 1);

        nlohmann::json* swcases = nullptr;
        if (sink.fns && sink.cur != nullptr) {
          for (auto& r : *sink.cur) {
            if (r.contains("a") && r["a"] == iaddr && r["m"] == "switch") {
              swcases = &r["cases"];
              break;
            }
          }
        }

        if (sink.f) {
          fprintf(sink.f, "      switch table (for %04x)\n", static_cast<unsigned>(pc - code - 1));
        }
        if (ttype == 0xfe) {
          ttype = 0; /* direct lookup */
        } else if (ttype >> 4 == 0xf) {
          ttype = 1; /* normal int */
        } else {
          ttype = 2; /* string */
        }

        pc += stable;
        char* const table_end = aptr + etable;
        if (ttype == 0) {
          i = 0;
          if (pc + sizeof(LPC_INT) <= table_end) {
            while (pc + 2 + sizeof(LPC_INT) <= table_end) {
              COPY_SHORT(&sarg, pc);
              if (sink.f) fprintf(sink.f, "\t%2d: %04x\n", i, addr + sarg);
              if (swcases) swcases->push_back({{"i", i}, {"to", addr + sarg}});
              i++;
              pc += 2;
            }
            if (pc + sizeof(LPC_INT) <= table_end) {
              COPY_INT(&iarg, pc);
              if (sink.f) fprintf(sink.f, "\tminval = %" LPC_INT_FMTSTR_P "\n", iarg);
              if (swcases) swcases->push_back({{"minval", iarg}});
              pc += sizeof(LPC_INT);
            }
          }
          pc = table_end;
        } else {
          while (pc + 2 + sizeof(LPC_INT) <= table_end) {
            LPC_INT key;
            COPY_INT(&key, pc);
            parg = reinterpret_cast<char*>(static_cast<POINTER_INT>(key));
            COPY_SHORT(&sarg, pc + sizeof(LPC_INT));
            if (ttype == 1 || !parg) {
              if (sarg == 1) {
                if (sink.f) fprintf(sink.f, "\t%-4p\t<range start>\n", parg);
                if (swcases) swcases->push_back({{"key", key}, {"range_start", true}});
              } else {
                if (sink.f) fprintf(sink.f, "\t%-4p\t%04x\n", parg, addr + sarg);
                if (swcases) swcases->push_back({{"key", key}, {"to", addr + sarg}});
              }
            } else {
              if (sink.f) fprintf(sink.f, "\t\"%s\"\t%04x\n", disassem_string(parg), addr + sarg);
              if (swcases) {
                swcases->push_back({{"key", disassem_string(parg)}, {"to", addr + sarg}});
              }
            }
            pc += 2 + sizeof(LPC_INT);
          }
          pc = table_end;
        }
        continue;
      }
      case F_EFUNV: {
        if (!has_bytes(3)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        short efun;
        LOAD_SHORT(efun, pc);
        pc++;
        snprintf(buff, sizeof(buff), "EFUN: %s(%d)", query_instr_name(efun), efun);
        break;
      }
      case F_EFUN0:
      case F_EFUN1:
      case F_EFUN2:
      case F_EFUN3: {
        if (!has_bytes(2)) {
          snprintf(buff, sizeof(buff), "<truncated>");
          pc = const_cast<char*>(code_end);
          break;
        }
        short efun;
        LOAD_SHORT(efun, pc);
        snprintf(buff, sizeof(buff), "EFUN: %s(%d)", query_instr_name(efun), efun);
        break;
      }
      case 0:
        if (sink.f) fprintf(sink.f, "*** zero opcode ***\n");
        if (sink.fns && sink.cur != nullptr) {
          sink.cur->push_back({{"a", iaddr}, {"m", "*** zero opcode ***"}});
        }
        if (sink.flat_rows) {
          DisasmRow row;
          row.addr = iaddr;
          row.mnemonic = "*** zero opcode ***";
          if (sink.pending_sym && *sink.pending_sym) {
            row.sym = sink.pending_sym;
          }
          sink.pending_sym = nullptr;
          sink.flat_rows->push_back(std::move(row));
        }
        continue;
      default:
        // fprintf(f, "*** %s (%d) ***\n", query_instr_name(instr), instr);
        // continue;
        break;
    }
    {
      // Same overflow shape as the F_PUSH case above: this prints the raw
      // byte encoding of the CURRENT instruction, whose length (pc -
      // saved_pc) scales with however many packed descriptors it holds
      // (up to ~257 bytes for a maximal F_PUSH) -- well past what
      // 256/3 hex bytes ("XX ", 3 chars each) can hold.
      // fmt::format_to_n does NOT null-terminate; reserve the last byte so
      // there's always room for one (tmp is freshly zero-initialized above,
      // but relying on that alone would mean a full-256-byte fill leaves no
      // terminator within the array for the "%s" reads below).
      char tmp[256 + 1] = {};
      char* p = &tmp[0];
      char* const tmp_end = tmp + sizeof(tmp) - 1;
      while (saved_pc != pc && p < tmp_end) {
        p = fmt::format_to_n(p, tmp_end - p, FMT_STRING("{:02X} "),
                             static_cast<unsigned char>(*saved_pc++))
                .out;
      }
      *p = '\0';
      if (sink.f) {
        fprintf(sink.f, " %-25s", tmp);  // byte code in HEX
        fprintf(sink.f, " %-35s; %s\n", query_instr_name(instr), buff);
      }
      if (sink.fns && sink.cur != nullptr) {
        nlohmann::json row = {{"a", iaddr},
                              {"x", tmp},
                              {"m", query_instr_name(instr)},
                              {"o", buff}};
        if (sink.src_line > 0 && sink.src_file != nullptr) {
          row["f"] = sink.src_file;
          row["l"] = sink.src_line;
        }
        sink.cur->push_back(std::move(row));
      }
      if (sink.flat_rows) {
        while (p > tmp && *(p - 1) == ' ') {
          p--;
        }
        *p = '\0';
        DisasmRow row;
        row.addr = iaddr;
        row.bytes = tmp;
        row.mnemonic = query_instr_name(instr);
        row.operands = buff;
        if (sink.src_line > 0 && sink.src_file != nullptr) {
          row.file = sink.src_file;
          row.line = sink.src_line;
        }
        if (sink.pending_sym && *sink.pending_sym) {
          row.sym = sink.pending_sym;
        }
        sink.pending_sym = nullptr;
        sink.flat_rows->push_back(std::move(row));
      }
    }
  }

  // print last line
  if (sink.f) fprintf(sink.f, "; %s:%d\n", last_file ? last_file : "(null)", last_line);
}

#define INCLUDE_DEPTH 10

static void dump_line_numbers(FILE* f, program_t* prog) {
  lpc_file_info_t* fi;
  unsigned char* li_start;
  unsigned char* li_end;
  unsigned char* li;
  int addr;
  int sz;
  ADDRESS_TYPE s;

  if (!prog->line_info) {
    fprintf(f, "Failed to load line numbers\n");
    return;
  }

  fi = prog->file_info;
  /* fi[0] is the allocation size in bytes; fi[1] is the offset in
   * lpc_file_info_t units to the line-number bytes. */
  li_end = reinterpret_cast<unsigned char*>((reinterpret_cast<char*>(fi)) + fi[0]);
  li_start = reinterpret_cast<unsigned char*>(fi + fi[1]);

  fi += 2;
  fprintf(f, "\nabsolute line -> (file, line) table:\n");
  while (fi < reinterpret_cast<lpc_file_info_t*>(li_start)) {
    fprintf(f, "%d lines from %d [%s]\n", fi[0], fi[1], prog->strings[fi[1] - 1]);
    fi += 2;
  }

  li = li_start;
  addr = 0;
  fprintf(f, "\naddress -> absolute line table:\n");
  while (li < li_end) {
    sz = *li++;
#if !defined(USE_32BIT_ADDRESSES)
    COPY_SHORT(&s, li);
#else
    COPY4(&s, li);
#endif
    li += sizeof(ADDRESS_TYPE);
    fprintf(f, "%04x-%04x: %i\n", addr, addr + sz - 1, s);
    addr += sz;
  }
}

// ---------------------------------------------------------------------------
// JSON-native dump (lpcc --json bytecode). Same emissions as the text form:
// the instruction stream comes from the SAME disassemble() switch via the
// json sink backend; the tables share fn_table_rows(); the line-table walk
// mirrors dump_line_numbers() (kept adjacent -- change both together).
// ---------------------------------------------------------------------------

static nlohmann::json prog_details_json(program_t* prog, int flags) {
  nlohmann::json p;
  p["file"] = prog->filename;

  p["globals"] = nlohmann::json::array();
  for (int i = 0; i < prog->num_variables_total; i++) {
    p["globals"].push_back({{"i", i}, {"name", variable_name(prog, i)}});
  }

  int variable_runtime_index = 0;
  if (prog->num_inherited > 0) {
    variable_runtime_index = prog->inherit[prog->num_inherited - 1].variable_index_offset +
                             prog->inherit[prog->num_inherited - 1].prog->num_variables_total;
  }
  p["variables"] = nlohmann::json::array();
  for (int i = 0; i < prog->num_variables_defined; i++) {
    char buf[255];
    auto end = &buf[sizeof(buf) - 1];
    set_type_name_foreign(1);
    get_type_name(&buf[0], end, prog->variable_types[i]);
    set_type_name_foreign(0);
    p["variables"].push_back({{"i", variable_runtime_index + i},
                              {"decl", std::string(buf) + prog->variable_table[i]}});
  }

  p["strings"] = nlohmann::json::array();
  for (int i = 0; i < prog->num_strings; i++) {
    p["strings"].push_back({{"i", i}, {"text", prog->strings[i]}});
  }

  if (flags & 1) {
    nlohmann::json fns = nlohmann::json::array();
    // Preamble entry catches any rows before the first function header
    // (dropped below if none appear).
    fns.push_back({{"sig", ""}, {"name", ""}, {"instructions", nlohmann::json::array()}});
    DisSink sink;
    sink.fns = &fns;
    sink.cur = &fns.back()["instructions"];
    disassemble(sink, prog->program, 0, prog->program_size, prog);
    if (!fns.empty() && fns[0]["name"] == "" && fns[0]["instructions"].empty()) {
      fns.erase(fns.begin());
    }
    p["functions"] = std::move(fns);
  }

  if ((flags & 2) && prog->line_info != nullptr && prog->file_info != nullptr) {
    // Mirrors dump_line_numbers()'s walk.
    lpc_file_info_t* fi = prog->file_info;
    // Same bounds as dump_line_numbers(): fi[0] bytes, fi[1] words.
    auto* li_end = reinterpret_cast<unsigned char*>((reinterpret_cast<char*>(fi)) + fi[0]);
    auto* li_start = reinterpret_cast<unsigned char*>(fi + fi[1]);

    p["line_files"] = nlohmann::json::array();
    for (lpc_file_info_t* q = fi + 2; q < reinterpret_cast<lpc_file_info_t*>(li_start); q += 2) {
      p["line_files"].push_back({{"lines", q[0]}, {"file", prog->strings[q[1] - 1]}});
    }

    p["line_ranges"] = nlohmann::json::array();
    unsigned char* li = li_start;
    int addr = 0;
    while (li < li_end) {
      int sz = *li++;
      ADDRESS_TYPE s;
#if !defined(USE_32BIT_ADDRESSES)
      COPY_SHORT(&s, li);
#else
      COPY4(&s, li);
#endif
      li += sizeof(ADDRESS_TYPE);
      p["line_ranges"].push_back({{"from", addr}, {"to", addr + sz - 1}, {"line", s}});
      addr += sz;
    }
  }
  return p;
}

std::vector<DisasmRow> disassemble_program_rows_vec(program_t* prog) {
  std::vector<DisasmRow> rows;
  if (!prog) {
    return rows;
  }
  rows.reserve(static_cast<size_t>(prog->program_size) / 2);
  DisSink sink;
  sink.flat_rows = &rows;
  disassemble(sink, prog->program, 0, prog->program_size, prog);
  return rows;
}

static void collect_programs_json(program_t* prog, int flags, nlohmann::json& out) {
  out.push_back(prog_details_json(prog, flags));
  for (int i = 0; i < prog->num_inherited; i++) {
    collect_programs_json(prog->inherit[i].prog, flags, out);
  }
}

nlohmann::json dump_prog_json(program_t* prog, int flags) {
  nlohmann::json j;
  j["name"] = std::string("/") + prog->filename;

  j["inherits"] = nlohmann::json::array();
  for (int i = 0; i < prog->num_inherited; i++) {
    j["inherits"].push_back({{"name", prog->inherit[i].prog->filename},
                             {"fio", prog->inherit[i].function_index_offset},
                             {"vio", prog->inherit[i].variable_index_offset}});
  }

  j["functions_table"] = nlohmann::json::array();
  std::vector<FnTabRow> rows;
  fn_table_rows(prog, rows);
  for (const auto& r : rows) {
    nlohmann::json e = {{"i", r.index}, {"name", r.name}, {"mods", r.smods},
                        {"flags", r.sflags}, {"inherited", r.inherited}};
    if (r.inherited) {
      e["inh"] = r.inh_low;
      e["fio"] = r.inh_fio;
      e["vio"] = r.inh_vio;
    } else {
      e["offset"] = r.offset;
      e["locals"] = r.locals;
      e["args"] = r.args;
      e["def_args"] = r.def_args;
      if (!r.defmap.empty()) e["defmap"] = r.defmap;
    }
    j["functions_table"].push_back(std::move(e));
  }

  j["programs"] = nlohmann::json::array();
  collect_programs_json(prog, flags, j["programs"]);
  return j;
}

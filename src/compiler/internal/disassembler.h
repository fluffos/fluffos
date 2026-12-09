#ifndef COMPILER_INTERNAL_DISASSEMBLER_H
#define COMPILER_INTERNAL_DISASSEMBLER_H

#include <cstdio>  // for FILE
#include <string>
#include <vector>

#include <nlohmann/json_fwd.hpp>

void dump_prog(struct program_t* prog, FILE* f, int flags);

// JSON-native form of the same dump (lpcc --json bytecode): the model the
// text format is a rendering of. Shape:
//   { name, inherits:[{name,fio,vio}],
//     functions_table:[{i,name,mods,flags,inherited, then per-kind fields}],
//     programs:[{file, globals:[{i,name}], variables:[{i,decl}],
//                strings:[{i,text}],
//                functions:[{sig,name,instructions:[{a,x,m,o,f,l}...]}],
//                line_files:[{lines,file}], line_ranges:[{from,to,line}]}] }
// (top program first, then each inherited program's dump, matching the text
// recursion order). flags as dump_prog: 1 = disassemble, 2 = line tables.
nlohmann::json dump_prog_json(struct program_t* prog, int flags);

// The instructions of ONE program (not its inherits), flat, in address order:
// [{a, x, m, o, f?, l?, sym?}...] -- the rows dump_prog_json() puts under each
// function, with `sym` (the function name) on a function's first row. Reads
// the program only; safe on a live program (the debugger's disassemble).
nlohmann::json disassemble_program_rows(struct program_t* prog);

struct DisasmRow {
  size_t addr = 0;
  std::string bytes;
  std::string mnemonic;
  std::string operands;
  const char* file = nullptr;  // borrowed from prog->strings / prog->filename
  int line = 0;
  const char* sym = nullptr;   // borrowed from prog->function_table[i].funcname
};

// Same instruction rows as disassemble_program_rows(), without building
// intermediate nlohmann::json objects (used and cached by the debugger).
std::vector<DisasmRow> disassemble_program_rows_vec(struct program_t* prog);

#endif  // COMPILER_INTERNAL_DISASSEMBLER_H

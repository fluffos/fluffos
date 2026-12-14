#include "base/std.h"

#include "compiler/internal/lexer_rules_pp.h"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>  // memchr (embedded-NUL rejection in lpc_lex_on_directive)
#include <new>  // placement new (EsPendingCall lands on the arena)

#include "compiler/internal/compiler.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/lexer_scan.h"
#include "compiler/internal/lexer_utils.h"
// grammar_rules.h must precede grammar.autogen.h (decl_t/func_block_t);
// needed for the token ids and YYSTYPE the #if token evaluator consumes.
#include "compiler/internal/grammar_rules.h"
#include "compiler/internal/grammar.autogen.h"

ScratchString normalize_filename(const char* filename) {
  if (!filename) return ScratchString("/unknown");
  if (filename[0] == '/') return ScratchString(filename);
  ScratchString r("/");
  r += filename;
  return r;
}

std::string_view trim(std::string_view s) {
  size_t a = s.find_first_not_of(" \t\r");
  if (a == std::string_view::npos) return "";
  size_t b = s.find_last_not_of(" \t\r");
  return s.substr(a, b - a + 1);
}

// A directive's captured text, fed to the shared classifier one unit at a
// time. Every consumed byte lands in `unit` in order, so the caller can
// take the unit's raw spelling or replace it.
namespace {
// Captured text -- an expansion's argument list, a macro body -- classified
// one unit at a time. peek() never consumes; advance() consumes exactly one
// byte and records it, so `unit` holds the raw spelling of whatever
// scan_one_unit() just decided on.
//
// This is expansion-time text: no scanner is running over it, which is why
// these walkers need the classifier rather than the DFA.
struct CapturedTextSrc {
  std::string_view s;
  size_t i = 0;
  size_t consumed = 0;
  ScratchString unit;

  int peek(int k) const {
    size_t at = i + static_cast<size_t>(k);
    return at < s.size() ? static_cast<unsigned char>(s[at]) : 0;
  }
  void advance() {
    if (i < s.size()) keep(static_cast<unsigned char>(s[i++]));
  }
  void keep(int c) {
    unit += static_cast<char>(c);
    consumed++;
  }
};

// Advance past a preprocessor numeric token (including float exponents like
// 1e-6, 1.5e-3, 1.e3, 0xff, 0b1, and leading .5) while NEVER consuming '..',
// so range expressions like arr[0..x] still expose `x` for expansion.
size_t scan_pp_number(std::string_view s, size_t pos) {
  if (pos >= s.size()) return pos;
  unsigned char c0 = static_cast<unsigned char>(s[pos]);
  if (c0 == '.') {
    if (pos + 1 >= s.size() || !std::isdigit(static_cast<unsigned char>(s[pos + 1]))) {
      return pos;
    }
    pos++;
  } else if (!std::isdigit(c0)) {
    return pos;
  }
  while (pos < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[pos]);
    if (std::isalnum(c) || c == '_') {
      if ((c == 'e' || c == 'E') && pos + 2 < s.size() &&
          (s[pos + 1] == '+' || s[pos + 1] == '-') &&
          std::isdigit(static_cast<unsigned char>(s[pos + 2]))) {
        pos += 2;
        continue;
      }
      pos++;
      continue;
    }
    if (c == '.' && pos + 1 < s.size() && s[pos + 1] != '.') {
      unsigned char next = static_cast<unsigned char>(s[pos + 1]);
      if (std::isdigit(next) || next == 'e' || next == 'E') {
        pos++;
        continue;
      }
    }
    break;
  }
  return pos;
}

// Explicit template-literal nesting state for textual substitution/expansion:
// literal text between '`' and "${" / '`' is copied verbatim (quotes `"`/`'`
// do NOT start string/char literals inside template text and parameters/macros
// do NOT expand there), while `${...}` is ordinary code tracked by brace depth.
struct TemplateScanState {
  struct Level {
    bool in_expr = false;
    int brace_depth = 0;
  };
  std::vector<Level> stack;

  bool in_template_text() const { return !stack.empty() && !stack.back().in_expr; }
  bool in_template_expr() const { return !stack.empty() && stack.back().in_expr; }

  size_t advance_template_text(std::string_view s, size_t pos, ScratchString& out) {
    char ch = s[pos];
    if (ch == '\\') {
      out += ch;
      if (pos + 1 < s.size()) {
        out += s[pos + 1];
        return pos + 2;
      }
      return pos + 1;
    }
    if (ch == '`') {
      out += ch;
      stack.pop_back();
      return pos + 1;
    }
    if (ch == '$' && pos + 1 < s.size() && s[pos + 1] == '{') {
      out.append("${", 2);
      stack.back().in_expr = true;
      stack.back().brace_depth = 0;
      return pos + 2;
    }
    out += ch;
    return pos + 1;
  }

  void on_code_char(char ch) {
    if (ch == '`') {
      stack.push_back(Level{false, 0});
    } else if (in_template_expr()) {
      if (ch == '{') {
        stack.back().brace_depth++;
      } else if (ch == '}') {
        if (stack.back().brace_depth == 0) {
          stack.back().in_expr = false;
        } else {
          stack.back().brace_depth--;
        }
      }
    }
  }
};
}  // namespace


ScratchString stringize(std::string_view s) {
  ScratchString r("\"");
  for (char c : s) {
    if (c == '"' || c == '\\') {
      r += '\\';
    }
    r += c;
  }
  r += '"';
  return r;
}

ScratchVector<ScratchString> collect_args(std::string_view text, size_t& i, bool* closed) {
  ScratchVector<ScratchString> args;
  ScratchString arg;
  int depth = 0;
  if (closed != nullptr) *closed = false;
  CapturedTextSrc src{text, i};
  for (;;) {
    src.unit.clear();
    lpc_lex::UnitInfo u = lpc_lex::scan_one_unit(src);
    if (u.unit == lpc_lex::Unit::kEof) break;
    if (u.unit == lpc_lex::Unit::kBlockComment || u.unit == lpc_lex::Unit::kLineComment) {
      arg += ' ';
      continue;
    }
    if (u.unit != lpc_lex::Unit::kOrdinary) {
      arg += src.unit;  // a literal's raw spelling; nothing in it is syntax
      continue;
    }
    char c = u.ch;
    if (c == '(') {
      depth++;
      arg += c;
    } else if (c == ')') {
      if (depth == 0) {
        args.emplace_back(trim(arg));
        if (closed != nullptr) *closed = true;
        break;
      }
      depth--;
      arg += c;
    } else if (c == ',' && depth == 0) {
      args.emplace_back(trim(arg));
      arg.clear();
    } else if (c == '\r') {
      if (src.peek(0) != '\n') arg += ' ';
    } else {
      arg += (c == '\n') ? ' ' : c;
    }
  }
  i = src.i;
  return args;
}

bool pp_check_macro_arity(std::string_view /*name*/, const PpMacro& m,
                          const ScratchVector<ScratchString>& args) {
  if (m.params.empty()) {
    if (args.size() == 1 && args[0].empty()) {
      return true;
    }
    lexerror("Wrong number of macro arguments");
    return false;
  }
  if (args.size() != m.params.size()) {
    lexerror("Wrong number of macro arguments");
    return false;
  }
  return true;
}

ScratchString paste_tokens(std::string_view temp) {
  ScratchString result;
  TemplateScanState tmpl;
  size_t i = 0;
  while (i < temp.size()) {
    if (tmpl.in_template_text()) {
      i = tmpl.advance_template_text(temp, i, result);
      continue;
    }
    if (temp[i] == '"' || temp[i] == '\'') {
      CapturedTextSrc lit{temp, i};
      lpc_lex::scan_one_unit(lit);
      result += lit.unit;
      i = lit.i;
      continue;
    }

    size_t j = i;
    while (j < temp.size() && (temp[j] == ' ' || temp[j] == '\t')) {
      j++;
    }
    if (j + 1 < temp.size() && temp[j] == '#' && temp[j + 1] == '#') {
      while (!result.empty() && (result.back() == ' ' || result.back() == '\t')) result.pop_back();
      j += 2;
      while (j < temp.size() && (temp[j] == ' ' || temp[j] == '\t')) {
        j++;
      }
      i = j;
      continue;
    }
    if (j > i) {
      result.append(temp.data() + i, j - i);
      i = j;
      continue;
    }
    tmpl.on_code_char(temp[i]);
    result += temp[i++];
  }
  return result;
}

ScratchString substitute(std::string_view body, const std::vector<std::string>& params,
                         const ScratchVector<ScratchString>& args,
                         const ScratchVector<ScratchString>* expanded_args) {
  // C parameter-substitution selection: a parameter that is an operand
  // of # (handled in the stringize branch) or ## gets the RAW argument
  // spelling; any other use gets the macro-expanded form when the
  // caller supplied one (expanded_args non-null; the rescan-driven
  // expansion path does), else raw.
  auto pasted_operand = [&body](size_t tok_start, size_t tok_end) {
    size_t k = tok_start;
    while (k > 0 && (body[k - 1] == ' ' || body[k - 1] == '\t')) {
      k--;
    }
    bool before = (k >= 2 && body[k - 1] == '#' && body[k - 2] == '#');
    size_t f = tok_end;
    while (f < body.size() && (body[f] == ' ' || body[f] == '\t')) {
      f++;
    }
    bool after = (f + 1 < body.size() && body[f] == '#' && body[f + 1] == '#');
    return before || after;
  };

  ScratchString temp;
  TemplateScanState tmpl;
  size_t i = 0;
  while (i < body.size()) {
    if (tmpl.in_template_text()) {
      i = tmpl.advance_template_text(body, i, temp);
      continue;
    }
    if (body[i] == '#') {
      if (i + 1 < body.size() && body[i + 1] == '#') {
        temp += "##";
        i += 2;
        continue;
      }

      size_t j = i + 1;
      while (j < body.size() && (body[j] == ' ' || body[j] == '\t')) {
        j++;
      }

      size_t start = j;
      while (j < body.size() &&
             (std::isalnum(static_cast<unsigned char>(body[j])) || body[j] == '_')) {
        j++;
      }
      std::string_view ident = body.substr(start, j - start);

      bool replaced = false;
      for (size_t p = 0; p < params.size() && p < args.size(); p++) {
        if (ident == params[p]) {
          temp += stringize(args[p]);
          replaced = true;
          i = j;
          break;
        }
      }
      if (replaced) {
        continue;
      }
    }

    if (std::isalpha(static_cast<unsigned char>(body[i])) || body[i] == '_') {
      size_t start = i;
      while (i < body.size() &&
             (std::isalnum(static_cast<unsigned char>(body[i])) || body[i] == '_')) {
        i++;
      }
      std::string_view tok = body.substr(start, i - start);
      bool replaced = false;
      for (size_t p = 0; p < params.size() && p < args.size(); p++) {
        if (tok == params[p]) {
          if (expanded_args != nullptr && p < expanded_args->size() && !pasted_operand(start, i)) {
            temp += (*expanded_args)[p];
          } else {
            temp += args[p];
          }
          replaced = true;
          break;
        }
      }
      if (!replaced) {
        temp += tok;
      }
      continue;
    }

    if (body[i] == '"' || body[i] == '\'') {
      CapturedTextSrc lit{body, i};
      lpc_lex::scan_one_unit(lit);
      temp += lit.unit;
      i = lit.i;
      continue;
    }

    size_t num_end = scan_pp_number(body, i);
    if (num_end > i) {
      temp.append(body.data() + i, num_end - i);
      i = num_end;
      continue;
    }

    tmpl.on_code_char(body[i]);
    temp += body[i++];
  }

  return paste_tokens(temp);
}

// ---------------------------------------------------------------------------
// #if/#elif expression evaluator
// ---------------------------------------------------------------------------
//
// Plain struct + free functions taking an explicit state pointer, matching
// the rest of lexer_rules*.cc's style (no classes/methods elsewhere in
// this file or in lexer_rules.cc) -- a recursive-descent evaluator built
// the same way lexer.l's own escape-decoding helpers are: small functions
// each handling one grammar piece, threading state explicitly instead of
// through `this`.

namespace {

// ---------------------------------------------------------------------------
// #if/#elif expression evaluation over TOKENS (7.4): the expression text
// is pushed as a LPC_BUF_IF_EXPR buffer and pulled through the scanner
// itself (lpc_lex_ifexpr_next) -- numbers arrive via the real literal
// decoders (hex/binary/char escapes included), macro references expand
// through the ordinary rescan machinery into a FLAT token sequence
// (preserving C precedence: `#define X 1+1` + `#if X*2` is 1+1*2 = 3),
// and defined()/efun_defined() operands are pulled with expansion
// suppressed (C requires the unexpanded name). The buffer's own <<EOF>>
// returns LPC_IFEXPR_END, so the pull stops exactly at the expression's
// edge. Only then does this evaluator run, over the collected vector --
// same precedence/ternary/error structure as the old char-level walker,
// with tokens for atoms.
// ---------------------------------------------------------------------------

struct IfTok {
  int op;       // 0 = number; otherwise an operator code (see ifexpr_eval)
  int64_t val;  // the number when op == 0 -- 64-bit to match LPC_INT (a plain
                // `long` is 32-bit on Windows/LLP64, which would truncate #if
                // arithmetic and disagree with the runtime opcode / constant
                // folder, and make the `& 63` shift mask below UB there).
};

struct IfTokState {
  const std::vector<IfTok>* toks;
  size_t pos = 0;
  ScratchString error;  // first error wins; empty means no error yet
};

bool ifexpr_at_end(const IfTokState* st) { return st->pos >= st->toks->size(); }

int ifexpr_peek_op(const IfTokState* st) { return ifexpr_at_end(st) ? 0 : (*st->toks)[st->pos].op; }

void ifexpr_set_error(IfTokState* st, const char* msg) {
  if (st->error.empty()) st->error = msg;
}

// The binary-operator table shared by the evaluator: token code ->
// {op, precedence}. prec stays -1 for anything that is not a binary
// operator (including '?' / ':', which the ternary frames handle).
void ifexpr_binop_of(int c0, int* op, int* prec) {
  *prec = -1;
  *op = 0;
  if (c0 == 'O') {
    *op = 'O';
    *prec = 1;
  } else if (c0 == 'A') {
    *op = 'A';
    *prec = 2;
  } else if (c0 == 'E') {
    *op = 'E';
    *prec = 6;
  } else if (c0 == 'N') {
    *op = 'N';
    *prec = 6;
  } else if (c0 == 'L') {
    *op = 'L';
    *prec = 7;
  } else if (c0 == 'G') {
    *op = 'G';
    *prec = 7;
  } else if (c0 == 's') {
    *op = 's';
    *prec = 8;
  } else if (c0 == 'S') {
    *op = 'S';
    *prec = 8;
  } else if (c0 == '|') {
    *op = '|';
    *prec = 3;
  } else if (c0 == '^') {
    *op = '^';
    *prec = 4;
  } else if (c0 == '&') {
    *op = '&';
    *prec = 5;
  } else if (c0 == '<') {
    *op = '<';
    *prec = 7;
  } else if (c0 == '>') {
    *op = '>';
    *prec = 7;
  } else if (c0 == '+') {
    *op = '+';
    *prec = 9;
  } else if (c0 == '-') {
    *op = '-';
    *prec = 9;
  } else if (c0 == '*') {
    *op = '*';
    *prec = 10;
  } else if (c0 == '/') {
    *op = '/';
    *prec = 10;
  } else if (c0 == '%') {
    *op = '%';
    *prec = 10;
  }
}

int64_t ifexpr_combine(IfTokState* st, int op, int64_t lhs, int64_t rhs, bool unevaluated) {
  switch (op) {
    case 'O':
      return lhs || rhs;
    case 'A':
      return lhs && rhs;
    case '|':
      return lhs | rhs;
    case '^':
      return lhs ^ rhs;
    case '&':
      return lhs & rhs;
    case 'E':
      return lhs == rhs;
    case 'N':
      return lhs != rhs;
    case 'L':
      return lhs <= rhs;
    case 'G':
      return lhs >= rhs;
    case '<':
      return lhs < rhs;
    case '>':
      return lhs > rhs;
    case 's':
      // Perform left shifts in unsigned 64-bit arithmetic to avoid C++17 UB on
      // negative values or shifting into the sign bit; mask shift count to [0, 63].
      return static_cast<int64_t>(static_cast<uint64_t>(lhs) << (rhs & 63));
    case 'S':
      return lhs >> (rhs & 63);
    case '+':
      return static_cast<int64_t>(static_cast<uint64_t>(lhs) + static_cast<uint64_t>(rhs));
    case '-':
      return static_cast<int64_t>(static_cast<uint64_t>(lhs) - static_cast<uint64_t>(rhs));
    case '*':
      return static_cast<int64_t>(static_cast<uint64_t>(lhs) * static_cast<uint64_t>(rhs));
    case '/':
      if (rhs == 0) {
        if (!unevaluated) ifexpr_set_error(st, "division by 0 in #if");
        return 0;
      }
      if (rhs == -1) {
        // x / -1 == -x; direct division traps (SIGFPE) for INT64_MIN.
        return static_cast<int64_t>(0ULL - static_cast<uint64_t>(lhs));
      }
      return lhs / rhs;
    case '%':
      if (rhs == 0) {
        if (!unevaluated) ifexpr_set_error(st, "modulo by 0 in #if");
        return 0;
      }
      if (rhs == -1) {
        return 0;  // x % -1 == 0; direct computation traps for LONG_MIN.
      }
      return lhs % rhs;
    default:
      return lhs;
  }
}

struct IfEvalFrame {
  uint8_t kind;   // 0 = top, 1 = binop, 2 = atom
  uint8_t state;  // continuation point within the kind
  int op;         // binop: pending operator; atom: unary operator
  int min_prec;   // binop only
  bool unevaluated;
  int64_t a;      // top: cond / binop: lhs
  int64_t b;      // top: true_val
};

int64_t ifexpr_eval(IfTokState* st) {
  constexpr uint8_t kTop = 0, kBinop = 1, kAtom = 2;
  std::vector<IfEvalFrame> stack;
  stack.push_back(IfEvalFrame{kTop, 0, 0, 0, false, 0, 0});
  int64_t ret = 0;
  while (!stack.empty()) {
    IfEvalFrame& f = stack.back();  // pushes only as the last action before continue
    if (f.kind == kTop) {
      if (f.state == 0) {
        // cond = binop(0)
        f.state = 1;
        stack.push_back(IfEvalFrame{kBinop, 0, 0, 0, f.unevaluated, 0, 0});
        continue;
      }
      if (f.state == 1) {
        f.a = ret;  // cond
        if (ifexpr_peek_op(st) == '?') {
          st->pos++;
          f.state = 2;  // true_val = top()
          bool const true_uneval = f.unevaluated || (f.a == 0);
          stack.push_back(IfEvalFrame{kTop, 0, 0, 0, true_uneval, 0, 0});
          continue;
        }
        ret = f.a;
        stack.pop_back();
        continue;
      }
      if (f.state == 2) {
        f.b = ret;  // true_val
        if (ifexpr_peek_op(st) == ':') {
          st->pos++;
        } else {
          ifexpr_set_error(st, "'?' without ':' in #if");
        }
        f.state = 3;  // false_val = top()
        bool const false_uneval = f.unevaluated || (f.a != 0);
        stack.push_back(IfEvalFrame{kTop, 0, 0, 0, false_uneval, 0, 0});
        continue;
      }
      // state 3: ret holds false_val
      ret = f.a ? f.b : ret;
      stack.pop_back();
      continue;
    }
    if (f.kind == kBinop) {
      if (f.state == 0) {
        // lhs = atom()
        f.state = 1;
        stack.push_back(IfEvalFrame{kAtom, 0, 0, 0, f.unevaluated, 0, 0});
        continue;
      }
      // state 1: ret holds lhs (from atom); state 2: ret holds rhs
      f.a = (f.state == 1) ? ret : ifexpr_combine(st, f.op, f.a, ret, f.unevaluated);
      int op = 0, prec = -1;
      if (!ifexpr_at_end(st)) {
        ifexpr_binop_of(ifexpr_peek_op(st), &op, &prec);
      }
      if (prec < f.min_prec) {
        ret = f.a;
        stack.pop_back();
        continue;
      }
      st->pos++;
      f.op = op;
      f.state = 2;  // rhs = binop(prec + 1)
      bool const rhs_uneval =
          f.unevaluated || (op == 'A' && f.a == 0) || (op == 'O' && f.a != 0);
      stack.push_back(IfEvalFrame{kBinop, 0, 0, prec + 1, rhs_uneval, 0, 0});
      continue;
    }
    // kAtom
    if (f.state == 0) {
      if (ifexpr_at_end(st)) {
        ifexpr_set_error(st, "missing operand in #if");
        ret = 0;
        stack.pop_back();
        continue;
      }
      const IfTok& t = (*st->toks)[st->pos];
      if (t.op == 0) {
        st->pos++;
        ret = t.val;
        stack.pop_back();
        continue;
      }
      switch (t.op) {
        case '(':
          st->pos++;
          f.state = 1;  // v = top(), then expect ')'
          stack.push_back(IfEvalFrame{kTop, 0, 0, 0, f.unevaluated, 0, 0});
          continue;
        case '!':
        case '~':
        case '-':
        case '+':
          st->pos++;
          f.op = t.op;
          f.state = 2;  // operand = atom()
          stack.push_back(IfEvalFrame{kAtom, 0, 0, 0, f.unevaluated, 0, 0});
          continue;
        default:
          // Mirrors the old walker's unknown-atom behavior: consume, 0.
          st->pos++;
          ret = 0;
          stack.pop_back();
          continue;
      }
    }
    if (f.state == 1) {
      // ret holds the parenthesized value
      if (ifexpr_peek_op(st) == ')') {
        st->pos++;
      } else {
        ifexpr_set_error(st, "bracket not paired in #if");
      }
      stack.pop_back();
      continue;
    }
    // state 2: ret holds the unary operand
    switch (f.op) {
      case '!':
        ret = !ret;
        break;
      case '~':
        ret = ~ret;
        break;
      case '-':
        ret = static_cast<int64_t>(0ULL - static_cast<uint64_t>(ret));
        break;
      default:  // '+'
        break;
    }
    stack.pop_back();
    continue;
  }
  return ret;
}

// The name of an identifier-flavored token, for defined()'s operand.
// Empty when the token isn't name-shaped.
ScratchString ifexpr_token_name(int tok, const union YYSTYPE* lv) {
  if (tok == L_IDENTIFIER && lv->string != nullptr) return *lv->string;
  if (tok == L_DEFINED_NAME && lv->ihe != nullptr && lv->ihe->name != nullptr)
    return ScratchString(lv->ihe->name);
  return ScratchString();
}

struct SuppressExpansionGuard {
  compiler_context_t* ctx;
  bool saved;
  explicit SuppressExpansionGuard(compiler_context_t* c) : ctx(c), saved(c->suppress_expansion) {
    ctx->suppress_expansion = true;
  }
  ~SuppressExpansionGuard() { ctx->suppress_expansion = saved; }
  SuppressExpansionGuard(const SuppressExpansionGuard&) = delete;
  SuppressExpansionGuard& operator=(const SuppressExpansionGuard&) = delete;
};

// Pull the defined(X)/efun_defined(X) operand with macro expansion
// suppressed and evaluate it. Consumes through the closing ')' (or the
// bare name). Returns the 0/1 result; sets *ended when the expression
// ran out mid-operand.
int64_t ifexpr_pull_defined(bool efun_form, void* yyscanner, bool* ended) {
  SuppressExpansionGuard const suppress_guard(yyget_extra(yyscanner));
  union YYSTYPE lv;
  int tok = lpc_lex_ifexpr_next(&lv, yyscanner);
  bool paren = false;
  if (tok == '(') {
    paren = true;
    tok = lpc_lex_ifexpr_next(&lv, yyscanner);
  }
  int64_t result = 0;
  if (tok == LPC_IFEXPR_END || tok <= 0) {
    lexerror(paren ? "bracket not paired in #if" : "missing identifier after defined in #if");
    *ended = true;
    return 0;
  }
  if (paren && tok == ')') {
    lexerror("missing identifier after defined in #if");
    return 0;
  }
  ScratchString name = ifexpr_token_name(tok, &lv);
  if (!name.empty()) {
    if (efun_form) {
      result = (lookup_predef(name.c_str()) >= 0) ? 1 : 0;
    } else {
      result = pp_find_macro(std::string_view(name.data(), name.size())) != nullptr ? 1 : 0;
    }
  } else {
    lexerror("invalid operand to defined in #if");
  }
  if (paren) {
    tok = lpc_lex_ifexpr_next(&lv, yyscanner);
    if (tok == LPC_IFEXPR_END || tok <= 0) {
      lexerror("bracket not paired in #if");
      *ended = true;
    } else if (tok != ')') {
      lexerror("bracket not paired in #if");
    }
  }
  return result;
}

struct IfExprScope {
  compiler_context_t* ctx;
  LpcScanMode saved_mode;
  bool saved_suppress;
  bool saved_char_literal;
  bool saved_template;
  std::vector<TemplateFrame> saved_template_stack;

  explicit IfExprScope(void* yyscanner) : ctx(yyget_extra(yyscanner)) {
    saved_mode = ctx->scan_mode;
    saved_suppress = ctx->suppress_expansion;
    saved_char_literal = ctx->is_char_literal;
    saved_template = ctx->is_template;
    saved_template_stack.swap(ctx->template_stack);
    ctx->scan_mode = LpcScanMode::kIfExpr;
    ctx->suppress_expansion = false;
    ctx->is_char_literal = false;
    ctx->is_template = false;
  }
  ~IfExprScope() {
    ctx->scan_mode = saved_mode;
    ctx->suppress_expansion = saved_suppress;
    ctx->is_char_literal = saved_char_literal;
    ctx->is_template = saved_template;
    ctx->template_stack.swap(saved_template_stack);
  }
  IfExprScope(const IfExprScope&) = delete;
  IfExprScope& operator=(const IfExprScope&) = delete;
};

}  // namespace

int64_t lpc_lex_eval_if_expr(std::string_view expr, void* yyscanner) {
  std::vector<IfTok> toks;
  ScratchString text(trim(expr));
  if (!text.empty()) {
    IfExprScope if_scope(yyscanner);
    const int entry_depth = lpc_lex_pushed_depth();
    lpc_lex_push_string_buffer(text.c_str(), text.size(), LPC_BUF_IF_EXPR, yyscanner);
    DEFER {
      while (lpc_lex_pushed_depth() > entry_depth) {
        lpc_lex_pop_pushed_buffer(yyscanner);
      }
    };
    bool ended = false;
    while (!ended) {
      union YYSTYPE lv;
      int tok = lpc_lex_ifexpr_next(&lv, yyscanner);
      switch (tok) {
        case LPC_IFEXPR_END:
          ended = true;
          break;
        case L_NUMBER:
          toks.push_back(IfTok{0, static_cast<int64_t>(lv.number)});
          break;
        case L_REAL:
          lexerror("floating point constants are not allowed in #if");
          toks.push_back(IfTok{0, 0});
          break;
        case L_LOR:
          toks.push_back(IfTok{'O', 0});
          break;
        case L_LAND:
          toks.push_back(IfTok{'A', 0});
          break;
        case L_EQ_NE:
          toks.push_back(IfTok{lv.number == F_EQ ? 'E' : 'N', 0});
          break;
        case L_SHIFT:
          toks.push_back(IfTok{lv.number == F_LSH ? 's' : 'S', 0});
          break;
        case L_ORDER:
          // "<=", ">=", ">" arrive as one token whose yylval
          // carries the VM opcode ("<" is a bare '<' char).
          toks.push_back(IfTok{lv.number == F_LE ? 'L' : lv.number == F_GE ? 'G' : '>', 0});
          break;
        case '(':
        case ')':
        case '!':
        case '~':
        case '&':
        case '|':
        case '^':
        case '<':
        case '>':
        case '+':
        case '-':
        case '*':
        case '/':
        case '%':
        case '?':
        case ':':
          toks.push_back(IfTok{tok, 0});
          break;
        default: {
          if (tok <= 0) {
            // A scan-level error path ended the expression
            // early (e.g. unterminated string); the buffer, if
            // still stacked, is drained on scope exit.
            ended = true;
            break;
          }
          ScratchString name = ifexpr_token_name(tok, &lv);
          if (name == "defined" || name == "efun_defined") {
            toks.push_back(
                IfTok{0, ifexpr_pull_defined(name == "efun_defined", yyscanner, &ended)});
          } else {
            // Any other token -- an undefined identifier, a
            // keyword, a stray construct -- evaluates as 0,
            // like the old walker's unknown atoms.
            toks.push_back(IfTok{0, 0});
          }
          break;
        }
      }
    }
  }

  IfTokState st;
  st.toks = &toks;
  int64_t result = ifexpr_eval(&st);
  if (!st.error.empty()) {
    lexerror(st.error.c_str());
    return 0;
  }
  if (!ifexpr_at_end(&st)) {
    lexerror("Condition too complex");
    return 0;
  }
  return result;
}

// The shared predefine table: a PpMacro-shaped view of the boot predefine
// registry plus the three builtins. Built lazily and rebuilt ONLY when
// the registry's version changes (tests register predefines after boot);
// per-compile setup copies NOTHING -- the old session heap-copied this
// entire table on every compile.
static const LpcMacroTable& predefine_macros() {
  static LpcMacroTable table;
  static unsigned built_version = 0;
  unsigned v = get_predefines_version();
  if (built_version != v) {
    table.clear();
    for (const auto& pair : get_predefines()) {
      PpMacro m;
      m.is_function_like = pair.second.is_function_like;
      m.is_predefined = true;
      m.body = pair.second.body;
      table[pair.first] = std::move(m);
    }
    table["__FILE__"] = PpMacro{false, true, {}, ""};
    table["__LINE__"] = PpMacro{false, true, {}, ""};
    table["__DIR__"] = PpMacro{false, true, {}, ""};
    built_version = v;
  }
  return table;
}

const PpMacro* pp_find_macro(std::string_view name) {
  // Reused key: the tables are std::string-keyed (persistent state);
  // one static key avoids a heap allocation per lookup. The compiler
  // is single-threaded and non-reentrant.
  static std::string key;
  key.assign(name.data(), name.size());
  auto it = g_compile.macros.find(key);
  if (it != g_compile.macros.end()) return &it->second;
  const auto& pre = predefine_macros();
  auto pit = pre.find(key);
  if (pit != pre.end()) return &pit->second;
  return nullptr;
}

bool pp_is_predefined(std::string_view name) {
  const PpMacro* m = pp_find_macro(name);
  return m != nullptr && m->is_predefined;
}

// Open a conditional level in the file currently being read.
static void pp_cond_open(bool emitting) {
  g_compile.conds.push_back(
      {emitting, emitting, false, lpc_lex_include_depth(), compiler_directive_start_line});
}

// The level an #elif/#else/#endif continues, or nullptr (after reporting)
// when there is none. A level opened by another file -- in practice, the
// includer's level, continued by an #include'd file (a header's own open
// levels are dropped when it ends) -- is diagnosed but still continued:
// skipping it would desync the stack for the rest of the compile.
static CondState* pp_cond_continue(const char* directive) {
  if (g_compile.conds.empty()) {
    lexerror((std::string("unexpected ") + directive).c_str());
    return nullptr;
  }
  CondState& cs = g_compile.conds.back();
  if (cs.file_depth != lpc_lex_include_depth()) {
    lexerror((std::string(directive) + " matches a conditional opened in another file").c_str());
  }
  return &cs;
}

void lpc_lex_close_file_conditionals() {
  int depth = lpc_lex_include_depth();
  bool unterminated = false;
  int opened_at = 0;
  while (!g_compile.conds.empty() && g_compile.conds.back().file_depth >= depth) {
    opened_at = g_compile.conds.back().line;  // ends at the outermost one
    g_compile.conds.pop_back();
    unterminated = true;
  }
  if (unterminated) {
    lexerror(("unterminated conditional directive (missing #endif for the one opened at line " +
              std::to_string(opened_at) + ")")
                 .c_str());
    // An #include only runs while emitting, so the includer emits again --
    // and must not be left in the dead-branch scan mode those levels set.
    if (lpc_lex_emitting() && lpc_lex_active_scanner()) {
      lpc_lex_leave_cond_skip(lpc_lex_active_scanner());
    }
  }
}

// O(1): a level is only ever made emitting while every level outside it
// emits (pp_cond_open() and the #elif/#else arms take the outer state into
// account), and an outer level can only change while it is the innermost one.
// So the innermost level answers for the whole stack -- no walk per
// directive, which made deeply nested conditionals quadratic.
bool lpc_lex_emitting() {
  if (!g_compile.pp_active) return true;
  if (g_compile.conds.empty()) return true;
  // The invariant this O(1) answer rests on: a level emits only if the one
  // outside it does.
  DEBUG_CHECK(g_compile.conds.back().emitting && g_compile.conds.size() > 1 &&
                  !g_compile.conds[g_compile.conds.size() - 2].emitting,
              "preprocessor: an emitting conditional inside a dead one.\n");
  return g_compile.conds.back().emitting;
}

// Whether every level OUTSIDE the innermost one emits: what an #elif/#else
// on the innermost level decides against.
static bool pp_outer_emitting() {
  size_t const n = g_compile.conds.size();
  return n < 2 || g_compile.conds[n - 2].emitting;
}

bool lpc_lex_builtin_macro(std::string_view name, ScratchString* out) {
  if (name == "__LINE__") {
    char buf[32];
    snprintf(buf, sizeof(buf), "%d", current_line);
    *out = buf;
    return true;
  }
  // __FILE__/__DIR__ name the object being compiled (main_file_name),
  // not the header currently being scanned. That is the long-standing
  // MudOS/FluffOS meaning: a shared header that uses __DIR__ builds
  // paths relative to the including object. __LINE__ stays live so
  // diagnostics and line-sensitive code still track the scan position.
  // See #1449 (Flex lexer migration briefly used current_file instead).
  if (name == "__FILE__") {
    *out = stringize(normalize_filename(main_file_name()));
    return true;
  }
  if (name == "__DIR__") {
    ScratchString filename = normalize_filename(main_file_name());
    size_t last_slash = filename.find_last_of('/');
    // normalize_filename() guarantees a leading '/', so there is always
    // at least one slash to keep.
    *out = stringize(filename.substr(0, last_slash + 1));
    return true;
  }
  return false;
}

namespace {
// One pending function-like invocation inside lpc_lex_expand_string's
// work stack: raw arguments already collected from the invoking frame's
// text; each argument is pre-expanded into expanded_args by its own text
// frame, then the body is substituted and rescanned. Arena-allocated
// (placement new, destructor never runs: every member allocates from the
// arena) so member addresses survive the frame vector's reallocation.
struct EsPendingCall {
  const PpMacro* m;
  ScratchString name;  // guard entry for the substituted body's rescan
  ScratchVector<ScratchString> raw_args;
  ScratchVector<ScratchString> expanded_args;  // pre-sized; filled one frame at a time
  size_t next_arg;
  ScratchString subst;  // owns the substituted body while its frame scans it
  ScratchString* out;   // where the rescan appends
};

// One level of lpc_lex_expand_string's explicit work stack: either a
// text-scan frame (call == nullptr: scan [text,len) from pos, appending
// to *out) or a call-driver frame (call != nullptr: feed the pending
// invocation's arguments through their own frames, then morph into the
// substituted body's text frame). guard_restore is the guard stack's
// size at frame entry; frame exit truncates back to it.
enum class EsFrameKind : uint8_t {
  kScanText,
  kExpandArgs,
};

struct EsFrame {
  EsFrameKind kind;
  const char* text;
  size_t len;
  size_t pos;
  ScratchString* out;
  size_t guard_restore;
  EsPendingCall* call;
  TemplateScanState tmpl;
};
}  // namespace

ScratchString lpc_lex_expand_string(std::string_view text) {
  if (!g_compile.pp_active) return ScratchString(text);

  ScratchString final_out;

  ScratchVector<ScratchString> guards;
  std::unordered_map<std::string, int> guard_counts;
  const auto guard_push = [&](std::string_view name) {
    guards.emplace_back(name);
    ++guard_counts[std::string(name)];
  };
  const auto guards_restore = [&](size_t mark) {
    while (guards.size() > mark) {
      auto it = guard_counts.find(std::string(guards.back().data(), guards.back().size()));
      if (it != guard_counts.end() && --it->second == 0) guard_counts.erase(it);
      guards.pop_back();
    }
  };
  const auto guarded = [&](std::string_view id) {
    if (lpc_lex_name_is_live_guarded(id)) return true;
    if (guard_counts.empty()) return false;
    static std::string key;
    key.assign(id.data(), id.size());
    return guard_counts.find(key) != guard_counts.end();
  };

  std::vector<EsFrame> frames;
  frames.push_back(EsFrame{EsFrameKind::kScanText, text.data(), text.size(), 0, &final_out, 0,
                           nullptr, {}});

  // Depth gate for every push below: at the cap, report once and leave
  // the too-deep reference literal (the compile is failing anyway; the
  // machine stays memory-safe and terminates).
  bool reported_too_deep = false;
  const auto depth_ok = [&]() {
    if (frames.size() < kLpcMaxExpansionNesting) return true;
    if (!reported_too_deep) {
      reported_too_deep = true;
      lexerror("Macro expansion nested too deep");
    }
    return false;
  };

  while (!frames.empty()) {
    const size_t fi = frames.size() - 1;

    if (frames[fi].kind == EsFrameKind::kExpandArgs) {
      EsPendingCall& c = *frames[fi].call;  // arena-stable across frame pushes
      if (c.next_arg < c.raw_args.size()) {
        const size_t a = c.next_arg++;
        // Arguments are pre-expanded under the CALLER's guard set (the
        // invoked macro's own name is NOT yet guarded) -- C's "arguments
        // are fully expanded first" step, which lets SECOND(1, SECOND(2,
        // 3))'s inner reference expand even while the outer invocation
        // is in flight.
        if (depth_ok()) {
          frames.push_back(EsFrame{EsFrameKind::kScanText, c.raw_args[a].data(),
                                   c.raw_args[a].size(), 0, &c.expanded_args[a], guards.size(),
                                   nullptr, {}});
        } else {
          c.expanded_args[a] = c.raw_args[a];
        }
        continue;
      }
      // All arguments expanded: pass raw args for # / ## and pre-expanded args
      // for ordinary parameter uses, then rescan with the macro guarded.
      c.subst = substitute(c.m->body, c.m->params, c.raw_args, &c.expanded_args);
      guard_push(c.name);
      EsFrame& f = frames[fi];
      f.kind = EsFrameKind::kScanText;
      f.text = c.subst.data();
      f.len = c.subst.size();
      f.pos = 0;
      f.out = c.out;
      f.guard_restore = guards.size() - 1;
      f.call = nullptr;
      f.tmpl.stack.clear();
      continue;
    }

    if (frames[fi].pos >= frames[fi].len) {
      guards_restore(frames[fi].guard_restore);
      frames.pop_back();
      continue;
    }

    // Text scan: consume until a macro reference needs a sub-frame (then
    // break out with `pushed`) or the frame's text runs dry. `result`
    // and `t` stay valid across frame pushes (they alias arena / macro
    // table storage, not the frames vector); the frame reference `f`
    // does NOT, so its fields are written before any push.
    EsFrame& f = frames[fi];
    const std::string_view t(f.text, f.len);
    ScratchString& result = *f.out;
    size_t i = f.pos;
    bool pushed = false;
    while (i < t.size() && !pushed) {
      if (f.tmpl.in_template_text()) {
        i = f.tmpl.advance_template_text(t, i, result);
        continue;
      }
      if (t[i] == '"' || t[i] == '\'') {
        CapturedTextSrc lit{t, i};
        lpc_lex::scan_one_unit(lit);
        result += lit.unit;
        i = lit.i;
        continue;
      }
      size_t num_end = scan_pp_number(t, i);
      if (num_end > i) {
        result.append(t.data() + i, num_end - i);
        i = num_end;
        continue;
      }
      if (std::isalpha(static_cast<unsigned char>(t[i])) || t[i] == '_') {
        size_t start = i;
        while (i < t.size() && (std::isalnum(static_cast<unsigned char>(t[i])) || t[i] == '_')) i++;
        std::string_view id = t.substr(start, i - start);

        {
          ScratchString builtin;
          if (lpc_lex_builtin_macro(id, &builtin)) {
            result += builtin;
            continue;
          }
        }

        const PpMacro* found = pp_find_macro(id);
        if (guarded(id) || found == nullptr) {
          result += id;
          continue;
        }
        const PpMacro& m = *found;
        if (!m.is_function_like) {
          if (depth_ok()) {
            const char* body_ptr = m.body.data();
            size_t body_len = m.body.size();
            if (m.body.find("##") != std::string::npos) {
              ScratchString* pasted = scratch_new_string(std::string_view(paste_tokens(m.body)));
              body_ptr = pasted->data();
              body_len = pasted->size();
            }
            f.pos = i;
            guard_push(id);
            frames.push_back(EsFrame{EsFrameKind::kScanText, body_ptr, body_len, 0, &result,
                                     guards.size() - 1, nullptr, {}});
            pushed = true;
          } else {
            result += id;
          }
          continue;
        }
        size_t j = i;
        while (j < t.size() &&
               (t[j] == ' ' || t[j] == '\t' || t[j] == '\r' || t[j] == '\n' || t[j] == '\v' ||
                t[j] == '\f')) {
          j++;
        }
        if (j < t.size() && t[j] == '(') {
          size_t arg_pos = j + 1;
          bool closed = false;
          auto args = collect_args(t, arg_pos, &closed);
          if (!closed) {
            // Unclosed argument list inside this string fragment: keep literal
            // so rescanning from the parent stream can supply ')' or diagnose.
            result += id;
          } else if (!pp_check_macro_arity(id, m, args)) {
            i = arg_pos;
          } else if (depth_ok()) {
            f.pos = arg_pos;  // consumed through the closing ')'
            void* mem = scratch_raw_allocate(sizeof(EsPendingCall), alignof(EsPendingCall));
            auto* call = new (mem) EsPendingCall{&m, ScratchString(id), std::move(args),
                                                 {},   0,               {},
                                                 &result};
            call->expanded_args.resize(call->raw_args.size());
            frames.push_back(
                EsFrame{EsFrameKind::kExpandArgs, nullptr, 0, 0, nullptr, guards.size(), call, {}});
            pushed = true;
          } else {
            result += id;
          }
        } else {
          result += id;
        }
        continue;
      }
      f.tmpl.on_code_char(t[i]);
      result += t[i++];
    }
    if (!pushed) {
      frames[fi].pos = i;  // exhausted; popped (and guards restored) next iteration
    }
  }
  return final_out;
}

static bool parse_directive_ident(std::string_view rest, const char* directive,
                                  std::string_view* name_out) {
  size_t idx = 0;
  while (idx < rest.size() && (rest[idx] == ' ' || rest[idx] == '\t' || rest[idx] == '\r')) {
    idx++;
  }
  if (idx >= rest.size()) {
    lexerror((std::string(directive) + ": missing macro name").c_str());
    return false;
  }
  if (!std::isalpha(static_cast<unsigned char>(rest[idx])) && rest[idx] != '_') {
    lexerror((std::string(directive) + ": invalid macro name").c_str());
    return false;
  }
  size_t ns = idx;
  while (idx < rest.size() &&
         (std::isalnum(static_cast<unsigned char>(rest[idx])) || rest[idx] == '_')) {
    idx++;
  }
  *name_out = rest.substr(ns, idx - ns);
  while (idx < rest.size() && (rest[idx] == ' ' || rest[idx] == '\t' || rest[idx] == '\r')) {
    idx++;
  }
  if (idx < rest.size()) {
    yywarn("Extra tokens at end of %s directive", directive);
  }
  return true;
}

// Applies one already-parsed directive: `dir` is the directive keyword,
// `rest` its payload (both views into the caller's folded line). This is
// the single implementation behind lpc_lex_on_directive() -- both scan
// modes funnel through it, so a skip-mode-ending #elif is evaluated by
// exactly the same code as an emit-mode one.
static void dispatch_directive(std::string_view dir, std::string_view rest, void* yyscanner) {
  if (dir == "define") {
    if (lpc_lex_emitting()) {
      // Comments are whitespace (C translation phase 3): strip them from
      // the whole definition BEFORE parsing the name/params/body. A '//'
      // tail otherwise lands in the stored body and -- expansion buffers
      // carry no newline to end it -- comments out the rest of whatever
      // spliced text the macro later expands into (#1240).
      ScratchString rest_stripped = ScratchString(rest);
      rest = std::string_view(rest_stripped);
      size_t idx = 0;
      while (idx < rest.size() && (rest[idx] == ' ' || rest[idx] == '\t')) idx++;
      if (idx >= rest.size()) {
        lexerror("#define: missing name");
        return;
      }
      if (!std::isalpha(static_cast<unsigned char>(rest[idx])) && rest[idx] != '_') {
        lexerror("#define: invalid macro name");
        return;
      }
      size_t ns = idx;
      while (idx < rest.size() &&
             (std::isalnum(static_cast<unsigned char>(rest[idx])) || rest[idx] == '_'))
        idx++;
      std::string_view name = rest.substr(ns, idx - ns);

      if (pp_is_predefined(name)) {
        lexerror("Illegal to redefine a predefined value.");
        return;
      }
      auto existing = g_compile.macros.find(std::string(name));

      PpMacro m;
      if (idx < rest.size() && rest[idx] == '(') {
        m.is_function_like = true;
        idx++;  // skip '('
        auto skip_blanks = [&] {
          while (idx < rest.size() && (rest[idx] == ' ' || rest[idx] == '\t')) idx++;
        };
        skip_blanks();
        // Parameters are identifiers separated by commas, as in the pre-Flex
        // lexer (lex.cc's GETALPHA loop) and tools/lpc-syntax's macroParameters:
        // "F(a b)", "F(1)", "F(a,)" and a stray character such as '@' or a
        // UTF-8 lead byte are errors, not parameters.
        if (idx < rest.size() && rest[idx] != ')') {
          while (true) {
            size_t ps = idx;
            if (idx < rest.size() &&
                (std::isalpha(static_cast<unsigned char>(rest[idx])) || rest[idx] == '_')) {
              while (idx < rest.size() &&
                     (std::isalnum(static_cast<unsigned char>(rest[idx])) || rest[idx] == '_'))
                idx++;
            }
            if (idx == ps) {
              lexerror("Invalid macro argument");
              return;
            }
            std::string_view param = rest.substr(ps, idx - ps);
            for (const auto& prev : m.params) {
              if (prev == param) {
                lexerror("Duplicate macro parameter name");
                return;
              }
            }
            m.params.emplace_back(param);
            skip_blanks();
            if (idx >= rest.size()) {
              lexerror("Missing ')' in #define parameter list");
              return;
            }
            if (rest[idx] == ')') break;
            if (rest[idx] != ',') {
              lexerror("Missing ',' in #define parameter list");
              return;
            }
            idx++;  // skip ','
            skip_blanks();
          }
        }
        if (idx >= rest.size()) {
          lexerror("Missing ')' in #define parameter list");
          return;
        }
        idx++;  // skip ')'
      }
      while (idx < rest.size() && (rest[idx] == ' ' || rest[idx] == '\t')) idx++;
      // trim(): a stripped trailing comment leaves trailing whitespace,
      // which must not make "1" vs "1 " look like a redefinition.
      ScratchString body =
          (idx < rest.size()) ? ScratchString(trim(rest.substr(idx))) : ScratchString();

      std::string_view bv(body);
      auto bv_trim = trim(bv);
      if (bv_trim.size() >= 2 && bv_trim.substr(0, 2) == "##") {
        lexerror("'##' cannot appear at start of macro body");
        return;
      }
      if (bv_trim.size() >= 2 && bv_trim.substr(bv_trim.size() - 2) == "##") {
        lexerror("'##' cannot appear at end of macro body");
        return;
      }

      if (existing != g_compile.macros.end()) {
        if (existing->second.is_function_like != m.is_function_like ||
            existing->second.params != m.params ||
            std::string_view(existing->second.body) != std::string_view(body)) {
          // Redefining a macro with a different body is ALLOWED
          // (the new definition takes effect below) -- it is a
          // non-fatal warning, not an error. It went through
          // lexerror() before, which increments num_parse_error
          // and failed the whole compile despite the "Warning:"
          // wording; yywarn() is the real warning path
          // (respects #pragma no_warnings, does not fail the
          // compile). Identical-body redefinition stays silent.
          if (!existing->second.def_file.empty()) {
            // Built on the arena, like everything else staged for a
            // Diagnostic -- the note text never touches the heap.
            ScratchString note("previous definition of '");
            note.append(name.data(), name.size());
            note.append("' was at /");
            note.append(existing->second.def_file.data(), existing->second.def_file.size());
            note.append(":");
            auto line_str = std::to_string(existing->second.def_line);
            note.append(line_str.data(), line_str.size());
            compiler_pending_notes.push_back(std::move(note));
          }
          yywarn("Macro '%s' redefined", std::string(name).c_str());
        }
      }

      // Definition site for diagnostics ("defined at ...", "previous
      // definition was at ..."). compiler_directive_start_line holds
      // this #define's own first line while we're dispatching it.
      m.def_file = current_file != nullptr ? current_file : "";
      m.def_line = compiler_directive_start_line;
      m.body.assign(body.data(), body.size());
      g_compile.macros[std::string(name)] = std::move(m);
    }
  } else if (dir == "undef") {
    if (lpc_lex_emitting()) {
      std::string_view parsed_name;
      if (!parse_directive_ident(rest, "#undef", &parsed_name)) {
        return;
      }
      std::string name(parsed_name);
      if (pp_is_predefined(name)) {
        lexerror("Illegal to #undef a predefined value.");
      } else {
        g_compile.macros.erase(name);
      }
    }
  } else if (dir == "ifdef" || dir == "ifndef") {
    bool const is_ndef = (dir[2] == 'n');
    bool cond = false;
    if (lpc_lex_emitting()) {
      std::string_view name;
      if (parse_directive_ident(rest, is_ndef ? "#ifndef" : "#ifdef", &name)) {
        bool const def = pp_find_macro(name) != nullptr;
        cond = is_ndef ? !def : def;
      }
    }
    pp_cond_open(cond);
  } else if (dir == "if") {
    bool cond = false;
    if (lpc_lex_emitting()) {
      ScratchString stripped = ScratchString(rest);
      ScratchString trimmed(trim(std::string_view(stripped)));
      if (trimmed.empty()) {
        lexerror("missing expression in #if");
      } else {
        cond = (lpc_lex_eval_if_expr(trimmed, yyscanner) != 0);
      }
    }
    pp_cond_open(cond);
  } else if (dir == "elif") {
    CondState* cs = pp_cond_continue("#elif");
    if (cs) {
      if (cs->seen_else) {
        lexerror("#elif after #else");
      }
      // Evaluated against the ENCLOSING levels: this level's own current
      // branch is being replaced.
      bool outer = pp_outer_emitting();
      // The #elif expression below is evaluated as emitting code iff the
      // enclosing levels emit.
      cs->emitting = outer;
      bool cond = false;
      if (outer && !cs->had_true && !cs->seen_else) {
        ScratchString stripped = ScratchString(rest);
        ScratchString trimmed(trim(std::string_view(stripped)));
        if (trimmed.empty()) {
          lexerror("missing expression in #elif");
        } else {
          cond = (lpc_lex_eval_if_expr(trimmed, yyscanner) != 0);
        }
      }
      cs->emitting = outer && !cs->had_true && !cs->seen_else && cond;
      cs->had_true = cs->had_true || cs->emitting;
    }
  } else if (dir == "else") {
    CondState* cs = pp_cond_continue("#else");
    if (cs) {
      if (cs->seen_else) {
        lexerror("#else after #else");
      }
      bool outer = pp_outer_emitting();
      cs->emitting = outer && !cs->had_true && !cs->seen_else;
      cs->had_true = true;
      cs->seen_else = true;
    }
  } else if (dir == "endif") {
    if (pp_cond_continue("#endif")) {
      g_compile.conds.pop_back();
    }
  } else if (dir == "include") {
    if (lpc_lex_emitting()) {
      lpc_lex_handle_include(rest, yyscanner);
    }
  } else if (dir == "error") {
    if (lpc_lex_emitting()) {
      ScratchString msg("#error ");
      msg += trim(rest);
      lexerror(msg.c_str());
    }
  } else if (dir == "warn") {
    if (lpc_lex_emitting()) {
      // A real warning (respects #pragma no_warnings, does not fail
      // the compile) -- it went through lexerror() before, which
      // failed the whole compile despite the directive's name.
      ScratchString msg("#warn ");
      msg += trim(rest);
      yywarn("%s", msg.c_str());
    }
  } else if (dir == "echo") {
    if (lpc_lex_emitting()) {
      fprintf(stderr, "%s\n", ScratchString(trim(rest)).c_str());
    }
  } else if (dir == "pragma") {
    if (lpc_lex_emitting()) {
      // Pragma payloads are word lists, so a trailing comment would read
      // as an unknown pragma word -- strip like the other parsed forms.
      ScratchString rest_str(trim(rest));
      handle_pragma(const_cast<char*>(rest_str.c_str()));
    }
  } else if (dir == "line" ||
             (dir.empty() && !rest.empty() && std::isdigit(static_cast<unsigned char>(rest[0])))) {
    if (lpc_lex_emitting()) {
      std::string_view p = rest;
      size_t idx = 0;
      while (idx < p.size() && std::isspace(static_cast<unsigned char>(p[idx]))) idx++;
      if (idx < p.size() && std::isdigit(static_cast<unsigned char>(p[idx]))) {
        size_t start = idx;
        while (idx < p.size() && std::isdigit(static_cast<unsigned char>(p[idx]))) idx++;
        if (dir.empty() && idx < p.size() && !std::isspace(static_cast<unsigned char>(p[idx]))) {
          ScratchString msg("Unknown preprocessor directive: #");
          msg += p.substr(start);
          lexerror(msg.c_str());
          return;
        }
        long line_num = strtol(std::string(p.substr(start, idx - start)).c_str(), nullptr, 10);
        // No -1 here: the lexer.l directive rule consumed and counted the
        // directive's terminating newline BEFORE dispatching, so the
        // next line scanned is exactly the one `#line N` names.
        current_line = static_cast<int>(line_num);

        while (idx < p.size() && std::isspace(static_cast<unsigned char>(p[idx]))) idx++;
        if (idx < p.size() && p[idx] == '"') {
          idx++;
          size_t file_start = idx;
          while (idx < p.size() && p[idx] != '"') idx++;
          if (idx < p.size() && p[idx] == '"') {
            std::string_view raw_file = p.substr(file_start, idx - file_start);
            while (!raw_file.empty() && raw_file.front() == '/') {
              raw_file.remove_prefix(1);
            }
            ScratchString new_file(raw_file);
            if (current_file) {
              free_string(current_file);
            }
            current_file = make_shared_string(new_file.c_str());
          }
        }
      }
    }
  } else if (dir == "breakpoint") {
    // Ignored
  } else if (!dir.empty()) {
    if (lpc_lex_emitting()) {
      ScratchString msg("Unknown preprocessor directive: #");
      msg += dir;
      lexerror(msg.c_str());
    }
  }
}

LpcDirectiveAction lpc_lex_on_directive(const char* text, int len, void* yyscanner,
                                        bool in_skip_mode, int directive_line) {
  // The directive's own first line, for error attribution, is recorded by
  // SC_DIRECTIVE at the '#' and handed straight here. It used to be
  // derived -- current_line minus the terminator minus however many lines
  // the hand-written completer had pulled -- and every physical line a
  // directive can legally span (a backslash continuation, a block comment
  // closing later) was a term in that subtraction. Published around the
  // dispatch calls below via compiler_directive_start_line (see its
  // comment in compiler.h) so yyerror()/yywarn() attribute to the
  // directive rather than to the line after it.
  //
  // Continuation and comment newlines are counted where they are scanned
  // (SC_DIRECTIVE's rules and SC_BLOCK_COMMENT's), so `text` holds one
  // logical line with no newlines in it and nothing is counted here.

  // A raw NUL inside the captured directive line: the directive rule's
  // [^\n] classes are the ONE place that still deliberately absorbs NUL
  // bytes (so the whole-line capture stays intact for diagnostics); every
  // other path reports it via the <*> NUL rule at the top of lexer.l.
  // Reject it here -- this line only runs for '#'-directive lines, so
  // unlike a whole-file pre-scan it costs nothing on ordinary source.
  if (memchr(text, '\0', static_cast<size_t>(len)) != nullptr) {
    lexerror("Illegal embedded NUL byte (0x00) in preprocessor directive");
    return LpcDirectiveAction::kNone;
  }

  if (!g_compile.pp_active) return LpcDirectiveAction::kNone;

  // Fold + parse the captured line exactly once: both the skip-mode
  // classification and the full dispatch below read the same name/rest.
  std::string_view sv(text, static_cast<size_t>(len));
  size_t i = 0;
  while (i < sv.size() && (sv[i] == ' ' || sv[i] == '\t')) i++;
  if (i < sv.size() && sv[i] == '#') i++;
  while (i < sv.size() && (sv[i] == ' ' || sv[i] == '\t')) i++;

  size_t name_start = i;
  if (i < sv.size() && (std::isalpha(static_cast<unsigned char>(sv[i])) || sv[i] == '_')) {
    while (i < sv.size() && (std::isalnum(static_cast<unsigned char>(sv[i])) || sv[i] == '_')) i++;
  }
  std::string_view dir = sv.substr(name_start, i - name_start);

  while (i < sv.size() && (sv[i] == ' ' || sv[i] == '\t')) i++;
  std::string_view rest = sv.substr(i);
  while (!rest.empty() && (rest.back() == '\r' || rest.back() == '\n')) {
    rest.remove_suffix(1);
  }

  if (!in_skip_mode) {
    compiler_directive_start_line = directive_line;
    dispatch_directive(dir, rest, yyscanner);
    compiler_directive_start_line = 0;
    return lpc_lex_emitting() ? LpcDirectiveAction::kNone : LpcDirectiveAction::kEnterSkip;
  }

  // Dead branch: dispatch only the conditional directives; everything else
  // -- #include, #define, unknown directives -- is skipped without
  // validation. A conditional nested in the dead branch is a real level on
  // g_compile.conds (opened non-emitting, so neither its expression nor
  // any #elif's is evaluated), which keeps its #elif/#else/#endif structure
  // checked exactly like a live one's.
  if (dir == "if" || dir == "ifdef" || dir == "ifndef" || dir == "endif" || dir == "elif" ||
      dir == "else") {
    compiler_directive_start_line = directive_line;
    dispatch_directive(dir, rest, yyscanner);
    compiler_directive_start_line = 0;
    return lpc_lex_emitting() ? LpcDirectiveAction::kExitSkip : LpcDirectiveAction::kNone;
  }
  return LpcDirectiveAction::kNone;
}

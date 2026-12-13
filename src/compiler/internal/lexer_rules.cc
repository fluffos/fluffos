#include "base/std.h"

#include "compiler/internal/lexer_rules.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <string>

#include <unicode/ustring.h>

#include "compiler/internal/compiler.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/grammar_rules.h"
#include "compiler/internal/grammar.autogen.h"
#include "base/internal/scratchpad.h"

// See lexer.l's STR_CHECK_OVERFLOW comment: this cap roughly matches the old
// MAXLINE-based "String too long" limit.
namespace {

compiler_context_t* ctx_of(void* yyscanner) {
  return reinterpret_cast<compiler_context_t*>(yyget_extra(yyscanner));
}

// Shared by every string/template escape rule: appends one decoded char to
// whichever accumulator the current scan target uses.
void append_char(void* yyscanner, char c) { ctx_of(yyscanner)->str_accum += c; }
void append_str(void* yyscanner, const char* s, size_t n) {
  ctx_of(yyscanner)->str_accum.append(s, n);
}

const char* literal_kind(bool is_template) { return is_template ? "template literal" : "string"; }

}  // namespace

ScratchString lpc_strip_underscores(const char* text, int len) {
  ScratchString s(text, len);
  s.erase(std::remove(s.begin(), s.end(), '_'), s.end());
  return s;
}

void lpc_lex_brace_open(void* yyscanner) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  if (!ctx->template_stack.empty() && ctx->template_stack.back().in_interp) {
    ctx->template_stack.back().brace_depth++;
  }
}

void lpc_lex_reset_context(struct compiler_context_t* ctx) {
  // Fresh compile: the previous compile's scratch_destroy freed these
  // accumulators' arena buffers, so drop every dangling ScratchString before
  // any use (deallocating into the reset arena is a harmless no-op).
  ctx->str_accum = ScratchString();
  ctx->directive_accum = ScratchString();
  ctx->directive_line = 0;
  ctx->directive_template_braces.clear();
  ctx->heredoc_terminator = ScratchString();
  ctx->heredoc_is_array = false;
  ctx->template_stack.clear();
  ctx->token_start_column = 0;
  ctx->is_char_literal = false;
  ctx->is_template = false;
  // An aborted compile can strand the #if evaluator's suppression flag
  // or kIfExpr scan mode; never leak them into the next compile.
  ctx->suppress_expansion = false;
  if (ctx->scan_mode == LpcScanMode::kIfExpr) {
    ctx->scan_mode = LpcScanMode::kNormalParse;
  }
}

bool lpc_lex_brace_close(void* yyscanner) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  if (!ctx->template_stack.empty() && ctx->template_stack.back().in_interp) {
    if (ctx->template_stack.back().brace_depth == 0) {
      // This '}' ends the ${...} interpolation: resume the template body
      // with a fresh fragment accumulator.
      ctx->template_stack.back().in_interp = false;
      ctx->str_accum.clear();
      return true;
    }
    ctx->template_stack.back().brace_depth--;
  }
  return false;
}

void lpc_lex_count_newlines(const char* text, int len) {
  for (int i = 0; i < len; i++) {
    if (text[i] == '\n') {
      total_lines++;  // the line counter itself advances natively
                      // (%option yylineno scans the matched text)
    }
  }
}

// ---------------------------------------------------------------------------
// Numeric literals
// ---------------------------------------------------------------------------

int lpc_lex_number_hex(union YYSTYPE* yylval_param, const char* text, int len) {
  auto s = lpc_strip_underscores(text + 2, len - 2);
  yylval_param->number = strtoll(s.c_str(), nullptr, 16);
  return L_NUMBER;
}

int lpc_lex_number_bin(union YYSTYPE* yylval_param, const char* text, int len) {
  auto s = lpc_strip_underscores(text + 2, len - 2);
  yylval_param->number = strtoll(s.c_str(), nullptr, 2);
  return L_NUMBER;
}

int lpc_lex_number_real(union YYSTYPE* yylval_param, const char* text, int len) {
  auto s = lpc_strip_underscores(text, len);
  yylval_param->real = strtod(s.c_str(), nullptr);
  return L_REAL;
}

int lpc_lex_number_dec(union YYSTYPE* yylval_param, const char* text, int len) {
  auto s = lpc_strip_underscores(text, len);
  yylval_param->number = strtoll(s.c_str(), nullptr, 10);
  return L_NUMBER;
}

// ---------------------------------------------------------------------------
// String / template literal escape decoding
// ---------------------------------------------------------------------------

int lpc_lex_simple_escape(char c) {
  switch (c) {
    case 'n':
      return '\n';
    case 't':
      return '\t';
    case 'r':
      return '\r';
    case 'b':
      return '\b';
    case 'a':
      return '\x07';
    case 'e':
      return '\x1b';
    case '"':
      return '"';
    case '\'':
      return '\'';
    case '`':
      return '`';
    case '$':
      return '$';
    case '\\':
      return '\\';
    default:
      return -1;
  }
}

int lpc_lex_accum_overflow(void* yyscanner, union YYSTYPE* yylval_param, bool in_template) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  if (static_cast<int>(ctx->str_accum.size()) <= MAXLINE) {
    return 0;
  }
  int tok;
  lexerror("String too long");
  if (!u8_validate(ctx->str_accum.c_str())) {
    lexerror("Invalid UTF8 string");
    tok = YYerror;
  } else {
    yylval_param->string = scratch_new_string(std::string_view(ctx->str_accum));
    ctx->is_template = in_template;
    tok = L_STRING;
  }
  // Pop the abandoned template frame (HEAD or MIDDLE/TAIL) on overflow so
  // brace-depth tracking never stays armed after leaving SC_TEMPLATE_BODY.
  if (in_template && !ctx->template_stack.empty()) {
    ctx->template_stack.pop_back();
  }
  return tok;
}

void lpc_lex_append_octal_escape(void* yyscanner, const char* text, bool is_template) {
  long long tmp = strtoll(text + 1, nullptr, 8);
  if (tmp > 255) {
    yywarn("Illegal character constant in %s.", literal_kind(is_template));
    tmp = 'x';
  }
  append_char(yyscanner, static_cast<char>(tmp));
}

void lpc_lex_append_bad_octal_escape(void* yyscanner, bool is_template) {
  // '\8'/'\9' aren't valid octal digits -- see lexer.l's comment on the
  // original hand-written scanner's embedded-NUL quirk here. Reported
  // directly as an error instead of replicating that.
  (void)yyscanner;
  std::string msg = std::string("Illegal octal escape in ") + literal_kind(is_template) + ".";
  lexerror(msg.c_str());
}

void lpc_lex_append_hex_escape(void* yyscanner, const char* text, bool is_template) {
  long long tmp = strtoll(text + 2, nullptr, 16);
  if (tmp > 255) {
    yywarn("Illegal character constant.");
    tmp = 'x';
  }
  append_char(yyscanner, static_cast<char>(tmp));
  (void)is_template;
}

void lpc_lex_append_bad_hex_escape(void* yyscanner, bool is_template) {
  append_char(yyscanner, 'x');
  yywarn("\\x must be followed by a valid hex value; interpreting as 'x' instead.");
  (void)is_template;
}

void lpc_lex_append_unicode_pair_escape(void* yyscanner, const char* text) {
  // \uXXXX\uYYYY UTF-16 surrogate pair, matched and decoded as one unit --
  // see lexer.l's rule comment for why the lead/trail hex digit ranges
  // guarantee this is exactly a D800-DBFF / DC00-DFFF pair.
  UChar pair[2];
  char lead_buf[5] = {text[2], text[3], text[4], text[5], 0};
  char trail_buf[5] = {text[8], text[9], text[10], text[11], 0};
  pair[0] = static_cast<UChar>(strtol(lead_buf, nullptr, 16));
  pair[1] = static_cast<UChar>(strtol(trail_buf, nullptr, 16));
  char utf8[4];
  UErrorCode err = U_ZERO_ERROR;
  int32_t written = 0;
  u_strToUTF8(utf8, sizeof(utf8), &written, pair, 2, &err);
  if (U_FAILURE(err)) {
    lexerror("Illegal unicode sequence.");
  } else {
    append_str(yyscanner, utf8, written);
  }
}

void lpc_lex_append_unicode_escape(void* yyscanner, const char* text) {
  // A lone \uXXXX not part of a valid pair: either a genuine single
  // (non-surrogate) code point, or a malformed/unpaired surrogate.
  UChar code = static_cast<UChar>(strtol(text + 2, nullptr, 16));
  if (U16_IS_SINGLE(code)) {
    char utf8[4];
    UErrorCode err = U_ZERO_ERROR;
    int32_t written = 0;
    u_strToUTF8(utf8, sizeof(utf8), &written, &code, 1, &err);
    if (U_FAILURE(err)) {
      lexerror("Illegal unicode sequence.");
    } else {
      append_str(yyscanner, utf8, written);
    }
  } else if (U16_IS_SURROGATE_LEAD(code)) {
    lexerror("Illegal unicode sequence. Missing surrogate trail.");
  } else {
    lexerror("Illegal unicode sequence, expecting surrogate lead, got trail.");
  }
}

void lpc_lex_append_long_unicode_escape(void* yyscanner, const char* text, int len) {
  UChar res[2];
  auto size = u_unescape(text, res, 2);
  if (size == 0) {
    lexerror("Illegal unicode sequence.");
    return;
  }
  char utf8[4];
  UErrorCode err = U_ZERO_ERROR;
  int32_t written = 0;
  u_strToUTF8(utf8, sizeof(utf8), &written, res, size, &err);
  if (U_FAILURE(err)) {
    lexerror("Illegal unicode sequence.");
  } else {
    append_str(yyscanner, utf8, written);
  }
  (void)len;
}

void lpc_lex_append_unknown_escape(void* yyscanner, const char* text, bool is_template) {
  append_char(yyscanner, text[1]);
  {
    // Fix-it: the escape means nothing, the character stands for itself
    // -- suggest dropping the backslash (rendered under the caret).
    compiler_context_t* ctx = ctx_of(yyscanner);
    int col = ctx->token_start_column + 1;
    compiler_pending_fixits.push_back(Diagnostic::FixIt{col, col + 2, ScratchString(1, text[1])});
    char msg[64];
    snprintf(msg, sizeof(msg), "Unknown escape sequence '\\%c'.", text[1]);
    yywarn("%s", msg);
  }
  (void)is_template;
}

int lpc_lex_string_close(void* yyscanner, union YYSTYPE* yylval_param) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  ctx->is_template = false;
  if (!u8_validate(ctx->str_accum.c_str())) {
    lexerror("Invalid UTF8 codepoint in string literal");
    return YYerror;
  }
  yylval_param->string = scratch_new_string(std::string_view(ctx->str_accum));
  return L_STRING;
}

int lpc_lex_template_head_or_middle(void* yyscanner, union YYSTYPE* yylval_param) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  ctx->is_template = true;
  if (!u8_validate(ctx->str_accum.c_str())) {
    if (!ctx->template_stack.empty()) {
      ctx->template_stack.pop_back();
    }
    lexerror("Invalid UTF8 codepoint in template literal");
    return YYerror;
  }
  if (!ctx->template_stack.empty()) {
    TemplateFrame& frame = ctx->template_stack.back();
    if (!frame.interpolated && static_cast<int>(ctx->template_stack.size()) >= MAX_TEMPLATE_NESTING) {
      ctx->template_stack.pop_back();
      lexerror("Template literal nesting too deep");
      return YYerror;
    }
    bool is_cont = frame.interpolated;
    frame.interpolated = true;
    frame.in_interp = true;
    frame.brace_depth = 0;
    yylval_param->string = scratch_new_string(std::string_view(ctx->str_accum));
    return is_cont ? L_TEMPLATE_MIDDLE : L_TEMPLATE_HEAD;
  }
  yylval_param->string = scratch_new_string(std::string_view(ctx->str_accum));
  return L_TEMPLATE_HEAD;
}

int lpc_lex_template_tail_or_string(void* yyscanner, union YYSTYPE* yylval_param) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  ctx->is_template = true;
  bool is_cont = !ctx->template_stack.empty() && ctx->template_stack.back().interpolated;
  if (!ctx->template_stack.empty()) {
    ctx->template_stack.pop_back();
  }
  if (!u8_validate(ctx->str_accum.c_str())) {
    lexerror("Invalid UTF8 codepoint in template literal");
    return YYerror;
  }
  yylval_param->string = scratch_new_string(std::string_view(ctx->str_accum));
  return is_cont ? L_TEMPLATE_TAIL : L_STRING;
}

void lpc_lex_close_file_templates(void* yyscanner, int file_depth) {
  compiler_context_t* ctx = ctx_of(yyscanner);
  bool unterminated = false;
  while (!ctx->template_stack.empty() && ctx->template_stack.back().file_depth >= file_depth) {
    ctx->template_stack.pop_back();
    unterminated = true;
  }
  if (unterminated) {
    lexerror("End of file in template literal");
  }
}

// ---------------------------------------------------------------------------
// Character literal escape decoding (writes directly to yylval.number, no
// accumulator -- a char literal's body is exactly one escape/byte).
// ---------------------------------------------------------------------------

LPC_INT lpc_lex_char_octal_escape(const char* text) {
  LPC_INT val = strtoll(text + 1, nullptr, 8);
  if (val > 255) {
    yywarn("Illegal character constant.");
    val = 'x';
  }
  return val;
}

LPC_INT lpc_lex_char_hex_escape(const char* text) {
  LPC_INT val = strtoll(text + 2, nullptr, 16);
  if (val > 255) {
    yywarn("Illegal character constant.");
    val = 'x';
  }
  return val;
}

LPC_INT lpc_lex_char_bad_hex_escape() {
  yywarn("\\x must be followed by a valid hex value; interpreting as 'x' instead.");
  return 'x';
}

LPC_INT lpc_lex_char_unknown_escape(const char* text) {
  yywarn("Unknown \\ escape.");
  return static_cast<unsigned char>(text[1]);
}

int lpc_lex_char_error(union YYSTYPE* yylval_param) {
  lexerror("Illegal character constant");
  yylval_param->number = 0;
  return L_NUMBER;
}

// ---------------------------------------------------------------------------
// $N / $ function-pointer parameter tokens
// ---------------------------------------------------------------------------

int lpc_lex_function_param(union YYSTYPE* yylval_param, const char* text, int len,
                           void* yyscanner) {
  LpcScanMode const mode = ctx_of(yyscanner)->scan_mode;
  if (mode == LpcScanMode::kIfExpr) {
    return len == 1 ? '$' : static_cast<int>(YYerror);
  }
  if (mode == LpcScanMode::kNormalParse) {
    if (!current_function_context) {
      lexerror("$var illegal outside of function pointer.");
      return YYerror;
    }
    if (current_function_context->num_parameters < 0) {
      lexerror("$var illegal inside anonymous function pointer.");
      return YYerror;
    }
  }
  if (len == 1) {
    // Bare "$".
    return '$';
  }
  if (len - 1 > MAXLINE - 5) {
    lexerror("Line too long");
    return kLpcLexFunctionParamRetry;
  }
  yylval_param->number = atoll(text + 1) - 1;
  if (yylval_param->number < 0) {
    lexerror("In function parameter $num, num must be >= 1.");
  } else if (yylval_param->number > 254) {
    lexerror("only 255 parameters allowed.");
  } else if (mode == LpcScanMode::kNormalParse &&
             yylval_param->number >= current_function_context->num_parameters) {
    current_function_context->num_parameters = yylval_param->number + 1;
  }
  return L_PARAMETER;
}

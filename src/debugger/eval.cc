// Pure C++, side-effect-free LPC expression evaluator and logpoint formatter
// for the DAP debugger. Parses expressions to immutable ASTs (ExprNode) once at
// parse time so conditional breakpoints and logpoints never re-parse or invoke
// the LPC compiler/VM, and caps AST size, nesting depth, evaluation steps, and
// synthesized container sizes to bound CPU and memory.

#include "base/std.h"

#include "debugger/eval.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <limits>
#include <optional>
#include <unordered_set>
#include <utility>

#include "base/internal/EGCIterator.h"
#include "base/internal/stralloc.h"
#include "base/internal/strutils.h"
#include "include/function.h"
#include "interactive.h"
#include "packages/core/dns.h"
#include "user.h"
#include "vm/internal/base/array.h"
#include "vm/internal/base/buffer.h"
#include "vm/internal/base/interpret.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/base/mapping.h"
#include "vm/internal/base/object.h"
#include "vm/internal/simulate.h"

namespace dbg {

namespace {

size_t max_allowed_string_bytes() {
  LPC_INT const cfg = CONFIG_INT(__MAX_STRING_LENGTH__);
  if (cfg <= 0) return 0;
  return std::min<size_t>(kMaxResultStringBytes, static_cast<size_t>(cfg));
}

size_t max_allowed_array_size() {
  LPC_INT const cfg = CONFIG_INT(__MAX_ARRAY_SIZE__);
  if (cfg <= 0) return 0;
  return std::min<size_t>(kMaxResultArraySize, static_cast<size_t>(cfg));
}

size_t max_allowed_mapping_size() {
  LPC_INT const cfg = CONFIG_INT(__MAX_MAPPING_SIZE__);
  if (cfg <= 0) return 0;
  return std::min<size_t>(kMaxResultMappingSize, static_cast<size_t>(cfg));
}

size_t max_allowed_buffer_bytes() {
  LPC_INT const cfg = CONFIG_INT(__MAX_BUFFER_SIZE__);
  if (cfg <= 0) return 0;
  return std::min<size_t>(kMaxResultBufferBytes, static_cast<size_t>(cfg));
}

std::string_view svalue_str_view(const svalue_t& sv) {
  if (sv.type != T_STRING || !sv.u.string) return {};
  return std::string_view(sv.u.string, SVALUE_STRLEN(&sv));
}

LPC_INT clamp_range_i64(LPC_INT bound, LPC_INT len) {
  if (len < 0) len = 0;
  if (len >= INT64_MAX) return bound;
  if (bound > len + 1) return len + 1;
  if (bound < -(len + 1)) return -(len + 1);
  return bound;
}

LPC_INT clamp_buf_range_i64(LPC_INT bound, LPC_INT len) {
  LPC_INT const lim = CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__)
                          ? (len > (INT64_MAX - 1) / 2 ? (INT64_MAX - 1) : 2 * len)
                          : len;
  return clamp_range_i64(bound, lim);
}

bool float_to_lpc_int(LPC_FLOAT d, LPC_INT& out, std::string& err) {
  // 2^63 is exact in IEEE-754 double; INT64_MAX rounds up to 2^63, so strict `< 2^63`
  // and `>= -2^63` characterizes all float values whose truncated int fits in int64_t.
  double const p63 = std::ldexp(1.0, 63);
  if (!std::isfinite(d) || d < -p63 || d >= p63) {
    err = "float value out of integer range";
    return false;
  }
  out = static_cast<LPC_INT>(d);
  return true;
}

bool is_known_builtin(std::string_view name) {
  static constexpr std::string_view kBuiltins[] = {
      "abs",
      "all_inventory",
      "arrayp",
      "base_name",
      "bufferp",
      "classp",
      "clonep",
      "deep_inherit_list",
      "deep_inventory",
      "environment",
      "explode",
      "file_name",
      "find_object",
      "first_inventory",
      "floatp",
      "function_exists",
      "functionp",
      "implode",
      "inherit_list",
      "inherits",
      "interactive",
      "intp",
      "keys",
      "living",
      "lower_case",
      "mapp",
      "max",
      "member_array",
      "min",
      "next_inventory",
      "nullp",
      "objectp",
      "objects",
      "pointerp",
      "previous_object",
      "query_ip_number",
      "sizeof",
      "stringp",
      "strlen",
      "strsrch",
      "this_interactive",
      "this_object",
      "this_player",
      "to_float",
      "to_int",
      "typeof",
      "undefinedp",
      "upper_case",
      "users",
      "values",
  };
  return std::binary_search(std::begin(kBuiltins), std::end(kBuiltins), name);
}

// ---------------------------------------------------------------------------
// Lexer
// ---------------------------------------------------------------------------

enum class TokKind : uint8_t {
  kEof,
  kInt,
  kFloat,
  kString,
  kIdent,
  kLParen,
  kRParen,
  kLBracket,
  kRBracket,
  kLBrace,
  kRBrace,
  kDot,
  kDotDot,
  kArrow,
  kComma,
  kColon,
  kQuestion,
  kNullish,  // ??
  kLOr,      // ||
  kLAnd,     // &&
  kBitOr,    // |
  kBitXor,   // ^
  kBitAnd,   // &
  kEq,       // ==
  kNe,       // !=
  kLt,       // <
  kLe,       // <=
  kGt,       // >
  kGe,       // >=
  kShl,      // <<
  kShr,      // >>
  kPlus,     // +
  kMinus,    // -
  kMul,      // *
  kDiv,      // /
  kMod,      // %
  kNot,      // !
  kBitNot,   // ~
};

struct Token {
  TokKind kind = TokKind::kEof;
  uint64_t uval = 0;  // kInt: unsigned magnitude (allows parsing 9223372036854775808 after unary '-')
  double fval = 0.0;
  std::string text;
};

int hex_digit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

class Lexer {
 public:
  Lexer(std::string_view src, size_t start_pos, bool stop_at_rbrace)
      : src_(src), pos_(start_pos), stop_at_rbrace_(stop_at_rbrace) {}

  size_t pos() const { return pos_; }

  bool next(Token& out, std::string& err) {
    out = Token{};
    if (!skip_ws_and_comments(err)) return false;
    if (pos_ >= src_.size()) {
      out.kind = TokKind::kEof;
      return true;
    }
    if (stop_at_rbrace_ && brace_depth_ == 0 && src_[pos_] == '}') {
      out.kind = TokKind::kEof;
      return true;
    }

    char const c = src_[pos_];
    if (c == '\0') {
      err = "NUL byte in expression";
      return false;
    }

    // Two-character delimiters checked BEFORE single characters. Array `({ ... })`
    // and mapping `([ ... ])` use individual `(`, `{`, `}`, `[`, `]`, `)` tokens
    // just like compiler/internal/lexer.l so `sizeof(arr[1..2])` (`])`) never collides.
    if (pos_ + 1 < src_.size()) {
      char const n = src_[pos_ + 1];
      if (c == '.' && n == '.') return emit2(TokKind::kDotDot, out);
      if (c == '-' && n == '>') return emit2(TokKind::kArrow, out);
      if (c == '?' && n == '?') {
        if (pos_ + 2 < src_.size() && src_[pos_ + 2] == '=') return reject_mut(err);
        return emit2(TokKind::kNullish, out);
      }
      if (c == '|' && n == '|') {
        if (pos_ + 2 < src_.size() && src_[pos_ + 2] == '=') return reject_mut(err);
        return emit2(TokKind::kLOr, out);
      }
      if (c == '&' && n == '&') {
        if (pos_ + 2 < src_.size() && src_[pos_ + 2] == '=') return reject_mut(err);
        return emit2(TokKind::kLAnd, out);
      }
      if (c == '=' && n == '=') return emit2(TokKind::kEq, out);
      if (c == '!' && n == '=') return emit2(TokKind::kNe, out);
      if (c == '<' && n == '=') return emit2(TokKind::kLe, out);
      if (c == '>' && n == '=') return emit2(TokKind::kGe, out);
      if (c == '<' && n == '<') {
        if (pos_ + 2 < src_.size() && src_[pos_ + 2] == '=') return reject_mut(err);
        return emit2(TokKind::kShl, out);
      }
      if (c == '>' && n == '>') {
        if (pos_ + 2 < src_.size() && src_[pos_ + 2] == '=') return reject_mut(err);
        return emit2(TokKind::kShr, out);
      }
      if ((c == '+' && (n == '+' || n == '=')) || (c == '-' && (n == '-' || n == '=')) ||
          ((c == '*' || c == '/' || c == '%' || c == '&' || c == '|' || c == '^') && n == '=')) {
        return reject_mut(err);
      }
    }

    if (c == '=') return reject_mut(err);
    if (c == '"') return lex_string(out, err);
    if (c == '\'') return lex_char(out, err);
    if (std::isdigit(static_cast<unsigned char>(c)) ||
        (c == '.' && pos_ + 1 < src_.size() && std::isdigit(static_cast<unsigned char>(src_[pos_ + 1])))) {
      return lex_number(out, err);
    }
    if (std::isalpha(static_cast<unsigned char>(c)) || c == '_') {
      size_t const start = pos_++;
      while (pos_ < src_.size() &&
             (std::isalnum(static_cast<unsigned char>(src_[pos_])) || src_[pos_] == '_')) {
        pos_++;
      }
      out.kind = TokKind::kIdent;
      out.text.assign(src_.substr(start, pos_ - start));
      return true;
    }

    pos_++;
    switch (c) {
      case '(':
        out.kind = TokKind::kLParen;
        return true;
      case ')':
        out.kind = TokKind::kRParen;
        return true;
      case '[':
        out.kind = TokKind::kLBracket;
        return true;
      case ']':
        out.kind = TokKind::kRBracket;
        return true;
      case '{':
        brace_depth_++;
        out.kind = TokKind::kLBrace;
        return true;
      case '}':
        if (brace_depth_ > 0) brace_depth_--;
        out.kind = TokKind::kRBrace;
        return true;
      case '.':
        out.kind = TokKind::kDot;
        return true;
      case ',':
        out.kind = TokKind::kComma;
        return true;
      case ':':
        out.kind = TokKind::kColon;
        return true;
      case '?':
        out.kind = TokKind::kQuestion;
        return true;
      case '|':
        out.kind = TokKind::kBitOr;
        return true;
      case '^':
        out.kind = TokKind::kBitXor;
        return true;
      case '&':
        out.kind = TokKind::kBitAnd;
        return true;
      case '<':
        out.kind = TokKind::kLt;
        return true;
      case '>':
        out.kind = TokKind::kGt;
        return true;
      case '+':
        out.kind = TokKind::kPlus;
        return true;
      case '-':
        out.kind = TokKind::kMinus;
        return true;
      case '*':
        out.kind = TokKind::kMul;
        return true;
      case '/':
        out.kind = TokKind::kDiv;
        return true;
      case '%':
        out.kind = TokKind::kMod;
        return true;
      case '!':
        out.kind = TokKind::kNot;
        return true;
      case '~':
        out.kind = TokKind::kBitNot;
        return true;
      default:
        err = std::string("unexpected character '") + c + "' in expression";
        return false;
    }
  }

 private:
  bool emit2(TokKind k, Token& out) {
    pos_ += 2;
    out.kind = k;
    return true;
  }

  bool reject_mut(std::string& err) {
    err = "assignment and mutation operators are not supported in debugger expressions (use setVariable / set)";
    return false;
  }

  bool skip_ws_and_comments(std::string& err) {
    while (pos_ < src_.size()) {
      char const c = src_[pos_];
      if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
        pos_++;
        continue;
      }
      if (c == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '/') {
        pos_ += 2;
        while (pos_ < src_.size() && src_[pos_] != '\n') pos_++;
        continue;
      }
      if (c == '/' && pos_ + 1 < src_.size() && src_[pos_ + 1] == '*') {
        pos_ += 2;
        bool closed = false;
        while (pos_ + 1 < src_.size()) {
          if (src_[pos_] == '*' && src_[pos_ + 1] == '/') {
            pos_ += 2;
            closed = true;
            break;
          }
          pos_++;
        }
        if (!closed) {
          err = "unterminated block comment in expression";
          return false;
        }
        continue;
      }
      break;
    }
    return true;
  }

  bool append_unicode_cp(UChar32 cp, std::string& dst, std::string& err) {
    if (cp == 0) {
      err = "NUL byte in string literal";
      return false;
    }
    if (cp < 0 || cp > 0x10ffff || U_IS_SURROGATE(cp)) {
      err = "invalid Unicode escape sequence";
      return false;
    }
    uint8_t utf8[U8_MAX_LENGTH];
    int32_t ulen = 0;
    UBool is_err = false;
    U8_APPEND(utf8, ulen, static_cast<int32_t>(sizeof(utf8)), cp, is_err);
    if (is_err || ulen <= 0) {
      err = "invalid Unicode escape sequence";
      return false;
    }
    dst.append(reinterpret_cast<const char*>(utf8), static_cast<size_t>(ulen));
    return true;
  }

  bool read_hex_n(int n, uint32_t& out_val) {
    if (pos_ + static_cast<size_t>(n) > src_.size()) return false;
    uint32_t v = 0;
    for (int k = 0; k < n; k++) {
      int const d = hex_digit(src_[pos_ + static_cast<size_t>(k)]);
      if (d < 0) return false;
      v = (v << 4) | static_cast<uint32_t>(d);
    }
    pos_ += static_cast<size_t>(n);
    out_val = v;
    return true;
  }

  bool read_escape(unsigned int& codepoint, bool in_string, std::string* dst_utf8,
                   std::string& err) {
    if (pos_ >= src_.size()) {
      err = "unterminated escape sequence";
      return false;
    }
    char const e = src_[pos_++];
    switch (e) {
      case 'n':
        codepoint = '\n';
        return true;
      case 'r':
        codepoint = '\r';
        return true;
      case 't':
        codepoint = '\t';
        return true;
      case 'a':
        codepoint = '\a';
        return true;
      case 'b':
        codepoint = '\b';
        return true;
      case 'e':
        codepoint = 0x1b;
        return true;
      case '\\':
      case '"':
      case '\'':
      case '`':
      case '$':
        codepoint = static_cast<unsigned char>(e);
        return true;
      case 'x': {
        uint64_t v = 0;
        int count = 0;
        while (pos_ < src_.size()) {
          int const d = hex_digit(src_[pos_]);
          if (d < 0) break;
          if (v <= 255) v = (v << 4) | static_cast<uint64_t>(d);
          pos_++;
          count++;
        }
        if (count == 0) {
          err = "invalid \\x escape sequence";
          return false;
        }
        codepoint = (v > 255) ? static_cast<unsigned int>('x') : static_cast<unsigned int>(v);
        return true;
      }
      case 'u': {
        uint32_t u16 = 0;
        if (!read_hex_n(4, u16)) {
          err = "invalid \\u escape sequence";
          return false;
        }
        UChar32 cp = static_cast<UChar32>(u16);
        if (U16_IS_LEAD(u16)) {
          if (pos_ + 2 > src_.size() || src_[pos_] != '\\' || src_[pos_ + 1] != 'u') {
            err = "invalid \\u Unicode sequence (missing trail surrogate)";
            return false;
          }
          pos_ += 2;
          uint32_t trail = 0;
          if (!read_hex_n(4, trail) || !U16_IS_TRAIL(trail)) {
            err = "invalid \\u Unicode trail surrogate";
            return false;
          }
          cp = U16_GET_SUPPLEMENTARY(u16, trail);
        } else if (U16_IS_TRAIL(u16)) {
          err = "unexpected Unicode trail surrogate";
          return false;
        }
        if (in_string && dst_utf8) {
          if (!append_unicode_cp(cp, *dst_utf8, err)) return false;
          codepoint = 0x100u;  // sentinel: already appended to dst_utf8
          return true;
        }
        codepoint = static_cast<unsigned int>(cp);
        return true;
      }
      case 'U': {
        uint32_t cp32 = 0;
        if (!read_hex_n(8, cp32) || cp32 > 0x10ffffu || U_IS_SURROGATE(cp32)) {
          err = "invalid \\U escape sequence";
          return false;
        }
        if (in_string && dst_utf8) {
          if (!append_unicode_cp(static_cast<UChar32>(cp32), *dst_utf8, err)) return false;
          codepoint = 0x100u;
          return true;
        }
        codepoint = static_cast<unsigned int>(cp32);
        return true;
      }
      default:
        if (e == '8' || e == '9') {
          err = "illegal octal escape sequence";
          return false;
        }
        if (e >= '0' && e <= '7') {
          uint64_t v = static_cast<uint64_t>(e - '0');
          while (pos_ < src_.size() && src_[pos_] >= '0' && src_[pos_] <= '7') {
            if (v <= 255) v = (v << 3) | static_cast<uint64_t>(src_[pos_] - '0');
            pos_++;
          }
          codepoint = (v > 255) ? static_cast<unsigned int>('x') : static_cast<unsigned int>(v);
          return true;
        }
        codepoint = static_cast<unsigned char>(e);
        return true;
    }
  }

  bool lex_string(Token& out, std::string& err) {
    pos_++;  // consume opening "
    std::string val;
    size_t const max_str = max_allowed_string_bytes();
    while (pos_ < src_.size()) {
      char const c = src_[pos_++];
      if (c == '"') {
        if (!u8_validate(reinterpret_cast<const uint8_t*>(val.data()), val.size())) {
          err = "invalid UTF-8 string literal";
          return false;
        }
        out.kind = TokKind::kString;
        out.text = std::move(val);
        return true;
      }
      if (c == '\0' || c == '\n' || c == '\r') {
        err = "unterminated string literal";
        return false;
      }
      if (c == '\\') {
        unsigned int cp = 0;
        size_t const before = val.size();
        if (!read_escape(cp, /*in_string=*/true, &val, err)) return false;
        if (val.size() > max_str) {
          err = "string literal exceeds maximum length";
          return false;
        }
        if (val.size() == before) {
          if (cp == 0) {
            err = "NUL byte in string literal";
            return false;
          }
          if (val.size() + 1 > max_str) {
            err = "string literal exceeds maximum length";
            return false;
          }
          val.push_back(static_cast<char>(cp & 0xff));
        }
      } else {
        if (val.size() + 1 > max_str) {
          err = "string literal exceeds maximum length";
          return false;
        }
        val.push_back(c);
      }
    }
    err = "unterminated string literal";
    return false;
  }

  bool lex_char(Token& out, std::string& err) {
    pos_++;  // consume opening '
    if (pos_ >= src_.size()) {
      err = "unterminated character literal";
      return false;
    }
    uint64_t code = 0;
    char const c = src_[pos_++];
    if (c == '\'' || c == '\0' || c == '\n' || c == '\r') {
      err = "empty or invalid character literal";
      return false;
    }
    if (c == '\\') {
      unsigned int esc = 0;
      if (!read_escape(esc, /*in_string=*/false, nullptr, err)) return false;
      code = esc;
    } else if (static_cast<unsigned char>(c) < 0x80u) {
      code = static_cast<unsigned char>(c);
    } else {
      // Single UTF-8 codepoint literal up to 4 bytes
      size_t const cp_start = pos_ - 1;
      unsigned char const b0 = static_cast<unsigned char>(c);
      int need = 0;
      UChar32 cp = 0;
      if ((b0 & 0xe0u) == 0xc0u) {
        need = 1;
        cp = b0 & 0x1fu;
      } else if ((b0 & 0xf0u) == 0xe0u) {
        need = 2;
        cp = b0 & 0x0fu;
      } else if ((b0 & 0xf8u) == 0xf0u) {
        need = 3;
        cp = b0 & 0x07u;
      } else {
        err = "invalid UTF-8 character literal";
        return false;
      }
      if (pos_ + static_cast<size_t>(need) > src_.size()) {
        err = "unterminated UTF-8 character literal";
        return false;
      }
      for (int k = 0; k < need; k++) {
        unsigned char const cb = static_cast<unsigned char>(src_[pos_++]);
        if ((cb & 0xc0u) != 0x80u) {
          err = "invalid UTF-8 character literal";
          return false;
        }
        cp = (cp << 6) | (cb & 0x3fu);
      }
      if (!u8_validate(reinterpret_cast<const uint8_t*>(src_.data() + cp_start),
                       static_cast<size_t>(1 + need))) {
        err = "invalid UTF-8 character literal";
        return false;
      }
      code = static_cast<uint64_t>(cp);
    }
    if (pos_ >= src_.size() || src_[pos_] != '\'') {
      err = "unterminated character literal";
      return false;
    }
    pos_++;
    out.kind = TokKind::kInt;
    out.uval = code;
    return true;
  }

  bool lex_number(Token& out, std::string& err) {
    auto consume_digits = [&](auto pred, std::string* accum, bool* saw_digit_out = nullptr) -> void {
      bool saw_digit = false;
      bool trailing_sep = false;
      while (pos_ < src_.size()) {
        char const ch = src_[pos_];
        if (pred(ch)) {
          saw_digit = true;
          trailing_sep = false;
          if (accum) accum->push_back(ch);
          pos_++;
        } else if (ch == '_' && saw_digit && !trailing_sep && pos_ + 1 < src_.size() &&
                   pred(src_[pos_ + 1])) {
          trailing_sep = true;
          pos_++;
        } else {
          break;
        }
      }
      if (saw_digit_out) *saw_digit_out = saw_digit;
    };

    if (src_[pos_] == '0' && pos_ + 1 < src_.size() &&
        (src_[pos_ + 1] == 'x' || src_[pos_ + 1] == 'X')) {
      pos_ += 2;
      uint64_t v = 0;
      bool saw = false;
      bool trail = false;
      while (pos_ < src_.size()) {
        int const d = hex_digit(src_[pos_]);
        if (d >= 0) {
          saw = true;
          trail = false;
          if (v > (std::numeric_limits<uint64_t>::max() - static_cast<uint64_t>(d)) / 16u) {
            err = "integer literal overflow";
            return false;
          }
          v = v * 16u + static_cast<uint64_t>(d);
          pos_++;
        } else if (src_[pos_] == '_' && saw && !trail && pos_ + 1 < src_.size() &&
                   hex_digit(src_[pos_ + 1]) >= 0) {
          trail = true;
          pos_++;
        } else {
          break;
        }
      }
      if (!saw) {
        err = "invalid hex literal";
        return false;
      }
      out.kind = TokKind::kInt;
      out.uval = v;
      return true;
    }

    if (src_[pos_] == '0' && pos_ + 1 < src_.size() &&
        (src_[pos_ + 1] == 'b' || src_[pos_ + 1] == 'B')) {
      pos_ += 2;
      uint64_t v = 0;
      bool saw = false;
      bool trail = false;
      while (pos_ < src_.size()) {
        char const ch = src_[pos_];
        if (ch == '0' || ch == '1') {
          saw = true;
          trail = false;
          uint64_t const d = static_cast<uint64_t>(ch - '0');
          if (v > (std::numeric_limits<uint64_t>::max() - d) / 2u) {
            err = "integer literal overflow";
            return false;
          }
          v = (v << 1) | d;
          pos_++;
        } else if (ch == '_' && saw && !trail && pos_ + 1 < src_.size() &&
                   (src_[pos_ + 1] == '0' || src_[pos_ + 1] == '1')) {
          trail = true;
          pos_++;
        } else {
          break;
        }
      }
      if (!saw) {
        err = "invalid binary literal";
        return false;
      }
      out.kind = TokKind::kInt;
      out.uval = v;
      return true;
    }

    auto is_dec = [](char ch) { return std::isdigit(static_cast<unsigned char>(ch)) != 0; };
    std::string slice;
    bool is_float = false;
    consume_digits(is_dec, &slice);

    // Critical: in `1..3`, `.` followed by `.` is the `..` range operator, NOT a float!
    if (pos_ < src_.size() && src_[pos_] == '.' &&
        !(pos_ + 1 < src_.size() && src_[pos_ + 1] == '.')) {
      is_float = true;
      slice.push_back('.');
      pos_++;
      consume_digits(is_dec, &slice);
    }
    if (pos_ < src_.size() && (src_[pos_] == 'e' || src_[pos_] == 'E')) {
      is_float = true;
      slice.push_back(src_[pos_++]);
      if (pos_ < src_.size() && (src_[pos_] == '+' || src_[pos_] == '-')) {
        slice.push_back(src_[pos_++]);
      }
      bool exp_saw = false;
      consume_digits(is_dec, &slice, &exp_saw);
      if (!exp_saw) {
        err = "malformed floating-point exponent";
        return false;
      }
    }

    if (is_float) {
      char* endp = nullptr;
      double const d = std::strtod(slice.c_str(), &endp);
      if (!endp || endp != slice.c_str() + slice.size() || !std::isfinite(d)) {
        err = "floating-point literal overflow";
        return false;
      }
      out.kind = TokKind::kFloat;
      out.fval = d;
      return true;
    }

    // FluffOS LPC decimal integers (leading 0 is base-10, not octal).
    uint64_t v = 0;
    for (char ch : slice) {
      uint64_t const d = static_cast<uint64_t>(ch - '0');
      if (v > (std::numeric_limits<uint64_t>::max() - d) / 10u) {
        err = "integer literal overflow";
        return false;
      }
      v = v * 10u + d;
    }
    out.kind = TokKind::kInt;
    out.uval = v;
    return true;
  }

  std::string_view src_;
  size_t pos_ = 0;
  size_t brace_depth_ = 0;
  bool stop_at_rbrace_ = false;
};

}  // namespace

// ---------------------------------------------------------------------------
// AST Definition
// ---------------------------------------------------------------------------

struct ExprNode {
  enum class Kind : uint8_t {
    kInt,
    kFloat,
    kString,
    kIdent,
    kArrayLit,
    kMapLit,
    kCall,
    kIndex,
    kRIndex,
    kSlice,
    kMemberDot,
    kMemberArrow,
    kUnary,
    kCast,
    kBinary,
    kTernary,
  };

  enum class CastType : uint8_t { kInt, kFloat, kString };

  Kind kind = Kind::kInt;
  TokKind op = TokKind::kEof;
  CastType cast_type = CastType::kInt;
  bool slice_from_end = false;
  bool slice_to_end = false;
  LPC_INT ival = 0;
  LPC_FLOAT fval = 0.0;
  std::string text;
  std::shared_ptr<const ExprNode> lhs;
  std::shared_ptr<const ExprNode> rhs;
  std::shared_ptr<const ExprNode> extra;
  std::vector<std::shared_ptr<const ExprNode>> elems;
  std::vector<std::shared_ptr<const ExprNode>> map_vals;
};

namespace {

// ---------------------------------------------------------------------------
// Recursive-Descent Parser
// ---------------------------------------------------------------------------

class Parser {
 public:
  Parser(std::string_view src, size_t start_pos, bool stop_at_rbrace)
      : lex_(src, start_pos, stop_at_rbrace) {}

  size_t end_pos() const { return has_peek_ ? peek_pos_ : lex_.pos(); }

  bool parse_root(std::shared_ptr<const ExprNode>& out, std::string& err) {
    if (!advance(err)) return false;
    if (cur_.kind == TokKind::kEof) {
      err = "empty expression";
      return false;
    }
    out = parse_ternary(err);
    if (!out) return false;
    if (cur_.kind != TokKind::kEof) {
      err = "unexpected trailing token in expression";
      return false;
    }
    return true;
  }

 private:
  struct DepthGuard {
    size_t& d;
    bool ok;
    explicit DepthGuard(size_t& depth_ref, std::string& err) : d(depth_ref), ok(true) {
      if (++d > kMaxParseDepth) {
        ok = false;
        err = "expression nesting exceeds maximum depth";
      }
    }
    ~DepthGuard() { d--; }
  };

  std::shared_ptr<ExprNode> make_node(ExprNode::Kind k, std::string& err) {
    if (++nodes_ > kMaxAstNodes) {
      err = "expression exceeds maximum complexity";
      return nullptr;
    }
    auto n = std::make_shared<ExprNode>();
    n->kind = k;
    return n;
  }

  bool advance(std::string& err) {
    if (has_peek_) {
      cur_ = std::move(peek_);
      has_peek_ = false;
      return true;
    }
    return lex_.next(cur_, err);
  }

  bool peek_next(Token& out, std::string& err) {
    if (!has_peek_) {
      size_t const saved = lex_.pos();
      if (!lex_.next(peek_, err)) return false;
      peek_pos_ = saved;
      has_peek_ = true;
    }
    out = peek_;
    return true;
  }

  bool match(TokKind k, std::string& err) {
    if (cur_.kind != k) return false;
    return advance(err);
  }

  bool expect(TokKind k, const char* msg, std::string& err) {
    if (cur_.kind != k) {
      err = msg;
      return false;
    }
    return advance(err);
  }

  static int bin_prec(TokKind k) {
    switch (k) {
      case TokKind::kNullish:
        return 1;
      case TokKind::kLOr:
        return 2;
      case TokKind::kLAnd:
        return 3;
      case TokKind::kBitOr:
        return 4;
      case TokKind::kBitXor:
        return 5;
      case TokKind::kBitAnd:
        return 6;
      case TokKind::kEq:
      case TokKind::kNe:
        return 7;
      case TokKind::kLt:
      case TokKind::kLe:
      case TokKind::kGt:
      case TokKind::kGe:
        return 8;
      case TokKind::kShl:
      case TokKind::kShr:
        return 9;
      case TokKind::kPlus:
      case TokKind::kMinus:
        return 10;
      case TokKind::kMul:
      case TokKind::kDiv:
      case TokKind::kMod:
        return 11;
      default:
        return 0;
    }
  }

  std::shared_ptr<const ExprNode> parse_ternary(std::string& err) {
    DepthGuard dg(depth_, err);
    if (!dg.ok) return nullptr;
    auto cond = parse_binary(1, err);
    if (!cond) return nullptr;
    if (cur_.kind == TokKind::kQuestion) {
      if (!advance(err)) return nullptr;
      auto then_e = parse_ternary(err);
      if (!then_e) return nullptr;
      if (!expect(TokKind::kColon, "expected ':' in ternary expression", err)) return nullptr;
      auto else_e = parse_ternary(err);
      if (!else_e) return nullptr;
      auto n = make_node(ExprNode::Kind::kTernary, err);
      if (!n) return nullptr;
      n->lhs = std::move(cond);
      n->rhs = std::move(then_e);
      n->extra = std::move(else_e);
      return n;
    }
    return cond;
  }

  std::shared_ptr<const ExprNode> parse_binary(int min_prec, std::string& err) {
    auto left = parse_unary(err);
    if (!left) return nullptr;
    while (true) {
      int const prec = bin_prec(cur_.kind);
      if (prec < min_prec) break;
      TokKind const op = cur_.kind;
      if (!advance(err)) return nullptr;
      auto right = parse_binary(prec + 1, err);
      if (!right) return nullptr;
      auto n = make_node(ExprNode::Kind::kBinary, err);
      if (!n) return nullptr;
      n->op = op;
      n->lhs = std::move(left);
      n->rhs = std::move(right);
      left = std::move(n);
    }
    return left;
  }

  bool try_parse_cast_start(ExprNode::CastType& ctype, std::string& err, bool& matched) {
    matched = false;
    if (cur_.kind != TokKind::kLParen) return true;
    Token pk;
    if (!peek_next(pk, err)) return false;
    if (pk.kind != TokKind::kIdent ||
        (pk.text != "int" && pk.text != "float" && pk.text != "string")) {
      return true;
    }
    // Check if followed by ')' by saving lexer? Wait: we only have 1-token lookahead, so
    // check `pk.text`: inside parenthesized expressions `(int)` is never valid without
    // casting something (since `int` alone is not a value/variable of type type), EXCEPT
    // what if someone actually named a local variable `int`? No, `int` is a reserved keyword
    // in LPC and CANNOT be a variable name! `float` and `string` are ALSO reserved keywords
    // in LPC and cannot be identifiers! Thus `(int)`, `(float)`, `(string)` are UNAMBIGUOUS!
    if (pk.text == "int") {
      ctype = ExprNode::CastType::kInt;
    } else if (pk.text == "float") {
      ctype = ExprNode::CastType::kFloat;
    } else {
      ctype = ExprNode::CastType::kString;
    }
    if (!advance(err)) return false;  // now at 'int'/'float'/'string'
    if (!advance(err)) return false;  // now past keyword
    if (!expect(TokKind::kRParen, "expected ')' after type cast", err)) return false;
    matched = true;
    return true;
  }

  std::shared_ptr<const ExprNode> parse_unary(std::string& err) {
    if (cur_.kind == TokKind::kLParen) {
      ExprNode::CastType ctype = ExprNode::CastType::kInt;
      bool is_cast = false;
      if (!try_parse_cast_start(ctype, err, is_cast)) return nullptr;
      if (is_cast) {
        DepthGuard dg(depth_, err);
        if (!dg.ok) return nullptr;
        auto operand = parse_unary(err);
        if (!operand) return nullptr;
        auto n = make_node(ExprNode::Kind::kCast, err);
        if (!n) return nullptr;
        n->cast_type = ctype;
        n->lhs = std::move(operand);
        return n;
      }
    }

    if (cur_.kind == TokKind::kMinus) {
      if (!advance(err)) return nullptr;
      // Handle `-9223372036854775808` (INT64_MIN) directly on an integer literal
      if (cur_.kind == TokKind::kInt) {
        uint64_t const abs_min =
            static_cast<uint64_t>(std::numeric_limits<LPC_INT>::max()) + 1u;
        if (cur_.uval == abs_min) {
          if (!advance(err)) return nullptr;
          auto n = make_node(ExprNode::Kind::kInt, err);
          if (!n) return nullptr;
          n->ival = std::numeric_limits<LPC_INT>::min();
          return n;
        }
        if (cur_.uval > abs_min) {
          err = "integer literal overflow";
          return nullptr;
        }
        LPC_INT const negated = -static_cast<LPC_INT>(cur_.uval);
        if (!advance(err)) return nullptr;
        auto n = make_node(ExprNode::Kind::kInt, err);
        if (!n) return nullptr;
        n->ival = negated;
        return n;
      }
      DepthGuard dg(depth_, err);
      if (!dg.ok) return nullptr;
      auto sub = parse_unary(err);
      if (!sub) return nullptr;
      auto n = make_node(ExprNode::Kind::kUnary, err);
      if (!n) return nullptr;
      n->op = TokKind::kMinus;
      n->lhs = std::move(sub);
      return n;
    }

    if (cur_.kind == TokKind::kNot || cur_.kind == TokKind::kBitNot || cur_.kind == TokKind::kPlus) {
      TokKind const op = cur_.kind;
      if (!advance(err)) return nullptr;
      DepthGuard dg(depth_, err);
      if (!dg.ok) return nullptr;
      auto sub = parse_unary(err);
      if (!sub) return nullptr;
      auto n = make_node(ExprNode::Kind::kUnary, err);
      if (!n) return nullptr;
      n->op = op;
      n->lhs = std::move(sub);
      return n;
    }
    return parse_postfix(err);
  }

  std::shared_ptr<const ExprNode> parse_postfix(std::string& err) {
    auto expr = parse_primary(err);
    if (!expr) return nullptr;

    while (true) {
      if (cur_.kind == TokKind::kLBracket) {
        if (!advance(err)) return nullptr;

        bool from_end = false;
        std::shared_ptr<const ExprNode> lo;
        if (cur_.kind != TokKind::kDotDot) {
          if (cur_.kind == TokKind::kLt) {
            from_end = true;
            if (!advance(err)) return nullptr;
          }
          lo = parse_ternary(err);
          if (!lo) return nullptr;
        }

        if (cur_.kind == TokKind::kDotDot) {
          if (!advance(err)) return nullptr;
          bool to_end = false;
          std::shared_ptr<const ExprNode> hi;
          if (cur_.kind != TokKind::kRBracket) {
            if (cur_.kind == TokKind::kLt) {
              to_end = true;
              if (!advance(err)) return nullptr;
            }
            hi = parse_ternary(err);
            if (!hi) return nullptr;
          }
          if (!expect(TokKind::kRBracket, "expected ']' closing slice", err)) return nullptr;
          auto n = make_node(ExprNode::Kind::kSlice, err);
          if (!n) return nullptr;
          n->lhs = std::move(expr);
          n->rhs = std::move(lo);
          n->extra = std::move(hi);
          n->slice_from_end = from_end;
          n->slice_to_end = to_end;
          expr = std::move(n);
          continue;
        }

        if (!expect(TokKind::kRBracket, "expected ']' closing index", err)) return nullptr;
        auto n = make_node(from_end ? ExprNode::Kind::kRIndex : ExprNode::Kind::kIndex, err);
        if (!n) return nullptr;
        n->lhs = std::move(expr);
        n->rhs = std::move(lo);
        expr = std::move(n);
      } else if (cur_.kind == TokKind::kDot) {
        if (!advance(err)) return nullptr;
        if (cur_.kind != TokKind::kIdent) {
          err = "expected key identifier after '.'";
          return nullptr;
        }
        std::string key = std::move(cur_.text);
        if (!advance(err)) return nullptr;
        auto n = make_node(ExprNode::Kind::kMemberDot, err);
        if (!n) return nullptr;
        n->lhs = std::move(expr);
        n->text = std::move(key);
        expr = std::move(n);
      } else if (cur_.kind == TokKind::kArrow) {
        if (!advance(err)) return nullptr;
        if (cur_.kind != TokKind::kIdent) {
          err = "expected member name after '->'";
          return nullptr;
        }
        std::string member = std::move(cur_.text);
        if (!advance(err)) return nullptr;
        if (cur_.kind == TokKind::kLParen) {
          err = "cannot call LPC functions in debugger expressions (read-only evaluator)";
          return nullptr;
        }
        auto n = make_node(ExprNode::Kind::kMemberArrow, err);
        if (!n) return nullptr;
        n->lhs = std::move(expr);
        n->text = std::move(member);
        expr = std::move(n);
      } else {
        break;
      }
    }
    return expr;
  }

  std::shared_ptr<const ExprNode> parse_primary(std::string& err) {
    switch (cur_.kind) {
      case TokKind::kInt: {
        if (cur_.uval > static_cast<uint64_t>(std::numeric_limits<LPC_INT>::max())) {
          err = "integer literal overflow";
          return nullptr;
        }
        LPC_INT const val = static_cast<LPC_INT>(cur_.uval);
        if (!advance(err)) return nullptr;
        auto n = make_node(ExprNode::Kind::kInt, err);
        if (!n) return nullptr;
        n->ival = val;
        return n;
      }
      case TokKind::kFloat: {
        LPC_FLOAT const val = cur_.fval;
        if (!advance(err)) return nullptr;
        auto n = make_node(ExprNode::Kind::kFloat, err);
        if (!n) return nullptr;
        n->fval = val;
        return n;
      }
      case TokKind::kString: {
        std::string text = std::move(cur_.text);
        if (!advance(err)) return nullptr;
        auto n = make_node(ExprNode::Kind::kString, err);
        if (!n) return nullptr;
        n->text = std::move(text);
        return n;
      }
      case TokKind::kLParen: {
        if (!advance(err)) return nullptr;
        if (cur_.kind == TokKind::kLBrace) {
          if (!advance(err)) return nullptr;
          auto n = make_node(ExprNode::Kind::kArrayLit, err);
          if (!n) return nullptr;
          size_t const max_elems = max_allowed_array_size();
          while (cur_.kind != TokKind::kRBrace) {
            if (cur_.kind == TokKind::kEof) {
              err = "expected '})' closing array literal";
              return nullptr;
            }
            if (n->elems.size() >= max_elems) {
              err = "array literal exceeds maximum size";
              return nullptr;
            }
            auto el = parse_ternary(err);
            if (!el) return nullptr;
            n->elems.push_back(std::move(el));
            if (cur_.kind != TokKind::kComma) break;
            if (!advance(err)) return nullptr;
          }
          if (!expect(TokKind::kRBrace, "expected '}' closing array literal", err)) return nullptr;
          if (!expect(TokKind::kRParen, "expected ')' closing array literal", err)) return nullptr;
          return n;
        }
        if (cur_.kind == TokKind::kLBracket) {
          if (!advance(err)) return nullptr;
          auto n = make_node(ExprNode::Kind::kMapLit, err);
          if (!n) return nullptr;
          size_t const max_entries = max_allowed_mapping_size();
          while (cur_.kind != TokKind::kRBracket) {
            if (cur_.kind == TokKind::kEof) {
              err = "expected '])' closing mapping literal";
              return nullptr;
            }
            if (n->elems.size() >= max_entries) {
              err = "mapping literal exceeds maximum size";
              return nullptr;
            }
            auto key = parse_ternary(err);
            if (!key) return nullptr;
            if (!expect(TokKind::kColon, "expected ':' after mapping literal key", err)) return nullptr;
            auto val = parse_ternary(err);
            if (!val) return nullptr;
            n->elems.push_back(std::move(key));
            n->map_vals.push_back(std::move(val));
            if (cur_.kind != TokKind::kComma) break;
            if (!advance(err)) return nullptr;
          }
          if (!expect(TokKind::kRBracket, "expected ']' closing mapping literal", err)) {
            return nullptr;
          }
          if (!expect(TokKind::kRParen, "expected ')' closing mapping literal", err)) {
            return nullptr;
          }
          return n;
        }
        auto inner = parse_ternary(err);
        if (!inner) return nullptr;
        if (!expect(TokKind::kRParen, "expected ')'", err)) return nullptr;
        return inner;
      }
      case TokKind::kIdent: {
        std::string name = std::move(cur_.text);
        if (!advance(err)) return nullptr;
        if (cur_.kind == TokKind::kLParen) {
          if (!is_known_builtin(name)) {
            err = "unknown or disallowed function '" + name +
                  "' (only read-only inspection builtins are supported)";
            return nullptr;
          }
          if (!advance(err)) return nullptr;
          auto n = make_node(ExprNode::Kind::kCall, err);
          if (!n) return nullptr;
          n->text = std::move(name);
          if (cur_.kind != TokKind::kRParen) {
            while (true) {
              if (n->elems.size() >= kMaxCallArgs) {
                err = "too many arguments in function call";
                return nullptr;
              }
              auto arg = parse_ternary(err);
              if (!arg) return nullptr;
              n->elems.push_back(std::move(arg));
              if (cur_.kind != TokKind::kComma) break;
              if (!advance(err)) return nullptr;
            }
          }
          if (!expect(TokKind::kRParen, "expected ')' after function arguments", err)) return nullptr;
          return n;
        }
        auto n = make_node(ExprNode::Kind::kIdent, err);
        if (!n) return nullptr;
        n->text = std::move(name);
        return n;
      }
      default:
        err = "unexpected token in expression";
        return nullptr;
    }
  }

  Lexer lex_;
  Token cur_;
  Token peek_;
  bool has_peek_ = false;
  size_t peek_pos_ = 0;
  size_t nodes_ = 0;
  size_t depth_ = 0;
};

// ---------------------------------------------------------------------------
// Evaluation Engine
// ---------------------------------------------------------------------------

struct EvalCtx {
  const FrameRegs* frame = nullptr;
  size_t steps = 0;
  size_t depth = 0;
  size_t alloc_bytes = 0;

  bool tick(std::string& err) {
    if (++steps > kMaxEvalSteps) {
      err = "expression exceeded evaluation step limit";
      return false;
    }
    return true;
  }

  bool tick_n(size_t n, std::string& err) {
    if (n > kMaxEvalSteps || steps > kMaxEvalSteps - n) {
      steps = kMaxEvalSteps + 1;
      err = "expression exceeded evaluation step limit";
      return false;
    }
    steps += n;
    return true;
  }

  bool charge_alloc(size_t bytes, std::string& err) {
    if (bytes > kMaxEvalAllocBytes || alloc_bytes > kMaxEvalAllocBytes - bytes) {
      err = "expression exceeded memory allocation limit";
      return false;
    }
    alloc_bytes += bytes;
    return true;
  }

  struct DepthGuard {
    size_t& d;
    bool ok;
    DepthGuard(size_t& dr, std::string& err) : d(dr), ok(true) {
      if (++d > kMaxAstNodes + 16) {
        ok = false;
        err = "evaluation depth exceeded";
      }
    }
    ~DepthGuard() { d--; }
  };
};

bool eval_node(const ExprNode& node, EvalCtx& ctx, EvalValue& out, std::string& err);

bool make_eval_string(std::string_view sv, EvalCtx& ctx, EvalValue& out, std::string& err) {
  size_t const max_str = max_allowed_string_bytes();
  if (sv.size() > max_str) {
    err = "resulting string exceeds maximum length";
    return false;
  }
  if (!ctx.charge_alloc(sv.size() + 1, err)) return false;
  char* buf = new_string(sv.size(), "dbg eval");
  if (!sv.empty()) memcpy(buf, sv.data(), sv.size());
  buf[sv.size()] = '\0';
  out = EvalValue::take_malloced_string(buf);
  return true;
}

bool check_string_scan_budget(const svalue_t& sv, EvalCtx& ctx, std::string& err,
                              size_t bytes_per_step) {
  if (sv.type != T_STRING || !sv.u.string) return true;
  size_t const blen = static_cast<size_t>(SVALUE_STRLEN(&sv));
  size_t const cost = (blen + bytes_per_step - 1) / bytes_per_step;
  return ctx.tick_n(cost, err);
}

bool charge_scan_up_to(size_t blen, size_t& charged_steps, size_t bytes_per_step, EvalCtx& ctx,
                       std::string& err) {
  size_t const want = (blen + bytes_per_step - 1) / bytes_per_step;
  if (want > charged_steps) {
    if (!ctx.tick_n(want - charged_steps, err)) return false;
    charged_steps = want;
  }
  return true;
}

bool check_ascii_no_cr(const svalue_t& sv, std::string_view* out, EvalCtx& ctx, std::string& err,
                       bool& is_ascii_out, bool* charged_4k_out = nullptr) {
  is_ascii_out = false;
  if (charged_4k_out) *charged_4k_out = false;
  if (sv.type != T_STRING || !sv.u.string) return true;
  int32_t const blen = SVALUE_STRLEN(&sv);
  if (out) *out = std::string_view(sv.u.string, static_cast<size_t>(blen));
  bool const counted = (sv.subtype & STRING_COUNTED) != 0;
  // u8_string_is_ascii_cached() delegates to EGCIterator::all_ascii(), which already checks both
  // high-bit == 0 and cr == 0 and caches the result in MSTR_ASCII(). Only charge a scan budget
  // when the string is uncounted (constant) or uncached.
  if (!counted || MSTR_ASCII(sv.u.string) == MSTR_ASCII_UNKNOWN) {
    if (!check_string_scan_budget(sv, ctx, err, 4096)) return false;
    if (charged_4k_out) *charged_4k_out = true;
  }
  is_ascii_out = u8_string_is_ascii_cached(sv.u.string, blen, counted);
  return true;
}

bool is_pure_ascii_bytes(std::string_view sv) {
  for (unsigned char c : sv) {
    if ((c & 0x80u) != 0) return false;
  }
  return true;
}

bool crlf_splits_pair(std::string_view hay, size_t pos, size_t len) {
  if (pos > 0 && pos < hay.size() && hay[pos - 1] == '\r' && hay[pos] == '\n') return true;
  if (len > 0 && pos < hay.size() && len < hay.size() - pos && hay[pos + len - 1] == '\r' &&
      hay[pos + len] == '\n') {
    return true;
  }
  return false;
}

size_t count_crlf_before(std::string_view hay, size_t pos) {
  size_t joins = 0;
  for (size_t i = 0; i + 1 < pos && i + 1 < hay.size(); i++) {
    if (hay[i] == '\r' && hay[i + 1] == '\n') joins++;
  }
  return joins;
}

bool build_kmp_lps(std::string_view pat, bool reverse, bool charge_budget, int32_t* small_buf,
                   size_t small_cap, std::vector<int32_t>& heap_buf, const int32_t*& out_lps,
                   EvalCtx& ctx, std::string& err) {
  if (charge_budget && !ctx.tick_n((pat.size() + 4095) / 4096, err)) return false;
  if (pat.size() <= 1) {
    out_lps = nullptr;
    return true;
  }
  int32_t* dst = small_buf;
  if (pat.size() > small_cap) {
    if (!ctx.charge_alloc(pat.size() * sizeof(int32_t), err)) return false;
    heap_buf.assign(pat.size(), 0);
    dst = heap_buf.data();
  } else {
    dst[0] = 0;
  }
  auto pat_ch = [&](size_t idx) -> char {
    return reverse ? pat[pat.size() - 1 - idx] : pat[idx];
  };
  int32_t len = 0;
  for (size_t i = 1; i < pat.size();) {
    if (pat_ch(i) == pat_ch(static_cast<size_t>(len))) {
      dst[i++] = ++len;
    } else if (len > 0) {
      len = dst[len - 1];
    } else {
      dst[i++] = 0;
    }
  }
  out_lps = dst;
  return true;
}

template <typename Pred>
size_t kmp_find_if(std::string_view hay, size_t start, size_t end, std::string_view pat,
                   const int32_t* lps, Pred&& aligned) {
  if (pat.empty()) {
    for (size_t i = start; i <= end; i++) {
      if (aligned(i)) return i;
    }
    return std::string_view::npos;
  }
  if (end <= start || end - start < pat.size()) return std::string_view::npos;
  if (pat.size() == 1) {
    unsigned char const ch = static_cast<unsigned char>(pat[0]);
    for (size_t i = start; i < end;) {
      const void* hit = std::memchr(hay.data() + i, ch, end - i);
      if (!hit) return std::string_view::npos;
      size_t const pos = static_cast<size_t>(static_cast<const char*>(hit) - hay.data());
      if (aligned(pos)) return pos;
      i = pos + 1;
    }
    return std::string_view::npos;
  }
  if (!lps) {
    return std::string_view::npos;
  }
  size_t j = 0;
  for (size_t i = start; i < end;) {
    if (hay[i] == pat[j]) {
      i++;
      j++;
      if (j == pat.size()) {
        size_t const match = i - j;
        if (aligned(match)) return match;
        j = static_cast<size_t>(lps[j - 1]);
      }
    } else if (j > 0) {
      j = static_cast<size_t>(lps[j - 1]);
    } else {
      i++;
    }
  }
  return std::string_view::npos;
}

template <typename Pred>
size_t kmp_rfind_if(std::string_view hay, std::string_view pat, const int32_t* rev_lps,
                    Pred&& aligned) {
  if (pat.size() > hay.size()) return std::string_view::npos;
  if (pat.size() == 1) {
    char const ch = pat[0];
    for (size_t i = hay.size(); i > 0; i--) {
      if (hay[i - 1] == ch && aligned(i - 1)) return i - 1;
    }
    return std::string_view::npos;
  }
  if (pat.empty() || !rev_lps) {
    return std::string_view::npos;
  }
  size_t const m = pat.size();
  size_t j = 0;
  for (size_t i = hay.size(); i > 0;) {
    if (hay[i - 1] == pat[m - 1 - j]) {
      i--;
      j++;
      if (j == m) {
        if (aligned(i)) return i;
        j = static_cast<size_t>(rev_lps[j - 1]);
      }
    } else if (j > 0) {
      j = static_cast<size_t>(rev_lps[j - 1]);
    } else {
      i--;
    }
  }
  return std::string_view::npos;
}

// Monotonic forward EGC boundary tracker over a single BreakIterator (O(N) total cursor work).
class FwdEgcWindow {
 public:
  explicit FwdEgcWindow(icu::BreakIterator* brk) : brk_(brk) {
    if (brk_) {
      cur_ = brk_->first();
      if (cur_ != icu::BreakIterator::DONE) window_.push_back(cur_);
    }
  }
  // True when [begin, end) starts and ends on EGC boundaries. `begin` must not decrease between
  // calls: boundaries before it are dropped.
  bool has_span(int32_t begin, int32_t end) {
    while (!window_.empty() && window_.front() < begin) {
      window_.pop_front();
    }
    return is_boundary(begin) && is_boundary(end);
  }

 private:
  bool is_boundary(int32_t pos) {
    if (!brk_) return false;
    while (cur_ != icu::BreakIterator::DONE && cur_ < pos) {
      cur_ = brk_->next();
      if (cur_ != icu::BreakIterator::DONE) window_.push_back(cur_);
    }
    return std::binary_search(window_.begin(), window_.end(), pos);
  }

  icu::BreakIterator* brk_ = nullptr;
  int32_t cur_ = icu::BreakIterator::DONE;
  std::deque<int32_t> window_;
};

// Monotonic reverse EGC boundary tracker over a single BreakIterator (O(N) total cursor work).
class RevEgcWindow {
 public:
  explicit RevEgcWindow(icu::BreakIterator* brk) : brk_(brk) {
    if (brk_) {
      cur_ = brk_->last();
      if (cur_ != icu::BreakIterator::DONE) window_.push_front(cur_);
    }
  }
  // True when [begin, end) starts and ends on EGC boundaries. `end` must not increase between
  // calls: boundaries after it are dropped.
  bool has_span(int32_t begin, int32_t end) {
    while (!window_.empty() && window_.back() > end) {
      window_.pop_back();
    }
    return is_boundary(end) && is_boundary(begin);
  }

 private:
  bool is_boundary(int32_t pos) {
    if (!brk_) return false;
    while (cur_ != icu::BreakIterator::DONE && cur_ > pos) {
      cur_ = brk_->previous();
      if (cur_ != icu::BreakIterator::DONE) window_.push_front(cur_);
    }
    return std::binary_search(window_.begin(), window_.end(), pos);
  }

  icu::BreakIterator* brk_ = nullptr;
  int32_t cur_ = icu::BreakIterator::DONE;
  std::deque<int32_t> window_;
};

bool string_egc_count(const svalue_t& sv, EvalCtx& ctx, LPC_INT& out, std::string& err) {
  if (!sv.u.string) {
    out = 0;
    return true;
  }
  std::string_view ascii;
  bool is_ascii = false;
  bool charged_4k = false;
  if (!check_ascii_no_cr(sv, &ascii, ctx, err, is_ascii, &charged_4k)) return false;
  if (is_ascii) {
    out = static_cast<LPC_INT>(ascii.size());
    return true;
  }
  size_t charged_steps = charged_4k ? ((ascii.size() + 4095) / 4096) : 0;
  if (!charge_scan_up_to(ascii.size(), charged_steps, 512, ctx, err)) return false;
  EGCSmartIterator iter(sv.u.string, static_cast<int32_t>(ascii.size()));
  if (!iter.ok()) {
    err = "invalid UTF-8 string";
    return false;
  }
  out = iter.count();
  return true;
}

bool eval_string_concat(const svalue_t& a, const svalue_t& b, EvalCtx& ctx, EvalValue& out,
                        std::string& err) {
  auto format_part = [&](const svalue_t& sv, std::string& tmp_buf, std::string_view& view) -> bool {
    if (sv.type == T_STRING) {
      view = svalue_str_view(sv);
      return true;
    }
    if (sv.type == T_NUMBER) {
      char buf[64];
      int const n = snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(sv.u.number));
      size_t const len = (n > 0) ? std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1) : 0;
      tmp_buf.assign(buf, len);
      view = tmp_buf;
      return true;
    }
    if (sv.type == T_REAL) {
      char buf[64];
      int const n = snprintf(buf, sizeof(buf), "%.10g", sv.u.real);
      size_t const len = (n > 0) ? std::min<size_t>(static_cast<size_t>(n), sizeof(buf) - 1) : 0;
      tmp_buf.assign(buf, len);
      view = tmp_buf;
      return true;
    }
    if (sv.type == T_OBJECT) {
      if (!sv.u.ob || (sv.u.ob->flags & O_DESTRUCTED)) {
        tmp_buf = "0";
        view = tmp_buf;
        return true;
      }
      tmp_buf = "/";
      if (sv.u.ob->obname) tmp_buf += sv.u.ob->obname;
      view = tmp_buf;
      return true;
    }
    err = "cannot convert value of type '" + std::string(type_name_svalue(&sv)) + "' to string";
    return false;
  };

  std::string buf_a;
  std::string buf_b;
  std::string_view va;
  std::string_view vb;
  if (!format_part(a, buf_a, va) || !format_part(b, buf_b, vb)) {
    return false;
  }
  size_t const max_len = max_allowed_string_bytes();
  if (va.size() > max_len || vb.size() > max_len - va.size()) {
    err = "resulting string exceeds maximum length";
    return false;
  }
  size_t const total = va.size() + vb.size();
  if (!ctx.charge_alloc(total + 1, err)) return false;
  char* buf = new_string(total, "dbg eval concat");
  if (!va.empty()) memcpy(buf, va.data(), va.size());
  if (!vb.empty()) memcpy(buf + va.size(), vb.data(), vb.size());
  buf[total] = '\0';
  out = EvalValue::take_malloced_string(buf);
  return true;
}

bool compare_values_eq(const svalue_t& a, const svalue_t& b, EvalCtx& ctx, bool& eq_out,
                       std::string& err) {
  bool const dead_a = (a.type == T_OBJECT && (!a.u.ob || (a.u.ob->flags & O_DESTRUCTED)));
  bool const dead_b = (b.type == T_OBJECT && (!b.u.ob || (b.u.ob->flags & O_DESTRUCTED)));
  uint32_t const ta = dead_a ? T_NUMBER : a.type;
  uint32_t const tb = dead_b ? T_NUMBER : b.type;

  switch (ta | tb) {
    case T_NUMBER: {
      LPC_INT const na = dead_a ? 0 : a.u.number;
      LPC_INT const nb = dead_b ? 0 : b.u.number;
      eq_out = (na == nb);
      return true;
    }
    case T_REAL:
      eq_out = (a.u.real == b.u.real);
      return true;
    case T_NUMBER | T_REAL: {
      if (ta == T_NUMBER) {
        LPC_INT const na = dead_a ? 0 : a.u.number;
        eq_out = (static_cast<LPC_FLOAT>(na) == b.u.real);
      } else {
        LPC_INT const nb = dead_b ? 0 : b.u.number;
        eq_out = (a.u.real == static_cast<LPC_FLOAT>(nb));
      }
      return true;
    }
    case T_STRING: {
      if (a.u.string == b.u.string) {
        eq_out = true;
        return true;
      }
      std::string_view const sa = svalue_str_view(a);
      std::string_view const sb = svalue_str_view(b);
      if (sa.size() != sb.size()) {
        eq_out = false;
        return true;
      }
      if (!ctx.tick_n((sa.size() + 4095) / 4096, err)) return false;
      eq_out = (sa == sb);
      return true;
    }
    case T_ARRAY:
    case T_CLASS:
      eq_out = (a.u.arr == b.u.arr);
      return true;
    case T_MAPPING:
      eq_out = (a.u.map == b.u.map);
      return true;
    case T_OBJECT:
      eq_out = (a.u.ob == b.u.ob);
      return true;
    case T_FUNCTION:
      eq_out = (a.u.fp == b.u.fp);
      return true;
    case T_BUFFER:
      eq_out = (a.u.buf == b.u.buf);
      return true;
    case T_PROMISE:
      eq_out = (a.u.prom == b.u.prom);
      return true;
    default:
      eq_out = false;
      return true;
  }
}

svalue_t normalize_elem_svalue(const svalue_t& sv) {
  if (sv.type == T_OBJECT && (!sv.u.ob || (sv.u.ob->flags & O_DESTRUCTED))) {
    return const0u;
  }
  return sv;
}

bool strict_eval_sameval(const svalue_t& raw_a, const svalue_t& raw_b) {
  svalue_t const a = normalize_elem_svalue(raw_a);
  svalue_t const b = normalize_elem_svalue(raw_b);
  if (a.type != b.type) return false;
  switch (a.type) {
    case T_NUMBER:
      return a.u.number == b.u.number;
    case T_REAL:
      return a.u.real == b.u.real;
    case T_STRING:
      return svalue_str_view(a) == svalue_str_view(b);
    case T_ARRAY:
    case T_CLASS:
      return a.u.arr == b.u.arr;
    case T_MAPPING:
      return a.u.map == b.u.map;
    case T_OBJECT:
      return a.u.ob == b.u.ob;
    case T_FUNCTION:
      return a.u.fp == b.u.fp;
    case T_BUFFER:
      return a.u.buf == b.u.buf;
    case T_PROMISE:
      return a.u.prom == b.u.prom;
    default:
      return false;
  }
}

struct EvalSvalueHash {
  size_t operator()(const svalue_t& raw) const {
    svalue_t const sv = normalize_elem_svalue(raw);
    switch (sv.type) {
      case T_NUMBER:
        return std::hash<LPC_INT>{}(sv.u.number) ^ 0x9e3779b9u;
      case T_REAL: {
        double const d = (sv.u.real == 0.0) ? 0.0 : sv.u.real;
        return std::hash<double>{}(d) ^ 0x517cc1b7u;
      }
      case T_STRING:
        return std::hash<std::string_view>{}(svalue_str_view(sv)) ^ 0x243f6a88u;
      default:
        return std::hash<const void*>{}(sv.u.arr) ^ static_cast<size_t>(sv.type);
    }
  }
};

struct EvalSvalueEq {
  bool operator()(const svalue_t& a, const svalue_t& b) const {
    return strict_eval_sameval(a, b);
  }
};

using EvalSvalueSet = std::unordered_set<svalue_t, EvalSvalueHash, EvalSvalueEq>;

bool compare_values_rel(const svalue_t& a, const svalue_t& b, TokKind op, EvalCtx& ctx, bool& result,
                        std::string& err) {
  auto cmp = [&](auto x, auto y) {
    switch (op) {
      case TokKind::kLt:
        return x < y;
      case TokKind::kLe:
        return x <= y;
      case TokKind::kGt:
        return x > y;
      case TokKind::kGe:
        return x >= y;
      default:
        return false;
    }
  };
  if (a.type == T_NUMBER && b.type == T_NUMBER) {
    result = cmp(a.u.number, b.u.number);
    return true;
  }
  if (a.type == T_REAL && b.type == T_REAL) {
    result = cmp(a.u.real, b.u.real);
    return true;
  }
  if ((a.type == T_NUMBER && b.type == T_REAL) || (a.type == T_REAL && b.type == T_NUMBER)) {
    LPC_FLOAT const fa = a.type == T_REAL ? a.u.real : static_cast<LPC_FLOAT>(a.u.number);
    LPC_FLOAT const fb = b.type == T_REAL ? b.u.real : static_cast<LPC_FLOAT>(b.u.number);
    result = cmp(fa, fb);
    return true;
  }
  if (a.type == T_STRING && b.type == T_STRING) {
    if (a.u.string == b.u.string) {
      result = (op == TokKind::kLe || op == TokKind::kGe);
      return true;
    }
    std::string_view const sa = svalue_str_view(a);
    std::string_view const sb = svalue_str_view(b);
    size_t const cmp_len = std::min(sa.size(), sb.size());
    if (!ctx.tick_n((cmp_len + 4095) / 4096, err)) return false;
    result = cmp(sa, sb);
    return true;
  }
  err = "incompatible types for relational comparison";
  return false;
}

bool make_array_from_svalues(std::vector<EvalValue>& items, EvalCtx& ctx, EvalValue& out,
                             std::string& err) {
  size_t const max_arr = max_allowed_array_size();
  if (items.size() > max_arr) {
    err = "resulting array exceeds maximum size";
    return false;
  }
  if (items.empty()) {
    out = EvalValue::take_array(allocate_empty_array(0));
    return true;
  }
  size_t const alloc_sz = sizeof(array_t) + (items.size() - 1) * sizeof(svalue_t);
  if (!ctx.charge_alloc(alloc_sz, err)) return false;
  array_t* arr = allocate_empty_array(static_cast<LPC_INT>(items.size()));
  for (size_t i = 0; i < items.size(); i++) {
    arr->item[i] = items[i].release();
  }
  out = EvalValue::take_array(arr);
  return true;
}

bool eval_array_binary(TokKind op, array_t* a, array_t* b, EvalCtx& ctx, EvalValue& out,
                       std::string& err) {
  if (!a || !b) {
    err = "null array";
    return false;
  }
  size_t const max_arr = max_allowed_array_size();
  std::vector<EvalValue> items;
  if (op == TokKind::kPlus) {
    size_t const total = static_cast<size_t>(a->size) + static_cast<size_t>(b->size);
    if (total > max_arr) {
      err = "resulting array exceeds maximum size";
      return false;
    }
    items.reserve(total);
    for (int i = 0; i < a->size; i++) {
      if (!ctx.tick(err)) return false;
      items.push_back(EvalValue::copy_from(&a->item[i]));
    }
    for (int i = 0; i < b->size; i++) {
      if (!ctx.tick(err)) return false;
      items.push_back(EvalValue::copy_from(&b->item[i]));
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (op == TokKind::kMinus || op == TokKind::kBitAnd) {
    EvalSvalueSet bset;
    bset.reserve(std::min<size_t>(static_cast<size_t>(b->size), kMaxEvalSteps));
    for (int i = 0; i < b->size; i++) {
      if (!ctx.tick(err)) return false;
      svalue_t const norm = normalize_elem_svalue(b->item[i]);
      if (norm.type == T_STRING && !check_string_scan_budget(norm, ctx, err, 4096)) return false;
      bset.insert(norm);
    }
    if (op == TokKind::kMinus) {
      for (int i = 0; i < a->size; i++) {
        if (!ctx.tick(err)) return false;
        svalue_t const norm = normalize_elem_svalue(a->item[i]);
        if (norm.type == T_STRING && !check_string_scan_budget(norm, ctx, err, 4096)) return false;
        if (bset.find(norm) == bset.end()) {
          if (items.size() >= max_arr) {
            err = "resulting array exceeds maximum size";
            return false;
          }
          items.push_back(EvalValue::copy_from(&norm));
        }
      }
      return make_array_from_svalues(items, ctx, out, err);
    }
    // kBitAnd: intersection in a's order, deduplicated (matches intersect_array semantics).
    EvalSvalueSet emitted;
    emitted.reserve(std::min<size_t>(static_cast<size_t>(a->size), max_arr));
    for (int i = 0; i < a->size; i++) {
      if (!ctx.tick(err)) return false;
      svalue_t const norm = normalize_elem_svalue(a->item[i]);
      if (norm.type == T_STRING && !check_string_scan_budget(norm, ctx, err, 4096)) return false;
      if (bset.find(norm) != bset.end() && emitted.insert(norm).second) {
        if (items.size() >= max_arr) {
          err = "resulting array exceeds maximum size";
          return false;
        }
        items.push_back(EvalValue::copy_from(&norm));
      }
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (op == TokKind::kBitOr) {
    // Matches union_array (array.cc): keeps elements of `a` (preserving existing
    // duplicates in `a`), then appends elements of `b` not in `a`.
    EvalSvalueSet aset;
    aset.reserve(std::min<size_t>(static_cast<size_t>(a->size), max_arr));
    for (int i = 0; i < a->size; i++) {
      if (!ctx.tick(err)) return false;
      if (items.size() >= max_arr) {
        err = "resulting array exceeds maximum size";
        return false;
      }
      svalue_t const norm = normalize_elem_svalue(a->item[i]);
      if (norm.type == T_STRING && !check_string_scan_budget(norm, ctx, err, 4096)) return false;
      aset.insert(norm);
      items.push_back(EvalValue::copy_from(&norm));
    }
    for (int i = 0; i < b->size; i++) {
      if (!ctx.tick(err)) return false;
      svalue_t const norm = normalize_elem_svalue(b->item[i]);
      if (norm.type == T_STRING && !check_string_scan_budget(norm, ctx, err, 4096)) return false;
      if (aset.find(norm) == aset.end()) {
        if (items.size() >= max_arr) {
          err = "resulting array exceeds maximum size";
          return false;
        }
        items.push_back(EvalValue::copy_from(&norm));
      }
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  err = "invalid operator for array operands";
  return false;
}

bool insert_into_mapping_safe(mapping_t* m, const svalue_t* key, const svalue_t* val, size_t max_map,
                              EvalCtx& ctx, std::string& err) {
  EvalValue key_copy;
  if (key->type == T_STRING && key->u.string && key->subtype != STRING_SHARED) {
    // Share non-shared keys once upfront so find_for_insert never re-shares or double-hashes.
    size_t const key_len = svalue_str_view(*key).size();
    if (!ctx.tick_n((key_len + 4095) / 4096, err)) return false;
    const char* existing = findstring(key->u.string);
    if (!existing) {
      if (key_len > max_allowed_string_bytes()) {
        err = "mapping key string exceeds maximum length";
        return false;
      }
      if (!ctx.charge_alloc(key_len + 1, err)) return false;
    }
    svalue_t sv{};
    sv.type = T_STRING;
    sv.subtype = STRING_SHARED;
    sv.u.string = existing ? ref_string(existing) : make_shared_string(key->u.string);
    key_copy.mut_sv() = sv;
  } else {
    key_copy = EvalValue::copy_from(key);
  }
  if (MAP_COUNT(m) >= max_map && find_in_mapping(m, key_copy.sv()) == &const0u) {
    err = "resulting mapping exceeds maximum size";
    return false;
  }
  if (MAP_COUNT(m) < max_map && !ctx.charge_alloc(sizeof(mapping_node_t), err)) {
    return false;
  }
  EvalValue val_copy = EvalValue::copy_from(val);
  svalue_t* slot = find_for_insert(m, &key_copy.mut_sv(), 1);
  *slot = val_copy.release();
  return true;
}

bool eval_index(const svalue_t& base, LPC_INT raw_idx, bool from_end, EvalCtx& ctx, EvalValue& out,
                std::string& err) {
  if ((base.type == T_ARRAY || base.type == T_CLASS) && base.u.arr) {
    LPC_INT const sz = base.u.arr->size;
    if (from_end && (raw_idx < 1 || raw_idx > sz)) {
      err = (base.type == T_CLASS) ? "class member index out of bounds" : "array index out of bounds";
      return false;
    }
    LPC_INT const idx = from_end ? (sz - raw_idx) : raw_idx;
    if (idx < 0 || idx >= sz) {
      err = (base.type == T_CLASS) ? "class member index out of bounds" : "array index out of bounds";
      return false;
    }
    out = EvalValue::copy_from(&base.u.arr->item[idx]);
    return true;
  }
  if (base.type == T_BUFFER && base.u.buf) {
    LPC_INT const sz = static_cast<LPC_INT>(base.u.buf->size);
    if (from_end && (raw_idx < 1 || raw_idx > sz)) {
      err = "buffer index out of bounds";
      return false;
    }
    LPC_INT const idx = from_end ? (sz - raw_idx) : raw_idx;
    if (idx < 0 || idx >= sz) {
      err = "buffer index out of bounds";
      return false;
    }
    out = EvalValue::number(base.u.buf->item[idx]);
    return true;
  }
  if (base.type == T_STRING && base.u.string) {
    if (from_end && raw_idx == 0) {
      out = EvalValue::number(0);
      return true;
    }
    if (raw_idx < 0) {
      err = "string index out of bounds";
      return false;
    }
    std::string_view ascii;
    bool is_ascii = false;
    if (!check_ascii_no_cr(base, &ascii, ctx, err, is_ascii)) return false;
    if (is_ascii) {
      size_t const sz = ascii.size();
      if (from_end) {
        if (static_cast<uint64_t>(raw_idx) > sz) {
          err = "string index out of bounds";
          return false;
        }
        out = EvalValue::number(static_cast<unsigned char>(ascii[sz - static_cast<size_t>(raw_idx)]));
        return true;
      }
      if (static_cast<uint64_t>(raw_idx) > sz) {
        err = "string index out of bounds";
        return false;
      }
      if (static_cast<uint64_t>(raw_idx) == sz) {
        out = EvalValue::number(0);
        return true;
      }
      out = EvalValue::number(static_cast<unsigned char>(ascii[static_cast<size_t>(raw_idx)]));
      return true;
    }
    if (!check_string_scan_budget(base, ctx, err, 512)) return false;
    int64_t const eff_idx = from_end ? -raw_idx : raw_idx;
    UChar32 const cp =
        u8_egc_index_as_single_codepoint(base.u.string, SVALUE_STRLEN(&base), eff_idx);
    if (cp == -2) {
      err = "string index out of bounds";
      return false;
    }
    if (cp < 0) {
      err = "string index requires single-codepoint grapheme cluster (or valid UTF-8)";
      return false;
    }
    out = EvalValue::number(cp);
    return true;
  }
  err = "cannot index value of type '" + std::string(type_name_svalue(&base)) + "'";
  return false;
}

bool eval_slice(const ExprNode& node, const svalue_t& base, const EvalValue& lo_val,
                const EvalValue& hi_val, EvalCtx& ctx, EvalValue& out, std::string& err) {
  LPC_INT lo_raw = 0;
  if (node.rhs) {
    if (lo_val.sv().type != T_NUMBER) {
      err = "slice start bound must be an integer";
      return false;
    }
    lo_raw = lo_val.sv().u.number;
  }
  bool const has_hi = (node.extra != nullptr);
  LPC_INT hi_raw = 0;
  if (has_hi) {
    if (hi_val.sv().type != T_NUMBER) {
      err = "slice end bound must be an integer";
      return false;
    }
    hi_raw = hi_val.sv().u.number;
  }

  if (base.type == T_ARRAY && base.u.arr) {
    LPC_INT const sz = base.u.arr->size;
    LPC_INT from = node.rhs ? clamp_range_i64(lo_raw, sz) : 0;
    if (node.slice_from_end) from = sz - from;
    if (from < 0) from = 0;

    LPC_INT to = 0;
    if (!has_hi) {
      to = sz - 1;
    } else {
      to = clamp_range_i64(hi_raw, sz);
      if (node.slice_to_end) to = sz - to;
    }
    if (to >= sz) to = sz - 1;
    if (to < from || from >= sz) {
      out = EvalValue::take_array(allocate_empty_array(0));
      return true;
    }
    // 0 <= from <= to < sz here, so the slice has at least one element; array_t already holds it.
    size_t const extra_items = static_cast<size_t>(to - from);
    size_t const slice_len = extra_items + 1;
    if (slice_len > max_allowed_array_size()) {
      err = "resulting array slice exceeds maximum size";
      return false;
    }
    size_t const alloc_sz = sizeof(array_t) + extra_items * sizeof(svalue_t);
    if (!ctx.charge_alloc(alloc_sz, err)) return false;
    array_t* arr = allocate_empty_array(static_cast<LPC_INT>(slice_len));
    for (size_t i = 0; i < slice_len; i++) {
      arr->item[i] = EvalValue::copy_from(&base.u.arr->item[from + static_cast<LPC_INT>(i)]).release();
    }
    out = EvalValue::take_array(arr);
    return true;
  }

  if (base.type == T_BUFFER && base.u.buf) {
    LPC_INT const sz = static_cast<LPC_INT>(base.u.buf->size);
    LPC_INT from = node.rhs ? clamp_buf_range_i64(lo_raw, sz) : 0;
    if (node.slice_from_end) from = sz - from;
    if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && from < 0) from += sz;
    if (from < 0) from = 0;

    LPC_INT to = 0;
    if (!has_hi) {
      to = sz - 1;
    } else {
      to = clamp_buf_range_i64(hi_raw, sz);
      if (node.slice_to_end) to = sz - to;
      if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && to < 0) to += sz;
    }
    if (to >= sz) to = sz - 1;
    if (to < from || from >= sz) {
      out = EvalValue::take_buffer(allocate_buffer(0));
      return true;
    }
    size_t const slice_len = static_cast<size_t>(to - from + 1);
    if (slice_len > max_allowed_buffer_bytes()) {
      err = "resulting buffer slice exceeds maximum size";
      return false;
    }
    if (!ctx.charge_alloc(sizeof(buffer_t) + slice_len, err)) return false;
    buffer_t* nbuf = allocate_buffer(static_cast<LPC_INT>(slice_len));
    memcpy(nbuf->item, base.u.buf->item + from, slice_len);
    out = EvalValue::take_buffer(nbuf);
    return true;
  }

  if (base.type == T_STRING && base.u.string) {
    int32_t const blen = SVALUE_STRLEN(&base);
    LPC_INT const len64 = static_cast<LPC_INT>(blen);
    std::string_view ascii;
    bool is_ascii = false;
    if (!check_ascii_no_cr(base, &ascii, ctx, err, is_ascii)) return false;
    if (is_ascii) {
      LPC_INT from = 0;
      if (node.rhs) {
        from = clamp_range_i64(lo_raw, len64);
        bool from_end = node.slice_from_end;
        if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && from < 0 && !from_end) {
          from_end = true;
          from = -from;
        }
        if (from_end) {
          from = (from <= 0) ? len64 : std::max<LPC_INT>(0, len64 - from);
        } else if (from < 0) {
          from = 0;
        }
      }
      LPC_INT to = len64;
      if (has_hi) {
        to = clamp_range_i64(hi_raw, len64);
        bool to_end = node.slice_to_end;
        if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && to < 0 && !to_end) {
          to_end = true;
          to = -to;
        }
        if (to_end) {
          to = (to <= 0) ? len64 : (len64 - to + 1);
        } else {
          to = (to < 0) ? -1 : std::min<LPC_INT>(len64, to + 1);
        }
      }
      if (from < 0 || to < 0 || to < from) {
        return make_eval_string({}, ctx, out, err);
      }
      size_t const slice_len = static_cast<size_t>(to - from);
      return make_eval_string(ascii.substr(static_cast<size_t>(from), slice_len), ctx, out, err);
    }

    if (!check_string_scan_budget(base, ctx, err, 512)) return false;
    EGCSmartIterator iter(base.u.string, blen);
    if (!iter.ok()) {
      err = "invalid UTF-8 string";
      return false;
    }
    int32_t from = 0;
    bool from_end = node.slice_from_end;
    if (node.rhs) {
      LPC_INT clamped = clamp_range_i64(lo_raw, len64);
      if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && clamped < 0 && !from_end) {
        from_end = true;
        clamped = -clamped;
      }
      int32_t const bounded = static_cast<int32_t>(
          std::min<LPC_INT>(static_cast<LPC_INT>(INT32_MAX), std::max<LPC_INT>(INT32_MIN + 1, clamped)));
      if (from_end) {
        if (bounded <= 0) {
          from = blen;
        } else {
          int32_t const off = iter.index_to_offset(-bounded);
          from = (off < 0) ? 0 : off;
        }
      } else {
        from = (bounded < 0) ? 0 : iter.index_to_offset(bounded);
      }
    }

    int32_t to = blen;
    if (has_hi) {
      bool to_end = node.slice_to_end;
      LPC_INT clamped = clamp_range_i64(hi_raw, len64);
      if (CONFIG_INT(__RC_OLD_RANGE_BEHAVIOR__) && clamped < 0 && !to_end) {
        to_end = true;
        clamped = -clamped;
      }
      int32_t const bounded = static_cast<int32_t>(
          std::min<LPC_INT>(static_cast<LPC_INT>(INT32_MAX), std::max<LPC_INT>(INT32_MIN + 1, clamped)));
      if (to_end) {
        if (bounded <= 0) {
          to = blen;
        } else {
          to = iter.post_index_to_offset(-bounded);
        }
      } else if (bounded < 0) {
        to = -1;
      } else {
        int32_t const pos = iter.post_index_to_offset(bounded);
        if (pos > 0) {
          to = pos;
        } else if (pos == -1 && static_cast<size_t>(bounded) >= iter.count()) {
          to = blen;
        } else {
          to = -1;
        }
      }
    }

    if (from < 0 || to < 0 || to < from) {
      return make_eval_string({}, ctx, out, err);
    }
    size_t const slice_len = static_cast<size_t>(to - from);
    return make_eval_string(std::string_view(iter.data() + from, slice_len), ctx, out, err);
  }

  err = "cannot slice value of type '" + std::string(type_name_svalue(&base)) + "'";
  return false;
}

std::string ensure_leading_slash(const char* name) {
  if (!name || !*name) return "/";
  if (name[0] == '/') return std::string(name);
  std::string out;
  out.reserve(strlen(name) + 1);
  out.push_back('/');
  out += name;
  return out;
}

std::string strip_source_ext_and_add_slash(const char* name) {
  if (!name || !*name) return {};
  std::string_view sv(name);
  if (sv.size() > 4 && sv.compare(sv.size() - 4, 4, ".lpc") == 0) {
    sv.remove_suffix(4);
  } else if (sv.size() > 2 && sv.compare(sv.size() - 2, 2, ".c") == 0) {
    sv.remove_suffix(2);
  }
  std::string out;
  out.reserve(sv.size() + 1);
  if (sv.empty() || sv.front() != '/') out.push_back('/');
  out.append(sv.data(), sv.size());
  return out;
}

bool builtin_previous_object(const std::vector<EvalValue>& args, EvalCtx& ctx, EvalValue& out,
                             std::string& err) {
  if (args.size() > 1) {
    err = "previous_object() takes at most 1 argument";
    return false;
  }
  LPC_INT which = 0;
  if (!args.empty()) {
    if (args[0].sv().type != T_NUMBER) {
      err = "previous_object() argument must be an int";
      return false;
    }
    which = args[0].sv().u.number;
  }

  if (ctx.frame && ctx.frame->is_coro) {
    if (which == -1) {
      std::vector<EvalValue> callers;
      if (ctx.frame->prev_ob && !(ctx.frame->prev_ob->flags & O_DESTRUCTED)) {
        callers.push_back(EvalValue::from_object(ctx.frame->prev_ob));
      }
      return make_array_from_svalues(callers, ctx, out, err);
    }
    if (which <= 0) {
      out = EvalValue::from_object(ctx.frame->prev_ob);
      return true;
    }
    out = EvalValue::number(0);
    return true;
  }

  bool const have_live_stack = (csp >= &control_stack[0] && current_prog != nullptr);
  control_stack_t* start = nullptr;
  object_t* immediate_prev = nullptr;
  if (ctx.frame) {
    if (ctx.frame->entry && ctx.frame->entry >= &control_stack[0] && ctx.frame->entry <= csp) {
      start = ctx.frame->entry;
      immediate_prev = (start == csp) ? previous_ob : start[1].prev_ob;
    }
  } else if (have_live_stack) {
    start = csp;
    immediate_prev = previous_ob;
  }

  if (!start) {
    if (which == -1) {
      out = EvalValue::take_array(allocate_empty_array(0));
    } else {
      out = EvalValue::number(0);
    }
    return true;
  }

  if (which == 0 || which < -1) {
    out = EvalValue::from_object(immediate_prev);
    return true;
  }

  if (which > 0) {
    LPC_INT const max_cd = CONFIG_INT(__MAX_CALL_DEPTH__);
    if (which >= max_cd) {
      out = EvalValue::number(0);
      return true;
    }
    LPC_INT rem = which;
    object_t* found = nullptr;
    control_stack_t* p = start;
    do {
      if (!ctx.tick(err)) return false;
      if ((p->framekind & FRAME_OB_CHANGE) && !(--rem)) {
        found = p->prev_ob;
        break;
      }
    } while (--p >= control_stack);
    out = EvalValue::from_object(found);
    return true;
  }

  size_t const max_arr = max_allowed_array_size();
  std::vector<EvalValue> callers;
  if (immediate_prev && !(immediate_prev->flags & O_DESTRUCTED)) {
    callers.push_back(EvalValue::from_object(immediate_prev));
  }
  control_stack_t* p = start;
  do {
    if (!ctx.tick(err)) return false;
    if ((p->framekind & FRAME_OB_CHANGE) && p->prev_ob && !(p->prev_ob->flags & O_DESTRUCTED)) {
      if (callers.size() >= max_arr) break;
      callers.push_back(EvalValue::from_object(p->prev_ob));
    }
  } while (--p >= control_stack);
  return make_array_from_svalues(callers, ctx, out, err);
}

bool req_builtin_argc(std::string_view fn, const std::vector<EvalValue>& args, size_t min_n,
                      size_t max_n, std::string& err) {
  if (args.size() < min_n || args.size() > max_n) {
    err = "wrong number of arguments to " + std::string(fn) + "()";
    return false;
  }
  return true;
}

object_t* get_default_builtin_ob(std::string_view fn, const std::vector<EvalValue>& args,
                                 const EvalCtx& ctx, size_t arg_idx, std::string& err) {
  if (args.size() > arg_idx) {
    const svalue_t& sv = args[arg_idx].sv();
    if (sv.type != T_OBJECT || !sv.u.ob || (sv.u.ob->flags & O_DESTRUCTED)) {
      err = std::string(fn) + "() requires a live object argument";
      return nullptr;
    }
    return sv.u.ob;
  }
  object_t* ob = ctx.frame ? ctx.frame->ob : nullptr;
  if (!ob || (ob->flags & O_DESTRUCTED)) {
    err = std::string(fn) + "(): no active frame object";
    return nullptr;
  }
  return ob;
}

#ifndef NO_ENVIRONMENT
bool deep_inventory_dfs(object_t* parent, size_t max_arr, size_t depth,
                        std::unordered_set<object_t*>& seen, std::vector<EvalValue>& items,
                        EvalCtx& ctx, std::string& err) {
  if (!parent || depth > 256 || items.size() >= max_arr) return true;
  for (object_t* cur = parent->contains; cur && items.size() < max_arr; cur = cur->next_inv) {
    if (!ctx.tick(err)) return false;
    if ((cur->flags & O_DESTRUCTED) || !seen.insert(cur).second) continue;
    items.push_back(EvalValue::from_object(cur));
    if (items.size() >= max_arr) break;
    if (cur->contains) {
      if (!deep_inventory_dfs(cur, max_arr, depth + 1, seen, items, ctx, err)) return false;
    }
  }
  return true;
}
#endif

bool eval_type_predicates(std::string_view fn, const std::vector<EvalValue>& args, EvalCtx& ctx,
                          EvalValue& out, std::string& err, bool& handled) {
  handled = true;
  if (fn == "typeof") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    return make_eval_string(type_name_svalue(&args[0].sv()), ctx, out, err);
  }
  if (fn == "intp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_NUMBER ? 1 : 0);
    return true;
  }
  if (fn == "floatp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_REAL ? 1 : 0);
    return true;
  }
  if (fn == "stringp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_STRING ? 1 : 0);
    return true;
  }
  if (fn == "arrayp" || fn == "pointerp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_ARRAY ? 1 : 0);
    return true;
  }
  if (fn == "mapp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_MAPPING ? 1 : 0);
    return true;
  }
  if (fn == "objectp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    out = EvalValue::number(
        (sv.type == T_OBJECT && sv.u.ob && !(sv.u.ob->flags & O_DESTRUCTED)) ? 1 : 0);
    return true;
  }
  if (fn == "bufferp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_BUFFER ? 1 : 0);
    return true;
  }
  if (fn == "functionp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    int flags = 0;
    if (sv.type == T_FUNCTION && sv.u.fp) {
      funptr_t* fp = sv.u.fp;
      flags = fp->hdr.type;
      if (fp->hdr.args) flags |= FP_HAS_ARGUMENTS;
      if (!fp->hdr.owner || (fp->hdr.owner->flags & O_DESTRUCTED)) flags |= FP_OWNER_DESTED;
    }
    out = EvalValue::number(flags);
    return true;
  }
  if (fn == "classp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(args[0].sv().type == T_CLASS ? 1 : 0);
    return true;
  }
  if (fn == "undefinedp" || fn == "nullp") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    out = EvalValue::number(eval_is_undefined(args[0].sv()) ? 1 : 0);
    return true;
  }
  handled = false;
  return true;
}

bool eval_object_builtins(std::string_view fn, const std::vector<EvalValue>& args, EvalCtx& ctx,
                          EvalValue& out, std::string& err, bool& handled) {
  handled = true;
  if (fn == "this_object") {
    if (!req_builtin_argc(fn, args, 0, 0, err)) return false;
    object_t* ob = ctx.frame ? ctx.frame->ob : nullptr;
    out = EvalValue::from_object(ob);
    return true;
  }
  if (fn == "this_player") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    bool interactive = false;
    if (!args.empty()) {
      if (args[0].sv().type != T_NUMBER) {
        err = "this_player() argument must be an int";
        return false;
      }
      interactive = (args[0].sv().u.number != 0);
    }
    out = EvalValue::from_object(interactive ? current_interactive : command_giver);
    return true;
  }
  if (fn == "this_interactive") {
    if (!req_builtin_argc(fn, args, 0, 0, err)) return false;
    out = EvalValue::from_object(current_interactive);
    return true;
  }
  if (fn == "previous_object") {
    return builtin_previous_object(args, ctx, out, err);
  }
  if (fn == "find_object") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    if (args[0].sv().type != T_STRING || !args[0].sv().u.string) {
      err = "find_object() requires a string path";
      return false;
    }
    if (!check_string_scan_budget(args[0].sv(), ctx, err, 4096)) return false;
    out = EvalValue::from_object(find_object2(args[0].sv().u.string));
    return true;
  }
  if (fn == "objects") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    if (!args.empty()) {
      err = "objects() filter argument is not supported in read-only evaluator";
      return false;
    }
    size_t const max_arr = max_allowed_array_size();
    std::vector<EvalValue> items;
    for (object_t* ob = obj_list; ob; ob = ob->next_all) {
      if (!ctx.tick(err)) return false;
      if (ob->flags & O_DESTRUCTED) continue;
      if (items.size() >= max_arr) break;
      items.push_back(EvalValue::from_object(ob));
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (fn == "users") {
    if (!req_builtin_argc(fn, args, 0, 0, err)) return false;
    const auto& uvec = users();
    size_t const max_arr = max_allowed_array_size();
    std::vector<EvalValue> items;
    items.reserve(std::min(uvec.size(), max_arr));
    for (interactive_t* u : uvec) {
      if (!ctx.tick(err)) return false;
      if (!u || u->phase != ConnPhase::Attached || !u->ob || (u->ob->flags & O_DESTRUCTED)) {
        continue;
      }
      if (items.size() >= max_arr) break;
      items.push_back(EvalValue::from_object(u->ob));
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (fn == "file_name") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    return make_eval_string(ensure_leading_slash(ob->obname), ctx, out, err);
  }
  if (fn == "base_name") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    std::string raw_storage;
    std::string_view raw;
    if (args.empty()) {
      object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
      if (!ob) return false;
      raw_storage = ensure_leading_slash(ob->obname);
      raw = raw_storage;
    } else if (args[0].sv().type == T_OBJECT) {
      object_t* ob = args[0].sv().u.ob;
      if (!ob || (ob->flags & O_DESTRUCTED)) {
        out = EvalValue::number(0);
        return true;
      }
      raw_storage = ensure_leading_slash(ob->obname);
      raw = raw_storage;
    } else if (args[0].sv().type == T_STRING) {
      std::string_view const sv = svalue_str_view(args[0].sv());
      size_t const max_str = max_allowed_string_bytes();
      size_t const scan_lim = std::min(sv.size(), max_str + 1);
      if (!ctx.tick_n((scan_lim + 4095) / 4096, err)) return false;
      size_t const hash = sv.substr(0, scan_lim).find('#');
      if (hash == std::string_view::npos && sv.size() > max_str) {
        err = "resulting string exceeds maximum length";
        return false;
      }
      raw = (hash != std::string_view::npos) ? sv.substr(0, hash) : sv;
      return make_eval_string(raw, ctx, out, err);
    } else {
      err = "base_name() requires an object or string";
      return false;
    }
    size_t const hash = raw.find('#');
    if (hash != std::string_view::npos) raw = raw.substr(0, hash);
    return make_eval_string(raw, ctx, out, err);
  }
  if (fn == "clonep") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = args.empty() ? (ctx.frame ? ctx.frame->ob : nullptr)
                                : (args[0].sv().type == T_OBJECT ? args[0].sv().u.ob : nullptr);
    out = EvalValue::number((ob && !(ob->flags & O_DESTRUCTED) && (ob->flags & O_CLONE)) ? 1 : 0);
    return true;
  }
  if (fn == "environment") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
#ifndef NO_ENVIRONMENT
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    out = EvalValue::from_object(ob->super);
#else
    out = EvalValue::number(0);
#endif
    return true;
  }
  if (fn == "first_inventory") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
#ifndef NO_ENVIRONMENT
    if (!args.empty() && args[0].sv().type == T_STRING && args[0].sv().u.string) {
      if (!check_string_scan_budget(args[0].sv(), ctx, err, 4096)) return false;
      object_t* ob = find_object2(args[0].sv().u.string);
      out = (ob && !(ob->flags & O_DESTRUCTED)) ? EvalValue::from_object(ob->contains)
                                                : EvalValue::number(0);
      return true;
    }
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    out = EvalValue::from_object(ob->contains);
#else
    out = EvalValue::number(0);
#endif
    return true;
  }
  if (fn == "next_inventory") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
#ifndef NO_ENVIRONMENT
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    out = EvalValue::from_object(ob->next_inv);
#else
    out = EvalValue::number(0);
#endif
    return true;
  }
  if (fn == "all_inventory") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
#ifndef NO_ENVIRONMENT
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    size_t const max_arr = max_allowed_array_size();
    std::vector<EvalValue> items;
    for (object_t* cur = ob->contains; cur; cur = cur->next_inv) {
      if (!ctx.tick(err)) return false;
      if (cur->flags & O_DESTRUCTED) continue;
      if (items.size() >= max_arr) break;
      items.push_back(EvalValue::from_object(cur));
    }
    return make_array_from_svalues(items, ctx, out, err);
#else
    out = EvalValue::take_array(allocate_empty_array(0));
    return true;
#endif
  }
  if (fn == "deep_inventory") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
#ifndef NO_ENVIRONMENT
    size_t const max_arr = max_allowed_array_size();
    std::vector<EvalValue> items;
    std::unordered_set<object_t*> seen;
    if (!args.empty() && args[0].sv().type == T_ARRAY && args[0].sv().u.arr) {
      array_t* seeds = args[0].sv().u.arr;
      for (int i = 0; i < seeds->size && items.size() < max_arr; i++) {
        if (!ctx.tick(err)) return false;
        const svalue_t& sv = seeds->item[i];
        if (sv.type != T_OBJECT || !sv.u.ob || (sv.u.ob->flags & O_DESTRUCTED)) continue;
        // Mirrors deep_inventory_array(..., take_top=1): emit each live seed before its children.
        items.push_back(EvalValue::from_object(sv.u.ob));
        if (items.size() >= max_arr) break;
        seen.clear();
        seen.insert(sv.u.ob);
        if (!deep_inventory_dfs(sv.u.ob, max_arr, 0, seen, items, ctx, err)) return false;
      }
      return make_array_from_svalues(items, ctx, out, err);
    }
    object_t* root = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!root) return false;
    if (!deep_inventory_dfs(root, max_arr, 0, seen, items, ctx, err)) return false;
    return make_array_from_svalues(items, ctx, out, err);
#else
    out = EvalValue::take_array(allocate_empty_array(0));
    return true;
#endif
  }
  if (fn == "inherit_list" || fn == "deep_inherit_list") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!ob) return false;
    if (!ob->prog) {
      out = EvalValue::take_array(allocate_empty_array(0));
      return true;
    }
    size_t const max_arr = max_allowed_array_size();
    std::vector<EvalValue> items;
    if (fn == "inherit_list") {
      for (int i = 0; i < ob->prog->num_inherited; i++) {
        if (!ctx.tick(err)) return false;
        if (items.size() >= max_arr) break;
        program_t* inh = ob->prog->inherit[i].prog;
        if (inh && inh->filename) {
          EvalValue s;
          if (!make_eval_string(ensure_leading_slash(inh->filename), ctx, s, err)) return false;
          items.push_back(std::move(s));
        }
      }
    } else {
      std::vector<program_t*> queue;
      std::unordered_set<program_t*> visited;
      queue.push_back(ob->prog);
      visited.insert(ob->prog);
      for (size_t q = 0; q < queue.size() && items.size() < max_arr; q++) {
        program_t* pr = queue[q];
        for (int i = 0; i < pr->num_inherited; i++) {
          if (!ctx.tick(err)) return false;
          program_t* inh = pr->inherit[i].prog;
          if (!inh || !visited.insert(inh).second) continue;
          queue.push_back(inh);
          if (inh->filename) {
            EvalValue s;
            if (!make_eval_string(ensure_leading_slash(inh->filename), ctx, s, err)) return false;
            items.push_back(std::move(s));
            if (items.size() >= max_arr) break;
          }
        }
      }
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (fn == "inherits") {
    if (!req_builtin_argc(fn, args, 1, 2, err)) return false;
    if (args[0].sv().type != T_STRING || !args[0].sv().u.string) {
      err = "inherits() first argument must be a string";
      return false;
    }
    object_t* base_ob = get_default_builtin_ob(fn, args, ctx, 1, err);
    if (!base_ob) return false;
    if (!check_string_scan_budget(args[0].sv(), ctx, err, 4096)) return false;
    object_t* target = find_object2(args[0].sv().u.string);
    if (!target || !target->prog || !base_ob->prog) {
      out = EvalValue::number(0);
      return true;
    }
    program_t* want = target->prog;
    std::vector<program_t*> queue;
    std::unordered_set<program_t*> visited;
    queue.push_back(base_ob->prog);
    visited.insert(base_ob->prog);
    LPC_INT match = 0;
    for (size_t q = 0; q < queue.size(); q++) {
      program_t* pr = queue[q];
      for (int i = 0; i < pr->num_inherited; i++) {
        if (!ctx.tick(err)) return false;
        program_t* pg = pr->inherit[i].prog;
        if (!pg) continue;
        if (pg == want) {
          out = EvalValue::number(1);
          return true;
        }
        if (pg->filename && want->filename && strcmp(pg->filename, want->filename) == 0) {
          match = 2;
        }
        if (visited.insert(pg).second) queue.push_back(pg);
      }
    }
    out = EvalValue::number(match);
    return true;
  }
  if (fn == "function_exists") {
    if (!req_builtin_argc(fn, args, 1, 3, err)) return false;
    if (args[0].sv().type != T_STRING || !args[0].sv().u.string) {
      err = "function_exists() first argument must be a string";
      return false;
    }
    object_t* ob = get_default_builtin_ob(fn, args, ctx, 1, err);
    if (!ob) return false;
    LPC_INT flag = 0;
    if (args.size() >= 3) {
      if (args[2].sv().type != T_NUMBER) {
        err = "function_exists() third argument must be an int";
        return false;
      }
      flag = args[2].sv().u.number;
    }
    if (!check_string_scan_budget(args[0].sv(), ctx, err, 4096)) {
      return false;
    }
    const char* file = function_exists(args[0].sv().u.string, ob, static_cast<int>(flag));
    if (!file) {
      out = EvalValue::number(0);
      return true;
    }
    return make_eval_string(strip_source_ext_and_add_slash(file), ctx, out, err);
  }
  if (fn == "interactive") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = args.empty() ? (ctx.frame ? ctx.frame->ob : nullptr)
                                : get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!args.empty() && !ob) return false;
    out = EvalValue::number((ob && !(ob->flags & O_DESTRUCTED) && ob->interactive) ? 1 : 0);
    return true;
  }
  if (fn == "living") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = args.empty() ? (ctx.frame ? ctx.frame->ob : nullptr)
                                : (args[0].sv().type == T_OBJECT ? args[0].sv().u.ob : nullptr);
    if (!ob || (ob->flags & O_DESTRUCTED)) {
      out = EvalValue::number(0);
      return true;
    }
#ifndef NO_ADD_ACTION
    out = EvalValue::number((ob->flags & O_ENABLE_COMMANDS) ? 1 : 0);
#else
    out = EvalValue::number(0);
#endif
    return true;
  }
  if (fn == "query_ip_number") {
    if (!req_builtin_argc(fn, args, 0, 1, err)) return false;
    object_t* ob = args.empty() ? command_giver : get_default_builtin_ob(fn, args, ctx, 0, err);
    if (!args.empty() && !ob) return false;
    const char* ip = ob ? query_ip_number(ob) : nullptr;
    if (!ip) {
      out = EvalValue::number(0);
      return true;
    }
    std::string ip_copy(ip);
    free_string(ip);
    return make_eval_string(ip_copy, ctx, out, err);
  }
  handled = false;
  return true;
}

bool eval_strsrch(const std::vector<EvalValue>& args, EvalCtx& ctx, EvalValue& out, std::string& err) {
  if (!req_builtin_argc("strsrch", args, 2, 3, err)) return false;
  if (args[0].sv().type != T_STRING || !args[0].sv().u.string) {
    err = "strsrch() first argument must be a string";
    return false;
  }
  LPC_INT from_right = 0;
  if (args.size() >= 3) {
    if (args[2].sv().type != T_NUMBER) {
      err = "strsrch() third argument must be an int";
      return false;
    }
    from_right = args[2].sv().u.number;
  }
  const svalue_t& big = args[0].sv();
  const svalue_t& little = args[1].sv();
  std::string_view const hay = svalue_str_view(big);
  if (hay.empty()) {
    bool const empty_needle =
        (little.type == T_STRING && svalue_str_view(little).empty()) ||
        (little.type == T_NUMBER && little.u.number == 0);
    out = EvalValue::number(empty_needle ? 0 : -1);
    return true;
  }

  uint8_t u8buf[U8_MAX_LENGTH + 1] = {0};
  std::string_view needle;
  if (little.type == T_NUMBER) {
    if (little.u.number < 0 || little.u.number > UCHAR_MAX_VALUE) {
      err = "invalid codepoint for strsrch()";
      return false;
    }
    if (little.u.number == 0) {
      bool hay_ascii = false;
      bool charged_4k = false;
      if (!check_ascii_no_cr(big, nullptr, ctx, err, hay_ascii, &charged_4k)) return false;
      size_t hay_steps = charged_4k ? ((hay.size() + 4095) / 4096) : 0;
      if (!charge_scan_up_to(hay.size(), hay_steps, 4096, ctx, err)) return false;
      const char* nul_ptr = std::strchr(hay.data(), '\0');
      size_t const nul_off =
          nul_ptr ? static_cast<size_t>(nul_ptr - hay.data()) : hay.size();
      if (hay_ascii) {
        out = EvalValue::number(static_cast<LPC_INT>(nul_off));
        return true;
      }
      if (is_pure_ascii_bytes(hay)) {
        out = EvalValue::number(static_cast<LPC_INT>(nul_off - count_crlf_before(hay, nul_off)));
        return true;
      }
      if (!charge_scan_up_to(hay.size(), hay_steps, 512, ctx, err)) return false;
      EGCIterator iter(hay.data(), static_cast<int32_t>(hay.size()));
      if (!iter.ok()) {
        err = "invalid UTF-8 string";
        return false;
      }
      out = EvalValue::number(u8_offset_to_egc_index(iter, static_cast<int32_t>(nul_off)));
      return true;
    }
    UBool is_err = false;
    int offset = 0;
    U8_APPEND(u8buf, offset, static_cast<int32_t>(sizeof(u8buf)),
              static_cast<UChar32>(little.u.number), is_err);
    if (is_err) {
      err = "invalid codepoint for strsrch()";
      return false;
    }
    u8buf[offset] = '\0';
    needle = std::string_view(reinterpret_cast<const char*>(u8buf), static_cast<size_t>(offset));
  } else if (little.type == T_STRING) {
    needle = svalue_str_view(little);
  } else {
    err = "strsrch() second argument must be a string or int";
    return false;
  }

  if (needle.empty()) {
    if (!from_right) {
      out = EvalValue::number(0);
      return true;
    }
    LPC_INT cnt = 0;
    if (!string_egc_count(big, ctx, cnt, err)) return false;
    out = EvalValue::number(cnt);
    return true;
  }

  if (needle.size() > hay.size()) {
    out = EvalValue::number(-1);
    return true;
  }

  if (!ctx.tick_n((needle.size() + 4095) / 4096, err)) return false;
  if (needle.find('\0') != std::string_view::npos) {
    out = EvalValue::number(-1);
    return true;
  }

  std::string_view ascii_hay;
  bool hay_ascii = false;
  bool hay_charged_4k = false;
  if (!check_ascii_no_cr(big, &ascii_hay, ctx, err, hay_ascii, &hay_charged_4k)) return false;
  size_t hay_steps = hay_charged_4k ? ((hay.size() + 4095) / 4096) : 0;
  if (!charge_scan_up_to(hay.size(), hay_steps, 4096, ctx, err)) return false;

  int32_t small_lps[256] = {};
  std::vector<int32_t> heap_lps;
  const int32_t* lps = nullptr;
  if (!build_kmp_lps(needle, from_right != 0, /*charge_budget=*/false, small_lps,
                     std::size(small_lps), heap_lps, lps, ctx, err)) {
    return false;
  }

  if (hay_ascii) {
    auto always_ok = [](size_t) { return true; };
    size_t const pos = from_right ? kmp_rfind_if(ascii_hay, needle, lps, always_ok)
                                  : kmp_find_if(ascii_hay, 0, ascii_hay.size(), needle, lps, always_ok);
    out = EvalValue::number(pos == std::string_view::npos ? -1 : static_cast<LPC_INT>(pos));
    return true;
  }

  if (is_pure_ascii_bytes(hay)) {
    if (!is_pure_ascii_bytes(needle)) {
      out = EvalValue::number(-1);
      return true;
    }
    auto crlf_ok = [&](size_t m) { return !crlf_splits_pair(hay, m, needle.size()); };
    size_t const pos = from_right ? kmp_rfind_if(hay, needle, lps, crlf_ok)
                                  : kmp_find_if(hay, 0, hay.size(), needle, lps, crlf_ok);
    if (pos == std::string_view::npos) {
      out = EvalValue::number(-1);
      return true;
    }
    size_t const joins = count_crlf_before(hay, pos);
    out = EvalValue::number(static_cast<LPC_INT>(pos - joins));
    return true;
  }

  if (!charge_scan_up_to(hay.size(), hay_steps, 512, ctx, err)) return false;
  EGCIterator iter(hay.data(), static_cast<int32_t>(hay.size()));
  if (!iter.ok()) {
    err = "invalid UTF-8 string";
    return false;
  }
  size_t const pos = from_right ? [&] {
    RevEgcWindow win(iter.operator->());
    auto aligned = [&](size_t m) {
      int32_t const s32 = static_cast<int32_t>(m);
      int32_t const e32 = static_cast<int32_t>(m + needle.size());
      return win.has_span(s32, e32);
    };
    return kmp_rfind_if(hay, needle, lps, aligned);
  }() : [&] {
    FwdEgcWindow win(iter.operator->());
    auto aligned = [&](size_t m) {
      int32_t const s32 = static_cast<int32_t>(m);
      int32_t const e32 = static_cast<int32_t>(m + needle.size());
      return win.has_span(s32, e32);
    };
    return kmp_find_if(hay, 0, hay.size(), needle, lps, aligned);
  }();
  int32_t const ret =
      (pos == std::string_view::npos) ? -1 : u8_offset_to_egc_index(iter, static_cast<int32_t>(pos));
  out = EvalValue::number(ret);
  return true;
}

bool eval_explode(const std::vector<EvalValue>& args, EvalCtx& ctx, EvalValue& out, std::string& err) {
  if (!req_builtin_argc("explode", args, 2, 2, err)) return false;
  if (args[0].sv().type != T_STRING || args[1].sv().type != T_STRING) {
    err = "explode() requires two strings";
    return false;
  }
  std::string_view const str = svalue_str_view(args[0].sv());
  std::string_view const del = svalue_str_view(args[1].sv());
  if (str.empty()) {
    out = EvalValue::take_array(allocate_empty_array(0));
    return true;
  }
  if (str.size() > static_cast<size_t>(INT32_MAX) || del.size() > static_cast<size_t>(INT32_MAX)) {
    err = "explode() string exceeds 32-bit length limit";
    return false;
  }
  size_t const max_arr = max_allowed_array_size();
  std::vector<EvalValue> parts;

  auto push_part = [&](std::string_view sv) -> bool {
    if (!ctx.tick(err)) return false;
    EvalValue s;
    if (!make_eval_string(sv, ctx, s, err)) return false;
    parts.push_back(std::move(s));
    return true;
  };

  if (del.empty()) {
    std::string_view ascii;
    bool is_ascii = false;
    if (!check_ascii_no_cr(args[0].sv(), &ascii, ctx, err, is_ascii)) return false;
    if (is_ascii) {
      size_t const count = std::min(ascii.size(), max_arr);
      parts.reserve(count);
      for (size_t i = 0; i < count; i++) {
        if (!push_part(ascii.substr(i, 1))) return false;
      }
      return make_array_from_svalues(parts, ctx, out, err);
    }
    if (!check_string_scan_budget(args[0].sv(), ctx, err, 512)) return false;
    if (!u8_validate(reinterpret_cast<const uint8_t*>(str.data()), str.size())) {
      err = "invalid UTF-8 string in explode()";
      return false;
    }
    EGCSmartIterator iter(str.data(), static_cast<int32_t>(str.size()));
    if (!iter.ok()) {
      err = "invalid UTF-8 string in explode()";
      return false;
    }
    int32_t start = iter.first();
    int32_t cur = 0;
    while (start >= 0 && parts.size() < max_arr &&
           (cur = iter.next()) != icu::BreakIterator::DONE) {
      if (cur < start || static_cast<size_t>(cur) > str.size()) break;
      if (!push_part(str.substr(static_cast<size_t>(start), static_cast<size_t>(cur - start)))) {
        return false;
      }
      start = cur;
    }
    return make_array_from_svalues(parts, ctx, out, err);
  }

  if (del.size() > str.size()) {
    bool hay_ascii = false;
    bool str_charged_4k = false;
    if (!check_ascii_no_cr(args[0].sv(), nullptr, ctx, err, hay_ascii, &str_charged_4k)) {
      return false;
    }
    size_t str_steps = str_charged_4k ? ((str.size() + 4095) / 4096) : 0;
    if (!charge_scan_up_to(str.size(), str_steps, 4096, ctx, err)) return false;
    if (!hay_ascii && !is_pure_ascii_bytes(str)) {
      if (!charge_scan_up_to(str.size(), str_steps, 512, ctx, err)) return false;
      if (!u8_validate(reinterpret_cast<const uint8_t*>(str.data()), str.size())) {
        err = "invalid UTF-8 string in explode()";
        return false;
      }
    }
    if (max_arr > 0 && !push_part(str)) return false;
    return make_array_from_svalues(parts, ctx, out, err);
  }

  bool const reversible = CONFIG_INT(__RC_REVERSIBLE_EXPLODE_STRING__) != 0;
  bool const sane = CONFIG_INT(__RC_SANE_EXPLODE_STRING__) != 0;
  bool hay_ascii = false;
  bool del_ascii = false;
  bool str_charged_4k = false;
  bool del_charged_4k = false;
  if (!check_ascii_no_cr(args[0].sv(), nullptr, ctx, err, hay_ascii, &str_charged_4k)) return false;
  if (!check_ascii_no_cr(args[1].sv(), nullptr, ctx, err, del_ascii, &del_charged_4k)) return false;
  size_t str_steps = str_charged_4k ? ((str.size() + 4095) / 4096) : 0;
  size_t del_steps = del_charged_4k ? ((del.size() + 4095) / 4096) : 0;
  if (!charge_scan_up_to(str.size(), str_steps, 4096, ctx, err)) return false;
  if (!charge_scan_up_to(del.size(), del_steps, 4096, ctx, err)) return false;

  enum class Mode : uint8_t { kAsciiFast, kAsciiCr, kUtf8 };
  Mode mode = Mode::kUtf8;
  std::optional<EGCIterator> utf8_iter;
  if (hay_ascii && del_ascii) {
    mode = Mode::kAsciiFast;
  } else if (hay_ascii || is_pure_ascii_bytes(str)) {
    if (hay_ascii || (!del_ascii && !is_pure_ascii_bytes(del))) {
      if (max_arr > 0 && !push_part(str)) return false;
      return make_array_from_svalues(parts, ctx, out, err);
    }
    mode = Mode::kAsciiCr;
  } else {
    if (!charge_scan_up_to(str.size(), str_steps, 512, ctx, err)) return false;
    if (!u8_validate(reinterpret_cast<const uint8_t*>(str.data()), str.size()) ||
        !u8_validate(reinterpret_cast<const uint8_t*>(del.data()), del.size())) {
      err = "invalid UTF-8 string in explode()";
      return false;
    }
    utf8_iter.emplace(str.data(), static_cast<int32_t>(str.size()));
    if (!utf8_iter->ok()) {
      err = "invalid UTF-8 string in explode()";
      return false;
    }
  }

  int32_t small_lps[256] = {};
  std::vector<int32_t> heap_lps;
  const int32_t* lps = nullptr;
  if (!build_kmp_lps(del, false, /*charge_budget=*/false, small_lps, std::size(small_lps), heap_lps,
                     lps, ctx, err)) {
    return false;
  }

  size_t lo = 0;
  size_t hi = str.size();
  size_t num_leading = 0;
  size_t num_trailing = 0;

  if (mode == Mode::kUtf8 && utf8_iter) {
    FwdEgcWindow lead_win(utf8_iter->operator->());
    while (hi - lo >= del.size() && str.compare(lo, del.size(), del) == 0 &&
           lead_win.has_span(static_cast<int32_t>(lo), static_cast<int32_t>(lo + del.size()))) {
      if (!ctx.tick(err)) return false;
      lo += del.size();
      num_leading++;
    }
  } else {
    while (hi - lo >= del.size() && str.compare(lo, del.size(), del) == 0 &&
           (mode == Mode::kAsciiFast || !crlf_splits_pair(str, lo, del.size()))) {
      if (!ctx.tick(err)) return false;
      lo += del.size();
      num_leading++;
    }
  }
  if (!reversible && num_leading > 0) {
    num_leading = sane ? (num_leading - 1) : 0;
  }

  if (lo >= hi) {
    if (reversible && num_leading > 0) {
      size_t const n = std::min(num_leading + 1, max_arr);
      parts.reserve(n);
      for (size_t i = 0; i < n; i++) {
        if (!push_part({})) return false;
      }
      return make_array_from_svalues(parts, ctx, out, err);
    }
    out = EvalValue::take_array(allocate_empty_array(0));
    return true;
  }

  if (mode == Mode::kUtf8 && utf8_iter) {
    RevEgcWindow trail_win(utf8_iter->operator->());
    while (hi - lo > del.size() && str.compare(hi - del.size(), del.size(), del) == 0 &&
           trail_win.has_span(static_cast<int32_t>(hi - del.size()), static_cast<int32_t>(hi))) {
      if (!ctx.tick(err)) return false;
      hi -= del.size();
      num_trailing++;
    }
  } else {
    while (hi - lo > del.size() && str.compare(hi - del.size(), del.size(), del) == 0 &&
           (mode == Mode::kAsciiFast || !crlf_splits_pair(str, hi - del.size(), del.size()))) {
      if (!ctx.tick(err)) return false;
      hi -= del.size();
      num_trailing++;
    }
  }
  if (!reversible && num_trailing > 0) {
    num_trailing--;
  }

  for (size_t i = 0; i < num_leading && parts.size() < max_arr; i++) {
    if (!push_part({})) return false;
  }

  std::optional<FwdEgcWindow> split_win;
  if (mode == Mode::kUtf8 && utf8_iter) {
    split_win.emplace(utf8_iter->operator->());
  }
  auto is_split_aligned = [&](size_t m) -> bool {
    if (mode == Mode::kAsciiFast) return true;
    if (mode == Mode::kAsciiCr) return !crlf_splits_pair(str, m, del.size());
    if (!split_win) return false;
    int32_t const s32 = static_cast<int32_t>(m);
    int32_t const e32 = static_cast<int32_t>(m + del.size());
    return split_win->has_span(s32, e32);
  };

  size_t pos = lo;
  while (pos < hi && parts.size() < max_arr) {
    size_t const found = kmp_find_if(str, pos, hi, del, lps, is_split_aligned);
    if (found == std::string_view::npos) {
      if (!push_part(str.substr(pos, hi - pos))) return false;
      break;
    }
    if (!push_part(str.substr(pos, found - pos))) return false;
    pos = found + del.size();
  }
  for (size_t i = 0; i < num_trailing && parts.size() < max_arr; i++) {
    if (!push_part({})) return false;
  }
  return make_array_from_svalues(parts, ctx, out, err);
}

bool eval_string_builtins(std::string_view fn, const std::vector<EvalValue>& args, EvalCtx& ctx,
                          EvalValue& out, std::string& err, bool& handled) {
  handled = true;
  if (fn == "sizeof") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    switch (sv.type) {
      case T_ARRAY:
      case T_CLASS:
        out = EvalValue::number(sv.u.arr ? sv.u.arr->size : 0);
        return true;
      case T_MAPPING:
        out = EvalValue::number(sv.u.map ? static_cast<LPC_INT>(MAP_COUNT(sv.u.map)) : 0);
        return true;
      case T_BUFFER:
        out = EvalValue::number(sv.u.buf ? static_cast<LPC_INT>(sv.u.buf->size) : 0);
        return true;
      case T_STRING: {
        LPC_INT cnt = 0;
        if (!string_egc_count(sv, ctx, cnt, err)) return false;
        out = EvalValue::number(cnt);
        return true;
      }
      default:
        out = EvalValue::number(0);
        return true;
    }
  }
  if (fn == "strlen") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    if (sv.type != T_STRING || !sv.u.string) {
      err = "strlen() requires a string argument";
      return false;
    }
    LPC_INT cnt = 0;
    if (!string_egc_count(sv, ctx, cnt, err)) return false;
    out = EvalValue::number(cnt);
    return true;
  }
  if (fn == "lower_case" || fn == "upper_case") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    if (args[0].sv().type != T_STRING) {
      err = std::string(fn) + "() requires a string argument";
      return false;
    }
    std::string_view const src = svalue_str_view(args[0].sv());
    size_t const max_str = max_allowed_string_bytes();
    if (src.size() > max_str) {
      err = std::string(fn) + "() input exceeds maximum string length";
      return false;
    }
    if (!ctx.charge_alloc(src.size() + 1, err)) return false;
    char* buf = new_string(src.size(), "dbg eval case");
    buf[src.size()] = '\0';
    EvalValue tmp = EvalValue::take_malloced_string(buf);
    bool const to_upper = (fn == "upper_case");
    for (size_t i = 0; i < src.size(); i++) {
      if ((i & 255u) == 0 && !ctx.tick(err)) {
        return false;
      }
      unsigned char const c = static_cast<unsigned char>(src[i]);
      buf[i] = static_cast<char>(to_upper ? std::toupper(c) : std::tolower(c));
    }
    out = std::move(tmp);
    return true;
  }
  if (fn == "strsrch") {
    return eval_strsrch(args, ctx, out, err);
  }
  if (fn == "explode") {
    return eval_explode(args, ctx, out, err);
  }
  if (fn == "implode") {
    if (!req_builtin_argc(fn, args, 2, 2, err)) return false;
    if (args[0].sv().type != T_ARRAY || !args[0].sv().u.arr || args[1].sv().type != T_STRING) {
      err = "implode() requires (string *arr, string glue)";
      return false;
    }
    array_t* arr = args[0].sv().u.arr;
    std::string_view glue = svalue_str_view(args[1].sv());
    size_t const max_str = max_allowed_string_bytes();
    std::string res;
    bool first = true;
    for (int i = 0; i < arr->size; i++) {
      if (!ctx.tick(err)) return false;
      if (arr->item[i].type != T_STRING || !arr->item[i].u.string) continue;
      std::string_view item = svalue_str_view(arr->item[i]);
      size_t const sep = first ? 0 : glue.size();
      if (sep > max_str || item.size() > max_str - sep || res.size() > max_str - sep - item.size()) {
        err = "implode() result exceeds maximum string length";
        return false;
      }
      if (!first) res.append(glue);
      res.append(item);
      first = false;
    }
    return make_eval_string(res, ctx, out, err);
  }
  handled = false;
  return true;
}

bool eval_collection_and_math_builtins(std::string_view fn, const std::vector<EvalValue>& args,
                                       EvalCtx& ctx, EvalValue& out, std::string& err,
                                       bool& handled) {
  handled = true;
  if (fn == "keys" || fn == "values") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    if (sv.type != T_MAPPING || !sv.u.map) {
      err = std::string(fn) + "() requires a mapping argument";
      return false;
    }
    mapping_t* m = sv.u.map;
    size_t const count = MAP_COUNT(m);
    if (count == 0) {
      out = EvalValue::take_array(allocate_empty_array(0));
      return true;
    }
    size_t const max_arr = max_allowed_array_size();
    if (count > max_arr) {
      err = "mapping too large to materialize";
      return false;
    }
    std::vector<EvalValue> items;
    items.reserve(count);
    int const idx = (fn == "keys") ? 0 : 1;
    // IMPORTANT: m->table_size is (num_buckets - 1); iterate inclusive `<=`, breaking at count.
    for (unsigned int b = 0; b <= m->table_size && items.size() < count; b++) {
      if ((b & 63u) == 0 && !ctx.tick(err)) return false;
      for (mapping_node_t* node = m->table[b]; node; node = node->next) {
        if (!ctx.tick(err)) return false;
        items.push_back(EvalValue::copy_from(&node->values[idx]));
        if (items.size() >= count) break;
      }
    }
    return make_array_from_svalues(items, ctx, out, err);
  }
  if (fn == "member_array") {
    if (!req_builtin_argc(fn, args, 2, 4, err)) return false;
    LPC_INT start = 0;
    LPC_INT flags = 0;
    if (args.size() >= 3) {
      if (args[2].sv().type != T_NUMBER || args[2].sv().u.number < 0) {
        err = "member_array() start index must be a non-negative int";
        return false;
      }
      start = args[2].sv().u.number;
    }
    if (args.size() >= 4) {
      if (args[3].sv().type != T_NUMBER) {
        err = "member_array() flags must be an int";
        return false;
      }
      flags = args[3].sv().u.number;
    }
    const svalue_t& needle = args[0].sv();
    const svalue_t& hay = args[1].sv();
    if (hay.type == T_STRING && hay.u.string) {
      if (flags & 2) {
        err = "member_array() cannot search backwards in strings";
        return false;
      }
      if (needle.type != T_NUMBER) {
        err = "member_array() on string requires an int character";
        return false;
      }
      std::string_view sv = svalue_str_view(hay);
      if (start > static_cast<LPC_INT>(sv.size())) {
        err = "member_array() start index exceeds string length";
        return false;
      }
      LPC_INT const ch = needle.u.number;
      if (ch < 0 || ch > 255) {
        out = EvalValue::number(-1);
        return true;
      }
      size_t const rem = sv.size() - static_cast<size_t>(start);
      if (!ctx.tick_n((rem + 4095) / 4096, err)) return false;
      const char* found_ptr =
          std::strchr(sv.data() + static_cast<size_t>(start), static_cast<int>(ch));
      out = EvalValue::number(found_ptr ? static_cast<LPC_INT>(found_ptr - sv.data()) : -1);
      return true;
    }
    if (hay.type == T_ARRAY && hay.u.arr) {
      array_t* v = hay.u.arr;
      if (flags & 4) {
        err = "member_array() predicate callback flag is not supported in read-only evaluator";
        return false;
      }
      bool const rev = (flags & 2) != 0;
      bool const prefix = (flags & 1) != 0 && needle.type == T_STRING;
      std::string_view const ndl = prefix ? svalue_str_view(needle) : std::string_view();
      for (LPC_INT i = start; i < v->size; i++) {
        if (!ctx.tick(err)) return false;
        LPC_INT const idx = rev ? (v->size - i - 1) : i;
        const svalue_t& elem = v->item[idx];
        if (prefix) {
          if (elem.type == T_STRING) {
            std::string_view esv = svalue_str_view(elem);
            if (esv.size() >= ndl.size()) {
              if (elem.u.string != needle.u.string &&
                  !ctx.tick_n((ndl.size() + 4095) / 4096, err)) {
                return false;
              }
              if (esv.compare(0, ndl.size(), ndl) == 0) {
                out = EvalValue::number(idx);
                return true;
              }
            }
          }
        } else {
          if (needle.type == T_STRING && elem.type == T_STRING &&
              needle.u.string != elem.u.string) {
            size_t const needle_len = svalue_str_view(needle).size();
            size_t const elem_len = svalue_str_view(elem).size();
            if (needle_len == elem_len && !ctx.tick_n((elem_len + 4095) / 4096, err)) {
              return false;
            }
          }
          if (strict_eval_sameval(needle, elem)) {
            out = EvalValue::number(idx);
            return true;
          }
        }
      }
      out = EvalValue::number(-1);
      return true;
    }
    err = "member_array() requires an array or string";
    return false;
  }
  if (fn == "to_int") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    if (sv.type == T_NUMBER) {
      out = EvalValue::copy_from(&sv);
      return true;
    }
    if (sv.type == T_REAL) {
      LPC_INT iv = 0;
      if (!float_to_lpc_int(sv.u.real, iv, err)) return false;
      out = EvalValue::number(iv);
      return true;
    }
    if (sv.type == T_STRING && sv.u.string) {
      if (!check_string_scan_budget(sv, ctx, err, 4096)) return false;
      const char* s = sv.u.string;
      char* endp = nullptr;
      errno = 0;
      long long const val = std::strtoll(s, &endp, 10);
      if (*endp) {
        const char* q = endp;
        while (q > s && std::isspace(static_cast<unsigned char>(*(q - 1)))) q--;
        if (q == s) {
          out = EvalValue::undefined();
          return true;
        }
      }
      if (errno == ERANGE) {
        err = "to_int() integer overflow";
        return false;
      }
      out = EvalValue::number(static_cast<LPC_INT>(val));
      return true;
    }
    if (sv.type == T_BUFFER && sv.u.buf) {
      if (sv.u.buf->size < sizeof(uint32_t)) {
        out = EvalValue::number(0);
        return true;
      }
      const uint8_t* b = sv.u.buf->item;
      uint32_t const host = (static_cast<uint32_t>(b[0]) << 24) |
                            (static_cast<uint32_t>(b[1]) << 16) |
                            (static_cast<uint32_t>(b[2]) << 8) | static_cast<uint32_t>(b[3]);
      out = EvalValue::number(static_cast<LPC_INT>(static_cast<int32_t>(host)));
      return true;
    }
    err = "to_int() requires int, float, string, or buffer";
    return false;
  }
  if (fn == "to_float") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    if (sv.type == T_REAL) {
      out = EvalValue::real(sv.u.real);
      return true;
    }
    if (sv.type == T_NUMBER) {
      out = EvalValue::real(static_cast<LPC_FLOAT>(sv.u.number));
      return true;
    }
    if (sv.type == T_STRING && sv.u.string) {
      if (!check_string_scan_budget(sv, ctx, err, 512)) return false;
      double const d = std::strtod(sv.u.string, nullptr);
      if (!std::isfinite(d)) {
        err = "to_float() result is not finite";
        return false;
      }
      out = EvalValue::real(d);
      return true;
    }
    err = "to_float() requires int, float, or string";
    return false;
  }
  if (fn == "abs") {
    if (!req_builtin_argc(fn, args, 1, 1, err)) return false;
    const svalue_t& sv = args[0].sv();
    if (sv.type == T_NUMBER) {
      if (sv.u.number == std::numeric_limits<LPC_INT>::min()) {
        err = "abs(INT64_MIN) overflows signed 64-bit integer";
        return false;
      }
      out = EvalValue::number(sv.u.number < 0 ? -sv.u.number : sv.u.number);
      return true;
    }
    if (sv.type == T_REAL) {
      out = EvalValue::real(std::fabs(sv.u.real));
      return true;
    }
    err = "abs() requires int or float";
    return false;
  }
  if (fn == "min" || fn == "max") {
    if (!req_builtin_argc(fn, args, 1, kMaxCallArgs, err)) return false;
    bool const find_max = (fn == "max");
    const svalue_t* best = nullptr;
    LPC_INT best_idx = 0;
    auto check_elem = [&](const svalue_t* item, LPC_INT idx) -> bool {
      if (item->type != T_NUMBER && item->type != T_REAL && item->type != T_STRING) {
        err = std::string(fn) + "() requires int, float, or string values";
        return false;
      }
      if (!best) {
        best = item;
        best_idx = idx;
        return true;
      }
      if (best->type == T_STRING || item->type == T_STRING) {
        if (best->type != item->type) {
          err = std::string(fn) + "() cannot mix strings with numbers";
          return false;
        }
        if (item->u.string != best->u.string) {
          size_t const item_len = svalue_str_view(*item).size();
          size_t const best_len = svalue_str_view(*best).size();
          size_t const cmp_len = std::min(item_len, best_len);
          if (!ctx.tick_n((cmp_len + 4095) / 4096, err)) return false;
        }
        bool const replace = find_max ? (svalue_str_view(*item) > svalue_str_view(*best))
                                      : (svalue_str_view(*item) < svalue_str_view(*best));
        if (replace) {
          best = item;
          best_idx = idx;
        }
        return true;
      }
      bool replace = false;
      if (best->type == T_NUMBER && item->type == T_NUMBER) {
        replace = find_max ? (item->u.number > best->u.number) : (item->u.number < best->u.number);
      } else {
        LPC_FLOAT const fa =
            (best->type == T_REAL) ? best->u.real : static_cast<LPC_FLOAT>(best->u.number);
        LPC_FLOAT const fb =
            (item->type == T_REAL) ? item->u.real : static_cast<LPC_FLOAT>(item->u.number);
        replace = find_max ? (fb > fa) : (fb < fa);
      }
      if (replace) {
        best = item;
        best_idx = idx;
      }
      return true;
    };
    bool want_index = false;
    array_t* arr =
        (args[0].sv().type == T_ARRAY &&
         (args.size() == 1 || (args.size() == 2 && args[1].sv().type == T_NUMBER)))
            ? args[0].sv().u.arr
            : nullptr;
    if (arr) {
      if (arr->size <= 0) {
        err = std::string(fn) + "() called on empty array";
        return false;
      }
      if (args.size() == 2) want_index = (args[1].sv().u.number != 0);
      for (int i = 0; i < arr->size; i++) {
        if (!ctx.tick(err)) return false;
        if (!check_elem(&arr->item[i], i)) return false;
      }
    } else {
      for (size_t i = 0; i < args.size(); i++) {
        if (!ctx.tick(err)) return false;
        if (!check_elem(&args[i].sv(), static_cast<LPC_INT>(i))) return false;
      }
    }
    out = want_index ? EvalValue::number(best_idx) : EvalValue::copy_from(best);
    return true;
  }
  handled = false;
  return true;
}

bool eval_builtin(std::string_view fn, const std::vector<EvalValue>& args, EvalCtx& ctx,
                  EvalValue& out, std::string& err) {
  bool handled = false;
  if (!eval_type_predicates(fn, args, ctx, out, err, handled)) return false;
  if (handled) return true;
  if (!eval_object_builtins(fn, args, ctx, out, err, handled)) return false;
  if (handled) return true;
  if (!eval_string_builtins(fn, args, ctx, out, err, handled)) return false;
  if (handled) return true;
  if (!eval_collection_and_math_builtins(fn, args, ctx, out, err, handled)) return false;
  if (handled) return true;
  err = "unknown or disallowed function '" + std::string(fn) + "'";
  return false;
}

bool eval_child(const std::shared_ptr<const ExprNode>& child, EvalCtx& ctx, EvalValue& out,
                std::string& err) {
  if (!child) {
    err = "invalid AST node";
    return false;
  }
  return eval_node(*child, ctx, out, err);
}

bool eval_unary(const ExprNode& node, EvalCtx& ctx, EvalValue& out, std::string& err) {
  EvalValue sub;
  if (!eval_child(node.lhs, ctx, sub, err)) return false;
  const svalue_t& sv = sub.sv();
  switch (node.op) {
    case TokKind::kNot:
      // FluffOS VM F_NOT returns 1 only for integer 0 (`0.0` is truthy to `!`, while
      // `?:`, `&&`, `||` still treat `0.0` as falsy).
      out = EvalValue::number((sv.type == T_NUMBER && sv.u.number == 0) ? 1 : 0);
      return true;
    case TokKind::kBitNot:
      if (sv.type != T_NUMBER) {
        err = "bitwise '~' requires an integer";
        return false;
      }
      out = EvalValue::number(static_cast<LPC_INT>(~static_cast<uint64_t>(sv.u.number)));
      return true;
    case TokKind::kMinus:
      if (sv.type == T_NUMBER) {
        uint64_t const u = static_cast<uint64_t>(sv.u.number);
        out = EvalValue::number(static_cast<LPC_INT>(0u - u));
        return true;
      }
      if (sv.type == T_REAL) {
        out = EvalValue::real(-sv.u.real);
        return true;
      }
      err = "unary '-' requires int or float";
      return false;
    case TokKind::kPlus:
      if (sv.type == T_NUMBER || sv.type == T_REAL) {
        out = std::move(sub);
        return true;
      }
      err = "unary '+' requires int or float";
      return false;
    default:
      err = "invalid unary operator";
      return false;
  }
}

bool eval_cast(const ExprNode& node, EvalCtx& ctx, EvalValue& out, std::string& err) {
  EvalValue sub;
  if (!eval_child(node.lhs, ctx, sub, err)) return false;
  const svalue_t& sv = sub.sv();
  if (node.cast_type == ExprNode::CastType::kInt) {
    if (sv.type == T_NUMBER) {
      out = EvalValue::number(sv.u.number);
      return true;
    }
    if (sv.type == T_REAL) {
      LPC_INT iv = 0;
      if (!float_to_lpc_int(sv.u.real, iv, err)) return false;
      out = EvalValue::number(iv);
      return true;
    }
    err = "(int) cast requires numeric value (use to_int() for strings)";
    return false;
  }
  if (node.cast_type == ExprNode::CastType::kFloat) {
    if (sv.type == T_REAL) {
      out = EvalValue::real(sv.u.real);
      return true;
    }
    if (sv.type == T_NUMBER) {
      out = EvalValue::real(static_cast<LPC_FLOAT>(sv.u.number));
      return true;
    }
    err = "(float) cast requires numeric value (use to_float() for strings)";
    return false;
  }
  if (sv.type == T_STRING) {
    if (svalue_str_view(sv).size() > max_allowed_string_bytes()) {
      err = "string exceeds maximum length";
      return false;
    }
    out = std::move(sub);
    return true;
  }
  svalue_t empty_str{};
  empty_str.type = T_STRING;
  empty_str.subtype = STRING_CONSTANT;
  empty_str.u.string = "";
  return eval_string_concat(sv, empty_str, ctx, out, err);
}

bool eval_buffer_plus(const svalue_t& a, const svalue_t& b, EvalCtx& ctx, EvalValue& out,
                      std::string& err) {
  if (!a.u.buf) {
    err = "null buffer";
    return false;
  }
  size_t const max_buf = max_allowed_buffer_bytes();
  size_t const sa = a.u.buf->size;
  if (b.type == T_BUFFER) {
    if (!b.u.buf) {
      err = "null buffer";
      return false;
    }
    size_t const sb = b.u.buf->size;
    if (sa > max_buf || sb > max_buf - sa) {
      err = "resulting buffer exceeds maximum size";
      return false;
    }
    if (!ctx.charge_alloc(sizeof(buffer_t) + sa + sb, err)) return false;
    buffer_t* nbuf = allocate_buffer(static_cast<LPC_INT>(sa + sb));
    if (sa > 0) memcpy(nbuf->item, a.u.buf->item, sa);
    if (sb > 0) memcpy(nbuf->item + sa, b.u.buf->item, sb);
    out = EvalValue::take_buffer(nbuf);
    return true;
  }
  if (b.type == T_STRING) {
    std::string_view sv = svalue_str_view(b);
    if (sa > max_buf || sv.size() > max_buf - sa) {
      err = "resulting buffer exceeds maximum size";
      return false;
    }
    if (!ctx.charge_alloc(sizeof(buffer_t) + sa + sv.size(), err)) return false;
    buffer_t* nbuf = allocate_buffer(static_cast<LPC_INT>(sa + sv.size()));
    if (sa > 0) memcpy(nbuf->item, a.u.buf->item, sa);
    if (!sv.empty()) memcpy(nbuf->item + sa, sv.data(), sv.size());
    out = EvalValue::take_buffer(nbuf);
    return true;
  }
  if (b.type == T_ARRAY && b.u.arr) {
    size_t const sb = static_cast<size_t>(b.u.arr->size);
    if (sa > max_buf || sb > max_buf - sa) {
      err = "resulting buffer exceeds maximum size";
      return false;
    }
    for (int i = 0; i < b.u.arr->size; i++) {
      if (!ctx.tick(err)) return false;
      const svalue_t& el = b.u.arr->item[i];
      if (el.type != T_NUMBER || el.u.number < 0 || el.u.number > 255) {
        err = "buffer + array requires integers in 0..255";
        return false;
      }
    }
    if (!ctx.charge_alloc(sizeof(buffer_t) + sa + sb, err)) return false;
    buffer_t* nbuf = allocate_buffer(static_cast<LPC_INT>(sa + sb));
    if (sa > 0) memcpy(nbuf->item, a.u.buf->item, sa);
    for (size_t i = 0; i < sb; i++) {
      nbuf->item[sa + i] = static_cast<unsigned char>(b.u.arr->item[i].u.number);
    }
    out = EvalValue::take_buffer(nbuf);
    return true;
  }
  err = "invalid right operand for buffer +";
  return false;
}

bool eval_binary(const ExprNode& node, EvalCtx& ctx, EvalValue& out, std::string& err) {
  EvalValue lv;
  if (!eval_child(node.lhs, ctx, lv, err)) return false;

  // Short-circuit operators do NOT evaluate RHS when short-circuited.
  if (node.op == TokKind::kLOr) {
    if (eval_is_truthy(lv.sv())) {
      out = std::move(lv);
      return true;
    }
    return eval_child(node.rhs, ctx, out, err);
  }
  if (node.op == TokKind::kLAnd) {
    if (!eval_is_truthy(lv.sv())) {
      out = std::move(lv);
      return true;
    }
    return eval_child(node.rhs, ctx, out, err);
  }
  if (node.op == TokKind::kNullish) {
    if (!eval_is_undefined(lv.sv())) {
      out = std::move(lv);
      return true;
    }
    return eval_child(node.rhs, ctx, out, err);
  }

  EvalValue rv;
  if (!eval_child(node.rhs, ctx, rv, err)) return false;
  const svalue_t& a = lv.sv();
  const svalue_t& b = rv.sv();

  if (node.op == TokKind::kEq || node.op == TokKind::kNe) {
    bool eq = false;
    if (!compare_values_eq(a, b, ctx, eq, err)) return false;
    out = EvalValue::number((node.op == TokKind::kEq) ? (eq ? 1 : 0) : (eq ? 0 : 1));
    return true;
  }
  if (node.op == TokKind::kLt || node.op == TokKind::kLe || node.op == TokKind::kGt ||
      node.op == TokKind::kGe) {
    bool res = false;
    if (!compare_values_rel(a, b, node.op, ctx, res, err)) return false;
    out = EvalValue::number(res ? 1 : 0);
    return true;
  }
  if (a.type == T_ARRAY && b.type == T_ARRAY) {
    return eval_array_binary(node.op, a.u.arr, b.u.arr, ctx, out, err);
  }
  if (node.op == TokKind::kPlus && a.type == T_MAPPING && b.type == T_MAPPING) {
    if (!a.u.map || !b.u.map) {
      err = "null mapping";
      return false;
    }
    size_t const max_map = max_allowed_mapping_size();
    size_t const est = static_cast<size_t>(MAP_COUNT(a.u.map)) + MAP_COUNT(b.u.map);
    if (!ctx.charge_alloc(sizeof(mapping_t), err)) return false;
    EvalValue mres =
        EvalValue::take_mapping(allocate_mapping(static_cast<int>(std::min(est, max_map))));
    for (const mapping_t* src : {a.u.map, b.u.map}) {
      size_t const total = MAP_COUNT(src);
      size_t seen = 0;
      for (unsigned int bkt = 0; bkt <= src->table_size && seen < total; bkt++) {
        if ((bkt & 63u) == 0 && !ctx.tick(err)) return false;
        for (mapping_node_t* n = src->table[bkt]; n; n = n->next) {
          if (!ctx.tick(err)) return false;
          if (!insert_into_mapping_safe(mres.sv().u.map, &n->values[0], &n->values[1], max_map,
                                        ctx, err)) {
            return false;
          }
          seen++;
          if (seen >= total) break;
        }
      }
    }
    out = std::move(mres);
    return true;
  }
  if (node.op == TokKind::kPlus && a.type == T_BUFFER) {
    return eval_buffer_plus(a, b, ctx, out, err);
  }
  if (node.op == TokKind::kPlus && (a.type == T_STRING || b.type == T_STRING)) {
    return eval_string_concat(a, b, ctx, out, err);
  }

  if (node.op == TokKind::kBitAnd || node.op == TokKind::kBitOr || node.op == TokKind::kBitXor ||
      node.op == TokKind::kShl || node.op == TokKind::kShr) {
    if (a.type != T_NUMBER || b.type != T_NUMBER) {
      err = "bitwise and shift operators require integer operands";
      return false;
    }
    uint64_t const ua = static_cast<uint64_t>(a.u.number);
    uint64_t const ub = static_cast<uint64_t>(b.u.number);
    if (node.op == TokKind::kBitAnd) {
      out = EvalValue::number(static_cast<LPC_INT>(ua & ub));
      return true;
    }
    if (node.op == TokKind::kBitOr) {
      out = EvalValue::number(static_cast<LPC_INT>(ua | ub));
      return true;
    }
    if (node.op == TokKind::kBitXor) {
      out = EvalValue::number(static_cast<LPC_INT>(ua ^ ub));
      return true;
    }
    if (b.u.number < 0 || b.u.number >= 64) {
      err = "shift count out of range (expected 0..63)";
      return false;
    }
    uint32_t const sh = static_cast<uint32_t>(b.u.number);
    if (node.op == TokKind::kShl) {
      out = EvalValue::number(static_cast<LPC_INT>(ua << sh));
    } else {
      uint64_t const res =
          (a.u.number < 0 && sh > 0) ? ((ua >> sh) | (~uint64_t{0} << (64u - sh))) : (ua >> sh);
      out = EvalValue::number(static_cast<LPC_INT>(res));
    }
    return true;
  }

  if (a.type == T_NUMBER && b.type == T_NUMBER) {
    uint64_t const ua = static_cast<uint64_t>(a.u.number);
    uint64_t const ub = static_cast<uint64_t>(b.u.number);
    switch (node.op) {
      case TokKind::kPlus:
        out = EvalValue::number(static_cast<LPC_INT>(ua + ub));
        return true;
      case TokKind::kMinus:
        out = EvalValue::number(static_cast<LPC_INT>(ua - ub));
        return true;
      case TokKind::kMul:
        out = EvalValue::number(static_cast<LPC_INT>(ua * ub));
        return true;
      case TokKind::kDiv:
        if (b.u.number == 0) {
          err = "division by zero";
          return false;
        }
        if (a.u.number == std::numeric_limits<LPC_INT>::min() && b.u.number == -1) {
          err = "integer division overflow (INT64_MIN / -1)";
          return false;
        }
        out = EvalValue::number(a.u.number / b.u.number);
        return true;
      case TokKind::kMod:
        if (b.u.number == 0) {
          err = "modulo by zero";
          return false;
        }
        out = EvalValue::number((b.u.number == -1) ? 0 : (a.u.number % b.u.number));
        return true;
      default:
        err = "unsupported binary operator";
        return false;
    }
  }

  if ((a.type == T_NUMBER || a.type == T_REAL) && (b.type == T_NUMBER || b.type == T_REAL)) {
    LPC_FLOAT const fa = (a.type == T_REAL) ? a.u.real : static_cast<LPC_FLOAT>(a.u.number);
    LPC_FLOAT const fb = (b.type == T_REAL) ? b.u.real : static_cast<LPC_FLOAT>(b.u.number);
    LPC_FLOAT fres = 0.0;
    switch (node.op) {
      case TokKind::kPlus:
        fres = fa + fb;
        break;
      case TokKind::kMinus:
        fres = fa - fb;
        break;
      case TokKind::kMul:
        fres = fa * fb;
        break;
      case TokKind::kDiv:
        if (fb == 0.0) {
          err = "floating-point division by zero";
          return false;
        }
        fres = fa / fb;
        break;
      case TokKind::kMod:
        err = "modulo '%' requires integer operands";
        return false;
      default:
        err = "unsupported binary operator";
        return false;
    }
    if (!std::isfinite(fres)) {
      err = "floating-point result is not finite";
      return false;
    }
    out = EvalValue::real(fres);
    return true;
  }

  err = "incompatible operand types for operator";
  return false;
}

bool eval_node(const ExprNode& node, EvalCtx& ctx, EvalValue& out, std::string& err) {
  EvalCtx::DepthGuard dg(ctx.depth, err);
  if (!dg.ok || !ctx.tick(err)) return false;

  switch (node.kind) {
    case ExprNode::Kind::kInt:
      out = EvalValue::number(node.ival);
      return true;
    case ExprNode::Kind::kFloat:
      out = EvalValue::real(node.fval);
      return true;
    case ExprNode::Kind::kString:
      return make_eval_string(node.text, ctx, out, err);
    case ExprNode::Kind::kIdent: {
      if (!ctx.frame) {
        err = "unknown variable: " + node.text + " (no active frame)";
        return false;
      }
      if (svalue_t* loc = resolve_frame_local(*ctx.frame, node.text)) {
        out = EvalValue::copy_from(loc);
        return true;
      }
      if (ctx.frame->ob) {
        if (svalue_t* glob = resolve_global_var_ptr(ctx.frame->ob, node.text, nullptr,
                                                    ctx.frame->prog, ctx.frame->var_offset)) {
          if (!is_plain_lpc_value(glob->type)) {
            err = "internal slot cannot be read directly: " + node.text;
            return false;
          }
          out = EvalValue::copy_from(glob);
          return true;
        }
      }
      err = "unknown variable: " + node.text;
      return false;
    }
    case ExprNode::Kind::kArrayLit: {
      std::vector<EvalValue> items;
      items.reserve(node.elems.size());
      for (const auto& el : node.elems) {
        EvalValue ev;
        if (!eval_child(el, ctx, ev, err)) return false;
        items.push_back(std::move(ev));
      }
      return make_array_from_svalues(items, ctx, out, err);
    }
    case ExprNode::Kind::kMapLit: {
      if (node.elems.size() != node.map_vals.size()) {
        err = "invalid AST node";
        return false;
      }
      size_t const max_map = max_allowed_mapping_size();
      if (node.elems.size() > max_map) {
        err = "mapping literal exceeds maximum size";
        return false;
      }
      if (!ctx.charge_alloc(sizeof(mapping_t), err)) return false;
      EvalValue mres = EvalValue::take_mapping(allocate_mapping(static_cast<int>(node.elems.size())));
      for (size_t i = 0; i < node.elems.size(); i++) {
        EvalValue k;
        if (!eval_child(node.elems[i], ctx, k, err)) return false;
        EvalValue v;
        if (!eval_child(node.map_vals[i], ctx, v, err)) return false;
        if (!insert_into_mapping_safe(mres.sv().u.map, &k.sv(), &v.sv(), max_map, ctx, err)) {
          return false;
        }
      }
      out = std::move(mres);
      return true;
    }
    case ExprNode::Kind::kCall: {
      std::vector<EvalValue> argv;
      argv.reserve(node.elems.size());
      for (const auto& a : node.elems) {
        EvalValue v;
        if (!eval_child(a, ctx, v, err)) return false;
        argv.push_back(std::move(v));
      }
      return eval_builtin(node.text, argv, ctx, out, err);
    }
    case ExprNode::Kind::kIndex:
    case ExprNode::Kind::kRIndex: {
      EvalValue base;
      if (!eval_child(node.lhs, ctx, base, err)) return false;
      EvalValue idx;
      if (!eval_child(node.rhs, ctx, idx, err)) return false;
      bool const from_end = (node.kind == ExprNode::Kind::kRIndex);
      if (base.sv().type == T_MAPPING && base.sv().u.map && !from_end) {
        if (idx.sv().type == T_STRING) {
          if (!idx.sv().u.string) {
            out = EvalValue::undefined();
            return true;
          }
          if (idx.sv().subtype != STRING_SHARED &&
              !check_string_scan_budget(idx.sv(), ctx, err, 4096)) {
            return false;
          }
        }
        svalue_t* v = find_in_mapping(base.sv().u.map, idx.sv());
        out = (v == &const0u) ? EvalValue::undefined() : EvalValue::copy_from(v);
        return true;
      }
      if (idx.sv().type != T_NUMBER) {
        err = "index must be an integer";
        return false;
      }
      return eval_index(base.sv(), idx.sv().u.number, from_end, ctx, out, err);
    }
    case ExprNode::Kind::kSlice: {
      EvalValue base;
      if (!eval_child(node.lhs, ctx, base, err)) return false;
      EvalValue lo;
      if (node.rhs && !eval_node(*node.rhs, ctx, lo, err)) return false;
      EvalValue hi;
      if (node.extra && !eval_node(*node.extra, ctx, hi, err)) return false;
      return eval_slice(node, base.sv(), lo, hi, ctx, out, err);
    }
    case ExprNode::Kind::kMemberDot: {
      EvalValue base;
      if (!eval_child(node.lhs, ctx, base, err)) return false;
      if (base.sv().type != T_MAPPING || !base.sv().u.map) {
        err = "member '.' lookup requires a mapping";
        return false;
      }
      svalue_t* v = find_string_in_mapping(base.sv().u.map, node.text.c_str());
      out = (v == &const0u) ? EvalValue::undefined() : EvalValue::copy_from(v);
      return true;
    }
    case ExprNode::Kind::kMemberArrow: {
      EvalValue base;
      if (!eval_child(node.lhs, ctx, base, err)) return false;
      const svalue_t& sv = base.sv();
      if (sv.type == T_CLASS) {
        err = "class member access via -> is not supported (class metadata has no runtime field names; use [index])";
        return false;
      }
      if (sv.type != T_OBJECT || !sv.u.ob || (sv.u.ob->flags & O_DESTRUCTED)) {
        err = "-> lookup requires a live object";
        return false;
      }
      std::string gerr;
      svalue_t* v = resolve_global_var_ptr(sv.u.ob, node.text, &gerr);
      if (!v) {
        err = std::move(gerr);
        return false;
      }
      if (!is_plain_lpc_value(v->type)) {
        err = "internal slot cannot be read directly: " + node.text;
        return false;
      }
      out = EvalValue::copy_from(v);
      return true;
    }
    case ExprNode::Kind::kUnary:
      return eval_unary(node, ctx, out, err);
    case ExprNode::Kind::kCast:
      return eval_cast(node, ctx, out, err);
    case ExprNode::Kind::kTernary: {
      EvalValue cond;
      if (!eval_child(node.lhs, ctx, cond, err)) return false;
      return eval_child(eval_is_truthy(cond.sv()) ? node.rhs : node.extra, ctx, out, err);
    }
    case ExprNode::Kind::kBinary:
      return eval_binary(node, ctx, out, err);
  }
  err = "invalid AST node";
  return false;
}

}  // namespace

// ---------------------------------------------------------------------------
// EvalValue Methods & Public Evaluator Entry Points
// ---------------------------------------------------------------------------

void EvalValue::reset() noexcept {
  if (sv_.type != T_NUMBER && sv_.type != T_REAL) {
    try {
      free_svalue(&sv_, "dbg eval");
    } catch (...) {
    }
  }
  sv_ = const0;
}

EvalValue EvalValue::number(LPC_INT n) {
  EvalValue v;
  v.sv_.type = T_NUMBER;
  v.sv_.subtype = 0;
  v.sv_.u.number = n;
  return v;
}

EvalValue EvalValue::undefined() {
  EvalValue v;
  v.sv_ = const0u;
  return v;
}

EvalValue EvalValue::real(LPC_FLOAT d) {
  EvalValue v;
  v.sv_.type = T_REAL;
  v.sv_.subtype = 0;
  v.sv_.u.real = d;
  return v;
}

EvalValue EvalValue::copy_from(const svalue_t* src) {
  if (!src || !is_plain_lpc_value(src->type)) {
    return undefined();
  }
  if (src->type == T_OBJECT && (!src->u.ob || (src->u.ob->flags & O_DESTRUCTED))) {
    return undefined();
  }
  EvalValue v;
  assign_svalue_no_free(&v.sv_, const_cast<svalue_t*>(src));
  return v;
}

EvalValue EvalValue::from_string(std::string_view s) {
  EvalValue v;
  size_t const len = std::min(s.size(), max_allowed_string_bytes());
  char* buf = new_string(len, "dbg eval");
  if (len > 0) memcpy(buf, s.data(), len);
  buf[len] = '\0';
  v.sv_.type = T_STRING;
  v.sv_.subtype = STRING_MALLOC;
  v.sv_.u.string = buf;
  return v;
}

EvalValue EvalValue::take_malloced_string(char* buf) {
  if (!buf) return from_string({});
  EvalValue v;
  v.sv_.type = T_STRING;
  v.sv_.subtype = STRING_MALLOC;
  v.sv_.u.string = buf;
  return v;
}

EvalValue EvalValue::from_object(object_t* ob) {
  if (!ob || (ob->flags & O_DESTRUCTED)) {
    return number(0);
  }
  EvalValue v;
  v.sv_.type = T_OBJECT;
  v.sv_.subtype = 0;
  v.sv_.u.ob = ob;
  add_ref(ob, "dbg eval");
  return v;
}

EvalValue EvalValue::take_array(array_t* a) {
  if (!a) {
    a = allocate_empty_array(0);
  }
  if (a == &the_null_array) {
    a->ref++;
  }
  EvalValue v;
  v.sv_.type = T_ARRAY;
  v.sv_.subtype = 0;
  v.sv_.u.arr = a;
  return v;
}

EvalValue EvalValue::take_mapping(mapping_t* m) {
  EvalValue v;
  v.sv_.type = T_MAPPING;
  v.sv_.subtype = 0;
  v.sv_.u.map = m;
  return v;
}

EvalValue EvalValue::take_buffer(buffer_t* b) {
  EvalValue v;
  v.sv_.type = T_BUFFER;
  v.sv_.subtype = 0;
  v.sv_.u.buf = b;
  return v;
}

bool eval_is_truthy(const svalue_t& sv) {
  return !((sv.type == T_NUMBER && sv.u.number == 0) ||
           (sv.type == T_REAL && sv.u.real == 0.0));
}

bool eval_is_undefined(const svalue_t& sv) {
  return sv.type == T_NUMBER && sv.u.number == 0 && (sv.subtype & T_UNDEFINED) != 0;
}

bool parse_expr(std::string_view src, std::shared_ptr<const ExprNode>& out, std::string& err) {
  out.reset();
  if (src.size() > kMaxExprBytes) {
    err = "expression exceeds maximum length";
    return false;
  }
  if (src.find('\0') != std::string_view::npos) {
    err = "NUL byte in expression";
    return false;
  }
  Parser p(src, 0, false);
  return p.parse_root(out, err);
}

bool eval_expr_ast(const ExprNode& ast, const FrameRegs* frame, EvalValue& out, std::string& err) {
  EvalCtx ctx;
  ctx.frame = frame;
  return eval_node(ast, ctx, out, err);
}

bool eval_expr_text(std::string_view src, const FrameRegs* frame, EvalValue& out, std::string& err) {
  std::shared_ptr<const ExprNode> ast;
  if (!parse_expr(src, ast, err) || !ast) return false;
  return eval_expr_ast(*ast, frame, out, err);
}

bool parse_log_message(std::string_view tmpl, std::vector<LogPart>& out, std::string& err) {
  out.clear();
  if (tmpl.size() > kMaxLogMessageBytes) {
    err = "logMessage exceeds maximum length";
    return false;
  }
  if (tmpl.find('\0') != std::string_view::npos) {
    err = "NUL byte in logMessage";
    return false;
  }

  std::string lit;
  auto flush_lit = [&]() -> bool {
    if (lit.empty()) return true;
    if (out.size() >= kMaxLogParts) {
      err = "logMessage has too many segments";
      return false;
    }
    LogPart part;
    part.is_expr = false;
    part.literal = std::move(lit);
    lit.clear();
    out.push_back(std::move(part));
    return true;
  };

  size_t i = 0;
  while (i < tmpl.size()) {
    char const c = tmpl[i];
    if (c == '{') {
      if (i + 1 < tmpl.size() && tmpl[i + 1] == '{') {
        lit.push_back('{');
        i += 2;
        continue;
      }
      if (!flush_lit()) return false;
      i++;  // consume '{'
      Parser p(tmpl, i, /*stop_at_rbrace=*/true);
      std::shared_ptr<const ExprNode> ast;
      if (!p.parse_root(ast, err)) {
        return false;
      }
      size_t const end_pos = p.end_pos();
      if (end_pos >= tmpl.size() || tmpl[end_pos] != '}') {
        err = "unclosed '{' in logMessage (use '{{' for a literal brace)";
        return false;
      }
      if (out.size() >= kMaxLogParts) {
        err = "logMessage has too many segments";
        return false;
      }
      LogPart part;
      part.is_expr = true;
      part.expr = std::move(ast);
      out.push_back(std::move(part));
      i = end_pos + 1;  // consume '}'
      continue;
    }
    if (c == '}') {
      if (i + 1 < tmpl.size() && tmpl[i + 1] == '}') {
        lit.push_back('}');
        i += 2;
        continue;
      }
      err = "unmatched '}' in logMessage (use '}}' for a literal brace)";
      return false;
    }
    lit.push_back(c);
    i++;
  }
  return flush_lit();
}

std::string format_log_message(const std::vector<LogPart>& parts, const FrameRegs* frame) {
  constexpr size_t kMaxFormattedBytes = 4096;
  constexpr size_t kMaxStringArgBytes = 512;
  constexpr std::string_view kEllipsis = "…";
  auto utf8_safe_prefix = [](std::string_view sv, size_t max_bytes) -> size_t {
    if (max_bytes >= sv.size()) return sv.size();
    size_t n = max_bytes;
    while (n > 0 && (static_cast<unsigned char>(sv[n]) & 0xC0u) == 0x80u) {
      n--;
    }
    return n;
  };
  std::string out;
  bool truncated = false;
  auto append_capped = [&](std::string_view sv, size_t max_piece) {
    if (truncated || out.size() >= kMaxFormattedBytes) return;
    size_t const rem = kMaxFormattedBytes - out.size();
    size_t const limit = std::min(rem, max_piece);
    if (sv.size() <= limit) {
      out.append(sv.data(), sv.size());
      return;
    }
    if (sv.size() > rem) {
      truncated = true;
    }
    if (rem < kEllipsis.size()) {
      truncated = true;
      return;
    }
    size_t const text_budget = std::min(max_piece, rem - kEllipsis.size());
    out.append(sv.data(), utf8_safe_prefix(sv, text_budget));
    out.append(kEllipsis.data(), kEllipsis.size());
  };

  EvalCtx shared_ctx;
  shared_ctx.frame = frame;
  for (const auto& part : parts) {
    if (truncated || out.size() >= kMaxFormattedBytes) break;
    if (!part.is_expr) {
      append_capped(part.literal, kMaxFormattedBytes);
      continue;
    }
    if (!part.expr) continue;
    EvalValue val;
    std::string err;
    shared_ctx.depth = 0;
    if (!eval_node(*part.expr, shared_ctx, val, err)) {
      append_capped("<error: " + err + ">", kMaxFormattedBytes);
      continue;
    }
    const svalue_t& sv = val.sv();
    if (sv.type == T_STRING && sv.u.string) {
      append_capped(svalue_str_view(sv), kMaxStringArgBytes);
    } else {
      append_capped(preview_svalue(&sv), kMaxFormattedBytes);
    }
  }
  return out;
}

}  // namespace dbg

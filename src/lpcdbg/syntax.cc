#include "lpcdbg/syntax.h"

#include <algorithm>
#include <array>
#include <string_view>
#include <utility>

namespace lpcdbg {

namespace {

using WordEntry = std::pair<std::string_view, TokenKind>;

// Sorted ASCII lookup table of LPC keywords, storage classes, and primitive types.
constexpr std::array<WordEntry, 42> kWordTable = {{
    {"acatch", TokenKind::Keyword},
    {"async", TokenKind::Keyword},
    {"await", TokenKind::Keyword},
    {"break", TokenKind::Keyword},
    {"buffer", TokenKind::Type},
    {"case", TokenKind::Keyword},
    {"catch", TokenKind::Keyword},
    {"class", TokenKind::Keyword},
    {"continue", TokenKind::Keyword},
    {"default", TokenKind::Keyword},
    {"defer", TokenKind::Keyword},
    {"do", TokenKind::Keyword},
    {"efun", TokenKind::Type},
    {"else", TokenKind::Keyword},
    {"float", TokenKind::Type},
    {"for", TokenKind::Keyword},
    {"foreach", TokenKind::Keyword},
    {"function", TokenKind::Type},
    {"if", TokenKind::Keyword},
    {"in", TokenKind::Keyword},
    {"inherit", TokenKind::Keyword},
    {"int", TokenKind::Type},
    {"mapping", TokenKind::Type},
    {"mixed", TokenKind::Type},
    {"new", TokenKind::Keyword},
    {"nomask", TokenKind::Type},
    {"nosave", TokenKind::Type},
    {"object", TokenKind::Type},
    {"private", TokenKind::Type},
    {"promise", TokenKind::Type},
    {"protected", TokenKind::Type},
    {"public", TokenKind::Type},
    {"return", TokenKind::Keyword},
    {"sizeof", TokenKind::Keyword},
    {"static", TokenKind::Type},
    {"string", TokenKind::Type},
    {"struct", TokenKind::Keyword},
    {"switch", TokenKind::Keyword},
    {"typeof", TokenKind::Keyword},
    {"varargs", TokenKind::Type},
    {"void", TokenKind::Type},
    {"while", TokenKind::Keyword},
}};

bool is_ascii_alpha(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool is_ascii_digit(unsigned char c) { return c >= '0' && c <= '9'; }

bool is_ascii_xdigit(unsigned char c) {
  return is_ascii_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

bool is_ident_start(unsigned char c) { return is_ascii_alpha(c) || c == '_'; }

bool is_ident_char(unsigned char c) {
  return is_ascii_alpha(c) || is_ascii_digit(c) || c == '_';
}

bool is_operator_char(unsigned char c) {
  return !is_ident_char(c) && c != ' ' && c != '\t' && c != '"' && c != '\'' && c != '/' &&
         c != '.';
}

TokenKind lookup_word(std::string_view word, bool& matched) {
  auto it = std::lower_bound(
      kWordTable.begin(), kWordTable.end(), word,
      [](const WordEntry& e, std::string_view w) { return e.first < w; });
  if (it != kWordTable.end() && it->first == word) {
    matched = true;
    return it->second;
  }
  matched = false;
  return TokenKind::Plain;
}

void push_span(std::vector<StyledSpan>& row, size_t start, size_t len, TokenKind kind) {
  if (len == 0) return;
  uint32_t ustart = static_cast<uint32_t>(start);
  uint32_t ulen = static_cast<uint32_t>(len);
  if (!row.empty() && row.back().kind == kind && row.back().offset + row.back().len == ustart) {
    row.back().len += ulen;
  } else {
    row.push_back({ustart, ulen, kind});
  }
}

}  // namespace

std::vector<StyledSpan> highlight_lpc_line(std::string_view line, bool& in_block_comment) {
  std::vector<StyledSpan> spans;
  size_t i = 0;
  size_t n = line.size();
  if (n == 0) {
    return spans;
  }

  if (!in_block_comment) {
    size_t ws = 0;
    while (ws < n && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
    if (ws < n && line[ws] == '#') {
      if (ws > 0) push_span(spans, 0, ws, TokenKind::Plain);
      push_span(spans, ws, n - ws, TokenKind::Preproc);
      return spans;
    }
  }

  spans.reserve(std::min<size_t>(n / 4 + 4, 64));

  while (i < n) {
    if (in_block_comment) {
      size_t end = line.find("*/", i);
      if (end == std::string_view::npos) {
        push_span(spans, i, n - i, TokenKind::Comment);
        return spans;
      }
      push_span(spans, i, (end + 2) - i, TokenKind::Comment);
      in_block_comment = false;
      i = end + 2;
      continue;
    }

    unsigned char uc = static_cast<unsigned char>(line[i]);
    if (line[i] == '/' && i + 1 < n && line[i + 1] == '/') {
      push_span(spans, i, n - i, TokenKind::Comment);
      break;
    }
    if (line[i] == '/' && i + 1 < n && line[i + 1] == '*') {
      in_block_comment = true;
      size_t start = i;
      i += 2;
      size_t end = line.find("*/", i);
      if (end == std::string_view::npos) {
        push_span(spans, start, n - start, TokenKind::Comment);
        break;
      }
      push_span(spans, start, (end + 2) - start, TokenKind::Comment);
      in_block_comment = false;
      i = end + 2;
      continue;
    }

    if (line[i] == '"' || line[i] == '\'') {
      char quote = line[i];
      size_t start = i++;
      while (i < n) {
        if (line[i] == '\\' && i + 1 < n) {
          i += 2;
          continue;
        }
        if (line[i] == quote) {
          ++i;
          break;
        }
        ++i;
      }
      push_span(spans, start, i - start, TokenKind::String);
      continue;
    }

    if (line[i] == '.' && i + 1 < n && line[i + 1] == '.') {
      size_t start = i;
      while (i < n && line[i] == '.') ++i;
      push_span(spans, start, i - start, TokenKind::Operator);
      continue;
    }

    if (is_ascii_digit(uc) ||
        (line[i] == '.' && i + 1 < n && is_ascii_digit(static_cast<unsigned char>(line[i + 1])))) {
      size_t start = i++;
      if (line[start] == '0' && i < n && (line[i] == 'x' || line[i] == 'X')) {
        ++i;
        while (i < n && is_ascii_xdigit(static_cast<unsigned char>(line[i]))) ++i;
      } else {
        bool seen_dot = (line[start] == '.');
        bool seen_exp = false;
        while (i < n) {
          unsigned char dc = static_cast<unsigned char>(line[i]);
          if (is_ascii_digit(dc)) {
            ++i;
          } else if (line[i] == '.' && !seen_dot && !seen_exp &&
                     !(i + 1 < n && line[i + 1] == '.')) {
            seen_dot = true;
            ++i;
          } else if ((line[i] == 'e' || line[i] == 'E') && !seen_exp) {
            seen_exp = true;
            ++i;
            if (i < n && (line[i] == '+' || line[i] == '-')) {
              ++i;
            }
          } else {
            break;
          }
        }
      }
      push_span(spans, start, i - start, TokenKind::Number);
      continue;
    }

    if (is_ident_start(uc)) {
      size_t start = i++;
      while (i < n && is_ident_char(static_cast<unsigned char>(line[i]))) ++i;
      std::string_view word = line.substr(start, i - start);
      bool matched = false;
      TokenKind kind = lookup_word(word, matched);
      if (!matched) {
        size_t j = i;
        while (j < n && (line[j] == ' ' || line[j] == '\t')) ++j;
        if (j < n && line[j] == '(') {
          kind = TokenKind::Function;
        }
      }
      push_span(spans, start, i - start, kind);
      continue;
    }

    if (line[i] == ' ' || line[i] == '\t') {
      size_t start = i++;
      while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
      push_span(spans, start, i - start, TokenKind::Plain);
      continue;
    }

    if (is_operator_char(uc)) {
      size_t start = i++;
      while (i < n && is_operator_char(static_cast<unsigned char>(line[i]))) ++i;
      push_span(spans, start, i - start, TokenKind::Operator);
      continue;
    }

    push_span(spans, i, 1, TokenKind::Operator);
    ++i;
  }
  return spans;
}

std::vector<std::vector<StyledSpan>> highlight_lpc_lines(const std::vector<std::string>& lines) {
  std::vector<std::vector<StyledSpan>> out;
  out.reserve(lines.size());
  bool in_block_comment = false;
  for (const auto& line : lines) {
    out.push_back(highlight_lpc_line(line, in_block_comment));
  }
  return out;
}

}  // namespace lpcdbg

#include "lpcdbg/syntax.h"

#include <cctype>
#include <string_view>
#include <unordered_set>

namespace lpcdbg {

namespace {

const std::unordered_set<std::string_view>& keyword_set() {
  static const std::unordered_set<std::string_view> kSet = {
      "async",   "await",   "acatch",  "return",  "if",     "else",    "for",
      "foreach", "while",   "do",      "switch",  "case",   "default", "break",
      "continue","inherit", "class",   "struct",  "defer",  "catch",   "new",
      "in",      "sizeof",  "typeof",
  };
  return kSet;
}

const std::unordered_set<std::string_view>& type_set() {
  static const std::unordered_set<std::string_view> kSet = {
      "int",     "string",  "mapping", "void",    "object", "mixed",     "float",
      "function","buffer",  "promise", "nosave",  "private","public",    "protected",
      "static",  "varargs", "nomask",  "efun",
  };
  return kSet;
}

bool is_ident_start(unsigned char c) { return std::isalpha(c) || c == '_'; }
bool is_ident_char(unsigned char c) { return std::isalnum(c) || c == '_'; }

void push_span(std::vector<StyledSpan>& row, std::string_view txt, TokenKind kind) {
  if (txt.empty()) return;
  if (!row.empty() && row.back().kind == kind) {
    row.back().text.append(txt.data(), txt.size());
  } else {
    row.push_back({std::string(txt), kind});
  }
}

std::vector<StyledSpan> tokenize_line(std::string_view line, bool& in_block_comment) {
  std::vector<StyledSpan> spans;
  size_t i = 0;
  size_t n = line.size();

  if (!in_block_comment) {
    size_t ws = 0;
    while (ws < n && (line[ws] == ' ' || line[ws] == '\t')) ++ws;
    if (ws < n && line[ws] == '#') {
      if (ws > 0) push_span(spans, line.substr(0, ws), TokenKind::Plain);
      push_span(spans, line.substr(ws), TokenKind::Preproc);
      return spans;
    }
  }

  while (i < n) {
    if (in_block_comment) {
      size_t end = line.find("*/", i);
      if (end == std::string_view::npos) {
        push_span(spans, line.substr(i), TokenKind::Comment);
        return spans;
      }
      push_span(spans, line.substr(i, (end + 2) - i), TokenKind::Comment);
      in_block_comment = false;
      i = end + 2;
      continue;
    }

    unsigned char uc = static_cast<unsigned char>(line[i]);
    if (line[i] == '/' && i + 1 < n && line[i + 1] == '/') {
      push_span(spans, line.substr(i), TokenKind::Comment);
      break;
    }
    if (line[i] == '/' && i + 1 < n && line[i + 1] == '*') {
      in_block_comment = true;
      size_t start = i;
      i += 2;
      size_t end = line.find("*/", i);
      if (end == std::string_view::npos) {
        push_span(spans, line.substr(start), TokenKind::Comment);
        break;
      }
      push_span(spans, line.substr(start, (end + 2) - start), TokenKind::Comment);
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
      push_span(spans, line.substr(start, i - start), TokenKind::String);
      continue;
    }

    if (std::isdigit(uc) ||
        (line[i] == '.' && i + 1 < n && std::isdigit(static_cast<unsigned char>(line[i + 1])))) {
      size_t start = i++;
      if (line[start] == '0' && i < n && (line[i] == 'x' || line[i] == 'X')) {
        ++i;
        while (i < n && std::isxdigit(static_cast<unsigned char>(line[i]))) ++i;
      } else {
        while (i < n &&
               (std::isdigit(static_cast<unsigned char>(line[i])) || line[i] == '.' ||
                line[i] == 'e' || line[i] == 'E')) {
          if ((line[i] == 'e' || line[i] == 'E') && i + 1 < n &&
              (line[i + 1] == '+' || line[i + 1] == '-')) {
            i += 2;
          } else {
            ++i;
          }
        }
      }
      push_span(spans, line.substr(start, i - start), TokenKind::Number);
      continue;
    }

    if (is_ident_start(uc)) {
      size_t start = i++;
      while (i < n && is_ident_char(static_cast<unsigned char>(line[i]))) ++i;
      std::string_view word = line.substr(start, i - start);
      TokenKind kind = TokenKind::Plain;
      if (keyword_set().count(word)) {
        kind = TokenKind::Keyword;
      } else if (type_set().count(word)) {
        kind = TokenKind::Type;
      } else {
        size_t j = i;
        while (j < n && (line[j] == ' ' || line[j] == '\t')) ++j;
        if (j < n && line[j] == '(') {
          kind = TokenKind::Function;
        }
      }
      push_span(spans, word, kind);
      continue;
    }

    if (line[i] == ' ' || line[i] == '\t') {
      size_t start = i++;
      while (i < n && (line[i] == ' ' || line[i] == '\t')) ++i;
      push_span(spans, line.substr(start, i - start), TokenKind::Plain);
      continue;
    }

    push_span(spans, line.substr(i, 1), TokenKind::Operator);
    ++i;
  }
  return spans;
}

}  // namespace

std::vector<std::vector<StyledSpan>> highlight_lpc_lines(const std::vector<std::string>& lines) {
  std::vector<std::vector<StyledSpan>> out;
  out.reserve(lines.size());
  bool in_block_comment = false;
  for (const auto& line : lines) {
    out.push_back(tokenize_line(line, in_block_comment));
  }
  return out;
}

}  // namespace lpcdbg

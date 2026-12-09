#pragma once

#include <string>
#include <vector>

namespace lpcdbg {

enum class TokenKind {
  Plain,
  Keyword,
  Type,
  String,
  Number,
  Comment,
  Preproc,
  Function,
  Operator,
};

struct StyledSpan {
  std::string text;
  TokenKind kind;
};

// Lightweight single-pass LPC syntax tokenizer supporting multiline /* ... */ comments.
std::vector<std::vector<StyledSpan>> highlight_lpc_lines(const std::vector<std::string>& lines);

}  // namespace lpcdbg

#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace lpcdbg {

enum class TokenKind : uint8_t {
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
  uint32_t offset = 0;
  uint32_t len = 0;
  TokenKind kind = TokenKind::Plain;
};

inline std::string_view span_text(std::string_view line, const StyledSpan& sp) {
  if (sp.offset >= line.size()) return {};
  return line.substr(sp.offset, std::min<size_t>(sp.len, line.size() - sp.offset));
}

// Highlight one LPC source line, updating `in_block_comment` across lines.
std::vector<StyledSpan> highlight_lpc_line(std::string_view line, bool& in_block_comment);

// Lightweight single-pass LPC syntax tokenizer supporting multiline /* ... */ comments.
std::vector<std::vector<StyledSpan>> highlight_lpc_lines(const std::vector<std::string>& lines);

}  // namespace lpcdbg

#include "lpcdbg/tui.h"

#include <event2/event.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iostream>
#include <mutex>
#include <sstream>
#include <thread>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#ifndef ENABLE_VIRTUAL_TERMINAL_PROCESSING
#define ENABLE_VIRTUAL_TERMINAL_PROCESSING 0x0004
#endif
#else
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/uio.h>
#include <termios.h>
#include <unistd.h>
#endif

namespace lpcdbg {

namespace {

constexpr size_t kMaxEditBufBytes = 16384;
constexpr size_t kMaxHistoryEntries = 1000;
constexpr size_t kMaxPipeLineBytes = 1024 * 1024;
constexpr int kMaxTuiCols = 1024;
constexpr int kMaxTuiRows = 512;

const char* token_sgr(TokenKind kind) {
  switch (kind) {
    case TokenKind::Keyword:
      return "\x1b[38;5;176;1m";
    case TokenKind::Type:
      return "\x1b[38;5;221m";
    case TokenKind::String:
      return "\x1b[38;5;114m";
    case TokenKind::Number:
      return "\x1b[38;5;216m";
    case TokenKind::Comment:
      return "\x1b[38;5;244m";
    case TokenKind::Preproc:
      return "\x1b[38;5;177m";
    case TokenKind::Function:
      return "\x1b[38;5;75m";
    case TokenKind::Operator:
      return "\x1b[38;5;248m";
    case TokenKind::Plain:
    default:
      return "\x1b[38;5;252m";
  }
}

const char* msg_sgr(MsgLevel level) {
  switch (level) {
    case MsgLevel::Prompt:
      return "\x1b[38;5;75;1m";
    case MsgLevel::Info:
      return "\x1b[38;5;117m";
    case MsgLevel::Success:
      return "\x1b[38;5;114;1m";
    case MsgLevel::Warn:
      return "\x1b[38;5;221;1m";
    case MsgLevel::Error:
      return "\x1b[38;5;203;1m";
    case MsgLevel::Accent:
      return "\x1b[38;5;176;1m";
    case MsgLevel::Normal:
    default:
      return "\x1b[38;5;252m";
  }
}

bool decode_utf8_strict(std::string_view sv, size_t& i, uint32_t& cp, size_t& seq_len) {
  unsigned char b0 = static_cast<unsigned char>(sv[i]);
  if (b0 < 0x80) {
    cp = b0;
    seq_len = 1;
    ++i;
    return true;
  }
  auto is_cont = [&](size_t idx) -> bool {
    return idx < sv.size() && (static_cast<unsigned char>(sv[idx]) & 0xC0) == 0x80;
  };
  if (b0 >= 0xC2 && b0 <= 0xDF && is_cont(i + 1)) {
    unsigned char b1 = static_cast<unsigned char>(sv[i + 1]);
    cp = (static_cast<uint32_t>(b0 & 0x1F) << 6) | static_cast<uint32_t>(b1 & 0x3F);
    seq_len = 2;
    i += 2;
    return true;
  }
  if (b0 >= 0xE0 && b0 <= 0xEF && is_cont(i + 1) && is_cont(i + 2)) {
    unsigned char b1 = static_cast<unsigned char>(sv[i + 1]);
    unsigned char b2 = static_cast<unsigned char>(sv[i + 2]);
    if ((b0 == 0xE0 && b1 < 0xA0) || (b0 == 0xED && b1 > 0x9F)) {
      ++i;
      seq_len = 1;
      return false;
    }
    cp = (static_cast<uint32_t>(b0 & 0x0F) << 12) | (static_cast<uint32_t>(b1 & 0x3F) << 6) |
         static_cast<uint32_t>(b2 & 0x3F);
    seq_len = 3;
    i += 3;
    return true;
  }
  if (b0 >= 0xF0 && b0 <= 0xF4 && is_cont(i + 1) && is_cont(i + 2) && is_cont(i + 3)) {
    unsigned char b1 = static_cast<unsigned char>(sv[i + 1]);
    unsigned char b2 = static_cast<unsigned char>(sv[i + 2]);
    unsigned char b3 = static_cast<unsigned char>(sv[i + 3]);
    if ((b0 == 0xF0 && b1 < 0x90) || (b0 == 0xF4 && b1 > 0x8F)) {
      ++i;
      seq_len = 1;
      return false;
    }
    cp = (static_cast<uint32_t>(b0 & 0x07) << 18) | (static_cast<uint32_t>(b1 & 0x3F) << 12) |
         (static_cast<uint32_t>(b2 & 0x3F) << 6) | static_cast<uint32_t>(b3 & 0x3F);
    seq_len = 4;
    i += 4;
    return true;
  }
  ++i;
  seq_len = 1;
  return false;
}

bool is_blocked_control_or_bidi(uint32_t cp) {
  return cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F) || cp == 0x200E || cp == 0x200F ||
         (cp >= 0x202A && cp <= 0x202E) || (cp >= 0x2066 && cp <= 0x2069);
}

int codepoint_width(uint32_t cp) {
  if ((cp >= 0x0300 && cp <= 0x036F) || (cp >= 0x1AB0 && cp <= 0x1AFF) ||
      (cp >= 0x1DC0 && cp <= 0x1DFF) || (cp >= 0x20D0 && cp <= 0x20FF) ||
      (cp >= 0xFE20 && cp <= 0xFE2F) || (cp >= 0x200B && cp <= 0x200D) ||
      (cp >= 0xFE00 && cp <= 0xFE0F) || cp == 0xFEFF) {
    return 0;
  }
  if (cp >= 0x1100 &&
      (cp <= 0x115F || cp == 0x2329 || cp == 0x232A ||
       (cp >= 0x2E80 && cp <= 0xA4CF && cp != 0x303F) || (cp >= 0xAC00 && cp <= 0xD7A3) ||
       (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFE10 && cp <= 0xFE19) ||
       (cp >= 0xFE30 && cp <= 0xFE6F) || (cp >= 0xFF00 && cp <= 0xFF60) ||
       (cp >= 0xFFE0 && cp <= 0xFFE6) || (cp >= 0x1F300 && cp <= 0x1FAFF) ||
       (cp >= 0x20000 && cp <= 0x3FFFD))) {
    return 2;
  }
  return 1;
}

void append_box_top(std::string& out, std::string_view title, int cols) {
  out += "\x1b[38;5;244m┌──";
  int used = 3;
  int max_title = std::max(0, cols - 4);
  int tcols = 0;
  append_sanitized_clipped(out, title, max_title, tcols);
  used += tcols;
  while (used < cols - 1) {
    out += "─";
    ++used;
  }
  out += "┐\x1b[0m";
}

void append_box_bottom(std::string& out, int cols) {
  out += "\x1b[38;5;244m└";
  for (int i = 1; i < cols - 1; ++i) out += "─";
  out += "┘\x1b[0m";
}

std::string short_fn(const std::string& name) {
  size_t sp = name.find(' ');
  return sp == std::string::npos ? name : name.substr(0, sp);
}

void write_row_prefix(std::string& out, int row_0) {
  char buf[32];
  int n = std::snprintf(buf, sizeof(buf), "\x1b[%d;1H\x1b[0m\x1b[K", row_0 + 1);
  if (n > 0) {
    out.append(buf, static_cast<size_t>(n));
  }
}

void render_source_pane(std::string& out, const DebugSession& session, int y0, int height,
                        int cols, int scroll_offset) {
  const CachedSource* src = session.current_source();
  std::string title = session.current_file().empty() ? "(no source loaded)" : session.current_file();
  write_row_prefix(out, y0);
  append_box_top(out, title, cols);

  int inner_h = std::max(1, height - 2);
  int inner_w = std::max(0, cols - 2);
  const FrameInfo* cur = session.current_frame();
  bool is_async = session.active_thread_id() != 1;
  std::string cur_bp_key =
      (session.is_paused() && cur && !cur->path.empty())
          ? DebugSession::canonical_bp_key(session.to_mudlib_path(cur->path))
          : std::string();
  bool cur_in_src = (src && !cur_bp_key.empty() && cur_bp_key == src->bp_key);
  int active_line = cur_in_src ? cur->line : 0;

  if (src) {
    src->ensure_highlighted();
  }

  int total_lines = src ? static_cast<int>(src->lines.size()) : 0;
  int focus = active_line > 0 ? std::clamp(active_line, 1, std::max(1, total_lines)) : 1;
  int start_line = 1;
  if (total_lines > inner_h) {
    int max_start = total_lines - inner_h + 1;
    long long raw_start = static_cast<long long>(focus) - (inner_h / 2) + scroll_offset;
    start_line = static_cast<int>(std::clamp<long long>(raw_start, 1, max_start));
  }

  // Filter line breakpoints belonging to the currently displayed source once per frame.
  std::vector<std::pair<int, bool>> src_bps;
  if (src && !src->bp_key.empty()) {
    for (const auto& bp : session.line_breakpoints()) {
      if (bp.bp_key == src->bp_key) {
        src_bps.emplace_back(bp.line, bp.verified);
      }
    }
  }

  for (int r = 0; r < inner_h; ++r) {
    write_row_prefix(out, y0 + 1 + r);
    out += "\x1b[38;5;244m│\x1b[0m";

    int lineno = start_line + r;
    if (!src) {
      if (r == inner_h / 2) {
        int u = 0;
        out += "\x1b[38;5;244m";
        append_sanitized_clipped(out, "  Run 'b /path.lpc:line', 'list /path.lpc', or 'objects'.",
                                 inner_w, u);
        if (u < inner_w) out.append(static_cast<size_t>(inner_w - u), ' ');
      } else {
        out.append(static_cast<size_t>(inner_w), ' ');
      }
      out += "\x1b[38;5;244m│\x1b[0m";
      continue;
    }

    if (lineno > total_lines) {
      out.append(static_cast<size_t>(inner_w), ' ');
      out += "\x1b[38;5;244m│\x1b[0m";
      continue;
    }

    bool is_cur = (active_line == lineno);
    int bp_state = 0;
    for (const auto& [bp_ln, verified] : src_bps) {
      if (bp_ln == lineno) {
        bp_state = verified ? 2 : 1;
        break;
      }
    }

    const char* row_bg = is_cur ? (is_async ? "\x1b[48;5;53m" : "\x1b[48;5;237m") : "";
    int used = 0;

    if (inner_w >= 8) {
      if (is_cur) out += row_bg;
      if (bp_state == 2) {
        out += "\x1b[38;5;203;1mB+\x1b[0m";
      } else if (bp_state == 1) {
        out += "\x1b[38;5;215;1mb-\x1b[0m";
      } else {
        out += "  ";
      }
      if (is_cur) out += row_bg;

      if (is_cur) {
        out += is_async ? "\x1b[38;5;177;1m>\x1b[0m" : "\x1b[38;5;226;1m>\x1b[0m";
        out += row_bg;
      } else {
        out += " ";
      }

      char num_buf[16];
      int num_len = std::snprintf(num_buf, sizeof(num_buf), "%3d ", lineno);
      if (num_len < 0) num_len = 0;
      if (is_cur) {
        out += "\x1b[38;5;255;1m";
      } else {
        out += "\x1b[38;5;242m";
      }
      int num_used = 0;
      append_sanitized_clipped(out, std::string_view(num_buf, static_cast<size_t>(num_len)),
                               std::max(0, inner_w - 3), num_used);
      used = 3 + num_used;

      if (is_cur && used < inner_w) {
        out += "\x1b[38;5;255;1m";
        out += row_bg;
      }
      const auto& line_str = src->lines[static_cast<size_t>(lineno - 1)];
      const auto& spans = src->highlights[static_cast<size_t>(lineno - 1)];
      for (const auto& sp : spans) {
        if (used >= inner_w) break;
        if (!is_cur) {
          out += token_sgr(sp.kind);
        }
        int su = 0;
        append_sanitized_clipped(out, span_text(line_str, sp), inner_w - used, su);
        used += su;
      }
    }

    if (used < inner_w) {
      out += is_cur ? row_bg : "\x1b[0m";
      out.append(static_cast<size_t>(inner_w - used), ' ');
    }
    out += "\x1b[0m\x1b[38;5;244m│\x1b[0m";
  }

  write_row_prefix(out, y0 + height - 1);
  append_box_bottom(out, cols);
}

void render_disasm_pane(std::string& out, const DebugSession& session, int y0, int height,
                        int cols) {
  write_row_prefix(out, y0);
  append_box_top(out, "Disassembly (LPC bytecode)", cols);

  int inner_h = std::max(1, height - 2);
  int inner_w = std::max(0, cols - 2);
  const FrameInfo* cur = session.current_frame();
  std::string cur_pc = cur ? cur->ip_ref : "";
  const auto& insns = session.disasm();

  int pc_idx = 0;
  for (size_t i = 0; i < insns.size(); ++i) {
    if (insns[i].address == cur_pc) {
      pc_idx = static_cast<int>(i);
      break;
    }
  }
  int start = 0;
  if (static_cast<int>(insns.size()) > inner_h) {
    start = std::clamp(pc_idx - inner_h / 2, 0, static_cast<int>(insns.size()) - inner_h);
  }

  for (int r = 0; r < inner_h; ++r) {
    write_row_prefix(out, y0 + 1 + r);
    out += "\x1b[38;5;244m│\x1b[0m";
    int idx = start + r;
    if (idx >= static_cast<int>(insns.size()) || !session.is_paused()) {
      if (r == inner_h / 2 && !session.is_paused()) {
        int u = 0;
        out += "\x1b[38;5;244m";
        append_sanitized_clipped(out, "  (pause VM to inspect disassembly)", inner_w, u);
        if (u < inner_w) out.append(static_cast<size_t>(inner_w - u), ' ');
      } else {
        out.append(static_cast<size_t>(inner_w), ' ');
      }
      out += "\x1b[38;5;244m│\x1b[0m";
      continue;
    }

    const auto& ins = insns[static_cast<size_t>(idx)];
    bool is_cur = (ins.address == cur_pc);
    std::string padded_bytes = ins.bytes;
    while (padded_bytes.size() < 11) padded_bytes.push_back(' ');

    std::string line_tag = ins.line > 0 ? (":" + std::to_string(ins.line)) : "";
    int tag_cols = static_cast<int>(line_tag.size());
    int left_budget = std::max(0, inner_w - (tag_cols > 0 ? tag_cols + 1 : 0));

    int used = 0;
    if (is_cur) {
      out += "\x1b[48;5;237m\x1b[38;5;226;1m";
      if (left_budget >= 2) {
        out += "> ";
        used = 2;
        int su = 0;
        std::string body_str = ins.address + "  [" + padded_bytes + "]  " + ins.instruction;
        out += "\x1b[38;5;255;1m\x1b[48;5;237m";
        append_sanitized_clipped(out, body_str, left_budget - 2, su);
        used += su;
      }
      if (used < inner_w - tag_cols) {
        out.append(static_cast<size_t>((inner_w - tag_cols) - used), ' ');
        used = inner_w - tag_cols;
      }
      if (tag_cols > 0 && inner_w >= tag_cols) {
        out += "\x1b[38;5;117;1m" + line_tag;
        used += tag_cols;
      }
    } else {
      std::string clipped;
      int su = 0;
      std::string row_str = "  " + ins.address + "  [" + padded_bytes + "]  " + ins.instruction;
      append_sanitized_clipped(clipped, row_str, left_budget, su);
      size_t bpos = clipped.find('[');
      size_t bend = (bpos != std::string::npos) ? clipped.find(']', bpos) : std::string::npos;
      if (bpos != std::string::npos && bend != std::string::npos) {
        out += "\x1b[38;5;110m" + clipped.substr(0, bpos);
        out += "\x1b[38;5;244m" + clipped.substr(bpos, bend - bpos + 1);
        out += "\x1b[38;5;252m" + clipped.substr(bend + 1);
      } else {
        out += "\x1b[38;5;252m" + clipped;
      }
      used = su;
      if (used < inner_w - tag_cols) {
        out.append(static_cast<size_t>((inner_w - tag_cols) - used), ' ');
        used = inner_w - tag_cols;
      }
      if (tag_cols > 0 && inner_w >= tag_cols) {
        out += "\x1b[38;5;117m" + line_tag;
        used += tag_cols;
      }
    }
    if (used < inner_w) {
      out.append(static_cast<size_t>(inner_w - used), ' ');
    }
    out += "\x1b[0m\x1b[38;5;244m│\x1b[0m";
  }

  write_row_prefix(out, y0 + height - 1);
  append_box_bottom(out, cols);
}

void render_status_bar(std::string& out, const DebugSession& session, int y, int cols) {
  write_row_prefix(out, y);
  std::string left = " fluffos-dap (" + session.options().host + ":" +
                     std::to_string(session.options().port) + ")  ";
  std::string right;
  if (session.is_detached()) {
    left += "Detached";
    right = "Detached ";
  } else if (session.is_paused() && session.current_frame()) {
    const auto* fr = session.current_frame();
    left += "Thread #" + std::to_string(session.active_thread_id()) + "  In: " +
            short_fn(fr->name) + "()  L" + std::to_string(fr->line);
    if (!fr->ip_ref.empty()) left += "  PC: " + fr->ip_ref;
    right = "Threads: " + std::to_string(session.threads().size()) + " ";
  } else {
    left += "Running (waiting for breakpoint / event)";
    right = "Threads: " + std::to_string(session.threads().size()) + " ";
  }

  out += "\x1b[48;5;24;38;5;255;1m";
  int lu = 0;
  int max_left = std::max(0, cols - static_cast<int>(right.size()) - 1);
  append_sanitized_clipped(out, left, max_left, lu);
  if (lu + static_cast<int>(right.size()) <= cols) {
    out.append(static_cast<size_t>(cols - lu - static_cast<int>(right.size())), ' ');
    out += sanitize_cli_text(right);
  } else if (lu < cols) {
    out.append(static_cast<size_t>(cols - lu), ' ');
  }
  out += "\x1b[0m";
}

void compute_layout_heights(LayoutMode mode, int rows, int& src_h, int& asm_h) {
  src_h = 0;
  asm_h = 0;
  if (mode == LayoutMode::None || rows < 12) return;
  if (mode == LayoutMode::Src) {
    src_h = std::max(6, rows - 14);
  } else if (mode == LayoutMode::Asm) {
    asm_h = std::max(6, rows - 14);
  } else if (rows >= 14) {
    src_h = std::clamp(rows / 3, 6, 12);
    asm_h = std::clamp(rows / 4, 5, 10);
  } else {
    src_h = rows - 6;
  }
}

void append_prompt_row(std::string& out, const std::string& input_buf, size_t cursor_pos,
                       int cols, int prompt_y) {
  write_row_prefix(out, prompt_y);
  const std::string prompt = "(lpcdbg) ";
  out += "\x1b[38;5;75;1m" + prompt + "\x1b[0m";

  int avail = std::max(1, cols - static_cast<int>(prompt.size()) - 1);
  size_t clamped_cur = std::min(cursor_pos, input_buf.size());

  // Compute display width up to cursor and advance view_start along UTF-8 boundaries.
  auto measure_cells = [](std::string_view sv) {
    int w = 0;
    size_t i = 0;
    while (i < sv.size()) {
      uint32_t cp = 0;
      size_t slen = 0;
      if (decode_utf8_strict(sv, i, cp, slen)) {
        w += is_blocked_control_or_bidi(cp) ? 1 : codepoint_width(cp);
      } else {
        ++w;
      }
    }
    return w;
  };

  size_t view_start = 0;
  while (measure_cells(std::string_view(input_buf).substr(view_start, clamped_cur - view_start)) >=
             avail &&
         view_start < clamped_cur) {
    uint32_t cp = 0;
    size_t slen = 0;
    decode_utf8_strict(input_buf, view_start, cp, slen);
  }

  int unused_u = 0;
  out += "\x1b[38;5;252m";
  append_sanitized_clipped(out, std::string_view(input_buf).substr(view_start), avail, unused_u);
  out += "\x1b[0m";

  int cur_cells =
      measure_cells(std::string_view(input_buf).substr(view_start, clamped_cur - view_start));
  int cursor_col = static_cast<int>(prompt.size()) + cur_cells + 1;
  char pos_buf[32];
  int pn = std::snprintf(pos_buf, sizeof(pos_buf), "\x1b[%d;%dH", prompt_y + 1, cursor_col);
  if (pn > 0) {
    out.append(pos_buf, static_cast<size_t>(pn));
  }
}

void write_stdout_all(const std::string& data) {
#ifdef _WIN32
  std::fwrite(data.data(), 1, data.size(), stdout);
  std::fflush(stdout);
#else
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::write(STDOUT_FILENO, data.data() + off, data.size() - off);
    if (n > 0) {
      off += static_cast<size_t>(n);
      continue;
    }
    if (n == 0) {
      break;
    }
    if (errno == EINTR) continue;
    if (errno == EAGAIN || errno == EWOULDBLOCK) {
      pollfd pfd{};
      pfd.fd = STDOUT_FILENO;
      pfd.events = POLLOUT;
      int prc = ::poll(&pfd, 1, 1000);
      if (prc > 0 && (pfd.revents & POLLOUT)) {
        continue;
      }
      if (prc < 0 && errno == EINTR) {
        continue;
      }
    }
    break;
  }
#endif
}

void print_cli_line(const OutputLine& ol, bool use_color, bool flush_now = false) {
  std::string clean = sanitize_cli_text(ol.text);
  if (use_color) {
    std::cout << msg_sgr(ol.level) << clean << "\x1b[0m\n";
  } else {
    std::cout << clean << "\n";
  }
  if (flush_now) {
    std::cout.flush();
  }
}

struct LineSinkResetGuard {
  DebugSession& session;
  ~LineSinkResetGuard() { session.set_line_sink({}); }
};

bool run_initial_commands(DebugSession& session, const std::vector<std::string>& initial_cmds,
                          const std::string& script_file, bool stop_on_error, bool& keep_going) {
  keep_going = true;
  auto run_one = [&](const std::string& cmd) -> bool {
    keep_going = session.execute_command(cmd);
    return session.last_command_ok();
  };

  for (const auto& cmd : initial_cmds) {
    bool ok = run_one(cmd);
    if (!ok && stop_on_error) return false;
    if (!keep_going) return true;
  }

  if (!script_file.empty()) {
    std::ifstream ifs(script_file);
    if (!ifs) {
      std::cerr << "lpcdbg: cannot open command file '" << sanitize_cli_text(script_file) << "'\n";
      return false;
    }
    std::string line;
    while (std::getline(ifs, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      size_t first_ns = line.find_first_not_of(" \t");
      if (first_ns == std::string::npos || line[first_ns] == '#') continue;
      bool ok = run_one(line.substr(first_ns));
      if (!ok && stop_on_error) return false;
      if (!keep_going) return true;
    }
  }
  return true;
}

#ifndef _WIN32

void get_terminal_size(int& cols, int& rows) {
  cols = 100;
  rows = 30;
  struct winsize ws {};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
    cols = std::min<int>(ws.ws_col, kMaxTuiCols);
    rows = std::min<int>(ws.ws_row, kMaxTuiRows);
  }
  cols = std::max(40, cols);
  rows = std::max(14, rows);
}

ssize_t read_fd_chunk(int fd, char* buf, size_t cap) {
  iovec iov{buf, cap};
  return ::readv(fd, &iov, 1);
}

class RawTerminalGuard {
 public:
  RawTerminalGuard() = default;
  ~RawTerminalGuard() { exit_raw(); }

  bool enter_raw(bool alt_screen) {
    if (raw_) return true;
    if (tcgetattr(STDIN_FILENO, &orig_) != 0) return false;
    termios raw = orig_;
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
    // Keep ISIG enabled so Ctrl-C works synchronously even during blocking waits,
    // while disabling SIGQUIT (`Ctrl-\`).
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
#ifdef VQUIT
    raw.c_cc[VQUIT] = _POSIX_VDISABLE;
#endif
    while (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
      if (errno == EINTR) continue;
      return false;
    }
    raw_ = true;
    if (alt_screen) set_alt_screen(true);
    return true;
  }

  void set_alt_screen(bool on) {
    if (on == alt_) return;
    alt_ = on;
    if (on) {
      write_stdout_all("\x1b[?1049h\x1b[2J\x1b[H");
    } else {
      write_stdout_all("\x1b[?25h\x1b[?2026l\x1b[0m\x1b[?1049l");
    }
  }

  void exit_raw() {
    set_alt_screen(false);
    if (raw_) {
      while (tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_) != 0) {
        if (errno == EINTR) continue;
        break;
      }
      raw_ = false;
    }
  }

 private:
  termios orig_{};
  bool raw_ = false;
  bool alt_ = false;
};

struct EditState {
  std::string buf;
  size_t cursor = 0;
  std::deque<std::string> history;
  size_t hist_pos = 0;
  std::string draft_before_hist;
  int scroll_offset = 0;
  bool pending_ctrl_x = false;

  void clear_line() {
    buf.clear();
    cursor = 0;
  }

  void insert_char(char c) {
    if (buf.size() >= kMaxEditBufBytes) return;
    buf.insert(buf.begin() + static_cast<ptrdiff_t>(cursor), c);
    ++cursor;
  }

  void move_left() {
    if (cursor == 0) return;
    --cursor;
    while (cursor > 0 && (static_cast<unsigned char>(buf[cursor]) & 0xC0) == 0x80) {
      --cursor;
    }
  }

  void move_right() {
    if (cursor >= buf.size()) return;
    ++cursor;
    while (cursor < buf.size() && (static_cast<unsigned char>(buf[cursor]) & 0xC0) == 0x80) {
      ++cursor;
    }
  }

  void backspace() {
    if (cursor == 0) return;
    size_t old = cursor;
    move_left();
    buf.erase(cursor, old - cursor);
  }

  void del_char() {
    if (cursor >= buf.size()) return;
    size_t end = cursor + 1;
    while (end < buf.size() && (static_cast<unsigned char>(buf[end]) & 0xC0) == 0x80) {
      ++end;
    }
    buf.erase(cursor, end - cursor);
  }

  void delete_word_back() {
    while (cursor > 0 && buf[cursor - 1] == ' ') backspace();
    while (cursor > 0 && buf[cursor - 1] != ' ') backspace();
  }

  void push_history(const std::string& line) {
    if (line.empty()) return;
    if (!history.empty() && history.back() == line) return;
    if (history.size() >= kMaxHistoryEntries) {
      history.pop_front();
    }
    history.push_back(line);
  }

  void hist_prev() {
    if (history.empty()) return;
    if (hist_pos == history.size()) {
      draft_before_hist = buf;
    }
    if (hist_pos > 0) {
      --hist_pos;
      buf = history[hist_pos];
      cursor = buf.size();
    }
  }

  void hist_next() {
    if (hist_pos < history.size()) {
      ++hist_pos;
      buf = (hist_pos == history.size()) ? draft_before_hist : history[hist_pos];
      cursor = buf.size();
    }
  }

  void tab_complete() {
    if (cursor != buf.size() || buf.find(' ') != std::string::npos) return;
    auto matches = DebugSession::complete_command(buf);
    if (matches.size() == 1) {
      buf = matches[0] + " ";
      cursor = buf.size();
    } else if (matches.size() > 1) {
      std::string lcp = matches[0];
      for (size_t i = 1; i < matches.size(); ++i) {
        size_t k = 0;
        while (k < lcp.size() && k < matches[i].size() && lcp[k] == matches[i][k]) ++k;
        lcp.resize(k);
      }
      if (lcp.size() > buf.size()) {
        buf = lcp;
        cursor = buf.size();
      }
    }
  }
};

void clamp_scroll_offset(const DebugSession& session, int rows, int& scroll_offset) {
  const CachedSource* src = session.current_source();
  if (!src) {
    scroll_offset = 0;
    return;
  }
  int src_h = 0;
  int asm_h = 0;
  compute_layout_heights(session.layout(), rows, src_h, asm_h);
  int inner_h = std::max(1, src_h - 2);
  int total = static_cast<int>(src->lines.size());
  if (total <= inner_h) {
    scroll_offset = 0;
    return;
  }
  const FrameInfo* cur = session.current_frame();
  int focus = (session.is_paused() && cur && !cur->path.empty() &&
               DebugSession::canonical_bp_key(session.to_mudlib_path(cur->path)) == src->bp_key)
                  ? std::clamp(cur->line, 1, total)
                  : 1;
  int base_start = focus - inner_h / 2;
  int max_start = total - inner_h + 1;
  scroll_offset = std::clamp(scroll_offset, 1 - base_start, max_start - base_start);
}

void apply_escape_sequence(EditState& ed, const DebugSession& session, int rows,
                           const std::string& esc, bool& full_dirty, bool& prompt_dirty) {
  if (esc == "\x1b[A" || esc == "\x1bOA") {
    ed.hist_prev();
    prompt_dirty = true;
  } else if (esc == "\x1b[B" || esc == "\x1bOB") {
    ed.hist_next();
    prompt_dirty = true;
  } else if (esc == "\x1b[C" || esc == "\x1bOC") {
    ed.move_right();
    prompt_dirty = true;
  } else if (esc == "\x1b[D" || esc == "\x1bOD") {
    ed.move_left();
    prompt_dirty = true;
  } else if (esc == "\x1b[H" || esc == "\x1bOH" || esc == "\x1b[1~" || esc == "\x1b[7~") {
    ed.cursor = 0;
    prompt_dirty = true;
  } else if (esc == "\x1b[F" || esc == "\x1bOF" || esc == "\x1b[4~" || esc == "\x1b[8~") {
    ed.cursor = ed.buf.size();
    prompt_dirty = true;
  } else if (esc == "\x1b[3~") {
    ed.del_char();
    prompt_dirty = true;
  } else if (esc == "\x1b[5~") {
    ed.scroll_offset -= 5;
    clamp_scroll_offset(session, rows, ed.scroll_offset);
    full_dirty = true;
  } else if (esc == "\x1b[6~") {
    ed.scroll_offset += 5;
    clamp_scroll_offset(session, rows, ed.scroll_offset);
    full_dirty = true;
  }
}

struct InteractiveCtx {
  DebugSession* session = nullptr;
  struct event_base* base = nullptr;
  RawTerminalGuard* term = nullptr;
  EditState ed;
  std::string esc_buf;
  struct event* esc_timer = nullptr;
  std::deque<std::string> pending_cmds;

  int cols = 100;
  int rows = 30;
  bool tui_active = true;
  bool suppress_prompt_echo = false;
  bool running = true;
  bool stdin_eof = false;
  bool full_dirty = false;
  bool prompt_dirty = false;
  bool got_winch = false;
  bool got_int = false;
  int fatal_sig = 0;

  void arm_esc_timer() {
    if (!esc_timer) return;
    struct timeval tv{0, 35000};
    evtimer_add(esc_timer, &tv);
  }
  void cancel_esc_timer() {
    if (esc_timer) {
      evtimer_del(esc_timer);
    }
  }
};

void sync_interactive_sink(InteractiveCtx& ctx) {
  if (ctx.tui_active) {
    ctx.session->set_line_sink({});
    ctx.session->set_eager_source_fetch(ctx.session->layout() == LayoutMode::Src ||
                                        ctx.session->layout() == LayoutMode::Split);
  } else {
    ctx.session->set_eager_source_fetch(false);
    ctx.session->set_line_sink([&ctx](const OutputLine& ol) {
      if (ctx.suppress_prompt_echo && ol.level == MsgLevel::Prompt) return;
      write_stdout_all("\r\x1b[K");
      print_cli_line(ol, true, true);
    });
  }
}

void process_input_byte(unsigned char c, InteractiveCtx& ctx) {
  EditState& ed = ctx.ed;
  if (!ctx.esc_buf.empty()) {
    ctx.esc_buf.push_back(static_cast<char>(c));
    if (ctx.esc_buf.size() == 2 && c != '[' && c != 'O') {
      ctx.esc_buf.clear();
      ctx.cancel_esc_timer();
    } else if (ctx.esc_buf.size() == 3 && ctx.esc_buf[1] == 'O') {
      apply_escape_sequence(ed, *ctx.session, ctx.rows, ctx.esc_buf, ctx.full_dirty,
                            ctx.prompt_dirty);
      ctx.esc_buf.clear();
      ctx.cancel_esc_timer();
    } else if (ctx.esc_buf.size() >= 3 && ctx.esc_buf[1] == '[' && (c >= '@' && c <= '~')) {
      apply_escape_sequence(ed, *ctx.session, ctx.rows, ctx.esc_buf, ctx.full_dirty,
                            ctx.prompt_dirty);
      ctx.esc_buf.clear();
      ctx.cancel_esc_timer();
    } else if (ctx.esc_buf.size() > 16) {
      ctx.esc_buf.clear();
      ctx.cancel_esc_timer();
    }
    return;
  }

  if (ed.pending_ctrl_x) {
    ed.pending_ctrl_x = false;
    if (c == 'a' || c == 'A' || c == 0x01) {
      ctx.tui_active = !ctx.tui_active;
      ctx.term->set_alt_screen(ctx.tui_active);
      sync_interactive_sink(ctx);
      if (!ctx.tui_active) write_stdout_all("\r\n");
      ctx.full_dirty = true;
      return;
    }
  }

  if (c == 0x1b) {
    ctx.esc_buf.push_back(static_cast<char>(c));
    ctx.arm_esc_timer();
    return;
  }
  if (c == 0x03) {
    ctx.got_int = true;
    return;
  }
  if (c == 0x04) {
    if (ed.buf.empty()) {
      ctx.pending_cmds.emplace_back("q");
    }
    return;
  }
  if (c == 0x18) {
    ed.pending_ctrl_x = true;
    return;
  }
  if (c == '\r' || c == '\n') {
    std::string line = ed.buf;
    ed.push_history(line);
    ed.hist_pos = ed.history.size();
    ed.draft_before_hist.clear();
    ed.clear_line();
    ed.scroll_offset = 0;
    if (!ctx.tui_active) write_stdout_all("\r\n");
    ctx.pending_cmds.push_back(std::move(line));
    ctx.full_dirty = true;
    return;
  }
  if (c == 0x7f || c == 0x08) {
    ed.backspace();
  } else if (c == 0x01) {
    ed.cursor = 0;
  } else if (c == 0x05) {
    ed.cursor = ed.buf.size();
  } else if (c == 0x0b) {
    ed.buf.erase(ed.cursor);
  } else if (c == 0x15) {
    ed.clear_line();
  } else if (c == 0x17) {
    ed.delete_word_back();
  } else if (c == '\t') {
    ed.tab_complete();
  } else if (c >= 0x20 && c != 0x7f) {
    ed.insert_char(static_cast<char>(c));
  } else {
    return;
  }
  ctx.prompt_dirty = true;
}

void on_esc_timeout(evutil_socket_t /*fd*/, short /*what*/, void* arg) {
  auto* ctx = static_cast<InteractiveCtx*>(arg);
  if (!ctx->esc_buf.empty()) {
    ctx->esc_buf.clear();
  }
  if (ctx->base) event_base_loopbreak(ctx->base);
}

void on_stdin_read_tui(evutil_socket_t fd, short what, void* arg) {
  auto* ctx = static_cast<InteractiveCtx*>(arg);
  if (what & EV_READ) {
    char rbuf[4096];
    ssize_t n = read_fd_chunk(fd, rbuf, sizeof(rbuf));
    if (n > 0) {
      for (ssize_t k = 0; k < n; ++k) {
        process_input_byte(static_cast<unsigned char>(rbuf[k]), *ctx);
      }
    } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
      ctx->stdin_eof = true;
      ctx->running = false;
    }
  }
  if (ctx->base) event_base_loopbreak(ctx->base);
}

void on_winch_sig(evutil_socket_t /*sig*/, short /*what*/, void* arg) {
  auto* ctx = static_cast<InteractiveCtx*>(arg);
  ctx->got_winch = true;
  if (ctx->base) event_base_loopbreak(ctx->base);
}

void on_int_sig(evutil_socket_t /*sig*/, short /*what*/, void* arg) {
  auto* ctx = static_cast<InteractiveCtx*>(arg);
  ctx->got_int = true;
  if (ctx->base) event_base_loopbreak(ctx->base);
}

void on_term_sig(evutil_socket_t sig, short /*what*/, void* arg) {
  auto* ctx = static_cast<InteractiveCtx*>(arg);
  ctx->fatal_sig = static_cast<int>(sig);
  ctx->running = false;
  if (ctx->base) event_base_loopbreak(ctx->base);
}

struct PipeCtx {
  DebugSession* session = nullptr;
  struct event_base* base = nullptr;
  std::string pending;
  size_t scan_pos = 0;
  bool stdin_eof = false;
  bool running = true;
  bool interrupted = false;
};

void on_pipe_stdin_read(evutil_socket_t fd, short what, void* arg) {
  auto* ctx = static_cast<PipeCtx*>(arg);
  if (what & EV_READ) {
    char buf[4096];
    ssize_t n = read_fd_chunk(fd, buf, sizeof(buf));
    if (n > 0) {
      if (ctx->pending.size() + static_cast<size_t>(n) > kMaxPipeLineBytes) {
        ctx->pending.clear();
        ctx->scan_pos = 0;
        ctx->running = false;
      } else {
        ctx->pending.append(buf, static_cast<size_t>(n));
      }
    } else if (n == 0 || (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) {
      ctx->stdin_eof = true;
    }
  }
  if (ctx->base) event_base_loopbreak(ctx->base);
}

void on_pipe_term_sig(evutil_socket_t /*sig*/, short /*what*/, void* arg) {
  auto* ctx = static_cast<PipeCtx*>(arg);
  ctx->interrupted = true;
  ctx->running = false;
  if (ctx->base) event_base_loopbreak(ctx->base);
}

#else

class ConsoleModeGuard {
 public:
  ConsoleModeGuard() {
    h_out_ = GetStdHandle(STD_OUTPUT_HANDLE);
    if (h_out_ != INVALID_HANDLE_VALUE && GetConsoleMode(h_out_, &orig_mode_)) {
      has_orig_ = true;
      SetConsoleMode(h_out_, orig_mode_ | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
    }
  }
  ~ConsoleModeGuard() {
    if (has_orig_) {
      SetConsoleMode(h_out_, orig_mode_);
    }
  }

 private:
  HANDLE h_out_ = INVALID_HANDLE_VALUE;
  DWORD orig_mode_ = 0;
  bool has_orig_ = false;
};

struct WinLoopState {
  struct event_base* base = nullptr;
  struct event* wakeup_ev = nullptr;
  struct event* keepalive_ev = nullptr;

  std::mutex mu;
  std::deque<std::string> lines;
  bool eof = false;
  bool stopping = false;
  HANDLE reader_thread_handle = nullptr;
  std::thread reader_thread;
};

void on_win_wakeup(evutil_socket_t /*fd*/, short /*what*/, void* arg) {
  auto* st = static_cast<WinLoopState*>(arg);
  if (st->base) event_base_loopbreak(st->base);
}

void on_win_keepalive(evutil_socket_t /*fd*/, short /*what*/, void* /*arg*/) {}

void start_win_stdin_reader(WinLoopState& st, struct event_base* base) {
  st.base = base;
  st.wakeup_ev = event_new(base, -1, EV_PERSIST, on_win_wakeup, &st);
  // Periodic keepalive keeps Windows win32select base waitable alongside socket/thread wakeups.
  st.keepalive_ev = evtimer_new(base, on_win_keepalive, &st);
  if (st.keepalive_ev) {
    struct timeval tv{0, 200000};
    evtimer_add(st.keepalive_ev, &tv);
  }

  st.reader_thread = std::thread([&st]() {
    HANDLE dup_handle = nullptr;
    if (DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &dup_handle, 0,
                        FALSE, DUPLICATE_SAME_ACCESS)) {
      std::lock_guard<std::mutex> lk(st.mu);
      st.reader_thread_handle = dup_handle;
    }

    std::string line;
    while (std::getline(std::cin, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      {
        std::lock_guard<std::mutex> lk(st.mu);
        if (st.stopping) break;
        st.lines.push_back(std::move(line));
      }
      if (st.wakeup_ev) {
        event_active(st.wakeup_ev, EV_READ, 0);
      }
    }
    {
      std::lock_guard<std::mutex> lk(st.mu);
      st.eof = true;
    }
    if (st.wakeup_ev) {
      event_active(st.wakeup_ev, EV_READ, 0);
    }
  });
}

void stop_win_stdin_reader(WinLoopState& st) {
  HANDLE h = nullptr;
  bool already_eof = false;
  {
    std::lock_guard<std::mutex> lk(st.mu);
    st.stopping = true;
    already_eof = st.eof;
    h = st.reader_thread_handle;
  }
  if (!already_eof && h) {
    CancelSynchronousIo(h);
  }
  if (st.reader_thread.joinable()) {
    if (already_eof || WaitForSingleObject(st.reader_thread.native_handle(), 200) == WAIT_OBJECT_0) {
      st.reader_thread.join();
    } else {
      st.reader_thread.detach();
    }
  }
  if (h) {
    CloseHandle(h);
    st.reader_thread_handle = nullptr;
  }
  if (st.keepalive_ev) {
    event_del(st.keepalive_ev);
    event_free(st.keepalive_ev);
    st.keepalive_ev = nullptr;
  }
  if (st.wakeup_ev) {
    event_free(st.wakeup_ev);
    st.wakeup_ev = nullptr;
  }
}

std::atomic<bool> g_win_ctrl_c{false};

BOOL WINAPI win_ctrl_handler(DWORD ctrl_type) {
  if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT) {
    g_win_ctrl_c.store(true);
    return TRUE;
  }
  return FALSE;
}

#endif

}  // namespace

std::string sanitize_cli_text(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  size_t i = 0;
  while (i < sv.size()) {
    uint32_t cp = 0;
    size_t slen = 0;
    size_t start = i;
    if (!decode_utf8_strict(sv, i, cp, slen)) {
      out.push_back('?');
      continue;
    }
    if (cp == '\t') {
      out.append("    ");
      continue;
    }
    if (is_blocked_control_or_bidi(cp)) {
      out.push_back(' ');
      continue;
    }
    out.append(sv.data() + start, slen);
  }
  return out;
}

void append_sanitized_clipped(std::string& out, std::string_view sv, int max_cols,
                              int& used_cols) {
  used_cols = 0;
  size_t i = 0;
  while (i < sv.size() && used_cols < max_cols) {
    uint32_t cp = 0;
    size_t slen = 0;
    size_t start = i;
    if (!decode_utf8_strict(sv, i, cp, slen)) {
      out.push_back('?');
      ++used_cols;
      continue;
    }
    if (cp == '\t') {
      int spaces = std::min(4, max_cols - used_cols);
      out.append(static_cast<size_t>(spaces), ' ');
      used_cols += spaces;
      continue;
    }
    if (is_blocked_control_or_bidi(cp)) {
      out.push_back(' ');
      ++used_cols;
      continue;
    }
    int cw = codepoint_width(cp);
    if (cw > 0 && used_cols + cw > max_cols) {
      break;
    }
    out.append(sv.data() + start, slen);
    used_cols += cw;
  }
}

std::string render_tui_frame(const DebugSession& session, const std::string& input_buf,
                             size_t cursor_pos, int cols, int rows, int src_scroll_offset) {
  cols = std::clamp(cols, 24, kMaxTuiCols);
  rows = std::clamp(rows, 10, kMaxTuiRows);

  std::string out;
  out.reserve(static_cast<size_t>(cols) * static_cast<size_t>(rows) * 4);
  out += "\x1b[?2026h\x1b[?25l\x1b[H";

  int src_h = 0;
  int asm_h = 0;
  compute_layout_heights(session.layout(), rows, src_h, asm_h);

  int cur_y = 0;
  if (src_h > 0) {
    render_source_pane(out, session, cur_y, src_h, cols, src_scroll_offset);
    cur_y += src_h;
  }
  if (asm_h > 0) {
    render_disasm_pane(out, session, cur_y, asm_h, cols);
    cur_y += asm_h;
  }

  render_status_bar(out, session, cur_y, cols);
  int cmd_y0 = cur_y + 1;
  int cmd_rows = std::max(1, (rows - 1) - cmd_y0);

  const auto& lines = session.output_lines();
  size_t total_out = lines.size();
  size_t show_cnt = std::min<size_t>(total_out, static_cast<size_t>(cmd_rows));
  size_t start_idx = total_out - show_cnt;
  for (int r = 0; r < cmd_rows; ++r) {
    write_row_prefix(out, cmd_y0 + r);
    if (static_cast<size_t>(r) < show_cnt) {
      const auto& ol = lines[start_idx + static_cast<size_t>(r)];
      int u = 0;
      out += msg_sgr(ol.level);
      append_sanitized_clipped(out, ol.text, cols, u);
      out += "\x1b[0m";
    }
  }

  append_prompt_row(out, input_buf, cursor_pos, cols, rows - 1);
  out += "\x1b[?25h\x1b[?2026l";
  return out;
}

int run_interactive(DebugSession& session, bool start_in_tui,
                    const std::vector<std::string>& initial_cmds, const std::string& script_file) {
#ifdef _WIN32
  ConsoleModeGuard cm_guard;
  (void)start_in_tui;
  LineSinkResetGuard sink_guard{session};
  SetConsoleCtrlHandler(win_ctrl_handler, TRUE);
  g_win_ctrl_c.store(false);
  session.set_interrupt_check([]() { return g_win_ctrl_c.load(); });

  session.set_line_sink([](const OutputLine& ol) { print_cli_line(ol, false, true); });
  for (const auto& ol : session.output_lines()) {
    print_cli_line(ol, false, false);
  }
  std::cout.flush();

  bool keep = true;
  if (!run_initial_commands(session, initial_cmds, script_file, false, keep) || !keep) {
    session.set_interrupt_check({});
    SetConsoleCtrlHandler(win_ctrl_handler, FALSE);
    return 0;
  }

  WinLoopState wl;
  start_win_stdin_reader(wl, session.event_base());
  std::cout << "(lpcdbg) " << std::flush;

  bool running = true;
  while (running && session.is_connected()) {
    if (g_win_ctrl_c.exchange(false)) {
      if (!session.is_paused()) {
        session.pause_target();
      }
      std::cout << "\n(lpcdbg) " << std::flush;
    }

    int rc = event_base_loop(session.event_base(), EVLOOP_ONCE);
    if (rc < 0) break;

    bool had_events = session.process_events();
    std::deque<std::string> batch;
    bool eof = false;
    {
      std::lock_guard<std::mutex> lk(wl.mu);
      batch.swap(wl.lines);
      eof = wl.eof;
    }

    bool ran_cmd = false;
    for (const auto& line : batch) {
      ran_cmd = true;
      if (!session.execute_command(line)) {
        running = false;
        break;
      }
    }
    if (eof && batch.empty()) {
      running = false;
    }
    if (running && session.is_connected() && (had_events || ran_cmd)) {
      std::cout << "(lpcdbg) " << std::flush;
    }
  }

  stop_win_stdin_reader(wl);
  session.set_interrupt_check({});
  SetConsoleCtrlHandler(win_ctrl_handler, FALSE);
  bool clean = true;
  if (!session.is_detached()) {
    session.disconnect();
  } else {
    clean = session.is_clean_detach();
  }
  if (!clean && !session.disconnect_reason().empty()) {
    std::cerr << "lpcdbg: " << sanitize_cli_text(session.disconnect_reason()) << "\n";
    return 1;
  }
  return 0;
#else
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    return run_batch_or_pipe(session, initial_cmds, script_file, false);
  }

  LineSinkResetGuard sink_guard{session};
  InteractiveCtx ctx;
  ctx.session = &session;
  ctx.base = session.event_base();
  ctx.tui_active = start_in_tui;

  RawTerminalGuard term;
  if (!term.enter_raw(start_in_tui)) {
    return run_batch_or_pipe(session, initial_cmds, script_file, false);
  }
  ctx.term = &term;

  sync_interactive_sink(ctx);
  if (!ctx.tui_active) {
    for (const auto& ol : session.output_lines()) {
      print_cli_line(ol, true, false);
    }
    std::cout.flush();
  }

  if (!initial_cmds.empty() || !script_file.empty()) {
    bool keep = true;
    (void)run_initial_commands(session, initial_cmds, script_file, false, keep);
    if (!keep || !session.is_connected()) {
      term.exit_raw();
      return session.is_detached() && !session.is_clean_detach() ? 1 : 0;
    }
  }

  get_terminal_size(ctx.cols, ctx.rows);
  struct event* stdin_ev = event_new(ctx.base, STDIN_FILENO, EV_READ | EV_PERSIST, on_stdin_read_tui,
                                     &ctx);
  struct event* winch_ev = evsignal_new(ctx.base, SIGWINCH, on_winch_sig, &ctx);
  struct event* int_ev = evsignal_new(ctx.base, SIGINT, on_int_sig, &ctx);
  struct event* term_ev = evsignal_new(ctx.base, SIGTERM, on_term_sig, &ctx);
  struct event* hup_ev = evsignal_new(ctx.base, SIGHUP, on_term_sig, &ctx);
  ctx.esc_timer = evtimer_new(ctx.base, on_esc_timeout, &ctx);

  struct EvGuard {
    std::vector<struct event*> evs;
    ~EvGuard() {
      for (auto* e : evs) {
        if (e) {
          event_del(e);
          event_free(e);
        }
      }
    }
  } ev_guard{{stdin_ev, winch_ev, int_ev, term_ev, hup_ev, ctx.esc_timer}};

  if (stdin_ev) event_add(stdin_ev, nullptr);
  if (winch_ev) evsignal_add(winch_ev, nullptr);
  if (int_ev) evsignal_add(int_ev, nullptr);
  if (term_ev) evsignal_add(term_ev, nullptr);
  if (hup_ev) evsignal_add(hup_ev, nullptr);

  session.set_interrupt_check([&ctx]() { return ctx.got_int || ctx.fatal_sig != 0; });

  auto redraw_full = [&]() {
    if (ctx.tui_active) {
      clamp_scroll_offset(session, ctx.rows, ctx.ed.scroll_offset);
      write_stdout_all(render_tui_frame(session, ctx.ed.buf, ctx.ed.cursor, ctx.cols, ctx.rows,
                                        ctx.ed.scroll_offset));
    } else {
      std::string row = "\r\x1b[K\x1b[38;5;75;1m(lpcdbg) \x1b[0m" + sanitize_cli_text(ctx.ed.buf);
      size_t tail = ctx.ed.buf.size() - std::min(ctx.ed.cursor, ctx.ed.buf.size());
      if (tail > 0) row += "\x1b[" + std::to_string(tail) + "D";
      write_stdout_all(row);
    }
  };

  auto redraw_prompt_only = [&]() {
    if (ctx.tui_active) {
      std::string out = "\x1b[?2026h\x1b[?25l";
      append_prompt_row(out, ctx.ed.buf, ctx.ed.cursor, ctx.cols, ctx.rows - 1);
      out += "\x1b[?25h\x1b[?2026l";
      write_stdout_all(out);
    } else {
      redraw_full();
    }
  };

  redraw_full();

  while (ctx.running && session.is_connected()) {
    int rc = event_base_loop(ctx.base, EVLOOP_ONCE);
    if (rc < 0 && errno != EINTR) break;

    if (session.process_events()) {
      ctx.ed.scroll_offset = 0;
      ctx.full_dirty = true;
    }
    if (ctx.got_winch) {
      ctx.got_winch = false;
      get_terminal_size(ctx.cols, ctx.rows);
      ctx.full_dirty = true;
    }
    if (ctx.got_int) {
      ctx.got_int = false;
      if (!session.is_paused()) {
        if (stdin_ev) event_del(stdin_ev);
        (void)session.pause_target();
        if (stdin_ev && ctx.running && !ctx.stdin_eof) event_add(stdin_ev, nullptr);
      } else {
        ctx.ed.clear_line();
      }
      ctx.full_dirty = true;
    }

    if (!ctx.pending_cmds.empty() && ctx.running && session.is_connected()) {
      if (stdin_ev) event_del(stdin_ev);
      while (!ctx.pending_cmds.empty() && ctx.running && session.is_connected()) {
        std::string cmd = std::move(ctx.pending_cmds.front());
        ctx.pending_cmds.pop_front();
        ctx.suppress_prompt_echo = true;
        bool cont = session.execute_command(cmd);
        ctx.suppress_prompt_echo = false;
        ctx.full_dirty = true;
        if (!cont) {
          ctx.running = false;
          break;
        }
      }
      if (stdin_ev && ctx.running && !ctx.stdin_eof && session.is_connected()) {
        event_add(stdin_ev, nullptr);
      }
    }

    if (ctx.stdin_eof && ctx.pending_cmds.empty()) {
      ctx.running = false;
    }

    if (ctx.running && session.is_connected()) {
      if (ctx.full_dirty) {
        redraw_full();
        ctx.full_dirty = false;
        ctx.prompt_dirty = false;
      } else if (ctx.prompt_dirty) {
        redraw_prompt_only();
        ctx.prompt_dirty = false;
      }
    }
  }

  session.set_interrupt_check({});
  bool was_tui = ctx.tui_active;
  term.exit_raw();

  if (!session.is_detached()) {
    session.disconnect();
  }
  if (was_tui) {
    if (session.is_clean_detach()) {
      std::cout << "Detached cleanly from " << session.options().host << ":"
                << session.options().port << ".\n";
    } else if (!session.disconnect_reason().empty()) {
      std::cerr << "lpcdbg: " << sanitize_cli_text(session.disconnect_reason()) << "\n";
    }
  } else if (!session.is_clean_detach() && !session.disconnect_reason().empty()) {
    std::cerr << "lpcdbg: " << sanitize_cli_text(session.disconnect_reason()) << "\n";
  }

  if (ctx.fatal_sig != 0) {
    std::signal(ctx.fatal_sig, SIG_DFL);
    std::raise(ctx.fatal_sig);
  }
  return session.is_clean_detach() ? 0 : 1;
#endif
}

int run_batch_or_pipe(DebugSession& session, const std::vector<std::string>& initial_cmds,
                      const std::string& script_file, bool batch_mode, bool disconnect_on_finish) {
  LineSinkResetGuard sink_guard{session};
  session.set_eager_source_fetch(false);
  session.set_line_sink([](const OutputLine& ol) { print_cli_line(ol, false, false); });

  for (const auto& ol : session.output_lines()) {
    print_cli_line(ol, false, false);
  }
  std::cout.flush();

  bool keep = true;
  if (!run_initial_commands(session, initial_cmds, script_file, batch_mode, keep)) {
    std::cout.flush();
    return 1;
  }
  std::cout.flush();
  if (!keep) {
    return 0;
  }

  if (!batch_mode) {
#ifdef _WIN32
    WinLoopState wl;
    start_win_stdin_reader(wl, session.event_base());
    bool running = true;
    while (running && session.is_connected()) {
      int rc = event_base_loop(session.event_base(), EVLOOP_ONCE);
      if (rc < 0) break;
      if (session.process_events()) {
        std::cout.flush();
      }
      std::deque<std::string> batch;
      bool eof = false;
      {
        std::lock_guard<std::mutex> lk(wl.mu);
        batch.swap(wl.lines);
        eof = wl.eof;
      }
      for (const auto& line : batch) {
        if (!session.execute_command(line)) {
          running = false;
          break;
        }
      }
      std::cout.flush();
      if (eof) break;
    }
    stop_win_stdin_reader(wl);
#else
    PipeCtx ctx;
    ctx.session = &session;
    ctx.base = session.event_base();
    struct event* stdin_ev =
        event_new(ctx.base, STDIN_FILENO, EV_READ | EV_PERSIST, on_pipe_stdin_read, &ctx);
    struct event* int_ev = evsignal_new(ctx.base, SIGINT, on_pipe_term_sig, &ctx);
    struct event* term_ev = evsignal_new(ctx.base, SIGTERM, on_pipe_term_sig, &ctx);
    struct event* hup_ev = evsignal_new(ctx.base, SIGHUP, on_pipe_term_sig, &ctx);

    struct PipeGuard {
      std::vector<struct event*> evs;
      ~PipeGuard() {
        for (auto* e : evs) {
          if (e) {
            event_del(e);
            event_free(e);
          }
        }
      }
    } guard{{stdin_ev, int_ev, term_ev, hup_ev}};

    if (stdin_ev) event_add(stdin_ev, nullptr);
    if (int_ev) evsignal_add(int_ev, nullptr);
    if (term_ev) evsignal_add(term_ev, nullptr);
    if (hup_ev) evsignal_add(hup_ev, nullptr);
    session.set_interrupt_check([&ctx]() { return ctx.interrupted; });

    size_t pos = 0;
    while (ctx.running && session.is_connected() && (!ctx.stdin_eof || pos < ctx.pending.size())) {
      if (!ctx.stdin_eof && pos >= ctx.pending.size()) {
        int rc = event_base_loop(ctx.base, EVLOOP_ONCE);
        if (rc < 0 && errno != EINTR) break;
      } else {
        event_base_loop(ctx.base, EVLOOP_NONBLOCK);
      }

      if (session.process_events()) {
        std::cout.flush();
      }
      if (!session.is_connected()) break;

      if (stdin_ev && pos < ctx.pending.size()) {
        event_del(stdin_ev);
      }
      while (pos < ctx.pending.size() && ctx.running && session.is_connected()) {
        size_t nl = ctx.pending.find('\n', ctx.scan_pos);
        std::string line;
        if (nl != std::string::npos) {
          line = ctx.pending.substr(pos, nl - pos);
          pos = ctx.scan_pos = nl + 1;
        } else if (ctx.stdin_eof) {
          line = ctx.pending.substr(pos);
          pos = ctx.scan_pos = ctx.pending.size();
        } else {
          ctx.scan_pos = ctx.pending.size();
          break;
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!session.execute_command(line)) {
          ctx.running = false;
          break;
        }
      }
      std::cout.flush();
      if (pos >= ctx.pending.size()) {
        ctx.pending.clear();
        pos = ctx.scan_pos = 0;
      } else if (pos > 4096) {
        ctx.pending.erase(0, pos);
        ctx.scan_pos -= pos;
        pos = 0;
      }
      if (stdin_ev && ctx.running && !ctx.stdin_eof && session.is_connected()) {
        event_add(stdin_ev, nullptr);
      }
    }
    session.set_interrupt_check({});
#endif
  }

  if (disconnect_on_finish) {
    session.disconnect();
    std::cout.flush();
  }
  return (session.is_detached() && !session.is_clean_detach()) ? 1 : 0;
}

}  // namespace lpcdbg

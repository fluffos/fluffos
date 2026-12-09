#include "lpcdbg/tui.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <io.h>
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

// Sanitize control bytes and clip UTF-8 string to at most `max_cols` terminal cells.
std::string sanitize_and_clip(std::string_view sv, int max_cols, int& used_cols) {
  std::string out;
  out.reserve(std::min<size_t>(sv.size(), static_cast<size_t>(max_cols) * 4));
  used_cols = 0;
  size_t i = 0;
  while (i < sv.size() && used_cols < max_cols) {
    unsigned char uc = static_cast<unsigned char>(sv[i]);
    if (uc == '\t') {
      int spaces = std::min(4, max_cols - used_cols);
      out.append(static_cast<size_t>(spaces), ' ');
      used_cols += spaces;
      ++i;
      continue;
    }
    if (uc < 0x20 || uc == 0x7f) {
      out.push_back(' ');
      ++used_cols;
      ++i;
      continue;
    }
    size_t seq_len = 1;
    if ((uc & 0xE0) == 0xC0) {
      seq_len = 2;
    } else if ((uc & 0xF0) == 0xE0) {
      seq_len = 3;
    } else if ((uc & 0xF8) == 0xF0) {
      seq_len = 4;
    }
    if (i + seq_len > sv.size()) {
      out.push_back('?');
      ++used_cols;
      break;
    }
    out.append(sv.data() + i, seq_len);
    ++used_cols;
    i += seq_len;
  }
  return out;
}

std::string make_box_top(std::string_view title, int cols) {
  std::string out = "\x1b[38;5;244m┌──";
  int used = 3;
  int max_title = std::max(0, cols - 4);
  int tcols = 0;
  out += sanitize_and_clip(title, max_title, tcols);
  used += tcols;
  while (used < cols - 1) {
    out += "─";
    ++used;
  }
  out += "┐\x1b[0m";
  return out;
}

std::string make_box_bottom(int cols) {
  std::string out = "\x1b[38;5;244m└";
  for (int i = 1; i < cols - 1; ++i) out += "─";
  out += "┘\x1b[0m";
  return out;
}

std::string short_fn(const std::string& name) {
  size_t sp = name.find(' ');
  return sp == std::string::npos ? name : name.substr(0, sp);
}

void write_row_prefix(std::string& out, int row_0) {
  out += "\x1b[" + std::to_string(row_0 + 1) + ";1H\x1b[0m\x1b[K";
}

void render_source_pane(std::string& out, const DebugSession& session, int y0, int height,
                        int cols, int scroll_offset) {
  const CachedSource* src = session.current_source();
  std::string title = session.current_file().empty() ? "(no source loaded)" : session.current_file();
  write_row_prefix(out, y0);
  out += make_box_top(title, cols);

  int inner_h = std::max(1, height - 2);
  int inner_w = std::max(0, cols - 2);
  const FrameInfo* cur = session.current_frame();
  bool is_async = session.active_thread_id() != 1;
  int active_line = (session.is_paused() && cur) ? cur->line : 0;

  int total_lines = src ? static_cast<int>(src->lines.size()) : 0;
  int focus = active_line > 0 ? active_line : 1;
  int start_line = 1;
  if (total_lines > inner_h) {
    start_line = focus - inner_h / 2 + scroll_offset;
    start_line = std::clamp(start_line, 1, total_lines - inner_h + 1);
  }

  for (int r = 0; r < inner_h; ++r) {
    write_row_prefix(out, y0 + 1 + r);
    out += "\x1b[38;5;244m│\x1b[0m";

    int lineno = start_line + r;
    if (!src) {
      if (r == inner_h / 2) {
        std::string hint = "  Run 'b /path.lpc:line', 'list /path.lpc', or 'objects'.";
        int u = 0;
        out += "\x1b[38;5;244m";
        out += sanitize_and_clip(hint, inner_w, u);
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

    bool is_cur = (session.is_paused() && cur &&
                   session.to_mudlib_path(cur->path) == src->path && cur->line == lineno);

    // Check line breakpoint on this row
    int bp_state = 0;  // 0 = none, 1 = pending, 2 = verified
    for (const auto& bp : session.line_breakpoints()) {
      if (bp.path == src->path && bp.line == lineno) {
        bp_state = bp.verified ? 2 : 1;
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

      char num_buf[8];
      std::snprintf(num_buf, sizeof(num_buf), "%3d ", lineno);
      if (is_cur) {
        out += "\x1b[38;5;255;1m";
      } else {
        out += "\x1b[38;5;242m";
      }
      out += num_buf;
      used = 7;

      const auto& spans = src->highlights[static_cast<size_t>(lineno - 1)];
      for (const auto& sp : spans) {
        if (used >= inner_w) break;
        int su = 0;
        std::string clipped = sanitize_and_clip(sp.text, inner_w - used, su);
        if (is_cur) {
          out += "\x1b[38;5;255;1m";
          out += row_bg;
        } else {
          out += token_sgr(sp.kind);
        }
        out += clipped;
        used += su;
      }
    }

    if (used < inner_w) {
      if (is_cur) {
        out += row_bg;
      } else {
        out += "\x1b[0m";
      }
      out.append(static_cast<size_t>(inner_w - used), ' ');
    }
    out += "\x1b[0m\x1b[38;5;244m│\x1b[0m";
  }

  write_row_prefix(out, y0 + height - 1);
  out += make_box_bottom(cols);
}

void render_disasm_pane(std::string& out, const DebugSession& session, int y0, int height,
                        int cols) {
  write_row_prefix(out, y0);
  out += make_box_top("Disassembly (LPC bytecode)", cols);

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
      if (r == inner_h / 2 && !session.is_paused() && idx == start) {
        int u = 0;
        out += "\x1b[38;5;244m";
        out += sanitize_and_clip("  (pause VM to inspect disassembly)", inner_w, u);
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
      out += "\x1b[48;5;237m";
      std::string text = "> " + ins.address + "  [" + padded_bytes + "]  " + ins.instruction;
      out += "\x1b[38;5;226;1m";
      if (left_budget >= 2) {
        out += "> ";
        used = 2;
        int su = 0;
        out += "\x1b[38;5;255;1m\x1b[48;5;237m";
        out += sanitize_and_clip(std::string_view(text).substr(2), left_budget - 2, su);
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
      std::string row_str = "  " + ins.address + "  [" + padded_bytes + "]  " + ins.instruction;
      int su = 0;
      std::string clipped = sanitize_and_clip(row_str, left_budget, su);
      // Style address, bytes, instruction neatly when wide enough
      size_t bpos = clipped.find('[');
      size_t bend = clipped.find(']');
      if (bpos != std::string::npos && bend != std::string::npos && bend + 1 <= clipped.size()) {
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
  out += make_box_bottom(cols);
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
  out += sanitize_and_clip(left, max_left, lu);
  if (lu + static_cast<int>(right.size()) <= cols) {
    out.append(static_cast<size_t>(cols - lu - static_cast<int>(right.size())), ' ');
    out += right;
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
  } else {
    src_h = std::clamp(rows / 3, 6, 12);
    asm_h = std::clamp(rows / 4, 5, 10);
  }
}

void get_terminal_size(int& cols, int& rows) {
  cols = 100;
  rows = 30;
#ifdef _WIN32
  CONSOLE_SCREEN_BUFFER_INFO csbi{};
  if (GetConsoleScreenBufferInfo(GetStdHandle(STD_OUTPUT_HANDLE), &csbi)) {
    cols = csbi.srWindow.Right - csbi.srWindow.Left + 1;
    rows = csbi.srWindow.Bottom - csbi.srWindow.Top + 1;
  }
#else
  struct winsize ws {};
  if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) == 0 && ws.ws_col > 0 && ws.ws_row > 0) {
    cols = ws.ws_col;
    rows = ws.ws_row;
  }
#endif
  cols = std::max(40, cols);
  rows = std::max(14, rows);
}

void write_stdout_all(const std::string& data) {
#ifdef _WIN32
  std::fwrite(data.data(), 1, data.size(), stdout);
  std::fflush(stdout);
#else
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = ::write(STDOUT_FILENO, data.data() + off, data.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      break;
    }
    off += static_cast<size_t>(n);
  }
#endif
}

#ifndef _WIN32
ssize_t read_fd_chunk(int fd, char* buf, size_t cap) {
  iovec iov{buf, cap};
  return ::readv(fd, &iov, 1);
}

volatile sig_atomic_t g_got_winch = 0;
volatile sig_atomic_t g_got_int = 0;

void handle_winch(int) { g_got_winch = 1; }
void handle_sigint(int) { g_got_int = 1; }

class RawTerminalGuard {
 public:
  RawTerminalGuard() = default;
  ~RawTerminalGuard() { exit_raw(); }

  bool enter_raw(bool alt_screen) {
    if (raw_) return true;
    if (tcgetattr(STDIN_FILENO, &orig_) != 0) return false;
    termios raw = orig_;
    raw.c_iflag &= ~static_cast<tcflag_t>(IXON | ICRNL);
    raw.c_lflag &= ~static_cast<tcflag_t>(ECHO | ICANON | IEXTEN | ISIG);
    raw.c_cc[VMIN] = 0;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) return false;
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
      write_stdout_all("\x1b[?25h\x1b[0m\x1b[?1049l");
    }
  }

  void exit_raw() {
    set_alt_screen(false);
    if (raw_) {
      tcsetattr(STDIN_FILENO, TCSAFLUSH, &orig_);
      raw_ = false;
    }
  }

 private:
  termios orig_{};
  bool raw_ = false;
  bool alt_ = false;
};
#endif

struct EditState {
  std::string buf;
  size_t cursor = 0;
  std::vector<std::string> history;
  size_t hist_pos = 0;
  std::string draft_before_hist;
  int scroll_offset = 0;
  bool pending_ctrl_x = false;

  void clear_line() {
    buf.clear();
    cursor = 0;
  }

  void insert_char(char ch) {
    buf.insert(buf.begin() + static_cast<ptrdiff_t>(cursor), ch);
    ++cursor;
  }

  void backspace() {
    if (cursor > 0) {
      buf.erase(buf.begin() + static_cast<ptrdiff_t>(cursor - 1));
      --cursor;
    }
  }

  void del_char() {
    if (cursor < buf.size()) {
      buf.erase(buf.begin() + static_cast<ptrdiff_t>(cursor));
    }
  }

  void delete_word_back() {
    if (cursor == 0) return;
    size_t p = cursor;
    while (p > 0 && buf[p - 1] == ' ') --p;
    while (p > 0 && buf[p - 1] != ' ') --p;
    buf.erase(p, cursor - p);
    cursor = p;
  }

  void hist_prev() {
    if (history.empty()) return;
    if (hist_pos == history.size()) draft_before_hist = buf;
    if (hist_pos > 0) {
      --hist_pos;
      buf = history[hist_pos];
      cursor = buf.size();
    }
  }

  void hist_next() {
    if (hist_pos >= history.size()) return;
    ++hist_pos;
    if (hist_pos == history.size()) {
      buf = draft_before_hist;
    } else {
      buf = history[hist_pos];
    }
    cursor = buf.size();
  }

  void tab_complete() {
    if (buf.find(' ') != std::string::npos) return;
    auto matches = DebugSession::complete_command(buf);
    if (matches.size() == 1) {
      buf = matches[0] + " ";
      cursor = buf.size();
    } else if (matches.size() > 1) {
      // Longest common prefix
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

void print_cli_line(const OutputLine& ol, bool use_color) {
  if (use_color) {
    std::cout << msg_sgr(ol.level) << ol.text << "\x1b[0m\n";
  } else {
    std::cout << ol.text << "\n";
  }
  std::cout.flush();
}

#ifndef _WIN32
void apply_escape_sequence(EditState& ed, const std::string& esc) {
  if (esc == "\x1b[A") {
    ed.hist_prev();
  } else if (esc == "\x1b[B") {
    ed.hist_next();
  } else if (esc == "\x1b[C") {
    if (ed.cursor < ed.buf.size()) ++ed.cursor;
  } else if (esc == "\x1b[D") {
    if (ed.cursor > 0) --ed.cursor;
  } else if (esc == "\x1b[H" || esc == "\x1b[1~") {
    ed.cursor = 0;
  } else if (esc == "\x1b[F" || esc == "\x1b[4~") {
    ed.cursor = ed.buf.size();
  } else if (esc == "\x1b[3~") {
    ed.del_char();
  } else if (esc == "\x1b[5~") {
    ed.scroll_offset -= 5;
  } else if (esc == "\x1b[6~") {
    ed.scroll_offset += 5;
  }
}

void process_input_byte(unsigned char c, EditState& ed, std::string& esc_buf, DebugSession& session,
                        RawTerminalGuard& term, bool& tui_active,
                        const std::function<void()>& sync_sink, bool& suppress_prompt_echo,
                        bool& running, bool& dirty) {
  if (!esc_buf.empty()) {
    esc_buf.push_back(static_cast<char>(c));
    if (esc_buf.size() == 2 && c != '[' && c != 'O') {
      esc_buf.clear();
    } else if (esc_buf.size() >= 3 && (c >= '@' && c <= '~')) {
      apply_escape_sequence(ed, esc_buf);
      esc_buf.clear();
      dirty = true;
    } else if (esc_buf.size() > 16) {
      esc_buf.clear();
    }
    return;
  }

  if (ed.pending_ctrl_x) {
    ed.pending_ctrl_x = false;
    if (c == 'a' || c == 'A') {
      tui_active = !tui_active;
      term.set_alt_screen(tui_active);
      sync_sink();
      if (!tui_active) write_stdout_all("\r\n");
      dirty = true;
      return;
    }
  }

  if (c == 0x1b) {
    esc_buf.push_back(static_cast<char>(c));
    return;
  }
  if (c == 0x03) {
    if (!session.is_paused()) {
      session.pause_target();
    } else {
      ed.clear_line();
    }
    dirty = true;
    return;
  }
  if (c == 0x04) {
    if (ed.buf.empty()) {
      session.disconnect();
      running = false;
    }
    return;
  }
  if (c == 0x18) {
    ed.pending_ctrl_x = true;
    return;
  }
  if (c == '\r' || c == '\n') {
    std::string line = ed.buf;
    if (!line.empty() && (ed.history.empty() || ed.history.back() != line)) {
      ed.history.push_back(line);
    }
    ed.hist_pos = ed.history.size();
    ed.draft_before_hist.clear();
    ed.clear_line();
    ed.scroll_offset = 0;
    if (!tui_active) write_stdout_all("\r\n");
    suppress_prompt_echo = true;
    bool cont = session.execute_command(line);
    suppress_prompt_echo = false;
    if (!cont) running = false;
    dirty = true;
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
  } else if (c >= 0x20 && c < 0x7f) {
    ed.insert_char(static_cast<char>(c));
  } else {
    return;
  }
  dirty = true;
}
#endif

}  // namespace

std::string render_tui_frame(const DebugSession& session, const std::string& input_buf,
                             size_t cursor_pos, int cols, int rows, int src_scroll_offset) {
  cols = std::max(24, cols);
  rows = std::max(10, rows);

  std::string out;
  out.reserve(static_cast<size_t>(cols * rows * 2));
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
      out += sanitize_and_clip(ol.text, cols, u);
      out += "\x1b[0m";
    }
  }

  // Bottom prompt line
  int prompt_y = rows - 1;
  write_row_prefix(out, prompt_y);
  const std::string prompt = "(lpcdbg) ";
  out += "\x1b[38;5;75;1m" + prompt + "\x1b[0m";

  int avail = std::max(1, cols - static_cast<int>(prompt.size()) - 1);
  size_t clamped_cur = std::min(cursor_pos, input_buf.size());
  size_t view_start = 0;
  if (static_cast<int>(clamped_cur) >= avail) {
    view_start = clamped_cur - static_cast<size_t>(avail) + 1;
  }
  int unused_u = 0;
  out += "\x1b[38;5;252m";
  out += sanitize_and_clip(std::string_view(input_buf).substr(view_start), avail, unused_u);
  out += "\x1b[0m";

  int cursor_col = static_cast<int>(prompt.size()) + static_cast<int>(clamped_cur - view_start) + 1;
  out += "\x1b[" + std::to_string(prompt_y + 1) + ";" + std::to_string(cursor_col) + "H";
  out += "\x1b[?25h\x1b[?2026l";
  return out;
}

int run_interactive(DebugSession& session, bool start_in_tui) {
#ifdef _WIN32
  HANDLE h_out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD orig_mode = 0;
  bool vt_ok = false;
  if (GetConsoleMode(h_out, &orig_mode)) {
    vt_ok = SetConsoleMode(h_out, orig_mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING) != 0;
  }
  (void)start_in_tui;
  (void)vt_ok;
  session.set_line_sink([](const OutputLine& ol) { print_cli_line(ol, false); });
  std::string line;
  while (true) {
    std::cout << "(lpcdbg) " << std::flush;
    if (!std::getline(std::cin, line)) {
      session.disconnect();
      break;
    }
    session.process_events();
    if (!session.execute_command(line)) break;
  }
  return 0;
#else
  if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
    return run_batch_or_pipe(session, {}, "", false);
  }

  struct sigaction sa_winch {};
  sa_winch.sa_handler = handle_winch;
  sigaction(SIGWINCH, &sa_winch, nullptr);

  struct sigaction sa_int {};
  sa_int.sa_handler = handle_sigint;
  sigaction(SIGINT, &sa_int, nullptr);

  RawTerminalGuard term;
  bool tui_active = start_in_tui;
  if (!term.enter_raw(tui_active)) {
    return run_batch_or_pipe(session, {}, "", false);
  }

  bool suppress_prompt_echo = false;
  auto sync_sink = [&]() {
    if (tui_active) {
      session.set_line_sink({});
    } else {
      session.set_line_sink([&](const OutputLine& ol) {
        if (suppress_prompt_echo && ol.level == MsgLevel::Prompt) return;
        write_stdout_all("\r\x1b[K");
        print_cli_line(ol, true);
      });
    }
  };
  sync_sink();

  EditState ed;
  int cols = 100;
  int rows = 30;
  get_terminal_size(cols, rows);

  auto redraw = [&]() {
    if (tui_active) {
      write_stdout_all(
          render_tui_frame(session, ed.buf, ed.cursor, cols, rows, ed.scroll_offset));
    } else {
      std::string row = "\r\x1b[K\x1b[38;5;75;1m(lpcdbg) \x1b[0m" + ed.buf;
      size_t tail = ed.buf.size() - std::min(ed.cursor, ed.buf.size());
      if (tail > 0) row += "\x1b[" + std::to_string(tail) + "D";
      write_stdout_all(row);
    }
  };

  if (!tui_active) {
    for (const auto& ol : session.output_lines()) {
      print_cli_line(ol, true);
    }
  }
  redraw();

  std::string esc_buf;
  bool running = true;
  while (running && session.is_connected()) {
    if (g_got_winch) {
      g_got_winch = 0;
      get_terminal_size(cols, rows);
      redraw();
    }
    if (g_got_int) {
      g_got_int = 0;
      if (!session.is_paused()) {
        session.pause_target();
      } else {
        ed.clear_line();
      }
      redraw();
    }

    int wfd = session.wake_fd();
    pollfd pfds[2]{};
    nfds_t nfds = 1;
    pfds[0].fd = STDIN_FILENO;
    pfds[0].events = POLLIN;
    if (wfd >= 0) {
      pfds[1].fd = wfd;
      pfds[1].events = POLLIN;
      nfds = 2;
    }

    int rc = ::poll(pfds, nfds, 100);
    if (rc < 0) {
      if (errno == EINTR) continue;
      break;
    }

    bool dirty = false;
    if (wfd >= 0 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
      session.drain_wake();
      if (session.process_events()) {
        ed.scroll_offset = 0;
        dirty = true;
      }
    }

    if (pfds[0].revents & (POLLIN | POLLHUP)) {
      char rbuf[128];
      ssize_t n = read_fd_chunk(STDIN_FILENO, rbuf, sizeof(rbuf));
      if (n <= 0) {
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) {
          continue;
        }
        session.disconnect();
        break;
      }
      for (ssize_t k = 0; k < n && running; ++k) {
        process_input_byte(static_cast<unsigned char>(rbuf[k]), ed, esc_buf, session, term,
                           tui_active, sync_sink, suppress_prompt_echo, running, dirty);
      }
    }

    if (running && dirty && session.is_connected()) {
      redraw();
    }
  }

  term.exit_raw();
  if (!session.is_detached()) {
    session.disconnect();
  }
  std::cout << "Detached cleanly from " << session.options().host << ":" << session.options().port
            << ".\n";
  return 0;
#endif
}

int run_batch_or_pipe(DebugSession& session, const std::vector<std::string>& initial_cmds,
                      const std::string& script_file, bool batch_mode, bool disconnect_on_finish) {
  session.set_line_sink([](const OutputLine& ol) { print_cli_line(ol, false); });
  std::cout.flush();

  auto run_one = [&](const std::string& cmd, bool& keep_going) -> bool {
    keep_going = session.execute_command(cmd);
    return session.last_command_ok();
  };

  for (const auto& cmd : initial_cmds) {
    bool keep = true;
    bool ok = run_one(cmd, keep);
    if (!ok && batch_mode) return 1;
    if (!keep) return 0;
  }

  if (!script_file.empty()) {
    std::ifstream ifs(script_file);
    if (!ifs) {
      std::cerr << "lpcdbg: cannot open command file '" << script_file << "'\n";
      return 1;
    }
    std::string line;
    while (std::getline(ifs, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      std::string trimmed = line;
      while (!trimmed.empty() && std::isspace(static_cast<unsigned char>(trimmed.front()))) {
        trimmed.erase(trimmed.begin());
      }
      if (trimmed.empty() || trimmed.front() == '#') continue;
      bool keep = true;
      bool ok = run_one(trimmed, keep);
      if (!ok && batch_mode) return 1;
      if (!keep) return 0;
    }
  }

  if (!batch_mode) {
#ifdef _WIN32
    std::string line;
    while (std::getline(std::cin, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      bool keep = true;
      (void)run_one(line, keep);
      if (!keep) return 0;
    }
#else
    std::string pending;
    bool stdin_eof = false;
    while (!stdin_eof || !pending.empty()) {
      if (!stdin_eof) {
        pollfd pfds[2]{};
        nfds_t nfds = 1;
        pfds[0].fd = STDIN_FILENO;
        pfds[0].events = POLLIN;
        int wfd = session.wake_fd();
        if (wfd >= 0) {
          pfds[1].fd = wfd;
          pfds[1].events = POLLIN;
          nfds = 2;
        }
        int rc = ::poll(pfds, nfds, 100);
        if (rc < 0) {
          if (errno == EINTR) continue;
          break;
        }
        if (wfd >= 0 && (pfds[1].revents & (POLLIN | POLLERR | POLLHUP))) {
          session.drain_wake();
          session.process_events();
        }
        if (!session.is_connected()) break;
        if (pfds[0].revents & (POLLIN | POLLHUP | POLLERR)) {
          char buf[4096];
          ssize_t n = read_fd_chunk(STDIN_FILENO, buf, sizeof(buf));
          if (n > 0) {
            pending.append(buf, static_cast<size_t>(n));
          } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
            stdin_eof = true;
          }
        }
      }
      while (true) {
        size_t nl = pending.find('\n');
        std::string line;
        if (nl != std::string::npos) {
          line = pending.substr(0, nl);
          pending.erase(0, nl + 1);
        } else if (stdin_eof && !pending.empty()) {
          line = std::move(pending);
          pending.clear();
        } else {
          break;
        }
        if (!line.empty() && line.back() == '\r') line.pop_back();
        bool keep = true;
        (void)run_one(line, keep);
        if (!keep) return 0;
      }
    }
#endif
  }

  if (disconnect_on_finish) {
    session.disconnect();
  } else {
    session.set_line_sink({});
  }
  return 0;
}

}  // namespace lpcdbg

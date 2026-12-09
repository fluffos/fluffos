#pragma once

#include "lpcdbg/session.h"

#include <string>
#include <string_view>
#include <vector>

namespace lpcdbg {

// Sanitize untrusted terminal output (strict UTF-8 validation, strip C0/C1/BiDi controls).
std::string sanitize_cli_text(std::string_view sv);

// Append UTF-8-validated, control-stripped text clipped to `max_cols` display cells.
void append_sanitized_clipped(std::string& out, std::string_view sv, int max_cols, int& used_cols);

// Render one complete ANSI/VT100 TUI frame for a cols x rows terminal.
// Pure and stateless so it is directly unit-testable.
std::string render_tui_frame(const DebugSession& session, const std::string& input_buf,
                             size_t cursor_pos, int cols, int rows, int src_scroll_offset = 0);

// Run interactive TUI or line debugger loop over a terminal using libevent.
int run_interactive(DebugSession& session, bool start_in_tui,
                    const std::vector<std::string>& initial_cmds = {},
                    const std::string& script_file = "");

// Execute `-ex` commands, optional `-x` script file, and stdin (unless batch_mode).
int run_batch_or_pipe(DebugSession& session, const std::vector<std::string>& initial_cmds,
                      const std::string& script_file, bool batch_mode,
                      bool disconnect_on_finish = true);

}  // namespace lpcdbg

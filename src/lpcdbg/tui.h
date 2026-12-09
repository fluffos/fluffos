#pragma once

#include "lpcdbg/session.h"

#include <string>
#include <vector>

namespace lpcdbg {

// Render one complete ANSI/VT100 TUI frame for a cols x rows terminal.
// Pure and stateless so it is directly unit-testable.
std::string render_tui_frame(const DebugSession& session, const std::string& input_buf,
                             size_t cursor_pos, int cols, int rows, int src_scroll_offset = 0);

// Run interactive TUI or line debugger loop over a terminal.
int run_interactive(DebugSession& session, bool start_in_tui);

// Execute `-ex` commands, optional `-x` script file, and stdin (unless batch_mode).
int run_batch_or_pipe(DebugSession& session, const std::vector<std::string>& initial_cmds,
                      const std::string& script_file, bool batch_mode,
                      bool disconnect_on_finish = true);

}  // namespace lpcdbg

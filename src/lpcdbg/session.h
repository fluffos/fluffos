#pragma once

#include "lpcdbg/dap_client.h"
#include "lpcdbg/syntax.h"

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace lpcdbg {

enum class LayoutMode { Src, Split, Asm, None };

enum class MsgLevel { Normal, Prompt, Info, Success, Warn, Error, Accent };

enum class SessionState : uint8_t {
  kInit = 0,
  kRunning,
  kPaused,
  kDetachedClean,
  kDetachedError,
};

struct OutputLine {
  std::string text;
  MsgLevel level = MsgLevel::Normal;
};

struct LineBp {
  int num = 0;
  int dap_id = 0;
  std::string path;
  std::string bp_key;
  int req_line = 0;
  int line = 0;
  bool verified = false;
  std::string hit_condition;
  std::string condition;
  std::string log_message;
  std::string message;
};

struct FuncBp {
  int num = 0;
  int dap_id = 0;
  std::string name;
  bool verified = false;
  std::string hit_condition;
  std::string condition;
  std::string log_message;
  std::string message;
};

struct FrameInfo {
  int id = 0;
  std::string name;
  std::string path;
  int source_ref = 0;
  int line = 0;
  std::string ip_ref;
};

struct ThreadInfo {
  int id = 0;
  std::string name;
};

struct DisasmInsn {
  std::string address;
  std::string bytes;
  std::string instruction;
  std::string symbol;
  int line = 0;
  std::string path;
};

struct CachedSource {
  std::string path;
  std::string bp_key;
  size_t raw_bytes = 0;
  std::vector<std::string> lines;
  mutable std::vector<std::vector<StyledSpan>> highlights;
  mutable bool highlighted = false;

  void ensure_highlighted() const {
    if (!highlighted) {
      highlights = highlight_lpc_lines(lines);
      highlighted = true;
    }
  }
};

struct SessionOptions {
  std::string host = "127.0.0.1";
  int port = 4711;
  std::string token;
  std::string local_root;
  int timeout_ms = 10000;
};

class DebugSession {
 public:
  using LineSink = std::function<void(const OutputLine&)>;

  explicit DebugSession(SessionOptions opts);
  ~DebugSession();

  DebugSession(const DebugSession&) = delete;
  DebugSession& operator=(const DebugSession&) = delete;

  bool connect_and_attach(std::string& err);
  void disconnect();

  // Pump pending async DAP events (breakpoint bindings, stopped, disconnect).
  bool process_events(bool allow_rpcs = true);

  // Execute one user/script command. Empty line repeats last stepping/continue command.
  // Returns false when the session should exit (e.g. `q` / `quit` / `detach`).
  bool execute_command(const std::string& raw_line);

  bool pause_target();
  void set_layout(LayoutMode mode);
  void set_eager_source_fetch(bool on);

  struct event_base* event_base() const { return client_.event_base(); }
  void set_interrupt_check(DapClient::InterruptCheck fn) {
    client_.set_interrupt_check(std::move(fn));
  }
  void set_line_sink(LineSink sink) { line_sink_ = std::move(sink); }

  const SessionOptions& options() const { return opts_; }
  bool is_connected() const { return client_.is_connected(); }
  bool has_pending_events() const { return client_.has_pending_events(); }
  SessionState state() const { return state_; }
  bool is_attached() const {
    return state_ == SessionState::kRunning || state_ == SessionState::kPaused;
  }
  bool is_detached() const {
    return state_ == SessionState::kDetachedClean || state_ == SessionState::kDetachedError;
  }
  bool is_clean_detach() const { return state_ == SessionState::kDetachedClean; }
  const std::string& disconnect_reason() const { return disconnect_reason_; }
  bool is_paused() const { return state_ == SessionState::kPaused; }
  bool last_command_ok() const { return last_cmd_ok_; }

  LayoutMode layout() const { return layout_; }
  int active_thread_id() const { return active_thread_id_; }
  size_t selected_frame_idx() const { return selected_frame_; }
  const FrameInfo* current_frame() const;

  const std::vector<ThreadInfo>& threads() const { return threads_; }
  const std::vector<FrameInfo>& frames() const { return frames_; }
  const std::vector<DisasmInsn>& disasm() const { return disasm_; }
  const std::vector<LineBp>& line_breakpoints() const { return line_bps_; }
  const std::vector<FuncBp>& func_breakpoints() const { return func_bps_; }
  const std::string& current_file() const { return current_file_; }
  const CachedSource* current_source() const;
  const std::deque<OutputLine>& output_lines() const { return output_; }
  std::string to_mudlib_path(std::string_view path) const;

  static std::string canonical_bp_key(std::string_view mudlib_path);

  // Available command prefixes for tab completion.
  static std::vector<std::string> complete_command(std::string_view prefix);

 private:
  void reset_session_state();
  void clear_paused_state(bool clear_disasm = true);
  void enter_detached_error(const std::string& reason);
  bool ensure_paused_frames();
  void log(const std::string& text, MsgLevel level = MsgLevel::Normal);
  bool send_req(const std::string& cmd, const nlohmann::json& args, nlohmann::json& out_resp,
                std::string& err);

  void handle_event(const nlohmann::json& ev, bool allow_rpcs = true,
                    bool* need_source_refresh = nullptr);
  void handle_stopped_event(const nlohmann::json& body, bool refresh_state = true);
  bool wait_for_stop(int timeout_ms, std::string* out_err = nullptr);
  bool dispatch_exec_cmd(const std::string& verb, const std::string& arg, bool& handled,
                         bool& clear_repeat);
  bool dispatch_inspect_cmd(const std::string& verb, const std::string& arg, bool& handled);

  bool refresh_threads();
  void refresh_frames(int thread_id);
  bool refresh_disasm(int count, bool allow_cache, std::string& err);
  const CachedSource* ensure_source(const std::string& path, int source_ref,
                                    bool force_refresh = false);
  bool fetch_source_via_dap(const std::string& path, int source_ref, std::string& out_content);
  void touch_source(const std::string& key);
  void evict_sources_if_needed();
  void erase_cached_source(const std::string& key);
  void invalidate_sources_by_bp_key(const std::string& bp_key);
  void clear_source_cache();

  bool sync_line_breakpoints(const std::string& bp_key);
  bool sync_func_breakpoints();
  bool cmd_break(const std::string& arg, bool force_func);
  bool cmd_delete(const std::string& arg);
  bool cmd_step(const std::string& dap_cmd, bool instruction_granularity);
  bool cmd_backtrace();
  bool cmd_frame(const std::string& arg);
  bool cmd_info(const std::string& arg);
  bool cmd_print(const std::string& expr);
  bool cmd_set_var(const std::string& arg);
  bool cmd_list(const std::string& arg);
  bool cmd_thread(const std::string& arg);
  bool cmd_disassemble(const std::string& arg);
  bool cmd_layout(const std::string& arg);
  bool cmd_catch(const std::string& arg);
  bool cmd_objects(const std::string& filter);
  bool cmd_object(const std::string& name);
  bool cmd_files(const std::string& path);
  bool cmd_sources();
  bool cmd_wait(const std::string& arg);
  bool cmd_help(const std::string& topic);

  bool print_scopes_filtered(const std::string& filter_scope);

  SessionOptions opts_;
  std::string normalized_local_root_;
  DapClient client_;
  LineSink line_sink_;

  SessionState state_ = SessionState::kInit;
  bool stop_state_stale_ = false;
  nlohmann::json pending_stop_body_;
  bool last_cmd_ok_ = true;
  bool show_pc_on_stop_ = false;
  bool eager_source_fetch_ = false;
  std::string disconnect_reason_;
  LayoutMode layout_ = LayoutMode::Src;

  int active_thread_id_ = 1;
  size_t selected_frame_ = 0;
  std::vector<ThreadInfo> threads_;
  std::vector<FrameInfo> frames_;
  std::vector<DisasmInsn> disasm_;

  int next_bp_num_ = 1;
  std::vector<LineBp> line_bps_;
  std::vector<FuncBp> func_bps_;

  int print_counter_ = 1;
  std::string current_file_;
  std::string last_repeatable_cmd_;
  std::unordered_map<std::string, CachedSource> source_cache_;
  std::list<std::string> source_lru_;
  std::unordered_map<std::string, std::list<std::string>::iterator> source_lru_pos_;
  size_t source_cache_bytes_ = 0;
  std::deque<OutputLine> output_;
  size_t output_bytes_ = 0;
};

std::string normalize_mudlib_path(std::string_view path);

}  // namespace lpcdbg

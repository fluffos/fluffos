#include "lpcdbg/session.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <utility>

namespace lpcdbg {

namespace {

constexpr size_t kMaxOutputLines = 1000;
constexpr size_t kMaxOutputLineBytes = 16 * 1024;
constexpr size_t kMaxOutputBytes = 4 * 1024 * 1024;
constexpr size_t kMaxCachedSources = 32;
constexpr size_t kMaxCachedSourceLines = 200000;
constexpr size_t kCachedSourcePerLineOverhead = 128;
constexpr size_t kMaxCachedSourceBytes = 16 * 1024 * 1024;
constexpr int kMaxExpandedVars = 16;
constexpr size_t kMaxThreads = 1024;
constexpr size_t kMaxFrames = 512;
constexpr size_t kMaxDisasmInsns = 256;
constexpr size_t kMaxScopes = 32;
constexpr size_t kMaxVarsPerScope = 256;
constexpr size_t kMaxListItems = 2048;

std::string j_str(const nlohmann::json& obj, const char* key, std::string_view def = "") {
  if (!obj.is_object()) return std::string(def);
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) return std::string(def);
  return it->get_ref<const std::string&>();
}

int json_val_to_int(const nlohmann::json& val, int def = 0) {
  if (!val.is_number_integer()) return def;
  if (val.is_number_unsigned()) {
    uint64_t u = val.get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) return def;
    return static_cast<int>(u);
  }
  int64_t v = val.get<int64_t>();
  if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return def;
  return static_cast<int>(v);
}

int j_int(const nlohmann::json& obj, const char* key, int def = 0) {
  if (!obj.is_object()) return def;
  auto it = obj.find(key);
  if (it == obj.end()) return def;
  return json_val_to_int(*it, def);
}

int64_t j_int64(const nlohmann::json& obj, const char* key, int64_t def = 0) {
  if (!obj.is_object()) return def;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return def;
  if (it->is_number_unsigned()) {
    uint64_t u = it->get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) return def;
    return static_cast<int64_t>(u);
  }
  return it->get<int64_t>();
}

bool j_bool(const nlohmann::json& obj, const char* key, bool def = false) {
  if (!obj.is_object()) return def;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_boolean()) return def;
  return it->get<bool>();
}

const nlohmann::json& j_obj(const nlohmann::json& obj, const char* key) {
  static const nlohmann::json kEmptyObj = nlohmann::json::object();
  if (!obj.is_object()) return kEmptyObj;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_object()) return kEmptyObj;
  return *it;
}

const nlohmann::json& j_arr(const nlohmann::json& obj, const char* key) {
  static const nlohmann::json kEmptyArr = nlohmann::json::array();
  if (!obj.is_object()) return kEmptyArr;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_array()) return kEmptyArr;
  return *it;
}

std::string dap_err_msg(const nlohmann::json& resp, const std::string& transport_err,
                        std::string_view fallback = "error") {
  if (!transport_err.empty()) return transport_err;
  std::string msg = j_str(resp, "message");
  return msg.empty() ? std::string(fallback) : std::move(msg);
}

std::string trim_copy(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

bool parse_int_strict(std::string_view sv, int& out) {
  std::string s = trim_copy(sv);
  if (s.empty()) return false;
  errno = 0;
  char* end = nullptr;
  long val = std::strtol(s.c_str(), &end, 10);
  if (errno == ERANGE || !end || *end != '\0' || val < std::numeric_limits<int>::min() ||
      val > std::numeric_limits<int>::max()) {
    return false;
  }
  out = static_cast<int>(val);
  return true;
}

std::vector<std::string> split_lines_normalized(std::string_view text) {
  std::vector<std::string> lines;
  if (text.empty()) {
    return lines;
  }
  size_t start = 0;
  while (start <= text.size()) {
    if (lines.size() >= kMaxCachedSourceLines) {
      lines.emplace_back("/* ...[additional lines truncated] */");
      return lines;
    }
    size_t nl = text.find('\n', start);
    std::string_view slice =
        (nl == std::string_view::npos) ? text.substr(start) : text.substr(start, nl - start);
    if (!slice.empty() && slice.back() == '\r') {
      slice.remove_suffix(1);
    }
    lines.emplace_back(slice);
    if (nl == std::string_view::npos) break;
    start = nl + 1;
  }
  // Remove only the single trailing empty slot produced by a terminating `\n`.
  if (!lines.empty() && lines.back().empty() && !text.empty() && text.back() == '\n') {
    lines.pop_back();
  }
  return lines;
}

std::string short_func_name(const std::string& full_name) {
  size_t sp = full_name.find(' ');
  return sp == std::string::npos ? full_name : full_name.substr(0, sp);
}

// Parse optional `hit <cond>` clause; return false if `hit` was given with no condition.
bool match_kw_ci(std::string_view sv, size_t pos, std::string_view kw) {
  if (pos + kw.size() > sv.size()) return false;
  for (size_t k = 0; k < kw.size(); ++k) {
    if (std::tolower(static_cast<unsigned char>(sv[pos + k])) != kw[k]) return false;
  }
  if (pos + kw.size() < sv.size() &&
      !std::isspace(static_cast<unsigned char>(sv[pos + kw.size()]))) {
    return false;
  }
  return true;
}

void skip_quoted_token(std::string_view sv, size_t& i) {
  char const q = sv[i++];
  while (i < sv.size()) {
    char const c = sv[i++];
    if (c == '\\' && i < sv.size()) {
      ++i;
      continue;
    }
    if (c == q) break;
  }
}

static bool parse_quoted_log_segment(std::string_view sv, size_t& i, std::string& decoded,
                                     std::string& err) {
  ++i;  // consume opening '"'
  decoded.clear();
  bool closed = false;
  while (i < sv.size()) {
    char const sc = sv[i++];
    if (sc == '"') {
      closed = true;
      break;
    }
    if (sc == '\\' && i < sv.size()) {
      char const esc = sv[i++];
      switch (esc) {
        case 'n':
          decoded += '\n';
          break;
        case 'r':
          decoded += '\r';
          break;
        case 't':
          decoded += '\t';
          break;
        case '"':
          decoded += '"';
          break;
        case '\\':
          decoded += '\\';
          break;
        default:
          decoded += '\\';
          decoded += esc;
          break;
      }
    } else {
      decoded += sc;
    }
  }
  if (!closed) {
    err = "Unterminated quoted string after 'log'.";
    return false;
  }
  if (decoded.empty()) {
    err = "Empty message after 'log'.";
    return false;
  }
  return true;
}

static std::string format_bp_log_display(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (char ch : raw) {
    switch (ch) {
      case '\\':
        out += "\\\\";
        break;
      case '"':
        out += "\\\"";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        out.push_back(ch);
        break;
    }
  }
  return out;
}

bool parse_bp_clauses(const std::string& raw, std::string& target, std::string& cond,
                      std::string& hit_cond, std::string& log_msg, std::string& err) {
  target.clear();
  cond.clear();
  hit_cond.clear();
  log_msg.clear();
  err.clear();

  enum class Clause : uint8_t { kTarget, kIf, kHit, kLog };
  Clause active = Clause::kTarget;
  bool seen[4] = {false, false, false, false};

  std::string_view sv(raw);
  size_t seg_start = 0;
  size_t i = 0;
  int depth = 0;

  auto commit_seg = [&](Clause cl, std::string_view seg) -> bool {
    std::string trimmed = trim_copy(seg);
    switch (cl) {
      case Clause::kTarget:
        target = std::move(trimmed);
        return true;
      case Clause::kIf:
        if (trimmed.empty()) {
          err = "Missing expression after 'if'.";
          return false;
        }
        cond = std::move(trimmed);
        return true;
      case Clause::kHit:
        if (trimmed.empty()) {
          err = "Missing condition after 'hit'.";
          return false;
        }
        hit_cond = std::move(trimmed);
        return true;
      case Clause::kLog:
        if (trimmed.empty()) {
          err = "Missing message after 'log'.";
          return false;
        }
        log_msg = std::move(trimmed);
        return true;
    }
    return true;
  };

  auto enter_kw = [&](Clause cl, size_t kw_len) -> bool {
    size_t idx = static_cast<size_t>(cl);
    if (seen[idx]) {
      const char* name = (cl == Clause::kIf) ? "if" : (cl == Clause::kHit ? "hit" : "log");
      err = std::string("Duplicate '") + name + "' clause.";
      return false;
    }
    seen[idx] = true;
    i += kw_len;
    while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
    active = cl;
    seg_start = i;
    return true;
  };

  while (i < sv.size()) {
    char const c = sv[i];
    if (c == '"' || c == '\'') {
      skip_quoted_token(sv, i);
      continue;
    }
    if (c == '(' || c == '[' || c == '{') {
      ++depth;
      ++i;
      continue;
    }
    if (c == ')' || c == ']' || c == '}') {
      if (depth > 0) --depth;
      ++i;
      continue;
    }
    if (depth == 0 && (i == 0 || std::isspace(static_cast<unsigned char>(sv[i - 1])))) {
      auto has_nonspace_after = [&](size_t pos) {
        while (pos < sv.size() && std::isspace(static_cast<unsigned char>(sv[pos]))) ++pos;
        return pos < sv.size();
      };
      Clause next_cl = active;
      size_t kw_len = 0;
      if (match_kw_ci(sv, i, "if")) {
        next_cl = Clause::kIf;
        kw_len = 2;
      } else if (match_kw_ci(sv, i, "hit") && (i > 0 || has_nonspace_after(i + 3))) {
        next_cl = Clause::kHit;
        kw_len = 3;
      } else if (match_kw_ci(sv, i, "log") && (i > 0 || has_nonspace_after(i + 3))) {
        next_cl = Clause::kLog;
        kw_len = 3;
      }
      if (kw_len > 0) {
        if (!commit_seg(active, sv.substr(seg_start, i - seg_start))) return false;
        if (!enter_kw(next_cl, kw_len)) return false;
        if (next_cl != Clause::kLog) continue;
        if (i >= sv.size()) {
          err = "Missing message after 'log'.";
          return false;
        }
        if (sv[i] != '"') {
          return commit_seg(Clause::kLog, sv.substr(i));
        }
        if (!parse_quoted_log_segment(sv, i, log_msg, err)) return false;
        while (i < sv.size() && std::isspace(static_cast<unsigned char>(sv[i]))) ++i;
        if (i >= sv.size()) return true;
        if (match_kw_ci(sv, i, "if")) {
          if (!enter_kw(Clause::kIf, 2)) return false;
          continue;
        }
        if (match_kw_ci(sv, i, "hit")) {
          if (!enter_kw(Clause::kHit, 3)) return false;
          continue;
        }
        if (match_kw_ci(sv, i, "log")) {
          err = "Duplicate 'log' clause.";
          return false;
        }
        err = "Unexpected text after quoted 'log' message.";
        return false;
      }
    }
    ++i;
  }

  return commit_seg(active, sv.substr(seg_start));
}

bool is_rejected_bp_msg(std::string_view msg) {
  if (msg.empty()) return false;
  std::string lower;
  lower.reserve(msg.size());
  for (char c : msg) {
    lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
  }
  if (lower.compare(0, 7, "pending") == 0 || lower == "unverified" ||
      lower.find("not loaded") != std::string::npos ||
      lower.find("not yet loaded") != std::string::npos ||
      lower.find("pending until") != std::string::npos) {
    return false;
  }
  return true;
}

constexpr std::array<std::string_view, 49> kCommands = {{
    "b",       "backtrace", "break",    "bt",     "c",       "catch",  "continue", "d",
    "delete",  "detach",    "disas",    "disassemble", "down", "eval",  "f",        "fb",
    "files",   "fin",       "finish",   "frame",  "h",       "help",   "i",        "info",
    "l",       "layout",    "list",     "n",      "next",    "nexti",  "ni",       "object",
    "objects", "p",         "pause",    "print",  "q",       "quit",   "s",        "set",
    "si",      "sources",   "step",     "stepi",  "t",       "thread", "up",       "wait",
    "where",
}};

}  // namespace

std::string normalize_mudlib_path(std::string_view path) {
  std::string out;
  out.reserve(path.size() + 1);
  bool prev_slash = false;
  for (char ch : path) {
    char c = (ch == '\\') ? '/' : ch;
    if (c == '/') {
      if (!prev_slash) {
        out.push_back('/');
        prev_slash = true;
      }
    } else {
      out.push_back(c);
      prev_slash = false;
    }
  }
  if (!out.empty() && out.front() != '/') {
    out.insert(out.begin(), '/');
  }
  return out;
}

std::string DebugSession::canonical_bp_key(std::string_view mudlib_path) {
  std::string norm = normalize_mudlib_path(mudlib_path);
  while (!norm.empty() && norm.front() == '/') norm.erase(norm.begin());
  while (!norm.empty() && norm.back() == '/') norm.pop_back();
  if (norm.size() > 4 && norm.compare(norm.size() - 4, 4, ".lpc") == 0) {
    norm.resize(norm.size() - 4);
  } else if (norm.size() > 2 && norm.compare(norm.size() - 2, 2, ".c") == 0) {
    norm.resize(norm.size() - 2);
  }
  return norm;
}

std::string DebugSession::to_mudlib_path(std::string_view path) const {
  std::string norm = normalize_mudlib_path(path);
  if (!normalized_local_root_.empty()) {
    if (norm == normalized_local_root_) {
      return "/";
    }
    if (norm.size() > normalized_local_root_.size() &&
        norm.compare(0, normalized_local_root_.size(), normalized_local_root_) == 0 &&
        norm[normalized_local_root_.size()] == '/') {
      norm.erase(0, normalized_local_root_.size());
    }
  }
  return norm;
}

std::vector<std::string> DebugSession::complete_command(std::string_view prefix) {
  std::vector<std::string> matches;
  for (std::string_view cmd : kCommands) {
    if (cmd.size() >= prefix.size() && cmd.compare(0, prefix.size(), prefix) == 0) {
      matches.emplace_back(cmd);
    }
  }
  return matches;
}

DebugSession::DebugSession(SessionOptions opts) : opts_(std::move(opts)) {
  if (!opts_.local_root.empty()) {
    normalized_local_root_ = normalize_mudlib_path(opts_.local_root);
    while (normalized_local_root_.size() > 1 && normalized_local_root_.back() == '/') {
      normalized_local_root_.pop_back();
    }
    if (normalized_local_root_ == "/") {
      normalized_local_root_.clear();
    }
  }
}

DebugSession::~DebugSession() {
  try {
    disconnect();
  } catch (...) {
  }
}

void DebugSession::log(const std::string& text, MsgLevel level) {
  auto push_ol = [&](OutputLine ol) {
    while (!output_.empty() && (output_.size() >= kMaxOutputLines ||
                               output_bytes_ + ol.text.size() > kMaxOutputBytes)) {
      output_bytes_ -= output_.front().text.size();
      output_.pop_front();
    }
    if (line_sink_) {
      line_sink_(ol);
    }
    output_bytes_ += ol.text.size();
    output_.push_back(std::move(ol));
  };

  size_t pos = 0;
  size_t emitted = 0;
  while (pos <= text.size()) {
    size_t nl = text.find('\n', pos);
    if (nl == std::string::npos && pos == text.size() && emitted > 0) {
      break;
    }
    if (emitted >= kMaxOutputLines) {
      push_ol({"...[additional lines truncated]", MsgLevel::Info});
      break;
    }
    std::string_view slice = (nl == std::string::npos)
                                 ? std::string_view(text).substr(pos)
                                 : std::string_view(text).substr(pos, nl - pos);
    if (!slice.empty() && slice.back() == '\r') {
      slice.remove_suffix(1);
    }
    ++emitted;
    std::string line_text;
    if (slice.size() > kMaxOutputLineBytes) {
      line_text.assign(slice.data(), kMaxOutputLineBytes);
      line_text += " ...[truncated]";
    } else {
      line_text.assign(slice.data(), slice.size());
    }
    push_ol({std::move(line_text), level});
    if (nl == std::string::npos) break;
    pos = nl + 1;
  }
}

void DebugSession::set_eager_source_fetch(bool on) {
  eager_source_fetch_ = on;
  if (on && !current_file_.empty() &&
      source_cache_.find(current_file_) == source_cache_.end()) {
    const FrameInfo* cur = current_frame();
    int ref = (cur && !cur->path.empty() &&
               canonical_bp_key(to_mudlib_path(cur->path)) == canonical_bp_key(current_file_))
                  ? cur->source_ref
                  : 0;
    ensure_source(current_file_, ref);
  }
}

bool DebugSession::send_req(const std::string& cmd, const nlohmann::json& args,
                            nlohmann::json& out_resp, std::string& err) {
  if (!client_.is_connected()) {
    (void)process_events(false);
    err = "Not connected to debugger server";
    return false;
  }
  bool ok = client_.request(cmd, args, opts_.timeout_ms, out_resp, err);
  if (!ok && !client_.is_connected()) {
    (void)process_events(false);
  }
  return ok;
}

const FrameInfo* DebugSession::current_frame() const {
  if (frames_.empty()) return nullptr;
  size_t idx = std::min(selected_frame_, frames_.size() - 1);
  return &frames_[idx];
}

const CachedSource* DebugSession::current_source() const {
  if (current_file_.empty()) return nullptr;
  auto it = source_cache_.find(current_file_);
  if (it == source_cache_.end()) return nullptr;
  return &it->second;
}

void DebugSession::reset_session_state() {
  clear_paused_state();
  clear_source_cache();
  state_ = SessionState::kInit;
  disconnect_reason_.clear();
  last_cmd_ok_ = true;
  show_pc_on_stop_ = false;
  threads_.clear();
  line_bps_.clear();
  func_bps_.clear();
  next_bp_num_ = 1;
  print_counter_ = 1;
  current_file_.clear();
  last_repeatable_cmd_.clear();
  output_.clear();
  output_bytes_ = 0;
}

void DebugSession::clear_paused_state(bool clear_disasm) {
  active_thread_id_ = 1;
  selected_frame_ = 0;
  frames_.clear();
  if (clear_disasm) {
    disasm_.clear();
  }
  stop_state_stale_ = false;
  pending_stop_body_ = nlohmann::json();
}

void DebugSession::enter_detached_error(std::string reason) {
  clear_paused_state();
  if (is_detached()) {
    return;
  }
  state_ = SessionState::kDetachedError;
  disconnect_reason_ =
      reason.empty() ? std::string("Debugger connection closed unexpectedly.") : std::move(reason);
  log(disconnect_reason_, MsgLevel::Error);
}

bool DebugSession::connect_and_attach(std::string& err) {
  reset_session_state();

  if (!client_.connect(opts_.host, opts_.port, err, opts_.timeout_ms)) {
    return false;
  }

  nlohmann::json resp;
  if (!send_req("initialize",
                {{"clientID", "lpcdbg"}, {"linesStartAt1", true}, {"columnsStartAt1", true}}, resp,
                err)) {
    client_.close();
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    err = dap_err_msg(resp, "", "initialize failed");
    client_.close();
    return false;
  }

  nlohmann::json attach_args = nlohmann::json::object();
  if (!opts_.token.empty()) {
    attach_args["token"] = opts_.token;
  }
  if (!opts_.local_root.empty()) {
    attach_args["localRoot"] = opts_.local_root;
  }

  if (!send_req("attach", attach_args, resp, err)) {
    client_.close();
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    err = dap_err_msg(resp, "", "attach failed");
    client_.close();
    return false;
  }

  nlohmann::json init_evt;
  if (!client_.wait_event("initialized", opts_.timeout_ms, init_evt, err)) {
    client_.close();
    return false;
  }

  if (!send_req("configurationDone", nlohmann::json::object(), resp, err)) {
    client_.close();
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    err = dap_err_msg(resp, "", "configurationDone failed");
    client_.close();
    return false;
  }

  state_ = SessionState::kRunning;
  refresh_threads();
  std::string noun = (threads_.size() == 1) ? "thread" : "threads";
  log("FluffOS LPC Debugger (lpcdbg) connected to " + opts_.host + ":" +
          std::to_string(opts_.port) + " (" + std::to_string(threads_.size()) + " " + noun + ").",
      MsgLevel::Success);
  return true;
}

void DebugSession::disconnect() {
  (void)process_events(false);
  bool rpc_ok = false;
  std::string err;
  if (is_attached() && client_.is_connected()) {
    nlohmann::json resp;
    if (client_.request("disconnect", {{"terminateDebuggee", false}}, 1500, resp, err)) {
      rpc_ok = j_bool(resp, "success", false);
      if (!rpc_ok) {
        err = dap_err_msg(resp, err, "disconnect failed");
      }
    }
  }
  client_.close();
  clear_source_cache();
  if (is_attached()) {
    clear_paused_state();
    if (rpc_ok) {
      state_ = SessionState::kDetachedClean;
      log("Detached cleanly from " + opts_.host + ":" + std::to_string(opts_.port) + ".",
          MsgLevel::Success);
    } else {
      enter_detached_error(std::move(err));
    }
  }
}

void DebugSession::handle_stopped_event(const nlohmann::json& body, bool refresh_state) {
  if (!is_attached() || !is_connected()) {
    return;
  }
  clear_paused_state(false);
  state_ = SessionState::kPaused;
  selected_frame_ = 0;
  active_thread_id_ = j_int(body, "threadId", 1);
  pending_stop_body_ = body;
  stop_state_stale_ = true;
  if (!refresh_state) {
    return;
  }
  (void)ensure_paused_frames();
}

bool DebugSession::ensure_paused_frames() {
  if (!is_paused() || !is_connected()) {
    return false;
  }
  if (!stop_state_stale_) {
    return true;
  }
  stop_state_stale_ = false;
  nlohmann::json body = std::move(pending_stop_body_);
  pending_stop_body_ = nlohmann::json();

  bool want_pc = show_pc_on_stop_;
  show_pc_on_stop_ = false;
  if (!refresh_threads() || is_detached() || !is_connected() ||
      !refresh_frames(active_thread_id_) || is_detached() || !is_connected()) {
    if (is_paused() && is_connected()) {
      stop_state_stale_ = true;
      pending_stop_body_ = std::move(body);
      show_pc_on_stop_ = want_pc;
    }
    return false;
  }
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    std::string derr;
    (void)refresh_disasm(16, true, derr);
    if (is_detached() || !is_connected()) return false;
  } else {
    disasm_.clear();
  }

  std::string reason = j_str(body, "reason", "paused");
  const FrameInfo* top = current_frame();
  std::string loc_str = top ? (top->path + ":" + std::to_string(top->line)) : "<unknown>";
  std::string fn = top ? (short_func_name(top->name) + " ()") : "<unknown>";

  if (reason == "breakpoint" || reason == "function breakpoint") {
    const auto& hit_ids = j_arr(body, "hitBreakpointIds");
    if (!hit_ids.empty()) {
      int dap_id = json_val_to_int(hit_ids[0], -1);
      if (dap_id > 0) {
        int user_num = dap_id;
        bool is_func = (reason == "function breakpoint");
        for (const auto& bp : line_bps_) {
          if (bp.dap_id == dap_id) {
            user_num = bp.num;
            is_func = false;
            break;
          }
        }
        for (const auto& fbp : func_bps_) {
          if (fbp.dap_id == dap_id) {
            user_num = fbp.num;
            is_func = true;
            break;
          }
        }
        std::string prefix = is_func ? "Function breakpoint " : "Breakpoint ";
        log(prefix + std::to_string(user_num) + ", " + fn + " at " + loc_str, MsgLevel::Warn);
        return true;
      }
    }
    std::string desc = j_str(body, "description");
    if (!desc.empty()) {
      log("Stopped (" + desc + "), " + fn + " at " + loc_str, MsgLevel::Warn);
      return true;
    }
  } else if (reason == "exception") {
    nlohmann::json exc_resp;
    std::string err;
    std::string desc = j_str(body, "text", "LPC runtime error");
    std::string mode;
    if (send_req("exceptionInfo", {{"threadId", active_thread_id_}}, exc_resp, err) &&
        j_bool(exc_resp, "success", false)) {
      const auto& eb = j_obj(exc_resp, "body");
      std::string edesc = j_str(eb, "description");
      if (!edesc.empty()) desc = std::move(edesc);
      mode = j_str(eb, "breakMode");
    }
    if (is_detached() || !is_connected()) return false;
    log("Exception (" + (mode.empty() ? std::string("caught/uncaught") : std::move(mode)) + "): " +
            desc + " at " + fn + " (" + loc_str + ")",
        MsgLevel::Error);
    return true;
  }

  std::string extra;
  if (top && !top->ip_ref.empty() &&
      (want_pc || layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm)) {
    extra = "  (" + top->ip_ref + ")";
  }
  log(fn + " at " + loc_str + extra, MsgLevel::Normal);
  return true;
}

void DebugSession::handle_event(const nlohmann::json& ev, bool allow_rpcs,
                              bool* need_source_refresh) {
  std::string name = j_str(ev, "event");
  const nlohmann::json& body = j_obj(ev, "body");

  if (name == "breakpoint") {
    const auto& bp = j_obj(body, "breakpoint");
    if (!bp.empty()) {
      int dap_id = j_int(bp, "id", -1);
      bool ver = j_bool(bp, "verified", false);
      int line = j_int(bp, "line", 0);
      std::string msg = j_str(bp, "message");
      if (dap_id > 0) {
        std::string cur_key =
            current_file_.empty() ? std::string() : canonical_bp_key(current_file_);
        bool hit_current_bp = false;
        std::vector<std::string> non_cur_keys;
        for (auto& lbp : line_bps_) {
          if (lbp.dap_id == dap_id) {
            lbp.verified = ver;
            if (line > 0) lbp.line = line;
            lbp.message = msg;
            if (!cur_key.empty() && lbp.bp_key == cur_key) {
              hit_current_bp = true;
            } else if (!lbp.bp_key.empty() &&
                       std::find(non_cur_keys.begin(), non_cur_keys.end(), lbp.bp_key) ==
                           non_cur_keys.end()) {
              non_cur_keys.push_back(lbp.bp_key);
            }
          }
        }
        for (const auto& k : non_cur_keys) {
          invalidate_sources_by_bp_key(k);
        }
        if (hit_current_bp) {
          invalidate_sources_by_bp_key(cur_key);
          if (allow_rpcs && eager_source_fetch_) {
            if (need_source_refresh) {
              *need_source_refresh = true;
            } else {
              (void)ensure_source(current_file_, 0, true);
            }
          }
        }
        for (auto& fbp : func_bps_) {
          if (fbp.dap_id == dap_id) {
            fbp.verified = ver;
            fbp.message = msg;
          }
        }
      }
    }
  } else if (name == "stopped") {
    handle_stopped_event(body, allow_rpcs);
  } else if (name == "continued") {
    clear_paused_state();
    if (is_attached()) {
      state_ = SessionState::kRunning;
    }
  } else if (name == "output") {
    std::string text = j_str(body, "output");
    if (!text.empty()) {
      std::string cat = j_str(body, "category", "console");
      log(text, cat == "stderr" ? MsgLevel::Warn : MsgLevel::Info);
    }
  } else if (name == "terminated" || name == "_closed") {
    if (name == "terminated") {
      client_.close();
    }
    std::string reason = j_str(body, "reason", "Debugger server closed connection.");
    enter_detached_error(reason.empty() ? std::string("Debugger connection closed.")
                                        : std::move(reason));
  }
}

bool DebugSession::process_events(bool allow_rpcs) {
  std::vector<nlohmann::json> batch;
  nlohmann::json ev;
  while (batch.size() < kMaxQueuedEvents && client_.pop_event(ev)) {
    batch.push_back(std::move(ev));
  }
  bool had_events = !batch.empty();
  if (!batch.empty()) {
    std::vector<bool> skip_stop_refresh(batch.size(), false);
    bool later_exec = false;
    for (size_t idx = batch.size(); idx-- > 0;) {
      std::string en = j_str(batch[idx], "event");
      bool is_exec =
          (en == "stopped" || en == "continued" || en == "terminated" || en == "_closed");
      if (en == "stopped" && later_exec) {
        skip_stop_refresh[idx] = true;
      }
      if (is_exec) {
        later_exec = true;
      }
    }

    bool need_source_refresh = false;
    for (size_t idx = 0; idx < batch.size(); ++idx) {
      if (is_detached()) break;
      if (skip_stop_refresh[idx]) {
        handle_stopped_event(j_obj(batch[idx], "body"), false);
      } else {
        handle_event(batch[idx], allow_rpcs, &need_source_refresh);
        if (need_source_refresh && allow_rpcs && !current_file_.empty() &&
            j_str(batch[idx], "event") == "stopped" &&
            source_cache_.find(current_file_) != source_cache_.end()) {
          need_source_refresh = false;
        }
      }
    }
    if (allow_rpcs && need_source_refresh && !is_detached() && is_connected() &&
        eager_source_fetch_ && !current_file_.empty()) {
      (void)ensure_source(current_file_, 0, true);
    }
  }
  if (allow_rpcs && is_paused() && stop_state_stale_) {
    if (ensure_paused_frames()) {
      had_events = true;
    }
  }
  return had_events;
}

bool DebugSession::wait_for_stop(int timeout_ms, std::string* out_err) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  bool need_source_refresh = false;
  auto flush_deferred_source = [&]() {
    if (need_source_refresh && !is_detached() && is_connected() && eager_source_fetch_ &&
        !current_file_.empty() && source_cache_.find(current_file_) == source_cache_.end()) {
      (void)ensure_source(current_file_, 0, true);
    }
  };

  while (true) {
    if (client_.is_interrupted()) {
      if (out_err) *out_err = "Interrupted";
      return false;
    }
    auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (rem.count() <= 0) {
      if (out_err) *out_err = "Timed out";
      flush_deferred_source();
      return false;
    }

    nlohmann::json ev;
    if (client_.pop_event(ev)) {
      std::string ename = j_str(ev, "event");
      handle_event(ev, true, &need_source_refresh);
      if (ename == "stopped") {
        bool ok = is_connected() && !is_detached();
        if (ok) flush_deferred_source();
        return ok;
      }
      if (ename == "_closed" || ename == "terminated") return false;
      continue;
    }

    std::string err;
    if (!client_.wait_any_event(static_cast<int>(rem.count()), ev, err)) {
      if (out_err) *out_err = err;
      (void)process_events(false);
      if (err != "Interrupted") {
        flush_deferred_source();
      }
      return false;
    }
    std::string ename = j_str(ev, "event");
    handle_event(ev, true, &need_source_refresh);
    if (ename == "stopped") {
      bool ok = is_connected() && !is_detached();
      if (ok) flush_deferred_source();
      return ok;
    }
    if (ename == "_closed" || ename == "terminated") return false;
  }
}

bool DebugSession::refresh_threads() {
  nlohmann::json resp;
  std::string err;
  if (!send_req("threads", nlohmann::json::object(), resp, err) ||
      !j_bool(resp, "success", false)) {
    threads_.clear();
    return false;
  }
  threads_.clear();
  const auto& body = j_obj(resp, "body");
  for (const auto& t : j_arr(body, "threads")) {
    if (!t.is_object()) continue;
    if (threads_.size() >= kMaxThreads) break;
    threads_.push_back({j_int(t, "id", 0), j_str(t, "name")});
  }
  return true;
}

void DebugSession::touch_source(const std::string& key) {
  auto pos_it = source_lru_pos_.find(key);
  if (pos_it != source_lru_pos_.end()) {
    source_lru_.splice(source_lru_.begin(), source_lru_, pos_it->second);
    return;
  }
  source_lru_.push_front(key);
  source_lru_pos_[key] = source_lru_.begin();
}

void DebugSession::evict_sources_if_needed() {
  while ((source_cache_.size() > kMaxCachedSources || source_cache_bytes_ > kMaxCachedSourceBytes) &&
         !source_lru_.empty()) {
    std::string victim = std::move(source_lru_.back());
    source_lru_.pop_back();
    source_lru_pos_.erase(victim);
    auto it = source_cache_.find(victim);
    if (it != source_cache_.end()) {
      source_cache_bytes_ -= it->second.raw_bytes;
      source_cache_.erase(it);
    }
  }
}

void DebugSession::erase_cached_source(const std::string& key) {
  auto pos_it = source_lru_pos_.find(key);
  if (pos_it != source_lru_pos_.end()) {
    source_lru_.erase(pos_it->second);
    source_lru_pos_.erase(pos_it);
  }
  auto it = source_cache_.find(key);
  if (it != source_cache_.end()) {
    source_cache_bytes_ -= it->second.raw_bytes;
    source_cache_.erase(it);
  }
}

void DebugSession::invalidate_sources_by_bp_key(const std::string& bp_key) {
  if (bp_key.empty()) return;
  std::vector<std::string> doomed;
  for (const auto& [k, src] : source_cache_) {
    if (src.bp_key == bp_key) {
      doomed.push_back(k);
    }
  }
  for (const auto& k : doomed) {
    erase_cached_source(k);
  }
}

void DebugSession::clear_source_cache() {
  source_cache_.clear();
  source_lru_.clear();
  source_lru_pos_.clear();
  source_cache_bytes_ = 0;
}

bool DebugSession::fetch_source_via_dap(const std::string& path, int source_ref,
                                        std::string& out_content) {
  nlohmann::json resp;
  std::string err;

  if (source_ref > 0) {
    nlohmann::json src_obj = {{"sourceReference", source_ref}};
    if (!path.empty()) {
      src_obj["path"] = path;
    }
    nlohmann::json args = {{"sourceReference", source_ref}, {"source", std::move(src_obj)}};
    if (send_req("source", args, resp, err) && j_bool(resp, "success", false)) {
      const auto& b = j_obj(resp, "body");
      auto it = b.find("content");
      if (it != b.end() && it->is_string()) {
        out_content = it->get_ref<const std::string&>();
        return true;
      }
    }
  }

  if (!path.empty()) {
    nlohmann::json args = {{"path", path}, {"source", {{"path", path}}}};
    if (send_req("source", args, resp, err) && j_bool(resp, "success", false)) {
      const auto& b = j_obj(resp, "body");
      auto it = b.find("content");
      if (it != b.end() && it->is_string()) {
        out_content = it->get_ref<const std::string&>();
        return true;
      }
    }
  }

  return false;
}

const CachedSource* DebugSession::ensure_source(const std::string& raw_path, int source_ref,
                                                bool force_refresh) {
  std::string path = raw_path.empty() ? "" : to_mudlib_path(raw_path);
  std::string key =
      path.empty() ? (source_ref > 0 ? ("<source:" + std::to_string(source_ref) + ">") : "")
                   : path;
  if (key.empty()) {
    return nullptr;
  }

  if (!force_refresh) {
    auto it = source_cache_.find(key);
    if (it != source_cache_.end()) {
      touch_source(key);
      return &it->second;
    }
  }

  std::string content;
  if (!fetch_source_via_dap(path, source_ref, content)) {
    return nullptr;
  }

  CachedSource src;
  src.path = key;
  src.bp_key = path.empty() ? std::string() : canonical_bp_key(path);
  src.lines = split_lines_normalized(content);
  src.raw_bytes = content.size() + src.lines.size() * kCachedSourcePerLineOverhead;

  auto existing = source_cache_.find(key);
  if (existing != source_cache_.end()) {
    source_cache_bytes_ -= existing->second.raw_bytes;
    existing->second = std::move(src);
    source_cache_bytes_ += existing->second.raw_bytes;
    touch_source(key);
    evict_sources_if_needed();
    auto it2 = source_cache_.find(key);
    return it2 != source_cache_.end() ? &it2->second : nullptr;
  }

  source_cache_bytes_ += src.raw_bytes;
  (void)source_cache_.emplace(key, std::move(src));
  touch_source(key);
  evict_sources_if_needed();
  auto it2 = source_cache_.find(key);
  return it2 != source_cache_.end() ? &it2->second : nullptr;
}

bool DebugSession::refresh_frames(int thread_id) {
  frames_.clear();
  nlohmann::json resp;
  std::string err;
  if (!send_req("stackTrace", {{"threadId", thread_id}}, resp, err)) {
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    return true;
  }

  const auto& body = j_obj(resp, "body");
  for (const auto& f : j_arr(body, "stackFrames")) {
    if (!f.is_object()) continue;
    if (frames_.size() >= kMaxFrames) break;
    FrameInfo fi;
    fi.id = j_int(f, "id", 0);
    fi.name = j_str(f, "name");
    fi.line = j_int(f, "line", 0);
    fi.ip_ref = j_str(f, "instructionPointerReference");
    const auto& src_obj = j_obj(f, "source");
    if (!src_obj.empty()) {
      fi.path = j_str(src_obj, "path");
      fi.source_ref = j_int(src_obj, "sourceReference", 0);
    }
    frames_.push_back(std::move(fi));
  }

  selected_frame_ = 0;
  if (!frames_.empty() && !frames_[0].path.empty()) {
    current_file_ = to_mudlib_path(frames_[0].path);
    if (eager_source_fetch_) {
      ensure_source(current_file_, frames_[0].source_ref);
    }
  }
  return true;
}

bool DebugSession::refresh_disasm(int count, bool allow_cache, std::string& err) {
  const FrameInfo* fr = current_frame();
  if (!fr || fr->ip_ref.empty()) {
    disasm_.clear();
    err = "No instruction pointer reference on selected frame.";
    return false;
  }

  if (allow_cache && !disasm_.empty()) {
    for (size_t i = 0; i < disasm_.size(); ++i) {
      if (disasm_[i].address == fr->ip_ref) {
        size_t after = disasm_.size() - 1 - i;
        if ((i >= 2 && after >= 2) || disasm_.size() < static_cast<size_t>(count)) {
          return true;
        }
        break;
      }
    }
  }

  disasm_.clear();
  nlohmann::json resp;
  if (!send_req("disassemble",
                {{"memoryReference", fr->ip_ref},
                 {"instructionOffset", -(count / 3)},
                 {"instructionCount", count}},
                resp, err) ||
      !j_bool(resp, "success", false)) {
    err = "disassemble failed: " + dap_err_msg(resp, err);
    return false;
  }

  const auto& body = j_obj(resp, "body");
  for (const auto& ins : j_arr(body, "instructions")) {
    if (!ins.is_object()) continue;
    if (j_str(ins, "presentationHint") == "invalid") continue;
    if (disasm_.size() >= kMaxDisasmInsns) break;
    DisasmInsn di;
    di.address = j_str(ins, "address");
    di.bytes = j_str(ins, "instructionBytes");
    di.instruction = j_str(ins, "instruction");
    di.symbol = j_str(ins, "symbol");
    di.line = j_int(ins, "line", 0);
    const auto& loc = j_obj(ins, "location");
    if (!loc.empty()) {
      di.path = j_str(loc, "path");
    }
    disasm_.push_back(std::move(di));
  }
  return true;
}

bool DebugSession::sync_line_breakpoints(const std::string& bp_key) {
  std::vector<size_t> indices;
  std::string req_path;
  nlohmann::json req_bps = nlohmann::json::array();
  for (size_t i = 0; i < line_bps_.size(); ++i) {
    if (line_bps_[i].bp_key == bp_key) {
      indices.push_back(i);
      if (req_path.empty() || line_bps_[i].path.find(".lpc") != std::string::npos) {
        req_path = line_bps_[i].path;
      }
      nlohmann::json entry = {{"line", line_bps_[i].req_line}};
      if (!line_bps_[i].hit_condition.empty()) {
        entry["hitCondition"] = line_bps_[i].hit_condition;
      }
      if (!line_bps_[i].condition.empty()) {
        entry["condition"] = line_bps_[i].condition;
      }
      if (!line_bps_[i].log_message.empty()) {
        entry["logMessage"] = line_bps_[i].log_message;
      }
      req_bps.push_back(std::move(entry));
    }
  }
  if (req_path.empty()) {
    req_path = "/" + bp_key;
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setBreakpoints",
                {{"source", {{"path", std::move(req_path)}}}, {"breakpoints", std::move(req_bps)}},
                resp, err)) {
    log("setBreakpoints error: " + err, MsgLevel::Error);
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    log("setBreakpoints failed: " + dap_err_msg(resp, ""), MsgLevel::Error);
    return false;
  }

  const auto& body = j_obj(resp, "body");
  const auto& res_bps = j_arr(body, "breakpoints");
  for (size_t k = 0; k < indices.size() && k < res_bps.size(); ++k) {
    if (!res_bps[k].is_object()) continue;
    auto& target = line_bps_[indices[k]];
    const auto& rb = res_bps[k];
    int rb_id = j_int(rb, "id", 0);
    if (rb_id > 0) target.dap_id = rb_id;
    target.verified = j_bool(rb, "verified", false);
    int actual = j_int(rb, "line", 0);
    if (actual > 0) {
      target.line = actual;
    }
    target.message = j_str(rb, "message");
  }
  return true;
}

bool DebugSession::sync_func_breakpoints() {
  nlohmann::json req_bps = nlohmann::json::array();
  for (const auto& fbp : func_bps_) {
    nlohmann::json entry = {{"name", fbp.name}};
    if (!fbp.hit_condition.empty()) {
      entry["hitCondition"] = fbp.hit_condition;
    }
    if (!fbp.condition.empty()) {
      entry["condition"] = fbp.condition;
    }
    if (!fbp.log_message.empty()) {
      entry["logMessage"] = fbp.log_message;
    }
    req_bps.push_back(std::move(entry));
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setFunctionBreakpoints", {{"breakpoints", std::move(req_bps)}}, resp, err)) {
    log("setFunctionBreakpoints error: " + err, MsgLevel::Error);
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    log("setFunctionBreakpoints failed: " + dap_err_msg(resp, ""), MsgLevel::Error);
    return false;
  }

  const auto& body = j_obj(resp, "body");
  const auto& res_bps = j_arr(body, "breakpoints");
  for (size_t i = 0; i < func_bps_.size() && i < res_bps.size(); ++i) {
    if (!res_bps[i].is_object()) continue;
    int rb_id = j_int(res_bps[i], "id", 0);
    if (rb_id > 0) func_bps_[i].dap_id = rb_id;
    func_bps_[i].verified = j_bool(res_bps[i], "verified", false);
    func_bps_[i].message = j_str(res_bps[i], "message");
  }
  return true;
}

bool DebugSession::cmd_break(const std::string& raw_arg, bool force_func) {
  std::string trimmed = trim_copy(raw_arg);
  if (trimmed.empty()) {
    log("Usage: b [file:]line [if <expr>] [hit <cond>] [log <msg>]  or  fb <func> [if <expr>] [hit <cond>] [log <msg>]",
        MsgLevel::Warn);
    return false;
  }
  std::string spec, cond_expr, hit_cond, log_msg, parse_err;
  if (!parse_bp_clauses(trimmed, spec, cond_expr, hit_cond, log_msg, parse_err)) {
    log(parse_err, MsgLevel::Warn);
    return false;
  }
  if (spec.empty()) {
    log("Missing breakpoint target before clauses.", MsgLevel::Warn);
    return false;
  }

  int parsed_line = 0;
  bool is_line_bp = false;
  std::string path;

  if (!force_func) {
    if (parse_int_strict(spec, parsed_line)) {
      if (current_file_.empty()) {
        log("No current file selected. Use 'b <file>:<line>'.", MsgLevel::Warn);
        return false;
      }
      path = current_file_;
      is_line_bp = true;
    } else {
      size_t colon = spec.rfind(':');
      if (colon != std::string::npos && (colon == 0 || spec[colon - 1] != ':')) {
        std::string_view line_part = std::string_view(spec).substr(colon + 1);
        if (!parse_int_strict(line_part, parsed_line)) {
          log("Invalid line number in breakpoint specification.", MsgLevel::Warn);
          return false;
        }
        std::string raw_path = trim_copy(std::string_view(spec).substr(0, colon));
        path = raw_path.empty() ? current_file_ : to_mudlib_path(raw_path);
        if (path.empty()) {
          log("No current file selected. Use 'b <file>:<line>'.", MsgLevel::Warn);
          return false;
        }
        is_line_bp = true;
      }
    }
  }

  if (is_line_bp) {
    if (parsed_line <= 0) {
      log("Line number must be positive.", MsgLevel::Warn);
      return false;
    }
    LineBp bp;
    bp.num = next_bp_num_;
    bp.path = path;
    bp.bp_key = canonical_bp_key(path);
    bp.req_line = parsed_line;
    bp.line = parsed_line;
    bp.hit_condition = std::move(hit_cond);
    bp.condition = std::move(cond_expr);
    bp.log_message = std::move(log_msg);
    std::string bp_key = bp.bp_key;
    line_bps_.push_back(std::move(bp));
    if (!sync_line_breakpoints(bp_key)) {
      line_bps_.pop_back();
      return false;
    }
    const LineBp& saved = line_bps_.back();
    if (!saved.verified && is_rejected_bp_msg(saved.message)) {
      std::string msg = saved.message;
      line_bps_.pop_back();
      (void)sync_line_breakpoints(bp_key);
      log("Breakpoint rejected: " + msg, MsgLevel::Error);
      return false;
    }
    ++next_bp_num_;
    std::string state = saved.verified ? "verified" : "pending until loaded";
    if (!saved.message.empty()) {
      state += ": " + saved.message;
    }
    std::string bp_summary = "Breakpoint " + std::to_string(saved.num) + " at " + saved.path +
                             ":" + std::to_string(saved.line) + " (" + state + ")";
    bool keep_cur = !current_file_.empty() && canonical_bp_key(current_file_) == bp_key &&
                    current_source() != nullptr;
    if (!keep_cur && (current_file_.empty() || !is_paused())) {
      current_file_ = std::move(path);
      if (eager_source_fetch_) {
        (void)ensure_source(current_file_, 0);
      }
    }
    log(bp_summary, MsgLevel::Info);
    return true;
  }

  FuncBp fbp;
  fbp.num = next_bp_num_;
  fbp.name = std::move(spec);
  fbp.hit_condition = std::move(hit_cond);
  fbp.condition = std::move(cond_expr);
  fbp.log_message = std::move(log_msg);
  func_bps_.push_back(std::move(fbp));
  if (!sync_func_breakpoints()) {
    func_bps_.pop_back();
    return false;
  }
  const FuncBp& saved = func_bps_.back();
  if (!saved.verified && is_rejected_bp_msg(saved.message)) {
    std::string msg = saved.message;
    func_bps_.pop_back();
    (void)sync_func_breakpoints();
    log("Function breakpoint rejected: " + msg, MsgLevel::Error);
    return false;
  }
  ++next_bp_num_;
  std::string state = saved.verified ? "verified" : "pending until loaded";
  if (!saved.message.empty()) {
    state += ": " + saved.message;
  }
  log("Function breakpoint " + std::to_string(saved.num) + " on " + saved.name + " (" + state +
          ")",
      MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_delete(const std::string& raw_arg) {
  std::string arg = trim_copy(raw_arg);
  if (arg.empty()) {
    std::vector<std::string> keys;
    for (const auto& bp : line_bps_) {
      if (std::find(keys.begin(), keys.end(), bp.bp_key) == keys.end()) {
        keys.push_back(bp.bp_key);
      }
    }
    for (const auto& k : keys) {
      std::vector<LineBp> prev_lines = line_bps_;
      line_bps_.erase(std::remove_if(line_bps_.begin(), line_bps_.end(),
                                     [&k](const LineBp& bp) { return bp.bp_key == k; }),
                      line_bps_.end());
      if (!sync_line_breakpoints(k)) {
        line_bps_ = std::move(prev_lines);
        return false;
      }
    }
    if (!func_bps_.empty()) {
      std::vector<FuncBp> prev_func = func_bps_;
      func_bps_.clear();
      if (!sync_func_breakpoints()) {
        func_bps_ = std::move(prev_func);
        return false;
      }
    }
    log("All breakpoints deleted.", MsgLevel::Info);
    return true;
  }

  int target = 0;
  if (!parse_int_strict(arg, target)) {
    log("Usage: delete [breakpoint-number]", MsgLevel::Warn);
    return false;
  }
  for (size_t i = 0; i < line_bps_.size(); ++i) {
    if (line_bps_[i].num == target) {
      std::vector<LineBp> backup = line_bps_;
      std::string key = line_bps_[i].bp_key;
      line_bps_.erase(line_bps_.begin() + static_cast<ptrdiff_t>(i));
      if (!sync_line_breakpoints(key)) {
        line_bps_ = std::move(backup);
        return false;
      }
      log("Deleted breakpoint " + std::to_string(target) + ".", MsgLevel::Info);
      return true;
    }
  }
  for (size_t i = 0; i < func_bps_.size(); ++i) {
    if (func_bps_[i].num == target) {
      std::vector<FuncBp> backup = func_bps_;
      func_bps_.erase(func_bps_.begin() + static_cast<ptrdiff_t>(i));
      if (!sync_func_breakpoints()) {
        func_bps_ = std::move(backup);
        return false;
      }
      log("Deleted function breakpoint " + std::to_string(target) + ".", MsgLevel::Info);
      return true;
    }
  }
  log("No breakpoint number " + std::to_string(target) + ".", MsgLevel::Warn);
  return false;
}

bool DebugSession::cmd_step(const std::string& dap_cmd, bool instruction_granularity) {
  if (!is_paused()) {
    log("Target is running. Pause or hit a breakpoint first.", MsgLevel::Warn);
    return false;
  }
  if (active_thread_id_ != 1) {
    log("Cannot step parked async thread #" + std::to_string(active_thread_id_) +
            "; switch with 'thread 1' first.",
        MsgLevel::Warn);
    return false;
  }

  nlohmann::json args = {{"threadId", 1}};
  if (instruction_granularity) {
    args["granularity"] = "instruction";
  }
  nlohmann::json resp;
  std::string err;
  show_pc_on_stop_ = instruction_granularity;
  if (!send_req(dap_cmd, args, resp, err) || !j_bool(resp, "success", false)) {
    show_pc_on_stop_ = false;
    log(dap_cmd + " failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }

  clear_paused_state(!instruction_granularity);
  state_ = SessionState::kRunning;

  if (!wait_for_stop(opts_.timeout_ms)) {
    show_pc_on_stop_ = false;
    if (!is_connected()) {
      return false;
    }
    log("Still running (no immediate stop event within timeout).", MsgLevel::Info);
  }
  return true;
}

bool DebugSession::cmd_backtrace() {
  if (!is_paused()) {
    log("No stack (target is running).", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  if (frames_.empty() && !refresh_frames(active_thread_id_)) {
    return false;
  }
  for (size_t i = 0; i < frames_.size(); ++i) {
    const auto& fr = frames_[i];
    std::string mark = (i == selected_frame_) ? "*" : " ";
    std::string extra = fr.ip_ref.empty() ? "" : (" [" + fr.ip_ref + "]");
    log(mark + "#" + std::to_string(i) + "  " + fr.name + " at " + fr.path + ":" +
            std::to_string(fr.line) + extra,
        i == selected_frame_ ? MsgLevel::Accent : MsgLevel::Normal);
  }
  return true;
}

bool DebugSession::cmd_frame(const std::string& raw_arg) {
  if (!is_paused()) {
    log("No stack frames available.", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  if (frames_.empty()) {
    log("No stack frames available.", MsgLevel::Warn);
    return false;
  }
  std::string arg = trim_copy(raw_arg);
  if (arg.empty()) {
    const FrameInfo* cur = current_frame();
    if (!cur) {
      log("No stack frames available.", MsgLevel::Warn);
      return false;
    }
    log("#" + std::to_string(selected_frame_) + "  " + cur->name + " at " + cur->path + ":" +
            std::to_string(cur->line),
        MsgLevel::Info);
    return true;
  }
  int idx = 0;
  if (!parse_int_strict(arg, idx) || idx < 0 || static_cast<size_t>(idx) >= frames_.size()) {
    log("Frame index out of range (0.." + std::to_string(frames_.size() - 1) + ").",
        MsgLevel::Warn);
    return false;
  }
  selected_frame_ = static_cast<size_t>(idx);
  disasm_.clear();
  const auto& fr = frames_[selected_frame_];
  int const src_ref = fr.source_ref;
  std::string const fr_path = fr.path;
  std::string const summary = "#" + std::to_string(selected_frame_) + "  " + fr.name + " at " +
                              fr.path + ":" + std::to_string(fr.line);
  if (!fr_path.empty()) {
    current_file_ = to_mudlib_path(fr_path);
    if (eager_source_fetch_) {
      (void)ensure_source(current_file_, src_ref);
    }
  }
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    std::string derr;
    (void)refresh_disasm(16, false, derr);
  }
  log(summary, MsgLevel::Info);
  return true;
}

bool DebugSession::print_scopes_filtered(const std::string& filter_scope) {
  if (!is_paused()) {
    log("No selected paused frame.", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  const FrameInfo* fr = current_frame();
  if (!fr) {
    log("No selected paused frame.", MsgLevel::Warn);
    return false;
  }
  nlohmann::json sc_resp;
  std::string err;
  if (!send_req("scopes", {{"frameId", fr->id}}, sc_resp, err) ||
      !j_bool(sc_resp, "success", false)) {
    log("scopes failed: " + dap_err_msg(sc_resp, err), MsgLevel::Error);
    return false;
  }

  int expanded_count = 0;
  size_t scope_count = 0;
  const auto& sbody = j_obj(sc_resp, "body");
  for (const auto& sc : j_arr(sbody, "scopes")) {
    if (++scope_count > kMaxScopes) break;
    if (!sc.is_object()) continue;
    std::string sname = j_str(sc, "name");
    if (!filter_scope.empty() && sname != filter_scope) continue;

    int vref = j_int(sc, "variablesReference", 0);
    int named = j_int(sc, "namedVariables", -1);
    if (vref <= 0 || named == 0) continue;

    nlohmann::json vresp;
    err.clear();
    if (!send_req("variables", {{"variablesReference", vref}}, vresp, err)) {
      if (!is_connected() || !err.empty()) {
        log("variables failed: " + err, MsgLevel::Error);
        return false;
      }
      continue;
    }
    if (!j_bool(vresp, "success", false)) {
      continue;
    }
    const auto& vars = j_arr(j_obj(vresp, "body"), "variables");
    if (vars.empty()) continue;

    log("[" + sname + "]", MsgLevel::Info);
    size_t var_count = 0;
    for (const auto& v : vars) {
      if (!v.is_object()) continue;
      if (var_count >= kMaxVarsPerScope) {
        log("  ... (remaining variables truncated)", MsgLevel::Info);
        break;
      }
      ++var_count;
      std::string vname = j_str(v, "name");
      std::string vval = j_str(v, "value");
      std::string vtype = j_str(v, "type");
      log("  " + vname + " = " + vval + "  (" + vtype + ")", MsgLevel::Normal);

      int child_ref = j_int(v, "variablesReference", 0);
      if (child_ref > 0 && expanded_count < kMaxExpandedVars) {
        ++expanded_count;
        nlohmann::json ch_resp;
        err.clear();
        if (!send_req("variables", {{"variablesReference", child_ref}, {"start", 0}, {"count", 17}},
                      ch_resp, err)) {
          if (!is_connected() || !err.empty()) {
            log("variables failed: " + err, MsgLevel::Error);
            return false;
          }
          continue;
        }
        if (j_bool(ch_resp, "success", false)) {
          const auto& children = j_arr(j_obj(ch_resp, "body"), "variables");
          if (!children.empty()) {
            bool is_arr_like = (vtype == "array" || vtype == "class" || vtype == "buffer");
            std::string summary = is_arr_like ? "    -> ({ " : "    -> ([ ";
            size_t shown_ch = std::min<size_t>(children.size(), 16);
            for (size_t ci = 0; ci < shown_ch; ++ci) {
              if (!children[ci].is_object()) continue;
              if (ci > 0) summary += ", ";
              if (is_arr_like) {
                summary += j_str(children[ci], "value");
              } else {
                summary += j_str(children[ci], "name") + ": " + j_str(children[ci], "value");
              }
            }
            if (children.size() > 16) {
              summary += ", ...";
            }
            summary += is_arr_like ? " })" : " ])";
            log(summary, MsgLevel::Success);
          }
        }
      }
    }
  }
  return true;
}

bool DebugSession::cmd_info(const std::string& raw_arg) {
  std::string sub = trim_copy(raw_arg);
  if (sub == "locals" || sub == "lo" || sub == "variables" || sub == "vars") {
    return print_scopes_filtered("");
  }
  if (sub == "args") {
    return print_scopes_filtered("Arguments");
  }
  if (sub == "globals" || sub == "object") {
    return print_scopes_filtered("Object variables");
  }
  if (sub == "breakpoints" || sub == "b" || sub == "bp") {
    if (line_bps_.empty() && func_bps_.empty()) {
      log("No breakpoints set.", MsgLevel::Info);
      return true;
    }
    log("Num  Type       State     What", MsgLevel::Info);
    for (const auto& bp : line_bps_) {
      std::string st = bp.verified ? "verified" : "pending ";
      std::string extra =
          (bp.condition.empty() ? "" : ("  if " + bp.condition)) +
          (bp.hit_condition.empty() ? "" : ("  hit " + bp.hit_condition)) +
          (bp.log_message.empty() ? "" : ("  log \"" + format_bp_log_display(bp.log_message) + "\""));
      std::string note = bp.message.empty() ? "" : ("  (" + bp.message + ")");
      log(" " + std::to_string(bp.num) + "   line       " + st + "  " + bp.path + ":" +
              std::to_string(bp.line) + extra + note,
          MsgLevel::Normal);
    }
    for (const auto& fbp : func_bps_) {
      std::string st = fbp.verified ? "verified" : "pending ";
      std::string extra =
          (fbp.condition.empty() ? "" : ("  if " + fbp.condition)) +
          (fbp.hit_condition.empty() ? "" : ("  hit " + fbp.hit_condition)) +
          (fbp.log_message.empty() ? "" : ("  log \"" + format_bp_log_display(fbp.log_message) + "\""));
      std::string note = fbp.message.empty() ? "" : ("  (" + fbp.message + ")");
      log(" " + std::to_string(fbp.num) + "   function   " + st + "  " + fbp.name + extra + note,
          MsgLevel::Normal);
    }
    return true;
  }
  if (sub == "threads" || sub == "th") {
    if (!refresh_threads()) {
      log("threads failed (target disconnected?).", MsgLevel::Error);
      return false;
    }
    log("  Id   Target", MsgLevel::Info);
    for (const auto& t : threads_) {
      std::string star = (t.id == active_thread_id_) ? "*" : " ";
      std::string note =
          (t.id != 1) ? " [parked await]" : (is_paused() ? " [stopped]" : " [running]");
      log(star + " " + std::to_string(t.id) + "    " + t.name + note,
          t.id != 1 ? MsgLevel::Accent : MsgLevel::Normal);
    }
    return true;
  }
  log("Usage: info <locals|args|globals|breakpoints|threads>", MsgLevel::Warn);
  return false;
}

bool DebugSession::cmd_print(const std::string& raw_expr) {
  std::string expr = trim_copy(raw_expr);
  if (expr.empty()) {
    log("Usage: p <expr>  |  eval <expr>", MsgLevel::Warn);
    return false;
  }
  nlohmann::json resp;
  std::string err;
  bool sent = false;
  if (is_paused()) {
    if (!ensure_paused_frames()) {
      return false;
    }
    const FrameInfo* fr = current_frame();
    if (!fr) {
      log("No frame selected.", MsgLevel::Warn);
      return false;
    }
    sent = send_req("evaluate",
                    {{"expression", std::move(expr)}, {"frameId", fr->id}, {"context", "repl"}},
                    resp, err);
  } else {
    sent = send_req("fluffos/eval", {{"expression", std::move(expr)}}, resp, err);
  }
  if (!sent) {
    log("evaluate failed: " + err, MsgLevel::Error);
    return false;
  }
  if (!j_bool(resp, "success", false)) {
    log("eval error: " + dap_err_msg(resp, "", "unknown error"), MsgLevel::Error);
    return false;
  }
  const auto& b = j_obj(resp, "body");
  int id = print_counter_++;
  std::string result = j_str(b, "result");
  std::string type = j_str(b, "type");
  log("$" + std::to_string(id) + " = " + result + (type.empty() ? "" : (" (" + type + ")")),
      MsgLevel::Success);

  int child_ref = j_int(b, "variablesReference", 0);
  if (child_ref > 0) {
    nlohmann::json ch_resp;
    if (send_req("variables", {{"variablesReference", child_ref}, {"start", 0}, {"count", 21}},
                 ch_resp, err) &&
        j_bool(ch_resp, "success", false)) {
      const auto& children = j_arr(j_obj(ch_resp, "body"), "variables");
      size_t shown_ch = std::min<size_t>(children.size(), 20);
      for (size_t ci = 0; ci < shown_ch; ++ci) {
        const auto& c = children[ci];
        if (!c.is_object()) continue;
        log("  " + j_str(c, "name") + " = " + j_str(c, "value") + " (" + j_str(c, "type") + ")",
            MsgLevel::Normal);
      }
      if (children.size() > 20) {
        log("  ... (more elements truncated)", MsgLevel::Info);
      }
    }
  }
  return true;
}

bool DebugSession::cmd_set_var(const std::string& raw_arg) {
  size_t eq = raw_arg.find('=');
  if (eq == std::string::npos) {
    log("Usage: set <name> = <literal>", MsgLevel::Warn);
    return false;
  }
  std::string vname = trim_copy(std::string_view(raw_arg).substr(0, eq));
  std::string vval = trim_copy(std::string_view(raw_arg).substr(eq + 1));
  if (vname.empty() || vval.empty()) {
    log("Usage: set <name> = <literal>", MsgLevel::Warn);
    return false;
  }
  if (!is_paused()) {
    log("No paused frame to edit.", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  const FrameInfo* fr = current_frame();
  if (!fr) {
    log("No paused frame to edit.", MsgLevel::Warn);
    return false;
  }

  nlohmann::json sc_resp;
  std::string err;
  if (!send_req("scopes", {{"frameId", fr->id}}, sc_resp, err) ||
      !j_bool(sc_resp, "success", false)) {
    log("scopes failed: " + dap_err_msg(sc_resp, err), MsgLevel::Error);
    return false;
  }

  static constexpr const char* kScopeOrder[] = {"Locals", "Arguments", "Object variables"};
  const auto& scopes = j_arr(j_obj(sc_resp, "body"), "scopes");

  for (const char* want_scope : kScopeOrder) {
    size_t max_sc = std::min<size_t>(scopes.size(), kMaxScopes);
    for (size_t si = 0; si < max_sc; ++si) {
      const auto& sc = scopes[si];
      if (!sc.is_object() || j_str(sc, "name") != want_scope) continue;
      int vref = j_int(sc, "variablesReference", 0);
      int named = j_int(sc, "namedVariables", -1);
      if (vref <= 0 || named == 0) continue;

      nlohmann::json resp;
      if (!send_req("setVariable",
                    {{"variablesReference", vref}, {"name", vname}, {"value", vval}}, resp, err)) {
        log("setVariable failed: " + err, MsgLevel::Error);
        return false;
      }
      if (j_bool(resp, "success", false)) {
        const auto& b = j_obj(resp, "body");
        log(vname + " = " + j_str(b, "value", vval) + " (" + j_str(b, "type") + ")",
            MsgLevel::Success);
        return true;
      }
      std::string msg = j_str(resp, "message");
      if (msg.find("no such variable") == std::string::npos &&
          msg.find("unknown variable") == std::string::npos &&
          msg.find("not found") == std::string::npos) {
        log("set failed: " + (msg.empty() ? std::string("rejected") : std::move(msg)), MsgLevel::Error);
        return false;
      }
    }
  }

  log("No variable named '" + vname + "' in selected frame.", MsgLevel::Warn);
  return false;
}

bool DebugSession::cmd_list(const std::string& raw_arg) {
  if (is_paused() && !ensure_paused_frames()) {
    return false;
  }
  std::string arg = trim_copy(raw_arg);
  std::string path = current_file_;
  const FrameInfo* cur = current_frame();
  bool has_explicit_center = false;
  int center = 1;
  bool explicit_file = false;

  if (!arg.empty()) {
    int line_num = 0;
    if (parse_int_strict(arg, line_num)) {
      center = line_num;
      has_explicit_center = true;
    } else {
      size_t colon = arg.rfind(':');
      if (colon != std::string::npos && (colon == 0 || arg[colon - 1] != ':') &&
          parse_int_strict(std::string_view(arg).substr(colon + 1), line_num)) {
        std::string raw_path = trim_copy(std::string_view(arg).substr(0, colon));
        if (!raw_path.empty()) {
          path = to_mudlib_path(raw_path);
          explicit_file = true;
        }
        center = line_num;
        has_explicit_center = true;
      } else {
        path = to_mudlib_path(arg);
        center = 1;
        has_explicit_center = true;
        explicit_file = true;
      }
    }
  }

  if (path.empty()) {
    log("No source file specified. Try 'list /path/to/file.lpc'.", MsgLevel::Warn);
    return false;
  }

  std::string target_bp_key = canonical_bp_key(path);
  bool cur_matches =
      (is_paused() && cur && !cur->path.empty() && canonical_bp_key(to_mudlib_path(cur->path)) == target_bp_key);
  int const cur_line = (cur_matches && cur) ? cur->line : 0;
  int const src_ref = (cur_matches && cur) ? cur->source_ref : 0;
  if (!has_explicit_center) {
    center = cur_matches ? cur_line : 1;
  }

  const CachedSource* src = ensure_source(path, src_ref, explicit_file);
  if (!src) {
    log("Source unavailable for " + path, MsgLevel::Error);
    return false;
  }
  current_file_ = src->path;

  int total = static_cast<int>(src->lines.size());
  if (total == 0) {
    log("(empty file: " + src->path + ")", MsgLevel::Info);
    return true;
  }
  int clamped_center = std::clamp(center, 1, total);
  int first = std::max(1, clamped_center - 5);
  int last = std::min(total, first + 10);
  first = std::max(1, last - 10);

  for (int ln = first; ln <= last; ++ln) {
    bool is_pc = cur_matches && cur_line == ln;
    std::string bp_tag = "  ";
    for (const auto& bp : line_bps_) {
      if (bp.bp_key == src->bp_key && bp.line == ln) {
        bp_tag = bp.verified ? "B+" : "b-";
        break;
      }
    }
    std::string num_s = std::to_string(ln);
    while (num_s.size() < 3) num_s.insert(num_s.begin(), ' ');
    log(bp_tag + (is_pc ? ">" : " ") + num_s + "  " + src->lines[static_cast<size_t>(ln - 1)],
        is_pc ? MsgLevel::Warn : MsgLevel::Normal);
  }
  return true;
}

bool DebugSession::cmd_thread(const std::string& raw_arg) {
  int tid = 0;
  if (!parse_int_strict(raw_arg, tid)) {
    log("Usage: thread <id>", MsgLevel::Warn);
    return false;
  }
  if (!is_paused()) {
    log("Threads can only be switched while paused.", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  if (threads_.empty() && !refresh_threads()) {
    log("threads failed.", MsgLevel::Error);
    return false;
  }

  std::string tname;
  bool found = false;
  for (const auto& t : threads_) {
    if (t.id == tid) {
      tname = t.name;
      found = true;
      break;
    }
  }
  if (!found) {
    log("Unknown thread id " + std::to_string(tid) + ".", MsgLevel::Warn);
    return false;
  }

  active_thread_id_ = tid;
  disasm_.clear();
  if (!refresh_frames(tid)) {
    return false;
  }
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    std::string derr;
    (void)refresh_disasm(16, false, derr);
  }
  const FrameInfo* top = current_frame();
  if (top) {
    log("[Switching to thread " + std::to_string(tid) + " (" + tname + ")] #" +
            std::to_string(selected_frame_) + " at " + top->path + ":" + std::to_string(top->line),
        MsgLevel::Info);
  } else {
    log("[Switched to thread " + std::to_string(tid) + " (" + tname + ") -- no stack frames]",
        MsgLevel::Warn);
  }
  return true;
}

bool DebugSession::cmd_disassemble(const std::string& raw_arg) {
  if (!is_paused()) {
    log("Disassembly requires a paused frame.", MsgLevel::Warn);
    return false;
  }
  if (!ensure_paused_frames()) {
    return false;
  }
  if (!current_frame()) {
    log("Disassembly requires a paused frame.", MsgLevel::Warn);
    return false;
  }
  int count = 12;
  if (!trim_copy(raw_arg).empty() && !parse_int_strict(raw_arg, count)) {
    log("Usage: disassemble [count]", MsgLevel::Warn);
    return false;
  }
  count = std::clamp(count, 1, 64);
  std::string err;
  if (!refresh_disasm(count, false, err)) {
    log(err, MsgLevel::Error);
    return false;
  }
  const FrameInfo* fr = current_frame();
  if (!fr) {
    log("Disassembly requires a paused frame.", MsgLevel::Warn);
    return false;
  }
  std::string cur_pc = fr->ip_ref;
  std::string last_sym;
  for (const auto& ins : disasm_) {
    if (!ins.symbol.empty() && ins.symbol != last_sym) {
      log("  <" + ins.symbol + ">:", MsgLevel::Info);
      last_sym = ins.symbol;
    }
    bool is_cur = (ins.address == cur_pc);
    std::string line_tag = ins.line > 0 ? ("  :" + std::to_string(ins.line)) : "";
    std::string padded_bytes = ins.bytes;
    while (padded_bytes.size() < 11) padded_bytes.push_back(' ');
    log((is_cur ? "> " : "  ") + ins.address + "  [" + padded_bytes + "]  " + ins.instruction +
            line_tag,
        is_cur ? MsgLevel::Warn : MsgLevel::Normal);
  }
  return true;
}

bool DebugSession::cmd_layout(const std::string& raw_arg) {
  std::string mode = trim_copy(raw_arg);
  if (mode == "src") {
    set_layout(LayoutMode::Src);
  } else if (mode == "split") {
    set_layout(LayoutMode::Split);
  } else if (mode == "asm") {
    set_layout(LayoutMode::Asm);
  } else if (mode == "none") {
    set_layout(LayoutMode::None);
  } else {
    log("Usage: layout <src|split|asm|none>", MsgLevel::Warn);
    return false;
  }
  return true;
}

bool DebugSession::cmd_catch(const std::string& raw_arg) {
  std::string filter = trim_copy(raw_arg);
  nlohmann::json filters = nlohmann::json::array();
  if (filter == "uncaught" || filter == "all") {
    filters.push_back(std::move(filter));
  } else if (filter == "off" || filter == "none") {
    filters = nlohmann::json::array();
  } else {
    log("Usage: catch <uncaught|all|off>", MsgLevel::Warn);
    return false;
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setExceptionBreakpoints", {{"filters", std::move(filters)}}, resp, err) ||
      !j_bool(resp, "success", false)) {
    log("setExceptionBreakpoints failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  log("Exception catchpoints set to: " + filter, MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_objects(const std::string& raw_filter) {
  nlohmann::json resp;
  std::string err;
  if (!send_req("fluffos/objects", {{"filter", trim_copy(raw_filter)}, {"start", 0}, {"count", 50}},
                resp, err) ||
      !j_bool(resp, "success", false)) {
    log("objects failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  const auto& b = j_obj(resp, "body");
  const auto& objects = j_arr(b, "objects");
  size_t shown = 0;
  for (const auto& ob : objects) {
    if (!ob.is_object()) continue;
    if (shown >= kMaxListItems) {
      log("  ... (more objects truncated)", MsgLevel::Info);
      break;
    }
    ++shown;
    std::string clone_tag = j_bool(ob, "clone", false) ? " [clone]" : "";
    log("  " + j_str(ob, "name") + "  (" + j_str(ob, "program") + ")" + clone_tag,
        MsgLevel::Normal);
  }
  log("Total matching objects: " + std::to_string(j_int64(b, "total", 0)), MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_object(const std::string& raw_name) {
  std::string name = trim_copy(raw_name);
  if (name.empty()) {
    log("Usage: object </path/to/obj>", MsgLevel::Warn);
    return false;
  }
  nlohmann::json resp;
  std::string err;
  if (!send_req("fluffos/object", {{"name", name}}, resp, err) ||
      !j_bool(resp, "success", false)) {
    log("object failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  const auto& b = j_obj(resp, "body");
  if (!j_bool(b, "found", false)) {
    log("Object not found: " + name, MsgLevel::Warn);
    return false;
  }
  log("Object: " + j_str(b, "name") + "  program: " + j_str(b, "program") +
          (j_bool(b, "clone", false) ? " [clone]" : ""),
      MsgLevel::Info);
  const auto& vars = j_arr(b, "variables");
  size_t shown = 0;
  for (const auto& v : vars) {
    if (!v.is_object()) continue;
    if (shown >= kMaxListItems) {
      log("  ... (remaining variables truncated)", MsgLevel::Info);
      break;
    }
    ++shown;
    log("  " + j_str(v, "name") + " = " + j_str(v, "value") + " (" + j_str(v, "type") + ")",
        MsgLevel::Normal);
  }
  return true;
}

bool DebugSession::cmd_files(const std::string& raw_path) {
  std::string trimmed = trim_copy(raw_path);
  std::string path = trimmed.empty() ? "/" : to_mudlib_path(trimmed);
  nlohmann::json resp;
  std::string err;
  if (!send_req("fluffos/files", {{"path", std::move(path)}, {"start", 0}, {"count", 80}}, resp,
                err) ||
      !j_bool(resp, "success", false)) {
    log("files failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  const auto& b = j_obj(resp, "body");
  std::string ferr = j_str(b, "error");
  if (!ferr.empty()) {
    log("files error: " + ferr, MsgLevel::Error);
    return false;
  }
  const auto& files_arr = j_arr(b, "files");
  size_t shown = 0;
  for (const auto& f : files_arr) {
    if (!f.is_object()) continue;
    if (shown >= kMaxListItems) break;
    ++shown;
    bool is_dir = j_bool(f, "directory", false);
    std::string suffix = is_dir ? "/" : ("  (" + std::to_string(j_int64(f, "size", 0)) + " B)");
    log("  " + j_str(f, "name") + suffix, is_dir ? MsgLevel::Info : MsgLevel::Normal);
  }
  if (j_bool(b, "truncated", false) || files_arr.size() > shown ||
      j_int64(b, "total", 0) > static_cast<int64_t>(shown)) {
    log("  ... (more entries truncated)", MsgLevel::Info);
  }
  return true;
}

bool DebugSession::cmd_sources() {
  nlohmann::json resp;
  std::string err;
  if (!send_req("loadedSources", nlohmann::json::object(), resp, err) ||
      !j_bool(resp, "success", false)) {
    log("loadedSources failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  const auto& body = j_obj(resp, "body");
  const auto& sources = j_arr(body, "sources");
  size_t shown = 0;
  for (const auto& s : sources) {
    if (!s.is_object()) continue;
    if (shown >= kMaxListItems) {
      log("  ... (remaining sources truncated)", MsgLevel::Info);
      break;
    }
    ++shown;
    log("  " + j_str(s, "path"), MsgLevel::Normal);
  }
  log("Loaded programs: " + std::to_string(sources.size()), MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_wait(const std::string& raw_arg) {
  if (!is_connected()) {
    log("Not connected to debugger server.", MsgLevel::Error);
    return false;
  }
  int ms = opts_.timeout_ms;
  std::string arg = trim_copy(raw_arg);
  if (!arg.empty()) {
    double secs = 0.0;
    size_t consumed = 0;
    try {
      secs = std::stod(arg, &consumed);
    } catch (...) {
      log("Usage: wait [seconds]", MsgLevel::Warn);
      return false;
    }
    if (consumed != arg.size() || !std::isfinite(secs) || secs <= 0.0 || secs > 3600.0) {
      log("Wait duration must be a positive number <= 3600 seconds.", MsgLevel::Warn);
      return false;
    }
    ms = std::max(100, static_cast<int>(secs * 1000.0));
  }
  if (is_paused()) {
    return ensure_paused_frames();
  }
  std::string stop_err;
  if (!wait_for_stop(ms, &stop_err)) {
    if (stop_err == "Interrupted") {
      log("Interrupted.", MsgLevel::Info);
    } else if (is_connected()) {
      log("Timed out waiting for target to stop.", MsgLevel::Warn);
    }
    return false;
  }
  return true;
}

bool DebugSession::cmd_help(const std::string& /*topic*/) {
  log("Breakpoints: b [file:]line [if <expr>] [hit <cond>] [log <msg>] | fb <func> [...] | i b | d [num]",
      MsgLevel::Info);
  log("Execution:   c (continue) | n (next) | s (step) | fin (finish) | si/stepi | ni/nexti | pause | wait [s]",
      MsgLevel::Info);
  log("Inspection:  bt | frame [n] | up | down | i locals | i args | i globals | p/eval <expr>",
      MsgLevel::Info);
  log("Mutation:    set <var> = <literal>  (int, float, or \"string\")", MsgLevel::Info);
  log("Coroutines:  i threads | thread <id> | list [file:line] | disas [n] | catch <mode>",
      MsgLevel::Info);
  log("TUI / Mud:   layout <src|split|asm|none> | objects [f] | object <o> | files [dir] | sources | q",
      MsgLevel::Info);
  return true;
}

bool DebugSession::pause_target() {
  if (is_paused()) {
    log("Target is already paused.", MsgLevel::Info);
    return true;
  }
  nlohmann::json resp;
  std::string err;
  if (!send_req("pause", {{"threadId", 1}}, resp, err) || !j_bool(resp, "success", false)) {
    log("pause failed: " + dap_err_msg(resp, err), MsgLevel::Error);
    return false;
  }
  if (!wait_for_stop(150)) {
    if (!is_connected()) return false;
    log("Pause armed (will stop on next executed LPC instruction).", MsgLevel::Info);
  }
  return true;
}

void DebugSession::set_layout(LayoutMode mode) {
  layout_ = mode;
  bool hydrated = true;
  if (mode != LayoutMode::None && is_paused()) {
    hydrated = ensure_paused_frames();
  }
  if (eager_source_fetch_ && (mode == LayoutMode::Src || mode == LayoutMode::Split)) {
    set_eager_source_fetch(true);
  }
  if ((mode == LayoutMode::Split || mode == LayoutMode::Asm) && is_paused() && hydrated &&
      disasm_.empty()) {
    std::string err;
    (void)refresh_disasm(16, false, err);
  }
}

bool DebugSession::dispatch_exec_cmd(const std::string& verb, const std::string& arg,
                                     bool& handled, bool& clear_repeat) {
  handled = true;
  if (verb == "b" || verb == "break") return cmd_break(arg, false);
  if (verb == "fb") return cmd_break(arg, true);
  if (verb == "d" || verb == "delete") return cmd_delete(arg);
  if (verb == "pause") return pause_target();
  if (verb == "wait") return cmd_wait(arg);

  if (verb == "c" || verb == "continue") {
    last_repeatable_cmd_ = verb;
    clear_repeat = false;
    if (!is_paused()) {
      log("Target is already running.", MsgLevel::Warn);
      return false;
    }
    nlohmann::json resp;
    std::string err;
    if (!send_req("continue", {{"threadId", 1}}, resp, err) || !j_bool(resp, "success", false)) {
      log("continue failed: " + dap_err_msg(resp, err), MsgLevel::Error);
      return false;
    }
    clear_paused_state();
    state_ = SessionState::kRunning;
    log("Continuing.", MsgLevel::Info);
    return true;
  }

  static const struct {
    const char* a;
    const char* b;
    const char* dap;
    bool insn;
  } kStepMap[] = {
      {"n", "next", "next", false},       {"s", "step", "stepIn", false},
      {"fin", "finish", "stepOut", false}, {"si", "stepi", "stepIn", true},
      {"ni", "nexti", "next", true},
  };
  for (const auto& entry : kStepMap) {
    if (verb == entry.a || verb == entry.b) {
      last_repeatable_cmd_ = verb;
      clear_repeat = false;
      return cmd_step(entry.dap, entry.insn);
    }
  }

  handled = false;
  return true;
}

bool DebugSession::dispatch_inspect_cmd(const std::string& verb, const std::string& arg,
                                        bool& handled) {
  handled = true;
  if (verb == "bt" || verb == "backtrace" || verb == "where") return cmd_backtrace();
  if (verb == "f" || verb == "frame") return cmd_frame(arg);
  if (verb == "up") return cmd_frame(std::to_string(static_cast<int>(selected_frame_) + 1));
  if (verb == "down") return cmd_frame(std::to_string(static_cast<int>(selected_frame_) - 1));
  if (verb == "i" || verb == "info") return cmd_info(arg);
  if (verb == "p" || verb == "print" || verb == "eval") return cmd_print(arg);
  if (verb == "set") return cmd_set_var(arg);
  if (verb == "l" || verb == "list") return cmd_list(arg);
  if (verb == "t" || verb == "thread") return cmd_thread(arg);
  if (verb == "disas" || verb == "disassemble") return cmd_disassemble(arg);
  if (verb == "layout") return cmd_layout(arg);
  if (verb == "catch") return cmd_catch(arg);
  if (verb == "objects") return cmd_objects(arg);
  if (verb == "object") return cmd_object(arg);
  if (verb == "files") return cmd_files(arg);
  if (verb == "sources") return cmd_sources();
  if (verb == "h" || verb == "help" || verb == "?") return cmd_help(arg);
  handled = false;
  return true;
}

bool DebugSession::execute_command(const std::string& raw_line) {
  (void)process_events();

  std::string trimmed = trim_copy(raw_line);
  if (trimmed.empty()) {
    if (last_repeatable_cmd_.empty()) {
      last_cmd_ok_ = true;
      return true;
    }
    trimmed = last_repeatable_cmd_;
  } else {
    log("(lpcdbg) " + raw_line, MsgLevel::Prompt);
  }

  size_t sp = trimmed.find_first_of(" \t");
  std::string arg =
      (sp == std::string::npos) ? "" : trim_copy(std::string_view(trimmed).substr(sp + 1));
  std::string verb = (sp == std::string::npos) ? std::move(trimmed) : trimmed.substr(0, sp);

  if (verb == "q" || verb == "quit" || verb == "detach") {
    last_cmd_ok_ = true;
    disconnect();
    return false;
  }

  bool clear_repeat = true;
  bool handled = false;
  bool ok = dispatch_exec_cmd(verb, arg, handled, clear_repeat);
  if (!handled) {
    ok = dispatch_inspect_cmd(verb, arg, handled);
  }
  if (!handled) {
    log("Unknown command '" + verb + "'. Type 'help' for commands.", MsgLevel::Error);
    ok = false;
  }

  if (clear_repeat) {
    last_repeatable_cmd_.clear();
  }
  last_cmd_ok_ = ok;
  return true;
}

}  // namespace lpcdbg

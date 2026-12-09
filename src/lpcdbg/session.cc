#include "lpcdbg/session.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <sstream>

namespace lpcdbg {

namespace {

constexpr size_t kMaxOutputLines = 1000;

std::string trim_copy(std::string_view sv) {
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front()))) sv.remove_prefix(1);
  while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back()))) sv.remove_suffix(1);
  return std::string(sv);
}

bool parse_int_strict(std::string_view sv, int& out) {
  std::string s = trim_copy(sv);
  if (s.empty()) return false;
  char* end = nullptr;
  long val = std::strtol(s.c_str(), &end, 10);
  if (!end || *end != '\0') return false;
  out = static_cast<int>(val);
  return true;
}

std::vector<std::string> split_lines_normalized(std::string_view text) {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= text.size()) {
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
  while (!lines.empty() && lines.back().empty()) {
    lines.pop_back();
  }
  return lines;
}

std::string short_func_name(const std::string& full_name) {
  size_t sp = full_name.find(' ');
  return sp == std::string::npos ? full_name : full_name.substr(0, sp);
}

// Parse trailing `hit <cond>` clause from a breakpoint specification.
void split_hit_clause(std::string& spec, std::string& hit_cond) {
  hit_cond.clear();
  std::string lower(spec.size(), '\0');
  for (size_t i = 0; i < spec.size(); ++i) {
    lower[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(spec[i])));
  }
  size_t pos = lower.rfind(" hit ");
  if (pos != std::string::npos) {
    hit_cond = trim_copy(std::string_view(spec).substr(pos + 5));
    spec = trim_copy(std::string_view(spec).substr(0, pos));
  }
}

std::vector<std::string> known_commands() {
  return {
      "b",          "break",     "bt",        "backtrace",   "c",          "catch",
      "continue",   "d",         "delete",    "detach",      "disas",      "disassemble",
      "down",       "f",         "fb",        "files",       "fin",        "finish",
      "frame",      "h",         "help",      "info",        "l",          "layout",
      "list",       "n",         "next",      "nexti",       "object",     "objects",
      "p",          "pause",     "print",     "q",           "quit",       "s",
      "set",        "si",        "sources",   "step",        "stepi",      "t",
      "thread",     "up",        "wait",      "where",
  };
}

}  // namespace

std::string normalize_mudlib_path(std::string path) {
  for (char& ch : path) {
    if (ch == '\\') ch = '/';
  }
  if (!path.empty() && path.front() != '/') {
    path.insert(path.begin(), '/');
  }
  return path;
}

std::string DebugSession::to_mudlib_path(std::string path) const {
  for (char& ch : path) {
    if (ch == '\\') ch = '/';
  }
  if (!opts_.local_root.empty()) {
    std::string root = opts_.local_root;
    for (char& ch : root) {
      if (ch == '\\') ch = '/';
    }
    while (root.size() > 1 && root.back() == '/') {
      root.pop_back();
    }
    if (path == root) {
      return "/";
    }
    if (path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
        path[root.size()] == '/') {
      path = path.substr(root.size());
    }
  }
  return normalize_mudlib_path(std::move(path));
}

std::vector<std::string> DebugSession::complete_command(std::string_view prefix) {
  std::vector<std::string> matches;
  for (const auto& cmd : known_commands()) {
    if (cmd.size() >= prefix.size() && cmd.compare(0, prefix.size(), prefix) == 0) {
      matches.push_back(cmd);
    }
  }
  return matches;
}

DebugSession::DebugSession(SessionOptions opts) : opts_(std::move(opts)) {}

DebugSession::~DebugSession() { disconnect(); }

void DebugSession::log(const std::string& text, MsgLevel level) {
  std::istringstream iss(text);
  std::string line;
  bool any = false;
  while (std::getline(iss, line)) {
    any = true;
    OutputLine ol{line, level};
    if (output_.size() >= kMaxOutputLines) {
      output_.pop_front();
    }
    output_.push_back(ol);
    if (line_sink_) {
      line_sink_(ol);
    }
  }
  if (!any) {
    OutputLine ol{"", level};
    if (output_.size() >= kMaxOutputLines) output_.pop_front();
    output_.push_back(ol);
    if (line_sink_) line_sink_(ol);
  }
}

bool DebugSession::send_req(const std::string& cmd, const nlohmann::json& args,
                            nlohmann::json& out_resp, std::string& err) {
  if (!client_.is_connected()) {
    err = "Not connected to debugger server";
    return false;
  }
  return client_.request(cmd, args, opts_.timeout_ms, out_resp, err);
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

bool DebugSession::connect_and_attach(std::string& err) {
  detached_ = false;
  attached_ = false;
  paused_ = false;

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
  if (!resp.value("success", false)) {
    err = resp.value("message", "initialize failed");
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
  if (!resp.value("success", false)) {
    err = resp.value("message", "attach failed");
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

  attached_ = true;
  refresh_threads();
  log("FluffOS LPC Debugger (lpcdbg) connected to " + opts_.host + ":" +
          std::to_string(opts_.port) + " (" + std::to_string(threads_.size()) + " thread).",
      MsgLevel::Success);
  return true;
}

void DebugSession::disconnect() {
  if (client_.is_connected()) {
    nlohmann::json resp;
    std::string err;
    (void)client_.request("disconnect", {{"terminateDebuggee", false}}, 1500, resp, err);
  }
  client_.close();
  if (attached_ && !detached_) {
    detached_ = true;
    paused_ = false;
    frames_.clear();
    disasm_.clear();
    log("Detached cleanly from " + opts_.host + ":" + std::to_string(opts_.port) + ".",
        MsgLevel::Success);
  }
}

void DebugSession::handle_stopped_event(const nlohmann::json& body) {
  paused_ = true;
  selected_frame_ = 0;
  active_thread_id_ = body.value("threadId", 1);
  refresh_threads();
  refresh_frames(active_thread_id_);
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    refresh_disasm();
  }

  std::string reason = body.value("reason", "paused");
  const FrameInfo* top = current_frame();
  std::string loc_str = top ? (top->path + ":" + std::to_string(top->line)) : "<unknown>";
  std::string fn = top ? (short_func_name(top->name) + " ()") : "<unknown>";

  if (reason == "breakpoint" && body.contains("hitBreakpointIds") &&
      body["hitBreakpointIds"].is_array() && !body["hitBreakpointIds"].empty()) {
    int dap_id = body["hitBreakpointIds"][0].get<int>();
    int user_num = dap_id;
    for (const auto& bp : line_bps_) {
      if (bp.dap_id == dap_id) {
        user_num = bp.num;
        break;
      }
    }
    for (const auto& fbp : func_bps_) {
      if (fbp.dap_id == dap_id) {
        user_num = fbp.num;
        break;
      }
    }
    log("Breakpoint " + std::to_string(user_num) + ", " + fn + " at " + loc_str, MsgLevel::Warn);
  } else if (reason == "exception") {
    nlohmann::json exc_resp;
    std::string err;
    std::string desc = body.value("text", "LPC runtime error");
    std::string mode;
    if (send_req("exceptionInfo", {{"threadId", active_thread_id_}}, exc_resp, err) &&
        exc_resp.value("success", false) && exc_resp.contains("body")) {
      desc = exc_resp["body"].value("description", desc);
      mode = exc_resp["body"].value("breakMode", "");
    }
    log("Exception (" + (mode.empty() ? "caught/uncaught" : mode) + "): " + desc + " at " + fn +
            " (" + loc_str + ")",
        MsgLevel::Error);
  } else {
    std::string extra;
    if (top && !top->ip_ref.empty() &&
        (show_pc_on_stop_ || layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm)) {
      extra = "  (" + top->ip_ref + ")";
    }
    show_pc_on_stop_ = false;
    log(fn + " at " + loc_str + extra, MsgLevel::Normal);
  }
}

void DebugSession::handle_event(const nlohmann::json& ev) {
  std::string name = ev.value("event", "");
  const nlohmann::json body = ev.contains("body") ? ev["body"] : nlohmann::json::object();

  if (name == "breakpoint") {
    if (body.contains("breakpoint") && body["breakpoint"].is_object()) {
      const auto& bp = body["breakpoint"];
      int dap_id = bp.value("id", -1);
      bool ver = bp.value("verified", false);
      int line = bp.value("line", 0);
      std::string msg = bp.value("message", "");
      for (auto& lbp : line_bps_) {
        if (lbp.dap_id == dap_id) {
          lbp.verified = ver;
          if (line > 0) lbp.line = line;
          lbp.message = msg;
          source_cache_.erase(lbp.path);
        }
      }
      for (auto& fbp : func_bps_) {
        if (fbp.dap_id == dap_id) {
          fbp.verified = ver;
          fbp.message = msg;
        }
      }
    }
  } else if (name == "stopped") {
    handle_stopped_event(body);
  } else if (name == "continued") {
    paused_ = false;
    frames_.clear();
    disasm_.clear();
  } else if (name == "terminated" || name == "_closed") {
    if (!detached_) {
      detached_ = true;
      paused_ = false;
      std::string reason = body.value("reason", "Debugger server closed connection.");
      log(reason.empty() ? "Debugger connection closed." : reason, MsgLevel::Error);
    }
  }
}

bool DebugSession::process_events() {
  bool any = false;
  nlohmann::json ev;
  while (client_.pop_event(ev)) {
    any = true;
    handle_event(ev);
  }
  return any;
}

bool DebugSession::wait_for_stop(int timeout_ms) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (true) {
    nlohmann::json ev;
    while (client_.pop_event(ev)) {
      handle_event(ev);
      if (ev.value("event", "") == "stopped") {
        return true;
      }
      if (ev.value("event", "") == "_closed" || ev.value("event", "") == "terminated") {
        return false;
      }
    }
    auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (rem.count() <= 0) {
      return false;
    }
    std::string err;
    nlohmann::json waited;
    if (!client_.wait_event("stopped", static_cast<int>(rem.count()), waited, err)) {
      process_events();
      return false;
    }
    handle_event(waited);
    return true;
  }
}

void DebugSession::refresh_threads() {
  nlohmann::json resp;
  std::string err;
  if (!send_req("threads", nlohmann::json::object(), resp, err) || !resp.value("success", false)) {
    return;
  }
  threads_.clear();
  if (resp.contains("body") && resp["body"].contains("threads") &&
      resp["body"]["threads"].is_array()) {
    for (const auto& t : resp["body"]["threads"]) {
      threads_.push_back({t.value("id", 0), t.value("name", "")});
    }
  }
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
    if (send_req("source", args, resp, err) && resp.value("success", false) &&
        resp.contains("body") && resp["body"].contains("content") &&
        resp["body"]["content"].is_string()) {
      out_content = resp["body"]["content"].get<std::string>();
      return true;
    }
  }

  if (!path.empty()) {
    nlohmann::json args = {{"path", path}, {"source", {{"path", path}}}};
    if (send_req("source", args, resp, err) && resp.value("success", false) &&
        resp.contains("body") && resp["body"].contains("content") &&
        resp["body"]["content"].is_string()) {
      out_content = resp["body"]["content"].get<std::string>();
      return true;
    }
  }

  return false;
}

const CachedSource* DebugSession::ensure_source(const std::string& raw_path, int source_ref,
                                                bool force_refresh) {
  std::string path = raw_path.empty() ? "" : to_mudlib_path(raw_path);
  if (!force_refresh && !path.empty()) {
    auto it = source_cache_.find(path);
    if (it != source_cache_.end()) return &it->second;
  }

  std::string content;
  if (!fetch_source_via_dap(path, source_ref, content)) {
    return nullptr;
  }

  CachedSource src;
  src.path = path.empty() ? ("<source:" + std::to_string(source_ref) + ">") : path;
  src.lines = split_lines_normalized(content);
  src.highlights = highlight_lpc_lines(src.lines);
  std::string key = src.path;
  source_cache_[key] = std::move(src);
  return &source_cache_[key];
}

void DebugSession::refresh_frames(int thread_id) {
  frames_.clear();
  nlohmann::json resp;
  std::string err;
  if (!send_req("stackTrace", {{"threadId", thread_id}}, resp, err) ||
      !resp.value("success", false) || !resp.contains("body") ||
      !resp["body"].contains("stackFrames")) {
    return;
  }

  for (const auto& f : resp["body"]["stackFrames"]) {
    FrameInfo fi;
    fi.id = f.value("id", 0);
    fi.name = f.value("name", "");
    fi.line = f.value("line", 0);
    fi.ip_ref = f.value("instructionPointerReference", "");
    if (f.contains("source") && f["source"].is_object()) {
      fi.path = f["source"].value("path", "");
      fi.source_ref = f["source"].value("sourceReference", 0);
    }
    frames_.push_back(std::move(fi));
  }

  selected_frame_ = 0;
  if (!frames_.empty() && !frames_[0].path.empty()) {
    current_file_ = to_mudlib_path(frames_[0].path);
    ensure_source(current_file_, frames_[0].source_ref);
  }
}

void DebugSession::refresh_disasm(int count) {
  disasm_.clear();
  const FrameInfo* fr = current_frame();
  if (!fr || fr->ip_ref.empty()) return;

  nlohmann::json resp;
  std::string err;
  if (!send_req("disassemble",
                {{"memoryReference", fr->ip_ref},
                 {"instructionOffset", -(count / 3)},
                 {"instructionCount", count}},
                resp, err) ||
      !resp.value("success", false) || !resp.contains("body") ||
      !resp["body"].contains("instructions")) {
    return;
  }

  for (const auto& ins : resp["body"]["instructions"]) {
    DisasmInsn di;
    di.address = ins.value("address", "");
    di.bytes = ins.value("instructionBytes", "");
    di.instruction = ins.value("instruction", "");
    di.symbol = ins.value("symbol", "");
    di.line = ins.value("line", 0);
    if (ins.contains("location") && ins["location"].is_object()) {
      di.path = ins["location"].value("path", "");
    }
    disasm_.push_back(std::move(di));
  }
}

bool DebugSession::sync_line_breakpoints(const std::string& path) {
  std::vector<size_t> indices;
  nlohmann::json req_bps = nlohmann::json::array();
  for (size_t i = 0; i < line_bps_.size(); ++i) {
    if (line_bps_[i].path == path) {
      indices.push_back(i);
      nlohmann::json entry = {{"line", line_bps_[i].line}};
      if (!line_bps_[i].hit_condition.empty()) {
        entry["hitCondition"] = line_bps_[i].hit_condition;
      }
      req_bps.push_back(std::move(entry));
    }
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setBreakpoints", {{"source", {{"path", path}}}, {"breakpoints", req_bps}}, resp,
                err)) {
    log("setBreakpoints error: " + err, MsgLevel::Error);
    return false;
  }
  if (!resp.value("success", false)) {
    log("setBreakpoints failed: " + resp.value("message", "unknown error"), MsgLevel::Error);
    return false;
  }

  const auto& res_bps = resp["body"]["breakpoints"];
  for (size_t k = 0; k < indices.size() && k < res_bps.size(); ++k) {
    auto& target = line_bps_[indices[k]];
    const auto& rb = res_bps[k];
    target.dap_id = rb.value("id", target.dap_id);
    target.verified = rb.value("verified", false);
    if (rb.value("line", 0) > 0) {
      target.line = rb.value("line", target.line);
    }
    target.message = rb.value("message", "");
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
    req_bps.push_back(std::move(entry));
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setFunctionBreakpoints", {{"breakpoints", req_bps}}, resp, err)) {
    log("setFunctionBreakpoints error: " + err, MsgLevel::Error);
    return false;
  }
  if (!resp.value("success", false)) {
    log("setFunctionBreakpoints failed: " + resp.value("message", "unknown error"), MsgLevel::Error);
    return false;
  }

  const auto& res_bps = resp["body"]["breakpoints"];
  for (size_t i = 0; i < func_bps_.size() && i < res_bps.size(); ++i) {
    func_bps_[i].dap_id = res_bps[i].value("id", func_bps_[i].dap_id);
    func_bps_[i].verified = res_bps[i].value("verified", false);
    func_bps_[i].message = res_bps[i].value("message", "");
  }
  return true;
}

bool DebugSession::cmd_break(const std::string& raw_arg, bool force_func) {
  std::string spec = trim_copy(raw_arg);
  if (spec.empty()) {
    log("Usage: b [file:]line [hit <cond>]  or  b <func> [hit <cond>]", MsgLevel::Warn);
    return false;
  }
  std::string hit_cond;
  split_hit_clause(spec, hit_cond);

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
      // Avoid confusing `/std/room::create` (double colon) with `:line`.
      if (colon != std::string::npos && (colon == 0 || spec[colon - 1] != ':') &&
          parse_int_strict(std::string_view(spec).substr(colon + 1), parsed_line)) {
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
    bp.num = next_bp_num_++;
    bp.path = path;
    bp.line = parsed_line;
    bp.hit_condition = hit_cond;
    line_bps_.push_back(bp);
    if (!sync_line_breakpoints(path)) {
      line_bps_.pop_back();
      return false;
    }
    if (current_file_.empty()) {
      current_file_ = path;
      ensure_source(path, 0);
    } else if (!paused_) {
      current_file_ = path;
      ensure_source(path, 0);
    }
    const auto& saved = line_bps_.back();
    std::string state = saved.verified ? "verified" : "pending until loaded";
    if (!saved.verified && !saved.message.empty()) {
      state += ": " + saved.message;
    }
    log("Breakpoint " + std::to_string(saved.num) + " at " + saved.path + ":" +
            std::to_string(saved.line) + " (" + state + ")",
        MsgLevel::Info);
    return true;
  }

  FuncBp fbp;
  fbp.num = next_bp_num_++;
  fbp.name = spec;
  fbp.hit_condition = hit_cond;
  func_bps_.push_back(fbp);
  if (!sync_func_breakpoints()) {
    func_bps_.pop_back();
    return false;
  }
  const auto& saved = func_bps_.back();
  std::string state = saved.verified ? "verified" : "pending until loaded";
  log("Function breakpoint " + std::to_string(saved.num) + " on " + saved.name + " (" + state +
          ")",
      MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_delete(const std::string& raw_arg) {
  std::string arg = trim_copy(raw_arg);
  if (arg.empty()) {
    std::vector<std::string> paths;
    for (const auto& bp : line_bps_) {
      if (std::find(paths.begin(), paths.end(), bp.path) == paths.end()) {
        paths.push_back(bp.path);
      }
    }
    line_bps_.clear();
    bool ok = true;
    for (const auto& p : paths) {
      ok = sync_line_breakpoints(p) && ok;
    }
    if (!func_bps_.empty()) {
      func_bps_.clear();
      ok = sync_func_breakpoints() && ok;
    }
    log("All breakpoints deleted.", MsgLevel::Info);
    return ok;
  }

  int target = 0;
  if (!parse_int_strict(arg, target)) {
    log("Usage: delete [breakpoint-number]", MsgLevel::Warn);
    return false;
  }
  for (size_t i = 0; i < line_bps_.size(); ++i) {
    if (line_bps_[i].num == target) {
      std::string p = line_bps_[i].path;
      line_bps_.erase(line_bps_.begin() + static_cast<ptrdiff_t>(i));
      log("Deleted breakpoint " + std::to_string(target) + ".", MsgLevel::Info);
      return sync_line_breakpoints(p);
    }
  }
  for (size_t i = 0; i < func_bps_.size(); ++i) {
    if (func_bps_[i].num == target) {
      func_bps_.erase(func_bps_.begin() + static_cast<ptrdiff_t>(i));
      log("Deleted function breakpoint " + std::to_string(target) + ".", MsgLevel::Info);
      return sync_func_breakpoints();
    }
  }
  log("No breakpoint number " + std::to_string(target) + ".", MsgLevel::Warn);
  return false;
}

bool DebugSession::cmd_step(const std::string& dap_cmd, bool instruction_granularity) {
  if (!paused_) {
    log("Target is running. Pause or hit a breakpoint first.", MsgLevel::Warn);
    return false;
  }
  nlohmann::json args = {{"threadId", 1}};
  if (instruction_granularity) {
    args["granularity"] = "instruction";
  }
  nlohmann::json resp;
  std::string err;
  paused_ = false;
  show_pc_on_stop_ = instruction_granularity;
  if (!send_req(dap_cmd, args, resp, err) || !resp.value("success", false)) {
    show_pc_on_stop_ = false;
    log(dap_cmd + " failed: " + (err.empty() ? resp.value("message", "error") : err),
        MsgLevel::Error);
    return false;
  }
  if (!wait_for_stop(opts_.timeout_ms)) {
    log("Still running (no immediate stop event within timeout).", MsgLevel::Info);
  }
  return true;
}

bool DebugSession::cmd_backtrace() {
  if (!paused_) {
    log("No stack (target is running).", MsgLevel::Warn);
    return false;
  }
  if (frames_.empty()) {
    refresh_frames(active_thread_id_);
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

bool DebugSession::cmd_frame(const std::string& arg) {
  if (!paused_ || frames_.empty()) {
    log("No stack frames available.", MsgLevel::Warn);
    return false;
  }
  int idx = 0;
  if (!parse_int_strict(arg, idx) || idx < 0 || static_cast<size_t>(idx) >= frames_.size()) {
    log("Frame index out of range (0.." + std::to_string(frames_.size() - 1) + ").",
        MsgLevel::Warn);
    return false;
  }
  selected_frame_ = static_cast<size_t>(idx);
  const auto& fr = frames_[selected_frame_];
  if (!fr.path.empty()) {
    current_file_ = to_mudlib_path(fr.path);
    ensure_source(current_file_, fr.source_ref);
  }
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    refresh_disasm();
  }
  log("#" + std::to_string(selected_frame_) + "  " + fr.name + " at " + fr.path + ":" +
          std::to_string(fr.line),
      MsgLevel::Info);
  return true;
}

void DebugSession::print_scopes_filtered(const std::string& filter_scope) {
  const FrameInfo* fr = current_frame();
  if (!paused_ || !fr) {
    log("No selected paused frame.", MsgLevel::Warn);
    return;
  }
  nlohmann::json sc_resp;
  std::string err;
  if (!send_req("scopes", {{"frameId", fr->id}}, sc_resp, err) ||
      !sc_resp.value("success", false)) {
    log("scopes failed: " + (err.empty() ? sc_resp.value("message", "") : err), MsgLevel::Error);
    return;
  }

  for (const auto& sc : sc_resp["body"]["scopes"]) {
    std::string sname = sc.value("name", "");
    if (!filter_scope.empty() && sname != filter_scope) continue;

    nlohmann::json vresp;
    int vref = sc.value("variablesReference", 0);
    if (!send_req("variables", {{"variablesReference", vref}}, vresp, err) ||
        !vresp.value("success", false)) {
      continue;
    }
    const auto& vars = vresp["body"]["variables"];
    if (vars.empty()) continue;

    log("[" + sname + "]", MsgLevel::Info);
    for (const auto& v : vars) {
      std::string vname = v.value("name", "");
      std::string vval = v.value("value", "");
      std::string vtype = v.value("type", "");
      log("  " + vname + " = " + vval + "  (" + vtype + ")", MsgLevel::Normal);

      int child_ref = v.value("variablesReference", 0);
      if (child_ref > 0) {
        nlohmann::json ch_resp;
        if (send_req("variables", {{"variablesReference", child_ref}, {"start", 0}, {"count", 16}},
                     ch_resp, err) &&
            ch_resp.value("success", false) && !ch_resp["body"]["variables"].empty()) {
          std::string summary = "    -> ([ ";
          const auto& children = ch_resp["body"]["variables"];
          for (size_t ci = 0; ci < children.size(); ++ci) {
            if (ci > 0) summary += ", ";
            summary += children[ci].value("name", "") + ": " + children[ci].value("value", "");
          }
          summary += " ])";
          log(summary, MsgLevel::Success);
        }
      }
    }
  }
}

bool DebugSession::cmd_info(const std::string& raw_arg) {
  std::string sub = trim_copy(raw_arg);
  if (sub == "locals" || sub == "lo" || sub == "variables" || sub == "vars") {
    print_scopes_filtered("");
    return true;
  }
  if (sub == "args") {
    print_scopes_filtered("Arguments");
    return true;
  }
  if (sub == "globals" || sub == "object") {
    print_scopes_filtered("Object variables");
    return true;
  }
  if (sub == "breakpoints" || sub == "b" || sub == "bp") {
    if (line_bps_.empty() && func_bps_.empty()) {
      log("No breakpoints set.", MsgLevel::Info);
      return true;
    }
    log("Num  Type       State     What", MsgLevel::Info);
    for (const auto& bp : line_bps_) {
      std::string st = bp.verified ? "verified" : "pending ";
      std::string hit = bp.hit_condition.empty() ? "" : ("  hit " + bp.hit_condition);
      log(" " + std::to_string(bp.num) + "   line       " + st + "  " + bp.path + ":" +
              std::to_string(bp.line) + hit,
          MsgLevel::Normal);
    }
    for (const auto& fbp : func_bps_) {
      std::string st = fbp.verified ? "verified" : "pending ";
      std::string hit = fbp.hit_condition.empty() ? "" : ("  hit " + fbp.hit_condition);
      log(" " + std::to_string(fbp.num) + "   function   " + st + "  " + fbp.name + hit,
          MsgLevel::Normal);
    }
    return true;
  }
  if (sub == "threads" || sub == "th") {
    refresh_threads();
    log("  Id   Target", MsgLevel::Info);
    for (const auto& t : threads_) {
      std::string star = (t.id == active_thread_id_) ? "*" : " ";
      std::string note = (t.id != 1) ? " [parked await]" : (paused_ ? " [stopped]" : " [running]");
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
    log("Usage: p <variable-or-path>", MsgLevel::Warn);
    return false;
  }
  const FrameInfo* fr = current_frame();
  if (!paused_ || !fr) {
    log("Hover inspection requires the VM to be paused.", MsgLevel::Warn);
    return false;
  }
  nlohmann::json resp;
  std::string err;
  if (!send_req("evaluate", {{"expression", expr}, {"frameId", fr->id}, {"context", "hover"}}, resp,
                err)) {
    log("evaluate failed: " + err, MsgLevel::Error);
    return false;
  }
  if (!resp.value("success", false)) {
    log("eval error: " + resp.value("message", "unknown error"), MsgLevel::Error);
    return false;
  }
  const auto& b = resp["body"];
  int id = print_counter_++;
  std::string result = b.value("result", "");
  std::string type = b.value("type", "");
  log("$" + std::to_string(id) + " = " + result + (type.empty() ? "" : (" (" + type + ")")),
      MsgLevel::Success);

  int child_ref = b.value("variablesReference", 0);
  if (child_ref > 0) {
    nlohmann::json ch_resp;
    if (send_req("variables", {{"variablesReference", child_ref}, {"start", 0}, {"count", 20}},
                 ch_resp, err) &&
        ch_resp.value("success", false)) {
      for (const auto& c : ch_resp["body"]["variables"]) {
        log("  " + c.value("name", "") + " = " + c.value("value", "") + " (" + c.value("type", "") +
                ")",
            MsgLevel::Normal);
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
  const FrameInfo* fr = current_frame();
  if (!paused_ || !fr) {
    log("No paused frame to edit.", MsgLevel::Warn);
    return false;
  }

  nlohmann::json sc_resp;
  std::string err;
  if (!send_req("scopes", {{"frameId", fr->id}}, sc_resp, err) ||
      !sc_resp.value("success", false)) {
    log("scopes failed: " + err, MsgLevel::Error);
    return false;
  }

  static constexpr const char* kScopeOrder[] = {"Locals", "Arguments", "Object variables"};
  int target_ref = -1;
  for (const char* want_scope : kScopeOrder) {
    for (const auto& sc : sc_resp["body"]["scopes"]) {
      if (sc.value("name", "") != want_scope) continue;
      int vref = sc.value("variablesReference", 0);
      nlohmann::json vresp;
      if (send_req("variables", {{"variablesReference", vref}}, vresp, err) &&
          vresp.value("success", false)) {
        for (const auto& v : vresp["body"]["variables"]) {
          if (v.value("name", "") == vname) {
            target_ref = vref;
            break;
          }
        }
      }
      if (target_ref >= 0) break;
    }
    if (target_ref >= 0) break;
  }

  if (target_ref < 0) {
    log("No variable named '" + vname + "' in selected frame.", MsgLevel::Warn);
    return false;
  }

  nlohmann::json resp;
  if (!send_req("setVariable",
                {{"variablesReference", target_ref}, {"name", vname}, {"value", vval}}, resp, err)) {
    log("setVariable failed: " + err, MsgLevel::Error);
    return false;
  }
  if (!resp.value("success", false)) {
    log("set failed: " + resp.value("message", "rejected"), MsgLevel::Error);
    return false;
  }
  const auto& b = resp["body"];
  log(vname + " = " + b.value("value", vval) + " (" + b.value("type", "") + ")", MsgLevel::Success);
  return true;
}

bool DebugSession::cmd_list(const std::string& raw_arg) {
  std::string arg = trim_copy(raw_arg);
  std::string path = current_file_;
  const FrameInfo* cur = current_frame();
  int center = cur ? cur->line : 1;
  bool explicit_file = false;

  if (!arg.empty()) {
    int line_num = 0;
    if (parse_int_strict(arg, line_num)) {
      center = line_num;
    } else {
      size_t colon = arg.rfind(':');
      if (colon != std::string::npos &&
          parse_int_strict(std::string_view(arg).substr(colon + 1), line_num)) {
        path = to_mudlib_path(trim_copy(std::string_view(arg).substr(0, colon)));
        center = line_num;
        explicit_file = true;
      } else {
        path = to_mudlib_path(arg);
        center = 1;
        explicit_file = true;
      }
    }
  }

  if (path.empty()) {
    log("No source file specified. Try 'list /path/to/file.lpc'.", MsgLevel::Warn);
    return false;
  }
  int src_ref =
      (cur && !cur->path.empty() && to_mudlib_path(cur->path) == path) ? cur->source_ref : 0;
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
  int first = std::max(1, center - 5);
  int last = std::min(total, first + 10);
  first = std::max(1, last - 10);

  for (int ln = first; ln <= last; ++ln) {
    bool is_pc = paused_ && cur && to_mudlib_path(cur->path) == src->path && cur->line == ln;
    std::string bp_tag = "  ";
    for (const auto& bp : line_bps_) {
      if (bp.path == src->path && bp.line == ln) {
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
  if (!paused_) {
    log("Threads can only be switched while paused.", MsgLevel::Warn);
    return false;
  }
  active_thread_id_ = tid;
  refresh_threads();
  refresh_frames(tid);
  if (layout_ == LayoutMode::Split || layout_ == LayoutMode::Asm) {
    refresh_disasm();
  }
  std::string tname = std::to_string(tid);
  for (const auto& t : threads_) {
    if (t.id == tid) tname = t.name;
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
  if (!paused_ || !current_frame()) {
    log("Disassembly requires a paused frame.", MsgLevel::Warn);
    return false;
  }
  int count = 12;
  if (!trim_copy(raw_arg).empty() && !parse_int_strict(raw_arg, count)) {
    log("Usage: disassemble [count]", MsgLevel::Warn);
    return false;
  }
  count = std::clamp(count, 1, 64);
  refresh_disasm(count);
  std::string cur_pc = current_frame()->ip_ref;
  for (const auto& ins : disasm_) {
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
    filters.push_back(filter);
  } else if (filter == "off" || filter == "none") {
    filters = nlohmann::json::array();
  } else {
    log("Usage: catch <uncaught|all|off>", MsgLevel::Warn);
    return false;
  }

  nlohmann::json resp;
  std::string err;
  if (!send_req("setExceptionBreakpoints", {{"filters", filters}}, resp, err) ||
      !resp.value("success", false)) {
    log("setExceptionBreakpoints failed: " + err, MsgLevel::Error);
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
      !resp.value("success", false)) {
    log("objects failed: " + err, MsgLevel::Error);
    return false;
  }
  const auto& b = resp["body"];
  for (const auto& ob : b["objects"]) {
    std::string clone_tag = ob.value("clone", false) ? " [clone]" : "";
    log("  " + ob.value("name", "") + "  (" + ob.value("program", "") + ")" + clone_tag,
        MsgLevel::Normal);
  }
  log("Total matching objects: " + std::to_string(b.value("total", 0)), MsgLevel::Info);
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
  if (!send_req("fluffos/object", {{"name", name}}, resp, err) || !resp.value("success", false)) {
    log("object failed: " + err, MsgLevel::Error);
    return false;
  }
  const auto& b = resp["body"];
  if (!b.value("found", false)) {
    log("Object not found: " + name, MsgLevel::Warn);
    return false;
  }
  log("Object: " + b.value("name", "") + "  program: " + b.value("program", "") +
          (b.value("clone", false) ? " [clone]" : ""),
      MsgLevel::Info);
  if (b.contains("variables") && b["variables"].is_array()) {
    for (const auto& v : b["variables"]) {
      log("  " + v.value("name", "") + " = " + v.value("value", "") + " (" + v.value("type", "") +
              ")",
          MsgLevel::Normal);
    }
  }
  return true;
}

bool DebugSession::cmd_files(const std::string& raw_path) {
  std::string path = trim_copy(raw_path);
  if (path.empty()) path = "/";
  nlohmann::json resp;
  std::string err;
  if (!send_req("fluffos/files", {{"path", path}, {"start", 0}, {"count", 80}}, resp, err) ||
      !resp.value("success", false)) {
    log("files failed: " + err, MsgLevel::Error);
    return false;
  }
  const auto& b = resp["body"];
  if (b.contains("error") && b["error"].is_string() && !b["error"].get<std::string>().empty()) {
    log("files error: " + b["error"].get<std::string>(), MsgLevel::Error);
    return false;
  }
  for (const auto& f : b["files"]) {
    bool is_dir = f.value("directory", false);
    std::string suffix = is_dir ? "/" : ("  (" + std::to_string(f.value("size", 0LL)) + " B)");
    log("  " + f.value("name", "") + suffix, is_dir ? MsgLevel::Info : MsgLevel::Normal);
  }
  return true;
}

bool DebugSession::cmd_sources() {
  nlohmann::json resp;
  std::string err;
  if (!send_req("loadedSources", nlohmann::json::object(), resp, err) ||
      !resp.value("success", false)) {
    log("loadedSources failed: " + err, MsgLevel::Error);
    return false;
  }
  const auto& sources = resp["body"]["sources"];
  for (const auto& s : sources) {
    log("  " + s.value("path", ""), MsgLevel::Normal);
  }
  log("Loaded programs: " + std::to_string(sources.size()), MsgLevel::Info);
  return true;
}

bool DebugSession::cmd_wait(const std::string& raw_arg) {
  if (paused_) return true;
  int ms = opts_.timeout_ms;
  if (!trim_copy(raw_arg).empty()) {
    double secs = 0.0;
    try {
      secs = std::stod(trim_copy(raw_arg));
    } catch (...) {
      log("Usage: wait [seconds]", MsgLevel::Warn);
      return false;
    }
    ms = std::max(100, static_cast<int>(secs * 1000.0));
  }
  if (!wait_for_stop(ms)) {
    log("Timed out waiting for target to stop.", MsgLevel::Warn);
    return false;
  }
  return true;
}

bool DebugSession::cmd_help(const std::string& /*topic*/) {
  log("Breakpoints: b [file:]line [hit cond] | b <func> | fb <func> | i b | d [num]",
      MsgLevel::Info);
  log("Execution:   c (continue) | n (next) | s (step) | fin (finish) | si | stepi | pause",
      MsgLevel::Info);
  log("Inspection:  bt | frame <n> | up | down | i locals | i args | i globals | p <expr>",
      MsgLevel::Info);
  log("Mutation:    set <var> = <literal>  (int, float, or \"string\")", MsgLevel::Info);
  log("Coroutines:  i threads | thread <id> | list [file:line] | disas [n] | catch <mode>",
      MsgLevel::Info);
  log("TUI / Mud:   layout <src|split|asm|none> | objects [f] | object <o> | files [dir] | q",
      MsgLevel::Info);
  return true;
}

bool DebugSession::pause_target() {
  nlohmann::json resp;
  std::string err;
  if (!send_req("pause", {{"threadId", 1}}, resp, err) || !resp.value("success", false)) {
    log("pause failed: " + err, MsgLevel::Error);
    return false;
  }
  if (!wait_for_stop(150)) {
    log("Pause armed (will stop on next executed LPC instruction).", MsgLevel::Info);
  }
  return true;
}

void DebugSession::set_layout(LayoutMode mode) {
  layout_ = mode;
  if ((mode == LayoutMode::Split || mode == LayoutMode::Asm) && paused_ && disasm_.empty()) {
    refresh_disasm();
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
    if (!paused_) {
      log("Target is already running.", MsgLevel::Warn);
      return false;
    }
    nlohmann::json resp;
    std::string err;
    paused_ = false;
    frames_.clear();
    disasm_.clear();
    if (!send_req("continue", {{"threadId", 1}}, resp, err) || !resp.value("success", false)) {
      log("continue failed: " + err, MsgLevel::Error);
      return false;
    }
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
      {"fin", "finish", "stepOut", false},{"si", "nexti", "next", true},
      {"stepi", "stepi", "stepIn", true},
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
  if (verb == "p" || verb == "print") return cmd_print(arg);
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
  process_events();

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
  std::string verb = (sp == std::string::npos) ? trimmed : trimmed.substr(0, sp);
  std::string arg = (sp == std::string::npos) ? "" : trim_copy(trimmed.substr(sp + 1));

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

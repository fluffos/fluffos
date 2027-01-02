#include "lpcdbg/dap_client.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/thread.h>
#include <event2/util.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

namespace lpcdbg {

namespace {

struct LibeventGlobalInit {
#ifdef _WIN32
  bool wsa_ok = false;
#endif
  LibeventGlobalInit() {
#ifdef _WIN32
    WSADATA wsa{};
    wsa_ok = (WSAStartup(MAKEWORD(2, 2), &wsa) == 0);
    evthread_use_windows_threads();
#else
    evthread_use_pthreads();
#endif
  }
  ~LibeventGlobalInit() {
#ifdef _WIN32
    if (wsa_ok) {
      WSACleanup();
    }
#endif
  }
};

void ensure_libevent_init() {
  static LibeventGlobalInit const init;
  (void)init;
}

std::string_view event_name_view(const nlohmann::json& obj) {
  if (!obj.is_object()) return {};
  auto it = obj.find("event");
  if (it == obj.end() || !it->is_string()) return {};
  return it->get_ref<const std::string&>();
}

bool is_critical_event_name(std::string_view name) {
  return name == "stopped" || name == "terminated" || name == "_closed";
}

std::string json_str_or(const nlohmann::json& obj, const char* key, std::string_view def = "") {
  if (!obj.is_object()) return std::string(def);
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_string()) return std::string(def);
  return it->get_ref<const std::string&>();
}

int json_int_or(const nlohmann::json& obj, const char* key, int def = 0) {
  if (!obj.is_object()) return def;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_number_integer()) return def;
  if (it->is_number_unsigned()) {
    uint64_t u = it->get<uint64_t>();
    if (u > static_cast<uint64_t>(std::numeric_limits<int>::max())) return def;
    return static_cast<int>(u);
  }
  int64_t v = it->get<int64_t>();
  if (v < std::numeric_limits<int>::min() || v > std::numeric_limits<int>::max()) return def;
  return static_cast<int>(v);
}

bool json_bool_or(const nlohmann::json& obj, const char* key, bool def = false) {
  if (!obj.is_object()) return def;
  auto it = obj.find(key);
  if (it == obj.end() || !it->is_boolean()) return def;
  return it->get<bool>();
}

bool ascii_iequals(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  for (size_t i = 0; i < a.size(); ++i) {
    unsigned char ca = static_cast<unsigned char>(a[i]);
    unsigned char cb = static_cast<unsigned char>(b[i]);
    if (ca >= 'A' && ca <= 'Z') ca = static_cast<unsigned char>(ca - 'A' + 'a');
    if (cb >= 'A' && cb <= 'Z') cb = static_cast<unsigned char>(cb - 'A' + 'a');
    if (ca != cb) return false;
  }
  return true;
}

bool parse_content_length_header(std::string_view hdr, size_t& content_len, std::string& err) {
  bool found = false;
  size_t pos = 0;
  while (pos <= hdr.size()) {
    size_t nl = hdr.find("\r\n", pos);
    std::string_view line =
        (nl == std::string_view::npos) ? hdr.substr(pos) : hdr.substr(pos, nl - pos);
    if (line.find('\n') != std::string_view::npos || line.find('\r') != std::string_view::npos) {
      err = "Malformed DAP header line ending";
      return false;
    }
    if (line.empty()) {
      err = "Malformed empty DAP header line";
      return false;
    }
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      err = "Malformed DAP header line";
      return false;
    }
    std::string_view key = line.substr(0, colon);
    while (!key.empty() && (key.front() == ' ' || key.front() == '\t')) key.remove_prefix(1);
    while (!key.empty() && (key.back() == ' ' || key.back() == '\t')) key.remove_suffix(1);
    if (key.empty()) {
      err = "Malformed empty DAP header key";
      return false;
    }
    std::string_view val = line.substr(colon + 1);
    while (!val.empty() && (val.front() == ' ' || val.front() == '\t')) val.remove_prefix(1);
    while (!val.empty() && (val.back() == ' ' || val.back() == '\t')) val.remove_suffix(1);

    if (ascii_iequals(key, "content-length")) {
      if (found) {
        err = "Duplicate Content-Length header";
        return false;
      }
      if (val.empty()) {
        err = "Empty Content-Length header";
        return false;
      }
      uint64_t parsed = 0;
      for (char c : val) {
        if (c < '0' || c > '9') {
          err = "Invalid Content-Length value";
          return false;
        }
        parsed = parsed * 10 + static_cast<uint64_t>(c - '0');
        if (parsed > kMaxDapBodyBytes) {
          err = "DAP frame exceeds maximum payload size";
          return false;
        }
      }
      content_len = static_cast<size_t>(parsed);
      found = true;
    }
    if (nl == std::string_view::npos) break;
    pos = nl + 2;
  }
  if (!found) {
    err = "Missing Content-Length header";
    return false;
  }
  return true;
}

// Fast iterative bracket-depth check so deeply nested payloads cannot trigger recursive copy UB.
bool check_json_depth(std::string_view sv, size_t max_depth) {
  size_t depth = 0;
  bool in_string = false;
  bool escape = false;
  for (char c : sv) {
    if (in_string) {
      if (escape) {
        escape = false;
      } else if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{' || c == '[') {
      if (++depth > max_depth) {
        return false;
      }
    } else if (c == '}' || c == ']') {
      if (depth > 0) --depth;
    }
  }
  return true;
}

void configure_connected_socket(evutil_socket_t fd) {
  if (fd < 0) return;
  int nodelay = 1;
  if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
                 sizeof(nodelay)) != 0) {
    (void)EVUTIL_SOCKET_ERROR();
  }
#ifdef SO_NOSIGPIPE
  int nosig = 1;
  if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&nosig),
                 sizeof(nosig)) != 0) {
    (void)EVUTIL_SOCKET_ERROR();
  }
#endif
#ifndef _WIN32
  int flags = fcntl(fd, F_GETFD, 0);
  if (flags >= 0 && fcntl(fd, F_SETFD, flags | FD_CLOEXEC) != 0) {
    (void)errno;
  }
#endif
}

struct TimeoutFlag {
  struct event_base* base = nullptr;
  bool fired = false;
};

void on_wait_timeout(evutil_socket_t /*fd*/, short /*what*/, void* arg) {
  auto* tf = static_cast<TimeoutFlag*>(arg);
  tf->fired = true;
  if (tf->base) {
    event_base_loopbreak(tf->base);
  }
}

class ScopedTimer {
 public:
  ScopedTimer(struct event_base* base, int64_t ms, TimeoutFlag& flag) {
    flag.base = base;
    flag.fired = false;
    if (ms >= 0) {
      ev_ = evtimer_new(base, on_wait_timeout, &flag);
      if (ev_) {
        struct timeval tv{};
        tv.tv_sec = static_cast<decltype(tv.tv_sec)>(ms / 1000);
        tv.tv_usec = static_cast<decltype(tv.tv_usec)>((ms % 1000) * 1000);
        if (evtimer_add(ev_, &tv) != 0) {
          event_free(ev_);
          ev_ = nullptr;
        }
      }
    }
  }
  ~ScopedTimer() {
    if (ev_) {
      event_del(ev_);
      event_free(ev_);
    }
  }

  ScopedTimer(const ScopedTimer&) = delete;
  ScopedTimer& operator=(const ScopedTimer&) = delete;

 private:
  struct event* ev_ = nullptr;
};

struct ConnectState {
  struct event_base* base = nullptr;
  bool done = false;
  bool ok = false;
  int sock_err = 0;
};

void on_connect_event(struct bufferevent* /*bev*/, short what, void* ctx) {
  auto* st = static_cast<ConnectState*>(ctx);
  if (what & BEV_EVENT_CONNECTED) {
    st->done = true;
    st->ok = true;
  } else if (what & (BEV_EVENT_ERROR | BEV_EVENT_EOF)) {
    st->done = true;
    st->ok = false;
    st->sock_err = EVUTIL_SOCKET_ERROR();
  }
  if (st->done && st->base) {
    event_base_loopbreak(st->base);
  }
}

}  // namespace

std::string encode_dap_frame(const nlohmann::json& msg) {
  std::string body = msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  std::string out;
  out.reserve(32 + body.size());
  out += "Content-Length: ";
  out += std::to_string(body.size());
  out += "\r\n\r\n";
  out += body;
  return out;
}

bool DapFrameParser::feed(std::string_view chunk, std::vector<nlohmann::json>& out,
                          std::string& err) {
  return feed(chunk, out, nullptr, err);
}

bool DapFrameParser::feed(std::string_view chunk, std::vector<nlohmann::json>& out,
                          std::vector<size_t>* out_bytes, std::string& err) {
  buf_.append(chunk.data(), chunk.size());

  while (true) {
    if (!has_header_) {
      size_t avail = buf_.size() - pos_;
      size_t hdr_abs = buf_.find("\r\n\r\n", pos_);
      if (hdr_abs == std::string::npos) {
        if (avail > kMaxDapHeaderBytes + 4) {
          err = "DAP header exceeds maximum size";
          reset();
          return false;
        }
        break;
      }
      size_t rel_hdr_end = hdr_abs - pos_;
      if (rel_hdr_end > kMaxDapHeaderBytes) {
        err = "DAP header exceeds maximum size";
        reset();
        return false;
      }
      size_t content_len = 0;
      if (!parse_content_length_header(std::string_view(buf_.data() + pos_, rel_hdr_end),
                                       content_len, err)) {
        reset();
        return false;
      }
      body_off_ = rel_hdr_end + 4;
      body_len_ = content_len;
      has_header_ = true;
      size_t bounded_res = pos_ + body_off_ + std::min<size_t>(body_len_, 65536);
      if (bounded_res > buf_.capacity()) {
        buf_.reserve(bounded_res);
      }
    }

    if (buf_.size() - pos_ < body_off_ + body_len_) {
      break;
    }

    std::string_view body(buf_.data() + pos_ + body_off_, body_len_);
    if (!check_json_depth(body, kMaxDapJsonDepth)) {
      err = "DAP JSON exceeds maximum nesting depth";
      reset();
      return false;
    }
    nlohmann::json parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded() || !parsed.is_object()) {
      err = "Malformed JSON object in DAP frame";
      reset();
      return false;
    }
    out.push_back(std::move(parsed));
    if (out_bytes) {
      out_bytes->push_back(body_len_);
    }
    pos_ += body_off_ + body_len_;
    has_header_ = false;
    body_off_ = 0;
    body_len_ = 0;
  }

  if (pos_ >= buf_.size()) {
    buf_.clear();
    pos_ = 0;
    if (buf_.capacity() > 65536) {
      std::string().swap(buf_);
    }
  } else if (pos_ > 0) {
    buf_.erase(0, pos_);
    pos_ = 0;
    if (buf_.size() <= 4096 && buf_.capacity() > 65536) {
      std::string(buf_).swap(buf_);
    }
  }
  return true;
}

DapClient::DapClient() {
  ensure_libevent_init();
  base_ = event_base_new();
}

DapClient::~DapClient() {
  close();
  if (base_) {
    event_base_free(base_);
    base_ = nullptr;
  }
}

void DapClient::close_bev_only() {
  if (bev_) {
    bufferevent_setcb(bev_, nullptr, nullptr, nullptr, nullptr);
    bufferevent_free(bev_);
    bev_ = nullptr;
  }
  if (conn_state_ != ConnState::kClosing) {
    conn_state_ = ConnState::kDisconnected;
  }
}

void DapClient::on_read(struct bufferevent* /*bev*/, void* ctx) {
  static_cast<DapClient*>(ctx)->handle_read();
}

void DapClient::on_event(struct bufferevent* /*bev*/, short what, void* ctx) {
  static_cast<DapClient*>(ctx)->handle_bev_event(what);
}

void DapClient::enqueue_event(nlohmann::json&& evt, size_t approx_bytes) {
  bool crit = is_critical_event_name(event_name_view(evt));
  size_t sz = std::max<size_t>(approx_bytes, 64);

  while (!events_.empty() &&
         (events_.size() >= kMaxQueuedEvents ||
          queued_event_bytes_ >= kMaxQueuedEventBytes ||
          sz > kMaxQueuedEventBytes - queued_event_bytes_)) {
    if (non_critical_events_ > 0) {
      for (auto it = events_.begin(); it != events_.end(); ++it) {
        if (!it->critical) {
          queued_event_bytes_ -= it->approx_bytes;
          --non_critical_events_;
          events_.erase(it);
          break;
        }
      }
    } else {
      queued_event_bytes_ -= events_.front().approx_bytes;
      events_.pop_front();
    }
  }

  events_.push_back({std::move(evt), sz, crit});
  queued_event_bytes_ += sz;
  if (!crit) {
    ++non_critical_events_;
  }
}

void DapClient::handle_read() {
  if (!bev_) return;
  try {
    struct evbuffer* in = bufferevent_get_input(bev_);
    std::vector<nlohmann::json> msgs;
    std::vector<size_t> msg_bytes;
    while (bev_) {
      size_t avail = evbuffer_get_length(in);
      if (avail == 0) break;
      char buf[16384];
      size_t n = bufferevent_read(bev_, buf, std::min(avail, sizeof(buf)));
      if (n == 0) break;
      std::string perr;
      if (!parser_.feed(std::string_view(buf, n), msgs, &msg_bytes, perr)) {
        read_err_ = std::move(perr);
        close_bev_only();
        if (conn_state_ != ConnState::kClosing) {
          enqueue_event(
              nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}},
              read_err_.size() + 64);
        }
        if (base_) event_base_loopbreak(base_);
        return;
      }
    }

    for (size_t idx = 0; idx < msgs.size(); ++idx) {
      auto& msg = msgs[idx];
      std::string mtype = json_str_or(msg, "type");
      if (mtype == "response") {
        int rseq = json_int_or(msg, "request_seq", -1);
        auto req_it = inflight_reqs_.find(rseq);
        if (req_it != inflight_reqs_.end()) {
          std::string cmd = json_str_or(msg, "command");
          bool ok = json_bool_or(msg, "success", false);
          if (!ok || cmd.empty() || cmd == req_it->second) {
            responses_[rseq] = std::move(msg);
          }
        }
      } else if (mtype == "event") {
        std::string_view ev_name = event_name_view(msg);
        if (!ev_name.empty() && ev_name.front() != '_') {
          size_t sz = (idx < msg_bytes.size()) ? msg_bytes[idx] : 64;
          enqueue_event(std::move(msg), sz);
        }
      }
    }

    if (!msgs.empty() && base_) {
      event_base_loopbreak(base_);
    }
  } catch (const std::exception& e) {
    read_err_ = std::string("Protocol error: ") + e.what();
    close_bev_only();
    if (conn_state_ != ConnState::kClosing) {
      enqueue_event(
          nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}},
          read_err_.size() + 64);
    }
    if (base_) event_base_loopbreak(base_);
  }
}

void DapClient::handle_bev_event(short what) {
  try {
    if (what & (BEV_EVENT_EOF | BEV_EVENT_ERROR)) {
      if ((what & BEV_EVENT_ERROR) && read_err_.empty()) {
        int sock_err = EVUTIL_SOCKET_ERROR();
        if (sock_err != 0) {
          read_err_ = std::string("Read error: ") + evutil_socket_error_to_string(sock_err);
        }
      }
      close_bev_only();
      if (conn_state_ != ConnState::kClosing) {
        enqueue_event(
            nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}});
      }
      if (base_) {
        event_base_loopbreak(base_);
      }
    }
  } catch (const std::exception& e) {
    read_err_ = std::string("Event error: ") + e.what();
    close_bev_only();
    if (base_) {
      event_base_loopbreak(base_);
    }
  } catch (...) {
    close_bev_only();
    if (base_) {
      event_base_loopbreak(base_);
    }
  }
}

bool DapClient::connect(const std::string& host, int port, std::string& err, int connect_timeout_ms) {
  close();
  if (!base_) {
    base_ = event_base_new();
    if (!base_) {
      err = "Failed to initialize libevent loop";
      return false;
    }
  }

  conn_state_ = ConnState::kDisconnected;
  read_err_.clear();
  parser_.reset();

  struct evutil_addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct evutil_addrinfo* res = nullptr;
  std::string port_str = std::to_string(port);
  int gai = evutil_getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    if (res) {
      evutil_freeaddrinfo(res);
    }
    err = "Cannot resolve " + host + ":" + port_str + ": " + evutil_gai_strerror(gai);
    return false;
  }

  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::milliseconds(std::max(1, connect_timeout_ms));
  struct bufferevent* chosen = nullptr;
  std::string last_err_str;

  for (struct evutil_addrinfo* p = res; p; p = p->ai_next) {
    if (interrupt_check_ && interrupt_check_()) {
      last_err_str = "Interrupted";
      break;
    }
    auto rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      deadline - std::chrono::steady_clock::now())
                      .count();
    if (rem_ms <= 0) {
      last_err_str = "Timed out";
      break;
    }

    struct bufferevent* cand = bufferevent_socket_new(base_, -1, BEV_OPT_CLOSE_ON_FREE);
    if (!cand) {
      last_err_str = "Failed to allocate socket bufferevent";
      continue;
    }

    ConnectState cst;
    cst.base = base_;
    bufferevent_setcb(cand, nullptr, nullptr, on_connect_event, &cst);

    if (bufferevent_socket_connect(cand, p->ai_addr, static_cast<int>(p->ai_addrlen)) < 0) {
      int se = EVUTIL_SOCKET_ERROR();
      last_err_str = se ? evutil_socket_error_to_string(se) : "connect failed";
      bufferevent_setcb(cand, nullptr, nullptr, nullptr, nullptr);
      bufferevent_free(cand);
      continue;
    }

    TimeoutFlag tf;
    ScopedTimer timer(base_, rem_ms, tf);
    while (!cst.done && !tf.fired) {
      if (interrupt_check_ && interrupt_check_()) {
        break;
      }
      int rc = event_base_loop(base_, EVLOOP_ONCE);
      if (rc < 0) break;
    }

    if (cst.done && cst.ok) {
      chosen = cand;
      break;
    }

    if (cst.done && cst.sock_err != 0) {
      last_err_str = evutil_socket_error_to_string(cst.sock_err);
    } else if (tf.fired) {
      last_err_str = "Timed out";
    } else {
      last_err_str = "Connection failed";
    }
    bufferevent_setcb(cand, nullptr, nullptr, nullptr, nullptr);
    bufferevent_free(cand);
  }

  evutil_freeaddrinfo(res);

  if (!chosen) {
    err = "Cannot connect to " + host + ":" + port_str + ": " +
          (last_err_str.empty() ? std::string("unknown error") : std::move(last_err_str));
    return false;
  }

  configure_connected_socket(bufferevent_getfd(chosen));
  bev_ = chosen;
  bufferevent_setcb(bev_, on_read, nullptr, on_event, this);
  if (bufferevent_enable(bev_, EV_READ | EV_WRITE) != 0) {
    err = "Failed to enable DAP socket events";
    close();
    return false;
  }
  conn_state_ = ConnState::kConnected;
  return true;
}

void DapClient::close() {
  conn_state_ = ConnState::kClosing;
  close_bev_only();
  conn_state_ = ConnState::kDisconnected;
  inflight_reqs_.clear();
  responses_.clear();
  events_.clear();
  queued_event_bytes_ = 0;
  non_critical_events_ = 0;
  parser_.reset();
}

int DapClient::next_seq() { return seq_++; }

bool DapClient::write_frame(const nlohmann::json& msg, std::string& err) {
  if (!bev_ || conn_state_ != ConnState::kConnected) {
    err = "Not connected";
    return false;
  }
  std::string frame = encode_dap_frame(msg);
  size_t queued = evbuffer_get_length(bufferevent_get_output(bev_));
  if (queued > kMaxDapOutputBytes || frame.size() > kMaxDapOutputBytes - queued) {
    err = "Outbound DAP write buffer limit exceeded";
    read_err_ = err;
    close_bev_only();
    if (conn_state_ != ConnState::kClosing) {
      enqueue_event(
          nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}},
          read_err_.size() + 64);
    }
    if (base_) event_base_loopbreak(base_);
    return false;
  }
  if (bufferevent_write(bev_, frame.data(), frame.size()) != 0) {
    err = "Failed to queue DAP frame for send";
    read_err_ = err;
    close_bev_only();
    if (conn_state_ != ConnState::kClosing) {
      enqueue_event(
          nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}},
          read_err_.size() + 64);
    }
    if (base_) event_base_loopbreak(base_);
    return false;
  }
  return true;
}

bool DapClient::send_async(const std::string& command, const nlohmann::json& arguments,
                           std::string& err) {
  nlohmann::json msg = {
      {"seq", next_seq()},
      {"type", "request"},
      {"command", command},
      {"arguments", arguments.is_null() ? nlohmann::json::object() : arguments},
  };
  return write_frame(msg, err);
}

bool DapClient::request(const std::string& command, const nlohmann::json& arguments, int timeout_ms,
                        nlohmann::json& out_resp, std::string& err) {
  out_resp = nlohmann::json();
  if (!bev_ || conn_state_ != ConnState::kConnected || !base_) {
    err = "Not connected";
    return false;
  }
  if (is_interrupted()) {
    err = "Interrupted";
    return false;
  }

  int req_seq = next_seq();
  inflight_reqs_[req_seq] = command;
  struct Cleanup {
    std::unordered_map<int, std::string>& inflight;
    std::unordered_map<int, nlohmann::json>& resps;
    int seq;
    ~Cleanup() {
      inflight.erase(seq);
      resps.erase(seq);
    }
  } cleanup{inflight_reqs_, responses_, req_seq};

  nlohmann::json msg = {
      {"seq", req_seq},
      {"type", "request"},
      {"command", command},
      {"arguments", arguments.is_null() ? nlohmann::json::object() : arguments},
  };
  if (!write_frame(msg, err)) {
    return false;
  }

  TimeoutFlag tf;
  ScopedTimer timer(base_, timeout_ms, tf);

  while (true) {
    auto it = responses_.find(req_seq);
    if (it != responses_.end()) {
      out_resp = std::move(it->second);
      responses_.erase(it);
      return true;
    }
    if (conn_state_ != ConnState::kConnected) {
      err = read_err_.empty() ? ("Connection closed waiting for '" + command + "'") : read_err_;
      return false;
    }
    if (interrupt_check_ && interrupt_check_()) {
      err = "Interrupted";
      return false;
    }
    if (tf.fired) {
      err = "Timed out waiting for DAP response to '" + command + "'";
      return false;
    }

    int rc = event_base_loop(base_, EVLOOP_ONCE);
    if (rc != 0) {
      auto late = responses_.find(req_seq);
      if (late != responses_.end()) {
        out_resp = std::move(late->second);
        responses_.erase(late);
        return true;
      }
      err = "Event loop failed waiting for '" + command + "'";
      return false;
    }
  }
}

bool DapClient::pop_event(nlohmann::json& out_evt) {
  if (events_.empty()) return false;
  queued_event_bytes_ -= events_.front().approx_bytes;
  if (!events_.front().critical && non_critical_events_ > 0) {
    --non_critical_events_;
  }
  out_evt = std::move(events_.front().msg);
  events_.pop_front();
  return true;
}

bool DapClient::wait_any_event(int timeout_ms, nlohmann::json& out_evt, std::string& err) {
  out_evt = nlohmann::json();
  if (pop_event(out_evt)) {
    return true;
  }
  if (!base_) {
    err = "Event loop not initialized";
    return false;
  }

  TimeoutFlag tf;
  ScopedTimer timer(base_, timeout_ms, tf);

  while (true) {
    if (pop_event(out_evt)) {
      return true;
    }
    if (conn_state_ != ConnState::kConnected) {
      err = read_err_.empty() ? "Connection closed waiting for event" : read_err_;
      return false;
    }
    if (interrupt_check_ && interrupt_check_()) {
      err = "Interrupted";
      return false;
    }
    if (tf.fired) {
      err = "Timed out waiting for event";
      return false;
    }

    int rc = event_base_loop(base_, EVLOOP_ONCE);
    if (rc != 0) {
      if (pop_event(out_evt)) {
        return true;
      }
      err = "Event loop failed waiting for event";
      return false;
    }
  }
}

bool DapClient::wait_event(const std::string& event_name, int timeout_ms, nlohmann::json& out_evt,
                           std::string& err) {
  out_evt = nlohmann::json();
  auto find_in_queue = [&]() -> bool {
    for (auto it = events_.begin(); it != events_.end(); ++it) {
      if (event_name_view(it->msg) == event_name) {
        queued_event_bytes_ -= it->approx_bytes;
        if (!it->critical && non_critical_events_ > 0) {
          --non_critical_events_;
        }
        out_evt = std::move(it->msg);
        events_.erase(it);
        return true;
      }
    }
    return false;
  };

  if (find_in_queue()) return true;
  if (!base_) {
    err = "Event loop not initialized";
    return false;
  }

  TimeoutFlag tf;
  ScopedTimer timer(base_, timeout_ms, tf);

  while (true) {
    if (find_in_queue()) {
      return true;
    }
    if (conn_state_ != ConnState::kConnected) {
      err = read_err_.empty() ? ("Connection closed waiting for event '" + event_name + "'")
                              : read_err_;
      return false;
    }
    if (interrupt_check_ && interrupt_check_()) {
      err = "Interrupted";
      return false;
    }
    if (tf.fired) {
      err = "Timed out waiting for event '" + event_name + "'";
      return false;
    }

    int rc = event_base_loop(base_, EVLOOP_ONCE);
    if (rc != 0) {
      if (find_in_queue()) {
        return true;
      }
      err = "Event loop failed waiting for event '" + event_name + "'";
      return false;
    }
  }
}

}  // namespace lpcdbg

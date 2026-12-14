#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

struct bufferevent;
struct event_base;

namespace lpcdbg {

inline constexpr size_t kMaxDapHeaderBytes = 4096;
inline constexpr size_t kMaxDapBodyBytes = 16 * 1024 * 1024;
inline constexpr size_t kMaxDapOutputBytes = 4 * 1024 * 1024;
inline constexpr size_t kMaxDapJsonDepth = 64;
inline constexpr size_t kMaxQueuedEvents = 4096;
inline constexpr size_t kMaxQueuedEventBytes = 32 * 1024 * 1024;

// Serialize a DAP JSON message into a Content-Length framed payload.
std::string encode_dap_frame(const nlohmann::json& msg);

// Incremental parser for DAP Content-Length framed JSON object streams.
class DapFrameParser {
 public:
  bool feed(std::string_view chunk, std::vector<nlohmann::json>& out, std::string& err);
  bool feed(std::string_view chunk, std::vector<nlohmann::json>& out,
            std::vector<size_t>* out_bytes, std::string& err);
  void reset() {
    buf_.clear();
    if (buf_.capacity() > 65536) {
      std::string().swap(buf_);
    }
    pos_ = 0;
    has_header_ = false;
    body_off_ = 0;
    body_len_ = 0;
  }

 private:
  std::string buf_;
  size_t pos_ = 0;
  bool has_header_ = false;
  size_t body_off_ = 0;
  size_t body_len_ = 0;
};

// Libevent-driven plain-TCP DAP client sharing an event_base with the terminal loop.
class DapClient {
 public:
  using InterruptCheck = std::function<bool()>;

  DapClient();
  ~DapClient();

  DapClient(const DapClient&) = delete;
  DapClient& operator=(const DapClient&) = delete;

  bool connect(const std::string& host, int port, std::string& err, int connect_timeout_ms = 5000);
  void close();

  bool is_connected() const { return conn_state_ == ConnState::kConnected; }
  bool has_pending_events() const { return !events_.empty(); }
  struct event_base* event_base() const { return base_; }
  void set_interrupt_check(InterruptCheck fn) { interrupt_check_ = std::move(fn); }
  bool is_interrupted() const { return interrupt_check_ && interrupt_check_(); }

  bool send_async(const std::string& command, const nlohmann::json& arguments, std::string& err);
  bool request(const std::string& command, const nlohmann::json& arguments, int timeout_ms,
               nlohmann::json& out_resp, std::string& err);

  bool pop_event(nlohmann::json& out_evt);
  bool wait_any_event(int timeout_ms, nlohmann::json& out_evt, std::string& err);
  bool wait_event(const std::string& event_name, int timeout_ms, nlohmann::json& out_evt,
                  std::string& err);

 private:
  struct QueuedEvent {
    nlohmann::json msg;
    size_t approx_bytes = 0;
    bool critical = false;
  };

  static void on_read(struct bufferevent* bev, void* ctx);
  static void on_event(struct bufferevent* bev, short what, void* ctx);

  void handle_read();
  void handle_bev_event(short what);
  void enqueue_event(nlohmann::json&& evt, size_t approx_bytes = 64);
  void close_bev_only();
  bool write_frame(const nlohmann::json& msg, std::string& err);
  int next_seq();

  struct event_base* base_ = nullptr;
  struct bufferevent* bev_ = nullptr;
  InterruptCheck interrupt_check_;
  DapFrameParser parser_;

  enum class ConnState : uint8_t {
    kDisconnected = 0,
    kConnected,
    kClosing,
  };

  ConnState conn_state_ = ConnState::kDisconnected;
  int seq_ = 1;

  std::unordered_map<int, std::string> inflight_reqs_;
  std::unordered_map<int, nlohmann::json> responses_;
  std::deque<QueuedEvent> events_;
  size_t queued_event_bytes_ = 0;
  size_t non_critical_events_ = 0;
  std::string read_err_;
};

}  // namespace lpcdbg

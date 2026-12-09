#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

namespace lpcdbg {

inline constexpr size_t kMaxDapHeaderBytes = 4096;
inline constexpr size_t kMaxDapBodyBytes = 16 * 1024 * 1024;

// Serialize a DAP JSON message into a Content-Length framed payload.
std::string encode_dap_frame(const nlohmann::json& msg);

// Incremental parser for DAP Content-Length framed JSON streams.
class DapFrameParser {
 public:
  bool feed(std::string_view chunk, std::vector<nlohmann::json>& out, std::string& err);
  void reset() { buf_.clear(); }

 private:
  std::string buf_;
};

// Thread-safe plain-TCP DAP client with background reader and wakeup pipe.
class DapClient {
 public:
  DapClient();
  ~DapClient();

  DapClient(const DapClient&) = delete;
  DapClient& operator=(const DapClient&) = delete;

  bool connect(const std::string& host, int port, std::string& err, int connect_timeout_ms = 5000);
  void close();

  bool is_connected() const { return connected_.load(); }
  int wake_fd() const;
  void drain_wake();

  bool send_async(const std::string& command, const nlohmann::json& arguments, std::string& err);
  bool request(const std::string& command, const nlohmann::json& arguments, int timeout_ms,
               nlohmann::json& out_resp, std::string& err);

  bool pop_event(nlohmann::json& out_evt);
  bool wait_event(const std::string& event_name, int timeout_ms, nlohmann::json& out_evt,
                  std::string& err);

 private:
  void reader_loop();
  void signal_wake();
  void close_socket_only();
  int next_seq();

  intptr_t sock_ = -1;
  int wake_read_fd_ = -1;
  int wake_write_fd_ = -1;

  std::atomic<bool> connected_{false};
  std::atomic<bool> closing_{false};
  std::thread reader_thread_;

  std::mutex send_mu_;
  int seq_ = 1;

  std::mutex mu_;
  std::condition_variable cv_;
  std::unordered_map<int, nlohmann::json> responses_;
  std::deque<nlohmann::json> events_;
  std::string read_err_;
};

}  // namespace lpcdbg

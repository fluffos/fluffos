#include "lpcdbg/dap_client.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>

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
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace lpcdbg {

namespace {

#ifdef _WIN32
struct WinsockInit {
  WinsockInit() {
    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);
  }
  ~WinsockInit() { WSACleanup(); }
};

void ensure_winsock() {
  static WinsockInit const init;
}

using SocketHandle = SOCKET;
constexpr SocketHandle kInvalidSock = INVALID_SOCKET;

SocketHandle to_handle(intptr_t s) { return s < 0 ? kInvalidSock : static_cast<SocketHandle>(s); }
intptr_t from_handle(SocketHandle s) { return s == kInvalidSock ? -1 : static_cast<intptr_t>(s); }

void close_native_socket(SocketHandle s) {
  if (s != kInvalidSock) {
    closesocket(s);
  }
}

void shutdown_native_socket(SocketHandle s) {
  if (s != kInvalidSock) {
    shutdown(s, SD_BOTH);
  }
}

bool set_nonblocking(SocketHandle s, bool nb) {
  u_long mode = nb ? 1 : 0;
  return ioctlsocket(s, FIONBIO, &mode) == 0;
}

int last_sock_err() { return WSAGetLastError(); }
bool is_in_progress(int err) { return err == WSAEWOULDBLOCK || err == WSAEINPROGRESS; }
std::string format_sock_err(int err) { return "Winsock error " + std::to_string(err); }
#else
using SocketHandle = int;
constexpr SocketHandle kInvalidSock = -1;

SocketHandle to_handle(intptr_t s) { return static_cast<int>(s); }
intptr_t from_handle(SocketHandle s) { return static_cast<intptr_t>(s); }

void close_native_socket(SocketHandle s) {
  if (s >= 0) {
    ::close(s);
  }
}

void shutdown_native_socket(SocketHandle s) {
  if (s >= 0) {
    ::shutdown(s, SHUT_RDWR);
  }
}

bool set_nonblocking(SocketHandle s, bool nb) {
  int flags = fcntl(s, F_GETFL, 0);
  if (flags < 0) return false;
  if (nb) {
    flags |= O_NONBLOCK;
  } else {
    flags &= ~O_NONBLOCK;
  }
  return fcntl(s, F_SETFL, flags) == 0;
}

int last_sock_err() { return errno; }
bool is_in_progress(int err) { return err == EINPROGRESS; }
std::string format_sock_err(int err) { return std::strerror(err); }
#endif

std::string to_lower_ascii(std::string_view sv) {
  std::string out(sv.size(), '\0');
  for (size_t i = 0; i < sv.size(); ++i) {
    out[i] = static_cast<char>(std::tolower(static_cast<unsigned char>(sv[i])));
  }
  return out;
}

std::string_view trim_ows(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) sv.remove_prefix(1);
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) sv.remove_suffix(1);
  return sv;
}

bool parse_content_length_header(std::string_view header, size_t& out_len, std::string& err) {
  bool found = false;
  size_t pos = 0;
  while (pos <= header.size()) {
    size_t nl = header.find("\r\n", pos);
    std::string_view line = (nl == std::string_view::npos) ? header.substr(pos)
                                                           : header.substr(pos, nl - pos);
    if (!line.empty()) {
      size_t colon = line.find(':');
      if (colon != std::string_view::npos) {
        std::string key = to_lower_ascii(trim_ows(line.substr(0, colon)));
        if (key == "content-length") {
          std::string_view val = trim_ows(line.substr(colon + 1));
          if (val.empty()) {
            err = "Empty Content-Length header";
            return false;
          }
          size_t parsed = 0;
          for (char ch : val) {
            if (ch < '0' || ch > '9') {
              err = "Invalid Content-Length value";
              return false;
            }
            size_t digit = static_cast<size_t>(ch - '0');
            if (parsed > (kMaxDapBodyBytes - digit) / 10) {
              err = "Content-Length exceeds maximum frame size";
              return false;
            }
            parsed = parsed * 10 + digit;
          }
          if (found && parsed != out_len) {
            err = "Conflicting Content-Length headers";
            return false;
          }
          out_len = parsed;
          found = true;
        }
      }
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

bool wait_connect_complete(SocketHandle s, int timeout_ms, int& out_err) {
#ifdef _WIN32
  fd_set wfds, efds;
  FD_ZERO(&wfds);
  FD_ZERO(&efds);
  FD_SET(s, &wfds);
  FD_SET(s, &efds);
  timeval tv{};
  tv.tv_sec = timeout_ms / 1000;
  tv.tv_usec = (timeout_ms % 1000) * 1000;
  int rc = select(0, nullptr, &wfds, &efds, timeout_ms >= 0 ? &tv : nullptr);
  if (rc == 0) {
    out_err = WSAETIMEDOUT;
    return false;
  }
  if (rc < 0) {
    out_err = last_sock_err();
    return false;
  }
  int so_err = 0;
  int slen = sizeof(so_err);
  if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &slen) != 0) {
    out_err = last_sock_err();
    return false;
  }
  if (so_err != 0) {
    out_err = so_err;
    return false;
  }
  return true;
#else
  pollfd pfd{};
  pfd.fd = s;
  pfd.events = POLLOUT;
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (true) {
    int rem = -1;
    if (timeout_ms >= 0) {
      auto left = std::chrono::duration_cast<std::chrono::milliseconds>(
          deadline - std::chrono::steady_clock::now());
      if (left.count() <= 0) {
        out_err = ETIMEDOUT;
        return false;
      }
      rem = static_cast<int>(left.count());
    }
    int rc = ::poll(&pfd, 1, rem);
    if (rc < 0 && errno == EINTR) continue;
    if (rc == 0) {
      out_err = ETIMEDOUT;
      return false;
    }
    if (rc < 0) {
      out_err = errno;
      return false;
    }
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, &so_err, &slen) != 0) {
      out_err = errno;
      return false;
    }
    if (so_err != 0) {
      out_err = so_err;
      return false;
    }
    return true;
  }
#endif
}

}  // namespace

std::string encode_dap_frame(const nlohmann::json& msg) {
  std::string body = msg.dump();
  std::string out = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n";
  out += body;
  return out;
}

bool DapFrameParser::feed(std::string_view chunk, std::vector<nlohmann::json>& out, std::string& err) {
  buf_.append(chunk.data(), chunk.size());
  while (true) {
    size_t hdr_end = buf_.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
      if (buf_.size() > kMaxDapHeaderBytes) {
        err = "DAP header exceeds maximum size";
        return false;
      }
      return true;
    }
    if (hdr_end > kMaxDapHeaderBytes) {
      err = "DAP header exceeds maximum size";
      return false;
    }
    size_t content_len = 0;
    if (!parse_content_length_header(std::string_view(buf_.data(), hdr_end), content_len, err)) {
      return false;
    }
    size_t payload_off = hdr_end + 4;
    if (buf_.size() - payload_off < content_len) {
      return true;
    }
    std::string_view body(buf_.data() + payload_off, content_len);
    nlohmann::json parsed = nlohmann::json::parse(body.begin(), body.end(), nullptr, false);
    if (parsed.is_discarded()) {
      err = "Malformed JSON in DAP frame";
      return false;
    }
    out.push_back(std::move(parsed));
    buf_.erase(0, payload_off + content_len);
  }
}

DapClient::DapClient() {
#ifdef _WIN32
  ensure_winsock();
#endif
}

DapClient::~DapClient() { close(); }

int DapClient::wake_fd() const { return wake_read_fd_; }

void DapClient::signal_wake() {
#ifndef _WIN32
  if (wake_write_fd_ >= 0) {
    char b = 1;
    ssize_t unused = ::write(wake_write_fd_, &b, 1);
    (void)unused;
  }
#endif
}

void DapClient::drain_wake() {
#ifndef _WIN32
  if (wake_read_fd_ >= 0) {
    char buf[64];
    iovec iov{buf, sizeof(buf)};
    while (::readv(wake_read_fd_, &iov, 1) > 0) {
    }
  }
#endif
}

void DapClient::close_socket_only() {
  SocketHandle s = to_handle(sock_);
  sock_ = -1;
  close_native_socket(s);
}

bool DapClient::connect(const std::string& host, int port, std::string& err, int connect_timeout_ms) {
  close();
  closing_ = false;
  read_err_.clear();

#ifndef _WIN32
  int fds[2] = {-1, -1};
  if (::pipe(fds) == 0) {
    for (int i = 0; i < 2; ++i) {
      int fl = fcntl(fds[i], F_GETFL, 0);
      if (fl >= 0) fcntl(fds[i], F_SETFL, fl | O_NONBLOCK);
      int fdfl = fcntl(fds[i], F_GETFD, 0);
      if (fdfl >= 0) fcntl(fds[i], F_SETFD, fdfl | FD_CLOEXEC);
    }
    wake_read_fd_ = fds[0];
    wake_write_fd_ = fds[1];
  }
#endif

  struct addrinfo hints {};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  struct addrinfo* res = nullptr;
  std::string port_str = std::to_string(port);
  int gai = getaddrinfo(host.c_str(), port_str.c_str(), &hints, &res);
  if (gai != 0 || !res) {
    err = std::string("Cannot resolve ") + host + ":" + port_str + ": " + gai_strerror(gai);
    close();
    return false;
  }

  SocketHandle s = kInvalidSock;
  int last_err = 0;
  for (struct addrinfo* p = res; p; p = p->ai_next) {
    SocketHandle cand = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
    if (cand == kInvalidSock) {
      last_err = last_sock_err();
      continue;
    }
    set_nonblocking(cand, true);
    int rc = ::connect(cand, p->ai_addr, static_cast<int>(p->ai_addrlen));
    if (rc == 0) {
      set_nonblocking(cand, false);
      s = cand;
      break;
    }
    int ce = last_sock_err();
    if (is_in_progress(ce)) {
      int werr = 0;
      if (wait_connect_complete(cand, connect_timeout_ms, werr)) {
        set_nonblocking(cand, false);
        s = cand;
        break;
      }
      last_err = werr;
    } else {
      last_err = ce;
    }
    close_native_socket(cand);
  }
  freeaddrinfo(res);

  if (s == kInvalidSock) {
    err = "Cannot connect to " + host + ":" + port_str + ": " + format_sock_err(last_err);
    close();
    return false;
  }

  int nodelay = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));

  sock_ = from_handle(s);
  connected_ = true;
  reader_thread_ = std::thread(&DapClient::reader_loop, this);
  return true;
}

void DapClient::close() {
  closing_ = true;
  {
    std::lock_guard<std::mutex> lk(send_mu_);
    SocketHandle s = to_handle(sock_);
    if (s != kInvalidSock) {
      shutdown_native_socket(s);
    }
  }
  if (reader_thread_.joinable()) {
    reader_thread_.join();
  }
  close_socket_only();
  connected_ = false;
#ifndef _WIN32
  if (wake_read_fd_ >= 0) {
    ::close(wake_read_fd_);
    wake_read_fd_ = -1;
  }
  if (wake_write_fd_ >= 0) {
    ::close(wake_write_fd_);
    wake_write_fd_ = -1;
  }
#endif
  {
    std::lock_guard<std::mutex> lk(mu_);
    responses_.clear();
    events_.clear();
  }
  cv_.notify_all();
}

int DapClient::next_seq() { return seq_++; }

bool DapClient::send_async(const std::string& command, const nlohmann::json& arguments,
                           std::string& err) {
  std::lock_guard<std::mutex> lk(send_mu_);
  SocketHandle s = to_handle(sock_);
  if (s == kInvalidSock || !connected_.load()) {
    err = "Not connected";
    return false;
  }
  nlohmann::json msg = {
      {"seq", next_seq()},
      {"type", "request"},
      {"command", command},
      {"arguments", arguments.is_null() ? nlohmann::json::object() : arguments},
  };
  std::string frame = encode_dap_frame(msg);
  size_t off = 0;
  while (off < frame.size()) {
    int left = static_cast<int>(std::min<size_t>(frame.size() - off, 65536));
#ifdef _WIN32
    int n = ::send(s, frame.data() + off, left, 0);
#else
    ssize_t n = ::send(s, frame.data() + off, static_cast<size_t>(left), MSG_NOSIGNAL);
#endif
    if (n <= 0) {
#ifndef _WIN32
      if (n < 0 && errno == EINTR) continue;
#endif
      err = "Send failed: " + format_sock_err(last_sock_err());
      return false;
    }
    off += static_cast<size_t>(n);
  }
  return true;
}

bool DapClient::request(const std::string& command, const nlohmann::json& arguments, int timeout_ms,
                        nlohmann::json& out_resp, std::string& err) {
  int req_seq = 0;
  std::string frame;
  {
    std::lock_guard<std::mutex> lk(send_mu_);
    SocketHandle s = to_handle(sock_);
    if (s == kInvalidSock || !connected_.load()) {
      err = "Not connected";
      return false;
    }
    req_seq = next_seq();
    nlohmann::json msg = {
        {"seq", req_seq},
        {"type", "request"},
        {"command", command},
        {"arguments", arguments.is_null() ? nlohmann::json::object() : arguments},
    };
    frame = encode_dap_frame(msg);
    size_t off = 0;
    while (off < frame.size()) {
      int left = static_cast<int>(std::min<size_t>(frame.size() - off, 65536));
#ifdef _WIN32
      int n = ::send(s, frame.data() + off, left, 0);
#else
      ssize_t n = ::send(s, frame.data() + off, static_cast<size_t>(left), MSG_NOSIGNAL);
#endif
      if (n <= 0) {
#ifndef _WIN32
        if (n < 0 && errno == EINTR) continue;
#endif
        err = "Send failed: " + format_sock_err(last_sock_err());
        return false;
      }
      off += static_cast<size_t>(n);
    }
  }

  std::unique_lock<std::mutex> lk(mu_);
  auto pred = [&]() {
    return responses_.find(req_seq) != responses_.end() || !connected_.load() || closing_.load();
  };
  if (timeout_ms >= 0) {
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred)) {
      err = "Timed out waiting for DAP response to '" + command + "'";
      return false;
    }
  } else {
    cv_.wait(lk, pred);
  }

  auto it = responses_.find(req_seq);
  if (it == responses_.end()) {
    err = read_err_.empty() ? ("Connection closed waiting for '" + command + "'") : read_err_;
    return false;
  }
  out_resp = std::move(it->second);
  responses_.erase(it);
  return true;
}

bool DapClient::pop_event(nlohmann::json& out_evt) {
  std::lock_guard<std::mutex> lk(mu_);
  if (events_.empty()) return false;
  out_evt = std::move(events_.front());
  events_.pop_front();
  return true;
}

bool DapClient::wait_event(const std::string& event_name, int timeout_ms, nlohmann::json& out_evt,
                           std::string& err) {
  std::unique_lock<std::mutex> lk(mu_);
  auto find_event = [&]() -> bool {
    for (auto it = events_.begin(); it != events_.end(); ++it) {
      if (it->value("event", "") == event_name) {
        out_evt = std::move(*it);
        events_.erase(it);
        return true;
      }
    }
    return false;
  };
  auto pred = [&]() {
    return find_event() || !connected_.load() || closing_.load();
  };

  if (timeout_ms >= 0) {
    if (!cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), pred)) {
      err = "Timed out waiting for event '" + event_name + "'";
      return false;
    }
  } else {
    cv_.wait(lk, pred);
  }

  if (out_evt.is_object() && out_evt.value("event", "") == event_name) {
    return true;
  }
  err = read_err_.empty() ? ("Connection closed waiting for event '" + event_name + "'") : read_err_;
  return false;
}

void DapClient::reader_loop() {
  DapFrameParser parser;
  char buf[16384];
  SocketHandle s = to_handle(sock_);
  while (!closing_.load()) {
    int n = static_cast<int>(::recv(s, buf, sizeof(buf), 0));
    if (n < 0) {
#ifndef _WIN32
      if (errno == EINTR) continue;
#endif
      if (!closing_.load()) {
        std::lock_guard<std::mutex> lk(mu_);
        read_err_ = "Read error: " + format_sock_err(last_sock_err());
      }
      break;
    }
    if (n == 0) {
      break;
    }
    std::vector<nlohmann::json> msgs;
    std::string perr;
    if (!parser.feed(std::string_view(buf, static_cast<size_t>(n)), msgs, perr)) {
      std::lock_guard<std::mutex> lk(mu_);
      read_err_ = std::move(perr);
      break;
    }
    if (!msgs.empty()) {
      {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto& msg : msgs) {
          std::string mtype = msg.value("type", "");
          if (mtype == "response") {
            int rseq = msg.value("request_seq", -1);
            if (rseq >= 0) {
              responses_[rseq] = std::move(msg);
            }
          } else if (mtype == "event") {
            events_.push_back(std::move(msg));
          }
        }
      }
      cv_.notify_all();
      signal_wake();
    }
  }

  connected_ = false;
  if (!closing_.load()) {
    {
      std::lock_guard<std::mutex> lk(mu_);
      events_.push_back(
          nlohmann::json{{"type", "event"}, {"event", "_closed"}, {"body", {{"reason", read_err_}}}});
    }
    cv_.notify_all();
    signal_wake();
  } else {
    cv_.notify_all();
  }
}

}  // namespace lpcdbg

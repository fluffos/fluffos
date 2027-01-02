// Debugger transport: a plain-TCP DAP listener on a PRIVATE libevent base.
//
// Unlike the player ports (src/net/transport_libevent.cc), this listener is
// deliberately NOT bound to the driver's main event base. It is serviced by
// explicit passes over its own base from three places (see debug_server.cc):
//   1. a recurring timer on the main base while the VM is idle,
//   2. the instruction hook every kPollEvery instructions while LPC runs
//      (this is what makes `pause` work inside a runaway loop),
//   3. the blocking stop loop while the VM is stopped at a breakpoint.
// Because the main base is parked while stopped, no heart_beats, call_outs or
// user commands can dispatch during a pause -- stop-the-world for free.

#include "base/std.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/listener.h>
#include <event2/util.h>
#ifndef _WIN32
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#else
#include <ws2tcpip.h>
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <string_view>

#include "debugger/debugger.h"

namespace dbg {

namespace {

struct CallbackScope {
  bool saved;
  CallbackScope() : saved(g_session.in_transport_callback) {
    g_session.in_transport_callback = true;
  }
  ~CallbackScope() { g_session.in_transport_callback = saved; }
};

std::string format_peer_ip(const struct sockaddr* addr) {
  if (!addr) {
    return "unknown";
  }
  char buf[64] = {0};
  if (addr->sa_family == AF_INET) {
    auto const* sin = reinterpret_cast<const struct sockaddr_in*>(addr);
    if (evutil_inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
      return buf;
    }
  } else if (addr->sa_family == AF_INET6) {
    auto const* sin6 = reinterpret_cast<const struct sockaddr_in6*>(addr);
    if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr)) {
      if (evutil_inet_ntop(AF_INET, &sin6->sin6_addr.s6_addr[12], buf, sizeof(buf))) {
        return buf;
      }
    } else if (evutil_inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) {
      return buf;
    }
  }
  return "unknown";
}

bool sockaddr_is_loopback(const struct sockaddr* addr) {
  if (!addr) {
    return false;
  }
  if (addr->sa_family == AF_INET) {
    auto const* sin = reinterpret_cast<const struct sockaddr_in*>(addr);
    return (ntohl(sin->sin_addr.s_addr) >> 24) == 127;
  }
  if (addr->sa_family == AF_INET6) {
    auto const* sin6 = reinterpret_cast<const struct sockaddr_in6*>(addr);
    if (IN6_IS_ADDR_LOOPBACK(&sin6->sin6_addr)) {
      return true;
    }
    if (IN6_IS_ADDR_V4MAPPED(&sin6->sin6_addr) && sin6->sin6_addr.s6_addr[12] == 127) {
      return true;
    }
    return false;
  }
  return false;
}

std::string_view trim_hws(std::string_view sv) {
  while (!sv.empty() && (sv.front() == ' ' || sv.front() == '\t')) {
    sv.remove_prefix(1);
  }
  while (!sv.empty() && (sv.back() == ' ' || sv.back() == '\t')) {
    sv.remove_suffix(1);
  }
  return sv;
}

bool ci_starts_with(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); i++) {
    if (tolower(static_cast<unsigned char>(s[i])) != prefix[i]) {
      return false;
    }
  }
  return true;
}

bool is_allowed_header_prefix(std::string_view line) {
  static constexpr std::string_view kCl = "content-length:";
  static constexpr std::string_view kCt = "content-type:";
  auto check_one = [line](std::string_view target) {
    size_t const n = std::min(line.size(), target.size());
    for (size_t i = 0; i < n; i++) {
      if (tolower(static_cast<unsigned char>(line[i])) != target[i]) {
        return false;
      }
    }
    return true;
  };
  return check_one(kCl) || check_one(kCt);
}

bool parse_cl_value(std::string_view raw, size_t max_msg_bytes, size_t& out) {
  std::string_view const value = trim_hws(raw);
  if (value.empty() || value.size() > 10) {
    return false;
  }
  unsigned long long n = 0;
  for (char ch : value) {
    if (ch < '0' || ch > '9') {
      return false;
    }
    n = n * 10 + static_cast<unsigned long long>(ch - '0');
  }
  if (n > max_msg_bytes) {
    return false;
  }
  out = static_cast<size_t>(n);
  return true;
}

bool parse_ct_value(std::string_view raw) {
  std::string_view const value = trim_hws(raw);
  static constexpr std::string_view kPrefix = "application/vscode-jsonrpc";
  if (!ci_starts_with(value, kPrefix)) {
    return false;
  }
  if (value.size() == kPrefix.size()) {
    return true;
  }
  char const sep = value[kPrefix.size()];
  return sep == ';' || sep == ' ' || sep == '\t';
}

void close_client_now() {
  auto& s = g_session;
  struct bufferevent* bev = s.client;
  if (!bev) {
    return;
  }
  bufferevent_setcb(bev, nullptr, nullptr, nullptr, nullptr);
  on_client_closed(bev);
  bufferevent_free(bev);  // closes underlying fd via BEV_OPT_CLOSE_ON_FREE
}

void on_read(struct bufferevent* bev, void* /*ctx*/) {
  try {
    auto& s = g_session;
    if (bev != s.client || s.is_closing()) {
      return;
    }
    bool framing_error = false;
    {
      CallbackScope cb_scope;
      struct evbuffer* in = bufferevent_get_input(bev);
      while (s.client == bev && !s.is_closing()) {
        size_t const avail = evbuffer_get_length(in);
        if (avail == 0) {
          break;
        }
        char buf[16384];
        size_t const n = bufferevent_read(bev, buf, std::min(avail, sizeof(buf)));
        if (n == 0) {
          break;
        }
        bool const ok = raw_frame_feed(
            s.inbuf, s.frame_state, buf, n,
            [bev](std::string&& msg) {
              dispatch_message(msg);
              return g_session.client == bev && !g_session.is_closing();
            },
            []() { return g_session.is_attached() ? kMaxInboundMsg : kMaxPreAuthMsgBytes; });
        if (!ok) {
          debug_message("Debugger: closing a TCP client that does not speak DAP framing.\n");
          s.inbuf.clear();
          s.inbuf.shrink_to_fit();
          s.frame_state = {};
          framing_error = true;
          break;
        }
      }
    }
    if (framing_error) {
      close_client_now();
      return;
    }
    if (s.client == bev && s.is_closing()) {
      struct evbuffer* out = bufferevent_get_output(bev);
      if (s.is_force_closing() || !out || evbuffer_get_length(out) == 0) {
        close_client_now();
      }
    }
  } catch (...) {
    close_client_now();
  }
}

void on_write(struct bufferevent* bev, void* /*ctx*/) {
  try {
    auto& s = g_session;
    if (bev == s.client && s.is_closing()) {
      struct evbuffer* out = bufferevent_get_output(bev);
      if (s.is_force_closing() || !out || evbuffer_get_length(out) == 0) {
        close_client_now();
      }
    }
  } catch (...) {
    close_client_now();
  }
}

void on_event(struct bufferevent* bev, short what, void* /*ctx*/) {
  try {
    auto& s = g_session;
    if (bev == s.client && (what & (BEV_EVENT_EOF | BEV_EVENT_ERROR))) {
      close_client_now();
    }
  } catch (...) {
    close_client_now();
  }
}

void on_accept(struct evconnlistener* /*listener*/, evutil_socket_t fd, struct sockaddr* addr,
               int /*addrlen*/, void* /*ctx*/) {
  try {
    auto& s = g_session;
    std::string const peer = format_peer_ip(addr);
    auto is_throttled = [&]() {
      auto bit = s.bad_token_by_ip.find(peer);
      return bit != s.bad_token_by_ip.end() && monotonic_ms() - bit->second < 1000;
    };
    if (is_throttled()) {
      // A wrong token in the last second from this IP: refuse immediately.
      evutil_closesocket(fd);
      return;
    }
    if (s.client) {
      if (s.is_closing() && !s.in_transport_callback) {
        // Previous client is only draining a final response; flush once and yield the slot
        // so an immediate client reconnect is never rejected spuriously.
        if (s.conn_state == ClientConnState::kDrainingClose) {
          struct evbuffer* out = bufferevent_get_output(s.client);
          evutil_socket_t const old_fd = bufferevent_getfd(s.client);
          if (out && evbuffer_get_length(out) > 0 && old_fd != -1) {
            if (evbuffer_unfreeze(out, 1) == 0) {
              if (evbuffer_write(out, old_fd) < 0) {
                debug_message("Debugger: evbuffer_write() on closing client failed.\n");
              }
              if (evbuffer_freeze(out, 1) != 0) {
                debug_message("Debugger: evbuffer_freeze() on closing client failed.\n");
              }
            }
          }
        }
        close_client_now();
        // Closing an unauthenticated draining session may just have recorded a cooldown for `peer`.
        if (is_throttled()) {
          evutil_closesocket(fd);
          return;
        }
      } else {
        // Single-client policy: reject the newcomer, keep the active session.
        debug_message("Debugger: rejecting second concurrent client.\n");
        evutil_closesocket(fd);
        return;
      }
    }
    if (evutil_make_socket_nonblocking(fd) == -1) {
      evutil_closesocket(fd);
      return;
    }
    int one = 1;
    if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
#ifndef _WIN32
                   &one,
#else
                   reinterpret_cast<const char*>(&one),
#endif
                   sizeof(one)) == -1) {
      debug_message("Debugger: setsockopt(TCP_NODELAY) failed: %s\n",
                    evutil_socket_error_to_string(evutil_socket_geterror(fd)));
    }
    struct bufferevent* bev = bufferevent_socket_new(s.base, fd, BEV_OPT_CLOSE_ON_FREE);
    if (!bev) {
      evutil_closesocket(fd);
      return;
    }
    fd = -1;  // owned by `bev` via BEV_OPT_CLOSE_ON_FREE from here on
    bufferevent_setcb(bev, on_read, on_write, on_event, nullptr);
    if (bufferevent_enable(bev, EV_READ | EV_WRITE) != 0) {
      bufferevent_free(bev);
      return;
    }
    on_client_established(bev, peer);
  } catch (...) {
    if (fd >= 0) {
      evutil_closesocket(fd);
    }
  }
}

void on_tick(evutil_socket_t /*fd*/, short /*what*/, void* /*arg*/) {
  // Guarantees transport_wait()'s EVLOOP_ONCE returns on a bounded interval.
}

}  // namespace

int64_t monotonic_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

void record_bad_token_ip(const std::string& ip) {
  auto& m = g_session.bad_token_by_ip;
  int64_t const now = monotonic_ms();
  if (m.size() >= 256) {
    for (auto it = m.begin(); it != m.end();) {
      if (now - it->second >= 5000) {
        it = m.erase(it);
      } else {
        ++it;
      }
    }
    if (m.size() >= 256) {
      auto oldest = std::min_element(m.begin(), m.end(),
                                     [](const auto& a, const auto& b) { return a.second < b.second; });
      if (oldest != m.end()) {
        m.erase(oldest);
      }
    }
  }
  m[ip] = now;
}

// Strict framing for plain-TCP DAP: accepts Content-Length and optional
// Content-Type: application/vscode-jsonrpc..., rejecting HTTP requests or
// arbitrary headers on the first mismatching byte.
bool raw_frame_feed(std::string& buf, RawFrameState& state, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver,
                    const std::function<size_t()>& max_msg_bytes_fn) {
  constexpr size_t kMaxHeader = 1024;
  buf.append(data, len);
  size_t cursor = 0;

  auto compact = [&] {
    if (cursor > 0 && !buf.empty()) {
      buf.erase(0, std::min(cursor, buf.size()));
    }
    if (buf.empty() && buf.capacity() > 65536) {
      buf.shrink_to_fit();
    }
  };

  for (;;) {
    std::string_view const rem(buf.data() + cursor, buf.size() - cursor);
    if (state.have_hdr) {
      if (rem.size() < state.body_off + state.body_len) {
        compact();
        return true;
      }
      std::string msg(rem.substr(state.body_off, state.body_len));
      cursor += state.body_off + state.body_len;
      state = {};
      if (!deliver(std::move(msg))) {
        compact();
        return true;
      }
      continue;
    }

    if (state.hdr_scan > rem.size() || state.hdr_line_pos > rem.size()) {
      state = {};
    }
    size_t const scan_from = state.hdr_scan > 3 ? state.hdr_scan - 3 : 0;
    size_t const hdr_end = rem.find("\r\n\r\n", scan_from);
    if (hdr_end == std::string_view::npos) {
      size_t pos = state.hdr_line_pos;
      size_t search_from = std::max(pos, state.hdr_scan > 0 ? state.hdr_scan - 1 : 0);
      while (true) {
        size_t const eol = rem.find("\r\n", search_from);
        if (eol == std::string_view::npos) {
          std::string_view const partial = rem.substr(pos);
          // When splitting "\r\n\r\n" right after the first "\r\n\r", allow the
          // solitary trailing "\r" after at least one complete header line.
          if (pos > 0 && partial == "\r") {
            break;
          }
          if (!is_allowed_header_prefix(partial)) {
            state = {};
            compact();
            return false;
          }
          break;
        }
        if (eol < pos) {
          state = {};
          compact();
          return false;
        }
        std::string_view const line = rem.substr(pos, eol - pos);
        if (line.empty() || !is_allowed_header_prefix(line)) {
          state = {};
          compact();
          return false;
        }
        pos = eol + 2;
        search_from = pos;
      }
      if (rem.size() > kMaxHeader) {
        state = {};
        compact();
        return false;
      }
      state.hdr_line_pos = pos;
      state.hdr_scan = rem.size();
      compact();
      return true;
    }

    if (hdr_end > kMaxHeader) {
      state = {};
      compact();
      return false;
    }

    bool seen_cl = false;
    bool seen_ct = false;
    size_t length = 0;
    size_t pos = 0;
    while (pos < hdr_end) {
      size_t const eol = rem.find("\r\n", pos);
      if (eol == std::string_view::npos || eol < pos || eol > hdr_end) {
        state = {};
        compact();
        return false;
      }
      std::string_view const line = rem.substr(pos, eol - pos);
      pos = eol + 2;
      size_t const colon = line.find(':');
      if (colon == std::string_view::npos) {
        state = {};
        compact();
        return false;
      }
      std::string name(line.substr(0, colon));
      for (auto& ch : name) {
        ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
      }
      std::string_view const val = line.substr(colon + 1);
      if (name == "content-length") {
        size_t const max_msg_bytes = max_msg_bytes_fn ? max_msg_bytes_fn() : kMaxInboundMsg;
        if (seen_cl || !parse_cl_value(val, max_msg_bytes, length)) {
          state = {};
          compact();
          return false;
        }
        seen_cl = true;
      } else if (name == "content-type") {
        if (seen_ct || !parse_ct_value(val)) {
          state = {};
          compact();
          return false;
        }
        seen_ct = true;
      } else {
        state = {};
        compact();
        return false;
      }
    }

    if (!seen_cl) {
      state = {};
      compact();
      return false;
    }

    size_t const body_off = hdr_end + 4;
    if (rem.size() < body_off || rem.size() - body_off < length) {
      state.have_hdr = true;
      state.body_off = body_off;
      state.body_len = length;
      state.hdr_scan = 0;
      state.hdr_line_pos = 0;
      compact();
      if (buf.capacity() < body_off + length) {
        buf.reserve(body_off + length);
      }
      return true;
    }
    std::string msg(rem.substr(body_off, length));
    cursor += body_off + length;
    state = {};
    if (!deliver(std::move(msg))) {
      compact();
      return true;
    }
  }
}

bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver,
                    const std::function<size_t()>& max_msg_bytes_fn) {
  RawFrameState state{};
  return raw_frame_feed(buf, state, data, len, deliver, max_msg_bytes_fn);
}

bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver, size_t max_msg_bytes) {
  return raw_frame_feed(buf, data, len, deliver, [max_msg_bytes]() { return max_msg_bytes; });
}

bool transport_init(const TransportConfig& cfg) {
  auto& s = g_session;

  s.base = event_base_new();
  if (!s.base) {
    return false;
  }

  struct evutil_addrinfo hints = {};
  struct evutil_addrinfo* res = nullptr;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = EVUTIL_AI_PASSIVE | EVUTIL_AI_NUMERICSERV;

  std::string const service = std::to_string(cfg.port);
  int const ret = evutil_getaddrinfo(cfg.address, service.c_str(), &hints, &res);
  if (ret != 0 || !res) {
    if (res) {
      evutil_freeaddrinfo(res);
    }
    event_base_free(s.base);
    s.base = nullptr;
    return false;
  }

  if (cfg.require_loopback) {
    for (struct evutil_addrinfo* p = res; p != nullptr; p = p->ai_next) {
      if (!sockaddr_is_loopback(p->ai_addr)) {
        debug_message(
            "Debugger: REFUSING to listen on non-loopback address %s (%s) without a "
            "'debugger password'; debugger disabled.\n",
            cfg.address ? cfg.address : "", format_peer_ip(p->ai_addr).c_str());
        evutil_freeaddrinfo(res);
        event_base_free(s.base);
        s.base = nullptr;
        return false;
      }
    }
  }

  for (struct evutil_addrinfo* p = res; p != nullptr; p = p->ai_next) {
    unsigned flags = LEV_OPT_CLOSE_ON_FREE | LEV_OPT_REUSEABLE | LEV_OPT_CLOSE_ON_EXEC;
#ifdef LEV_OPT_BIND_IPV4_AND_IPV6
    if (p->ai_family == AF_INET6) {
      auto const* sin6 = reinterpret_cast<const struct sockaddr_in6*>(p->ai_addr);
      if (IN6_IS_ADDR_UNSPECIFIED(&sin6->sin6_addr)) {
        flags |= LEV_OPT_BIND_IPV4_AND_IPV6;
      }
    }
#endif
    struct evconnlistener* l = evconnlistener_new_bind(
        s.base, on_accept, nullptr, flags, 8, p->ai_addr, static_cast<int>(p->ai_addrlen));
    if (l) {
      s.listeners.push_back(l);
    }
  }
  evutil_freeaddrinfo(res);

  if (s.listeners.empty()) {
    event_base_free(s.base);
    s.base = nullptr;
    return false;
  }

  s.tick_ev = event_new(s.base, -1, EV_PERSIST, on_tick, nullptr);
  if (!s.tick_ev) {
    for (auto* l : s.listeners) {
      evconnlistener_free(l);
    }
    s.listeners.clear();
    event_base_free(s.base);
    s.base = nullptr;
    return false;
  }
  return true;
}

void transport_shutdown() {
  auto& s = g_session;
  if (s.client) {
    struct evbuffer* out = bufferevent_get_output(s.client);
    evutil_socket_t fd = bufferevent_getfd(s.client);
    if (out && evbuffer_get_length(out) > 0 && fd != -1) {
      if (evbuffer_unfreeze(out, 1) == 0) {
        if (evbuffer_write(out, fd) < 0) {
          debug_message("Debugger: evbuffer_write() during shutdown failed.\n");
        }
        if (evbuffer_freeze(out, 1) != 0) {
          debug_message("Debugger: evbuffer_freeze() during shutdown failed.\n");
        }
      }
    }
    bufferevent_setcb(s.client, nullptr, nullptr, nullptr, nullptr);
    bufferevent_free(s.client);
    s.client = nullptr;
    s.conn_state = ClientConnState::kDisconnected;
    s.was_authed_session = false;
    s.pending_close_since_ms = 0;
  }
  for (auto* l : s.listeners) {
    if (l) {
      evconnlistener_free(l);
    }
  }
  s.listeners.clear();
  if (s.tick_ev) {
    event_free(s.tick_ev);
    s.tick_ev = nullptr;
  }
  if (s.base && !s.in_transport_callback) {
    event_base_free(s.base);
    s.base = nullptr;
  }
}

void transport_pump() {
  auto& s = g_session;
  if (s.base && event_base_loop(s.base, EVLOOP_NONBLOCK) < 0) {
    debug_message("Debugger: event_base_loop(EVLOOP_NONBLOCK) failed.\n");
  }
}

bool transport_wait() {
  auto& s = g_session;
  if (!s.base) {
    return false;
  }
  if (s.tick_ev) {
    struct timeval tv = {0, 100 * 1000};
    if (event_add(s.tick_ev, &tv) != 0) {
      debug_message("Debugger: event_add(tick_ev) failed.\n");
    }
  }
  // Blocks until the next event on the PRIVATE base; tick_ev bounds the wait.
  int const rc = event_base_loop(s.base, EVLOOP_ONCE);
  if (s.tick_ev && event_del(s.tick_ev) != 0) {
    debug_message("Debugger: event_del(tick_ev) failed.\n");
  }
  return rc >= 0;
}

void transport_send(const djson& msg) {
  auto& s = g_session;
  // `replace` keeps invalid UTF-8 from mudlib strings from throwing.
  std::string json = msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (!s.client) {
    // Unit tests invoke dispatch_message() without a live listener and inspect outq.
    if (!s.enabled) {
      s.outq.push_back(std::move(json));
    }
    return;
  }
  if (s.is_closing()) {
    return;
  }
  char hdr[64];
  int const hdr_len = snprintf(hdr, sizeof(hdr), "Content-Length: %zu\r\n\r\n", json.size());
  if (hdr_len <= 0 || static_cast<size_t>(hdr_len) >= sizeof(hdr)) {
    return;
  }
  struct evbuffer* out = bufferevent_get_output(s.client);
  if (!out) {
    transport_kill_client(false);
    return;
  }
  if (evbuffer_get_length(out) + static_cast<size_t>(hdr_len) + json.size() > kMaxOutqBytes) {
    debug_message("Debugger: client is not reading its responses (%zu bytes queued); closing.\n",
                  evbuffer_get_length(out));
    transport_kill_client(false);
    return;
  }
  if (json.size() >= 4096) {
    if (evbuffer_add(out, hdr, static_cast<size_t>(hdr_len)) != 0) {
      debug_message("Debugger: failed to queue DAP header; closing client.\n");
      transport_kill_client(false);
      return;
    }
    auto* owned = new std::string(std::move(json));
    if (evbuffer_add_reference(
            out, owned->data(), owned->size(),
            [](const void*, size_t, void* extra) { delete static_cast<std::string*>(extra); },
            owned) != 0) {
      int const wrc = bufferevent_write(s.client, owned->data(), owned->size());
      delete owned;
      if (wrc != 0) {
        debug_message("Debugger: failed to queue DAP payload; closing client.\n");
        transport_kill_client(false);
        return;
      }
    }
  } else {
    if (bufferevent_write(s.client, hdr, static_cast<size_t>(hdr_len)) != 0 ||
        bufferevent_write(s.client, json.data(), json.size()) != 0) {
      debug_message("Debugger: failed to queue DAP response; closing client.\n");
      transport_kill_client(false);
      return;
    }
  }
}

void transport_kill_client(bool flush) {
  auto& s = g_session;
  if (!s.client) {
    return;
  }
  struct evbuffer* out = bufferevent_get_output(s.client);
  bool const was_closing = s.is_closing();
  if (flush && out && evbuffer_get_length(out) > 0) {
    if (!s.is_force_closing()) {
      s.conn_state = ClientConnState::kDrainingClose;
    }
    if (!was_closing) {
      s.pending_close_since_ms = monotonic_ms();
    }
    if (bufferevent_disable(s.client, EV_READ) != 0) {
      debug_message("Debugger: bufferevent_disable(EV_READ) failed.\n");
    }
    return;
  }
  if (s.in_transport_callback) {
    if (!flush && out) {
      if (evbuffer_unfreeze(out, 1) == 0) {
        if (evbuffer_drain(out, evbuffer_get_length(out)) != 0) {
          debug_message("Debugger: evbuffer_drain() failed.\n");
        }
        if (evbuffer_freeze(out, 1) != 0) {
          debug_message("Debugger: evbuffer_freeze() failed.\n");
        }
      }
      s.conn_state = ClientConnState::kDeferredForceClose;
    } else if (!s.is_force_closing()) {
      s.conn_state = ClientConnState::kDrainingClose;
    }
    if (!was_closing) {
      s.pending_close_since_ms = monotonic_ms();
    }
    if (bufferevent_disable(s.client, EV_READ) != 0) {
      debug_message("Debugger: bufferevent_disable(EV_READ) failed.\n");
    }
    return;
  }
  close_client_now();
}

}  // namespace dbg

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
#include <cstring>
#include <ctime>
#include <string_view>

#include "debugger/debugger.h"

namespace dbg {

namespace {

constexpr size_t kMaxInboundMsg = 4u << 20;  // 4 MiB: a hostile client cap

struct CallbackScope {
  bool saved;
  CallbackScope() : saved(g_session.in_transport_callback) {
    g_session.in_transport_callback = true;
  }
  ~CallbackScope() { g_session.in_transport_callback = saved; }
};

std::string format_peer_ip(const struct sockaddr* addr) {
  char buf[64] = {0};
  if (addr) {
    if (addr->sa_family == AF_INET) {
      auto const* sin = reinterpret_cast<const struct sockaddr_in*>(addr);
      if (evutil_inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf))) {
        return buf;
      }
    } else if (addr->sa_family == AF_INET6) {
      auto const* sin6 = reinterpret_cast<const struct sockaddr_in6*>(addr);
      if (evutil_inet_ntop(AF_INET6, &sin6->sin6_addr, buf, sizeof(buf))) {
        return buf;
      }
    }
  }
  return "unknown";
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
  auto& s = g_session;
  if (bev != s.client || s.pending_close) {
    return;
  }
  bool framing_error = false;
  {
    CallbackScope cb_scope;
    struct evbuffer* in = bufferevent_get_input(bev);
    while (s.client == bev && !s.pending_close) {
      size_t const avail = evbuffer_get_length(in);
      if (avail == 0) {
        break;
      }
      char buf[16384];
      size_t const n = bufferevent_read(bev, buf, std::min(avail, sizeof(buf)));
      if (n == 0) {
        break;
      }
      bool const ok = raw_frame_feed(s.inbuf, buf, n, [bev](std::string&& msg) {
        dispatch_message(msg);
        return g_session.client == bev && !g_session.pending_close;
      });
      if (!ok) {
        debug_message("Debugger: closing a TCP client that does not speak DAP framing.\n");
        s.inbuf.clear();
        framing_error = true;
        break;
      }
    }
  }
  if (framing_error) {
    close_client_now();
    return;
  }
  if (s.client == bev && s.pending_close &&
      evbuffer_get_length(bufferevent_get_output(bev)) == 0) {
    close_client_now();
  }
}

void on_write(struct bufferevent* bev, void* /*ctx*/) {
  auto& s = g_session;
  if (bev == s.client && s.pending_close &&
      evbuffer_get_length(bufferevent_get_output(bev)) == 0) {
    close_client_now();
  }
}

void on_event(struct bufferevent* bev, short what, void* /*ctx*/) {
  auto& s = g_session;
  if (bev == s.client && (what & (BEV_EVENT_EOF | BEV_EVENT_ERROR))) {
    close_client_now();
  }
}

void on_accept(struct evconnlistener* /*listener*/, evutil_socket_t fd, struct sockaddr* addr,
               int /*addrlen*/, void* /*ctx*/) {
  auto& s = g_session;
  if (time(nullptr) - s.last_bad_token < 1) {
    // A wrong token in the last second: refuse immediately, so a password
    // cannot be guessed at connection rate.
    evutil_closesocket(fd);
    return;
  }
  if (s.client) {
    // Single-client policy: reject the newcomer, keep the active session.
    debug_message("Debugger: rejecting second concurrent client.\n");
    evutil_closesocket(fd);
    return;
  }
  if (evutil_make_socket_nonblocking(fd) == -1) {
    evutil_closesocket(fd);
    return;
  }
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY,
#ifndef _WIN32
             &one,
#else
             reinterpret_cast<const char*>(&one),
#endif
             sizeof(one));
  struct bufferevent* bev = bufferevent_socket_new(s.base, fd, BEV_OPT_CLOSE_ON_FREE);
  if (!bev) {
    evutil_closesocket(fd);
    return;
  }
  bufferevent_setcb(bev, on_read, on_write, on_event, nullptr);
  bufferevent_enable(bev, EV_READ | EV_WRITE);
  on_client_established(bev, format_peer_ip(addr));
}

void on_tick(evutil_socket_t /*fd*/, short /*what*/, void* /*arg*/) {
  // Purpose: guarantee transport_wait()'s EVLOOP_ONCE returns on a bounded
  // interval so the stop loop can notice state changes (client death, driver
  // shutdown) even on an otherwise silent connection.
}

}  // namespace

// Strict Content-Length framing for plain-TCP DAP: every header line must be
// Content-Length, so a browser's cross-origin HTTP fetch() ("POST / HTTP/1.1")
// is rejected on the request line before any body is read.
bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver) {
  constexpr size_t kMaxHeader = 1024;
  buf.append(data, len);
  for (;;) {
    size_t const hdr_end = buf.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
      static constexpr char kName[] = "content-length:";
      size_t const n = std::min(buf.size(), sizeof(kName) - 1);
      for (size_t i = 0; i < n; i++) {
        if (tolower(static_cast<unsigned char>(buf[i])) != kName[i]) {
          return false;
        }
      }
      return buf.size() <= kMaxHeader;
    }
    if (hdr_end > kMaxHeader) {
      return false;
    }
    long long length = -1;
    size_t pos = 0;
    while (pos < hdr_end) {
      size_t eol = buf.find("\r\n", pos);
      std::string_view line(buf.data() + pos, eol - pos);
      pos = eol + 2;
      size_t const colon = line.find(':');
      if (colon == std::string_view::npos || length >= 0) {
        return false;  // not a header, or a second one
      }
      std::string name(line.substr(0, colon));
      for (auto& ch : name) {
        ch = static_cast<char>(tolower(static_cast<unsigned char>(ch)));
      }
      if (name != "content-length") {
        return false;
      }
      std::string_view value = line.substr(colon + 1);
      while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
        value.remove_prefix(1);
      }
      if (value.empty() || value.size() > 10) {
        return false;
      }
      length = 0;
      for (char ch : value) {
        if (ch < '0' || ch > '9') {
          return false;
        }
        length = length * 10 + (ch - '0');
      }
    }
    if (length < 0 || static_cast<size_t>(length) > kMaxInboundMsg) {
      return false;
    }
    size_t const body = hdr_end + 4;
    if (buf.size() - body < static_cast<size_t>(length)) {
      return true;  // wait for the rest of the body
    }
    std::string msg = buf.substr(body, length);
    buf.erase(0, body + length);
    if (!deliver(std::move(msg))) {
      return true;
    }
  }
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

  for (struct evutil_addrinfo* p = res; p != nullptr; p = p->ai_next) {
    struct evconnlistener* l = evconnlistener_new_bind(
        s.base, on_accept, nullptr, LEV_OPT_CLOSE_ON_FREE | LEV_OPT_REUSEABLE | LEV_OPT_CLOSE_ON_EXEC,
        8, p->ai_addr, static_cast<int>(p->ai_addrlen));
    if (l) {
      s.listener = l;
      break;
    }
  }
  evutil_freeaddrinfo(res);

  if (!s.listener) {
    event_base_free(s.base);
    s.base = nullptr;
    return false;
  }

  s.tick_ev = event_new(s.base, -1, EV_PERSIST, on_tick, nullptr);
  struct timeval tv = {0, 100 * 1000};
  event_add(s.tick_ev, &tv);
  return true;
}

void transport_shutdown() {
  auto& s = g_session;
  if (s.client) {
    bufferevent_setcb(s.client, nullptr, nullptr, nullptr, nullptr);
    bufferevent_free(s.client);
    s.client = nullptr;
  }
  if (s.listener) {
    evconnlistener_free(s.listener);
    s.listener = nullptr;
  }
  if (s.tick_ev) {
    event_free(s.tick_ev);
    s.tick_ev = nullptr;
  }
  if (s.base) {
    event_base_free(s.base);
    s.base = nullptr;
  }
}

void transport_pump() {
  auto& s = g_session;
  if (s.base) {
    event_base_loop(s.base, EVLOOP_NONBLOCK);
  }
}

void transport_wait() {
  auto& s = g_session;
  if (s.base) {
    // Blocks until the next event on the PRIVATE base; tick_ev bounds the
    // wait to ~100ms. libevent retries EINTR (e.g. a stray SIGVTALRM)
    // internally.
    event_base_loop(s.base, EVLOOP_ONCE);
  }
}

void transport_send(const djson& msg) {
  auto& s = g_session;
  // `replace` keeps invalid UTF-8 from mudlib strings from throwing.
  std::string json = msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  if (!s.client) {
    // Unit tests invoke dispatch_message() without a live client and inspect outq.
    s.outq.push_back(std::move(json));
    return;
  }
  std::string framed = "Content-Length: " + std::to_string(json.size()) + "\r\n\r\n";
  framed.append(json);
  struct evbuffer* out = bufferevent_get_output(s.client);
  if (evbuffer_get_length(out) + framed.size() > kMaxOutqBytes) {
    debug_message("Debugger: client is not reading its responses (%zu bytes queued); closing.\n",
                  evbuffer_get_length(out));
    transport_kill_client(false);
    return;
  }
  bufferevent_write(s.client, framed.data(), framed.size());
}

void transport_kill_client(bool flush) {
  auto& s = g_session;
  if (!s.client) {
    return;
  }
  struct evbuffer* out = bufferevent_get_output(s.client);
  if (flush && evbuffer_get_length(out) > 0) {
    s.pending_close = true;
    bufferevent_disable(s.client, EV_READ);
    return;
  }
  if (s.in_transport_callback) {
    if (!flush) {
      evbuffer_drain(out, evbuffer_get_length(out));
    }
    s.pending_close = true;
    bufferevent_disable(s.client, EV_READ);
    return;
  }
  close_client_now();
}

}  // namespace dbg

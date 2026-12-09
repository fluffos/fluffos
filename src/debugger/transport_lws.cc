// Debugger transport: a standalone libwebsockets context on a PRIVATE
// libevent base.
//
// Unlike the player websocket ports (src/net/websocket.cc), this context is
// deliberately NOT bound to the driver's main event base.  It is serviced by
// explicit passes over its own base from three places (see debug_server.cc):
//   1. a recurring timer on the main base while the VM is idle,
//   2. the instruction hook every kPollEvery instructions while LPC runs
//      (this is what makes `pause` work inside a runaway loop),
//   3. the blocking stop loop while the VM is stopped at a breakpoint.
// Because the main base is parked while stopped, no heart_beats, call_outs or
// user commands can dispatch during a pause -- stop-the-world for free.

#include "base/std.h"

#include <event2/event.h>
#include <libwebsockets.h>

#include <algorithm>
#include <cctype>
#include <cstring>
#include <string_view>
#include <ctime>

#include "debugger/debugger.h"

namespace dbg {

namespace {

constexpr size_t kMaxInboundMsg = 4u << 20;  // 4 MiB: a hostile client cap

struct CallbackScope {
  bool saved;
  CallbackScope() : saved(g_session.in_lws_callback) { g_session.in_lws_callback = true; }
  ~CallbackScope() { g_session.in_lws_callback = saved; }
};

// Hands queued messages to lws until the pipe chokes. Returns -1 when the
// connection should now close (the caller's callback returns it).
int drain_outq(struct lws* wsi) {
  auto& s = g_session;
  // One complete DAP message per ws TEXT frame, or one Content-Length frame
  // on the raw transport. lws consumes the whole payload on success
  // (partials are buffered and flushed internally); when the pipe chokes,
  // lws's own POLLOUT path fires the writable callback again, and we
  // re-request below whenever data remains (same pattern as ws_ascii.cc /
  // ws_telnet.cc). Never re-arm from inside the callback otherwise (AGENTS.md
  // section 14).
  while (!s.outq.empty() && !lws_send_pipe_choked(wsi)) {
    const std::string& msg = s.outq.front();
    std::string header;
    if (s.client_raw) {
      header = "Content-Length: " + std::to_string(msg.size()) + "\r\n\r\n";
    }
    size_t const total = header.size() + msg.size();
    std::vector<unsigned char> buf(LWS_PRE + total);
    memcpy(buf.data() + LWS_PRE, header.data(), header.size());
    memcpy(buf.data() + LWS_PRE + header.size(), msg.data(), msg.size());
    int m = lws_write(wsi, buf.data() + LWS_PRE, total, s.client_raw ? LWS_WRITE_RAW : LWS_WRITE_TEXT);
    if (m < static_cast<int>(total)) {
      lwsl_warn("debugger: write failed (%d)\n", m);
      return -1;
    }
    s.outq_bytes -= msg.size();
    s.outq.pop_front();
  }
  if (!s.outq.empty()) {
    lws_callback_on_writable(wsi);
  } else if (s.pending_close) {
    // Our own queue -- NOT lws's internal truncated-send buffer -- has
    // now fully drained: safe to sever the connection. Do not rely on
    // lws's PENDING_FLUSH_STORED_SEND_BEFORE_CLOSE for this: that only
    // flushes a partial lws_write() lws already attempted, and knows
    // nothing about messages still sitting in outq waiting for their
    // first lws_write() call -- gating the close on that raced ahead of
    // this very drain loop and dropped the response entirely.
    return -1;
  }
  return 0;
}

int dap_callback(struct lws* wsi, enum lws_callback_reasons reason, void* /*user*/, void* in,
                 size_t len) {
  CallbackScope cb_scope;
  auto& s = g_session;
  switch (reason) {
    case LWS_CALLBACK_FILTER_PROTOCOL_CONNECTION:
      // Refuse any handshake carrying an Origin header before the upgrade
      // completes. Browsers always send one, DAP clients (the VS Code
      // extension, tools/dap-ws-bridge.js, nvim-dap) never do -- and without
      // this, any web page the developer opened could
      // `new WebSocket("ws://127.0.0.1:PORT", "dap")`, attach under the
      // default loopback/no-password config, read any mudlib file and freeze
      // the mud. The peer address can't tell them apart: it is 127.0.0.1 for
      // both (DNS rebinding included).
      if (lws_hdr_total_length(wsi, WSI_TOKEN_ORIGIN) > 0) {
        char origin[128] = {0};
        lws_hdr_copy(wsi, origin, sizeof(origin), WSI_TOKEN_ORIGIN);
        debug_message("Debugger: refused a connection from a web page (Origin: %s).\n", origin);
        return -1;
      }
      if (time(nullptr) - s.last_bad_token < 1) {
        // A wrong token in the last second: refuse before the upgrade, so a
        // password can't be guessed at connection rate.
        return -1;
      }
      break;
    case LWS_CALLBACK_ESTABLISHED:
      if (s.client) {
        // Single-client policy: reject the newcomer, keep the session.
        lwsl_warn("debugger: rejecting second concurrent client\n");
        return -1;
      }
      on_client_established(wsi, false);
      break;
    case LWS_CALLBACK_CLOSED:
      on_client_closed(wsi);
      break;
    case LWS_CALLBACK_SERVER_WRITEABLE:
      if (wsi != s.client) {
        break;
      }
      return drain_outq(wsi);
    case LWS_CALLBACK_RECEIVE: {
      if (wsi != s.client || len == 0) {
        break;
      }
      if (lws_frame_is_binary(wsi)) {
        return -1;  // DAP is JSON text
      }
      s.inbuf.append(static_cast<const char*>(in), len);
      if (s.inbuf.size() > kMaxInboundMsg) {
        lwsl_warn("debugger: inbound message too large, closing\n");
        s.inbuf.clear();
        return -1;
      }
      if (lws_is_final_fragment(wsi)) {
        std::string msg;
        msg.swap(s.inbuf);
        dispatch_message(msg);
        if (s.pending_close && s.outq.empty()) {
          return -1;
        }
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

// The raw-TCP transport ('debugger tcp port'): the same session behind
// standard DAP base-protocol framing, so editors attach with no bridge.
//
// There is no Origin header to refuse here, but a web page can still reach a
// loopback port: a cross-origin fetch() POST arrives as an HTTP request whose
// body could be a DAP message. The framing is therefore STRICT -- every header
// line must be Content-Length, so the request line ("POST / HTTP/1.1") closes
// the connection before any body is read. Browsers cannot send a request
// that starts with a header line of our choosing.
int raw_callback(struct lws* wsi, enum lws_callback_reasons reason, void* /*user*/, void* in,
                 size_t len) {
  CallbackScope cb_scope;
  auto& s = g_session;
  switch (reason) {
    case LWS_CALLBACK_RAW_ADOPT:
      if (time(nullptr) - s.last_bad_token < 1) {
        return -1;  // a wrong token in the last second (see dap_callback)
      }
      if (s.client) {
        lwsl_warn("debugger: rejecting second concurrent client\n");
        return -1;
      }
      on_client_established(wsi, true);
      break;
    case LWS_CALLBACK_RAW_CLOSE:
      on_client_closed(wsi);
      break;
    case LWS_CALLBACK_RAW_WRITEABLE:
      if (wsi != s.client) {
        break;
      }
      return drain_outq(wsi);
    case LWS_CALLBACK_RAW_RX: {
      if (wsi != s.client || len == 0) {
        break;
      }
      bool const ok = raw_frame_feed(s.inbuf, static_cast<const char*>(in), len,
                                     [wsi](std::string&& msg) {
                                       dispatch_message(msg);
                                       // A message can end the session (bad
                                       // token, disconnect): stop delivering.
                                       return g_session.client == wsi && !g_session.pending_close;
                                     });
      if (!ok) {
        debug_message("Debugger: closing a TCP client that does not speak DAP framing.\n");
        s.inbuf.clear();
        return -1;
      }
      if (s.pending_close && s.outq.empty()) {
        return -1;
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

struct lws_protocols raw_protocols[] = {
    {"dap-raw", raw_callback, 0, 64 * 1024, 0},
    {nullptr, nullptr, 0, 0, 0} /* terminator */
};

// Own protocols table -- never share the player ports' table.  Clients must
// request the "dap" subprotocol on upgrade.
struct lws_protocols dbg_protocols[] = {
    {"http", lws_callback_http_dummy, 0, 0, 0},
    {"dap", dap_callback, 0, 64 * 1024, 1},
    {nullptr, nullptr, 0, 0, 0} /* terminator */
};

void on_tick(evutil_socket_t /*fd*/, short /*what*/, void* /*arg*/) {
  // Purpose: guarantee transport_wait()'s EVLOOP_ONCE returns on a bounded
  // interval so the stop loop can notice state changes (client death, driver
  // shutdown) even on an otherwise silent connection.
}

}  // namespace

bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver) {
  constexpr size_t kMaxHeader = 1024;
  buf.append(data, len);
  for (;;) {
    size_t const hdr_end = buf.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
      // Reject a non-DAP peer as soon as its first line is visibly wrong,
      // not only once the whole header arrived.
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

  struct lws_context_creation_info info = {};
  void* foreign_loops[1] = {s.base};

  // The context's own vhost is the websocket listener, or no listener at
  // all when only the TCP port is configured.
  info.port = cfg.ws_port > 0 ? cfg.ws_port : CONTEXT_PORT_NO_LISTEN;
  info.iface = cfg.address;
  info.protocols = dbg_protocols;
  info.foreign_loops = foreign_loops;
  info.options = LWS_SERVER_OPTION_LIBEVENT | LWS_SERVER_OPTION_VALIDATE_UTF8;
  info.vhost_name = "debugger";
  info.pt_serv_buf_size = 64 * 1024;
  if (cfg.ws_port > 0 && !cfg.tls_cert.empty()) {
    info.options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
    info.ssl_cert_filepath = cfg.tls_cert.c_str();
    info.ssl_private_key_filepath = cfg.tls_key.c_str();
  }

  s.ctx = lws_create_context(&info);
  if (!s.ctx) {
    event_base_free(s.base);
    s.base = nullptr;
    return false;
  }

  if (cfg.tcp_port > 0) {
    struct lws_context_creation_info raw = {};
    raw.port = cfg.tcp_port;
    raw.iface = cfg.address;
    raw.protocols = raw_protocols;
    raw.options = LWS_SERVER_OPTION_ADOPT_APPLY_LISTEN_ACCEPT_CONFIG;
    raw.listen_accept_role = "raw-skt";
    raw.listen_accept_protocol = "dap-raw";
    raw.vhost_name = "debugger-tcp";
    if (!lws_create_vhost(s.ctx, &raw)) {
      lws_context_destroy(s.ctx);
      s.ctx = nullptr;
      event_base_free(s.base);
      s.base = nullptr;
      return false;
    }
  }

  s.tick_ev = event_new(s.base, -1, EV_PERSIST, on_tick, nullptr);
  struct timeval tv = {0, 100 * 1000};
  event_add(s.tick_ev, &tv);
  return true;
}

void transport_shutdown() {
  auto& s = g_session;
  if (s.ctx) {
    lws_context_destroy(s.ctx);
    s.ctx = nullptr;
    s.client = nullptr;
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
    // wait to ~100ms.  libevent retries EINTR (e.g. a stray SIGVTALRM)
    // internally.
    event_base_loop(s.base, EVLOOP_ONCE);
  }
}

void transport_send(const djson& msg) {
  auto& s = g_session;
  // `replace` keeps invalid UTF-8 from mudlib strings from throwing.
  s.outq.push_back(msg.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
  s.outq_bytes += s.outq.back().size();
  if (s.outq_bytes > kMaxOutqBytes) {
    debug_message("Debugger: client is not reading its responses (%zu bytes queued); closing.\n",
                  s.outq_bytes);
    s.outq.clear();
    s.outq_bytes = 0;
    transport_kill_client(false);
    return;
  }
  if (s.client) {
    lws_callback_on_writable(s.client);
  }
}

void transport_kill_client(bool flush) {
  auto& s = g_session;
  if (!s.client) {
    return;
  }
  if (s.in_lws_callback) {
    if (!flush) {
      s.outq.clear();
      s.outq_bytes = 0;
    }
    s.pending_close = true;
    if (!s.outq.empty()) {
      lws_callback_on_writable(s.client);
    }
    return;
  }
  if (flush && !s.outq.empty()) {
    // Defer the actual close to LWS_CALLBACK_SERVER_WRITEABLE, once our own
    // outq (not lws's internal buffer) has been handed off in full.
    s.pending_close = true;
    lws_callback_on_writable(s.client);
    return;
  }
  // Close synchronously, NOT LWS_TO_KILL_ASYNC. An async kill only takes
  // effect at lws's next internal timeout check, which is driven by lws's
  // own periodic scheduler -- but this context lives on a PRIVATE libevent
  // base that we service exclusively via explicit EVLOOP_NONBLOCK pumps, so
  // that scheduler never runs and an async kill is never processed (the
  // connection lingers forever; the auth-timeout in debugger_tick() fires
  // every tick but the socket never actually goes away). Every caller that
  // reaches this line does so from OUTSIDE an lws callback -- the auth
  // timeout (a plain timer/hook context) and shutdown; the in-callback
  // close paths (bad token / veto / disconnect) all queue a response first
  // and take the writable-drain-then-return-(-1) path above instead -- so
  // the "wsi is not the one currently being serviced" precondition for a
  // synchronous close holds.
  lws_set_timeout(s.client, pending_timeout::PENDING_TIMEOUT_KILLED_BY_PARENT, LWS_TO_KILL_SYNC);
}

}  // namespace dbg

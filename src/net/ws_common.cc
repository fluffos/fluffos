#include "base/std.h"

#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/util.h>
#include <event2/listener.h>

#include <libwebsockets.h>

#include "net/ws_common.h"
#include "backend.h"
#include "comm.h"
#include "net/transport_native.h"
#include "net/websocket.h"
#include "interactive.h"
#include "vm/internal/hooks.h"

#include <string>

namespace {

/* one of these is created for each vhost our protocol is used with */
struct per_vhost_data {
  struct lws_context* context;
  struct lws_vhost* vhost;
  const struct lws_protocols* protocol;
};

}  // namespace

void ws_handle_protocol_init(struct lws* wsi) {
  lwsl_info("LWS_CALLBACK_PROTOCOL_INIT\n");
  // freed automatically when context is destroyed.
  auto* vhd = reinterpret_cast<per_vhost_data*>(lws_protocol_vh_priv_zalloc(
      lws_get_vhost(wsi), lws_get_protocol(wsi), sizeof(struct per_vhost_data)));
  vhd->context = lws_get_context(wsi);
  vhd->protocol = lws_get_protocol(wsi);
  vhd->vhost = lws_get_vhost(wsi);
}

int ws_handle_established(struct lws* wsi, ws_session* pss,
                          void (*transport_setup)(struct interactive_t*)) {
  /* generate a block of output before travis times us out */
  lwsl_info("LWS_CALLBACK_ESTABLISHED\n");

  auto port = (port_def_t*)lws_context_user(lws_get_context(wsi));
  auto fd = lws_get_socket_fd(lws_get_network_wsi(wsi));
  if (fd == LWS_SOCK_INVALID) {
    lwsl_warn("LWS_CALLBACK_ESTABLISHED: connection has no socket\n");
    return -1;
  }

  sockaddr_storage addr = {0};
  socklen_t addrlen = sizeof(addr);
  auto result = getpeername(fd, reinterpret_cast<sockaddr*>(&addr), &addrlen);
  if (result) {
    lwsl_warn("LWS_CALLBACK_ESTABLISHED: getpeername error, %d\n", evutil_socket_geterror(fd));
    return -1;  // TODO: maybe do something else?
  }

  // Process X-REAL-IP
  {
    char buf[64];  // maximum characters of ip address is 45.
    auto buflen = lws_hdr_copy(wsi, buf, sizeof(buf), WSI_TOKEN_HTTP_X_REAL_IP);
    if (buflen > 0) {
      struct evutil_addrinfo hints = {0};
      hints.ai_family = AF_UNSPEC;
      hints.ai_socktype = SOCK_STREAM;
      hints.ai_flags = AI_NUMERICHOST;
      hints.ai_protocol = 0; /* Any protocol */

      struct evutil_addrinfo* res = nullptr;
      auto ret = evutil_getaddrinfo(buf, nullptr, &hints, &res);
      if (ret) {
        lwsl_warn("LWS_CALLBACK_ESTABLISHED: invalid X-REAL-IP : %s , error: %s.\n", buf,
                  evutil_gai_strerror(ret));
        // Refuse it like the getpeername() failure above. Returning 0 would
        // keep a connection with no user and no output buffer, and the
        // writeable callback lws issues after answering a client PING would
        // then dereference that missing buffer.
        return -1;
      }
      if (res && res->ai_addrlen > 0) {
        memcpy(&addr, res->ai_addr, res->ai_addrlen);
        addrlen = res->ai_addrlen;

        evutil_freeaddrinfo(res);
      }
    }
  }

  /* Copied out of sockaddr_to_string()'s shared static buffer: the
   * net:ws_upgrade handlers run LPC that can format another address. */
  std::string const peer_str = sockaddr_to_string(reinterpret_cast<sockaddr*>(&addr), addrlen);
  const char* peer = peer_str.c_str();
  if ((g_hook_mask & HOOK_MASK_NET_WS_UPGRADE) && !hook_dispatch_net_ws_upgrade(peer)) {
    lwsl_warn("LWS_CALLBACK_ESTABLISHED: refused by net:ws_upgrade hook: %s\n", peer);
    return -1;
  }

  auto* ip = new_user(port, fd, reinterpret_cast<sockaddr*>(&addr), addrlen);
  if (!ip) {
    return -1;
  }

  pss->user = ip;
  pss->buffer = evbuffer_new();
  pss->prelogon_rx = nullptr;
  pss->state = WsSessionState::Open;

  ip->lws = wsi;
  ws_register_vhost_wsi(wsi);

  // handshake complete
  if (transport_setup) {
    transport_setup(ip);
  }

  auto* base = port->ev_conn ? evconnlistener_get_base(port->ev_conn) : g_event_base;
  schedule_user_logon(base, ip);
  return 0;
}

void ws_handle_closed(ws_session* pss) {
  if (!pss) {
    return;
  }
  pss->state = WsSessionState::Closed;
  auto* ip = pss->user;
  if (ip) {
    // lws is already tearing this wsi down; for ws-over-h2 the stream's h2
    // parent is unlinked before this callback fires, so nothing may call back
    // into lws on it. Drop the handle first: remove_interactive flushes output
    // and runs the net_dead apply before transport close, and
    // close_user_websocket() would request a writeable callback that derefs the
    // missing h2 parent (SIGSEGV on release builds).
    ip->lws = nullptr;
    conn_close(ip);
    pss->user = nullptr;
  }
  // Always free the session resources: on driver-initiated closes
  // close_user_websocket() has already nulled pss->user, and an early return
  // here used to leak the evbuffer on that path.
  if (pss->buffer) {
    evbuffer_free(pss->buffer);
    pss->buffer = nullptr;
  }
  if (ws_has_prelogon_rx(*pss)) {
    evbuffer_free(pss->prelogon_rx);
    pss->prelogon_rx = nullptr;
  }
}

int ws_handle_writeable(struct lws* wsi, ws_session* pss, ws_truncate_fn truncate) {
  lwsl_info("LWS_CALLBACK_SERVER_WRITEABLE\n");
  if (!pss || !pss->buffer || pss->state == WsSessionState::Establishing ||
      pss->state == WsSessionState::CloseSent || pss->state == WsSessionState::Closed) {
    return 0;
  }

  // All sending happens here (lws rule: only write from the WRITEABLE
  // callback); a callback with nothing to do is a harmless no-op. Drain as many
  // windows as the socket accepts, gated on lws_send_pipe_choked(). Choked can
  // simply mean the socket is full right now (zero-timeout poll) with nothing
  // pending inside lws -- lws will NOT re-arm the callback on its own in that
  // case, so the exit below must re-request it whenever data remains, or output
  // wedges for good on any burst that fills the kernel send buffer while the
  // peer reads slowly.
  static unsigned char buf[LWS_PRE + 2048];
  bool held_back_partial = false;
  while (evbuffer_get_length(pss->buffer) > 0 && !lws_send_pipe_choked(wsi)) {
    auto numbytes = evbuffer_copyout(pss->buffer, &buf[LWS_PRE], sizeof(buf) - LWS_PRE);
    if (numbytes <= 0) {
      break;
    }
    // Hold back a trailing partial protocol unit so it is never split across ws
    // messages. evbuffer_copyout() does not drain, so the held-back bytes stay
    // at the front of pss->buffer and go out with the next write. Skip the
    // hold-back once draining for close: the rest of the unit can never
    // arrive, and holding it back would spin the writeable callback until the
    // drain deadline instead of flushing what we have.
    if (truncate && pss->state == WsSessionState::Open && pss->user) {
      auto new_numbytes = static_cast<ev_ssize_t>(
          truncate(pss, &buf[LWS_PRE], numbytes,
                   numbytes == static_cast<ev_ssize_t>(sizeof(buf) - LWS_PRE)));
      if (new_numbytes == 0) {
        // Only an incomplete unit is buffered; ws_queue_send() / close_user_websocket()
        // will request another writeable callback when more bytes or close arrives.
        // Re-arming immediately when !lws_send_pipe_choked() would spin at 100% CPU.
        held_back_partial = true;
        break;
      }
      numbytes = new_numbytes;
    }
    // TODO: we could use LWS_WRITE_TEXT, however it is much safer to use binary
    // mode, its better to let the client deal with incorrect encoding.
    auto m = lws_write(wsi, buf + LWS_PRE, numbytes, LWS_WRITE_BINARY);
    // A short return means the connection failed. On success lws consumed the
    // whole payload (partials are buffered and flushed internally -- for
    // ws-over-h2 that includes whole frames parked inside lws while the peer's
    // flow-control window is exhausted), and the return can EXCEED numbytes on
    // TLS -- never use it as a drain count.
    if (m < static_cast<int>(numbytes)) {
      lwsl_warn("ERROR %d writing to ws socket.\n", m);
      pss->state = WsSessionState::CloseSent;
      return -1;
    }
    if (evbuffer_drain(pss->buffer, numbytes) != 0) {
      lwsl_warn("ws: evbuffer_drain failed.\n");
      pss->state = WsSessionState::CloseSent;
      return -1;
    }
  }
  // Data still queued because the socket choked (not because we intentionally
  // held back a partial unit waiting for future ws_queue_send()): request the
  // next writeable callback so output cannot wedge.
  if (evbuffer_get_length(pss->buffer) > 0 && !held_back_partial) {
    lws_callback_on_writable(wsi);
  }
  if (pss->state == WsSessionState::Draining && evbuffer_get_length(pss->buffer) == 0) {
    // Choked with an empty application buffer is not the whole story: it can
    // mean permessage-deflate still holds the compressed tail of the last
    // message (tx_draining_ext) -- entering the close states makes lws drop
    // that drain on the floor, truncating the final message. Only close once
    // lws has nothing left in flight; re-arm otherwise (lws services the
    // extension drain itself and calls back when done).
    if (!lws_send_pipe_choked(wsi)) {
      // One-shot: an already-queued second WRITEABLE callback can land before
      // lws processes this close. Returning -1 again re-enters the close path
      // in LRS_RETURNED_CLOSE and short-circuits the close handshake into an
      // immediate close(fd); with kernel-buffered output still undelivered,
      // any late client byte hitting the closed fd triggers an RST that
      // purges it all.
      pss->state = WsSessionState::CloseSent;
      lws_close_reason(wsi, LWS_CLOSE_STATUS_NORMAL, nullptr, 0);
      return -1;
    }
    lws_callback_on_writable(wsi);
  }
  return 0;
}

void ws_queue_send(struct lws* wsi, int expected_protocol, const char* data, size_t len) {
  DEBUG_CHECK(lws_get_protocol(wsi)->id != expected_protocol, "wrong protocol!");
  auto* pss = reinterpret_cast<ws_session*>(lws_wsi_user(wsi));
  DEBUG_CHECK(pss == nullptr, "no session data!");
  if (!pss || !pss->buffer || pss->state != WsSessionState::Open) {
    return;
  }

  evbuffer_add(pss->buffer, data, len);
  lws_callback_on_writable(wsi);
}

void ws_flush_prelogon_rx(struct lws* wsi) {
  if (!wsi) {
    return;
  }
  auto* pss = reinterpret_cast<ws_session*>(lws_wsi_user(wsi));
  if (!pss || !ws_has_prelogon_rx(*pss) || pss->state != WsSessionState::Open || !pss->user ||
      pss->user->phase != ConnPhase::Attached) {
    return;
  }
  size_t const len = evbuffer_get_length(pss->prelogon_rx);
  std::string pending;
  if (len > 0) {
    pending.resize(len);
    ev_ssize_t const got = evbuffer_remove(pss->prelogon_rx, pending.data(), len);
    if (got <= 0) {
      pending.clear();
    } else if (static_cast<size_t>(got) < len) {
      pending.resize(static_cast<size_t>(got));
    }
  }
  evbuffer_free(pss->prelogon_rx);
  pss->prelogon_rx = nullptr;
  if (pending.empty()) {
    return;
  }
  int const proto = lws_get_protocol(wsi)->id;
  interactive_t* ip = pss->user;
  if (proto == PROTOCOL_WS_TELNET) {
    comm_telnet_received(ip, pending.data(), pending.size());
  } else if (proto == PROTOCOL_WS_ASCII) {
    comm_text_received(ip, pending.data(), pending.size());
  }
}

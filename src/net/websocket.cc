#include "base/std.h"

#include <event2/buffer.h>
#include <event2/event.h>
#include <event2/util.h>
#include <event2/listener.h>
#include <libwebsockets.h>

#include "net/websocket.h"
#include "net/ws_ascii.h"
#include "net/ws_common.h"
#include "net/ws_telnet.h"
#include "net/tls.h"

#include <openssl/ssl.h>

#include <cstdio>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

struct WsContextLifecycle {
  event_base* base = nullptr;
  port_def_t* port = nullptr;
  struct event* reap_ev = nullptr;
};

struct WsVhostLifecycle {
  struct lws_context* context = nullptr;
  bool retired = false;
  std::unordered_set<struct lws*> live_wsis;
};

std::unordered_map<struct lws_context*, WsContextLifecycle> g_ws_contexts;
std::unordered_map<struct lws_vhost*, WsVhostLifecycle> g_ws_vhosts;

void reap_retired_vhosts(evutil_socket_t /*fd*/, short /*what*/, void* arg) {
  auto* ctx = reinterpret_cast<struct lws_context*>(arg);
  std::vector<struct lws_vhost*> ready;
  for (const auto& [vh, info] : g_ws_vhosts) {
    if (info.context == ctx && info.retired && info.live_wsis.empty()) {
      ready.push_back(vh);
    }
  }
  for (struct lws_vhost* vh : ready) {
    g_ws_vhosts.erase(vh);
    lws_vhost_destroy(vh);
  }
}

void schedule_vhost_reap(struct lws_context* ctx) {
  auto ctx_it = g_ws_contexts.find(ctx);
  if (ctx_it == g_ws_contexts.end() || !ctx_it->second.base) {
    return;
  }
  if (!ctx_it->second.reap_ev) {
    ctx_it->second.reap_ev = evtimer_new(ctx_it->second.base, reap_retired_vhosts, ctx);
    if (ctx_it->second.port) {
      ctx_it->second.port->ev_lws_reap = ctx_it->second.reap_ev;
    }
  }
  if (ctx_it->second.reap_ev) {
    struct timeval zero_sec = {0, 0};
    evtimer_del(ctx_it->second.reap_ev);
    evtimer_add(ctx_it->second.reap_ev, &zero_sec);
  }
}

void track_vhost_wsi(struct lws* wsi) {
  if (!wsi) {
    return;
  }
  struct lws_context* ctx = lws_get_context(wsi);
  if (!ctx || g_ws_contexts.find(ctx) == g_ws_contexts.end()) {
    return;
  }
  struct lws_vhost* vh = lws_get_vhost(wsi);
  if (!vh) {
    return;
  }
  auto& entry = g_ws_vhosts[vh];
  entry.context = ctx;
  entry.live_wsis.insert(wsi);
}

void untrack_vhost_wsi(struct lws* wsi) {
  if (!wsi) {
    return;
  }
  struct lws_context* ctx = lws_get_context(wsi);
  if (!ctx || g_ws_contexts.find(ctx) == g_ws_contexts.end()) {
    return;
  }
  auto check_retired = [ctx](std::unordered_map<struct lws_vhost*, WsVhostLifecycle>::iterator it) {
    if (it->second.retired && it->second.live_wsis.empty()) {
      schedule_vhost_reap(ctx);
    }
  };
  if (struct lws_vhost* vh = lws_get_vhost(wsi)) {
    auto it = g_ws_vhosts.find(vh);
    if (it != g_ws_vhosts.end() && it->second.live_wsis.erase(wsi) > 0) {
      check_retired(it);
      return;
    }
  }
  for (auto it = g_ws_vhosts.begin(); it != g_ws_vhosts.end(); ++it) {
    if (it->second.context == ctx && it->second.live_wsis.erase(wsi) > 0) {
      check_retired(it);
      return;
    }
  }
}

int ws_http_callback(struct lws* wsi, enum lws_callback_reasons reason, void* user, void* in,
                     size_t len) {
  switch (reason) {
    case LWS_CALLBACK_WSI_CREATE:
      if (wsi) {
        track_vhost_wsi(wsi);
      }
      break;
    case LWS_CALLBACK_WSI_DESTROY:
      if (wsi) {
        untrack_vhost_wsi(wsi);
      }
      break;
    case LWS_CALLBACK_PROTOCOL_DESTROY:
      if (wsi) {
        if (struct lws_vhost* vh = lws_get_vhost(wsi)) {
          g_ws_vhosts.erase(vh);
        }
      }
      break;
    default:
      break;
  }
  return lws_callback_http_dummy(wsi, reason, user, in, len);
}

}  // namespace

enum PROTOCOL_ID {
  WS_HTTP = 0,
  WS_ASCII = PROTOCOL_WS_ASCII,
  WS_TELNET = PROTOCOL_WS_TELNET,
};

static struct lws_protocols protocols[] = {
    {"http", ws_http_callback, 0, 0, WS_HTTP},
    {"ascii", ws_ascii_callback, sizeof(struct ws_session), 4096, WS_ASCII},
    {"telnet", ws_telnet_callback, sizeof(struct ws_session), 4096, WS_TELNET},
    // for backward compatiblity with fluffos 2.x
    {"binary", ws_telnet_callback, sizeof(struct ws_session), 4096, WS_TELNET},
    {NULL, NULL, 0, 0} /* terminator */
};

static const struct lws_extension extensions[] = {
    {"permessage-deflate", lws_extension_callback_pm_deflate,
     "permessage-deflate"
     "; client_no_context_takeover"
     "; client_max_window_bits"},
    {NULL, NULL, NULL /* terminator */}};

// Field-by-field init (not positional aggregate init): lws has inserted new
// members mid-struct across releases, which silently shifts positional
// initializers. Remaining fields are zero/nullptr; origin is set on create.
static struct lws_http_mount init_mount() {
  struct lws_http_mount m = {};
  m.mountpoint = "/";               /* mountpoint URL */
  m.def = "index.html";             /* default filename */
  m.origin_protocol = LWSMPRO_FILE; /* files in a dir */
  m.mountpoint_len = 1;             /* char count */
  return m;
}
static struct lws_http_mount mount = init_mount();

static const char* k_ws_ciphers =
    "ECDHE-ECDSA-AES128-GCM-SHA256:ECDHE-RSA-AES128-GCM-SHA256:ECDHE-ECDSA-AES256-GCM-SHA384:"
    "ECDHE-RSA-AES256-GCM-SHA384:ECDHE-ECDSA-CHACHA20-POLY1305:ECDHE-RSA-CHACHA20-POLY1305:DHE-"
    "RSA-AES128-GCM-SHA256:DHE-RSA-AES256-GCM-SHA384";

// lws_tls_cert_updated() and SSL_CTX_use_certificate_chain_file() on the
// live vhost CTX both report success while new wss clients still see the
// boot leaf (OpenSSL 3 + CONTEXT_PORT_NO_LISTEN_SERVER). A new vhost
// loads the on-disk chain the same way boot does; new adoptions go there
// and existing sessions stay on the vhost they already handshook.
static void fill_ws_tls_info(struct lws_context_creation_info* info, port_def_t* port) {
  info->options |= LWS_SERVER_OPTION_DO_SSL_GLOBAL_INIT;
  info->options |= LWS_SERVER_OPTION_ALLOW_NON_SSL_ON_SSL_PORT;
  info->options |= LWS_SERVER_OPTION_REDIRECT_HTTP_TO_HTTPS;
  info->ssl_cipher_list = k_ws_ciphers;
  info->ssl_cert_filepath = port->tls_cert.c_str();
  info->ssl_private_key_filepath = port->tls_key.c_str();
  info->ssl_options_clear = SSL_OP_CIPHER_SERVER_PREFERENCE;
  info->ssl_options_set = SSL_OP_NO_SSLv2 | SSL_OP_NO_SSLv3;
}

static const char* current_ws_vhost_name(port_def_t* port) {
  if (port && !port->lws_vhost_name.empty()) {
    return port->lws_vhost_name.c_str();
  }
  return "default";
}

void lws_log(int severity, const char* msg) {
  if (severity == LLL_ERR) {
    debug(all, "lws ERROR: %s", msg);
  } else {
    debug(websocket, "lws %d: %s", severity, msg);
  }
}

struct lws_context* init_websocket_context(event_base* base, port_def_t* port) {
  int logs = LLL_USER | LLL_WARN | LLL_ERR;

#ifdef DEBUG
  logs |= LLL_WARN | LLL_NOTICE | LLL_INFO | LLL_DEBUG;
  // More debug levels
  /* | LLL_INFO */ /* | LLL_PARSER */ /* | LLL_HEADER */
  /* | LLL_EXT */ /* | LLL_CLIENT */  /* | LLL_LATENCY */
  /* | LLL_DEBUG */;
#endif
  lws_set_log_level(logs, lws_log);

  struct lws_context_creation_info info = {0};
  void* foreign_loops[1] = {base};

  info.foreign_loops = foreign_loops;

  DEBUG_CHECK(CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__) == nullptr, "Bug, no websocket http lib dir!");
  mount.origin = CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__);

  info.mounts = &mount;
  info.port = CONTEXT_PORT_NO_LISTEN_SERVER;
  info.protocols = protocols;
  info.extensions = extensions;
  info.pt_serv_buf_size = 128 * 1024;
  info.options = LWS_SERVER_OPTION_LIBEVENT | LWS_SERVER_OPTION_VALIDATE_UTF8;

  if (!port->tls_cert.empty() && !port->tls_key.empty()) {
    fill_ws_tls_info(&info, port);
  }
  // info.options |= LWS_SERVER_OPTION_HTTP_HEADERS_SECURITY_BEST_PRACTICES_ENFORCE;
  info.user = (void*)port;

  auto context = lws_create_context(&info);

  if (!context) {
    lwsl_err("lws init failed\n");
    return nullptr;
  }

  port->lws_vhost_name = "default";
  port->lws_tls_generation = 0;
  port->ev_lws_reap = nullptr;
  g_ws_contexts[context] = WsContextLifecycle{base, port, nullptr};
  if (struct lws_vhost* def_vh = lws_get_vhost_by_name(context, "default")) {
    g_ws_vhosts[def_vh].context = context;
  }

  std::string res;
  for (auto& p : protocols) {
    if (p.name) {
      res += p.name;
      res += " ";
    }
  }
  lwsl_user("WS protocols supported: %s\n", res.c_str());

  return context;
}

struct lws* init_user_websocket(struct lws_context* context, evutil_socket_t fd) {
  // Since lws v4.3 the context's vhost list is headed by an internal "system"
  // vhost, which carries none of our ws protocols; lws_adopt_socket() adopts
  // onto the list head, so adopt explicitly onto our own vhost instead.
  // Ownership of `fd` always transfers here: lws_adopt_socket_vhost() closes
  // `fd` on every failure path, so we also close it when `!vhost`.
  if (!context) {
    evutil_closesocket(fd);
    return nullptr;
  }
  auto* port = static_cast<port_def_t*>(lws_context_user(context));
  auto* vhost = lws_get_vhost_by_name(context, current_ws_vhost_name(port));
  if (!vhost) {
    evutil_closesocket(fd);
    return nullptr;
  }
  return lws_adopt_socket_vhost(vhost, fd);
}

void ws_register_vhost_wsi(struct lws* wsi) {
  track_vhost_wsi(wsi);
  if (struct lws* nwsi = lws_get_network_wsi(wsi); nwsi && nwsi != wsi) {
    track_vhost_wsi(nwsi);
  }
}

void websocket_send_text(struct lws* wsi, const char* data, size_t len) {
  inet_volume += len;
  switch (lws_get_protocol(wsi)->id) {
    case WS_TELNET:
      ws_telnet_send(wsi, data, len);
      break;
    case WS_ASCII:
      ws_ascii_send(wsi, data, len);
      break;
    default:
      // No way to send message
      return;
  }
}

void close_websocket_context(struct lws_context* context) {
  if (!context) {
    return;
  }
  for (auto it = g_ws_vhosts.begin(); it != g_ws_vhosts.end();) {
    if (it->second.context == context) {
      it = g_ws_vhosts.erase(it);
    } else {
      ++it;
    }
  }
  if (auto ctx_it = g_ws_contexts.find(context); ctx_it != g_ws_contexts.end()) {
    if (ctx_it->second.reap_ev) {
      evtimer_del(ctx_it->second.reap_ev);
      event_free(ctx_it->second.reap_ev);
      ctx_it->second.reap_ev = nullptr;
    }
    if (ctx_it->second.port) {
      ctx_it->second.port->ev_lws_reap = nullptr;
    }
    g_ws_contexts.erase(ctx_it);
  }
  if (auto* port = static_cast<port_def_t*>(lws_context_user(context))) {
    port->lws_vhost_name.clear();
    port->lws_tls_generation = 0;
    port->ev_lws_reap = nullptr;
  }
  lws_context_destroy(context);
}

int reload_websocket_tls(port_def_t* port) {
  if (!port || !port->lws_context || port->tls_cert.empty() || port->tls_key.empty()) {
    return 1;
  }

  // Same loader as the telnet path so a missing/corrupt PEM errors to LPC
  // before we create a live vhost.
  SSL_CTX* probe = tls_server_init(port->tls_cert, port->tls_key);
  if (!probe) {
    return 2;
  }
  tls_server_close(probe);

  struct lws_vhost* old_vh =
      lws_get_vhost_by_name(port->lws_context, current_ws_vhost_name(port));

  char name[32];
  snprintf(name, sizeof(name), "tls-%d", port->lws_tls_generation + 1);

  struct lws_context_creation_info info = {0};
  info.vhost_name = name;
  info.port = CONTEXT_PORT_NO_LISTEN_SERVER;
  info.protocols = protocols;
  info.extensions = extensions;
  info.mounts = &mount;
  info.options = LWS_SERVER_OPTION_VALIDATE_UTF8;
  fill_ws_tls_info(&info, port);

  struct lws_vhost* vh = lws_create_vhost(port->lws_context, &info);
  if (!vh) {
    return 2;
  }

  g_ws_vhosts[vh].context = port->lws_context;
  port->lws_tls_generation++;
  port->lws_vhost_name = name;

  // Retire the replaced vhost so its SSL_CTX is reclaimed as soon as its last
  // bound wsi closes (or immediately when none remain).
  if (old_vh && old_vh != vh) {
    auto it = g_ws_vhosts.find(old_vh);
    if (it == g_ws_vhosts.end() || it->second.live_wsis.empty()) {
      g_ws_vhosts.erase(old_vh);
      lws_vhost_destroy(old_vh);
    } else {
      it->second.retired = true;
    }
  }
  return 0;
}

void close_user_websocket(struct lws* wsi) {
  // NOTE: LWS_TO_KILL_ASYNC does not mean "give the peer a grace period to
  // drain" -- per lws-timeout-timer.h it marks the wsi to be killed "at the
  // next timeout check", i.e. essentially immediately. Using it here for the
  // matched-protocol case raced the requested writable callback below and
  // regularly won, silently dropping whatever was still queued in
  // pss->buffer (that evbuffer lives outside lws, so an async kill doesn't
  // wait for it). The real bounded drain window is the explicit `5` (seconds)
  // in the close_from_writable branch below; LWS_TO_KILL_ASYNC is only
  // correct for the fallback case, where there is no application buffer to
  // protect. See src/www/AGENTS.md's "Driver-initiated close is
  // close-AFTER-FLUSH" note for the four invariants this depends on.
  bool close_from_writable = false;
  switch (lws_get_protocol(wsi)->id) {
    case WS_TELNET:
    case WS_ASCII: {
      auto* pss = reinterpret_cast<ws_session*>(lws_wsi_user(wsi));
      if (pss) {
        if (pss->state != WsSessionState::Open) {
          return;
        }
        pss->state = WsSessionState::Draining;
        pss->user = nullptr;
        if (ws_has_prelogon_rx(*pss)) {
          evbuffer_free(pss->prelogon_rx);
          pss->prelogon_rx = nullptr;
        }
        close_from_writable = true;
      }
      break;
    }
    default:
      break;
  }

  if (close_from_writable) {
    // The application-side evbuffer is outside lws, so an async kill can win
    // before the requested writable callback moves these final bytes into lws.
    // Give the application buffer a bounded drain; the protocol callback closes
    // as soon as it is empty, while this timeout covers a permanently choked peer.
    //
    // The session is also done READING: input that arrives during the drain
    // window is discarded by the protocol callbacks' nulled-pss->user guards
    // (LWS_CALLBACK_RECEIVE breaks instead of hard-closing, which would
    // truncate the very output this drain exists to flush). Note that
    // lws_rx_flow_control() is NOT the way to express that here: with the
    // libevent event lib, flipping POLLIN on a live wsi desyncs the fd
    // watcher and starves POLLOUT, stalling the drain until the deadline
    // kills it.
    lws_set_timeout(wsi, pending_timeout::PENDING_FLUSH_STORED_SEND_BEFORE_CLOSE, 5);
    lws_callback_on_writable(wsi);
    return;
  }

  lws_set_timeout(wsi, pending_timeout::PENDING_FLUSH_STORED_SEND_BEFORE_CLOSE, LWS_TO_KILL_ASYNC);
}

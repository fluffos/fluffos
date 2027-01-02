#include "base/std.h"

#include <algorithm>
#include <event2/buffer.h>

#include <libwebsockets.h>

#include "net/ws_ascii.h"
#include "comm.h"
#include "interactive.h"

namespace {

// Hold back a trailing incomplete UTF-8 sequence so a codepoint is never split
// across ws messages.
size_t ascii_truncate(ws_session* /*pss*/, unsigned char* data, size_t len, bool /*window_full*/) {
  auto numbytes = u8_truncate(data, len);
#ifdef DEBUG
  if (numbytes > 0 && !u8_validate(data, numbytes)) {
    debug_message("Illegal UTF8 Websocket output string: %.*s.",
                  static_cast<int>(std::min<size_t>(numbytes, 2048)),
                  reinterpret_cast<const char*>(data));
  }
#endif
  return numbytes;
}

}  // namespace

int ws_ascii_callback(struct lws* wsi, enum lws_callback_reasons reason, void* user, void* in,
                      size_t len) {
  auto* pss = (ws_session*)user;

  switch (reason) {
    case LWS_CALLBACK_PROTOCOL_INIT:
      ws_handle_protocol_init(wsi);
      break;
    case LWS_CALLBACK_PROTOCOL_DESTROY:
      lwsl_info("LWS_CALLBACK_PROTOCOL_DESTROY\n");
      break;
    case LWS_CALLBACK_ESTABLISHED:
      return ws_handle_established(wsi, pss, nullptr);
    case LWS_CALLBACK_CLOSED:
      lwsl_info("LWS_CALLBACK_CLOSED: wsi %p\n", wsi);
      ws_handle_closed(pss);
      break;
    case LWS_CALLBACK_SERVER_WRITEABLE:
      return ws_handle_writeable(wsi, pss, ascii_truncate);
    case LWS_CALLBACK_RECEIVE: {
      lwsl_info(
          "LWS_CALLBACK_RECEIVE: %4d (rpp %5d, first %d, "
          "last %d, bin %d, len %zd)\n",
          (int)len, (int)lws_remaining_packet_payload(wsi), lws_is_first_fragment(wsi),
          lws_is_final_fragment(wsi), lws_frame_is_binary(wsi), len);

      if (len <= 0) {
        break;
      }
      // Driver-initiated close pending or already closing: discard input
      // (including binary frames!) instead of hard-closing, or one frame from
      // the peer during Draining/CloseSent would return -1 and truncate the
      // close-after-flush drain -- see ws_telnet.cc and src/www/AGENTS.md.
      if (!pss || pss->state != WsSessionState::Open || !pss->user) {
        break;
      }
      // don't accept binary frame, we want client to always send valid utf8.
      // lws handles the utf8 check for us.
      if (lws_frame_is_binary(wsi)) {
        return -1;
      }
      auto* ip = pss->user;
      if (ip->phase == ConnPhase::PreLogon) {
        if (!pss->prelogon_rx) {
          pss->prelogon_rx = evbuffer_new();
        }
        if (pss->prelogon_rx) {
          size_t const cur = evbuffer_get_length(pss->prelogon_rx);
          if (cur < MAX_TEXT) {
            if (evbuffer_add(pss->prelogon_rx, in,
                             std::min(len, static_cast<size_t>(MAX_TEXT) - cur)) != 0) {
              lwsl_warn("ws: prelogon_rx evbuffer_add failed.\n");
            }
          }
        }
        break;
      }
      comm_text_received(ip, static_cast<const char*>(in), len);
      break;
    }
    default:
      lwsl_info("Unknown callback: %d, \n", reason);
      break;
  }

  return 0;
}

// Queue the bytes and request a writeable callback; actual sending only
// happens in LWS_CALLBACK_SERVER_WRITEABLE.
void ws_ascii_send(struct lws* wsi, const char* data, size_t len) {
  ws_queue_send(wsi, PROTOCOL_WS_ASCII, data, len);
}

size_t ws_ascii_truncate_bytes(const unsigned char* data, size_t len) {
  return ascii_truncate(nullptr, const_cast<unsigned char*>(data), len, false);
}

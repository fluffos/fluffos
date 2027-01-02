#ifndef NET_WS_ASCII_H
#define NET_WS_ASCII_H

#include <libwebsockets.h>

#include "net/ws_common.h"

int ws_ascii_callback(struct lws* wsi, enum lws_callback_reasons reason, void* user, void* in,
                      size_t len);

void ws_ascii_send(struct lws* wsi, const char* data, size_t len);

size_t ws_ascii_truncate_bytes(const unsigned char* data, size_t len);

#endif /* NET_WS_ASCII_H */

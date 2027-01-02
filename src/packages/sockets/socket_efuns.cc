
/*
 * socket_efun.c -- socket efuns for MudOS.
 *    5-92 : Dwayne Fontenot (Jacques@TMI) : original coding.
 *   10-92 : Dave Richards (Cynosure) : less original coding.
 */

#include "base/package_api.h"

#include "packages/sockets/socket_efuns.h"
#include "net/tls.h"
#include "thirdparty/scope_guard/scope_guard.hpp"

#include <cinttypes>
#include <event2/event.h>
#include <event2/util.h>
#include <openssl/err.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>
#include <deque>
#include <string>
#include <unistd.h>  // for close

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#define ERR(e) WSA##e
#else
#include <cerrno>
#define ERR(e) e
#endif

#if defined(PACKAGE_SOCKETS) || defined(PACKAGE_EXTERNAL)

const char* socket_modes[] = {
    "MUD",        "STREAM",           "DATAGRAM", "STREAM_BINARY", "DATAGRAM_BINARY",
    "STREAM_TLS", "STREAM_TLS_BINARY"};

const char* socket_states[] = {"CLOSED", "CLOSING",   "UNBOUND",  "BOUND",
                               "LISTEN", "HANDSHAKE", "DATA_XFER"};
const char* socket_options[] = {"SO_INVALID", "SO_TLS_VERIFY_PEER", "SO_TLS_SNI_HOSTNAME",
                                "SO_TLS_CERT", "SO_TLS_KEY"};
static char* sockaddr_to_lpcaddr(struct sockaddr* addr /*addr*/, ev_socklen_t /*len*/ len);

struct lpc_socket_event_data {
  int idx;
};

// forward declaration for callback helper used later
static void call_callback(int fd, int what, vm::Call& call);

namespace {

/* SC_FORCE / SC_DO_CALLBACK / SC_FINAL_CLOSE flags for socket_close() live in
 * socket_efuns.h so other packages (e.g. external) can tear down sockets. */

const char* error_strings[ERROR_STRINGS] = {"Problem creating socket",
                                            "Problem with setsockopt",
                                            "Problem setting non-blocking mode",
                                            "No more available efun sockets",
                                            "Descriptor out of range",
                                            "Socket is closed",
                                            "Security violation attempted",
                                            "Socket is already bound",
                                            "Address already in use",
                                            "Problem with bind",
                                            "Problem with getsockname",
                                            "Socket mode not supported",
                                            "Socket not bound to an address",
                                            "Socket is already connected",
                                            "Problem with listen",
                                            "Socket not listening",
                                            "Operation would block",
                                            "Interrupted system call",
                                            "Problem with accept",
                                            "Socket is listening",
                                            "Problem with address format",
                                            "Operation already in progress",
                                            "Connection refused",
                                            "Problem with connect",
                                            "Socket not connected",
                                            "Object type not supported",
                                            "Problem with sendto",
                                            "Problem with send",
                                            "Wait for callback",
                                            "Socket already released",
                                            "Socket not released",
                                            "Data nested too deeply"};

// Hold all the LPC socks
std::deque<lpc_socket_t> lpc_socks;

/* See the state diagram in socket_efuns.h. */
static bool socket_is_open(int fd) {
  return lpc_socks[fd].state != STATE_CLOSED && lpc_socks[fd].state != STATE_FLUSHING;
}

static bool socket_state_edge_ok(socket_state from, socket_state to) {
  switch (to) {
    case STATE_CLOSED:
      return true;
    case STATE_UNBOUND:
      return from == STATE_CLOSED;
    case STATE_BOUND:
      return from == STATE_UNBOUND;
    case STATE_LISTEN:
      return from == STATE_BOUND;
    case STATE_HANDSHAKE:
      return from == STATE_CLOSED || from == STATE_UNBOUND || from == STATE_BOUND;
    case STATE_DATA_XFER:
      return from == STATE_CLOSED || from == STATE_UNBOUND || from == STATE_BOUND ||
             from == STATE_HANDSHAKE;
    case STATE_FLUSHING:
      return from != STATE_CLOSED && from != STATE_FLUSHING;
  }
  return false;
}

}  // namespace

// Exported (socket_efuns.h): external.cc opens pipe sockets too.
void socket_set_state(int fd, socket_state to) {
#ifdef DEBUG
  if (!socket_state_edge_ok(lpc_socks[fd].state, to)) {
    fatal("socket %d: illegal state change %d -> %d\n", fd, lpc_socks[fd].state, to);
  }
#endif
  lpc_socks[fd].state = to;
}

namespace {


void on_lpc_sock_read(evutil_socket_t fd, short what, void* arg) {
  debug(event, "Got an event on socket %" FMT_SOCKET_FD ":%s%s%s%s \n", fd,
        (what & EV_TIMEOUT) ? " timeout" : "", (what & EV_READ) ? " read" : "",
        (what & EV_WRITE) ? " write" : "", (what & EV_SIGNAL) ? " signal" : "");

  auto* data = reinterpret_cast<lpc_socket_event_data*>(arg);
  socket_read_select_handler(data->idx);
}
void on_lpc_sock_write(evutil_socket_t fd, short what, void* arg) {
  debug(event, "Got an event on socket %" FMT_SOCKET_FD ":%s%s%s%s \n", fd,
        (what & EV_TIMEOUT) ? " timeout" : "", (what & EV_READ) ? " read" : "",
        (what & EV_WRITE) ? " write" : "", (what & EV_SIGNAL) ? " signal" : "");

  auto* data = reinterpret_cast<lpc_socket_event_data*>(arg);
  socket_write_select_handler(data->idx);
}

[[maybe_unused]] void socket_event_add(struct event* ev, int fd, const char* which) {
  if (ev && event_add(ev, nullptr) != 0) {
    debug(sockets, "socket %d: event_add(%s) failed.\n", fd, which);
  }
}

void handle_tls_handshake(int fd) {
  auto ret = SSL_connect(lpc_socks[fd].ssl);
  if (ret == 1) {
    socket_set_state(fd, STATE_DATA_XFER);
    lpc_socks[fd].flags |= S_BLOCKED;
    debug(sockets, ("handle_tls_handshake: TLS: handshake successful\n"));
    socket_event_add(lpc_socks[fd].ev_write, fd, "write");
    // Drive the write handler once to clear S_BLOCKED and fire the write callback.
    socket_write_select_handler(fd);
    return;
  }
  auto err = SSL_get_error(lpc_socks[fd].ssl, ret);
  switch (err) {
    case SSL_ERROR_WANT_READ:
      // read event is persistent
      return;
    case SSL_ERROR_WANT_WRITE:
      socket_event_add(lpc_socks[fd].ev_write, fd, "write");
      return;
    default:
      debug(sockets, "STATE_HANDSHAKE: SSL_connect error: %s.\n", ERR_error_string(err, nullptr));
      lpc_socks[fd].flags &= ~S_BLOCKED;
      socket_close(fd, SC_FORCE | SC_FINAL_CLOSE);
      return;
  }
}

void handle_tls_server_handshake(int fd) {
  auto ret = SSL_accept(lpc_socks[fd].ssl);
  if (ret == 1) {
    socket_set_state(fd, STATE_DATA_XFER);
    lpc_socks[fd].flags |= S_BLOCKED;
    debug(sockets, ("handle_tls_server_handshake: TLS: handshake successful\n"));
    socket_event_add(lpc_socks[fd].ev_write, fd, "write");
    // Drive the write handler once to clear S_BLOCKED and fire the write callback.
    socket_write_select_handler(fd);
    return;
  }
  auto err = SSL_get_error(lpc_socks[fd].ssl, ret);
  switch (err) {
    case SSL_ERROR_WANT_READ:
      // read event is persistent
      return;
    case SSL_ERROR_WANT_WRITE:
      socket_event_add(lpc_socks[fd].ev_write, fd, "write");
      return;
    default:
      debug(sockets, "STATE_HANDSHAKE: SSL_accept error: %s.\n", ERR_error_string(err, nullptr));
      lpc_socks[fd].flags &= ~S_BLOCKED;
      socket_close(fd, SC_FORCE | SC_FINAL_CLOSE);
      return;
  }
}

}  // namespace

// Initialize LPC socket data structure and register events
void new_lpc_socket_event_listener(int idx, lpc_socket_t* sock, evutil_socket_t real_fd) {
  auto* data = new lpc_socket_event_data;
  data->idx = idx;
  sock->ev_read = event_new(g_event_base, real_fd, EV_READ | EV_PERSIST, on_lpc_sock_read, data);
  sock->ev_write = event_new(g_event_base, real_fd, EV_WRITE, on_lpc_sock_write, data);
  sock->ev_data = data;
}

/*
 * Convert a string representation of an address to a sockaddr_in
 * The format of the string is "ip port", the delimiter is a whitespace.
 */
static bool lpcaddr_to_sockaddr(const char* name, struct sockaddr* addr, ev_socklen_t* len) {
  const char* cp = strchr(name, ' ');
  if (cp == nullptr) {
    debug(sockets, "lpcaddr_to_sockaddr: malformed address: %s", name);
    return false;
  }

  char host[NI_MAXHOST], service[NI_MAXSERV];

  memset(host, 0, sizeof(host));
  memset(service, 0, sizeof(service));

  size_t const hlen = cp - name;
  if (hlen >= sizeof(host)) {
    debug(sockets, "lpcaddr_to_sockaddr: host too long: %s", name);
    return false;
  }
  memcpy(host, name, hlen);  // host is zero-initialized above, so NUL-terminated
  strncpy(service, cp + 1, sizeof(service) - 1);

  struct addrinfo hints = {0}, *res;
#ifdef IPV6
  hints.ai_family = AF_UNSPEC;
#ifdef AI_V4MAPPED
  hints.ai_flags |= AI_V4MAPPED;
#endif
#else
  hints.ai_family = AF_INET;
#endif
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = 0;
  // LPC name resolution is done through other efun.
  // this efun only support numeric address and service
  hints.ai_flags |= EVUTIL_AI_NUMERICHOST | EVUTIL_AI_NUMERICSERV;
  // Make sure we only see address that the system supports.
  hints.ai_flags |= EVUTIL_AI_ADDRCONFIG;

  int ret;
  if ((ret = evutil_getaddrinfo(host, service, &hints, &res))) {
    debug(sockets, "lpcaddr_to_sockaddr: getaddrinfo error: %s.\n", evutil_gai_strerror(ret));
    return false;
  }

  // Just take first result, ignore rest.
  memcpy(addr, res->ai_addr, res->ai_addrlen);
  if (len != nullptr) *len = res->ai_addrlen;

  evutil_freeaddrinfo(res);

  return true;
}

/*
 * check permission
 */
int check_valid_socket(const char* const what, int fd, object_t* owner, const char* const addr,
                       int port) {
  array_t* info;

  info = allocate_empty_array(4);
  info->item[0].type = T_NUMBER;
  info->item[0].u.number = fd;
  assign_socket_owner(&info->item[1], owner);
  info->item[2].type = T_STRING;
  info->item[2].subtype = STRING_SHARED;
  info->item[2].u.string = make_shared_string(addr);
  info->item[3].type = T_NUMBER;
  info->item[3].u.number = port;

  vm::CallResult mret = vm::Call(vm::Value::object(current_object), vm::Value::str_constant(what),
                                 vm::Value::refed(info))
                            .apply_master(APPLY_VALID_SOCKET);
  return master_approved(mret, "valid_socket");
}

static void clear_socket(int which, int dofree) {
  if (dofree) {
    set_read_callback(which, nullptr);
    set_write_callback(which, nullptr);
    set_close_callback(which, nullptr);
  }

  lpc_socks[which].fd = -1;
  lpc_socks[which].flags = 0;
  lpc_socks[which].mode = MUD;
  socket_set_state(which, STATE_CLOSED);
  memset(reinterpret_cast<char*>(&lpc_socks[which].l_addr), 0, sizeof(lpc_socks[which].l_addr));
  memset(reinterpret_cast<char*>(&lpc_socks[which].r_addr), 0, sizeof(lpc_socks[which].r_addr));
  lpc_socks[which].l_addrlen = 0;
  lpc_socks[which].r_addrlen = 0;
  lpc_socks[which].owner_ob = nullptr;
  lpc_socks[which].release_ob = nullptr;
  lpc_socks[which].read_callback.s = nullptr;
  lpc_socks[which].write_callback.s = nullptr;
  lpc_socks[which].close_callback.s = nullptr;
  lpc_socks[which].r_buf = nullptr;
  lpc_socks[which].r_off = 0;
  lpc_socks[which].r_len = 0;
  lpc_socks[which].w_buf = nullptr;
  lpc_socks[which].w_off = 0;
  lpc_socks[which].w_len = 0;
  lpc_socks[which].u8_carry_len = 0;
  lpc_socks[which].ev_read = nullptr;
  lpc_socks[which].ev_write = nullptr;
  for (int i = 0; i < NUM_SOCKET_OPTIONS; i++) {
    if (lpc_socks[which].options[i].type != T_NUMBER || lpc_socks[which].options[i].u.number != 0) {
      free_svalue(&lpc_socks[which].options[i], "clear_socket/options");
      lpc_socks[which].options[i] = const0u;
    }
  }
}

/*
 * Set the callbacks for a socket
 */
void set_read_callback(int which, svalue_t* cb) {
  const char* s;

  if (lpc_socks[which].flags & S_READ_FP) {
    free_funp(lpc_socks[which].read_callback.f);
    lpc_socks[which].flags &= ~S_READ_FP;
  } else if ((s = lpc_socks[which].read_callback.s)) {
    free_string(s);
  }

  if (cb) {
    if (cb->type == T_FUNCTION) {
      lpc_socks[which].flags |= S_READ_FP;
      lpc_socks[which].read_callback.f = cb->u.fp;
      cb->u.fp->hdr.ref++;
    } else {
      lpc_socks[which].read_callback.s = make_shared_string(cb->u.string);
    }
  } else {
    lpc_socks[which].read_callback.s = nullptr;
  }
}

void set_write_callback(int which, svalue_t* cb) {
  const char* s;

  if (lpc_socks[which].flags & S_WRITE_FP) {
    free_funp(lpc_socks[which].write_callback.f);
    lpc_socks[which].flags &= ~S_WRITE_FP;
  } else if ((s = lpc_socks[which].write_callback.s)) {
    free_string(s);
  }

  if (cb) {
    if (cb->type == T_FUNCTION) {
      lpc_socks[which].flags |= S_WRITE_FP;
      lpc_socks[which].write_callback.f = cb->u.fp;
      cb->u.fp->hdr.ref++;
    } else {
      lpc_socks[which].write_callback.s = make_shared_string(cb->u.string);
    }
  } else {
    lpc_socks[which].write_callback.s = nullptr;
  }
}

void set_close_callback(int which, svalue_t* cb) {
  const char* s;

  if (lpc_socks[which].flags & S_CLOSE_FP) {
    free_funp(lpc_socks[which].close_callback.f);
    lpc_socks[which].flags &= ~S_CLOSE_FP;
  } else if ((s = lpc_socks[which].close_callback.s)) {
    free_string(s);
  }

  if (cb) {
    if (cb->type == T_FUNCTION) {
      lpc_socks[which].flags |= S_CLOSE_FP;
      lpc_socks[which].close_callback.f = cb->u.fp;
      cb->u.fp->hdr.ref++;
    } else {
      lpc_socks[which].close_callback.s = make_shared_string(cb->u.string);
    }
  } else {
    lpc_socks[which].close_callback.s = nullptr;
  }
}

#ifdef PACKAGE_SOCKETS

static void copy_close_callback(int to, int from) {
  const char* s;

  if (lpc_socks[to].flags & S_CLOSE_FP) {
    free_funp(lpc_socks[to].close_callback.f);
  } else if ((s = lpc_socks[to].close_callback.s)) {
    free_string(s);
  }

  if (lpc_socks[from].flags & S_CLOSE_FP) {
    lpc_socks[to].flags |= S_CLOSE_FP;
    lpc_socks[to].close_callback.f = lpc_socks[from].close_callback.f;
    lpc_socks[to].close_callback.f->hdr.ref++;
  } else {
    lpc_socks[to].flags &= ~S_CLOSE_FP;
    s = lpc_socks[to].close_callback.s = lpc_socks[from].close_callback.s;
    if (s) {
      ref_string(s);
    }
  }
}

#endif

int find_new_socket() {
  for (int i = 0; i < lpc_socks.size(); i++) {
    if (lpc_socks[i].state == STATE_CLOSED) {
      return i;
    }
  }
  lpc_socks.emplace_back(lpc_socket_t{0});
  return lpc_socks.size() - 1;
}

#ifdef PACKAGE_SOCKETS
/*
 * Create an LPC efun socket
 */
int socket_create(int mode_int, svalue_t* read_callback, svalue_t* close_callback) {
  int type, i, fd;
  int binary = 0;
  bool tls = false;

  /* Validate BEFORE converting: loading an out-of-range value into the
   * enum is undefined behavior (UBSan-caught by the socket_create test
   * passing -1 from LPC). */
  if (mode_int < MUD || mode_int > STREAM_TLS_BINARY) {
    return EEMODENOTSUPP;
  }
  auto mode = static_cast<enum socket_mode>(mode_int);

  if (mode == STREAM_BINARY) {
    binary = 1;
    mode = STREAM;
  } else if (mode == DATAGRAM_BINARY) {
    binary = 1;
    mode = DATAGRAM;
  }

  switch (mode) {
    case MUD:
    case STREAM:
      type = SOCK_STREAM;
      break;
    case DATAGRAM:
      type = SOCK_DGRAM;
      break;
    case STREAM_TLS_BINARY:
      binary = 1;
      // fall through
    case STREAM_TLS:
      tls = true;
      type = SOCK_STREAM;
      break;
    default:
      return EEMODENOTSUPP;
  }
  i = find_new_socket();
  if (i >= 0) {
#ifdef IPV6
    fd = socket(AF_INET6, type, 0);
#else
    fd = socket(AF_INET, type, 0);
#endif
    if (fd == -1) {
      debug(sockets, "socket_create: socket error: %s.\n",
            evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      return EESOCKET;
    }
    if (evutil_make_listen_socket_reuseable(fd) == -1) {
      debug(sockets, "socket_create: setsockopt error: %s.\n",
            evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      evutil_closesocket(fd);
      return EESETSOCKOPT;
    }
    if (evutil_make_socket_nonblocking(fd) == -1) {
      debug(sockets, "socket_create: set_socket_nonblocking error: %s.\n",
            evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      evutil_closesocket(fd);
      return EENONBLOCK;
    }
    if (evutil_make_socket_closeonexec(fd) == -1) {
      debug(sockets, "socket_create: make_socket_closeonexec error: %s.\n",
            evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      evutil_closesocket(fd);
      return EESETSOCKOPT;
    }

#ifndef _WIN32
    // Set send buffer to 256K
    {
      int size = 256 * 1024;
      if (setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &size, sizeof(size)) == -1) {
        debug(sockets, "socket_create: setsockopt so_sndbuf error: %s.\n",
              evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      }
      if (setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &size, sizeof(size)) == -1) {
        debug(sockets, "socket_create: setsockopt so_sndbuf error: %s.\n",
              evutil_socket_error_to_string(evutil_socket_geterror(fd)));
      }
    }
#endif

    new_lpc_socket_event_listener(i, &lpc_socks[i], fd);

    lpc_socks[i].fd = fd;
    lpc_socks[i].flags = S_HEADER;

    if (type == SOCK_DGRAM) {
      close_callback = nullptr;
    }
    set_read_callback(i, read_callback);
    set_write_callback(i, nullptr);
    set_close_callback(i, close_callback);

    // Initialize socket options
    for (int j = 0; j < NUM_SOCKET_OPTIONS; j++) {
      lpc_socks[i].options[j] = const0u;
    }

    if (binary) {
      lpc_socks[i].flags |= S_BINARY;
    }
    if (tls) {
      lpc_socks[i].flags |= S_TLS_SUPPORT;
    }

    lpc_socks[i].mode = mode;
    socket_set_state(i, STATE_UNBOUND);
    lpc_socks[i].owner_ob = current_object;
    current_object->flags |= O_EFUN_SOCKET;

    debug(sockets, "socket_create: created lpc socket %d (real fd %d) mode %s\n", i, fd,
          socket_modes[mode]);
  }

  return i;
}

/*
 * Bind an address to an LPC efun socket
 */
int socket_bind(int fd, int port, const char* addr) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].state != STATE_UNBOUND) {
    return EEISBOUND;
  }

  struct sockaddr_storage sockaddr = {0};
  socklen_t len = sizeof(sockaddr);

  if (addr != nullptr) {
    if (!lpcaddr_to_sockaddr(addr, reinterpret_cast<struct sockaddr*>(&sockaddr), &len)) {
      debug(sockets, "socket_bind: unable to parse: '%s'.\n", addr);
      return EEBADADDR;
    }
  } else {
    char service[NI_MAXSERV];
    snprintf(service, sizeof(service), "%u", port);

    // Must be initialized to all zero.
    struct addrinfo hints = {0};
#ifdef IPV6
    hints.ai_family = AF_INET6;
#else
    hints.ai_family = AF_INET;
#endif
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
#ifdef AI_V4MAPPED
    hints.ai_flags |= AI_V4MAPPED;
#endif
    hints.ai_protocol = 0; /* Any protocol */

    int ret;
    struct addrinfo* result = nullptr;

    auto* mudip = CONFIG_STR(__MUD_IP__);
    if (mudip != nullptr && strlen(mudip) > 0) {
      debug(sockets, "socket_bind: binding to mud ip: %s.\n", mudip);
      ret = evutil_getaddrinfo(mudip, service, &hints, &result);
    } else {
      debug(sockets, "socket_bind: binding to any address.\n");
      ret = evutil_getaddrinfo(nullptr, service, &hints, &result);
    }
    if (ret) {
      debug(sockets, "socket_bind: error %s \n", evutil_gai_strerror(ret));
      return EEBADADDR;
    }

    memcpy(&sockaddr, result->ai_addr, result->ai_addrlen);
    len = result->ai_addrlen;
    evutil_freeaddrinfo(result);
  }

  if (bind(lpc_socks[fd].fd, reinterpret_cast<struct sockaddr*>(&sockaddr), len) == -1) {
    auto e = evutil_socket_geterror(lpc_socks[fd].fd);
    switch (e) {
      case ERR(EADDRINUSE):
        debug(sockets, "socket_bind: address is in use.");
        return EEADDRINUSE;
      default:
        debug(sockets, "socket_bind: bind error: %d(%s).\n", e, evutil_socket_error_to_string(e));
        return EEBIND;
    }
  }

  // fill-in socket information.
  lpc_socks[fd].l_addrlen = sizeof(lpc_socks[fd].l_addr);
  if (getsockname(lpc_socks[fd].fd, reinterpret_cast<struct sockaddr*>(&lpc_socks[fd].l_addr),
                  &lpc_socks[fd].l_addrlen) == -1) {
    auto e = evutil_socket_geterror(lpc_socks[fd].fd);
    debug(sockets, "socket_bind: getsockname error: %s.\n", evutil_socket_error_to_string(e));
    return EEGETSOCKNAME;
  }

  socket_set_state(fd, STATE_BOUND);

  debug(sockets, "socket_bind: bound lpc socket %d (real fd %" FMT_SOCKET_FD ") to %s.\n", fd,
        lpc_socks[fd].fd,
        sockaddr_to_string((struct sockaddr*)&lpc_socks[fd].l_addr, lpc_socks[fd].l_addrlen));

  // register read event.
  if (lpc_socks[fd].mode == DATAGRAM || lpc_socks[fd].mode == DATAGRAM_BINARY) {
    socket_event_add(lpc_socks[fd].ev_read, fd, "read");
  }

  return EESUCCESS;
}

/*
 * Listen for connections on an LPC efun socket
 */
int socket_listen(int fd, svalue_t* callback) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].mode == DATAGRAM) {
    return EEMODENOTSUPP;
  }
  if (lpc_socks[fd].state == STATE_UNBOUND) {
    return EENOADDR;
  }
  if (lpc_socks[fd].state != STATE_BOUND) {
    return EEISCONN;
  }

  // If TLS socket, initialize server SSL context if cert/key are provided
  if (lpc_socks[fd].flags & S_TLS_SUPPORT) {
    if (lpc_socks[fd].options[SO_TLS_CERT].type == T_STRING &&
        lpc_socks[fd].options[SO_TLS_KEY].type == T_STRING) {
      std::string cert_path = lpc_socks[fd].options[SO_TLS_CERT].u.string;
      std::string key_path = lpc_socks[fd].options[SO_TLS_KEY].u.string;
      auto* ssl_ctx = tls_server_init(cert_path, key_path);
      if (ssl_ctx == nullptr) {
        debug(sockets, "socket_listen: tls_server_init error.\n");
        return EELISTEN;
      }
      lpc_socks[fd].ssl_ctx = ssl_ctx;
      // Free option strings after initializing ctx to drop references.
      free_svalue(&lpc_socks[fd].options[SO_TLS_CERT], "socket_listen");
      lpc_socks[fd].options[SO_TLS_CERT] = const0u;
      free_svalue(&lpc_socks[fd].options[SO_TLS_KEY], "socket_listen");
      lpc_socks[fd].options[SO_TLS_KEY] = const0u;
      debug(sockets, "socket_listen: TLS enabled with cert=%s key=%s\n", cert_path.c_str(),
            key_path.c_str());
    } else {
      // No cert/key provided - log warning but allow (for testing or client-cert mode)
      debug(sockets,
            "socket_listen: Warning - TLS socket created without cert/key. Server TLS will not "
            "work properly.\n");
    }
  }

  if (listen(lpc_socks[fd].fd, 5) == -1) {
    auto e = evutil_socket_geterror(lpc_socks[fd].fd);
    debug(sockets, "socket_listen: %d (real fd %" FMT_SOCKET_FD ") listen error: %d (%s).\n", fd,
          lpc_socks[fd].fd, e, evutil_socket_error_to_string(e));
    return EELISTEN;
  }
  socket_set_state(fd, STATE_LISTEN);
  set_read_callback(fd, callback);

  current_object->flags |= O_EFUN_SOCKET;

  socket_event_add(lpc_socks[fd].ev_read, fd, "read");

  debug(sockets, "socket_listen: listen on socket %d\n", fd);

  return EESUCCESS;
}

/*
 * Accept a connection on an LPC efun socket
 */
int socket_accept(int fd, svalue_t* read_callback, svalue_t* write_callback) {
  int accept_fd, i;
  struct sockaddr_storage addr;
  socklen_t addrlen;
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].mode == DATAGRAM) {
    return EEMODENOTSUPP;
  }
  if (lpc_socks[fd].state != STATE_LISTEN) {
    return EENOTLISTN;
  }

  addrlen = sizeof(addr);
  accept_fd = accept(lpc_socks[fd].fd, reinterpret_cast<struct sockaddr*>(&addr), &addrlen);
  if (accept_fd == -1) {
    auto e = evutil_socket_geterror(lpc_socks[fd].fd);
    switch (e) {
      case ERR(EWOULDBLOCK):
        return EEWOULDBLOCK;
      case ERR(EINTR):
        return EEINTR;
      default:
        debug(sockets, "socket_accept: accept error: %s.\n", evutil_socket_error_to_string(e));
        return EEACCEPT;
    }
  }

  if (evutil_make_socket_nonblocking(accept_fd) == -1) {
    debug(sockets, "socket_accept: set_socket_nonblocking 1 error: %s.\n",
          evutil_socket_error_to_string(evutil_socket_geterror(accept_fd)));
    evutil_closesocket(accept_fd);
    return EENONBLOCK;
  }

  // Set close-on-exec on the ACCEPTED socket, not the listener's LPC index.
  // Passing `fd` (the lpc_socks[] index) misses accept_fd -- so the accepted
  // connection would leak into exec'd children -- and the error path closed
  // an unrelated low OS descriptor equal to that index.
  if (evutil_make_socket_closeonexec(accept_fd) == -1) {
    debug(sockets, "socket_accept: make_socket_closeonexec error: %s.\n",
          evutil_socket_error_to_string(evutil_socket_geterror(accept_fd)));
    evutil_closesocket(accept_fd);
    return EESETSOCKOPT;
  }

  // If parent socket has TLS enabled, validate and allocate SSL before
  // claiming a socket slot or creating libevent handlers.
  SSL* ssl = nullptr;
  if (lpc_socks[fd].flags & S_TLS_SUPPORT) {
    if (lpc_socks[fd].ssl_ctx == nullptr) {
      debug(sockets, "socket_accept: parent socket has no SSL_CTX.\n");
      evutil_closesocket(accept_fd);
      return EEACCEPT;
    }
    ssl = SSL_new(lpc_socks[fd].ssl_ctx);
    if (ssl == nullptr) {
      debug(sockets, "socket_accept: SSL_new error.\n");
      evutil_closesocket(accept_fd);
      return EEACCEPT;
    }
  }

  i = find_new_socket();
  if (i >= 0) {
    new_lpc_socket_event_listener(i, &lpc_socks[i], accept_fd);

    lpc_socks[i].fd = accept_fd;
    lpc_socks[i].flags = S_HEADER | (lpc_socks[fd].flags & (S_BINARY | S_TLS_SUPPORT));

    lpc_socks[i].mode = lpc_socks[fd].mode;

    lpc_socks[i].l_addrlen = sizeof(lpc_socks[i].l_addr);
    if (getsockname(lpc_socks[i].fd, reinterpret_cast<struct sockaddr*>(&lpc_socks[i].l_addr),
                    &lpc_socks[i].l_addrlen) == -1) {
      lpc_socks[i].l_addr = lpc_socks[fd].l_addr;
      lpc_socks[i].l_addrlen = lpc_socks[fd].l_addrlen;
    }

    lpc_socks[i].r_addr = addr;
    lpc_socks[i].r_addrlen = addrlen;
    lpc_socks[i].owner_ob = current_object;
    set_read_callback(i, read_callback);
    set_write_callback(i, write_callback);
    copy_close_callback(i, fd);

    if (ssl != nullptr) {
      lpc_socks[i].ssl = ssl;
      lpc_socks[i].ssl_ctx = nullptr;         // Don't copy ctx, parent owns it
      lpc_socks[i].flags |= S_TLS_IS_SERVER;  // Mark as server-side TLS

      SSL_set_fd(ssl, lpc_socks[i].fd);

      // Start in handshake state for server-side TLS
      socket_set_state(i, STATE_HANDSHAKE);
      debug(sockets, "socket_accept: TLS enabled for accepted socket, starting handshake.\n");
    } else {
      // Non-TLS socket goes straight to data transfer
      socket_set_state(i, STATE_DATA_XFER);
    }

    current_object->flags |= O_EFUN_SOCKET;

    socket_event_add(lpc_socks[i].ev_read, i, "read");
    socket_event_add(lpc_socks[i].ev_write, i, "write");

    debug(sockets, "socket_accept: accept on socket %d\n", fd);
    debug(sockets, "socket_accept: new socket %d on fd %d\n", i, accept_fd);
  } else {
    if (ssl != nullptr) {
      SSL_free(ssl);
    }
    evutil_closesocket(accept_fd);
  }

  return i;
}

/*
 * Connect an LPC efun socket
 */
int socket_connect(int fd, const char* name, svalue_t* read_callback, svalue_t* write_callback) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].mode == DATAGRAM) {
    return EEMODENOTSUPP;
  }
  switch (lpc_socks[fd].state) {
    case STATE_CLOSED:
    case STATE_FLUSHING:
    case STATE_UNBOUND:
    case STATE_BOUND:
      break;
    case STATE_LISTEN:
      return EEISLISTEN;
    case STATE_HANDSHAKE:
    case STATE_DATA_XFER:
      return EEISCONN;
  }

  if (!lpcaddr_to_sockaddr(name, reinterpret_cast<sockaddr*>(&lpc_socks[fd].r_addr),
                           &lpc_socks[fd].r_addrlen)) {
    debug(sockets, "socket_connect: bad address: %s.\n", name);
    return EEBADADDR;
  }

  set_read_callback(fd, read_callback);
  set_write_callback(fd, write_callback);

  current_object->flags |= O_EFUN_SOCKET;

  if (connect(lpc_socks[fd].fd, reinterpret_cast<struct sockaddr*>(&lpc_socks[fd].r_addr),
              lpc_socks[fd].r_addrlen) == -1) {
    auto e = evutil_socket_geterror(lpc_socks[fd].fd);
    switch (e) {
      case ERR(EINTR):
        return EEINTR;
      case ERR(EADDRINUSE):
        return EEADDRINUSE;
      case ERR(EALREADY):
        return EEALREADY;
      case ERR(ECONNREFUSED):
        return EECONNREFUSED;
      case ERR(EWOULDBLOCK):
      case ERR(EINPROGRESS):
        break;
      default:
        debug(sockets,
              "socket_connect: lpc socket %d (real fd %" FMT_SOCKET_FD ") connect error: %s.\n", fd,
              lpc_socks[fd].fd, evutil_socket_error_to_string(e));
        return EECONNECT;
    }
  }

  // fill-in socket information.
  if (lpc_socks[fd].l_addrlen == 0) {
    lpc_socks[fd].l_addrlen = sizeof(lpc_socks[fd].l_addr);
    if (getsockname(lpc_socks[fd].fd, reinterpret_cast<struct sockaddr*>(&lpc_socks[fd].l_addr),
                    &lpc_socks[fd].l_addrlen) == -1) {
      auto e = evutil_socket_geterror(lpc_socks[fd].fd);
      debug(sockets, "socket_connect: getsockname error: %s.\n", evutil_socket_error_to_string(e));
    }
  }

  if (lpc_socks[fd].flags & S_TLS_SUPPORT) {
    auto* ssl_ctx = tls_client_init();
    if (ssl_ctx == nullptr) {
      debug(sockets, "socket_connect: tls_client_init error.\n");
      return EECONNECT;
    }
    lpc_socks[fd].ssl_ctx = ssl_ctx;

    auto* ssl = SSL_new(ssl_ctx);
    lpc_socks[fd].ssl = ssl;

    SSL_set_fd(ssl, lpc_socks[fd].fd);

    bool const verify_peer = lpc_socks[fd].options[SO_TLS_VERIFY_PEER].type == T_NUMBER &&
                             lpc_socks[fd].options[SO_TLS_VERIFY_PEER].u.number != 0;
    // An empty string must count as "no hostname", not just a wrong type:
    // OpenSSL's X509_VERIFY_PARAM_set1_host() treats a zero-length name as
    // "clear the host list" and returns success, so SSL_set1_host(ssl, "")
    // silently leaves NO expected hostname configured. With SSL_VERIFY_PEER
    // still on, the chain check alone then accepts any CA-issued cert for
    // any name -- the exact MITM gap this whole verification path exists to
    // close, just reached via socket_set_option(fd, SO_TLS_SNI_HOSTNAME, "")
    // instead of never setting the option at all.
    bool const has_sni_hostname = lpc_socks[fd].options[SO_TLS_SNI_HOSTNAME].type == T_STRING &&
                                  lpc_socks[fd].options[SO_TLS_SNI_HOSTNAME].u.string[0] != '\0';
    // Chain validation alone accepts ANY certificate issued by a trusted CA,
    // for any name: without a name check a MITM presenting a valid
    // certificate for a host it does control passes verification. There is
    // no implicit hostname to fall back on here -- `name` (the connect
    // target) may be a bare IP literal, which is not a meaningful SNI/cert
    // name -- so fail closed instead of silently downgrading to chain-only
    // verification when the caller asked for SO_TLS_VERIFY_PEER but never
    // set SO_TLS_SNI_HOSTNAME.
    if (verify_peer && !has_sni_hostname) {
      debug(sockets,
            "socket_connect: SO_TLS_VERIFY_PEER is set but SO_TLS_SNI_HOSTNAME is not; refusing "
            "to connect with no hostname to verify against.\n");
      return EECONNECT;
    }

    if (verify_peer) {
      SSL_set_verify(ssl, SSL_VERIFY_PEER, tls_verify_callback);
    } else {
      SSL_set_verify(ssl, SSL_VERIFY_NONE, nullptr);
    }

    if (has_sni_hostname) {
      const char* const sni_hostname = lpc_socks[fd].options[SO_TLS_SNI_HOSTNAME].u.string;
      SSL_set_tlsext_host_name(ssl, sni_hostname);
      // Bind the expected name so OpenSSL matches it against SAN/CN during
      // the handshake (see the fail-closed check above for why this is
      // mandatory whenever verify_peer is on).
      if (verify_peer) {
        SSL_set_hostflags(ssl, X509_CHECK_FLAG_NO_PARTIAL_WILDCARDS);
        if (!SSL_set1_host(ssl, sni_hostname)) {
          debug(sockets, "socket_connect: SSL_set1_host(%s) failed.\n", sni_hostname);
          return EECONNECT;
        }
      }
      // Drop the string ref once applied to SSL.
      free_svalue(&lpc_socks[fd].options[SO_TLS_SNI_HOSTNAME], "socket_connect");
      lpc_socks[fd].options[SO_TLS_SNI_HOSTNAME] = const0u;
    }
  }

  socket_event_add(lpc_socks[fd].ev_read, fd, "read");
  socket_event_add(lpc_socks[fd].ev_write, fd, "write");

  debug(sockets, "socket_connect: lpc socket %d (real fd %" FMT_SOCKET_FD ") connecting.\n", fd,
        lpc_socks[fd].fd);

  if (lpc_socks[fd].flags & S_TLS_SUPPORT) {
    socket_set_state(fd, STATE_HANDSHAKE);
    handle_tls_handshake(fd);
  } else {
    socket_set_state(fd, STATE_DATA_XFER);
    lpc_socks[fd].flags |= S_BLOCKED;
  }

  return EESUCCESS;
}

/*
 * Write a message on an LPC efun socket
 *
 * NOTE: name format is "ip port", whitespace as delimiter.
 */
int socket_write(int fd, svalue_t* message, const char* name) {
  int len, off;
  char *buf, *p;

  struct sockaddr_storage addr = {};
  socklen_t addrlen = 0;

  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].mode == DATAGRAM) {
    if (name == nullptr) {
      return EENOADDR;
    }
    if (!lpcaddr_to_sockaddr(name, reinterpret_cast<sockaddr*>(&addr), &addrlen)) {
      return EEBADADDR;
    }
  } else {
    if (lpc_socks[fd].state != STATE_DATA_XFER) {
      return EENOTCONN;
    }
    if (name != nullptr) {
      return EEBADADDR;
    }
    if (lpc_socks[fd].flags & S_BLOCKED) {
      return EEALREADY;
    }
  }

  switch (lpc_socks[fd].mode) {
    case MUD:
      debug(sockets, "socket_write: sending MUD message to %s\n",
            sockaddr_to_string((struct sockaddr*)&lpc_socks[fd].r_addr, lpc_socks[fd].r_addrlen));
      switch (message->type) {
        case T_OBJECT:
          return EETYPENOTSUPP;

        default:
          save_svalue_depth = 0;
          len = svalue_save_size(message);
          if (save_svalue_depth > MAX_SAVE_SVALUE_DEPTH) {
            return EEBADDATA;
          }
          buf = reinterpret_cast<char*>(DMALLOC(len + 5, TAG_TEMPORARY, "socket_write: default"));
          if (buf == nullptr) {
            fatal("Out of memory");
          }
          *reinterpret_cast<uint32_t*>(buf) = htonl(static_cast<uint32_t>(len));
          len += 4;
          buf[4] = '\0';
          p = buf + 4;
          save_svalue(message, &p);
          break;
      }
      break;

    case STREAM_BINARY:
    case STREAM_TLS:
    case STREAM_TLS_BINARY:
    case STREAM:
      debug(sockets, "socket_write: sending TCP message to %s\n",
            sockaddr_to_string((struct sockaddr*)&lpc_socks[fd].r_addr, lpc_socks[fd].r_addrlen));
      switch (message->type) {
        case T_BUFFER:
          len = message->u.buf->size;
          if (len == 0) {
            debug(sockets, "socket_write: trying to send 0 length buffer, ignored.\n");
            return EESUCCESS;
          }
          buf = reinterpret_cast<char*>(DMALLOC(len, TAG_TEMPORARY, "socket_write: T_BUFFER"));
          if (buf == nullptr) {
            fatal("Out of memory");
          }
          memcpy(buf, message->u.buf->item, len);
          break;
        case T_STRING:
          len = SVALUE_STRLEN(message);
          if (len == 0) {
            debug(sockets, "socket_write: trying to send 0 length string, ignored.\n");
            return EESUCCESS;
          }
          buf = reinterpret_cast<char*>(DMALLOC(len + 1, TAG_TEMPORARY, "socket_write: T_STRING"));
          if (buf == nullptr) {
            fatal("Out of memory");
          }
          strcpy(buf, message->u.string);
          break;
        case T_ARRAY: {
          int i, limit;
          svalue_t* el;

          len = message->u.arr->size * sizeof(int);
          if (len == 0) {
            debug(sockets, "socket_write: trying to send 0 length array, ignored.\n");
            return EESUCCESS;
          }
          buf = reinterpret_cast<char*>(DMALLOC(len + 1, TAG_TEMPORARY, "socket_write: T_ARRAY"));
          if (buf == nullptr) {
            fatal("Out of memory");
          }
          el = message->u.arr->item;
          limit = len / sizeof(int);
          for (i = 0; i < limit; i++) {
            switch (el[i].type) {
              case T_NUMBER:
                memcpy(&buf[i * sizeof(int)], reinterpret_cast<char*>(&el[i].u.number),
                       sizeof(int));
                break;
              case T_REAL:
                memcpy(&buf[i * sizeof(int)], reinterpret_cast<char*>(&el[i].u.real), sizeof(int));
                break;
              default:
                // Non-numeric elements are silently skipped (unchanged
                // behavior), but the slot must still be initialized --
                // buf came from DMALLOC (not zeroed), and this buffer is
                // sent to the remote peer as-is: leaving it untouched
                // would transmit uninitialized heap memory.
                memset(&buf[i * sizeof(int)], 0, sizeof(int));
                break;
            }
          }
          break;
        }
        default:
          return EETYPENOTSUPP;
      }
      break;

    case DATAGRAM_BINARY:
    case DATAGRAM:
      debug(sockets, "socket_write: sending UDP message to %s\n",
            sockaddr_to_string((struct sockaddr*)&addr, addrlen));
      switch (message->type) {
        case T_STRING:
          if ((off = sendto(lpc_socks[fd].fd, const_cast<char*>(message->u.string),
                            SVALUE_STRLEN(message), 0, reinterpret_cast<struct sockaddr*>(&addr),
                            addrlen)) == -1) {
            debug(sockets, "socket_write: sendto error: %s.\n",
                  evutil_socket_error_to_string(evutil_socket_geterror(lpc_socks[fd].fd)));
            return EESENDTO;
          }
          break;

        case T_BUFFER:
          if ((off = sendto(lpc_socks[fd].fd, reinterpret_cast<char*>(message->u.buf->item),
                            message->u.buf->size, 0, reinterpret_cast<struct sockaddr*>(&addr),
                            addrlen)) == -1) {
            debug(sockets, "socket_write: sendto error: %s.\n",
                  evutil_socket_error_to_string(evutil_socket_geterror(lpc_socks[fd].fd)));
            return EESENDTO;
          }
          break;

        default:
          return EETYPENOTSUPP;
      }

#ifdef F_NETWORK_STATS
      if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
        inet_out_packets++;
        inet_out_volume += off;
        inet_socket_out_packets++;
        inet_socket_out_volume += off;
      }
#endif
      return EESUCCESS;

    default:
      return EEMODENOTSUPP;
  }

  if (!len) {
    FREE(buf);
    return EESUCCESS;
  }
  debug(sockets, "socket_write: message size %d.\n", len);
  auto is_tls = (lpc_socks[fd].mode == STREAM_TLS || lpc_socks[fd].mode == STREAM_TLS_BINARY);
  bool should_continue = false;
  if (is_tls) {
    off = SSL_write(lpc_socks[fd].ssl, buf, len);
  } else {
    off = send(lpc_socks[fd].fd, buf, len, 0);
  }
  if (off > 0) {
    should_continue = true;
  } else if (off <= 0) {
    if (is_tls) {
      auto e = SSL_get_error(lpc_socks[fd].ssl, off);
      switch (e) {
        case SSL_ERROR_WANT_READ:
          debug(sockets, "socket_write: SSL_ERROR_WANT_READ.\n");
          should_continue = true;
          break;
        case SSL_ERROR_WANT_WRITE:
          debug(sockets, "socket_write: SSL_ERROR_WANT_WRITE.\n");
          should_continue = true;
          break;
        case SSL_ERROR_SYSCALL:
          switch (errno) {
            case EWOULDBLOCK:
              debug(sockets, "socket_write: EWOULDBLOCK.\n");
              should_continue = true;
              break;
            case EINTR:
              debug(sockets, "socket_write: EINTR.\n");
              should_continue = true;
              break;
          }
        default:
          debug(sockets, "ssl_write: lpc socket %d (real fd %" FMT_SOCKET_FD ") error: %s.\n", fd,
                lpc_socks[fd].fd, ERR_error_string(e, nullptr));
          debug(sockets, "ssl error: %s\n", ERR_error_string(ERR_get_error(), nullptr));
          break;
      }
    } else {
      auto e = evutil_socket_geterror(lpc_socks[fd].fd);
      switch (e) {
        case ERR(EWOULDBLOCK): {
          debug(sockets, "socket_write: write would block.\n");
          return EEWOULDBLOCK;
        }
        case ERR(EINTR): {
          debug(sockets, "socket_write: write interrupted.\n");
          return EEINTR;
        }
      }
      debug(sockets, "socket_write: lpc socket %d (real fd %" FMT_SOCKET_FD ") send error: %s.\n",
            fd, lpc_socks[fd].fd, evutil_socket_error_to_string(e));
    }
  }

  if (!should_continue) {
    lpc_socks[fd].flags |= S_LINKDEAD;
    socket_close(fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
    FREE(buf);
    return EESEND;
  }

#ifdef F_NETWORK_STATS
  if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
    inet_out_packets++;
    inet_out_volume += off;
    inet_socket_out_packets++;
    inet_socket_out_volume += off;
  }
#endif

  if (off < len) {
    lpc_socks[fd].flags |= S_BLOCKED;
    lpc_socks[fd].w_buf = buf;
    lpc_socks[fd].w_off = off;
    lpc_socks[fd].w_len = len - off;
    debug(sockets, "socket_write: wrote %d out of %d bytes, will call back.\n", off, len);
    socket_event_add(lpc_socks[fd].ev_write, fd, "write");
    return EECALLBACK;
  }
  FREE(buf);

  return EESUCCESS;
}

#endif /* PACKAGE_SOCKETS */

/* Runs the socket's `what` callback with the arguments pushed on `call`. With
 * no callback set the call is never made, and `call` pops its arguments when
 * the caller's scope ends. */
static void call_callback(int fd, int what, vm::Call& call) {
  union string_or_func callback = {};

  switch (what) {
    case S_READ_FP:
      callback = lpc_socks[fd].read_callback;
      break;
    case S_WRITE_FP:
      callback = lpc_socks[fd].write_callback;
      break;
    case S_CLOSE_FP:
      callback = lpc_socks[fd].close_callback;
      break;
    default:
      return;
  }

  set_eval(max_eval_cost);

  if (lpc_socks[fd].flags & what) {
    call.safe_call(callback.f);
  } else if (callback.s && lpc_socks[fd].owner_ob) {
    call.safe_apply(callback.s, lpc_socks[fd].owner_ob, ORIGIN_INTERNAL);
  }
}

/*
 * Text-mode STREAM / STREAM_TLS delivery.  A multi-byte UTF-8 character can be
 * split across two TCP reads; u8_sanitize()ing each read in isolation would
 * turn the fragments into U+FFFD and destroy the character (and inflate the
 * byte count, which breaks Content-Length framing in HTTP clients built on
 * this efun).  Prepend the bytes carried from the previous read, hold back a
 * new incomplete trailing sequence for the next one, then sanitize and push
 * the rest on `call` as the read callback's data argument.  The caller has
 * already pushed the socket fd.  Returns false when the whole chunk was an
 * incomplete lead (nothing to deliver yet -- the caller drops `call`, which
 * pops the fd, and waits).
 *
 * If the peer closes while carry bytes are held, those <=3 bytes are dropped
 * rather than delivered as U+FFFD: they are an incomplete sequence that can
 * never complete, so sanitizing them would only manufacture a replacement
 * char, and a well-formed text/JSON body ends on an ASCII byte with the carry
 * already empty.
 */
static bool push_sanitized_stream_chunk(vm::Call& call, int fd, const char* buf, int cc) {
  std::string data;
  data.reserve(lpc_socks[fd].u8_carry_len + cc);
  data.append(lpc_socks[fd].u8_carry, lpc_socks[fd].u8_carry_len);
  lpc_socks[fd].u8_carry_len = 0;
  data.append(buf, cc);

  if (const auto tail = u8_incomplete_tail(data)) {
    memcpy(lpc_socks[fd].u8_carry, data.data() + data.size() - tail, tail);
    lpc_socks[fd].u8_carry_len = static_cast<int>(tail);
    data.resize(data.size() - tail);
  }
  if (data.empty()) {
    return false;
  }

  auto res = u8_sanitize(data);
  call.push(vm::Value::str_copy(res.c_str()));
  return true;
}

/*
 * Handle LPC efun socket read select events
 */
void socket_read_select_handler(int fd) {
  const auto max_byte_transfer = CONFIG_INT(__MAX_BYTE_TRANSFER__);

  int cc = 0;
  char buf[BUF_SIZE];
  svalue_t value;

  struct sockaddr_storage sockaddr;
  socklen_t addrlen;

  debug(sockets, "read_socket_handler: fd %d state %s\n", fd, socket_states[lpc_socks[fd].state]);

  switch (lpc_socks[fd].state) {
    case STATE_CLOSED:
    case STATE_FLUSHING:
      return;

    case STATE_UNBOUND:
      debug_message("socket_read_select_handler: read on unbound socket %i\n", fd);
      break;

    case STATE_BOUND:
      switch (lpc_socks[fd].mode) {
        case DATAGRAM_BINARY:
        case DATAGRAM: {
          char addr[NI_MAXHOST + NI_MAXSERV];
          debug(sockets, ("read_socket_handler: DATA_XFER DATAGRAM\n"));
          addrlen = sizeof(sockaddr);
          cc = recvfrom(lpc_socks[fd].fd, buf, sizeof(buf) - 1, 0,
                        reinterpret_cast<struct sockaddr*>(&sockaddr), &addrlen);
          if (cc <= 0) {
            break;
          }
#ifdef F_NETWORK_STATS
          if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
            inet_in_packets++;
            inet_in_volume += cc;
            inet_socket_in_packets++;
            inet_socket_in_volume++;
          }
#endif
          debug(sockets, "read_socket_handler: read %d bytes\n", cc);
          buf[cc] = '\0';
          // Translate socket address into "address port" format.
          {
            char host[NI_MAXHOST], service[NI_MAXSERV];
            int const ret = getnameinfo(reinterpret_cast<struct sockaddr*>(&sockaddr), addrlen,
                                        host, sizeof(host), service, sizeof(service),
                                        NI_NUMERICHOST | NI_NUMERICSERV);
            if (ret) {
              debug(sockets, "socket_read_select_handler: bad addr: %s", evutil_gai_strerror(ret));
              addr[0] = '\0';
            } else {
              sprintf(addr, "%s %s", host, service);
            }
          }
          vm::Call call;
          call.push(fd);
          if (lpc_socks[fd].flags & S_BINARY || !u8_validate(buf)) {
            buffer_t* b;

            b = try_allocate_buffer(cc);
            if (b) {
              memcpy(b->item, buf, cc);
              call.push(vm::Value::refed(b));
            } else {
              call.push(0);
            }
          } else {
            auto res = u8_sanitize(buf);
            call.push(vm::Value::str_copy(res.c_str()));
          }
          call.push(vm::Value::str_copy(addr));
          debug(sockets, ("read_socket_handler: apply\n"));
          call_callback(fd, S_READ_FP, call);
          return;
        }
        case MUD:
        case STREAM:
        case STREAM_BINARY:
        case STREAM_TLS:
        case STREAM_TLS_BINARY:
          break;
      }
      break;

    case STATE_LISTEN: {
      debug(sockets, ("read_socket_handler: apply read callback\n"));
      vm::Call call;
      call.push(fd);
      call_callback(fd, S_READ_FP, call);
      return;
    }

    case STATE_HANDSHAKE: {
      switch (lpc_socks[fd].mode) {
        case STREAM_TLS:
        case STREAM_TLS_BINARY: {
          debug(sockets, ("read_socket_handler: HANDSHAKE\n"));
          if (lpc_socks[fd].flags & S_TLS_IS_SERVER) {
            return handle_tls_server_handshake(fd);
          } else {
            return handle_tls_handshake(fd);
          }
        }
        default:
          debug(sockets, ("read_socket_handler: STATE_HANDSHAKE unsupported mode.\n"));
          break;
      }
    }

    case STATE_DATA_XFER:
      switch (lpc_socks[fd].mode) {
        case DATAGRAM:
          break;

        case MUD:
          debug(sockets, ("read_socket_handler: DATA_XFER MUD\n"));
          if (lpc_socks[fd].flags & S_HEADER) {
            cc = recv(lpc_socks[fd].fd,
                      reinterpret_cast<char*>(&lpc_socks[fd].r_len) + lpc_socks[fd].r_off,
                      4 - lpc_socks[fd].r_off, 0);
            if (cc <= 0) {
              break;
            }
#ifdef F_NETWORK_STATS
            if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
              inet_in_packets++;
              inet_in_volume += cc;
              inet_socket_in_packets++;
              inet_socket_in_volume += cc;
            }
#endif
            debug(sockets, "read_socket_handler: read %d bytes\n", cc);
            lpc_socks[fd].r_off += cc;
            if (lpc_socks[fd].r_off != 4) {
              return;
            }
            debug(sockets, ("read_socket_handler: read header\n"));
            lpc_socks[fd].flags &= ~S_HEADER;
            lpc_socks[fd].r_off = 0;
            lpc_socks[fd].r_len = ntohl(lpc_socks[fd].r_len);
            if (lpc_socks[fd].r_len <= 0 || lpc_socks[fd].r_len > max_byte_transfer) {
              break;
            }
            lpc_socks[fd].r_buf = reinterpret_cast<char*>(
                DMALLOC(lpc_socks[fd].r_len + 1, TAG_TEMPORARY, "socket_read_select_handler"));
            if (lpc_socks[fd].r_buf == nullptr) {
              fatal("Out of memory");
            }
            debug(sockets, "read_socket_handler: svalue len is %d.\n", lpc_socks[fd].r_len);
          }
          if (lpc_socks[fd].r_off < lpc_socks[fd].r_len) {
            cc = recv(lpc_socks[fd].fd, lpc_socks[fd].r_buf + lpc_socks[fd].r_off,
                      lpc_socks[fd].r_len - lpc_socks[fd].r_off, 0);
            if (cc <= 0) {
              break;
            }
#ifdef F_NETWORK_STATS
            if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
              inet_in_packets++;
              inet_in_volume += cc;
              inet_socket_in_packets++;
              inet_socket_in_volume += cc;
            }
#endif
            debug(sockets, "read_socket_handler: read %d bytes\n", cc);
            lpc_socks[fd].r_off += cc;
            if (lpc_socks[fd].r_off != lpc_socks[fd].r_len) {
              return;
            }
            debug(sockets, ("read_socket_handler: read svalue\n"));
          }
          lpc_socks[fd].r_buf[lpc_socks[fd].r_len] = '\0';
          value = const0;
          {
            /* Detach the buffer first: a failed restore runs the error handler,
             * and LPC there may close this socket. */
            char* r_buf = lpc_socks[fd].r_buf;
            lpc_socks[fd].flags |= S_HEADER;
            lpc_socks[fd].r_buf = nullptr;
            lpc_socks[fd].r_off = 0;
            lpc_socks[fd].r_len = 0;
            int const rc = restore_svalue_from_peer(r_buf, &value);
            FREE(r_buf);
            if (lpc_socks[fd].state != STATE_DATA_XFER) {
              if (rc == 0) {
                free_svalue(&value, "socket_read_select_handler");
              }
              return;
            }
            vm::Call call;
            call.push(fd);
            if (rc == 0) {
              call.push(vm::Value::owned(value)); /* the call takes it over */
            } else {
              call.push(vm::Value::undefined());
            }
            debug(sockets, ("read_socket_handler: apply read callback\n"));
            call_callback(fd, S_READ_FP, call);
          }
          return;

        case STREAM:
          debug(sockets, ("read_socket_handler: DATA_XFER STREAM\n"));
          cc = recv(lpc_socks[fd].fd, buf, sizeof(buf) - 1, 0);
          if (cc <= 0) {
            break;
          }
#ifdef F_NETWORK_STATS
          if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
            inet_in_packets++;
            inet_in_volume += cc;
            inet_socket_in_packets++;
            inet_socket_in_volume += cc;
          }
#endif
          debug(sockets, "read_socket_handler: read %d bytes\n", cc);
          buf[cc] = '\0';
          {
            vm::Call call;
            call.push(fd);
            if (lpc_socks[fd].flags & S_BINARY) {
              buffer_t* b;

              b = try_allocate_buffer(cc);
              if (b) {
                memcpy(b->item, buf, cc);
                call.push(vm::Value::refed(b));
              } else {
                call.push(0);
              }
            } else if (!push_sanitized_stream_chunk(call, fd, buf, cc)) {
              return; /* `call` drops the fd we pushed; wait for the rest of the char */
            }
            debug(sockets, ("read_socket_handler: apply read callback\n"));
            call_callback(fd, S_READ_FP, call);
          }
          return;
        case STREAM_BINARY:
        case DATAGRAM_BINARY:
          break;
        case STREAM_TLS:
        case STREAM_TLS_BINARY:
          debug(sockets, ("read_socket_handler: DATA_XFER STREAM_TLS\n"));
          cc = SSL_read(lpc_socks[fd].ssl, buf, sizeof(buf) - 1);
          if (cc <= 0) {
            auto err = SSL_get_error(lpc_socks[fd].ssl, cc);
            switch (err) {
              case SSL_ERROR_WANT_READ:
                // do nothing, wait for next read event
                return;
              default:
                debug(sockets, "read_socket_handler: SSL_read error: %s.\n",
                      ERR_error_string(err, nullptr));
                debug(sockets, "SSL error: %s.\n", ERR_error_string(ERR_get_error(), nullptr));
                // will close connection at the end.
                break;
            }
            break;
          }
#ifdef F_NETWORK_STATS
          if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
            inet_in_packets++;
            inet_in_volume += cc;
            inet_socket_in_packets++;
            inet_socket_in_volume += cc;
          }
#endif
          debug(sockets, "read_socket_handler: SSL_read %d bytes\n", cc);
          buf[cc] = '\0';
          {
            vm::Call call;
            call.push(fd);
            if (lpc_socks[fd].flags & S_BINARY) {
              buffer_t* b;

              b = try_allocate_buffer(cc);
              if (b) {
                memcpy(b->item, buf, cc);
                call.push(vm::Value::refed(b));
              } else {
                call.push(0);
              }
            } else if (!push_sanitized_stream_chunk(call, fd, buf, cc)) {
              return; /* `call` drops the fd we pushed; wait for the rest of the char */
            }
            debug(sockets, ("read_socket_handler: apply read callback\n"));
            call_callback(fd, S_READ_FP, call);
          }
          return;
      }
      break;
  }

  switch (lpc_socks[fd].mode) {
    case MUD:
    case STREAM:
    case DATAGRAM:
      if (cc == -1) {
        auto e = evutil_socket_geterror(lpc_socks[fd].fd);
        debug(sockets, "read_socket_handler: %d (fd %d), error: (%d) %s.\n", fd, lpc_socks[fd].fd,
              e, evutil_socket_error_to_string(e));
        switch (e) {
          case ERR(ECONNREFUSED):
            /* Evidentally, on Linux 1.2.1, ECONNREFUSED gets returned
             * if an ICMP_PORT_UNREACHED error happens internally.  Why
             * they use this error message, I have no idea, but this seems
             * to work.
             */
            if (lpc_socks[fd].state == STATE_BOUND && lpc_socks[fd].mode == DATAGRAM) {
              return;
            }
            break;
          case ERR(EINTR):
          case ERR(EWOULDBLOCK):
            return;
          default:
            break;
        }
      }
    default:
      break;
  }

  lpc_socks[fd].flags |= S_LINKDEAD;
  socket_close(fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
}

/*
 * Handle LPC efun socket write select events
 */
void socket_write_select_handler(int fd) {
  int cc;

  debug(sockets, "write_socket_handler: lpc socket %d (real fd %" FMT_SOCKET_FD ") state %s\n", fd,
        lpc_socks[fd].fd, socket_states[lpc_socks[fd].state]);

  if (lpc_socks[fd].state == STATE_HANDSHAKE) {
    switch (lpc_socks[fd].mode) {
      case STREAM_TLS:
      case STREAM_TLS_BINARY: {
        debug(sockets, ("socket_write_select_handler: HANDSHAKE\n"));
        if (lpc_socks[fd].flags & S_TLS_IS_SERVER) {
          handle_tls_server_handshake(fd);
        } else {
          handle_tls_handshake(fd);
        }
        return;
      }
      default:
        debug(sockets, ("socket_write_select_handler: STATE_HANDSHAKE unsupported mode.\n"));
        break;
    }
  }

  /* if the socket isn't blocked, we've got nothing to send */
  /* if the socket is linkdead, don't send -- could block */
  if (!(lpc_socks[fd].flags & S_BLOCKED) || (lpc_socks[fd].flags & S_LINKDEAD)) {
    return;
  }

  if (lpc_socks[fd].flags & S_BLOCKED) {
    int optval = 0;
    ev_socklen_t optlen = sizeof(optval);
    auto e = getsockopt(lpc_socks[fd].fd, SOL_SOCKET, SO_ERROR,
#ifndef _WIN32
                        (void*)&optval,
#else
                        (char*)&optval,
#endif
                        &optlen);
    if (e == -1) {
      debug(sockets, "write_socket_handler: getsockopt failure: %s.\n",
            evutil_socket_error_to_string(EVUTIL_SOCKET_ERROR()));
      return;
    }

    if (optval) {
      debug(sockets, "write_socket_handler: getsockopt : %d (%s).\n", optval,
            evutil_socket_error_to_string(optval));

      if (optval == ERR(EINTR) || optval == ERR(EINPROGRESS) || optval == ERR(EWOULDBLOCK)) {
        // still connecting
        return;
      }
      lpc_socks[fd].flags |= S_LINKDEAD;
      socket_close(fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
      return;
    }
  }

  if (lpc_socks[fd].w_buf != nullptr) {
    if (lpc_socks[fd].mode == STREAM_TLS || lpc_socks[fd].mode == STREAM_TLS_BINARY) {
      cc = SSL_write(lpc_socks[fd].ssl, lpc_socks[fd].w_buf + lpc_socks[fd].w_off,
                     lpc_socks[fd].w_len);
      if (cc <= 0) {
        auto err = SSL_get_error(lpc_socks[fd].ssl, cc);
        switch (err) {
          case SSL_ERROR_WANT_READ:
          case SSL_ERROR_WANT_WRITE:
            socket_event_add(lpc_socks[fd].ev_write, fd, "write");
            break;
          default:
            debug(sockets, "write_socket_handler: SSL_write error: %s.\n",
                  ERR_error_string(err, nullptr));
            debug(sockets, "SSL Error: %s", ERR_error_string(ERR_get_error(), nullptr));
            lpc_socks[fd].flags |= S_LINKDEAD;
            if (lpc_socks[fd].state == STATE_FLUSHING) {
              lpc_socks[fd].flags &= ~S_BLOCKED;
              socket_close(fd, SC_FORCE | SC_FINAL_CLOSE);
            } else {
              socket_close(fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
            }
        }
        return;
      }
    } else {
      cc =
          send(lpc_socks[fd].fd, lpc_socks[fd].w_buf + lpc_socks[fd].w_off, lpc_socks[fd].w_len, 0);
      if (cc < 0) {
        auto e = evutil_socket_geterror(lpc_socks[fd].fd);
        if (cc == -1 &&
            (e == ERR(EWOULDBLOCK) || e == EAGAIN /* linux only */ || e == ERR(EINTR))) {
          socket_event_add(lpc_socks[fd].ev_write, fd, "write");
          return;
        }
        debug(sockets,
              "write_socket_handler: lpc_socket %d (real fd %" FMT_SOCKET_FD
              ") write failed: "
              "%s, connection dead.\n",
              fd, lpc_socks[fd].fd, evutil_socket_error_to_string(e));
        lpc_socks[fd].flags |= S_LINKDEAD;
        if (lpc_socks[fd].state == STATE_FLUSHING) {
          lpc_socks[fd].flags &= ~S_BLOCKED;
          socket_close(fd, SC_FORCE | SC_FINAL_CLOSE);
          return;
        }
        socket_close(fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
        return;
      }
    }
#ifdef F_NETWORK_STATS
    if (!(lpc_socks[fd].flags & S_EXTERNAL)) {
      inet_out_packets++;
      inet_out_volume += cc;
      inet_socket_out_packets++;
      inet_socket_out_volume += cc;
    }
#endif
    lpc_socks[fd].w_off += cc;
    lpc_socks[fd].w_len -= cc;
    if (lpc_socks[fd].w_len != 0) {
      // trigger send again
      socket_event_add(lpc_socks[fd].ev_write, fd, "write");
      return;
    }
    FREE(lpc_socks[fd].w_buf);
    lpc_socks[fd].w_buf = nullptr;
    lpc_socks[fd].w_off = 0;
  }

  lpc_socks[fd].flags &= ~S_BLOCKED;

  if (lpc_socks[fd].state == STATE_FLUSHING) {
    socket_close(fd, SC_FORCE | SC_FINAL_CLOSE);
    return;
  }

  debug(sockets, ("write_socket_handler: apply write_callback\n"));

  {
    vm::Call call;
    call.push(fd);
    call_callback(fd, S_WRITE_FP, call);
  }

  // trigger send again
  if (lpc_socks[fd].w_len != 0) {
    socket_event_add(lpc_socks[fd].ev_write, fd, "write");
    return;
  }
}

/*
 * Close an LPC efun socket
 */
int socket_close(int fd, int flags) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (lpc_socks[fd].state == STATE_CLOSED) {
    return EEBADF;
  }
  if (lpc_socks[fd].state == STATE_FLUSHING && !(flags & SC_FINAL_CLOSE)) {
    return EEBADF;
  }
  if (!(flags & SC_FORCE) && lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  /* A close callback is closing this very socket (directly, or by
   * destructing its owner): the outer socket_close() finishes the job. */
  if (lpc_socks[fd].flags & S_CLOSING) {
    return EESUCCESS;
  }

  if (flags & SC_DO_CALLBACK) {
    debug(sockets, ("socket_close: apply close callback\n"));
    /* The callback is LPC, and LPC may close this socket itself. That inner
     * close used to tear the slot down completely, so a socket_create() in
     * the same callback could reuse the slot -- and the teardown below then
     * destroyed the new socket. Mark the close as in progress instead; the
     * slot is not reusable until it reaches STATE_CLOSED below. */
    lpc_socks[fd].flags |= S_CLOSING;
    {
      /* Index again: the callback can grow lpc_socks (socket_create()). */
      DEFER { lpc_socks[fd].flags &= ~S_CLOSING; };
      vm::Call call;
      call.push(fd);
      call_callback(fd, S_CLOSE_FP, call);
    }
  }

  if (lpc_socks[fd].ssl != nullptr) {
    SSL_shutdown(lpc_socks[fd].ssl);
    // TODO: process write
    SSL_free(lpc_socks[fd].ssl);
    lpc_socks[fd].ssl = nullptr;
  }
  // LISTEN sockets have ssl_ctx only; accepted sockets may also hold a ctx.
  if (lpc_socks[fd].ssl_ctx != nullptr) {
    SSL_CTX_free(lpc_socks[fd].ssl_ctx);
    lpc_socks[fd].ssl_ctx = nullptr;
  }

  set_read_callback(fd, nullptr);
  set_write_callback(fd, nullptr);
  set_close_callback(fd, nullptr);

  /* if we're linkdead, we'll never flush, so don't even try :-) */
  if ((lpc_socks[fd].flags & S_BLOCKED) && !(lpc_socks[fd].flags & S_LINKDEAD)) {
    /* Can't close now; we still have data to write.  Tell the mudlib
     * it is closed, but we really finish up later.
     */
    socket_set_state(fd, STATE_FLUSHING);
    return EESUCCESS;
  }

  // cleanup event listeners
  if (lpc_socks[fd].ev_read != nullptr) {
    event_free(lpc_socks[fd].ev_read);
    lpc_socks[fd].ev_read = nullptr;
  }
  if (lpc_socks[fd].ev_write != nullptr) {
    event_free(lpc_socks[fd].ev_write);
    lpc_socks[fd].ev_write = nullptr;
  }
  if (lpc_socks[fd].ev_data != nullptr) {
    delete lpc_socks[fd].ev_data;
    lpc_socks[fd].ev_data = nullptr;
  }
  evutil_closesocket(lpc_socks[fd].fd);
  if (lpc_socks[fd].r_buf != nullptr) {
    FREE(lpc_socks[fd].r_buf);
  }
  if (lpc_socks[fd].w_buf != nullptr) {
    FREE(lpc_socks[fd].w_buf);
  }
  clear_socket(fd, 1);

  debug(sockets, "socket_close: closed lpc fd %d\n", fd);
  return EESUCCESS;
}

#ifdef PACKAGE_SOCKETS

/*
 * Release an LPC efun socket to another object
 */
int socket_release(int fd, object_t* ob, svalue_t* callback) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if (lpc_socks[fd].owner_ob != current_object) {
    return EESECURITY;
  }
  if (lpc_socks[fd].flags & S_RELEASE) {
    return EESOCKRLSD;
  }

  lpc_socks[fd].flags |= S_RELEASE;
  lpc_socks[fd].release_ob = ob;

  vm::Call call;
  call.push(fd);
  call.push(vm::Value::object(ob));
  set_eval(max_eval_cost);

  if (callback->type == T_FUNCTION) {
    call.safe_call(callback->u.fp);
  } else {
    call.safe_apply(callback->u.string, ob, ORIGIN_INTERNAL);
  }

  if ((lpc_socks[fd].flags & S_RELEASE) == 0) {
    return EESUCCESS;
  }

  lpc_socks[fd].flags &= ~S_RELEASE;
  lpc_socks[fd].release_ob = nullptr;

  return EESOCKNOTRLSD;
}

/*
 * Aquire an LPC efun socket from another object
 */
int socket_acquire(int fd, svalue_t* read_callback, svalue_t* write_callback,
                   svalue_t* close_callback) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  if (!socket_is_open(fd)) {
    return EEBADF;
  }
  if ((lpc_socks[fd].flags & S_RELEASE) == 0) {
    return EESOCKNOTRLSD;
  }
  if (lpc_socks[fd].release_ob != current_object) {
    return EESECURITY;
  }

  lpc_socks[fd].flags &= ~S_RELEASE;
  lpc_socks[fd].owner_ob = current_object;
  lpc_socks[fd].release_ob = nullptr;
  // Match socket_create()/socket_accept()/socket_connect(): destruct_object()
  // only force-closes an object's sockets (close_referencing_sockets()) when
  // O_EFUN_SOCKET is set. Without it, destructing the acquiring object while
  // it still owns this fd leaves owner_ob dangling -- the next network event
  // on this fd would dereference freed object memory.
  current_object->flags |= O_EFUN_SOCKET;

  set_read_callback(fd, read_callback);
  set_write_callback(fd, write_callback);
  set_close_callback(fd, close_callback);

  return EESUCCESS;
}

/*
 * Return the string representation of a socket error
 */
const char* socket_error(int error) {
  error = -(error + 1);
  if (error < 0 || error >= ERROR_STRINGS - 1) {
    return "socket_error: invalid error number";
  }
  return error_strings[error];
}

/*
 * Return the remote address for an LPC efun socket
 * NOTE: Due to the way package/sockets.c is written, this function can be
 * called for unbounded socket, on this case, this should return "::" or
 * "0.0.0.0".
 */
int get_socket_address(int fd, char* addr, int* port, int local) {
  struct sockaddr* sockaddr;
  socklen_t addrlen;

  addr[0] = '\0';
  *port = 0;

  if (fd < 0 || fd >= lpc_socks.size()) {
    return EEFDRANGE;
  }
  sockaddr = (local ? reinterpret_cast<struct sockaddr*>(&lpc_socks[fd].l_addr)
                    : reinterpret_cast<struct sockaddr*>(&lpc_socks[fd].r_addr));
  addrlen = (local ? lpc_socks[fd].l_addrlen : lpc_socks[fd].r_addrlen);

  char host[NI_MAXHOST], service[NI_MAXSERV];
  int const ret = getnameinfo(sockaddr, addrlen, host, sizeof(host), service, sizeof(service),
                              NI_NUMERICHOST | NI_NUMERICSERV);
  if (ret) {
#ifdef IPV6
    strcpy(addr, "::");
#else
    strcpy(addr, "0.0.0.0");
#endif
  } else {
    strcpy(addr, host);
    *port = atoi(service);
  }
  return EESUCCESS;
}

/*
 * Return the current socket owner
 */
object_t* get_socket_owner(int fd) {
  if (fd < 0 || fd >= lpc_socks.size()) {
    return (object_t*)nullptr;
  }
  if (!socket_is_open(fd)) {
    return (object_t*)nullptr;
  }
  return lpc_socks[fd].owner_ob;
}

#endif /* PACKAGE_SOCKETS */

/*
 * Initialize a T_OBJECT svalue
 */
void assign_socket_owner(svalue_t* sv, object_t* ob) {
  if (ob != nullptr) {
    sv->type = T_OBJECT;
    sv->u.ob = ob;
    add_ref(ob, "assign_socket_owner");
  } else {
    assign_svalue_no_free(sv, &const0u);
  }
}

/*
 * Close any sockets owned by ob
 */
void close_referencing_sockets(object_t* ob) {
  int i;

  for (i = 0; i < lpc_socks.size(); i++) {
    if (lpc_socks[i].owner_ob == ob && socket_is_open(i)) {
      socket_close(i, SC_FORCE);
    }
  }
}

#ifdef PACKAGE_SOCKETS

/*
 * Return the string representation of a sockaddr.
 * NOTE: this special format is exposed to userland and should be preserved.
 */
static char* sockaddr_to_lpcaddr(struct sockaddr* addr, socklen_t len) {
  static char result[NI_MAXHOST + NI_MAXSERV];

  memset(result, 0, sizeof(result));

  if (!len) {
    return result;
  }

  char host[NI_MAXHOST], service[NI_MAXSERV];
  int const ret = getnameinfo(addr, len, host, sizeof(host), service, sizeof(service),
                              NI_NUMERICHOST | NI_NUMERICSERV);

  if (ret) {
    debug(sockets, "sockaddr_to_string: %s.\n", evutil_gai_strerror(ret));
    return result;
  }

  snprintf(result, sizeof(result), "%s.%s",
           ((strcmp(host, "::") == 0 || strcmp(host, "0.0.0.0") == 0) ? "*" : host),
           ((strcmp(service, "0") == 0) ? "*" : service));

  return result;
}

/*
 * Return an array containing info for a socket
 */
array_t* socket_status(int which) {
  array_t* ret;

  if (which < 0 || which >= lpc_socks.size()) {
    return nullptr;
  }

  ret = allocate_empty_array(6);

  ret->item[0].type = T_NUMBER;
  ret->item[0].subtype = 0;
  ret->item[0].u.number = lpc_socks[which].fd;

  ret->item[1].type = T_STRING;
  ret->item[1].subtype = STRING_CONSTANT;
  ret->item[1].u.string = socket_states[lpc_socks[which].state];

  ret->item[2].type = T_STRING;
  ret->item[2].subtype = STRING_CONSTANT;
  ret->item[2].u.string = socket_modes[lpc_socks[which].mode];

  ret->item[3].type = T_STRING;
  ret->item[3].subtype = STRING_MALLOC;
  ret->item[3].u.string = string_copy(
      sockaddr_to_lpcaddr((struct sockaddr*)&lpc_socks[which].l_addr, lpc_socks[which].l_addrlen),
      "socket_status");

  ret->item[4].type = T_STRING;
  ret->item[4].subtype = STRING_MALLOC;
  ret->item[4].u.string = string_copy(
      sockaddr_to_lpcaddr((struct sockaddr*)&lpc_socks[which].r_addr, lpc_socks[which].r_addrlen),
      "socket_status");

  /* A flushing socket is already closed as far as the mudlib can see, so it
   * shows no owner. (This tested `flags & STATE_FLUSHING`: a state value
   * used as a flag bit -- it equals S_RELEASE, so a socket being RELEASED
   * hid its owner and a flushing one showed it.) */
  if (lpc_socks[which].state != STATE_FLUSHING && lpc_socks[which].owner_ob &&
      !(lpc_socks[which].owner_ob->flags & O_DESTRUCTED)) {
    ret->item[5].type = T_OBJECT;
    ret->item[5].u.ob = lpc_socks[which].owner_ob;
    add_ref(lpc_socks[which].owner_ob, "socket_status");
  } else {
    ret->item[5] = const0u;
  }

  return ret;
}

#endif /* PACKAGE_SOCKETS */

// The helpers below only touch the shared lpc_socks table, which the external
// package uses too, so they are built whenever either package is on.
int lpc_socks_num() { return lpc_socks.size(); }

lpc_socket_t* lpc_socks_get(int i) {
  DEBUG_CHECK((i < 0 || i > lpc_socks_num()), "Driver BUG: lpc_socks_get");
  return &lpc_socks[i];
}

#ifdef DEBUGMALLOC_EXTENSIONS
// Mark all lpc sockets.
void mark_sockets() {
  int i;
  const char* s;

  for (i = 0; i < lpc_socks.size(); i++) {
    if (lpc_socks[i].flags & S_READ_FP) {
      lpc_socks[i].read_callback.f->hdr.extra_ref++;
    } else if ((s = lpc_socks[i].read_callback.s)) {
      EXTRA_REF(BLOCK(s))++;
    }
    if (lpc_socks[i].flags & S_WRITE_FP) {
      lpc_socks[i].write_callback.f->hdr.extra_ref++;
    } else if ((s = lpc_socks[i].write_callback.s)) {
      EXTRA_REF(BLOCK(s))++;
    }
    if (lpc_socks[i].flags & S_CLOSE_FP) {
      lpc_socks[i].close_callback.f->hdr.extra_ref++;
    } else if ((s = lpc_socks[i].close_callback.s)) {
      EXTRA_REF(BLOCK(s))++;
    }
    // f_socket_set_option() stores ref-counted strings (TLS SNI hostname /
    // cert / key paths) into options[] via assign_svalue -- these are held
    // off the object graph, so mark them too or check_memory() reports a
    // bad ref count for a socket carrying a live TLS option (AGENTS.md §3).
    for (auto& opt : lpc_socks[i].options) {
      mark_svalue(&opt);
    }
  }
}
#endif

void lpc_socks_closeall() {
  for (auto& sock : lpc_socks) {
    if (sock.state == STATE_CLOSED) {
      continue;
    }
    if (sock.fd != -1) {
      evutil_closesocket(sock.fd);
    }
  }
}

#endif /* SOCKET_EFUNS */

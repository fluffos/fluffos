/*
 *  comm.c -- communications functions and more.
 *            Dwayne Fontenot (Jacques@TMI)
 */

#include "base/std.h"

#include "comm.h"

#include <algorithm>  // for std::min
#include <cstdarg>    // for va_end, va_list, va_copy, etc
#include <cstdio>     // for snprintf, vsnprintf, fwrite, etc
#include <cstring>    // for NULL, memcpy, strlen, etc
#include <unistd.h>   // for gethostname
#include <memory>     // for unique_ptr
#include <string_view>
#include <vector>
// Network stuff
#ifndef _WIN32
#include <netdb.h>       // for getnameinfo, gai_strerror
#include <netinet/in.h>  // for ntohl
#include <sys/socket.h>  // for sockaddr
#else
#include <ws2tcpip.h>
#endif

#include "backend.h"
#include "interactive.h"
#include "thirdparty/libtelnet/libtelnet.h"
#include "net/telnet.h"
#include "net/transport.h"
#include "user.h"
#include "vm/vm.h"
#include "vm/internal/base/efun_args.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/hooks.h"

#include "packages/core/add_action.h"  // FIXME?
#include "packages/core/dns.h"         // FIXME?
#include "packages/core/ed.h"          // FIXME?

// in backend.cc
extern void update_load_av();
/*
 * local function prototypes.
 */
static char* get_user_command(interactive_t* /*ip*/);
static char* first_cmd_in_buf(interactive_t* /*ip*/);
static int call_function_interactive(interactive_t* /*i*/, char* /*str*/);
static void print_prompt(interactive_t* /*ip*/);
static void comm_escape_charmode(interactive_t* ip);
static void comm_resume_charmode(interactive_t* ip);

#ifdef NO_SNOOP
#define handle_snoop(str, len, who)
#else
#define handle_snoop(str, len, who) \
  if ((who)->snooped_by) receive_snoop(str, len, (who)->snooped_by)

static void receive_snoop(const char* /*buf*/, int /*len*/, object_t* ob);

#endif

static void free_interactive(interactive_t* ip);

namespace {
// Open InteractiveScopes, and the interactives remove_interactive() tore
// down while one was open (see comm.h).
int g_interactive_scopes = 0;
std::vector<interactive_t*> g_closed_interactives;

// If a complete command is buffered, ask the connection's transport to
// arrange a process_user_command() run on the driver's scheduler.
void maybe_schedule_user_command(interactive_t* user) {
  if (user->phase == ConnPhase::Attached && (user->iflags & CMD_IN_BUF)) {
    user->transport->schedule_command();
  }
}
}  // namespace

/*
 * Run one buffered command for this user, with the eval budget reset and
 * the longjmp-safety cleanup every scheduler must perform. Transports'
 * schedule_command() implementations funnel here.
 */
void comm_run_scheduled_command(interactive_t* ip) {
  set_eval(max_eval_cost);
  process_user_command(ip);

  /* Has to be cleared if we jumped out of process_user_command() */
  current_interactive = nullptr;
}

// Called upon user, when he's finished negotiations , and ready to logon
void on_user_logon(interactive_t* user) {
  if (conn_closing(user)) {
    return;
  }

  // connect() runs with the connection on the master, which may destruct
  // itself (see below); `user` is still read afterwards.
  InteractiveScope const scope;

  set_command_giver(master_ob);
  master_ob->flags |= O_ONCE_INTERACTIVE;
  master_ob->interactive = user;
  user->phase = ConnPhase::Attached;

  /*
   * The user object has one extra reference. It is asserted that the
   * master_ob is loaded.  Save a pointer to the master ob incase it
   * changes during APPLY_CONNECT.  We want to free the reference on
   * the right copy of the object.
   */
  object_t *master, *ob;
  svalue_t* ret;

  master = master_ob;
  add_ref(master_ob, "new_user");
  push_number(user->local_port);
  set_eval(max_eval_cost);
  ret = safe_apply_master_ob(APPLY_CONNECT, 1);
  /* master_ob->interactive can be zero if the master object self
   destructed in the above (don't ask) */
  set_command_giver(nullptr);
  if (ret == nullptr || ret == (svalue_t*)-1 || ret->type != T_OBJECT || !master_ob->interactive) {
    debug_message("Can not accept connection from %s due to error in connect().\n",
                  sockaddr_to_string(reinterpret_cast<sockaddr*>(&user->addr), user->addrlen));
    if (master_ob->interactive) {
      remove_interactive(master_ob, 0);
    }
    return;
  }
  /*
   * There was an object returned from connect(). Use this as the user
   * object.
   */
  ob = ret->u.ob;
  ob->interactive = master_ob->interactive;
  ob->interactive->ob = ob;
  ob->flags |= O_ONCE_INTERACTIVE;
  /*
   * assume the existance of write_prompt and process_input in user.c
   * until proven wrong (after trying to call them).
   */
  comm_reset_apply_cache(ob->interactive);

  free_object(&master, "new_user");

  master_ob->flags &= ~O_ONCE_INTERACTIVE;
  master_ob->interactive = nullptr;
  add_ref(ob, "new_user");

  // start reverse DNS probing.
  query_name_by_addr(ob);

  set_command_giver(ob);

  set_prompt("> ");

  // A fast client may have answered the initial DO NAWS while ip->ob was
  // still the master object; replay the cached report on the real user.
  if (ob->interactive->naws_w) {
    push_number(ob->interactive->naws_w);
    push_number(ob->interactive->naws_h);
    set_eval(max_eval_cost);
    safe_apply(APPLY_WINDOW_SIZE, ob, 2, ORIGIN_DRIVER);
  }

  // Call logon() on the object.
  std::string const logon_obname = ob->obname ? ob->obname : "<unknown>";
  set_eval(max_eval_cost);
  ret = safe_apply(APPLY_LOGON, ob, 0, ORIGIN_DRIVER);
  if (ret == nullptr) {
    debug_message(
        "new_conn_handler: logon() on object %s has failed, the user is disconnected.\n",
        (!conn_closing(user) && user->ob && user->ob->obname) ? user->ob->obname
                                                              : logon_obname.c_str());
    if (!conn_closing(user)) {
      conn_close(user);
    }
  } else if (!conn_closing(user) && user->ob && (user->ob->flags & O_DESTRUCTED)) {
    // logon() may decide not to allow user connect by destroying objects.
    remove_interactive(user->ob, true);
  }
  // Must run even when `ob` itself self-destructed after `exec()`ing the
  // interactive onto a new user body (as login.lpc does).
  if (!conn_closing(user) && user->ob && !(user->ob->flags & O_DESTRUCTED) && user->transport) {
    user->transport->on_attached();
  }
  if (!conn_closing(user) && user->phase == ConnPhase::Attached) {
    maybe_schedule_user_command(user);
  }
  set_command_giver(nullptr);
}

/*
 * If there is a shadow for this object, then the message should be
 * sent to it. But only if catch_tell() is defined. Beware that one of the
 * shadows may be the originator of the message, which means that we must
 * not send the message to that shadow, or any shadows in the linked list
 * before that shadow.
 *
 * Also note that we don't need to do this in the case of
 * INTERACTIVE_CATCH_TELL, since catch_tell() was already called
 * _instead of_ add_message(), and shadows got their chance then.
 */
#if !defined(NO_SHADOWS)
#define SHADOW_CATCH_MESSAGE
#endif

#ifdef SHADOW_CATCH_MESSAGE
static int shadow_catch_message(object_t* ob, const char* str) {
  if (CONFIG_INT(__RC_INTERACTIVE_CATCH_TELL__)) {
    return 0;
  }
  if (!ob->shadowed) {
    return 0;
  }
  while (ob->shadowed != nullptr && ob->shadowed != current_object) {
    ob = ob->shadowed;
  }
  while (ob->shadowing) {
    copy_and_push_string(str);
    if (apply(APPLY_CATCH_TELL, ob, 1, ORIGIN_DRIVER))
    /* this will work, since we know the */
    /* function is defined */
    {
      return 1;
    }
    ob = ob->shadowing;
  }
  return 0;
}
#endif

/*
 * Send a message to an interactive object. If that object is shadowed,
 * special handling is done.
 */
void add_message(object_t* who, const char* data, int len) {
  /*
   * if who->interactive is not valid, write message on stderr.
   * (maybe)
   */
  if (!who || (who->flags & O_DESTRUCTED) || !who->interactive ||
      conn_closing(who->interactive)) {
    if (CONFIG_INT(__RC_NONINTERACTIVE_STDERR_WRITE__)) {
      putc(']', stderr);
      fwrite(data, len, 1, stderr);
    }
    return;
  }

  if (g_hook_mask & HOOK_MASK_NET_WRITE) {
    if (!hook_dispatch_net_write(who, data, len)) {
      return; /* DECIDE refuse drops the payload */
    }
    /* A handler may have destructed or disconnected `who`. */
    if ((who->flags & O_DESTRUCTED) || !who->interactive ||
        conn_closing(who->interactive)) {
      return;
    }
  }

  inet_packets++;

  auto* ip = who->interactive;
  switch (ip->connection_type) {
    case PORT_TYPE_ASCII:
    case PORT_TYPE_TELNET:
    case PORT_TYPE_WEBSOCKET: {
      // Text connections: charset transcoding, then either through
      // libtelnet (telnet and websocket-telnet subprotocol: IAC escaping,
      // NVT translation, MCCP -- the wire bytes come back via
      // TELNET_EV_SEND -> on_telnet_send() -> transport) or straight to
      // the transport (ascii flavours, no telnet layer).
      auto transdata = u8_convert_encoding(ip->trans, data, len);
      auto result = transdata.empty() ? std::string_view(data, len) : transdata;
      inet_volume += result.size();
      if (ip->telnet != nullptr) {
        telnet_send_text(ip->telnet, result.data(), result.size());
      } else {
        ip->transport->write(result.data(), result.size());
      }
    } break;
    default: {
      // Binary connections (PORT_TYPE_BINARY/MUD): raw bytes.
      inet_volume += len;
      ip->transport->write(data, len);
      break;
    }
  }

  /* AFTER observes the payload once it has been handed to telnet/transport.
   * This is not a socket-completion callback — buffered/async transports may
   * still be draining — but it is past the driver's write handoff. */
  if (g_hook_mask & HOOK_MASK_NET_WRITE) {
    hook_dispatch_net_write_after(who, data, len);
  }

  /* From here on LPC may have run (the AFTER hook, a shadow's catch_tell)
   * and removed the user, freeing ip: re-check before each use. */
#ifdef SHADOW_CATCH_MESSAGE
  /*
   * shadow handling.
   */
  if (shadow_catch_message(who, data)) {
    if (CONFIG_INT(__RC_SNOOP_SHADOWED__) && IP_VALID(ip, who)) {
      handle_snoop(data, len, ip);
    }
    return;
  }
#endif /* NO_SHADOWS */
  if (IP_VALID(ip, who)) {
    handle_snoop(data, len, ip);
  }

  add_message_calls++;
} /* add_message() */

void add_vmessage(object_t* who, const char* format, ...) {
  va_list args, args2;
  va_start(args, format);
  va_copy(args2, args);
  static char buf[LARGEST_PRINTABLE_STRING + 1];
  do {
    auto result = vsnprintf(buf, sizeof(buf), format, args);
    if (result < 0) {
      DEBUG_CHECK(result < 0, "Invalid format string: add_vmessage");
      break;
    }
    if (result <= sizeof(buf)) {
      add_message(who, buf, result);
    } else {
      std::unique_ptr<char[]> const msg(new char[result + 1]);
      result = vsnprintf(msg.get(), result + 1, format, args2);
      if (result < 0) break;
      add_message(who, msg.get(), result);
    }
  } while (false);
  va_end(args2);
  va_end(args);
}

/*
 * Flush outgoing message buffer of current interactive object.
 */
int flush_message(interactive_t* ip) {
  /*
   * if ip is not valid, do nothing.
   */
  if (!ip || !ip->transport) {
    debug(connections, ("flush_message: invalid target!\n"));
    return 0;
  }

  return ip->transport->flush();
}

void flush_message_all() {
  users_foreach([](interactive_t* user) { flush_message(user); });
}

/*
 * Make room in ip->text for at least min_space incoming bytes: compact
 * already-consumed input first and, as a last resort, drop the (overlong)
 * pending command. Returns the usable free space. Shared by every input
 * transport (socket, websocket, WASM JS bridge).
 */
size_t comm_reserve_input_space(interactive_t* ip, size_t min_space) {
  if (ip->text_end < ip->text_start) {
    DEBUG_CHECK(true, "input buffer text_end < text_start\n");
    ip->text_end = ip->text_start;
  }
  size_t text_space = sizeof(ip->text) - ip->text_end;
  if (text_space < min_space) {
    if (ip->text_start >= ip->text_end) {
      ip->text_start = ip->text_end = 0;
      text_space = sizeof(ip->text);
    } else if (ip->text_start > 0) {
      memmove(ip->text, ip->text + ip->text_start, ip->text_end - ip->text_start);
      text_space += ip->text_start;
      ip->text_end -= ip->text_start;
      ip->text_start = 0;
    }
    if (text_space < min_space) {
      ip->input_buf_state = InputBufState::SkippingOverlong;
      ip->iflags &= ~CMD_IN_BUF;
      ip->text_start = ip->text_end = 0;
      text_space = sizeof(ip->text);
    }
  }
  return text_space;
}

static int clean_buf(interactive_t* ip) {
  /*
   * Check overlong-command skip state BEFORE trimming leading NULs or looking for
   * commands so neither SINGLE_CHAR nor split CRLF delivers discarded bytes.
   */
  if (ip->input_buf_state == InputBufState::SkippingTrailLf) {
    if (ip->text_start >= ip->text_end) {
      ip->text_start = ip->text_end = 0;
      return 0;
    }
    if (ip->text[ip->text_start] == '\n') {
      ip->text_start++;
    }
    ip->input_buf_state = InputBufState::Accumulating;
    return clean_buf(ip);
  }

  if (ip->input_buf_state == InputBufState::SkippingOverlong) {
    for (char* p = ip->text + ip->text_start; p < ip->text + ip->text_end; p++) {
      if (*p == '\r' || *p == '\n') {
        char const eol = *p;
        char* next = p + 1;
        if (next < ip->text + ip->text_end) {
          if ((eol == '\r' && *next == '\n') || (eol == '\n' && *next == '\r')) {
            next++;
          }
          ip->text_start = static_cast<int>(next - ip->text);
          ip->input_buf_state = InputBufState::Accumulating;
          return clean_buf(ip);
        }
        ip->text_start = ip->text_end = 0;
        ip->input_buf_state =
            (eol == '\r') ? InputBufState::SkippingTrailLf : InputBufState::Accumulating;
        return 0;
      }
    }
    ip->text_start = ip->text_end = 0;
    return 0;
  }

  /* skip null input */
  while (ip->text_start < ip->text_end && !*(ip->text + ip->text_start)) {
    ip->text_start++;
  }

  /* if we've advanced beyond the end of the buffer, reset it */
  if (ip->text_start >= ip->text_end) {
    ip->text_start = ip->text_end = 0;
  }

  return (ip->text_end > ip->text_start);
}

void comm_text_received(interactive_t* ip, const char* data, size_t len) {
  if (!len) {
    return;
  }
  InteractiveScope const scope;

  comm_reserve_input_space(ip, len);

  on_user_input(ip, data, len);
  if (conn_closing(ip)) {
    return;
  }

  if (cmd_in_buf(ip)) {
    ip->iflags |= CMD_IN_BUF;

    maybe_schedule_user_command(ip);
  }
}

void comm_ascii_received(interactive_t* ip, const char* data, size_t len) {
  if (!len || !ip || conn_closing(ip)) {
    return;
  }
  InteractiveScope const scope;

  size_t off = 0;
  while (off < len) {
    if (conn_closing(ip)) {
      return;
    }
    size_t const space = comm_reserve_input_space(ip, 1);
    size_t const chunk = std::min(len - off, space);
    if (chunk == 0) {
      break;
    }
    memcpy(ip->text + ip->text_end, data + off, chunk);
    ip->text_end += static_cast<int>(chunk);
    off += chunk;

    if (input_buf_skipping(ip)) {
      auto* nl = reinterpret_cast<char*>(
          memchr(ip->text + ip->text_start, '\n', ip->text_end - ip->text_start));
      if (!nl) {
        ip->text_start = ip->text_end = 0;
        continue;
      }
      ip->text_start = static_cast<int>((nl + 1) - ip->text);
      ip->input_buf_state = InputBufState::Accumulating;
      if (ip->text_start == ip->text_end) {
        ip->text_start = ip->text_end = 0;
        continue;
      }
    }

    char* nl;
    while (ip->text_start < ip->text_end &&
           (nl = reinterpret_cast<char*>(
                memchr(ip->text + ip->text_start, '\n', ip->text_end - ip->text_start)))) {
      char* p = ip->text + ip->text_start;
      ip->text_start = static_cast<int>((nl + 1) - ip->text);

      *nl = 0;
      // A '\n' as the very first byte of the line leaves nl == p, so the CR
      // check must stay >= p rather than stepping behind the line start.
      if (nl > p && *(nl - 1) == '\r') {
        *--nl = 0;
      }

      if (ip->ob && !(ip->ob->flags & O_DESTRUCTED)) {
        char* str = new_string(nl - p, "PORT_ASCII");
        memcpy(str, p, nl - p + 1);
        push_malloced_string(str);
        set_eval(max_eval_cost);
        safe_apply(APPLY_PROCESS_INPUT, ip->ob, 1, ORIGIN_DRIVER);
        if (conn_closing(ip)) {
          return;
        }
      }
    }

    if (ip->text_start == ip->text_end) {
      ip->text_start = ip->text_end = 0;
    }
  }
}

void comm_telnet_received(interactive_t* ip, const char* data, size_t len) {
  if (!len) {
    return;
  }
  // Telnet events run applies and hooks, any of which may destruct the user
  // while libtelnet is still parsing this buffer.
  InteractiveScope const scope;

  comm_reserve_input_space(ip, len);

  int const start = ip->text_end;

  // this will read data into ip->text
  telnet_recv(ip->telnet, data, len);
  if (conn_closing(ip)) {
    return;
  }
  // If we read something
  if (ip->text_end > start) {
    /* handle snooping - snooper does not see type-ahead due to
      telnet being in linemode */
    if (!(ip->iflags & NOECHO)) {
      handle_snoop(ip->text + start, ip->text_end - start, ip);
      if (conn_closing(ip)) {
        return; /* receive_snoop() is LPC */
      }
    }

    // search for command.
    if (cmd_in_buf(ip)) {
      ip->iflags |= CMD_IN_BUF;

      maybe_schedule_user_command(ip);
    }
  }
}

// ANSI
static const int ANSI_SUBSTITUTE = 0x20;

// Used by both telnet and ws_ascii, in case of telnet, default is linemode, which means
// client will actually send entire line. In ascii mode, we will get an single char input
// each time.
/*
 * Store one received byte under LINE-mode rules: BS/DEL edit the buffer
 * instead of being stored, and ESC is rewritten when ANSI input is being
 * stripped. Character mode stores every byte raw (the mudlib asked for raw
 * keystrokes); comm_remove_charmode() re-reads such bytes through here.
 * A backspace never erases below `floor`.
 */
static void put_line_mode_byte(interactive_t* ip, unsigned char c, int floor) {
  switch (c) {
    case 0x08:  // BACKSPACE
    case 0x7f:  // DEL
      if (ip->text_end > floor && ip->text[ip->text_end - 1] != '\n' &&
          ip->text[ip->text_end - 1] != '\r') {
        ip->text_end--;
      }
      break;
    case 0x1b:
      // The anti-ANSI-injection rewrite is a line-mode protection.
      if (CONFIG_INT(__RC_NO_ANSI__) && CONFIG_INT(__RC_STRIP_BEFORE_PROCESS_INPUT__)) {
        ip->text[ip->text_end++] = ANSI_SUBSTITUTE;
        break;
      }
      // fallthrough
    default:
      ip->text[ip->text_end++] = c;
      break;
  }
}

void on_user_input(interactive_t* ip, const char* data, size_t len) {
  if (g_hook_mask & HOOK_MASK_NET_READ) {
    object_t* user_ob = !(ip->ob->flags & O_DESTRUCTED) ? ip->ob : nullptr;
    if (!hook_dispatch_net_read(user_ob, data, static_cast<int>(len))) {
      return; /* DECIDE refuse drops the input */
    }
    if (conn_closing(ip)) {
      return; /* the hook removed the user; the caller's scope keeps ip */
    }
  }
  for (size_t i = 0; i < len; i++) {
    if (ip->text_end >= static_cast<int>(sizeof(ip->text)) - 1) {
      // No more space
      break;
    }
    auto c = static_cast<unsigned char>(data[i]);
    if (ip->iflags & SINGLE_CHAR) {
      // Raw: the mudlib asked for keystrokes, and needs BS/DEL and ESC
      // intact (arrow and function keys).
      ip->text[ip->text_end++] = c;
    } else {
      put_line_mode_byte(ip, c, ip->text_start);
    }
  }
}

/*
 * Single-char ("get_char") mode delivers one keystroke per callback.  A
 * keystroke is one byte, except when the buffer starts with a complete,
 * well-formed UTF-8 multi-byte sequence -- that is delivered whole, so LPC
 * receives one valid character instead of 2-4 fragment bytes.  Waiting for
 * the tail of a sequence is safe: the transports u8_sanitize() their input,
 * so a valid prefix is always completed by subsequent bytes.  Malformed
 * bytes are delivered one at a time, never stalled on.
 *
 * Returns the byte count to deliver, or 0 to wait for more input.
 */
static int single_char_bytes(const interactive_t* ip) {
  const auto* p = reinterpret_cast<const unsigned char*>(ip->text) + ip->text_start;
  const int avail = ip->text_end - ip->text_start;
  if (avail <= 0) {
    return 0;
  }
  int len;
  if (p[0] < 0xc2 || p[0] > 0xf4) {
    return 1; /* ASCII, or a byte that can't start a valid sequence */
  } else if (p[0] < 0xe0) {
    len = 2;
  } else if (p[0] < 0xf0) {
    len = 3;
  } else {
    len = 4;
  }
  if (avail < len) {
    /* wait for the rest, unless the buffer can never grow */
    return ip->text_end == sizeof(ip->text) - 1 ? 1 : 0;
  }
  for (int i = 1; i < len; i++) {
    if ((p[i] & 0xc0) != 0x80) {
      return 1; /* malformed: deliver the lead byte alone */
    }
  }
  return len;
}

// Also used by ws_ascii.
int cmd_in_buf(interactive_t* ip) {
  char* p;

  /* do standard input buffer cleanup */
  if (!clean_buf(ip)) {
    return 0;
  }

  /* if we're in single character mode, we've got input once a whole
     keystroke (possibly a multi-byte UTF-8 character) is buffered */
  if (ip->iflags & SINGLE_CHAR) {
    return single_char_bytes(ip) > 0;
  }

  for (p = ip->text + ip->text_start; p < ip->text + ip->text_end; p++) {
    if (*p == '\r' || *p == '\n') {
      return 1;
    }
  }

  /* duh, no command */
  return 0;
}

static char* first_cmd_in_buf(interactive_t* ip) {
  char* p;
  static char tmp[5];

  /* do standard input buffer cleanup */
  if (!clean_buf(ip)) {
    return nullptr;
  }

  p = ip->text + ip->text_start;

  /* if we're in single character mode, deliver one keystroke: control
     bytes (including BS/DEL) verbatim, multi-byte UTF-8 characters whole */
  if (ip->iflags & SINGLE_CHAR) {
    const int len = single_char_bytes(ip);
    if (len == 0) {
      /* incomplete UTF-8 sequence: wait for the rest */
      ip->iflags &= ~CMD_IN_BUF;
      return nullptr;
    }
    memcpy(tmp, p, len);
    tmp[len] = '\0';
    for (int i = 0; i < len; i++) {
      ip->text[ip->text_start++] = 0;
    }
    if (!clean_buf(ip)) {
      ip->iflags &= ~CMD_IN_BUF;
    }
    return tmp;
  }

  /* search for the newline */
  while (ip->text_start < ip->text_end && ip->text[ip->text_start] != '\n' &&
         ip->text[ip->text_start] != '\r') {
    ip->text_start++;
  }

  /* check for "\r\n" or "\n\r" */
  if (ip->text_start + 1 < ip->text_end &&
      ((ip->text[ip->text_start] == '\r' && ip->text[ip->text_start + 1] == '\n') ||
       (ip->text[ip->text_start] == '\n' && ip->text[ip->text_start + 1] == '\r'))) {
    ip->text[ip->text_start++] = 0;
  }

  ip->text[ip->text_start++] = 0;

  if (!cmd_in_buf(ip)) {
    ip->iflags &= ~CMD_IN_BUF;
  }

  return p;
}

/*
 * Return the first command of the next user in sequence that has a complete
 * command in their buffer.  A command is defined to be a single character
 * when SINGLE_CHAR is set, or a newline terminated string otherwise.
 */
static char* get_user_command(interactive_t* ip) {
  char* user_command = nullptr;

  if (!ip || ip->phase != ConnPhase::Attached || !ip->ob || (ip->ob->flags & O_DESTRUCTED)) {
    return nullptr;
  }

  /* if there's a command in the buffer, pull it out! */
  if (ip->iflags & CMD_IN_BUF) {
    user_command = first_cmd_in_buf(ip);
  }

  /* no command found - return NULL */
  if (!user_command) {
    return nullptr;
  }

  /* got a command - return it and set command_giver */
  debug(connections, "get_user_command: user_command = (%s)\n", user_command);
  save_command_giver(ip->ob);

  ip->last_time = get_current_time();
  return user_command;
} /* get_user_command() */

static int escape_command(interactive_t* ip, const char* user_command) {
  if (user_command[0] != '!') {
    return 0;
  }
  if (ip->iflags & NOESC) {
    return 0;
  }
#ifdef OLD_ED
  if (ip->ed_buffer) {
    return 1;
  }
#endif
#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
  DEBUG_CHECK((ip->input_owner != InputOwner::None) != (ip->input_to != nullptr),
              "input_owner out of sync with input_to");
  if (ip->input_owner == InputOwner::InputTo && !(ip->iflags & I_SINGLE_CHAR)) {
    return 1;
  }
#endif
  return 0;
}

void comm_reset_apply_cache(interactive_t* ip) {
  if (ip && !conn_closing(ip)) {
    ip->iflags |= (HAS_PROCESS_INPUT | HAS_WRITE_PROMPT);
  }
}

static void process_input(interactive_t* ip, char* user_command) {
  if (!(ip->iflags & HAS_PROCESS_INPUT)) {
    safe_parse_command(user_command, command_giver);
    return;
  }

  /*
   * send a copy of user input back to user object to provide
   * support for things like command history and mud shell
   * programming languages.
   */
  vm::CallResult r = vm::Call(std::string_view(user_command))
                         .safe_apply(APPLY_PROCESS_INPUT, command_giver, ORIGIN_DRIVER);
  if (!IP_VALID(ip, command_giver)) {
    return;
  }
  if (r.status() == vm::CallResult::kNotFound) {
    ip->iflags &= ~HAS_PROCESS_INPUT;
    safe_parse_command(user_command, command_giver);
    return;
  }
  if (!r.ok()) {
    // process_input() errored (runtime error or exhausted eval budget): keep
    // HAS_PROCESS_INPUT armed and do not bypass the filter via add_action.
    return;
  }

#ifndef NO_ADD_ACTION
  if (r.is(T_STRING)) {
    auto* command = string_copy(r->u.string, "current_command: " __CURRENT_FILE_LINE__);
    DEFER { FREE_MSTR(command); };
    safe_parse_command(command, command_giver);
  } else if (!r.is(T_NUMBER) || !r->u.number) {
    safe_parse_command(user_command, command_giver);
  }
#endif
}

/*
 * This is the user command handler. This function is called when
 * a user command needs to be processed.
 * This function calls get_user_command() to get a user command.
 * One user command is processed per execution of this function.
 */
int process_user_command(interactive_t* ip) {
  char* user_command;

  /*
   * WARNING: get_user_command() sets command_giver via
   * save_command_giver(), but only when the return is non-zero!
   */
  if (!(user_command = get_user_command(ip))) {
    return 0;
  }

  if (ip != command_giver->interactive) {
    DEBUG_FATAL("BUG: process_user_command.");
  }

  current_interactive = command_giver; /* this is yuck phooey, sigh */
  if (ip) {
    clear_notify(ip->ob);
  }

  // FIXME: move this to somewhere else
  update_load_av();

  debug(connections, "process_user_command: command_giver = /%s\n", command_giver->obname);

  if (!ip) {
    goto exit;
  }

  if (ip->iflags & USING_MXP) {
    if (user_command[0] == ' ' && user_command[1] == '[' && user_command[3] == 'z') {
      if (!on_receive_mxp_tag(ip, user_command) || !IP_VALID(ip, command_giver)) {
        goto exit;
      }
    }
  }

  if (escape_command(ip, user_command)) {
    if (ip->iflags & SINGLE_CHAR) {
      /* only 1 char ... switch to line buffer mode */
      comm_escape_charmode(ip);
    } else {
      if (ip->iflags & WAS_SINGLE_CHAR) {
        /* we now have a string ... switch back to char mode */
        comm_resume_charmode(ip);
        if (!IP_VALID(ip, command_giver)) {
          goto exit;
        }
      }

      process_input(ip, user_command + 1);
    }

    goto exit;
  }

#ifdef OLD_ED
  if (ip->ed_buffer) {
    ed_cmd(user_command);
    goto exit;
  }
#endif
#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
  if (call_function_interactive(ip, user_command)) {
    goto exit;
  }
#endif

  process_input(ip, user_command);

exit:
  /*
   * Print a prompt if user is still here.
   */
  if (IP_VALID(ip, command_giver)) {
    DEBUG_CHECK((ip->input_owner != InputOwner::None) != (ip->input_to != nullptr),
                "input_owner out of sync with input_to");
    if (ip->input_owner == InputOwner::None) {
      print_prompt(ip);
    }
  }
  /* write_prompt() is LPC: check again. */
  if (IP_VALID(ip, command_giver)) {
    if (ip->telnet && (ip->iflags & USING_TELNET) && !(ip->iflags & SUPPRESS_GA)) {
      telnet_send_ga(ip->telnet);
    }
    // FIXME: this doesn't belong here, should be moved to event.cc
    maybe_schedule_user_command(ip);
  }

  current_interactive = nullptr;
  restore_command_giver();
  return 1;
}

#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
static void release_input_to_sentence(interactive_t* ip, const char* tag) {
  if (!ip->input_to) {
    ip->input_owner = InputOwner::None;
    return;
  }
  free_object(&ip->input_to->ob, tag);
  free_sentence(ip->input_to);
  if (ip->num_carry > 0) {
    free_some_svalues(ip->carryover, ip->num_carry);
  }
  ip->carryover = nullptr;
  ip->num_carry = 0;
  ip->input_to = nullptr;
  ip->input_owner = InputOwner::None;
}
#endif

/*
 * Remove an interactive user immediately.
 */
void remove_interactive(object_t* ob, int dested) {
  /* don't have to worry about this dangling, since this is the routine
   * that causes this to dangle elsewhere, and we are protected from
   * getting called recursively by ConnPhase::Closing.  safe_apply() should be
   * used here, since once we start this process we can't back out,
   * so jumping out with an error would be bad.
   */
  interactive_t* ip = ob->interactive;

  if (!ip) {
    return;
  }

  if (conn_closing(ip)) {
    if (!dested) {
      debug_message("Double call to remove_interactive()\n");
    }
    return;
  }
  debug(connections, "Closing connection from %s.\n",
        sockaddr_to_string((struct sockaddr*)&ip->addr, ip->addrlen));
  flush_message(ip);
  ip->phase = ConnPhase::Closing;

#ifdef OLD_ED
  if (ip->ed_buffer) {
    save_ed_buffer(ob);
  }
#else
  if (ob->flags & O_IN_EDIT) {
    object_save_ed_buffer(ob);
    ob->flags &= ~O_IN_EDIT;
  }
#endif

  if (!dested) {
    /*
     * auto-notification of net death
     */
    save_command_giver(ob);
    set_eval(max_eval_cost);
    safe_apply(APPLY_NET_DEAD, ob, 0, ORIGIN_DRIVER);
    restore_command_giver();
    /* net_dead() may have exec()'d the connection into a different object
     * (the classic linkdead-ghost idiom). exec() already released `ob`'s
     * interactive reference and moved it (ip->ob, plus a counted ref) to
     * the new body -- the teardown below must release the CURRENT owner's
     * reference, not decrement `ob`'s again (that drained a live object to
     * ref 0: issue #1327's "ref count 0, but not destructed" fatal) nor
     * leave the new body's ->interactive pointing at the freed ip. */
    ob = ip->ob;
  }

#ifndef NO_SNOOP
  comm_detach_snooped(ip);
#endif
  // Tear down the byte transport (socket/TLS buffers, websocket handle,
  // command timer, or the WASM JS bridge).
  if (ip->transport != nullptr) {
    ip->transport->close();
    delete ip->transport;
    ip->transport = nullptr;
  }

  // Free translator
  if (ip->trans != nullptr) {
    ucnv_close(ip->trans);
    ip->trans = nullptr;
  }

  clear_notify(ip->ob);

#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
  release_input_to_sentence(ip, "remove_interactive");
#endif

  user_del(ip);
  ob->interactive = nullptr;
  if (g_interactive_scopes > 0) {
    // Driver code up the C stack may have run the LPC that brought us here
    // and still hold ip -- libtelnet may be in the middle of telnet_recv() on
    // ip->telnet. The outermost InteractiveScope frees what is left;
    // conn_closing(ip) tells that code to stop.
    g_closed_interactives.push_back(ip);
    return;
  }
  free_interactive(ip);
} /* remove_interactive() */

/*
 * The transport's peer went away (EOF, a read error, a protocol violation).
 * Unlike remove_interactive(), which starts from an object, this works in
 * every phase: a PreLogon connection has no object to detach -- ip->ob is
 * the master, which does not point back at ip, so remove_interactive() of
 * it did nothing and the logon later attached a user to a dead transport.
 */
void conn_close(interactive_t* ip) {
  switch (ip->phase) {
    case ConnPhase::Closing:
      return;
    case ConnPhase::PreLogon:
      /* Close the transport now (cancelling any pending logon/command timers), detach
       * from users(), and free via InteractiveScope or immediately; PreLogon
       * held no ref on master_ob. */
      ip->phase = ConnPhase::Closing;
      if (ip->transport != nullptr) {
        ip->transport->close();
        delete ip->transport;
        ip->transport = nullptr;
      }
      user_del(ip);
      ip->ob = nullptr;
      if (g_interactive_scopes > 0) {
        g_closed_interactives.push_back(ip);
      } else {
        free_interactive(ip);
      }
      return;
    case ConnPhase::Attached:
      remove_interactive(ip->ob, 0);
      return;
  }
}

/*
 * The part of remove_interactive() that input processing may still be
 * running on: the telnet handle, the struct, and the connection's reference
 * to its object (ip->ob, kept valid for as long as ip is).
 */
static void free_interactive(interactive_t* ip) {
  if (ip->telnet != nullptr) {
    telnet_free(ip->telnet);
    ip->telnet = nullptr;
  }
  object_t* ob = ip->ob;
  FREE(ip);
  if (ob != nullptr) {
    free_object(&ob, "remove_interactive");
  }
}

InteractiveScope::InteractiveScope() { g_interactive_scopes++; }

InteractiveScope::~InteractiveScope() {
  if (--g_interactive_scopes == 0) {
    for (interactive_t* ip : g_closed_interactives) {
      free_interactive(ip);
    }
    g_closed_interactives.clear();
  }
}

/*
 * Input mode, per connection. Two iflags bits store it; they are never both
 * set:
 *
 *   Line    neither bit         lines are commands (or input_to() input)
 *   Char    SINGLE_CHAR         get_char() pending: each keystroke delivered
 *   Escape  WAS_SINGLE_CHAR     one '!'-escaped line read in line mode, then
 *                               back to Char
 *
 *   Line   --get_char()----------------------> Char    comm_enter_charmode()
 *   Char   --keystroke delivered, no re-arm--> Line    comm_leave_charmode()
 *   Char   --remove_charmode()---------------> Line    comm_remove_charmode()
 *   Escape --remove_charmode()---------------> Line    comm_remove_charmode()
 *   Char   --'!' line-------------------------> Escape  comm_escape_charmode()
 *   Escape --the escaped line read------------> Char    comm_resume_charmode()
 *
 * Every transition is one of these functions, and each leaves CMD_IN_BUF
 * saying whether the buffer holds a command under the NEW mode (a whole
 * line in Line/Escape, a keystroke in Char), scheduling it if so -- the flag
 * is a cache of cmd_in_buf(), and a stale one either loses input until the
 * next packet or runs an empty command.
 */
static void input_mode_check(const interactive_t* ip) {
  DEBUG_CHECK((ip->iflags & (SINGLE_CHAR | WAS_SINGLE_CHAR)) == (SINGLE_CHAR | WAS_SINGLE_CHAR),
              "interactive in both character and escaped-character mode.\n");
}

static void input_mode_rescan(interactive_t* ip) {
  input_mode_check(ip);
  if (cmd_in_buf(ip)) {
    ip->iflags |= CMD_IN_BUF;
    maybe_schedule_user_command(ip);
  } else {
    ip->iflags &= ~CMD_IN_BUF;
  }
}

/* Line -> Char (get_char()). A keystroke already buffered -- typed ahead of
 * the get_char() -- is now a command and is scheduled; it used to wait for
 * the next packet. */
void comm_enter_charmode(interactive_t* ip) {
  ip->iflags |= SINGLE_CHAR;
  set_charmode(ip);
  input_mode_rescan(ip);
}

/* Char -> Line after a get_char() keystroke was delivered and its callback
 * did not ask for another (call_function_interactive() cleared SINGLE_CHAR
 * before the callback, so a get_char() from it re-arms): the partial buffer
 * was collected under character-mode rules and is dropped, and the client is
 * told (set_linemode()), or it goes on sending one keystroke at a time. */
void comm_leave_charmode(interactive_t* ip) {
  input_mode_check(ip);
  ip->text_start = ip->text_end = 0;
  ip->text[0] = '\0';
  ip->input_buf_state = InputBufState::Accumulating;
  ip->iflags &= ~CMD_IN_BUF;
  set_linemode(ip, true);
}

/* Char or Escape -> Line at the mudlib's request (remove_charmode()), at any
 * moment -- from a call_out or a heart_beat, say. From Escape the client is
 * already in line mode and only the pending return to Char is cancelled.
 * From Char nothing was consumed, so what is buffered is type-ahead the user
 * really typed: keep it, re-read under line-mode rules (it was stored raw:
 * BS/DEL unapplied, ESC untouched). The re-read is in place from text_start
 * and a backspace stops there: what lies before it may be the text of a
 * command still being processed (a line-mode command can switch to
 * character mode and back inside its own process_input()). */
void comm_remove_charmode(interactive_t* ip) {
  input_mode_check(ip);
  bool const was_char = ip->iflags & SINGLE_CHAR;
  ip->iflags &= ~(SINGLE_CHAR | WAS_SINGLE_CHAR);
  if (ip->input_owner == InputOwner::GetChar) {
    ip->input_owner = InputOwner::InputTo;
  }
  if (!was_char) {
    return;
  }
  set_linemode(ip, true);
  std::string const raw(ip->text + ip->text_start, ip->text_end - ip->text_start);
  ip->text_end = ip->text_start;
  for (unsigned char const c : raw) {
    if (ip->text_end >= static_cast<int>(sizeof(ip->text)) - 1) {
      break;
    }
    put_line_mode_byte(ip, c, ip->text_start);
  }
  ip->text[ip->text_end] = '\0';
  input_mode_rescan(ip);
}

/* Char -> Escape: a '!' keystroke asks for one line in line mode. */
static void comm_escape_charmode(interactive_t* ip) {
  input_mode_check(ip);
  ip->iflags = (ip->iflags & ~(SINGLE_CHAR | CMD_IN_BUF)) | WAS_SINGLE_CHAR;
  ip->text_start = ip->text_end = 0;
  ip->text[0] = '\0';
  ip->input_buf_state = InputBufState::Accumulating;
  set_linemode(ip, true);
}

/* Escape -> Char: the escaped line has been read. */
static void comm_resume_charmode(interactive_t* ip) {
  input_mode_check(ip);
  ip->iflags = (ip->iflags & ~WAS_SINGLE_CHAR) | SINGLE_CHAR;
  set_charmode(ip, true);
}

int comm_cancel_input_to(interactive_t* ip) {
  if (!ip || conn_closing(ip)) {
    return -2;
  }
#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
  DEBUG_CHECK((ip->input_owner != InputOwner::None) != (ip->input_to != nullptr),
              "input_owner out of sync with input_to");
  if (ip->input_owner == InputOwner::None || !ip->input_to) {
    return -1;
  }
  release_input_to_sentence(ip, "remove_get_char");
  ip->iflags &= ~NOESC;
  if (ip->iflags & NOECHO) {
    ip->iflags &= ~NOECHO;
    set_localecho(ip, true);
  }
  comm_remove_charmode(ip);
  return 1;
#else
  return -1;
#endif
}

#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
static int call_function_interactive(interactive_t* i, char* str) {
  object_t* ob;
  funptr_t* funp;
  const char* function;
  svalue_t* args;
  sentence_t* sent;
  int num_arg;
  int was_single = 0;
  int was_noecho = 0;
  int ret = 0;

  InteractiveScope const scope;

  DEBUG_CHECK((i->input_owner != InputOwner::None) != (i->input_to != nullptr),
              "input_owner out of sync with input_to");
  if (i->input_owner == InputOwner::None || !(sent = i->input_to)) {
    return 0;
  }
  i->iflags &= ~NOESC;

  ob = sent->ob;
  /*
   * Special feature: input_to() has been called to setup a call to a
   * function.
   */
  if (i->iflags & SINGLE_CHAR) {
    /*
     * clear single character mode
     */
    i->iflags &= ~SINGLE_CHAR;
    was_single = 1;
  }
  /* Escape -> Line: the get_char() an escape would return to is consumed
   * here (a line read in Escape -- possible while an OLD_ED session also
   * owns the input -- goes to it whole), so there is nothing to resume. A
   * stale WAS_SINGLE_CHAR used to switch the client to character mode on a
   * later '!' line with no get_char() pending. */
  i->iflags &= ~WAS_SINGLE_CHAR;
  if (i->iflags & NOECHO) {
    was_noecho = 1;
    i->iflags &= ~NOECHO;
  }
  /* Guard against input_to() aimed at a '#'-prefixed __INIT-style apply, which
   * we must never call. This has to be decided BEFORE STACK_INC below: bailing
   * out after the increment would leave an uninitialized svalue on the VM stack
   * (and leak the sentence/object/carryover). Handle it with the same teardown
   * as a self-destructed target. */
  bool bad_init_call = false;
  if (!(sent->flags & V_FUNCTION)) {
    const char* fname = sent->function.s;
    bad_init_call = (fname && fname[0] == APPLY___INIT_SPECIAL_CHAR);
  }

  if ((ob->flags & O_DESTRUCTED) || bad_init_call) {
    /* Sorry, the object has selfdestructed (or the call is disallowed)!
     * Do not touch `ob` after releasing `sent->ob`; fall through to restore
     * charmode/echo directly on the connection `i`. */
    release_input_to_sentence(i, "call_function_interactive");
    ret = 0;
  } else {
    /*
     * We must all references to input_to fields before the call to apply(),
     * because someone might want to set up a new input_to().
     */

    /* we put the function on the stack in case of an error */
    STACK_INC;
    if (sent->flags & V_FUNCTION) {
      function = nullptr;
      sp->type = T_FUNCTION;
      sp->u.fp = funp = sent->function.f;
      funp->hdr.ref++;
    } else {
      function = sent->function.s;
      sp->type = T_STRING;
      sp->subtype = STRING_SHARED;
      sp->u.string = function;
      ref_string(function);
    }

    free_object(&sent->ob, "call_function_interactive");
    free_sentence(sent);

    /*
     * If we have args, we have to copy them, so the svalues on the
     * interactive struct can be FREEd
     */
    num_arg = i->num_carry;
    if (num_arg) {
      args = i->carryover;
      i->num_carry = 0;
      i->carryover = nullptr;
    } else {
      args = nullptr;
    }

    i->input_to = nullptr;
    i->input_owner = InputOwner::None;

    copy_and_push_string(str);
    /*
     * If we have args, we have to push them onto the stack in the order they
     * were in when we got them.  They will be popped off by the called
     * function.
     */
    if (args) {
      transfer_push_some_svalues(args, num_arg);
      FREE(args);
    }
    /* current_object no longer set */
    if (function) {
      (void)safe_apply(function, ob, num_arg + 1, ORIGIN_INTERNAL);
    } else {
      safe_call_function_pointer(funp, num_arg + 1);
    }
    // `i` remains valid until InteractiveScope exits even if the callback
    // destructed its object or exec()'d it to a different body.
    pop_stack(); /* remove `function' from stack */

    ret = 1;
  }

  if (!conn_closing(i)) {
    if (was_single && !(i->iflags & SINGLE_CHAR)) {
      comm_leave_charmode(i);
    }
    if (was_noecho && !(i->iflags & NOECHO)) {
      set_localecho(i, true);
    }
  }
  return ret;
} /* call_function_interactive() */

int set_call(object_t* ob, sentence_t* sent, int flags) {
  if (ob == nullptr || sent == nullptr) {
    return (0);
  }
  auto* ip = ob->interactive;
  if (ip == nullptr || conn_closing(ip)) {
    return (0);
  }
  DEBUG_CHECK((ip->input_owner != InputOwner::None) != (ip->input_to != nullptr),
              "input_owner out of sync with input_to");
  if (ip->input_owner != InputOwner::None || ip->input_to) {
    return (0);
  }
  ip->input_to = sent;
  ip->input_owner = (flags & I_SINGLE_CHAR) ? InputOwner::GetChar : InputOwner::InputTo;
  ip->iflags |= (flags & (I_NOECHO | I_NOESC));
  if (flags & I_NOECHO) {
    set_localecho(ip, false);
  }
  if (flags & I_SINGLE_CHAR) {
    comm_enter_charmode(ip);
  }
  return (1);
} /* set_call() */
#endif

void set_prompt(const char* str) {
  if (command_giver && command_giver->interactive) {
    command_giver->interactive->prompt = str;
  }
} /* set_prompt() */

/*
 * Print the prompt, but only if input_to not is disabled.
 */
static void print_prompt(interactive_t* ip) {
  if (!ip || !ip->ob || !IP_VALID(ip, ip->ob)) {
    return;
  }
  // The prompt is the driver's own follow-up, not part of the command it
  // follows: give it a budget of its own. On what the command left -- none,
  // after "Too long evaluation" (outoftime stays set while that unwinds), or
  // a few microseconds -- write_prompt() dies and the user loses their
  // prompt for good (HAS_WRITE_PROMPT is cleared on failure).
  set_eval(max_eval_cost);
  // With "interactive catch tell" enabled, tell_object() below runs the
  // catch_tell apply, and this driver-initiated path has no surrounding
  // recovery point -- an error() in it (e.g. out of eval cost) used to
  // reach error_handler() with no error context and crash (issue #1047).
  // Contain prompt errors here the same way safe_apply() does.
  error_context_t econ;
  save_context(&econ);
  try {
    /* give user object a chance to write its own prompt */
    if (!(ip->iflags & HAS_WRITE_PROMPT)) {
      tell_object(ip->ob, ip->prompt, strlen(ip->prompt));
    }
#ifdef OLD_ED
    else if (ip->ed_buffer) {
      tell_object(ip->ob, ip->prompt, strlen(ip->prompt));
    }
#endif
    /* write_prompt() is LPC and may remove the user or error. */
    else if (object_t* ob = ip->ob) {
      vm::CallResult r = vm::Call().safe_apply(APPLY_WRITE_PROMPT, ob, ORIGIN_DRIVER);
      if (IP_VALID(ip, ob) && r.status() == vm::CallResult::kNotFound) {
        ip->iflags &= ~HAS_WRITE_PROMPT;
        tell_object(ip->ob, ip->prompt, strlen(ip->prompt));
      }
    }
  } catch (const char*) {
    restore_context(&econ);
  }
  pop_context(&econ);
} /* print_prompt() */

#ifndef NO_SNOOP
static void receive_snoop(const char* buf, int len, object_t* snooper) {
  /* command giver no longer set to snooper */
  if (CONFIG_INT(__RC_RECEIVE_SNOOP__)) {
    char* str;

    str = new_string(len, "receive_snoop");
    memcpy(str, buf, len);
    str[len] = 0;
    push_malloced_string(str);
    set_eval(max_eval_cost);
    safe_apply(APPLY_RECEIVE_SNOOP, snooper, 1, ORIGIN_DRIVER);
  } else {
    /* snoop output is now % in all cases */
    add_message(snooper, "%", 1);
    add_message(snooper, buf, len);
  }
}
#endif

/*
 * Let object 'me' snoop object 'you'. If 'you' is 0, then turn off
 * snooping.
 *
 * This routine is almost identical to the old set_snoop. The main
 * difference is that the routine writes nothing to user directly,
 * all such communication is taken care of by the mudlib. It communicates
 * with master.c in order to find out if the operation is permissble or
 * not. The old routine let everyone snoop anyone. This routine also returns
 * 0 or 1 depending on success.
 */
#ifndef NO_SNOOP
void comm_detach_snooper(object_t* by) {
  if (!by || !(by->flags & O_SNOOP)) {
    return;
  }
  users_foreach([by](interactive_t* user) {
    if (user->snooped_by == by) {
      user->snooped_by = nullptr;
    }
  });
  by->flags &= ~O_SNOOP;
}

void comm_detach_snooped(interactive_t* ip) {
  if (ip && ip->snooped_by) {
    ip->snooped_by->flags &= ~O_SNOOP;
    ip->snooped_by = nullptr;
  }
}

void comm_snoop_on_exec(object_t* to, object_t* from) {
  if (!to || !from || !from->interactive || !from->interactive->snooped_by) {
    return;
  }
  // Moving `from->interactive` onto `to` would make `cur -> ... -> to` a cycle if `to`
  // is an ancestor of `from` in the snoop forest.
  object_t* cur = from->interactive->snooped_by;
  size_t const limit = users().size() + 1;
  size_t steps = 0;
  while (cur && steps++ < limit) {
    if (cur == to) {
      comm_detach_snooped(from->interactive);
      return;
    }
    cur = cur->interactive ? cur->interactive->snooped_by : nullptr;
  }
}

int new_set_snoop(object_t* by, object_t* victim) {
  interactive_t* ip;
  object_t* tmp;

  if (by->flags & O_DESTRUCTED) {
    return 0;
  }
  if (victim && (victim->flags & O_DESTRUCTED)) {
    return 0;
  }

  if (victim) {
    if (!victim->interactive) {
      error("Second argument of snoop() is not interactive!\n");
    }
    ip = victim->interactive;
    if (conn_closing(ip)) {
      return 0;
    }
  } else {
    /*
     * Stop snoop.
     */
    comm_detach_snooper(by);
    return 1;
  }

  /*
   * Protect against snooping loops.
   */
  tmp = by;
  size_t const limit = users().size() + 1;
  size_t steps = 0;
  while (tmp) {
    if (tmp == victim || steps++ >= limit) {
      return 0;
    }

    /* the person snooping us, if any */
    tmp = (tmp->interactive ? tmp->interactive->snooped_by : nullptr);
  }

  /*
   * Terminate previous snoop, if any.
   */
  comm_detach_snooper(by);

  // setup new snoop
  comm_detach_snooped(ip);
  by->flags |= O_SNOOP;
  ip->snooped_by = by;

  return 1;
} /* set_new_snoop() */
#endif

char* query_host_name() {
  static char name[400];

  gethostname(name, sizeof(name));
  name[sizeof(name) - 1] = '\0'; /* Just to make sure */
  return (name);
} /* query_host_name() */

#ifndef NO_SNOOP
object_t* query_snoop(object_t* ob) {
  if (!ob->interactive) {
    return nullptr;
  }
  return ob->interactive->snooped_by;
} /* query_snoop() */

object_t* query_snooping(object_t* ob) {
  if (!(ob->flags & O_SNOOP)) {
    return nullptr;
  }
  for (const auto& user : users()) {
    if (user->snooped_by == ob) {
      return user->ob;
    }
  }
  DEBUG_FATAL("couldn't find snoop target.\n");
  return nullptr;
} /* query_snooping() */
#endif

int query_idle(object_t* ob) {
  if (!ob->interactive) {
    error("query_idle() of non-interactive object.\n");
  }
  return (get_current_time() - ob->interactive->last_time);
} /* query_idle() */

const char* sockaddr_to_string(const sockaddr* addr, socklen_t len) {
  static char result[NI_MAXHOST + NI_MAXSERV];

  char host[NI_MAXHOST], service[NI_MAXSERV];
  int const ret = getnameinfo(addr, len, host, sizeof(host), service, sizeof(service),
                              NI_NUMERICHOST | NI_NUMERICSERV);

  if (ret) {
    debug(sockets, "sockaddr_to_string fail: %s.\n", gai_strerror(ret));
    strcpy(result, "<invalid address>");
    return result;
  }

  snprintf(result, sizeof(result), strchr(host, ':') != nullptr ? "[%s]:%s" : "%s:%s", host,
           service);

  return result;
}

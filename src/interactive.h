#ifndef INTERACITVE_H
#define INTERACITVE_H

#include "net/net_compat.h"

#include "vm/vm.h"  // FIXME: for union string_or_func

#define MAX_TEXT (1 * 1024 * 1024)

#define I_NOECHO 0x1          /* input_to flag */
#define I_NOESC 0x2           /* input_to flag */
#define I_SINGLE_CHAR 0x4     /* get_char */
#define I_WAS_SINGLE_CHAR 0x8 /* was get_char */
#define SB_SIZE (NSLC * 3 + 3)

/* The I_* flags are input_to flags */
#define NOECHO I_NOECHO           /* don't echo lines */
#define NOESC I_NOESC             /* don't allow shell out */
#define SINGLE_CHAR I_SINGLE_CHAR /* get_char */
#define WAS_SINGLE_CHAR I_WAS_SINGLE_CHAR
#define HAS_PROCESS_INPUT 0x0010 /* interactive object has process_input()  */
#define HAS_WRITE_PROMPT 0x0020  /* interactive object has write_prompt()   */
/* 0x0040 was CLOSING, now ConnPhase::Closing. */
#define CMD_IN_BUF 0x0080        /* there is a full command in input buffer */
/* 0x0100 was NET_DEAD: every transport set it just before closing the
 * connection, so it only ever repeated CLOSING. Now ConnPhase::Closing. */
#define NOTIFY_FAIL_FUNC 0x0200 /* default_err_mesg is a function pointer  */
#define USING_TELNET 0x0400   /* they're using telnet, or something that understands telnet codes */
/* 0x0800 was SKIP_COMMAND, now interactive_t::input_buf_state. */
#define SUPPRESS_GA 0x1000    /* suppress go ahead                       */
#define USING_LINEMODE 0x2000 /* we've negotiated linemode               */
#define USING_MXP 0x4000      /* we've negotiated mxp */
#define USING_ZMP 0x8000      /* we've negotiated zmp */
#define USING_GMCP 0x10000    /* we've negotiated gmcp */
/* 0x20000 was HANDSHAKE_COMPLETE (vestigial websocket flag). */
#define USING_COMPRESS 0x40000     /* we've negotiated compress */
#define USING_MSP 0x80000          /* we've negotiated msp */
#define USING_MSDP 0x100000        /* we've negotiated msdp */

// from ICU
/*
 * A connection's lifecycle (interactive_t::phase):
 *
 *   PreLogon --on_user_logon()--> Attached --close--> Closing --> freed
 *      |                                                ^
 *      +------------- closed before its logon ----------+
 *
 * PreLogon: accepted, logon pending (on_user_logon() runs from a deferred
 *   event). No object knows of the connection yet: ip->ob is the master,
 *   which does not point back at ip, and ip holds no reference to it.
 * Attached: ob->interactive == ip (from connect() onward; exec() moves it).
 * Closing: torn down or being torn down; nothing may use the transport.
 *
 * A transport that sees its peer go away calls conn_close(), which handles
 * both open phases. Code that ran LPC while holding ip checks
 * conn_closing(ip) before touching it again (see InteractiveScope, comm.h).
 */
enum class ConnPhase : unsigned char { PreLogon = 0, Attached, Closing };

enum class InputOwner : unsigned char { None = 0, InputTo, GetChar };

enum class InputBufState : unsigned char { Accumulating = 0, SkippingOverlong, SkippingTrailLf };

enum class TlsState : unsigned char { Plain = 0, Accepting, Open, Failed };

enum class LinemodeState : unsigned char {
  Unsupported = 0,
  Active,
  SuspendedForChar,  // DONT LINEMODE sent, waiting for WONT
  ResumeQueued,      // want line mode, but DO must wait until that WONT
  Resuming           // DO LINEMODE sent, waiting for WILL
};

enum class TelnetCompressState : unsigned char { Off = 0, Starting, Active, PeerOnly, Failed };

struct UConverter;

// net/transport.h
class Transport;

struct interactive_t {
  struct object_t* ob; /* points to the associated object         */
#if defined(F_INPUT_TO) || defined(F_GET_CHAR)
  struct sentence_t* input_to; /* to be called with next input line       */
  struct svalue_t* carryover;  /* points to args for input_to             */
  int num_carry;               /* number of args for input_to             */
#endif
  int connection_type;          /* the type of connection this is          */
  int fd;                       /* file descriptor for interactive object  */
  struct sockaddr_storage addr; /* socket address of interactive object    */
  ev_socklen_t addrlen;
  int local_port;      /* which of our ports they connected to    */
  int external_port;   /* external port index for connection      */
  const char* prompt;  /* prompt string for interactive object    */
  char text[MAX_TEXT]; /* input buffer for interactive object     */
  int text_end;        /* first free char in buffer               */
  int text_start;      /* where we are up to in user command buffer */
  time_t last_time;    /* time of last command executed           */
#ifndef NO_SNOOP
  struct object_t* snooped_by;
#endif
#ifndef NO_ADD_ACTION
  /* this or What ? is printed when error    */
  union string_or_func default_err_message;
#endif
  int trace_level;          /* debug flags -- 0 means no debugging     */
  const char* trace_prefix; /* trace only object which has this as name  */
#ifdef OLD_ED
  struct ed_buffer_s* ed_buffer; /* local ed                        */
#endif
  unsigned int iflags; /* interactive flags */
  ConnPhase phase;     /* see ConnPhase */
  InputOwner input_owner;
  InputBufState input_buf_state;
  TlsState tls_state;
  LinemodeState linemode_state;
  TelnetCompressState compress_state;

  // The byte transport that connects this user to its peer (socket,
  // websocket, or the WASM JS bridge). Owned by this struct; torn down in
  // remove_interactive().
  Transport* transport;

  // iconv handle
  UConverter* trans;

  // libtelnet handle
  struct telnet_t* telnet;

  // Incomplete trailing UTF-8 sequence held back from the last input chunk
  // (a multi-byte character split across TCP segments), prepended to the
  // next chunk before sanitizing.  See on_telnet_data().
  char u8_carry[4];
  int u8_carry_len;

  // Last NAWS report (0 = none yet).  The window_size apply is replayed
  // from this on logon, because fast clients answer the initial DO NAWS
  // while ip->ob is still the master object.
  int naws_w;
  int naws_h;

  // --- native-transport private state (TRANSITIONAL) ---
  // Owned and touched only by the Transport implementations in
  // net/transport_libevent.cc (and net/websocket.cc); always null on
  // targets without those transports. Shared code must go through
  // `transport` instead of these. Moving them into the Transport
  // subclasses is on the roadmap (src/wasm/README.md 5).

  // libevent event handle.
  struct bufferevent* ev_buffer;
  struct event* ev_command;

  // libwebsocket handle
  struct lws* lws;

  // TLS context
  SSL* ssl;
};

inline bool conn_closing(const interactive_t* ip) { return ip->phase == ConnPhase::Closing; }
inline bool input_buf_skipping(const interactive_t* ip) {
  return ip->input_buf_state != InputBufState::Accumulating;
}

#endif /* INTERACTIVE_H */

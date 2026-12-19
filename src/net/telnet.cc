#include "base/std.h"

#include "net/telnet.h"
#include "net/sys_telnet.h"  // our own version of telnet header.
#include "net/msp.h"

#include <map>
#include <string>
#include <vector>
#include <unicode/ucnv.h>

#include "comm.h"
#include "interactive.h"
#include "net/transport.h"
#include "packages/core/mssp.h"
#include "thirdparty/libtelnet/libtelnet.h"  // for telnet_t, telnet_event_t*
#include "vm/internal/hooks.h"
#include "vm/vm.h"
#include "vm/internal/base/vm_stack.h"

/* Human-readable TELOPT name for net:telnet hooks; nullptr → numeric. */
static const char* hook_telopt_name(unsigned char opt) {
  switch (opt) {
    case TELNET_TELOPT_BINARY:
      return "BINARY";
    case TELNET_TELOPT_ECHO:
      return "ECHO";
    case TELNET_TELOPT_SGA:
      return "SGA";
    case TELNET_TELOPT_TM:
      return "TM";
    case TELNET_TELOPT_TTYPE:
      return "TTYPE";
    case TELNET_TELOPT_NAWS:
      return "NAWS";
    case TELNET_TELOPT_LINEMODE:
      return "LINEMODE";
    case TELNET_TELOPT_NEW_ENVIRON:
      return "NEW_ENVIRON";
    case TELNET_TELOPT_COMPRESS2:
      return "COMPRESS2";
    case TELNET_TELOPT_ZMP:
      return "ZMP";
    case TELNET_TELOPT_MSSP:
      return "MSSP";
    case TELNET_TELOPT_GMCP:
      return "GMCP";
    case TELNET_TELOPT_CHARSET:
      return "CHARSET";
    case TELNET_TELOPT_MSP:
      return "MSP";
    case TELNET_TELOPT_MSDP:
      return "MSDP";
    default:
      return nullptr;
  }
}

static void format_telopt_option(unsigned char opt, char* buf, size_t buflen) {
  const char* name = hook_telopt_name(opt);
  if (name) {
    snprintf(buf, buflen, "%s", name);
  } else {
    snprintf(buf, buflen, "%u", static_cast<unsigned>(opt));
  }
}

static const telnet_telopt_t my_telopts[] = {{TELNET_TELOPT_TM, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_SGA, TELNET_WONT, TELNET_DO},
                                             {TELNET_TELOPT_NAWS, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_LINEMODE, TELNET_WONT, TELNET_DO},
                                             {TELNET_TELOPT_ECHO, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_TTYPE, TELNET_WONT, TELNET_DO},
                                             {TELNET_TELOPT_NEW_ENVIRON, TELNET_WONT, TELNET_DO},
                                             {TELNET_TELOPT_COMPRESS2, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_ZMP, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_MSSP, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_GMCP, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_CHARSET, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_MSP, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_MXP, TELNET_WONT, TELNET_DO},
                                             {TELNET_TELOPT_BINARY, TELNET_WILL, TELNET_DO},
                                             {TELNET_TELOPT_MSDP, TELNET_WILL, TELNET_DO},
                                             {-1, 0, 0}};

// Websocket connections: same table, but refuse MCCP (COMPRESS2). The
// websocket layer has its own compression (permessage-deflate), so MCCP would
// only re-wrap the stream in a second deflate and hide the telnet framing
// from the ws message-boundary logic.
static const telnet_telopt_t my_telopts_ws[] = {{TELNET_TELOPT_TM, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_SGA, TELNET_WONT, TELNET_DO},
                                                {TELNET_TELOPT_NAWS, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_LINEMODE, TELNET_WONT, TELNET_DO},
                                                {TELNET_TELOPT_ECHO, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_TTYPE, TELNET_WONT, TELNET_DO},
                                                {TELNET_TELOPT_NEW_ENVIRON, TELNET_WONT, TELNET_DO},
                                                {TELNET_TELOPT_COMPRESS2, TELNET_WONT, TELNET_DONT},
                                                {TELNET_TELOPT_ZMP, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_MSSP, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_GMCP, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_CHARSET, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_MSP, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_MXP, TELNET_WONT, TELNET_DO},
                                                {TELNET_TELOPT_BINARY, TELNET_WILL, TELNET_DO},
                                                {TELNET_TELOPT_MSDP, TELNET_WILL, TELNET_DO},
                                                {-1, 0, 0}};

// Telnet event handler
static void telnet_event_handler(telnet_t* /*telnet*/, telnet_event_t* /*ev*/, void* /*user_data*/);

// The option table libtelnet answers a peer's DO/WILL from. It must agree with
// the config: an option the config disables (`enable gmcp : 0` ...) is
// listed WONT/DONT, so libtelnet refuses it itself. libtelnet keeps the table
// pointer for the connection's life, so each config combination's table is
// built once and kept.
static const telnet_telopt_t* telopts_for(bool self_compressing) {
  struct Gate {
    unsigned char opt;
    int rc;
    bool us_side;
  };
  static const Gate gates[] = {{TELNET_TELOPT_GMCP, __RC_ENABLE_GMCP__, true},
                               {TELNET_TELOPT_MSDP, __RC_ENABLE_MSDP__, true},
                               {TELNET_TELOPT_MSSP, __RC_ENABLE_MSSP__, true},
                               {TELNET_TELOPT_ZMP, __RC_ENABLE_ZMP__, true},
                               {TELNET_TELOPT_MSP, __RC_ENABLE_MSP__, true},
                               {TELNET_TELOPT_MXP, __RC_ENABLE_MXP__, false}};
  unsigned key = self_compressing ? 1U : 0U;
  for (size_t i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
    if (CONFIG_INT(gates[i].rc)) {
      key |= 2U << i;
    }
  }
  static std::map<unsigned, std::vector<telnet_telopt_t>> tables;
  auto it = tables.find(key);
  if (it == tables.end()) {
    std::vector<telnet_telopt_t> table;
    for (const telnet_telopt_t* t = self_compressing ? my_telopts_ws : my_telopts;
         t->telopt != -1; t++) {
      telnet_telopt_t entry = *t;
      for (size_t i = 0; i < sizeof(gates) / sizeof(gates[0]); i++) {
        if (entry.telopt == gates[i].opt && !(key & (2U << i))) {
          if (gates[i].us_side) {
            entry.us = TELNET_WONT;
          } else {
            entry.him = TELNET_DONT;
          }
        }
      }
      table.push_back(entry);
    }
    table.push_back({-1, 0, 0});
    it = tables.emplace(key, std::move(table)).first;
  }
  return it->second.data();
}

struct telnet_t* net_telnet_init(interactive_t* user) {
  // Self-compressing transports (websockets) get the table that refuses
  // MCCP; see Transport::compresses_stream().
  return telnet_init(telopts_for(user->transport->compresses_stream()), telnet_event_handler, 0,
                     user);
}

static inline void on_telnet_data(const char* buffer, unsigned long size, interactive_t* ip) {
  char* transdata = const_cast<char*>(buffer);
  auto translen = size;

  // Handle charset transcoding
  if (ip->trans) {
    UErrorCode error_code = U_ZERO_ERROR;
    translen = ucnv_toAlgorithmic(UConverterType::UCNV_UTF8, ip->trans, nullptr, 0, buffer, size,
                                  &error_code);
    if (error_code == U_BUFFER_OVERFLOW_ERROR) {
      error_code = U_ZERO_ERROR;
      transdata = (char*)DMALLOC(translen, TAG_TEMPORARY, "on_telnet_data: transcoding");
      auto written = ucnv_toAlgorithmic(UConverterType::UCNV_UTF8, ip->trans, transdata, translen,
                                        buffer, size, &error_code);
      DEBUG_CHECK(written != translen, "Bug: translation buffer size calculation error");
      if (U_FAILURE(error_code)) {
        debug_message("add_message: Translation failed!");
        transdata = const_cast<char*>(buffer);
        translen = size;
      };
    }
  }

  // A multi-byte character split across TCP segments must not be sanitized
  // into U+FFFD: hold the incomplete tail back until the rest arrives.
  std::string data;
  data.reserve(ip->u8_carry_len + translen);
  data.append(ip->u8_carry, ip->u8_carry_len);
  ip->u8_carry_len = 0;
  data.append(transdata, translen);
  if (const auto tail = u8_incomplete_tail(data)) {
    memcpy(ip->u8_carry, data.data() + data.size() - tail, tail);
    ip->u8_carry_len = static_cast<int>(tail);
    data.resize(data.size() - tail);
  }

  auto sanitized = u8_sanitize(data);
  on_user_input(ip, sanitized.c_str(), sanitized.length());

  if (transdata != buffer) {
    FREE(transdata);
  }
}

static inline void on_telnet_send(const char* buffer, unsigned long size, interactive_t* ip) {
  // This is libtelnet's final wire output: IAC-escaped, NVT-translated and,
  // once COMPRESS2 has been negotiated, a deflate stream. It must reach the
  // socket byte-for-byte — no charset transcoding here (game text is already
  // transcoded in add_message() before it enters libtelnet; transcoding again
  // would corrupt protocol bytes and any MCCP-compressed data).
  ip->transport->write(buffer, size);
}

static inline void on_telnet_iac(unsigned char cmd, interactive_t* ip) {
  switch (cmd) {
    case TELNET_BREAK: {
      const char response = 28;
      telnet_send(ip->telnet, &response, sizeof(response));
      telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_TM);
      break;
    }
    case TELNET_IP: { /* interrupt process */
      const char response = 127;
      telnet_send(ip->telnet, &response, sizeof(response));
      telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_TM);
      break;
    }
    case TELNET_AYT: { /* are you there?  you bet */
      const char response[] = {'\n', '[', '-', 'Y', 'e', 's', '-', ']', ' ', '\n'};
      telnet_send(ip->telnet, response, sizeof(response));
      break;
    }
    case TELNET_AO: { /* abort output */
      flush_message(ip);
      // Driver use to send response as OOB, but bufferevent doesn't support it.
      // We just send it non-OOB-ly. It's not like it matters to anyone anymore anyway.
      telnet_iac(ip->telnet, TELNET_DM);
      break;
    }
    default:
      debug(telnet, "on_telnet_iac: unsupported cmd %d.\n", cmd);
      break;
  }
  flush_message(ip);
}

static inline void on_telnet_will(unsigned char cmd, interactive_t* ip) {
  switch (cmd) {
    case TELNET_TELOPT_LINEMODE: {
      if (ip->iflags & SINGLE_CHAR) {
        ip->linemode_state = LinemodeState::SuspendedForChar;
        ip->iflags &= ~USING_LINEMODE;
        telnet_negotiate(ip->telnet, TELNET_DONT, TELNET_TELOPT_LINEMODE);
      } else {
        bool const first_enable = (ip->linemode_state == LinemodeState::Unsupported);
        ip->linemode_state = LinemodeState::Active;
        ip->iflags |= USING_LINEMODE;
        const unsigned char sb_mode[] = {LM_MODE, MODE_EDIT | MODE_TRAPSIG};
        telnet_subnegotiation(ip->telnet, TELNET_TELOPT_LINEMODE,
                              reinterpret_cast<const char*>(sb_mode), sizeof(sb_mode));
        if (first_enable) {
          telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_SGA);
        }
      }
      break;
    }
    case TELNET_TELOPT_ECHO:
    case TELNET_TELOPT_NAWS:
    case TELNET_TELOPT_SGA:
      /* do nothing */
      break;
    case TELNET_TELOPT_TTYPE: {
      telnet_ttype_send(ip->telnet);
      break;
    }
    case TELNET_TELOPT_NEW_ENVIRON: {
      char buf[] = {TELNET_ENVIRON_SEND};
      telnet_subnegotiation(ip->telnet, TELNET_TELOPT_NEW_ENVIRON, buf, sizeof(buf));
      break;
    }
    case TELNET_TELOPT_MXP:
      if (CONFIG_INT(__RC_ENABLE_MXP__)) {
        on_telnet_will_mxp(ip);
      } else {
        telnet_negotiate(ip->telnet, TELNET_DONT, TELNET_TELOPT_MXP);
      }
      break;
    default:
      debug(telnet, "on_telnet_will: unimplemented command %d.\n", cmd);
      break;
  }
  flush_message(ip);
}

static inline void on_telnet_wont(unsigned char cmd, interactive_t* ip) {
  switch (cmd) {
    case TELNET_TELOPT_ECHO:
      // do nothing.
      break;
    case TELNET_TELOPT_LINEMODE:
      if (ip->linemode_state == LinemodeState::ResumeQueued) {
        // DONT is acked and Q_HIM is Q_NO, so DO is actually sent. Sending it
        // earlier only queues Q_WANTNO_OP; libtelnet then emits EV_DO on this
        // WONT without putting DO on the wire, and the client stays in char
        // mode. That happens whenever get_char() returns before the WONT
        // (typeahead, or remove_charmode in the same turn).
        ip->iflags &= ~USING_LINEMODE;
        ip->linemode_state = LinemodeState::Resuming;
        telnet_negotiate(ip->telnet, TELNET_DO, TELNET_TELOPT_LINEMODE);
        flush_message(ip);
      } else if (ip->linemode_state == LinemodeState::SuspendedForChar) {
        // Expected peer ack for our DONT LINEMODE while get_char() is active;
        // remember peer LINEMODE support so set_linemode() can re-negotiate it.
        ip->iflags &= ~USING_LINEMODE;
      } else {
        ip->linemode_state = LinemodeState::Unsupported;
        ip->iflags &= ~USING_LINEMODE;
      }
      break;
    case TELNET_TELOPT_MXP:
      // The client turned MXP off (or refused it): stop treating it as on.
      ip->iflags &= ~USING_MXP;
      break;
    default:
      debug(telnet, "on_telnet_wont: unimplemented command %d.\n", cmd);
      break;
  }
}

static inline void on_telnet_do(unsigned char cmd, interactive_t* ip) {
  switch (cmd) {
    case TELNET_TELOPT_BINARY:
      telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_BINARY);
      break;
    case TELNET_TELOPT_CHARSET:
      on_telnet_do_charset(ip->telnet);
      break;
    case TELNET_TELOPT_LINEMODE:
      break;
    case TELNET_TELOPT_TM:
      telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_TM);
      break;
    case TELNET_TELOPT_ECHO:
      /* do nothing, but don't send a wont response */
      break;
    case TELNET_TELOPT_SGA:
      if (ip->linemode_state == LinemodeState::Active) {
        ip->iflags |= SUPPRESS_GA;
      } else if (!(ip->iflags & SINGLE_CHAR)) {
        telnet_negotiate(ip->telnet, TELNET_WONT, TELNET_TELOPT_SGA);
      }
      break;
    case TELNET_TELOPT_GMCP:
      if (!CONFIG_INT(__RC_ENABLE_GMCP__)) {
        // Disabled: libtelnet already refused this DO (telopts_for()), so it
        // is not reached; never enable the option regardless.
        break;
      }
      on_telnet_do_gmcp(ip);
      break;
    case TELNET_TELOPT_MSDP:
      if (!CONFIG_INT(__RC_ENABLE_MSDP__)) {
        // Disabled: libtelnet already refused this DO (telopts_for()), so it
        // is not reached; never enable the option regardless.
        break;
      }
      on_telnet_do_msdp(ip);
      break;
    case TELNET_TELOPT_MSSP:
      if (!CONFIG_INT(__RC_ENABLE_MSSP__)) {
        // Disabled: libtelnet already refused this DO (telopts_for()), so it
        // is not reached; never enable the option regardless.
        break;
      }
      on_telnet_do_mssp(ip);
      break;
    case TELNET_TELOPT_ZMP:
      if (!CONFIG_INT(__RC_ENABLE_ZMP__)) {
        break;  // see GMCP above
      }
      ip->iflags |= USING_ZMP;
      break;
    case TELNET_TELOPT_COMPRESS2:
      if (ip->transport->compresses_stream()) {
        break;
      }
      if (ip->compress_state == TelnetCompressState::Off) {
        ip->compress_state = TelnetCompressState::Starting;
        telnet_begin_compress2(ip->telnet);
        if (ip->compress_state != TelnetCompressState::Active) {
          ip->compress_state = TelnetCompressState::Failed;
        }
      } else {
        telnet_negotiate(ip->telnet, TELNET_WONT, TELNET_TELOPT_COMPRESS2);
      }
      break;
    case TELNET_TELOPT_MSP:
      if (!CONFIG_INT(__RC_ENABLE_MSP__)) {
        break;
      }
      on_telnet_do_msp(ip);
      break;
    default:
      debug(telnet, "on_telnet_do: unimplemented code: %d.\n", cmd);
      telnet_negotiate(ip->telnet, TELNET_WONT, cmd);
      break;
  }
  flush_message(ip);
}

static inline void on_telnet_dont(unsigned char cmd, interactive_t* ip) {
  switch (cmd) {
    case TELNET_TELOPT_ECHO:
      /* do nothing */
      break;
    case TELNET_TELOPT_SGA:
      ip->iflags &= ~SUPPRESS_GA;
      break;
    case TELNET_TELOPT_COMPRESS2:
      if (ip->compress_state == TelnetCompressState::Active) {
        ip->compress_state = TelnetCompressState::Failed;
      }
      break;
    case TELNET_TELOPT_MSP:
      on_telnet_dont_msp(ip);
      break;
    // The client turned an option off: libtelnet has answered WONT and its
    // own state says off, so the driver's must too -- or has_gmcp() & co.
    // keep reporting it and send_gmcp() keeps sending into a refused option.
    case TELNET_TELOPT_GMCP:
      ip->iflags &= ~USING_GMCP;
      break;
    case TELNET_TELOPT_MSDP:
      ip->iflags &= ~USING_MSDP;
      break;
    case TELNET_TELOPT_ZMP:
      ip->iflags &= ~USING_ZMP;
      break;
    default:
      debug(telnet, "on_telnet_dont: unimplemented code: %d.\n", cmd);
      break;
  }
}

static inline void on_telnet_subnegotiation(unsigned char cmd, const char* buf, unsigned long size,
                                            interactive_t* ip) {
  // NOTE: I received bug report that with following data sequences:
  // 000000 ff fc 22 ff fa 22 ff f0 ff ff fc 03 ff fc 18 ff
  // 000010 fc 1f ff fc 27 ff fe 56 ff fc 5b ff fe 46 ff fe
  // 000020 5d ff fe c9
  // 000024
  // Which translate into WONT LINEMODE, an empty SB LINEMODE (weird), (ff ff fc 03) some lingering
  // data, and other DOs and DONTs. It is suspected that this is sent by a broken client.
  // This causes crash for the driver since "buf" will be empty, which it should never do for SB
  // LINEMODE.
  //
  // Data shows that multiple crash all caused by conns from 208.100.* ip address, which is a huge
  // IP space of hosting company, some google search suggest it maybe doing port scanning or
  // attacking.
  //
  // There might be a issue in their client code which caused this problem.
  //
  // Nonetheless, checking buf and size here will be good safeguard for similar problems.
  if (buf == nullptr || size == 0) {
    return;
  }

  switch (cmd) {
    case TELNET_TELOPT_COMPRESS2:
    case TELNET_TELOPT_ZMP:
    case TELNET_TELOPT_TTYPE:
    case TELNET_TELOPT_ENVIRON:
    case TELNET_TELOPT_NEW_ENVIRON:
    case TELNET_TELOPT_MSSP:
      // These are handled by the libtelnet. We just need to handle the rest.
      break;
    case TELNET_TELOPT_LINEMODE: {
      // The example at the end of RFC1184 is very useful to understand
      // how this works.
      // Basically, we force client to use MODE_EDIT | MODE_TRAPSIG
      // and we ignore SLC settings.
      auto action = static_cast<unsigned char>(buf[0]);
      switch (action) {
        case LM_MODE:
          /* Don't do anything with an ACK */
          // A LINEMODE MODE/DO/WILL sub-option carries a second byte; guard it
          // since only size >= 1 (buf[0]) is guaranteed above -- a client can
          // send a 1-byte sub-negotiation and make buf[1] an out-of-bounds
          // read (reflected back to the client in the DO/WILL cases).
          if (size < 2) {
            break;
          }
          if (!(buf[1] & MODE_ACK)) {
            /* Accept only EDIT and TRAPSIG && force them too */
            const unsigned char sb_ack[] = {LM_MODE, MODE_EDIT | MODE_TRAPSIG | MODE_ACK};
            telnet_subnegotiation(ip->telnet, TELNET_TELOPT_LINEMODE,
                                  reinterpret_cast<const char*>(sb_ack), sizeof(sb_ack));
          }
          break;
        case LM_SLC: {
          /* Seriously, no one cares special chars these days,
           * we just ignore it. */
          break;
        }
        /* refuse FORWARDMASK */
        case TELNET_DO: {
          if (size < 2) {
            break;
          }
          const unsigned char sb_wont[] = {WONT, static_cast<unsigned char>(buf[1])};
          telnet_subnegotiation(ip->telnet, TELNET_TELOPT_LINEMODE,
                                reinterpret_cast<const char*>(sb_wont), sizeof(sb_wont));
          break;
        }
        case TELNET_WILL: {
          if (size < 2) {
            break;
          }
          const unsigned char sb_dont[] = {DONT, static_cast<unsigned char>(buf[1])};
          telnet_subnegotiation(ip->telnet, TELNET_TELOPT_LINEMODE,
                                reinterpret_cast<const char*>(sb_dont), sizeof(sb_dont));
          break;
        }
        default:
          break;
      }
      break;
    }
    case TELNET_TELOPT_NAWS: {
      if (size >= 4) {
        const int w = (static_cast<unsigned char>(buf[0]) << 8) | static_cast<unsigned char>(buf[1]);
        const int h = (static_cast<unsigned char>(buf[2]) << 8) | static_cast<unsigned char>(buf[3]);
        // Cache: fast clients answer the initial DO NAWS while ip->ob is
        // still the master object; on_user_logon() replays the apply on
        // the real user object (comm.cc).
        ip->naws_w = w;
        ip->naws_h = h;
        push_number(w);
        push_number(h);
        set_eval(max_eval_cost);
        safe_apply(APPLY_WINDOW_SIZE, ip->ob, 2, ORIGIN_DRIVER);
      }
      break;
    }
    case TELNET_TELOPT_GMCP: {
      if (!CONFIG_INT(__RC_ENABLE_GMCP__) || !(ip->iflags & USING_GMCP)) {
        break;
      }
      // We need to make sure the string will be NULL-termed.
      char* str = new_string(size, "telnet gmcp");
      if (size > 0 && buf) {
        memcpy(str, buf, size);
      }
      str[size] = '\0';

      push_malloced_string(str);
      set_eval(max_eval_cost);
      safe_apply(APPLY_GMCP, ip->ob, 1, ORIGIN_DRIVER);
      break;
    }
    case TELNET_TELOPT_MSDP: {
      if (!CONFIG_INT(__RC_ENABLE_MSDP__) || !(ip->iflags & USING_MSDP)) {
        break;
      }
      // We need to make sure the string will be NULL-termed.
      char* str = new_string(size, "telnet msdp");
      if (size > 0 && buf) {
        memcpy(str, buf, size);
      }
      str[size] = '\0';

      push_malloced_string(str);
      set_eval(max_eval_cost);
      safe_apply(APPLY_MSDP, ip->ob, 1, ORIGIN_DRIVER);
      break;
    }
    default: {
      // translate NUL to 'I', apparently
      char* str = new_string(size, "telnet suboption");
      str[size] = '\0';
      for (int i = 0; i < size; i++) {
        str[i] = (buf[i] ? buf[i] : 'I');
      }
      push_malloced_string(str);
      set_eval(max_eval_cost);
      safe_apply(APPLY_TELNET_SUBOPTION, ip->ob, 1, ORIGIN_DRIVER);
      break;
    }
  }
  flush_message(ip);
}

static inline void on_telnet_environ(const struct telnet_environ_t* values, unsigned long size,
                                     interactive_t* ip) {
  for (int i = 0; i < size; i++) {
    if (conn_closing(ip)) {
      return; /* an earlier receive_environ() removed the user */
    }
    if (values[i].var == nullptr || values[i].value == nullptr) {
      continue;
    }
    auto sanitized_var = u8_sanitize(values[i].var);
    copy_and_push_string(sanitized_var.c_str());

    auto sanitized_value = u8_sanitize(values[i].value);
    copy_and_push_string(sanitized_value.c_str());

    set_eval(max_eval_cost);
    safe_apply(APPLY_RECEIVE_ENVIRON, ip->ob, 2, ORIGIN_DRIVER);
  }
}

static inline void on_telnet_ttype(const char* name, interactive_t* ip) {
  copy_and_push_string(name);
  set_eval(max_eval_cost);
  safe_apply(APPLY_TERMINAL_TYPE, ip->ob, 1, ORIGIN_DRIVER);
}

// Main event handler.
void telnet_event_handler(telnet_t* telnet, telnet_event_t* ev, void* user_data) {
  // Never null: net_telnet_init() hands libtelnet the interactive, and an
  // interactive always has an object (master_ob until logon) while it exists.
  auto ip = reinterpret_cast<interactive_t*>(user_data);

  // LPC run for an earlier event in this telnet_recv() removed the user:
  // comm_telnet_received()'s InteractiveScope keeps ip and the telnet handle
  // allocated until libtelnet finishes the buffer, but the connection is
  // gone. Ignore the rest of it.
  if (ip->transport == nullptr) {
    return;
  }

  /* net:telnet BEFORE/DECIDE for protocol events (DATA/SEND stay on net:read/write). */
  if (g_hook_mask & HOOK_MASK_NET_TELNET) {
    object_t* user_ob = !(ip->ob->flags & O_DESTRUCTED) ? ip->ob : nullptr;
    const char* event = nullptr;
    char optbuf[32];
    optbuf[0] = '\0';
    const char* payload = nullptr;
    int payload_len = 0;
    switch (ev->type) {
      case TELNET_EV_WILL:
        event = "will";
        format_telopt_option(ev->neg.telopt, optbuf, sizeof(optbuf));
        break;
      case TELNET_EV_WONT:
        event = "wont";
        format_telopt_option(ev->neg.telopt, optbuf, sizeof(optbuf));
        break;
      case TELNET_EV_DO:
        event = "do";
        format_telopt_option(ev->neg.telopt, optbuf, sizeof(optbuf));
        break;
      case TELNET_EV_DONT:
        event = "dont";
        format_telopt_option(ev->neg.telopt, optbuf, sizeof(optbuf));
        break;
      case TELNET_EV_IAC:
        event = "iac";
        snprintf(optbuf, sizeof(optbuf), "%u", static_cast<unsigned>(ev->iac.cmd));
        break;
      case TELNET_EV_SUBNEGOTIATION:
        event = "sb";
        format_telopt_option(ev->sub.telopt, optbuf, sizeof(optbuf));
        payload = ev->sub.buffer;
        payload_len = static_cast<int>(ev->sub.size);
        break;
      default:
        break;
    }
    if (event &&
        !hook_dispatch_net_telnet(user_ob, event, optbuf, payload, payload_len)) {
      /* DECIDE refuse — only SB is droppable; skip the body handler. */
      return;
    }
    /* A hook may have marked the connection dead or closing; stop here. */
    if (conn_closing(ip)) {
      return;
    }
  }

  switch (ev->type) {
    case TELNET_EV_DATA: {
      on_telnet_data(ev->data.buffer, ev->data.size, ip);
      break;
    }
    case TELNET_EV_SEND: {
      on_telnet_send(ev->data.buffer, ev->data.size, ip);
      break;
    }
    case TELNET_EV_IAC: {
      on_telnet_iac(ev->iac.cmd, ip);
      break;
    }
    case TELNET_EV_WILL: {
      ip->iflags |= USING_TELNET;
      on_telnet_will(ev->neg.telopt, ip);
      break;
    }
    case TELNET_EV_WONT: {
      ip->iflags |= USING_TELNET;
      on_telnet_wont(ev->neg.telopt, ip);
      break;
    }
    case TELNET_EV_DO: {
      ip->iflags |= USING_TELNET;
      on_telnet_do(ev->neg.telopt, ip);
      break;
    }
    case TELNET_EV_DONT: {
      ip->iflags |= USING_TELNET;
      on_telnet_dont(ev->neg.telopt, ip);
      break;
    }
    case TELNET_EV_SUBNEGOTIATION: {
      on_telnet_subnegotiation(ev->sub.telopt, ev->sub.buffer, ev->sub.size, ip);
      break;
    }
    case TELNET_EV_COMPRESS: {
      // USING_COMPRESS means OUR output is compressed (compressedp(), the
      // websocket IAC hold-back). libtelnet also fires this event when the
      // PEER starts compressing its input -- an SB COMPRESS2 any client can
      // send -- which allocates libtelnet's single z_stream* for inflate.
      if (ev->compress.state) {
        if (ip->compress_state == TelnetCompressState::Starting) {
          ip->compress_state = TelnetCompressState::Active;
          ip->iflags |= USING_COMPRESS;
        } else if (ip->compress_state == TelnetCompressState::Off) {
          ip->compress_state = TelnetCompressState::PeerOnly;
        }
      }
      break;
    }
    case TELNET_EV_ZMP: {
      if (CONFIG_INT(__RC_ENABLE_ZMP__) && (ip->iflags & USING_ZMP)) {
        on_telnet_do_zmp(ev->zmp.argv, ev->zmp.argc, ip);
      }
      break;
    }
    case TELNET_EV_TTYPE: {
      if (ev->ttype.cmd == TELNET_TTYPE_IS) {
        on_telnet_ttype(ev->ttype.name, ip);
        break;
      }
      break;
    }
    case TELNET_EV_ENVIRON: {
      if (ev->environ.cmd == TELNET_ENVIRON_IS || ev->environ.cmd == TELNET_ENVIRON_INFO) {
        on_telnet_environ(ev->environ.values, ev->environ.size, ip);
        break;
      }
      break;
    }
    case TELNET_EV_MSSP: {
      // Inbound SB MSSP is server->client only; MSSP requests arrive via DO MSSP.
      debug(telnet, "TELNET_EV_MSSP ignored on server connection.\n");
      break;
    }
    case TELNET_EV_WARNING:
      debug(telnet, "TELNET_EV_WARNING: %s. \n", ev->error.msg);
      break;
    case TELNET_EV_ERROR:
      debug(telnet, "TELNET_EV_ERROR: %s. \n", ev->error.msg);
      // fatal_error("TELNET error: %s", event->error.msg);
      break;
    default:
      debug(telnet, "unhandled event: %d", ev->type);
      break;
  }
}

// Server initiated negotiations.
//
// NOTE: Some options need to be sent DO first, and some
// needs WILL, don't change or you will risk breaking clients.
void send_initial_telnet_negotiations(struct interactive_t* user) {
  /* Ask permission to ask them for their terminal type */
  telnet_negotiate(user->telnet, TELNET_DO, TELNET_TELOPT_TTYPE);

  /* Ask them for their window size */
  telnet_negotiate(user->telnet, TELNET_DO, TELNET_TELOPT_NAWS);

  // Also newenv
  telnet_negotiate(user->telnet, TELNET_DO, TELNET_TELOPT_NEW_ENVIRON);

/* We support COMPRESS2, but not on transports that compress their own
 * stream (websocket permessage-deflate). */
#ifdef HAVE_ZLIB  // come from libtelnet
  if (!user->transport->compresses_stream()) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_COMPRESS2);
  }
#endif

  // Ask them if they support mxp.
  if (CONFIG_INT(__RC_ENABLE_MXP__)) {
    telnet_negotiate(user->telnet, TELNET_DO, TELNET_TELOPT_MXP);
  }

  // gmcp
  if (CONFIG_INT(__RC_ENABLE_GMCP__)) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_GMCP);
  }

  // msdp
  if (CONFIG_INT(__RC_ENABLE_MSDP__)) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_MSDP);
  }

  // zmp
  if (CONFIG_INT(__RC_ENABLE_ZMP__)) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_ZMP);
  }

  // And we support mssp
  // http://tintin.sourceforge.net/mssp/ , server send WILL first.
  if (CONFIG_INT(__RC_ENABLE_MSSP__)) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_MSSP);
  }

  telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_CHARSET);

  if (CONFIG_INT(__RC_ENABLE_MSP__)) {
    telnet_negotiate(user->telnet, TELNET_WILL, TELNET_TELOPT_MSP);
  }
}

void set_linemode(interactive_t* ip, bool flush) {
  if (ip->telnet) {
    switch (ip->linemode_state) {
      case LinemodeState::SuspendedForChar:
        // DO is sent from on_telnet_wont once Q_HIM is Q_NO. SB LINEMODE MODE
        // waits for on_telnet_will to confirm the peer re-enabled it.
        ip->linemode_state = LinemodeState::ResumeQueued;
        break;
      case LinemodeState::Active: {
        const unsigned char sb_mode[] = {LM_MODE, MODE_EDIT | MODE_TRAPSIG};
        telnet_subnegotiation(ip->telnet, TELNET_TELOPT_LINEMODE,
                              reinterpret_cast<const char*>(sb_mode), sizeof(sb_mode));
        break;
      }
      case LinemodeState::ResumeQueued:
      case LinemodeState::Resuming:
        break;
      case LinemodeState::Unsupported:
        telnet_negotiate(ip->telnet, TELNET_WONT, TELNET_TELOPT_SGA);
        break;
    }
    if (flush) {
      flush_message(ip);
    }
  }
}

void set_charmode(interactive_t* ip, bool flush) {
  if (ip->telnet) {
    switch (ip->linemode_state) {
      case LinemodeState::Active:
      case LinemodeState::Resuming:
        ip->linemode_state = LinemodeState::SuspendedForChar;
        ip->iflags &= ~USING_LINEMODE;
        telnet_negotiate(ip->telnet, TELNET_DONT, TELNET_TELOPT_LINEMODE);
        break;
      case LinemodeState::ResumeQueued:
        // DONT is already in flight. Drop the queued resume and stay in char
        // mode; the WONT ack must not send DO.
        ip->linemode_state = LinemodeState::SuspendedForChar;
        break;
      case LinemodeState::SuspendedForChar:
        break;
      case LinemodeState::Unsupported:
        telnet_negotiate(ip->telnet, TELNET_WILL, TELNET_TELOPT_SGA);
        break;
    }
    if (flush) {
      flush_message(ip);
    }
  }
}

void set_localecho(interactive_t* ip, bool enable, bool flush) {
  if (ip->telnet) {
    telnet_negotiate(ip->telnet, enable ? TELNET_WONT : TELNET_WILL, TELNET_TELOPT_ECHO);
    if (flush) {
      flush_message(ip);
    }
  }
}

void telnet_do_naws(struct telnet_t* telnet) {
  telnet_negotiate(telnet, TELNET_DO, TELNET_TELOPT_NAWS);
}

void telnet_dont_naws(struct telnet_t* telnet) {
  telnet_negotiate(telnet, TELNET_DONT, TELNET_TELOPT_NAWS);
}
void telnet_start_request_ttype(struct telnet_t* telnet) {
  telnet_negotiate(telnet, TELNET_DO, TELNET_TELOPT_TTYPE);
}
void telnet_request_ttype(struct telnet_t* telnet) { telnet_ttype_send(telnet); }

void telnet_send_nop(struct telnet_t* telnet) {
  if (telnet) {
    telnet_iac(telnet, TELNET_NOP);
  }
}

void telnet_send_ga(struct telnet_t* telnet) {
  if (telnet) {
    telnet_iac(telnet, TELNET_GA);
  }
}

/* MXP */

void on_telnet_will_mxp(interactive_t* ip) {
  ip->iflags |= USING_MXP;
  /* Mxp is enabled, tell the mudlib about it. */
  set_eval(max_eval_cost);
  safe_apply(APPLY_MXP_ENABLE, ip->ob, 0, ORIGIN_DRIVER);
}

bool on_receive_mxp_tag(interactive_t* ip, const char* user_command) {
  copy_and_push_string(user_command);

  set_eval(max_eval_cost);
  auto ret = safe_apply(APPLY_MXP_TAG, ip->ob, 1, ORIGIN_DRIVER);
  if (ret && ret->type == T_NUMBER && ret->u.number) {
    return false;
  }
  return true;
}

/* GMCP */

void on_telnet_do_gmcp(interactive_t* ip) {
  ip->iflags |= USING_GMCP;

  set_eval(max_eval_cost);
  safe_apply(APPLY_GMCP_ENABLE, ip->ob, 0, ORIGIN_DRIVER);
}

/* MSDP */

void on_telnet_do_msdp(interactive_t* ip) {
  ip->iflags |= USING_MSDP;

  set_eval(max_eval_cost);
  safe_apply(APPLY_MSDP_ENABLE, ip->ob, 0, ORIGIN_DRIVER);
}

/* ZMP */

void on_telnet_do_zmp(const char** argv, unsigned long argc, interactive_t* ip) {
  if (!argv || argc == 0 || !argv[0]) {
    return;
  }

  // Push the command
  copy_and_push_string(argv[0]);

  // Push the array of arguments (argv[0] is the command, already pushed).
  // Destination index is i-1: filling item[1..argc-1] would write one past
  // the argc-1 element array and leave item[0] uninitialized.
  array_t* arr = allocate_array(argc - 1);
  for (int i = 1; i < argc; i++) {
    arr->item[i - 1].u.string = string_copy(argv[i], "ZMP");
    arr->item[i - 1].type = T_STRING;
    arr->item[i - 1].subtype = STRING_MALLOC;
  }
  push_refed_array(arr);

  set_eval(max_eval_cost);
  safe_apply(APPLY_ZMP, ip->ob, 2, ORIGIN_DRIVER);
}

/* send CHARSET OF UTF-8 command */
void on_telnet_do_charset(telnet_t* telnet) {
  const char utf8[] = {
      1, ';', 'U', 'T', 'F', '-', '8',
  };

  telnet_begin_sb(telnet, TELNET_TELOPT_CHARSET);
  telnet_send(telnet, utf8, sizeof(utf8));
  telnet_finish_sb(telnet);
}

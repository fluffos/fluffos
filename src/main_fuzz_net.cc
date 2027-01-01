// AFL++ deferred-fork-server + persistent-mode fuzzing harness for FluffOS
// network ingress, framing, transcoding, restore, WebSocket framing, snoop,
// MSSP, and LPC socket_efuns paths.
//
// Boots the VM once (master + simul_efun), lowers runtime limits so tiny
// inputs exercise every size/overflow boundary, precompiles four behavioral
// LPC user profiles + snoop/MSSP helper objects, and reuses live profile
// clones, ICU converters, and bufferevent pairs across __AFL_LOOP(5000)
// iterations via fast VM reset (no per-exec VM reinit or object churn).
//
// Input format:
//   byte 0: header
//     bits 0..2: mode
//       0 = PORT_TYPE_TELNET
//       1 = WS_TELNET (+ ws_telnet_truncate_bytes check)
//       2 = WS_ASCII (+ u8_truncate check)
//       3 = PORT_TYPE_ASCII (bufferevent_pair)
//       4 = PORT_TYPE_MUD (bufferevent_pair, multi-read drain)
//       5 = PORT_TYPE_BINARY (bufferevent_pair)
//       6 = RESTORE_PEER (restore_svalue_from_peer + save_variable round-trip)
//       7 = LPC_SOCKET (non-blocking socketpair: MUD/STREAM/STREAM_BINARY/
//                       DATAGRAM/DATAGRAM_BINARY)
//     bits 3..4: LPC user profile (0=Validator, 1=Destructor, 2=ModeSwitcher, 3=Hooked)
//     bit 5:     start in ConnPhase::PreLogon (attached to master_ob; ignored for modes 6/7)
//     bit 6:     attach ICU converter (GBK/ISO-2022-JP/Big5/UTF-16BE by param>>5)
//     bit 7:     enable GMCP/MSDP/MSSP/ZMP/MXP/MSP (0 = all disabled)
//   byte 1: param
//     mode 0..6: destruct N (bits 0..2), initial neg (bit 4), MSSP hook (bit 5),
//                ICU encoding index (bits 5..6)
//     mode 7:    socket sub-mode (bits 0..2 % 5), destruct N (bits 0..2),
//                use function-pointer callbacks (bit 3)
//   bytes 2..: sequence of actions [op:1][len_lo:1][len_hi:1][payload:len]
//     op 0: feed raw bytes to active mode
//     op 1: zlib-compress payload (persistent stream) and feed (TELNET/WS_TELNET)
//     op 2: run scheduled user command (comm_run_scheduled_command)
//     op 3: add_message() / socket_write() + ws truncate check
//     op 4: conn_close(ip) / close(peer_fd) + socket_read_select_handler()
//     op 5: telnet/mode control (linemode/charmode/echo/nop/ga/ttype/naws/msp/mssp)
//     op 6: toggle snoop (with receive_snoop config toggle)
//     op 7: on_telnet_do_mssp(ip) / socket_close(lpc_fd, SC_FORCE|SC_DO_CALLBACK|SC_FINAL_CLOSE)
//
// Supports:
//   - AFL++ persistent mode (__AFL_FUZZ_TESTCASE_LEN / __AFL_LOOP(5000))
//   - CLI batch replay: fuzz_net <config> <input_file> [input_file...]

#include "base/std.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/util.h>
#include <libwebsockets.h>
#include <sys/socket.h>
#include <unicode/ucnv.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#include "backend.h"
#include "comm.h"
#include "compiler/internal/compiler.h"
#include "compiler/internal/lexer_utils.h"
#include "interactive.h"
#include "libtelnet.h"
#include "mainlib.h"
#include "net/msp.h"
#include "net/telnet.h"
#include "net/transport.h"
#include "net/transport_native.h"
#include "net/websocket.h"
#include "net/ws_ascii.h"
#include "net/ws_telnet.h"
#include "packages/core/mssp.h"
#include "packages/sockets/socket_efuns.h"
#include "user.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/base/object.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/vm.h"

char* save_variable(svalue_t* var);
extern object_t* obj_list_destruct;

namespace {

constexpr size_t kMaxOps = 32;
constexpr size_t kMaxInputBytes = 64 * 1024;
constexpr size_t kMaxOutCap = 64 * 1024;
volatile size_t g_sink = 0;

class FuzzTransport final : public Transport {
 public:
  explicit FuzzTransport(bool ws_telnet, bool ws_ascii)
      : ws_telnet_(ws_telnet), ws_ascii_(ws_ascii) {}

  void write(const char* data, size_t len) override {
    if (out.size() < kMaxOutCap) {
      size_t keep = std::min(len, kMaxOutCap - out.size());
      out.append(data, keep);
    }
    if (ws_telnet_ && len > 0) {
      g_sink ^= ws_telnet_truncate_bytes(reinterpret_cast<const unsigned char*>(data), len, false);
      g_sink ^= ws_telnet_truncate_bytes(reinterpret_cast<const unsigned char*>(data), len, true);
    } else if (ws_ascii_ && len > 0) {
      g_sink ^= ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(data), len);
    }
  }
  int flush() override { return 0; }
  void schedule_command() override {}
  void close() override { closed = true; }
  bool compresses_stream() const override { return ws_telnet_ || ws_ascii_; }

  bool closed = false;
  std::string out;

 private:
  bool ws_telnet_;
  bool ws_ascii_;
};

object_t* g_profiles[4] = {};
object_t* g_live_obs[4] = {};
object_t* g_snoop_ob = nullptr;
object_t* g_mssp_host = nullptr;
UConverter* g_convs[4] = {};
bufferevent* g_bev_pair[2] = {nullptr, nullptr};
port_def_t g_ws_port{};

void init_ws_fuzz_context() {
  if (!CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__)) {
    return;
  }
  g_ws_port.kind = PORT_TYPE_WEBSOCKET;
  g_ws_port.port = 4001;
  g_ws_port.ev_conn = nullptr;
  g_ws_port.fd = -1;
  g_ws_port.lws_context = init_websocket_context(g_event_base, &g_ws_port);
  if (!g_ws_port.lws_context) {
    return;
  }
  lws_set_log_level(LLL_ERR, nullptr);
}

void shutdown_ws_fuzz_context() {
  if (g_ws_port.lws_context) {
    close_websocket_context(g_ws_port.lws_context);
    g_ws_port.lws_context = nullptr;
  }
}

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

void send_all_nonblock(int fd, const void* buf, size_t len) {
  if (fd < 0 || len == 0) return;
  const auto* p = static_cast<const uint8_t*>(buf);
  size_t off = 0;
  for (int tries = 0; off < len && tries < 8; tries++) {
    ssize_t n = send(fd, p + off, len - off, kSendFlags);
    if (n > 0) {
      off += static_cast<size_t>(n);
    } else if (errno == EINTR) {
      continue;
    } else {
      break;
    }
  }
}

void send_ws_client_frame(int fd, uint8_t opcode, bool fin, const uint8_t* payload, size_t len,
                          uint32_t mask_key) {
  if (fd < 0) return;
  if (len > 4096) len = 4096;
  std::vector<uint8_t> frame;
  frame.reserve(len + 8);
  frame.push_back(static_cast<uint8_t>((fin ? 0x80 : 0x00) | (opcode & 0x0f)));
  if (len < 126) {
    frame.push_back(static_cast<uint8_t>(0x80 | len));
  } else {
    frame.push_back(static_cast<uint8_t>(0x80 | 126));
    frame.push_back(static_cast<uint8_t>((len >> 8) & 0xff));
    frame.push_back(static_cast<uint8_t>(len & 0xff));
  }
  uint8_t mask[4] = {
      static_cast<uint8_t>((mask_key >> 24) & 0xff),
      static_cast<uint8_t>((mask_key >> 16) & 0xff),
      static_cast<uint8_t>((mask_key >> 8) & 0xff),
      static_cast<uint8_t>(mask_key & 0xff),
  };
  frame.insert(frame.end(), mask, mask + 4);
  for (size_t i = 0; i < len; i++) {
    frame.push_back(payload[i] ^ mask[i & 3]);
  }
  send_all_nonblock(fd, frame.data(), frame.size());
}

void drain_client_fd(int client_fd) {
  if (client_fd < 0) return;
  uint8_t buf[4096];
  for (int i = 0; i < 8; i++) {
    ssize_t n = recv(client_fd, buf, sizeof(buf), MSG_DONTWAIT);
    if (n <= 0) break;
    uint8_t acc = 0;
    for (ssize_t j = 0; j < n; j++) acc ^= buf[j];
    g_sink ^= acc;
  }
}

void pump_lws(int client_fd, int max_rounds) {
  for (int i = 0; i < max_rounds; i++) {
    event_base_loop(g_event_base, EVLOOP_NONBLOCK);
    drain_client_fd(client_fd);
  }
}

void run_guarded(const std::function<void()>& fn);
void vm_reset_fuzz_state();

void run_lws_mode(bool is_ascii, uint8_t param, const uint8_t* data, size_t size) {
  svalue_t* const base_sp = sp;
  current_object = master_ob;

  evutil_socket_t sv[2] = {-1, -1};
  if (evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, sv) != 0) {
    return;
  }
  evutil_make_socket_nonblocking(sv[0]);
  evutil_make_socket_nonblocking(sv[1]);
  struct lws* wsi = init_user_websocket(g_ws_port.lws_context, sv[0]);
  if (!wsi) {
    close(sv[0]);
    close(sv[1]);
    return;
  }
  // lws now owns sv[0].

  std::vector<object_t*> created_users;
  auto track_users = [&]() {
    for (interactive_t* ip : users()) {
      if (ip && ip->ob && ip->ob != master_ob && !(ip->ob->flags & O_DESTRUCTED)) {
        bool seen = false;
        for (object_t* existing : created_users) {
          if (existing == ip->ob) {
            seen = true;
            break;
          }
        }
        if (!seen) {
          add_ref(ip->ob, "fuzz_net: lws");
          created_users.push_back(ip->ob);
        }
      }
    }
  };
  auto first_attached_user = [&]() -> interactive_t* {
    for (interactive_t* ip : users()) {
      if (ip && ip->phase == ConnPhase::Attached && ip->ob &&
          !(ip->ob->flags & O_DESTRUCTED)) {
        return ip;
      }
    }
    return nullptr;
  };

  if ((param & 0x10) == 0) {
    std::string req = "GET / HTTP/1.1\r\n"
                      "Host: localhost\r\n"
                      "Upgrade: websocket\r\n"
                      "Connection: Upgrade\r\n"
                      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
                      "Sec-WebSocket-Version: 13\r\n"
                      "Sec-WebSocket-Protocol: ";
    req += is_ascii ? "ascii\r\n" : "telnet\r\n";
    switch (param & 0x60) {
      case 0x20:
        req += "X-Real-IP: 127.0.0.1\r\n";
        break;
      case 0x40:
        req += "X-Real-IP: ::1\r\n";
        break;
      case 0x60:
        req += "X-Real-IP: not-an-ip\r\n";
        break;
      default:
        break;
    }
    req += "\r\n";
    send_all_nonblock(sv[1], req.data(), req.size());
    if ((param & 0x80) == 0) {
      pump_lws(sv[1], 4);
      track_users();
    }
  }

  size_t pos = 2;
  for (size_t op_i = 0; op_i < kMaxOps && pos < size; op_i++) {
    if (pos + 3 > size) break;
    uint8_t const op = data[pos] % 8;
    size_t len = static_cast<size_t>(data[pos + 1]) | (static_cast<size_t>(data[pos + 2]) << 8);
    pos += 3;
    if (len > size - pos) len = size - pos;
    const uint8_t* payload = data + pos;
    pos += len;

    uint32_t const mask_key = 0x12345678u ^ static_cast<uint32_t>(op_i * 2654435761u);
    switch (op) {
      case 0:
        send_ws_client_frame(sv[1], is_ascii ? 0x1 : 0x2, true, payload, len, mask_key);
        pump_lws(sv[1], 3);
        break;
      case 1: {
        uint8_t hdr = len > 0 ? payload[0] : 0x81;
        const uint8_t* body = len > 0 ? payload + 1 : payload;
        size_t body_len = len > 0 ? len - 1 : 0;
        send_ws_client_frame(sv[1], hdr & 0x0f, (hdr & 0x80) != 0, body, body_len, mask_key);
        pump_lws(sv[1], 3);
        break;
      }
      case 2:
        send_all_nonblock(sv[1], payload, len);
        pump_lws(sv[1], 3);
        break;
      case 3:
        if (interactive_t* ip = first_attached_user()) {
          add_message(ip->ob, reinterpret_cast<const char*>(payload), static_cast<int>(len));
          pump_lws(sv[1], 3);
        }
        break;
      case 4:
        if (interactive_t* ip = first_attached_user()) {
          run_guarded([&] { remove_interactive(ip->ob, 0); });
          if (len > 0 && sv[1] >= 0) {
            send_ws_client_frame(sv[1], is_ascii ? 0x1 : 0x2, true, payload, len, mask_key);
          }
          pump_lws(sv[1], 3);
        }
        break;
      case 5:
        if (sv[1] >= 0) {
          close(sv[1]);
          sv[1] = -1;
          pump_lws(-1, 4);
        }
        break;
      case 6:
        if (interactive_t* ip = first_attached_user()) {
          if ((len > 0 ? payload[0] : 0) & 1) {
            comm_enter_charmode(ip);
          } else {
            comm_remove_charmode(ip);
          }
          pump_lws(sv[1], 2);
        }
        break;
      case 7:
        pump_lws(sv[1], 4);
        break;
    }
    track_users();
  }

  if (sv[1] >= 0) {
    close(sv[1]);
    sv[1] = -1;
  }

  for (int i = 0; i < 32; i++) {
    event_base_loop(g_event_base, EVLOOP_NONBLOCK);
    track_users();
    if (users().empty()) {
      break;
    }
    if (i == 8) {
      while (interactive_t* ip = first_attached_user()) {
        run_guarded([&] { remove_interactive(ip->ob, 0); });
      }
    }
  }
  while (!users().empty()) {
    interactive_t* ip = users().front();
    if (ip->phase == ConnPhase::Attached && ip->ob) {
      run_guarded([&] { remove_interactive(ip->ob, 0); });
    } else {
      conn_close(ip);
    }
    event_base_loop(g_event_base, EVLOOP_NONBLOCK);
  }
  event_base_loop(g_event_base, EVLOOP_NONBLOCK);

  for (object_t* ob : created_users) {
    if (ob) {
      if (!(ob->flags & O_DESTRUCTED)) {
        run_guarded([&] { destruct_object(ob); });
      }
      free_object(&ob, "fuzz_net: lws");
    }
  }
  created_users.clear();

  if (!users().empty()) {
    fprintf(stderr, "fuzz_net invariant violated: users() not empty after lws teardown\n");
    abort();
  }
  if (sp != base_sp) {
    fprintf(stderr, "fuzz_net invariant violated: VM stack drift in lws mode (%ld)\n",
            static_cast<long>(sp - base_sp));
    abort();
  }
  if (current_interactive != nullptr) {
    fprintf(stderr, "fuzz_net invariant violated: current_interactive not null in lws mode\n");
    abort();
  }
  vm_reset_fuzz_state();
}

const char* kEncNames[4] = {"GBK", "ISO-2022-JP", "Big5", "UTF-16BE"};

const char* kProfileSources[4] = {
    // 0: Validator — touches every delivered value to expose length/NUL bugs.
    "int touch(mixed x) {\n"
    "  string s = sprintf(\"%O\", x);\n"
    "  return strlen(s);\n"
    "}\n"
    "void reset_fuzz(int n) {}\n"
    "void arm_hooks(int n) {}\n"
    "void disarm_hooks() {}\n"
    "mixed process_input(mixed s) { touch(s); return 1; }\n"
    "void write_prompt() {}\n"
    "void window_size(int w, int h) { touch(({ w, h })); }\n"
    "void gmcp(string s) { touch(s); }\n"
    "void msdp(string s) { touch(s); }\n"
    "void zmp_command(string cmd, string *args) { touch(cmd); touch(args); }\n"
    "void receive_environ(string k, string v) { touch(k); touch(v); }\n"
    "void terminal_type(string s) { touch(s); }\n"
    "void telnet_suboption(string s) { touch(s); }\n"
    "void mxp_enable() {}\n"
    "int mxp_tag(string tag) { touch(tag); return 0; }\n"
    "void gmcp_enable() {}\n"
    "void msdp_enable() {}\n"
    "void msp_enable() {}\n"
    "void net_dead() {}\n"
    "void sock_read(int fd, mixed data, mixed addr...) { touch(fd); touch(data); touch(addr); }\n"
    "void sock_write(int fd) { touch(fd); }\n"
    "void sock_close(int fd) { touch(fd); }\n"
    "function get_read_fp() { return (: sock_read :); }\n"
    "function get_write_fp() { return (: sock_write :); }\n"
    "function get_close_fp() { return (: sock_close :); }\n",

    // 1: Destructor — destructs itself on the N-th apply (tests InteractiveScope).
    "int target_n = 1;\n"
    "int count = 0;\n"
    "void reset_fuzz(int n) { target_n = (n & 7) + 1; count = 0; }\n"
    "void arm_hooks(int n) {}\n"
    "void disarm_hooks() {}\n"
    "void bump() { if (++count == target_n) destruct(this_object()); }\n"
    "mixed process_input(mixed s) { bump(); return 1; }\n"
    "void write_prompt() { bump(); }\n"
    "void window_size(int w, int h) { bump(); }\n"
    "void gmcp(string s) { bump(); }\n"
    "void msdp(string s) { bump(); }\n"
    "void zmp_command(string cmd, string *args) { bump(); }\n"
    "void receive_environ(string k, string v) { bump(); }\n"
    "void terminal_type(string s) { bump(); }\n"
    "void telnet_suboption(string s) { bump(); }\n"
    "void mxp_enable() { bump(); }\n"
    "int mxp_tag(string tag) { bump(); return 1; }\n"
    "void gmcp_enable() { bump(); }\n"
    "void msdp_enable() { bump(); }\n"
    "void msp_enable() { bump(); }\n"
    "void net_dead() {}\n"
    "void sock_read(int fd, mixed data, mixed addr...) { bump(); }\n"
    "void sock_write(int fd) { bump(); }\n"
    "void sock_close(int fd) { bump(); }\n"
    "function get_read_fp() { return (: sock_read :); }\n"
    "function get_write_fp() { return (: sock_write :); }\n"
    "function get_close_fp() { return (: sock_close :); }\n",

    // 2: ModeSwitcher — toggles input_to/get_char/remove_charmode/socket_close/errors.
    "int step = 0;\n"
    "void reset_fuzz(int n) { step = n; }\n"
    "void arm_hooks(int n) {}\n"
    "void disarm_hooks() {}\n"
    "void cb(string s) {\n"
    "  step++;\n"
    "  if ((step & 3) == 1) get_char(\"cb\", 1);\n"
    "  else if ((step & 3) == 2) input_to(\"cb\", 1);\n"
    "  else if ((step & 3) == 3) error(\"fuzz callback error\");\n"
    "}\n"
    "mixed process_input(mixed s) {\n"
    "  step++;\n"
    "  if ((step & 3) == 0) get_char(\"cb\", 1);\n"
    "  else if ((step & 3) == 1) input_to(\"cb\", 1);\n"
    "  else if ((step & 3) == 2) remove_charmode(this_object());\n"
    "  else error(\"fuzz process_input error\");\n"
    "  return 1;\n"
    "}\n"
    "void write_prompt() { if (step & 1) error(\"fuzz prompt error\"); }\n"
    "void window_size(int w, int h) { remove_charmode(this_object()); }\n"
    "void gmcp(string s) {}\n"
    "void msdp(string s) {}\n"
    "void zmp_command(string cmd, string *args) {}\n"
    "void receive_environ(string k, string v) {}\n"
    "void terminal_type(string s) {}\n"
    "void telnet_suboption(string s) {}\n"
    "void net_dead() {}\n"
    "void sock_read(int fd, mixed data, mixed addr...) {\n"
    "  step++;\n"
    "  if ((step & 3) == 0) socket_close(fd);\n"
    "  else if ((step & 3) == 1) error(\"fuzz sock_read error\");\n"
    "}\n"
    "void sock_write(int fd) { if (step & 1) socket_close(fd); }\n"
    "void sock_close(int fd) { socket_close(fd); }\n"
    "function get_read_fp() { return (: sock_read :); }\n"
    "function get_write_fp() { return (: sock_write :); }\n"
    "function get_close_fp() { return (: sock_close :); }\n",

    // 3: Hooked — attaches net:telnet / net:read / net:write hooks.
    "#include <hooks.h>\n"
    "int *ids = ({});\n"
    "int mode = 0;\n"
    "void reset_fuzz(int n) { mode = n; }\n"
    "int on_telnet(int id, object user, string ev, string opt, string payload) {\n"
    "  if ((mode & 3) == 1) { if (user && user != master()) destruct(user); return 0; }\n"
    "  if ((mode & 3) == 2) return 0;\n"
    "  return 1;\n"
    "}\n"
    "int on_read(int id, object user, int len, string data) {\n"
    "  if (((mode >> 2) & 3) == 1) { if (user && user != master()) destruct(user); return 0; }\n"
    "  if (((mode >> 2) & 3) == 2) return 0;\n"
    "  return 1;\n"
    "}\n"
    "int on_write(int id, object user, int len, string data) {\n"
    "  if (((mode >> 4) & 3) == 1) { if (user && user != master()) destruct(user); return 0; }\n"
    "  if (((mode >> 4) & 3) == 2) return 0;\n"
    "  return 1;\n"
    "}\n"
    "void arm_hooks(int n) {\n"
    "  mode = n;\n"
    "  ids = ({\n"
    "    hook_attach(\"net:telnet\", (: on_telnet :), ([ \"label\": \"fuzz-t\" ]), HOOK_DECIDE),\n"
    "    hook_attach(\"net:read\", (: on_read :), ([ \"label\": \"fuzz-r\" ]), HOOK_DECIDE),\n"
    "    hook_attach(\"net:write\", (: on_write :), ([ \"label\": \"fuzz-w\" ]), HOOK_DECIDE),\n"
    "  });\n"
    "}\n"
    "void disarm_hooks() {\n"
    "  foreach (int id in ids) hook_detach(id);\n"
    "  ids = ({});\n"
    "}\n"
    "mixed process_input(mixed s) { return 1; }\n"
    "void write_prompt() {}\n"
    "void net_dead() {}\n"
    "void sock_read(int fd, mixed data, mixed addr...) {}\n"
    "void sock_write(int fd) {}\n"
    "void sock_close(int fd) {}\n"
    "function get_read_fp() { return (: sock_read :); }\n"
    "function get_write_fp() { return (: sock_write :); }\n"
    "function get_close_fp() { return (: sock_close :); }\n",
};

const char* kSnoopSource =
    "int seen;\n"
    "void receive_snoop(string s) { seen += strlen(s); }\n";

const char* kMsspHostSource =
    "#include <hooks.h>\n"
    "int hid;\n"
    "string big;\n"
    "void create() { big = repeat_string(\"A%sB\\r\\n\", 260); }\n"
    "mixed on_miss(int id, mixed *args...) {\n"
    "  return ({ ([\n"
    "    \"PORT\": \"4000\",\n"
    "    \"FMT\": \"100%s%d\\r\\n\",\n"
    "    \"BIG\": big,\n"
    "    \"FAMILY\": ({ \"Diku\", \"LP\", \"FluffOS\" }),\n"
    "    \"BADNUM\": 123,\n"
    "  ]) });\n"
    "}\n"
    "void arm() {\n"
    "  if (!hid) {\n"
    "    hid = hook_attach(\"apply:miss\", (: on_miss :),\n"
    "                      ([ \"object\": master(), \"function\": \"get_mud_stats\" ]),\n"
    "                      HOOK_DECIDE);\n"
    "  }\n"
    "}\n"
    "void disarm() {\n"
    "  if (hid) { hook_detach(hid); hid = 0; }\n"
    "}\n";

void run_guarded(const std::function<void()>& fn) {
  error_context_t econ{};
  save_context(&econ);
  try {
    fn();
  } catch (...) {
    restore_context(&econ);
    pop_context(&econ);
    return;
  }
  pop_context(&econ);
}

void vm_reset_fuzz_state() {
  outoftime = 0;
  set_eval(max_eval_cost);
  clear_state();
  if (obj_list_destruct) {
    run_guarded([] { remove_destructed_objects(); });
  }
  current_object = master_ob;
}

void drain_bev_pair() {
  for (int i = 0; i < 2; i++) {
    if (!g_bev_pair[i]) continue;
    evbuffer* in = bufferevent_get_input(g_bev_pair[i]);
    size_t n = evbuffer_get_length(in);
    if (n > 0) evbuffer_drain(in, n);
    evbuffer* out = bufferevent_get_output(g_bev_pair[i]);
    n = evbuffer_get_length(out);
    if (n > 0) evbuffer_drain(out, n);
  }
}

void compile_helpers() {
  auto load = [](const char* src, const char* name, int callcreate) -> object_t* {
    object_t* ob = nullptr;
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object_from_source(src, name, callcreate);
    } catch (...) {
      restore_context(&econ);
      fprintf(stderr, "Failed to compile %s\n", name);
      abort();
    }
    pop_context(&econ);
    if (!ob) {
      fprintf(stderr, "%s returned null\n", name);
      abort();
    }
    return ob;
  };
  for (int i = 0; i < 4; i++) {
    std::string name = "fuzz_net_profile_" + std::to_string(i);
    g_profiles[i] = load(kProfileSources[i], name.c_str(), 0);
  }
  g_snoop_ob = load(kSnoopSource, "fuzz_net_snoop", 1);
  g_mssp_host = load(kMsspHostSource, "fuzz_net_mssp_host", 1);

  if (bufferevent_pair_new(g_event_base, 0, g_bev_pair) != 0) {
    fprintf(stderr, "fuzz_net: bufferevent_pair_new failed\n");
    abort();
  }
  bufferevent_enable(g_bev_pair[0], EV_READ | EV_WRITE);
  bufferevent_enable(g_bev_pair[1], EV_READ | EV_WRITE);
}

object_t* ensure_live_profile(uint8_t idx, uint8_t param) {
  object_t* ob = g_live_obs[idx];
  if (!ob || (ob->flags & O_DESTRUCTED)) {
    if (ob) {
      run_guarded([&] { free_object(&g_live_obs[idx], "fuzz_net: dead profile"); });
      g_live_obs[idx] = nullptr;
      if (obj_list_destruct) {
        run_guarded([] { remove_destructed_objects(); });
      }
    }
    current_object = master_ob;
    run_guarded([&] { g_live_obs[idx] = clone_object(g_profiles[idx]->obname, 0); });
    ob = g_live_obs[idx];
    if (!ob) return nullptr;
    add_ref(ob, "fuzz_net: live_obs");
  }
  run_guarded([&] {
    push_number(param);
    safe_apply("reset_fuzz", ob, 1, ORIGIN_DRIVER);
  });
  return ob;
}

UConverter* get_icu_conv(int idx) {
  if (g_convs[idx]) {
    ucnv_reset(g_convs[idx]);
    return g_convs[idx];
  }
  UErrorCode ec = U_ZERO_ERROR;
  g_convs[idx] = ucnv_open(kEncNames[idx], &ec);
  if (U_FAILURE(ec)) {
    g_convs[idx] = nullptr;
  }
  return g_convs[idx];
}

void run_restore_peer_mode(const uint8_t* data, size_t size) {
  svalue_t* const base_sp = sp;
  size_t pos = 2;
  for (size_t op_i = 0; op_i < kMaxOps && pos < size; op_i++) {
    if (pos + 3 > size) break;
    size_t len = static_cast<size_t>(data[pos + 1]) | (static_cast<size_t>(data[pos + 2]) << 8);
    pos += 3;
    if (len > size - pos) len = size - pos;
    std::string chunk(reinterpret_cast<const char*>(data + pos), len);
    pos += len;
    svalue_t v = const0;
    if (restore_svalue_from_peer(chunk.data(), &v) == 0) {
      run_guarded([&] {
        char* saved = save_variable(&v);
        if (saved) {
          svalue_t v2 = const0;
          if (restore_svalue_from_peer(saved, &v2) == 0) {
            free_svalue(&v2, "fuzz_net: v2");
          }
          FREE_MSTR(saved);
        }
      });
      free_svalue(&v, "fuzz_net: restore_peer");
    }
  }
  if (sp != base_sp) {
    fprintf(stderr, "fuzz_net invariant violated: stack drift in RESTORE_PEER\n");
    abort();
  }
  vm_reset_fuzz_state();
}

void run_lpc_socket_mode(uint8_t profile_idx, uint8_t param, const uint8_t* data, size_t size) {
  svalue_t* const base_sp = sp;
  current_object = master_ob;

  object_t* ob = ensure_live_profile(profile_idx, param);
  if (!ob) return;

  static const socket_mode kModes[5] = {MUD, STREAM, STREAM_BINARY, DATAGRAM, DATAGRAM_BINARY};
  socket_mode sub = kModes[(param & 0x07) % 5];
  const bool is_dgram = (sub == DATAGRAM || sub == DATAGRAM_BINARY);
  const bool is_binary = (sub == STREAM_BINARY || sub == DATAGRAM_BINARY);
  const socket_mode eff_mode = is_dgram ? DATAGRAM : (sub == MUD ? MUD : STREAM);
  const bool use_fp = (param & 0x08) != 0;

  int sv[2] = {-1, -1};
  if (socketpair(AF_UNIX, is_dgram ? SOCK_DGRAM : SOCK_STREAM, 0, sv) != 0) {
    return;
  }
  evutil_make_socket_nonblocking(sv[0]);
  evutil_make_socket_nonblocking(sv[1]);

  int const lpc_fd = find_new_socket();
  lpc_socket_t* sock = lpc_socks_get(lpc_fd);
  new_lpc_socket_event_listener(lpc_fd, sock, sv[0]);
  sock->fd = sv[0];
  sock->mode = eff_mode;
  sock->flags = S_HEADER | (is_binary ? S_BINARY : 0);
  sock->owner_ob = ob;
  ob->flags |= O_EFUN_SOCKET;

  if (use_fp) {
    auto set_fp = [&](const char* getter, void (*setter)(int, svalue_t*)) {
      svalue_t* r = nullptr;
      run_guarded([&] { r = safe_apply(getter, ob, 0, ORIGIN_DRIVER); });
      if (r && r->type == T_FUNCTION) {
        setter(lpc_fd, r);
      }
    };
    set_fp("get_read_fp", set_read_callback);
    set_fp("get_write_fp", set_write_callback);
    set_fp("get_close_fp", set_close_callback);
  } else {
    auto set_name = [&](const char* name, void (*setter)(int, svalue_t*)) {
      svalue_t s{};
      s.type = T_STRING;
      s.subtype = STRING_CONSTANT;
      s.u.string = name;
      setter(lpc_fd, &s);
    };
    set_name("sock_read", set_read_callback);
    set_name("sock_write", set_write_callback);
    set_name("sock_close", set_close_callback);
  }

  if (is_dgram) {
    socket_set_state(lpc_fd, STATE_UNBOUND);
    socket_set_state(lpc_fd, STATE_BOUND);
  } else {
    socket_set_state(lpc_fd, STATE_DATA_XFER);
  }

  auto sock_alive = [&]() -> bool {
    auto* s = lpc_socks_get(lpc_fd);
    return s->state == STATE_DATA_XFER || s->state == STATE_BOUND;
  };

  // CRITICAL: NO outer error_context_t around socket_read_select_handler()!
  size_t pos = 2;
  for (size_t op_i = 0; op_i < kMaxOps && pos < size && sock_alive(); op_i++) {
    if (pos + 3 > size) break;
    uint8_t const op = data[pos] % 8;
    size_t len = static_cast<size_t>(data[pos + 1]) | (static_cast<size_t>(data[pos + 2]) << 8);
    pos += 3;
    if (len > size - pos) len = size - pos;
    const char* payload = reinterpret_cast<const char*>(data + pos);
    pos += len;

    switch (op) {
      case 0:
      case 1: {
        if (sv[1] >= 0 && len > 0) {
          ssize_t sent = send(sv[1], payload, len, MSG_DONTWAIT | kSendFlags);
          (void)sent;
        }
        for (int k = 0; k < 8 && sock_alive(); k++) {
          char peek = 0;
          if (recv(lpc_socks_get(lpc_fd)->fd, &peek, 1, MSG_PEEK | MSG_DONTWAIT) <= 0 &&
              (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
          }
          socket_read_select_handler(lpc_fd);
        }
        break;
      }
      case 3: {
        if (!is_dgram && !(ob->flags & O_DESTRUCTED) && sock_alive()) {
          svalue_t msg{};
          std::string s(payload, len);
          msg.type = T_STRING;
          msg.subtype = STRING_CONSTANT;
          msg.u.string = s.c_str();
          current_object = ob;
          if (eff_mode == MUD) {
            run_guarded([&] { socket_write(lpc_fd, &msg, nullptr); });
          } else {
            socket_write(lpc_fd, &msg, nullptr);
          }
          if (sock_alive() && (lpc_socks_get(lpc_fd)->flags & S_BLOCKED)) {
            socket_write_select_handler(lpc_fd);
          }
          if (sv[1] >= 0) {
            char drain[4096];
            while (recv(sv[1], drain, sizeof(drain), MSG_DONTWAIT) > 0) {
            }
          }
        }
        break;
      }
      case 4:
        if (sv[1] >= 0) {
          close(sv[1]);
          sv[1] = -1;
          socket_read_select_handler(lpc_fd);
        }
        break;
      case 7:
        if (lpc_socks_get(lpc_fd)->state != STATE_CLOSED) {
          socket_close(lpc_fd, SC_FORCE | SC_DO_CALLBACK | SC_FINAL_CLOSE);
        }
        break;
      default:
        break;
    }
  }

  if (sv[1] >= 0) {
    close(sv[1]);
    sv[1] = -1;
  }
  if (lpc_socks_get(lpc_fd)->state != STATE_CLOSED) {
    lpc_socks_get(lpc_fd)->flags &= ~S_BLOCKED;
    socket_close(lpc_fd, SC_FORCE | SC_FINAL_CLOSE);
  }

  if (sp != base_sp) {
    fprintf(stderr, "fuzz_net invariant violated: VM stack drift in LPC_SOCKET (%ld)\n",
            static_cast<long>(sp - base_sp));
    abort();
  }
  if (current_interactive != nullptr) {
    fprintf(stderr, "fuzz_net invariant violated: current_interactive not null in LPC_SOCKET\n");
    abort();
  }
  vm_reset_fuzz_state();
}

void run_one(const uint8_t* data, size_t size) {
  if (size < 2) return;
  if (size > kMaxInputBytes) size = kMaxInputBytes;

  uint8_t const hdr = data[0];
  uint8_t const param = data[1];
  uint8_t const mode = hdr & 0x07;          // 0..7
  uint8_t const profile_idx = (hdr >> 3) & 0x03;
  bool const pre_logon = (hdr & 0x20) != 0;
  bool const use_icu = (hdr & 0x40) != 0;
  bool const enable_ext = (hdr & 0x80) != 0;

  if (mode == 6) {
    run_restore_peer_mode(data, size);
    return;
  }
  if (mode == 7) {
    run_lpc_socket_mode(profile_idx, param, data, size);
    return;
  }
  if ((mode == 1 || mode == 2) && (param & 0x08) != 0 && g_ws_port.lws_context != nullptr) {
    run_lws_mode(mode == 2, param, data, size);
    return;
  }

  // Save/configure extension gates and receive_snoop.
  int const saved_gmcp = CONFIG_INT(__RC_ENABLE_GMCP__);
  int const saved_msdp = CONFIG_INT(__RC_ENABLE_MSDP__);
  int const saved_mssp = CONFIG_INT(__RC_ENABLE_MSSP__);
  int const saved_zmp = CONFIG_INT(__RC_ENABLE_ZMP__);
  int const saved_mxp = CONFIG_INT(__RC_ENABLE_MXP__);
  int const saved_msp = CONFIG_INT(__RC_ENABLE_MSP__);
  int const saved_rsnoop = CONFIG_INT(__RC_RECEIVE_SNOOP__);
  CONFIG_INT(__RC_ENABLE_GMCP__) = enable_ext ? 1 : 0;
  CONFIG_INT(__RC_ENABLE_MSDP__) = enable_ext ? 1 : 0;
  CONFIG_INT(__RC_ENABLE_MSSP__) = enable_ext ? 1 : 0;
  CONFIG_INT(__RC_ENABLE_ZMP__) = enable_ext ? 1 : 0;
  CONFIG_INT(__RC_ENABLE_MXP__) = enable_ext ? 1 : 0;
  CONFIG_INT(__RC_ENABLE_MSP__) = enable_ext ? 1 : 0;

  svalue_t* const base_sp = sp;
  current_object = master_ob;

  bool mssp_hook_armed = false;
  if (param & 0x20) {
    run_guarded([&] {
      current_object = g_mssp_host;
      safe_apply("arm", g_mssp_host, 0, ORIGIN_DRIVER);
      mssp_hook_armed = true;
    });
    current_object = master_ob;
  }

  object_t* ob = ensure_live_profile(profile_idx, param);
  if (!ob) {
    if (mssp_hook_armed) {
      run_guarded([&] { safe_apply("disarm", g_mssp_host, 0, ORIGIN_DRIVER); });
    }
    CONFIG_INT(__RC_ENABLE_GMCP__) = saved_gmcp;
    CONFIG_INT(__RC_ENABLE_MSDP__) = saved_msdp;
    CONFIG_INT(__RC_ENABLE_MSSP__) = saved_mssp;
    CONFIG_INT(__RC_ENABLE_ZMP__) = saved_zmp;
    CONFIG_INT(__RC_ENABLE_MXP__) = saved_mxp;
    CONFIG_INT(__RC_ENABLE_MSP__) = saved_msp;
    CONFIG_INT(__RC_RECEIVE_SNOOP__) = saved_rsnoop;
    return;
  }

  if (profile_idx == 3) {
    run_guarded([&] {
      push_number(param);
      safe_apply("arm_hooks", ob, 1, ORIGIN_DRIVER);
    });
  }

  // Create interactive.
  interactive_t* ip = user_add();
  bool const is_native_bev = (mode == 3 || mode == 4 || mode == 5);
  bool const is_ws_telnet = (mode == 1);
  bool const is_ws_ascii = (mode == 2);

  ip->connection_type = (mode == 0 || mode == 1)
                            ? PORT_TYPE_TELNET
                            : (mode == 2 ? PORT_TYPE_WEBSOCKET
                                         : (mode == 3 ? PORT_TYPE_ASCII
                                                      : (mode == 4 ? PORT_TYPE_MUD
                                                                   : PORT_TYPE_BINARY)));
  ip->fd = -1;
  ip->prompt = "> ";
  ip->iflags = HAS_PROCESS_INPUT | HAS_WRITE_PROMPT;
  if (pre_logon) {
    ip->ob = master_ob;
    ip->phase = ConnPhase::PreLogon;
  } else {
    ip->ob = ob;
    ip->phase = ConnPhase::Attached;
    ob->interactive = ip;
    ob->flags |= O_ONCE_INTERACTIVE;
    add_ref(ob, "fuzz_net");
  }

  int attached_conv_idx = -1;
  if (use_icu) {
    int idx = (param >> 5) & 3;
    UConverter* conv = get_icu_conv(idx);
    if (conv) {
      ip->trans = conv;
      attached_conv_idx = idx;
    }
  }

  ip->transport = new FuzzTransport(is_ws_telnet, is_ws_ascii);
  if (is_native_bev) {
    drain_bev_pair();
    ip->ev_buffer = g_bev_pair[0];
  }
  if (mode == 0 || mode == 1) {
    ip->telnet = net_telnet_init(ip);
    if (mode == 0 && (param & 0x10)) {
      send_initial_telnet_negotiations(ip);
    }
  }

  auto is_alive = [&]() -> bool {
    if (pre_logon) {
      return ip && !conn_closing(ip);
    }
    return !(ob->flags & O_DESTRUCTED) && ob->interactive == ip && !conn_closing(ip);
  };

#ifdef HAVE_ZLIB
  z_stream zs{};
  bool zs_ready = false;
  auto compress_chunk = [&](const uint8_t* in, size_t len, std::string& out) -> bool {
    if (!zs_ready) {
      if (deflateInit(&zs, Z_DEFAULT_COMPRESSION) != Z_OK) return false;
      zs_ready = true;
    }
    out.resize(deflateBound(&zs, static_cast<uLong>(len)) + 64);
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<uint8_t*>(in));
    zs.avail_in = static_cast<uInt>(len);
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    if (deflate(&zs, Z_SYNC_FLUSH) != Z_OK) return false;
    out.resize(out.size() - zs.avail_out);
    return true;
  };
#endif

  bool snoop_used = false;

  // CRITICAL: NO outer error_context_t around peer ingress!
  // Any unguarded error() on this path aborts immediately.
  size_t pos = 2;
  for (size_t op_i = 0; op_i < kMaxOps && pos < size && is_alive(); op_i++) {
    if (pos + 3 > size) break;
    uint8_t const op = data[pos] % 8;
    size_t len = static_cast<size_t>(data[pos + 1]) | (static_cast<size_t>(data[pos + 2]) << 8);
    pos += 3;
    if (len > size - pos) len = size - pos;
    const char* payload = reinterpret_cast<const char*>(data + pos);
    pos += len;

    switch (op) {
      case 0:
        if (mode == 0 || mode == 1) {
          comm_telnet_received(ip, payload, len);
        } else if (mode == 2) {
          comm_text_received(ip, payload, len);
        } else if (is_native_bev) {
          evbuffer_add(bufferevent_get_output(g_bev_pair[1]), payload, len);
          if (mode == 4) {
            for (int k = 0; k < 8 && is_alive() &&
                            evbuffer_get_length(bufferevent_get_input(g_bev_pair[0])) > 0;
                 k++) {
              comm_native_read_user_data(ip);
            }
          } else {
            comm_native_read_user_data(ip);
          }
        }
        break;
      case 1:
#ifdef HAVE_ZLIB
        if (mode == 0 || mode == 1) {
          std::string comp;
          if (compress_chunk(reinterpret_cast<const uint8_t*>(payload), len, comp)) {
            comm_telnet_received(ip, comp.data(), comp.size());
          }
        }
#endif
        break;
      case 2:
        if (is_alive() && (ip->iflags & CMD_IN_BUF)) {
          comm_run_scheduled_command(ip);
        }
        break;
      case 3:
        if (!pre_logon && is_alive()) {
          add_message(ip->ob, payload, static_cast<int>(len));
        }
        break;
      case 4:
        conn_close(ip);
        break;
      case 5:
        if (ip->telnet && is_alive()) {
          uint8_t sel = len > 0 ? static_cast<uint8_t>(payload[0]) : 0;
          switch (sel % 9) {
            case 0:
              set_linemode(ip, false);
              break;
            case 1:
              set_charmode(ip, false);
              break;
            case 2:
              set_localecho(ip, (sel & 16) != 0, false);
              break;
            case 3:
              telnet_send_nop(ip->telnet);
              break;
            case 4:
              telnet_send_ga(ip->telnet);
              break;
            case 5:
              telnet_request_ttype(ip->telnet);
              break;
            case 6:
              telnet_do_naws(ip->telnet);
              break;
            case 7:
              telnet_dont_naws(ip->telnet);
              break;
            case 8:
              telnet_send_msp_oob(ip, payload, len);
              break;
          }
        }
        break;
      case 6:
        if (!pre_logon && is_alive()) {
          snoop_used = true;
          uint8_t sel = len > 0 ? static_cast<uint8_t>(payload[0]) : 0;
          CONFIG_INT(__RC_RECEIVE_SNOOP__) = sel & 1;
          run_guarded([&] {
            if (sel & 2) {
              new_set_snoop(g_snoop_ob, ob);
            } else {
              new_set_snoop(g_snoop_ob, nullptr);
            }
          });
        }
        break;
      case 7:
        if (ip->telnet && is_alive()) {
          InteractiveScope const scope;
          current_object = ob;
          on_telnet_do_mssp(ip);
          current_object = master_ob;
        }
        break;
    }
  }

#ifdef HAVE_ZLIB
  if (zs_ready) {
    deflateEnd(&zs);
  }
#endif

  if (snoop_used) {
    run_guarded([&] { new_set_snoop(g_snoop_ob, nullptr); });
  }

  // Cleanup connection while preserving reusable ICU converters and bev pair.
  if (pre_logon) {
    if (ip) {
      ip->ev_buffer = nullptr;
      if (attached_conv_idx >= 0) {
        ip->trans = nullptr;  // keep g_convs[attached_conv_idx] alive
      }
      if (ip->phase != ConnPhase::Closing) {
        conn_close(ip);
      }
      if (ip->telnet) {
        telnet_free(ip->telnet);
        ip->telnet = nullptr;
      }
      user_del(ip);
      FREE(ip);
      ip = nullptr;
    }
  } else if (!(ob->flags & O_DESTRUCTED) && ob->interactive == ip) {
    ip->ev_buffer = nullptr;
    if (attached_conv_idx >= 0) {
      ip->trans = nullptr;  // keep g_convs[attached_conv_idx] alive
    }
    run_guarded([&] { remove_interactive(ob, 0); });
  } else if (attached_conv_idx >= 0) {
    // remove_interactive() ran mid-exec and called ucnv_close(ip->trans).
    g_convs[attached_conv_idx] = nullptr;
  }

  if (is_native_bev) {
    drain_bev_pair();
  }

  if (mssp_hook_armed) {
    run_guarded([&] { safe_apply("disarm", g_mssp_host, 0, ORIGIN_DRIVER); });
  }
  if (profile_idx == 3 && !(ob->flags & O_DESTRUCTED)) {
    run_guarded([&] { safe_apply("disarm_hooks", ob, 0, ORIGIN_DRIVER); });
  }

  CONFIG_INT(__RC_ENABLE_GMCP__) = saved_gmcp;
  CONFIG_INT(__RC_ENABLE_MSDP__) = saved_msdp;
  CONFIG_INT(__RC_ENABLE_MSSP__) = saved_mssp;
  CONFIG_INT(__RC_ENABLE_ZMP__) = saved_zmp;
  CONFIG_INT(__RC_ENABLE_MXP__) = saved_mxp;
  CONFIG_INT(__RC_ENABLE_MSP__) = saved_msp;
  CONFIG_INT(__RC_RECEIVE_SNOOP__) = saved_rsnoop;

  if (!users().empty()) {
    fprintf(stderr, "fuzz_net invariant violated: users() not empty\n");
    abort();
  }
  if (sp != base_sp) {
    fprintf(stderr, "fuzz_net invariant violated: VM stack drift (%ld)\n",
            static_cast<long>(sp - base_sp));
    abort();
  }
  if (current_interactive != nullptr) {
    fprintf(stderr, "fuzz_net invariant violated: current_interactive not null\n");
    abort();
  }
  vm_reset_fuzz_state();
}

std::vector<uint8_t> read_file(const char* path) {
  std::vector<uint8_t> data;
  FILE* f = fopen(path, "rb");
  if (!f) return data;
  uint8_t buf[65536];
  size_t n;
  while ((n = fread(buf, 1, sizeof(buf), f)) > 0 && data.size() < kMaxInputBytes) {
    size_t keep = std::min(n, kMaxInputBytes - data.size());
    data.insert(data.end(), buf, buf + keep);
  }
  fclose(f);
  return data;
}

}  // namespace

#ifdef __AFL_FUZZ_TESTCASE_LEN
__AFL_FUZZ_INIT();
#endif

int main(int argc, char** argv) {
  if (argc < 3) {
    fprintf(stderr, "Usage: fuzz_net <config> <input_file> [input_file...]\n");
    return 1;
  }

  auto config = get_argument(0, argc, argv);
  init_main(config);

  // Lower limits so tiny fuzzed inputs hit every cap/overflow boundary.
  CONFIG_INT(__MAX_ARRAY_SIZE__) = 64;
  CONFIG_INT(__MAX_MAPPING_SIZE__) = 64;
  CONFIG_INT(__MAX_BUFFER_SIZE__) = 256;
  CONFIG_INT(__MAX_STRING_LENGTH__) = 4096;
  CONFIG_INT(__MAX_BYTE_TRANSFER__) = 1024;

  add_predefine("__DRIVER_TOOL__", -1, "1");
  vm_start();
  current_object = master_ob;
  compile_helpers();
  init_ws_fuzz_context();

#ifdef __AFL_FUZZ_TESTCASE_LEN
  __AFL_INIT();
  unsigned char* buf = __AFL_FUZZ_TESTCASE_BUF;
  while (__AFL_LOOP(5000)) {
    size_t len = static_cast<size_t>(__AFL_FUZZ_TESTCASE_LEN);
    run_one(buf, len);
  }
  shutdown_ws_fuzz_context();
  return 0;
#else
#ifdef __AFL_HAVE_MANUAL_CONTROL
  __AFL_INIT();
#endif
  for (int i = 2; i < argc; i++) {
    auto input = read_file(argv[i]);
    run_one(input.data(), input.size());
  }
  shutdown_ws_fuzz_context();
  return 0;
#endif
}

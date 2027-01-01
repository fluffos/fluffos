// AFL++ fuzzing harness for thirdparty/libtelnet (pure C/C++ + zlib, no VM).
//
// Input format:
//   byte 0: option mask & flags
//     bit 0: offer standard telopts (vs WebSocket/no-MCCP)
//     bit 1: send initial server negotiations (TTYPE/NAWS/NEW_ENVIRON/COMPRESS2/...)
//     bit 2: enable TELNET_FLAG_NVT_EOL
//     bit 3: disable GMCP/MSDP/MSSP/ZMP in telopts table
//     bit 4: mark connection dead after first TELNET_EV_ERROR
//   bytes 1..: sequence of actions [op:1][len_lo:1][len_hi:1][payload:len]
//     op 0: telnet_recv(payload, len)
//     op 1: zlib-compress payload (persistent deflate stream) and telnet_recv()
//     op 2: telnet_send_text(payload, len)
//     op 3: telnet_begin_compress2()
//     op 4: telnet_negotiate(cmd, opt) using first 2 bytes of payload
//     op 5: telnet_subnegotiation(opt, payload+1, len-1)
//     op 6: telnet_printf("%s", sanitized_c_string)
//
// Supports:
//   - AFL++ persistent mode (__AFL_LOOP)
//   - Single-file CLI: fuzz_libtelnet <file>
//   - Batch CLI:       fuzz_libtelnet <file1> <file2> ...

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <vector>

#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#include "libtelnet.h"

namespace {

constexpr size_t kMaxOps = 64;
constexpr size_t kMaxInputBytes = 64 * 1024;
constexpr size_t kMaxSentBytes = 64 * 1024;

// MUD extension telopts not defined by libtelnet.h.
constexpr unsigned char kTeloptCharset = 42;
constexpr unsigned char kTeloptMsdp = 69;
constexpr unsigned char kTeloptMsp = 90;
constexpr unsigned char kTeloptGmcp = 201;

// Volatile sink so the optimizer cannot drop event-payload dereferences.
volatile uint8_t g_sink = 0;

void touch_bytes(const char* p, size_t n) {
  if (!p || n == 0) return;
  uint8_t acc = 0;
  for (size_t i = 0; i < n; i++) {
    acc ^= static_cast<uint8_t>(p[i]);
  }
  g_sink ^= acc;
}

void touch_cstr(const char* s) {
  if (!s) return;
  std::string_view const sv(s);
  touch_bytes(sv.data(), sv.size());
}

struct FuzzState {
  bool stop_on_error = false;
  bool dead = false;
  size_t sent_bytes = 0;
  int compress_on = 0;
};

void fuzz_event_handler(telnet_t*, telnet_event_t* ev, void* ud) {
  auto* st = static_cast<FuzzState*>(ud);
  if (st->dead) return;

  switch (ev->type) {
    case TELNET_EV_DATA:
      touch_bytes(ev->data.buffer, ev->data.size);
      break;
    case TELNET_EV_SEND:
      touch_bytes(ev->data.buffer, ev->data.size);
      st->sent_bytes += ev->data.size;
      if (st->sent_bytes > kMaxSentBytes) {
        st->sent_bytes = kMaxSentBytes;
      }
      break;
    case TELNET_EV_IAC:
      g_sink ^= ev->iac.cmd;
      break;
    case TELNET_EV_WILL:
    case TELNET_EV_WONT:
    case TELNET_EV_DO:
    case TELNET_EV_DONT:
      g_sink ^= ev->neg.telopt;
      break;
    case TELNET_EV_SUBNEGOTIATION:
      g_sink ^= ev->sub.telopt;
      touch_bytes(ev->sub.buffer, ev->sub.size);
      break;
    case TELNET_EV_COMPRESS:
      if (ev->compress.state) st->compress_on++;
      break;
    case TELNET_EV_ZMP:
      for (size_t i = 0; i < ev->zmp.argc; i++) {
        touch_cstr(ev->zmp.argv[i]);
      }
      break;
    case TELNET_EV_TTYPE:
      g_sink ^= ev->ttype.cmd;
      touch_cstr(ev->ttype.name);
      break;
    case TELNET_EV_ENVIRON:
      g_sink ^= ev->environ.cmd;
      for (size_t i = 0; i < ev->environ.size; i++) {
        g_sink ^= ev->environ.values[i].type;
        touch_cstr(ev->environ.values[i].var);
        touch_cstr(ev->environ.values[i].value);
      }
      break;
    case TELNET_EV_MSSP:
      for (size_t i = 0; i < ev->mssp.size; i++) {
        touch_cstr(ev->mssp.values[i].var);
        touch_cstr(ev->mssp.values[i].value);
      }
      break;
    case TELNET_EV_WARNING:
      touch_cstr(ev->error.msg);
      break;
    case TELNET_EV_ERROR:
      touch_cstr(ev->error.msg);
      if (st->stop_on_error) {
        st->dead = true;
      }
      break;
    default:
      break;
  }
}

std::array<telnet_telopt_t, 16> build_telopts(uint8_t flags) {
  const bool allow_mccp = (flags & 0x01) != 0;
  const bool disable_ext = (flags & 0x08) != 0;
  const unsigned char ext_us = disable_ext ? TELNET_WONT : TELNET_WILL;
  return {{
      {TELNET_TELOPT_TM, TELNET_WILL, TELNET_DO},
      {TELNET_TELOPT_SGA, TELNET_WILL, TELNET_DO},
      {TELNET_TELOPT_NAWS, TELNET_WILL, TELNET_DO},
      {TELNET_TELOPT_LINEMODE, TELNET_WONT, TELNET_DO},
      {TELNET_TELOPT_ECHO, TELNET_WILL, TELNET_DO},
      {TELNET_TELOPT_TTYPE, TELNET_WONT, TELNET_DO},
      {TELNET_TELOPT_NEW_ENVIRON, TELNET_WONT, TELNET_DO},
      {TELNET_TELOPT_COMPRESS2, static_cast<unsigned char>(allow_mccp ? TELNET_WILL : TELNET_WONT),
       static_cast<unsigned char>(allow_mccp ? TELNET_DO : TELNET_DONT)},
      {TELNET_TELOPT_ZMP, ext_us, TELNET_DO},
      {TELNET_TELOPT_MSSP, ext_us, TELNET_DO},
      {kTeloptGmcp, ext_us, TELNET_DO},
      {kTeloptCharset, TELNET_WILL, TELNET_DO},
      {kTeloptMsp, TELNET_WILL, TELNET_DO},
      {TELNET_TELOPT_BINARY, TELNET_WILL, TELNET_DO},
      {kTeloptMsdp, ext_us, TELNET_DO},
      {-1, 0, 0},
  }};
}

void run_one(const uint8_t* data, size_t size) {
  if (size == 0) return;
  if (size > kMaxInputBytes) size = kMaxInputBytes;

  uint8_t const flags = data[0];
  auto const telopts = build_telopts(flags);

  unsigned char tflags = 0;
  if (flags & 0x04) tflags |= TELNET_FLAG_NVT_EOL;

  FuzzState st;
  st.stop_on_error = (flags & 0x10) != 0;

  telnet_t* t = telnet_init(telopts.data(), fuzz_event_handler, tflags, &st);
  if (!t) return;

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

  if (flags & 0x02) {
    telnet_negotiate(t, TELNET_DO, TELNET_TELOPT_TTYPE);
    telnet_negotiate(t, TELNET_DO, TELNET_TELOPT_NAWS);
    telnet_negotiate(t, TELNET_DO, TELNET_TELOPT_NEW_ENVIRON);
    if (flags & 0x01) {
      telnet_negotiate(t, TELNET_WILL, TELNET_TELOPT_COMPRESS2);
    }
    telnet_negotiate(t, TELNET_WILL, kTeloptGmcp);
    telnet_negotiate(t, TELNET_WILL, kTeloptMsdp);
    telnet_negotiate(t, TELNET_WILL, TELNET_TELOPT_MSSP);
    telnet_negotiate(t, TELNET_WILL, TELNET_TELOPT_ZMP);
  }

  size_t pos = 1;
  for (size_t op_i = 0; op_i < kMaxOps && pos < size && !st.dead; op_i++) {
    if (pos + 3 > size) {
      // Treat trailing bytes as a raw recv chunk.
      telnet_recv(t, reinterpret_cast<const char*>(data + pos), size - pos);
      break;
    }
    uint8_t const op = data[pos] % 7;
    size_t len = static_cast<size_t>(data[pos + 1]) | (static_cast<size_t>(data[pos + 2]) << 8);
    pos += 3;
    if (len > size - pos) len = size - pos;
    const uint8_t* payload = data + pos;
    pos += len;

    switch (op) {
      case 0:
        telnet_recv(t, reinterpret_cast<const char*>(payload), len);
        break;
      case 1:
#ifdef HAVE_ZLIB
      {
        std::string comp;
        if (compress_chunk(payload, len, comp)) {
          telnet_recv(t, comp.data(), comp.size());
        }
      }
#else
        telnet_recv(t, reinterpret_cast<const char*>(payload), len);
#endif
        break;
      case 2:
        telnet_send_text(t, reinterpret_cast<const char*>(payload), len);
        break;
      case 3:
        telnet_begin_compress2(t);
        break;
      case 4:
        if (len >= 2) {
          static const unsigned char cmds[4] = {TELNET_WILL, TELNET_WONT, TELNET_DO, TELNET_DONT};
          telnet_negotiate(t, cmds[payload[0] & 3], payload[1]);
        }
        break;
      case 5:
        if (len >= 1) {
          telnet_subnegotiation(t, payload[0], reinterpret_cast<const char*>(payload + 1), len - 1);
        }
        break;
      case 6: {
        std::string s(reinterpret_cast<const char*>(payload), len);
        telnet_printf(t, "%s", s.c_str());
        break;
      }
    }
  }

#ifdef HAVE_ZLIB
  if (zs_ready) {
    deflateEnd(&zs);
  }
#endif
  telnet_free(t);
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
#ifdef __AFL_FUZZ_TESTCASE_LEN
  __AFL_INIT();
  unsigned char* buf = __AFL_FUZZ_TESTCASE_BUF;
  while (__AFL_LOOP(10000)) {
    size_t len = static_cast<size_t>(__AFL_FUZZ_TESTCASE_LEN);
    run_one(buf, len);
  }
  return 0;
#else
  if (argc < 2) {
    fprintf(stderr, "Usage: fuzz_libtelnet <input_file> [input_file...]\n");
    return 1;
  }
  for (int i = 1; i < argc; i++) {
    auto data = read_file(argv[i]);
    run_one(data.data(), data.size());
  }
  return 0;
#endif
}

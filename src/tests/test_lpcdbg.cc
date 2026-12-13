#include <gtest/gtest.h>

#include "lpcdbg/dap_client.h"
#include "lpcdbg/session.h"
#include "lpcdbg/syntax.h"
#include "lpcdbg/tui.h"

#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <direct.h>
#include <process.h>
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace {

#ifdef _WIN32
using SockFd = SOCKET;
constexpr SockFd kBadSock = INVALID_SOCKET;
void close_sock(SockFd s) {
  if (s != INVALID_SOCKET) closesocket(s);
}
void shutdown_sock(SockFd s) {
  if (s != INVALID_SOCKET) shutdown(s, SD_BOTH);
}
#else
using SockFd = int;
constexpr SockFd kBadSock = -1;
void close_sock(SockFd s) {
  if (s >= 0) ::close(s);
}
void shutdown_sock(SockFd s) {
  if (s >= 0) ::shutdown(s, SHUT_RDWR);
}
#endif

// In-process mock plain-TCP DAP server on 127.0.0.1:0.
class MockDapServer {
 public:
  using Handler = std::function<void(const nlohmann::json& req, SockFd client_fd)>;

  explicit MockDapServer(Handler handler) : handler_(std::move(handler)) {
#ifndef _WIN32
    std::signal(SIGPIPE, SIG_IGN);
#endif
    // Ensure global socket/libevent init is run before test socket creation.
    lpcdbg::DapClient winsock_anchor;
    (void)winsock_anchor;

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ == kBadSock) {
      ADD_FAILURE() << "socket() failed";
      return;
    }

    int yes = 1;
    EXPECT_EQ(setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes),
                         sizeof(yes)),
              0);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    EXPECT_EQ(::bind(listen_fd_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)), 0);
    EXPECT_EQ(::listen(listen_fd_, 4), 0);

    socklen_t alen = sizeof(addr);
    EXPECT_EQ(::getsockname(listen_fd_, reinterpret_cast<sockaddr*>(&addr), &alen), 0);
    port_ = ntohs(addr.sin_port);

    th_ = std::thread([this]() { run(); });
  }

  ~MockDapServer() {
    stop_.store(true);
    try {
      std::lock_guard<std::mutex> lk(mu_);
      if (client_fd_ != kBadSock) {
        shutdown_sock(client_fd_);
      }
    } catch (...) {
    }
    try {
      if (th_.joinable()) {
        th_.join();
      }
    } catch (...) {
    }
    close_sock(listen_fd_);
    listen_fd_ = kBadSock;
  }

  int port() const { return port_; }

  static void send_raw(SockFd fd, std::string_view wire) {
    size_t off = 0;
    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#endif
    while (off < wire.size()) {
      int n = static_cast<int>(
          ::send(fd, wire.data() + off, static_cast<int>(wire.size() - off), flags));
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
  }

  static void send_msg(SockFd fd, const nlohmann::json& msg) {
    send_raw(fd, lpcdbg::encode_dap_frame(msg));
  }

  static void send_resp(SockFd fd, const nlohmann::json& req, bool ok, const nlohmann::json& body,
                        const std::string& msg = "") {
    nlohmann::json resp = {
        {"seq", 100},
        {"type", "response"},
        {"request_seq", req.value("seq", 0)},
        {"command", req.value("command", "")},
        {"success", ok},
    };
    if (ok) {
      resp["body"] = body.is_null() ? nlohmann::json::object() : body;
    } else {
      resp["message"] = msg;
    }
    send_msg(fd, resp);
  }

  static void send_event(SockFd fd, const std::string& name, const nlohmann::json& body) {
    send_msg(fd, {
                     {"seq", 200},
                     {"type", "event"},
                     {"event", name},
                     {"body", body},
                 });
  }

 private:
  void run() {
    if (listen_fd_ == kBadSock) return;
    while (!stop_.load()) {
      fd_set rfds;
      FD_ZERO(&rfds);
      FD_SET(listen_fd_, &rfds);
      struct timeval tv{0, 40000};
#ifdef _WIN32
      int sret = ::select(0, &rfds, nullptr, nullptr, &tv);
#else
      int sret = ::select(listen_fd_ + 1, &rfds, nullptr, nullptr, &tv);
      if (sret < 0 && errno == EINTR) continue;
#endif
      if (sret <= 0) {
        continue;
      }

      sockaddr_in cli{};
      socklen_t clen = sizeof(cli);
      SockFd c = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&cli), &clen);
      if (c == kBadSock) break;
      {
        std::lock_guard<std::mutex> lk(mu_);
        client_fd_ = c;
      }

      lpcdbg::DapFrameParser parser;
      char buf[4096];
      while (!stop_.load()) {
        fd_set crfds;
        FD_ZERO(&crfds);
        FD_SET(c, &crfds);
        struct timeval ctv{0, 40000};
#ifdef _WIN32
        int cret = ::select(0, &crfds, nullptr, nullptr, &ctv);
#else
        int cret = ::select(c + 1, &crfds, nullptr, nullptr, &ctv);
        if (cret < 0 && errno == EINTR) continue;
#endif
        if (cret < 0) break;
        if (cret == 0) continue;

        int n = static_cast<int>(::recv(c, buf, sizeof(buf), 0));
        if (n <= 0) break;
        std::vector<nlohmann::json> msgs;
        std::string err;
        if (!parser.feed(std::string_view(buf, static_cast<size_t>(n)), msgs, err)) {
          break;
        }
        for (const auto& m : msgs) {
          handler_(m, c);
        }
      }

      {
        std::lock_guard<std::mutex> lk(mu_);
        close_sock(client_fd_);
        client_fd_ = kBadSock;
      }
    }
  }

  Handler handler_;
  SockFd listen_fd_ = kBadSock;
  SockFd client_fd_ = kBadSock;
  int port_ = 0;
  std::atomic<bool> stop_{false};
  std::mutex mu_;
  std::thread th_;
};

void remove_temp_file(const char* path) noexcept {
  if (std::remove(path) != 0 && errno != ENOENT) {
    std::fprintf(stderr, "TempMudlibGuard: failed to remove %s: %s\n", path, std::strerror(errno));
  }
}

void remove_temp_dir(const char* path) noexcept {
#ifdef _WIN32
  int const rc = ::_rmdir(path);
#else
  int const rc = ::rmdir(path);
#endif
  if (rc != 0 && errno != ENOENT) {
    std::fprintf(stderr, "TempMudlibGuard: failed to remove directory %s: %s\n", path,
                 std::strerror(errno));
  }
}

struct TempMudlibGuard {
  std::string root;
  std::string demo;
  std::string combat;
  std::string missing;

  TempMudlibGuard() {
    std::string base = ::testing::TempDir();
    while (!base.empty() && (base.back() == '/' || base.back() == '\\')) {
      base.pop_back();
    }
#ifdef _WIN32
    static std::atomic<int> counter{0};
    root = base + "/lpcdbg_dap_" + std::to_string(_getpid()) + "_" +
           std::to_string(++counter);
    EXPECT_TRUE(::_mkdir(root.c_str()) == 0 || errno == EEXIST);
#else
    std::string tmpl = base + "/lpcdbg_dap_XXXXXX";
    std::vector<char> mutable_tmpl(tmpl.begin(), tmpl.end());
    mutable_tmpl.push_back('\0');
    char* created = ::mkdtemp(mutable_tmpl.data());
    if (!created) {
      ADD_FAILURE() << "mkdtemp failed for " << tmpl;
      return;
    }
    root = created;
#endif
    demo = root + "/demo";
    combat = demo + "/combat.lpc";
    missing = demo + "/missing.lpc";
#ifdef _WIN32
    EXPECT_TRUE(::_mkdir(demo.c_str()) == 0 || errno == EEXIST);
#else
    EXPECT_TRUE(::mkdir(demo.c_str(), 0755) == 0 || errno == EEXIST);
#endif
    {
      std::ofstream ofs(combat, std::ios::binary);
      ofs << "LOCAL_DISK_SENTINEL\n";
    }
    {
      std::ofstream ofs(missing, std::ios::binary);
      ofs << "LOCAL_FALLBACK_MUST_NOT_BE_READ\n";
    }
  }

  ~TempMudlibGuard() {
    if (root.empty()) return;
    remove_temp_file(combat.c_str());
    remove_temp_file(missing.c_str());
    remove_temp_dir(demo.c_str());
    remove_temp_dir(root.c_str());
  }
};

TEST(DapFramingTest, IncrementalAndMultiFrameParsing) {
  nlohmann::json m1 = {{"seq", 1}, {"type", "event"}, {"event", "initialized"}};
  nlohmann::json m2 = {{"seq", 2},
                       {"type", "response"},
                       {"command", "evaluate"},
                       {"success", true},
                       {"body", {{"result", "line1\r\n\r\nline2"}}}};

  std::string stream = lpcdbg::encode_dap_frame(m1) +
                       "content-length: " + std::to_string(m2.dump().size()) + "\r\n" +
                       "X-Extra: yes\r\n\r\n" + m2.dump();

  lpcdbg::DapFrameParser parser;
  std::vector<nlohmann::json> parsed;
  std::string err;
  for (char ch : stream) {
    ASSERT_TRUE(parser.feed(std::string_view(&ch, 1), parsed, err)) << err;
  }
  ASSERT_EQ(parsed.size(), 2u);
  EXPECT_EQ(parsed[0]["event"], "initialized");
  EXPECT_EQ(parsed[1]["body"]["result"], "line1\r\n\r\nline2");
}

TEST(DapFramingTest, RejectsMalformedHeadersAndOversizedOrDeepPayload) {
  lpcdbg::DapFrameParser parser;
  std::vector<nlohmann::json> out;
  std::string err;

  EXPECT_FALSE(parser.feed("X-Missing-Length: 5\r\n\r\nhello", out, err));
  EXPECT_NE(err.find("Content-Length"), std::string::npos);

  parser.reset();
  err.clear();
  EXPECT_FALSE(parser.feed("Content-Length: 999999999\r\n\r\n", out, err));

  parser.reset();
  err.clear();
  EXPECT_FALSE(parser.feed("Content-Length: 4\r\n\r\n{bad", out, err));

  parser.reset();
  err.clear();
  EXPECT_FALSE(parser.feed("Content-Length: 5\n\r\n\r\nhello", out, err));

  parser.reset();
  err.clear();
  EXPECT_FALSE(
      parser.feed("Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}", out, err));

  parser.reset();
  err.clear();
  std::string deep = "{\"a\":" + std::string(80, '[') + "1" + std::string(80, ']') + "}";
  EXPECT_FALSE(parser.feed(
      "Content-Length: " + std::to_string(deep.size()) + "\r\n\r\n" + deep, out, err));
  EXPECT_NE(err.find("depth"), std::string::npos);

  parser.reset();
  err.clear();
  EXPECT_FALSE(parser.feed("Content-Length: 4\r\n\r\nnull", out, err));
}

TEST(SyntaxTest, HighlightsMultilineCommentsKeywordsAndStrings) {
  std::vector<std::string> lines = {
      "#include <globals.h>",
      "/* start comment",
      "   still comment */ int x = 42;",
      "async int foo(string s) { return call_out(\"hi \\\"quoted\\\"\"); }",
  };
  auto hl = lpcdbg::highlight_lpc_lines(lines);
  ASSERT_EQ(hl.size(), 4u);

  ASSERT_FALSE(hl[0].empty());
  EXPECT_EQ(hl[0][0].kind, lpcdbg::TokenKind::Preproc);

  EXPECT_EQ(hl[1][0].kind, lpcdbg::TokenKind::Comment);
  EXPECT_EQ(hl[2][0].kind, lpcdbg::TokenKind::Comment);

  bool saw_async = false;
  bool saw_call_out = false;
  bool saw_str = false;
  for (const auto& sp : hl[3]) {
    std::string_view txt = lpcdbg::span_text(lines[3], sp);
    if (txt == "async" && sp.kind == lpcdbg::TokenKind::Keyword) saw_async = true;
    if (txt == "call_out" && sp.kind == lpcdbg::TokenKind::Function) saw_call_out = true;
    if (txt == "\"hi \\\"quoted\\\"\"" && sp.kind == lpcdbg::TokenKind::String) saw_str = true;
  }
  EXPECT_TRUE(saw_async);
  EXPECT_TRUE(saw_call_out);
  EXPECT_TRUE(saw_str);
}

TEST(DebugSessionTest, AuthRejectedCleanly) {
  MockDapServer server([](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize") {
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "attach") {
      MockDapServer::send_resp(fd, req, false, nullptr, "authentication failed");
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.token = "wrong";
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  EXPECT_FALSE(session.connect_and_attach(err));
  EXPECT_NE(err.find("authentication failed"), std::string::npos);
}

TEST(DebugSessionTest, FullCommandAndTuiFlowAgainstMockServer) {
  int next_bp_id = 1;
  bool stopped_on_thread2 = false;
  std::string pc = "0x14000001a";

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());

    if (cmd == "initialize") {
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "attach") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"threads",
            {{{"id", 1}, {"name", "LPC"}},
             {{"id", 2}, {"name", "async cast_spell() (/demo/combat)"}}}}});
    } else if (cmd == "source") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"content",
            "// /demo/combat.lpc\nint total = 0;\nint calc(int b) {\n  int r = b * 2;\n  return r;\n}\n"}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      for (const auto& b : args["breakpoints"]) {
        int id = next_bp_id++;
        res_bps.push_back({{"id", id}, {"line", b["line"]}, {"verified", true}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "setFunctionBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      for (size_t i = 0; i < args["breakpoints"].size(); ++i) {
        res_bps.push_back({{"id", next_bp_id++}, {"verified", false}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      int tid = args.value("threadId", 1);
      stopped_on_thread2 = (tid == 2);
      if (tid == 2) {
        MockDapServer::send_resp(
            fd, req, true,
            {{"stackFrames",
              {{{"id", 99},
                {"name", "cast_spell (/demo/combat)"},
                {"line", 2},
                {"source", {{"path", "/demo/combat.lpc"}, {"sourceReference", 1}}}}}}});
      } else {
        MockDapServer::send_resp(
            fd, req, true,
            {{"stackFrames",
              {{{"id", 0},
                {"name", "calc (/demo/combat)"},
                {"line", 4},
                {"instructionPointerReference", pc},
                {"source", {{"path", "/demo/combat.lpc"}, {"sourceReference", 1}}}},
               {{"id", 1},
                {"name", "caller (/demo/combat)"},
                {"line", 5},
                {"source", {{"path", "/demo/combat.lpc"}, {"sourceReference", 1}}}}}}});
      }
    } else if (cmd == "scopes") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"scopes",
            {{{"name", "Locals"}, {"variablesReference", 101}, {"namedVariables", 2}},
             {{"name", "Object variables"}, {"variablesReference", 102}, {"namedVariables", 1}}}}});
    } else if (cmd == "variables") {
      int vref = args.value("variablesReference", 0);
      if (vref == 101) {
        MockDapServer::send_resp(
            fd, req, true,
            {{"variables",
              {{{"name", "r"}, {"type", "int"}, {"value", "10"}, {"variablesReference", 0}},
               {{"name", "m"},
                {"type", "mapping"},
                {"value", "([ 1 entry ])"},
                {"variablesReference", 103}}}}});
      } else if (vref == 103) {
        MockDapServer::send_resp(
            fd, req, true,
            {{"variables",
              {{{"name", "\"k\""}, {"type", "int"}, {"value", "77"}, {"variablesReference", 0}}}}});
      } else {
        MockDapServer::send_resp(
            fd, req, true,
            {{"variables",
              {{{"name", "total"}, {"type", "int"}, {"value", "0"}, {"variablesReference", 0}}}}});
      }
    } else if (cmd == "evaluate") {
      MockDapServer::send_resp(fd, req, true,
                               {{"result", "77"}, {"type", "int"}, {"variablesReference", 0}});
    } else if (cmd == "setVariable") {
      MockDapServer::send_resp(fd, req, true,
                               {{"value", args["value"]}, {"type", "int"}, {"variablesReference", 0}});
    } else if (cmd == "disassemble") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"instructions",
            {{{"address", "0x14000001a"},
              {"instructionBytes", "10"},
              {"instruction", "const1"},
              {"line", 4},
              {"location", {{"path", "/demo/combat.lpc"}}}},
             {{"address", "0x14000001b"},
              {"instructionBytes", "6B 01"},
              {"instruction", "assign_local r"},
              {"line", 4},
              {"location", {{"path", "/demo/combat.lpc"}}}},
             {{"address", "0x14000001d"},
              {"instructionBytes", "2F"},
              {"instruction", "return"},
              {"line", 5},
              {"location", {{"path", "/demo/combat.lpc"}}}}}}});
    } else if (cmd == "stepIn" || cmd == "next") {
      if (args.value("granularity", "") == "instruction") {
        pc = (cmd == "stepIn") ? "0x14000001b" : "0x14000001d";
      }
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "step"}, {"threadId", 1}});
    } else if (cmd == "setExceptionBreakpoints") {
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "fluffos/objects") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"objects", {{{"name", "/single/master"}, {"program", "/single/master.lpc"}, {"clone", false}}}},
           {"total", 1}});
    } else if (cmd == "disconnect") {
      MockDapServer::send_resp(fd, req, true, {});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.token = "secret";
  opts.timeout_ms = 5000;

  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  std::vector<std::string> logged;
  session.set_line_sink([&](const lpcdbg::OutputLine& ol) { logged.push_back(ol.text); });

  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("b /demo/combat.lpc:4 hit >= 2"));
  EXPECT_TRUE(session.execute_command("b create"));
  EXPECT_TRUE(session.execute_command("i b"));
  EXPECT_EQ(session.line_breakpoints().size(), 1u);
  EXPECT_EQ(session.func_breakpoints().size(), 1u);

  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_TRUE(session.is_paused());

  EXPECT_TRUE(session.execute_command("bt"));
  EXPECT_TRUE(session.execute_command("up"));
  EXPECT_EQ(session.selected_frame_idx(), 1u);
  EXPECT_TRUE(session.execute_command("down"));
  EXPECT_EQ(session.selected_frame_idx(), 0u);

  EXPECT_TRUE(session.execute_command("i locals"));
  EXPECT_TRUE(session.execute_command("p m[\"k\"]"));
  EXPECT_TRUE(session.execute_command("set r = 99"));

  EXPECT_TRUE(session.execute_command("i threads"));
  EXPECT_TRUE(session.execute_command("thread 2"));
  EXPECT_TRUE(stopped_on_thread2);
  // Stepping on parked async thread 2 is refused safely.
  EXPECT_TRUE(session.execute_command("n"));
  EXPECT_FALSE(session.last_command_ok());

  EXPECT_TRUE(session.execute_command("thread 1"));
  EXPECT_FALSE(stopped_on_thread2);

  EXPECT_TRUE(session.execute_command("layout split"));
  EXPECT_EQ(session.layout(), lpcdbg::LayoutMode::Split);
  EXPECT_TRUE(session.execute_command("si"));
  ASSERT_NE(session.current_frame(), nullptr);
  EXPECT_EQ(session.current_frame()->ip_ref, "0x14000001b");

  // `ni` steps over at instruction granularity cleanly.
  EXPECT_TRUE(session.execute_command("ni"));
  ASSERT_NE(session.current_frame(), nullptr);
  EXPECT_EQ(session.current_frame()->ip_ref, "0x14000001d");

  // Empty line repeats `ni` -> sends next(instruction) again without error.
  EXPECT_TRUE(session.execute_command(""));

  EXPECT_TRUE(session.execute_command("catch uncaught"));
  EXPECT_TRUE(session.execute_command("objects master"));
  EXPECT_TRUE(session.execute_command("d 1"));
  EXPECT_TRUE(session.line_breakpoints().empty());

  std::string frame_normal = lpcdbg::render_tui_frame(session, "p r", 3, 100, 30, 0);
  EXPECT_NE(frame_normal.find("/demo/combat.lpc"), std::string::npos);
  EXPECT_NE(frame_normal.find("assign_local r"), std::string::npos);
  EXPECT_NE(frame_normal.find("(lpcdbg)"), std::string::npos);

  std::string frame_narrow = lpcdbg::render_tui_frame(session, "long command here", 17, 60, 20, 0);
  EXPECT_FALSE(frame_narrow.empty());

  EXPECT_FALSE(session.execute_command("q"));
  EXPECT_TRUE(session.is_detached());
  EXPECT_TRUE(session.is_clean_detach());
}

TEST(DebugSessionTest, LocalRootCanonicalizesPathsAndGutterMarkers) {
  const std::string root = "/tmp/fake_mudlib";
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "source") {
      MockDapServer::send_resp(fd, req, true, {{"content", "int a = 1;\nint b = 2;\nreturn b;\n"}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      for (const auto& b : req["arguments"]["breakpoints"]) {
        res_bps.push_back({{"id", 1}, {"line", b["line"]}, {"verified", true}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0},
              {"name", "fn (/demo/combat)"},
              {"line", 2},
              {"source", {{"path", root + "/demo/combat.lpc"}, {"sourceReference", 1}}}}}}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.local_root = root + "/";
  opts.timeout_ms = 5000;

  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  EXPECT_EQ(session.to_mudlib_path(root + "\\demo\\combat.lpc"), "/demo/combat.lpc");

  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  EXPECT_TRUE(session.execute_command("b /demo/combat.lpc:2"));
  EXPECT_TRUE(session.execute_command("pause"));

  std::string tui = lpcdbg::render_tui_frame(session, "", 0, 80, 24, 0);
  EXPECT_NE(tui.find("/demo/combat.lpc"), std::string::npos);
  EXPECT_NE(tui.find("B+"), std::string::npos);
  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, SourceReadingAlwaysUsesDapNeverLocalDisk) {
  TempMudlibGuard tmp;
  std::string combat_src;
  {
    std::ifstream ifs(tmp.combat, std::ios::binary);
    std::getline(ifs, combat_src);
  }
  ASSERT_EQ(combat_src, "LOCAL_DISK_SENTINEL");

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "source") {
      const auto& args = req["arguments"];
      int sref = args.value("sourceReference", 0);
      std::string path = args.value("path", "");
      if (sref == 99) {
        MockDapServer::send_resp(fd, req, false, {}, "unknown sourceReference");
      } else if (path == "/demo/combat.lpc") {
        MockDapServer::send_resp(fd, req, true, {{"content", "DAP_SESSION_SOURCE\nint x = 1;\n"}});
      } else if (path == "/demo/other.lpc") {
        EXPECT_EQ(sref, 0);
        EXPECT_FALSE(args.contains("sourceReference"));
        MockDapServer::send_resp(fd, req, true, {{"content", "OTHER_DAP_FILE\nreturn 42;\n"}});
      } else {
        MockDapServer::send_resp(fd, req, false, {}, "cannot open file");
      }
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0},
              {"name", "fn (/demo/combat)"},
              {"line", 1},
              {"source", {{"path", tmp.root + "/demo/combat.lpc"}, {"sourceReference", 99}}}}}}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.local_root = tmp.root;
  opts.timeout_ms = 5000;

  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  EXPECT_TRUE(session.execute_command("pause"));

  std::string tui = lpcdbg::render_tui_frame(session, "", 0, 80, 24, 0);
  EXPECT_NE(tui.find("DAP_SESSION_SOURCE"), std::string::npos);
  EXPECT_EQ(tui.find("LOCAL_DISK_SENTINEL"), std::string::npos);

  EXPECT_TRUE(session.execute_command("list /demo/missing.lpc"));
  EXPECT_FALSE(session.last_command_ok());
  for (const auto& ol : session.output_lines()) {
    EXPECT_EQ(ol.text.find("LOCAL_FALLBACK_MUST_NOT_BE_READ"), std::string::npos);
  }

  EXPECT_TRUE(session.execute_command("list /demo/other.lpc:1"));
  EXPECT_TRUE(session.last_command_ok());
  bool saw_other = false;
  for (const auto& ol : session.output_lines()) {
    if (ol.text.find("OTHER_DAP_FILE") != std::string::npos) {
      saw_other = true;
    }
  }
  EXPECT_TRUE(saw_other);
  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, CanonicalBreakpointsFuncStopsAndFifoEvents) {
  std::vector<size_t> bp_batch_sizes;
  std::atomic<bool> fail_next_bp_sync{false};
  int next_bp_id = 1;
  std::atomic<int> source_calls{0};
  std::vector<int> active_bp_ids;
  std::atomic<int> src_version{1};

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      if (fail_next_bp_sync.load()) {
        MockDapServer::send_resp(fd, req, false, nullptr, "sync refused");
        return;
      }
      bp_batch_sizes.push_back(args["breakpoints"].size());
      active_bp_ids.clear();
      nlohmann::json res_bps = nlohmann::json::array();
      for (const auto& b : args["breakpoints"]) {
        int id = next_bp_id++;
        active_bp_ids.push_back(id);
        res_bps.push_back({{"id", id}, {"line", b["line"]}, {"verified", false}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "setFunctionBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      res_bps.push_back({{"id", 77}, {"verified", true}});
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "source") {
      ++source_calls;
      const char* content = (src_version.load() == 1)
                                ? "int l1;\nint l2;\nint l3;\nvoid create() {}\n"
                                : "int l1;\nint l2;\nint l3;\nvoid updated_create() {}\n";
      MockDapServer::send_resp(fd, req, true, {{"content", content}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0},
              {"name", "create (/demo/foo)"},
              {"line", 4},
              {"source", {{"path", "/demo/foo.lpc"}, {"sourceReference", 1}}}}}}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      // Emit breakpoint verified (using active DAP id) + output + function breakpoint stopped in FIFO order.
      int active_first_id = active_bp_ids.empty() ? 1 : active_bp_ids.front();
      MockDapServer::send_event(
          fd, "breakpoint",
          {{"reason", "changed"},
           {"breakpoint", {{"id", active_first_id}, {"verified", true}, {"line", 2}}}});
      MockDapServer::send_event(fd, "output", {{"category", "console"}, {"output", "Server note"}});
      MockDapServer::send_event(
          fd, "stopped",
          {{"reason", "function breakpoint"}, {"threadId", 1}, {"hitBreakpointIds", {77}}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  // Same canonical program referenced without and with .lpc must send BOTH breakpoints together.
  EXPECT_TRUE(session.execute_command("b /demo/foo:2"));
  EXPECT_TRUE(session.execute_command("b /demo/foo.lpc:4"));
  ASSERT_EQ(bp_batch_sizes.size(), 2u);
  EXPECT_EQ(bp_batch_sizes[0], 1u);
  EXPECT_EQ(bp_batch_sizes[1], 2u);
  ASSERT_EQ(session.line_breakpoints().size(), 2u);
  EXPECT_FALSE(session.line_breakpoints()[0].verified);
  EXPECT_FALSE(session.line_breakpoints()[1].verified);

  EXPECT_TRUE(session.execute_command("fb create"));
  EXPECT_TRUE(session.execute_command("pause"));

  ASSERT_EQ(session.line_breakpoints().size(), 2u);
  EXPECT_TRUE(session.line_breakpoints()[0].verified);
  EXPECT_FALSE(session.line_breakpoints()[1].verified);

  bool saw_func_bp = false;
  bool saw_output = false;
  for (const auto& ol : session.output_lines()) {
    if (ol.text.find("Function breakpoint 3") != std::string::npos) saw_func_bp = true;
    if (ol.text.find("Server note") != std::string::npos) saw_output = true;
  }
  EXPECT_TRUE(saw_func_bp);
  EXPECT_TRUE(saw_output);

  // Source pane must still be populated and show verified B+ markers on /demo/foo.lpc.
  std::string tui = lpcdbg::render_tui_frame(session, "", 0, 90, 24, 0);
  EXPECT_NE(tui.find("void create()"), std::string::npos);
  EXPECT_NE(tui.find("B+"), std::string::npos);
  int calls_before_extless = source_calls.load();
  EXPECT_GE(calls_before_extless, 1);

  // Adding an extensionless breakpoint on the loaded file must NOT blank current_source().
  EXPECT_TRUE(session.execute_command("b /demo/foo:1"));
  std::string tui_after_extless = lpcdbg::render_tui_frame(session, "", 0, 90, 24, 0);
  EXPECT_NE(tui_after_extless.find("void create()"), std::string::npos);

  // Repeat breakpoint invalidation evicts source_cache_ cleanly and reflects updated content.
  src_version.store(2);
  EXPECT_TRUE(session.execute_command("c"));
  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_TRUE(session.execute_command("list 1"));
  EXPECT_GT(source_calls.load(), calls_before_extless);
  std::string tui_updated = lpcdbg::render_tui_frame(session, "", 0, 90, 24, 0);
  EXPECT_NE(tui_updated.find("updated_create()"), std::string::npos);

  // Failed delete rolls back local breakpoints.
  fail_next_bp_sync.store(true);
  EXPECT_TRUE(session.execute_command("d 1"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_EQ(session.line_breakpoints().size(), 3u);
  fail_next_bp_sync.store(false);

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, AdversarialJsonSanitizerAndBoundarySafety) {
  // Terminal escape / C1 / UTF-8 smuggling / BiDi neutralization.
  EXPECT_EQ(lpcdbg::sanitize_cli_text("\x1b[31mred\x07"), " [31mred ");
  EXPECT_EQ(lpcdbg::sanitize_cli_text("\xC2\x1B]52;c;abcd\x07"), "? ]52;c;abcd ");
  EXPECT_EQ(lpcdbg::sanitize_cli_text("\xC2\x9B" "31m"), " 31m");
  EXPECT_EQ(lpcdbg::sanitize_cli_text("a\xE2\x80\xAE" "b"), "a b");
  EXPECT_EQ(lpcdbg::sanitize_cli_text("中文ok"), "中文ok");

  std::string clipped;
  int used = 0;
  lpcdbg::append_sanitized_clipped(clipped, "中文A", 4, used);
  EXPECT_EQ(clipped, "中文");
  EXPECT_EQ(used, 4);

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "fluffos/objects" || cmd == "fluffos/files") {
      // Missing expected array keys must NOT trigger nlohmann::json const operator[] UB.
      MockDapServer::send_resp(fd, req, true, nlohmann::json::object());
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      // Spoofed internal _closed event must be ignored; mistyped hitBreakpointIds must not throw.
      MockDapServer::send_event(fd, "_closed", {{"reason", "spoof"}});
      MockDapServer::send_event(
          fd, "stopped",
          {{"reason", "breakpoint"}, {"threadId", 1}, {"hitBreakpointIds", {nullptr}}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0},
              {"name", "fn"},
              {"line", 1005},
              {"instructionPointerReference", "0x[bad]"},
              {"source", {{"path", "/demo/long.lpc"}}}}}}});
    } else if (cmd == "disassemble") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"instructions",
            {{{"address", "0x]weird["},
              {"instructionBytes", "FF"},
              {"instruction", "bad_addr_brackets"},
              {"line", 1005}}}}});
    } else if (cmd == "source") {
      std::string big;
      for (int i = 1; i <= 1020; ++i) {
        big += "int v" + std::to_string(i) + " = " + std::to_string(i) + ";\n";
      }
      MockDapServer::send_resp(fd, req, true, {{"content", std::move(big)}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_TRUE(session.execute_command("files /"));
  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_TRUE(session.is_connected());
  EXPECT_TRUE(session.is_paused());

  // Numeric boundary / UB guards.
  EXPECT_TRUE(session.execute_command("list 2147483647"));
  EXPECT_TRUE(session.execute_command("wait inf"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("wait nan"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("d 4294967297"));
  EXPECT_FALSE(session.last_command_ok());

  EXPECT_TRUE(session.execute_command("layout split"));
  // Large dimension clamp, >=1000-line gutter, and weird ']' in disasm address must not crash.
  std::string big_frame = lpcdbg::render_tui_frame(session, "", 0, 2000, 1000, 0);
  EXPECT_FALSE(big_frame.empty());
  std::string compact_split = lpcdbg::render_tui_frame(session, "", 0, 80, 12, 0);
  EXPECT_FALSE(compact_split.empty());

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, BreakpointRejectionSetVarFallthroughAndEmptyFileList) {
  std::vector<std::pair<int, std::string>> set_var_calls;

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      int id = 1;
      for (const auto& b : args["breakpoints"]) {
        int line = b.value("line", 0);
        if (line == 4) {
          res_bps.push_back(
              {{"id", id++},
               {"line", line},
               {"verified", false},
               {"message", "unexpected trailing text in hitCondition: 'pending'"}});
        } else {
          res_bps.push_back({{"id", id++}, {"line", line}, {"verified", false}});
        }
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0}, {"name", "fn"}, {"line", 1}, {"source", {{"path", "/demo/empty.lpc"}}}}}}});
    } else if (cmd == "source") {
      MockDapServer::send_resp(fd, req, true, {{"content", ""}});
    } else if (cmd == "scopes") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"scopes",
            {{{"name", "Locals"}, {"variablesReference", 10}},
             {{"name", "Arguments"}, {"variablesReference", 20}}}}});
    } else if (cmd == "setVariable") {
      int vref = args.value("variablesReference", 0);
      std::string vname = args.value("name", "");
      std::string val = args.value("value", "");
      set_var_calls.emplace_back(vref, vname);
      if (vref == 10 && vname == "arg1") {
        MockDapServer::send_resp(fd, req, false, nullptr, "no such variable: " + vname);
      } else if (vref == 20 && vname == "arg1") {
        MockDapServer::send_resp(fd, req, true, {{"value", std::move(val)}, {"type", "int"}});
      } else {
        MockDapServer::send_resp(fd, req, false, nullptr, "variable is read-only");
      }
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  // Pending breakpoint without message succeeds; rejected breakpoint rolls back.
  EXPECT_TRUE(session.execute_command("b /demo/foo:2"));
  EXPECT_TRUE(session.last_command_ok());
  EXPECT_EQ(session.line_breakpoints().size(), 1u);

  EXPECT_TRUE(session.execute_command("b /demo/foo:4"));
  EXPECT_FALSE(session.last_command_ok());
  ASSERT_EQ(session.line_breakpoints().size(), 1u);
  EXPECT_EQ(session.line_breakpoints()[0].line, 2);

  EXPECT_TRUE(session.execute_command("pause"));

  // Empty file list output.
  size_t out_before_list = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("list /demo/empty.lpc"));
  EXPECT_TRUE(session.last_command_ok());
  bool saw_empty_file = false;
  for (size_t i = out_before_list; i < session.output_lines().size(); ++i) {
    if (session.output_lines()[i].text.find("(empty file:") != std::string::npos) {
      saw_empty_file = true;
    }
  }
  EXPECT_TRUE(saw_empty_file);

  // set <var> = <val>: falls through from Locals ("no such variable") to Arguments,
  // and stops on non-missing rejection without checking further scopes.
  EXPECT_TRUE(session.execute_command("set arg1 = 99"));
  EXPECT_TRUE(session.last_command_ok());
  ASSERT_EQ(set_var_calls.size(), 2u);
  EXPECT_EQ(set_var_calls[0].first, 10);
  EXPECT_EQ(set_var_calls[1].first, 20);

  EXPECT_TRUE(session.execute_command("set ro_var = 5"));
  EXPECT_FALSE(session.last_command_ok());
  ASSERT_EQ(set_var_calls.size(), 3u);
  EXPECT_EQ(set_var_calls[2].first, 10);

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(SyntaxTest, FloatLiteralsAfterOperatorsAndEmptyLine) {
  auto hl = lpcdbg::highlight_lpc_lines(
      {"", "foo(.5);", "x = -.5;", "arr[..5]", "arr[0..5]", "arr[0..<1]", "case 1..10:"});
  ASSERT_EQ(hl.size(), 7u);
  EXPECT_TRUE(hl[0].empty());

  auto has_token = [](const std::string& line, const std::vector<lpcdbg::StyledSpan>& spans,
                      lpcdbg::TokenKind kind, std::string_view expected) {
    for (const auto& sp : spans) {
      if (sp.kind == kind && lpcdbg::span_text(line, sp) == expected) {
        return true;
      }
    }
    return false;
  };
  EXPECT_TRUE(has_token("foo(.5);", hl[1], lpcdbg::TokenKind::Number, ".5"));
  EXPECT_TRUE(has_token("x = -.5;", hl[2], lpcdbg::TokenKind::Number, ".5"));

  EXPECT_TRUE(has_token("arr[..5]", hl[3], lpcdbg::TokenKind::Operator, "[.."));
  EXPECT_TRUE(has_token("arr[..5]", hl[3], lpcdbg::TokenKind::Number, "5"));
  EXPECT_FALSE(has_token("arr[..5]", hl[3], lpcdbg::TokenKind::Number, ".5"));

  EXPECT_TRUE(has_token("arr[0..5]", hl[4], lpcdbg::TokenKind::Number, "0"));
  EXPECT_TRUE(has_token("arr[0..5]", hl[4], lpcdbg::TokenKind::Operator, ".."));
  EXPECT_TRUE(has_token("arr[0..5]", hl[4], lpcdbg::TokenKind::Number, "5"));

  EXPECT_TRUE(has_token("arr[0..<1]", hl[5], lpcdbg::TokenKind::Number, "0"));
  EXPECT_TRUE(has_token("arr[0..<1]", hl[5], lpcdbg::TokenKind::Operator, "..<"));
  EXPECT_TRUE(has_token("arr[0..<1]", hl[5], lpcdbg::TokenKind::Number, "1"));

  EXPECT_TRUE(has_token("case 1..10:", hl[6], lpcdbg::TokenKind::Number, "1"));
  EXPECT_TRUE(has_token("case 1..10:", hl[6], lpcdbg::TokenKind::Operator, ".."));
  EXPECT_TRUE(has_token("case 1..10:", hl[6], lpcdbg::TokenKind::Number, "10"));
}

TEST(DebugSessionTest, CombiningCapBidiAndMidUtf8Cursor) {
  // Leading combining mark dropped; per-base combining marks capped at 2 across both sanitizers.
  std::string out;
  int used = 0;
  lpcdbg::append_sanitized_clipped(out, "\xCC\x80" "A\xCC\x80\xCC\x81\xCC\x82\xCC\x83", 10, used);
  EXPECT_EQ(out, "A\xCC\x80\xCC\x81");
  EXPECT_EQ(used, 1);

  EXPECT_EQ(lpcdbg::sanitize_cli_text("\xCC\x80" "A\xCC\x80\xCC\x81\xCC\x82\xCC\x83"),
            "A\xCC\x80\xCC\x81");

  // Arabic letter mark U+061C, ZWSP U+200B, U+2028, word joiner U+2060, BOM U+FEFF, tag U+E0001.
  EXPECT_EQ(lpcdbg::sanitize_cli_text(
                "a\xD8\x9C" "b\xE2\x80\x8B" "c\xE2\x80\xA8" "d\xE2\x81\xA0" "e\xEF\xBB\xBF" "f\xF3\xA0\x80\x81" "g"),
            "a b c d e f g");

  // Unicode 15 combining marks outside Latin block (Cyrillic U+0483) also zero-width and capped.
  std::string cyr_out;
  int cyr_used = 0;
  lpcdbg::append_sanitized_clipped(cyr_out, "B\xD2\x83\xD2\x83\xD2\x83\xD2\x83", 10, cyr_used);
  EXPECT_EQ(cyr_out, "B\xD2\x83\xD2\x83");
  EXPECT_EQ(cyr_used, 1);

  lpcdbg::SessionOptions opts;
  lpcdbg::DebugSession session(std::move(opts));
  // cursor_pos == 4 lands in the middle byte of multi-byte UTF-8 "中" in "b 中文".
  std::string frame = lpcdbg::render_tui_frame(session, "b 中文", 4, 80, 24, 0);
  EXPECT_FALSE(frame.empty());
  EXPECT_NE(frame.find("b 中文"), std::string::npos);
}

TEST(DebugSessionTest, MidRequestDisconnectIsUncleanDetach) {
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "fluffos/objects") {
      // Simulate server dropping TCP connection mid-request without replying.
      shutdown_sock(fd);
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_FALSE(session.is_connected());
  EXPECT_TRUE(session.is_detached());
  EXPECT_FALSE(session.is_clean_detach());

  session.disconnect();
  EXPECT_FALSE(session.is_clean_detach());
  for (const auto& ol : session.output_lines()) {
    EXPECT_EQ(ol.text.find("Detached cleanly"), std::string::npos);
  }
}

TEST(DebugSessionTest, StoppedBurstCoalescedAndHitIdBoundsSafe) {
  std::atomic<int> stack_calls{0};
  std::atomic<bool> emit_zero_id{false};

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      for (const auto& b : args["breakpoints"]) {
        // Omit "id" so local LineBp::dap_id stays 0.
        res_bps.push_back({{"line", b.value("line", 1)}, {"verified", false}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "stackTrace") {
      ++stack_calls;
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0}, {"name", "fn"}, {"line", 2}, {"source", {{"path", "/demo/foo.lpc"}}}}}}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "evaluate") {
      if (!emit_zero_id.load()) {
        for (int i = 0; i < 14; ++i) {
          MockDapServer::send_event(fd, "stopped", {{"reason", "step"}, {"threadId", 1}});
        }
        // Final event in burst carries an unsigned uint64 > INT64_MAX (would sign-wrap to -2 if buggy).
        MockDapServer::send_event(
            fd, "stopped",
            {{"reason", "breakpoint"}, {"threadId", 1}, {"hitBreakpointIds", {18446744073709551614ULL}}});
      } else {
        // Explicit id 0 must NOT spuriously match unassigned dap_id == 0 breakpoints.
        MockDapServer::send_event(
            fd, "stopped",
            {{"reason", "breakpoint"}, {"threadId", 1}, {"hitBreakpointIds", {0}}});
      }
      MockDapServer::send_resp(fd, req, true, {{"result", "1"}, {"type", "int"}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("b /demo/foo:2"));
  EXPECT_TRUE(session.execute_command("pause"));
  int stacks_after_pause = stack_calls.load();
  EXPECT_EQ(stacks_after_pause, 1);
  size_t log_after_pause = session.output_lines().size();

  // Trigger 15-event stopped burst ending in overflowing uint64 hitBreakpointId.
  EXPECT_TRUE(session.execute_command("p 1"));
  EXPECT_TRUE(session.process_events());
  EXPECT_EQ(stack_calls.load(), stacks_after_pause + 1);

  // Trigger stopped event with hitBreakpointIds: [0] while bp 1 has dap_id == 0.
  emit_zero_id.store(true);
  EXPECT_TRUE(session.execute_command("p 2"));
  EXPECT_TRUE(session.process_events());
  EXPECT_EQ(stack_calls.load(), stacks_after_pause + 2);

  for (size_t i = log_after_pause; i < session.output_lines().size(); ++i) {
    const auto& ol = session.output_lines()[i];
    EXPECT_EQ(ol.text.find("Breakpoint 1,"), std::string::npos);
    EXPECT_EQ(ol.text.find("Breakpoint -2,"), std::string::npos);
    EXPECT_EQ(ol.text.find("Breakpoint 0,"), std::string::npos);
  }

  EXPECT_FALSE(session.execute_command("q"));
}

#ifndef _WIN32
TEST(DebugSessionTest, DevNullStdinExitsCleanlyWithoutSpin) {
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone" ||
        cmd == "disconnect") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  struct StdinRestoreGuard {
    int saved = -1;
    ~StdinRestoreGuard() {
      if (saved >= 0) {
        if (::dup2(saved, STDIN_FILENO) < 0) {
          std::fprintf(stderr, "StdinRestoreGuard: dup2 failed: %s\n", std::strerror(errno));
        }
        ::close(saved);
      }
    }
  } guard{::dup(STDIN_FILENO)};
  ASSERT_GE(guard.saved, 0);

  int devnull = ::open("/dev/null", O_RDONLY);
  ASSERT_GE(devnull, 0);
  int dup_rc = ::dup2(devnull, STDIN_FILENO);
  ::close(devnull);
  ASSERT_GE(dup_rc, 0);

  int rc = lpcdbg::run_batch_or_pipe(session, {"files /"}, "", false, true);
  EXPECT_EQ(rc, 0);
}
#endif

TEST(DebugSessionTest, PendingEventsNotBlockedAndDisconnectDoesNotIssueRpcs) {
  std::atomic<int> stack_calls{0};
  std::atomic<int> thread_calls{0};

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone" ||
        cmd == "disconnect") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      ++thread_calls;
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "stackTrace") {
      ++stack_calls;
      MockDapServer::send_resp(fd, req, true, {{"stackFrames", nlohmann::json::array()}});
    } else if (cmd == "fluffos/objects") {
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
      MockDapServer::send_resp(fd, req, true, {{"objects", nlohmann::json::array()}, {"total", 0}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  int threads_after_attach = thread_calls.load();

  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_TRUE(session.has_pending_events());

  session.disconnect();
  EXPECT_FALSE(session.has_pending_events());
  EXPECT_EQ(stack_calls.load(), 0);
  EXPECT_EQ(thread_calls.load(), threads_after_attach);
  EXPECT_TRUE(session.is_clean_detach());
}

TEST(DebugSessionTest, BreakpointBurstCoalescesSourceFetchAndLogCapsNewlines) {
  std::atomic<int> source_calls{0};
  std::atomic<bool> burst_on_pause{false};
  int next_bp_id = 1;
  std::vector<int> bp_ids;

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      bp_ids.clear();
      nlohmann::json res_bps = nlohmann::json::array();
      for (const auto& b : args["breakpoints"]) {
        int id = next_bp_id++;
        bp_ids.push_back(id);
        res_bps.push_back({{"id", id}, {"line", b.value("line", 1)}, {"verified", false}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "source") {
      ++source_calls;
      MockDapServer::send_resp(fd, req, true, {{"content", "int a;\nint b;\nint c;\nint d;\n"}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      if (burst_on_pause.load()) {
        for (int i = 0; i < 10; ++i) {
          int id = bp_ids.empty() ? 1 : bp_ids[static_cast<size_t>(i) % bp_ids.size()];
          MockDapServer::send_event(
              fd, "breakpoint",
              {{"reason", "changed"}, {"breakpoint", {{"id", id}, {"verified", true}}}});
        }
      }
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0}, {"name", "fn"}, {"line", 2}, {"source", {{"path", "/demo/foo.lpc"}}}}}}});
    } else if (cmd == "evaluate") {
      for (int i = 0; i < 15; ++i) {
        int id = bp_ids.empty() ? 1 : bp_ids[static_cast<size_t>(i) % bp_ids.size()];
        MockDapServer::send_event(
            fd, "breakpoint", {{"reason", "changed"}, {"breakpoint", {{"id", id}, {"verified", true}}}});
      }
      std::string flood;
      flood.reserve(5000);
      for (int i = 0; i < 2500; ++i) {
        flood += "x\n";
      }
      MockDapServer::send_event(fd, "output", {{"category", "console"}, {"output", std::move(flood)}});
      MockDapServer::send_resp(fd, req, true, {{"result", "1"}, {"type", "int"}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("b /demo/foo:2"));
  EXPECT_TRUE(session.execute_command("b /demo/foo:4"));
  EXPECT_TRUE(session.execute_command("pause"));
  int sources_before = source_calls.load();

  EXPECT_TRUE(session.execute_command("p 1"));
  EXPECT_TRUE(session.process_events());
  EXPECT_EQ(source_calls.load(), sources_before + 1);

  bool saw_trunc = false;
  for (const auto& ol : session.output_lines()) {
    if (ol.text.find("[additional lines truncated]") != std::string::npos) {
      saw_trunc = true;
    }
  }
  EXPECT_TRUE(saw_trunc);

  // Verify wait_for_stop() also coalesces breakpoint bursts emitted before "stopped".
  burst_on_pause.store(true);
  int sources_before_pause = source_calls.load();
  EXPECT_TRUE(session.execute_command("c"));
  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_EQ(source_calls.load(), sources_before_pause + 1);

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, BreakpointClausesIfHitLogAndRunningEvalWork) {
  std::vector<nlohmann::json> sent_line_bps;
  std::vector<nlohmann::json> sent_func_bps;
  std::atomic<bool> saw_fluffos_eval{false};
  std::atomic<bool> saw_repl_eval{false};
  std::atomic<int> vars_mode{0};  // 2: return empty stackFrames from stackTrace

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      int id = 1;
      for (const auto& b : args["breakpoints"]) {
        res_bps.push_back({{"id", id++}, {"line", b.value("line", 1)}, {"verified", true}});
      }
      sent_line_bps.push_back(std::move(args));
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "setFunctionBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      int id = 100;
      for (const auto& b : args["breakpoints"]) {
        (void)b;
        res_bps.push_back({{"id", id++}, {"verified", true}});
      }
      sent_func_bps.push_back(std::move(args));
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "fluffos/eval") {
      saw_fluffos_eval.store(true);
      MockDapServer::send_resp(fd, req, true,
                               {{"result", "42"}, {"type", "int"}, {"variablesReference", 0}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "evaluate") {
      if (args.value("context", "") == "repl") saw_repl_eval.store(true);
      int const vref = (args.value("expression", "") == "arr20") ? 700
                       : (args.value("expression", "") == "arr21") ? 701
                                                                   : 0;
      MockDapServer::send_resp(fd, req, true,
                               {{"result", "5"}, {"type", "int"}, {"variablesReference", vref}});
    } else if (cmd == "variables") {
      int const vref = args.value("variablesReference", 0);
      int const req_count = args.value("count", 0);
      int const total = (vref == 700) ? 20 : (vref == 701 ? 21 : 0);
      nlohmann::json arr = nlohmann::json::array();
      for (int k = 0; k < total && k < req_count; k++) {
        arr.push_back({{"name", "[" + std::to_string(k) + "]"},
                       {"value", std::to_string(k)},
                       {"type", "int"},
                       {"variablesReference", 0}});
      }
      MockDapServer::send_resp(fd, req, true, {{"variables", std::move(arr)}});
    } else if (cmd == "stackTrace") {
      if (vars_mode.load() == 2) {
        MockDapServer::send_resp(fd, req, true, {{"stackFrames", nlohmann::json::array()}});
      } else {
        MockDapServer::send_resp(
            fd, req, true,
            {{"stackFrames",
              {{{"id", 0}, {"name", "fn"}, {"line", 4}, {"source", {{"path", "/demo/foo.lpc"}}}}}}});
      }
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  // Running eval works without pausing via fluffos/eval.
  EXPECT_TRUE(session.execute_command("eval sizeof(objects())"));
  EXPECT_TRUE(saw_fluffos_eval.load());

  // Quoted log allows trailing if/hit; keywords inside strings/parens are ignored.
  EXPECT_TRUE(session.execute_command(
      "b /demo/foo.lpc:4 if s == \"log hit\" && (a > 0) hit >= 2 log \"a={a}\""));
  EXPECT_TRUE(session.execute_command("b /demo/foo.lpc:8 log unquoted hit {x} if {y}"));
  EXPECT_TRUE(session.execute_command("fb add if x > 1 log \"fn {x}\""));

  ASSERT_FALSE(sent_line_bps.empty());
  const auto& last_lbps = sent_line_bps.back()["breakpoints"];
  ASSERT_EQ(last_lbps.size(), 2u);
  EXPECT_EQ(last_lbps[0]["condition"], "s == \"log hit\" && (a > 0)");
  EXPECT_EQ(last_lbps[0]["hitCondition"], ">= 2");
  EXPECT_EQ(last_lbps[0]["logMessage"], "a={a}");
  EXPECT_EQ(last_lbps[1]["logMessage"], "unquoted hit {x} if {y}");

  ASSERT_FALSE(sent_func_bps.empty());
  const auto& last_fbps = sent_func_bps.back()["breakpoints"];
  ASSERT_EQ(last_fbps.size(), 1u);
  EXPECT_EQ(last_fbps[0]["condition"], "x > 1");
  EXPECT_EQ(last_fbps[0]["logMessage"], "fn {x}");

  // Invalid / duplicate / missing-target clauses rejected cleanly.
  EXPECT_TRUE(session.execute_command("b /demo/foo.lpc:5 if"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("b /demo/foo.lpc:5 log \"hi\" if x > 0 if y > 0"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("b /demo/foo.lpc:5 log \"hi\" log \"dup\""));
  EXPECT_FALSE(session.last_command_ok());

  size_t const fbp_before = sent_func_bps.size();
  EXPECT_TRUE(session.execute_command("b if x > 0"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("b log \"hi\""));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("b hit >= 3"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_TRUE(session.execute_command("fb if x > 0"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_EQ(sent_func_bps.size(), fbp_before);

  // Bare `fb log` / `b hit` remain valid function breakpoint targets.
  EXPECT_TRUE(session.execute_command("fb log"));
  EXPECT_TRUE(session.last_command_ok());
  EXPECT_EQ(sent_func_bps.size(), fbp_before + 1);
  ASSERT_EQ(sent_func_bps.back()["breakpoints"].back()["name"], "log");

  EXPECT_TRUE(session.execute_command("i b"));
  bool saw_bp_info = false;
  for (const auto& ol : session.output_lines()) {
    if (ol.text.find("if s == \"log hit\"") != std::string::npos) saw_bp_info = true;
  }
  EXPECT_TRUE(saw_bp_info);

  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_TRUE(session.execute_command("p a + b"));
  EXPECT_TRUE(saw_repl_eval.load());

  // Exact 20-element container must NOT print truncation notice; 21-element DOES.
  auto count_trunc = [&](size_t start_idx) {
    bool saw = false;
    for (size_t k = start_idx; k < session.output_lines().size(); k++) {
      if (session.output_lines()[k].text.find("(more elements truncated)") != std::string::npos) {
        saw = true;
      }
    }
    return saw;
  };
  size_t off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("p arr20"));
  EXPECT_FALSE(count_trunc(off));
  off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("p arr21"));
  EXPECT_TRUE(count_trunc(off));

  // Quoted log with embedded newline/quote escapes cleanly in `info breakpoints`.
  EXPECT_TRUE(session.execute_command(R"(b /demo/foo.lpc:9 log "q=\"ok\"\nline2")"));
  off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("i b"));
  bool saw_escaped_log = false;
  for (size_t k = off; k < session.output_lines().size(); k++) {
    if (session.output_lines()[k].text.find(R"(log "q=\"ok\"\nline2")") != std::string::npos) {
      saw_escaped_log = true;
    }
  }
  EXPECT_TRUE(saw_escaped_log);

  // While paused with no frame selected (empty stackTrace), `p` refuses instead of falling back.
  EXPECT_TRUE(session.execute_command("c"));
  vars_mode.store(2);
  EXPECT_TRUE(session.execute_command("pause"));
  saw_fluffos_eval.store(false);
  off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("p 1 + 1"));
  EXPECT_FALSE(session.last_command_ok());
  EXPECT_FALSE(saw_fluffos_eval.load());
  bool saw_no_frame = false;
  for (size_t k = off; k < session.output_lines().size(); k++) {
    if (session.output_lines()[k].text.find("No frame selected") != std::string::npos) {
      saw_no_frame = true;
    }
  }
  EXPECT_TRUE(saw_no_frame);

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, BatchPipeInitialQuitReturnsNonZeroAfterUncleanDisconnect) {
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "fluffos/objects") {
      shutdown_sock(fd);
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  int rc = lpcdbg::run_batch_or_pipe(session, {"objects", "q"}, "", false, true);
  EXPECT_EQ(rc, 1);
}

TEST(DebugSessionTest, HalfPausedAfterNonRpcStopRefreshesFramesOnInspect) {
  std::atomic<int> stop_seq{0};
  std::atomic<int> stack_calls{0};

  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone" ||
        cmd == "continue" || cmd == "disconnect") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "fluffos/objects") {
      // Queue a stopped event right before the response so a non-RPC process_events(false) consumes
      // it into a half-paused state without issuing stackTrace/threads.
      ++stop_seq;
      MockDapServer::send_event(fd, "stopped", {{"reason", "breakpoint"}, {"threadId", 1}});
      MockDapServer::send_resp(fd, req, true, {{"objects", nlohmann::json::array()}, {"total", 0}});
    } else if (cmd == "stackTrace") {
      int const cur = ++stack_calls;
      int const line = (stop_seq.load() == 1) ? 4 : 5;
      (void)cur;
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0},
              {"name", "combat::hit"},
              {"line", line},
              {"instructionPointerReference", "0x140000010"},
              {"source", {{"path", "/demo/combat.lpc"}}}}}}});
    } else if (cmd == "scopes") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"scopes",
            {{{"name", "Locals"}, {"variablesReference", 10}, {"namedVariables", 1}}}}});
    } else if (cmd == "variables") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"variables", {{{"name", "dmg"}, {"value", "15"}, {"type", "int"}}}}});
    } else if (cmd == "evaluate") {
      EXPECT_TRUE(req["arguments"].contains("frameId"));
      MockDapServer::send_resp(fd, req, true, {{"result", "15"}, {"type", "int"}});
    } else if (cmd == "disassemble") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"instructions",
            {{{"address", "0x140000010"},
              {"instructionBytes", "10"},
              {"instruction", "const1"},
              {"line", 5},
              {"location", {{"path", "/demo/combat.lpc"}}}}}}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.timeout_ms = 5000;
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;

  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_TRUE(session.process_events(false));
  ASSERT_TRUE(session.is_paused());
  ASSERT_TRUE(session.frames().empty());
  EXPECT_EQ(stack_calls.load(), 0);

  // Inspecting locals immediately after a non-RPC stop must hydrate frames first instead of
  // failing with "No selected paused frame.".
  size_t off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("info locals"));
  EXPECT_TRUE(session.last_command_ok());
  EXPECT_EQ(stack_calls.load(), 1);
  ASSERT_EQ(session.frames().size(), 1u);
  bool saw_dmg = false;
  for (size_t i = off; i < session.output_lines().size(); ++i) {
    if (session.output_lines()[i].text.find("dmg = 15") != std::string::npos) {
      saw_dmg = true;
    }
  }
  EXPECT_TRUE(saw_dmg);

  // `p` while half-paused after non-RPC stop must also refresh frames so frameId is included.
  EXPECT_TRUE(session.execute_command("c"));
  EXPECT_FALSE(session.is_paused());
  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_TRUE(session.process_events(false));
  ASSERT_TRUE(session.is_paused());
  ASSERT_TRUE(session.frames().empty());
  EXPECT_TRUE(session.execute_command("p dmg"));
  EXPECT_TRUE(session.last_command_ok());
  EXPECT_EQ(stack_calls.load(), 2);

  // Direct set_layout(Split) while half-paused must hydrate frames and populate disassembly.
  EXPECT_TRUE(session.execute_command("c"));
  EXPECT_TRUE(session.execute_command("objects"));
  EXPECT_TRUE(session.process_events(false));
  ASSERT_TRUE(session.is_paused());
  ASSERT_TRUE(session.frames().empty());
  session.set_layout(lpcdbg::LayoutMode::Split);
  EXPECT_EQ(stack_calls.load(), 3);
  EXPECT_FALSE(session.frames().empty());
  EXPECT_FALSE(session.disasm().empty());

  EXPECT_FALSE(session.execute_command("q"));
}

TEST(DebugSessionTest, DisconnectFailsUncleanlyWhenServerDropsMidDisconnect) {
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    if (cmd == "initialize" || cmd == "attach" || cmd == "configurationDone") {
      MockDapServer::send_resp(fd, req, true, {});
      if (cmd == "attach") MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "disconnect") {
      shutdown_sock(fd);
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.timeout_ms = 5000;
  lpcdbg::DebugSession session(std::move(opts));
  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  ASSERT_TRUE(session.is_attached());

  session.disconnect();
  EXPECT_TRUE(session.is_detached());
  EXPECT_FALSE(session.is_clean_detach());
  EXPECT_FALSE(session.disconnect_reason().empty());
  for (const auto& ol : session.output_lines()) {
    EXPECT_EQ(ol.text.find("Detached cleanly"), std::string::npos);
  }
}

TEST(DebugSessionTest, ReconnectResetsAllSessionState) {
  std::atomic<int> conn_gen{0};
  MockDapServer server([&](const nlohmann::json& req, SockFd fd) {
    std::string cmd = req.value("command", "");
    const auto args = req.value("arguments", nlohmann::json::object());
    if (cmd == "initialize") {
      ++conn_gen;
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "attach") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "initialized", {});
    } else if (cmd == "configurationDone" || cmd == "disconnect") {
      MockDapServer::send_resp(fd, req, true, {});
    } else if (cmd == "threads") {
      MockDapServer::send_resp(fd, req, true, {{"threads", {{{"id", 1}, {"name", "LPC"}}}}});
    } else if (cmd == "setBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      int bid = 1;
      for (const auto& b : args["breakpoints"]) {
        res_bps.push_back({{"id", bid++}, {"line", b.value("line", 1)}, {"verified", true}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "setFunctionBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      int bid = 100;
      for (size_t i = 0; i < args["breakpoints"].size(); ++i) {
        res_bps.push_back({{"id", bid++}, {"verified", true}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", std::move(res_bps)}});
    } else if (cmd == "pause") {
      MockDapServer::send_resp(fd, req, true, {});
      MockDapServer::send_event(fd, "stopped", {{"reason", "pause"}, {"threadId", 1}});
    } else if (cmd == "stackTrace") {
      MockDapServer::send_resp(
          fd, req, true,
          {{"stackFrames",
            {{{"id", 0}, {"name", "old_fn"}, {"line", 2}, {"source", {{"path", "/demo/old.lpc"}}}}}}});
    } else if (cmd == "source") {
      std::string text = (conn_gen.load() == 1) ? "int old_v = 1;\nint old_fn() { return old_v; }\n"
                                                : "// new source v2\nint new_fn() { return 2; }\n";
      MockDapServer::send_resp(fd, req, true, {{"content", text}});
    } else if (cmd == "evaluate" || cmd == "fluffos/eval") {
      MockDapServer::send_resp(fd, req, true, {{"result", "42"}, {"type", "int"}});
    } else {
      MockDapServer::send_resp(fd, req, true, {});
    }
  });

  lpcdbg::SessionOptions opts;
  opts.host = "127.0.0.1";
  opts.port = server.port();
  opts.timeout_ms = 5000;
  lpcdbg::DebugSession session(std::move(opts));
  session.set_eager_source_fetch(true);

  std::string err;
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  EXPECT_TRUE(session.execute_command("b /demo/old.lpc:2"));
  EXPECT_TRUE(session.execute_command("fb old_fn"));
  EXPECT_TRUE(session.execute_command("pause"));
  EXPECT_TRUE(session.execute_command("p old_v"));
  ASSERT_EQ(session.line_breakpoints().size(), 1u);
  ASSERT_EQ(session.func_breakpoints().size(), 1u);
  ASSERT_TRUE(session.is_paused());
  ASSERT_FALSE(session.frames().empty());
  ASSERT_EQ(session.current_file(), "/demo/old.lpc");
  ASSERT_NE(session.current_source(), nullptr);
  EXPECT_FALSE(session.execute_command("q"));
  ASSERT_TRUE(session.is_detached());
  ASSERT_TRUE(session.is_clean_detach());

  // Reconnecting the same DebugSession must wipe breakpoints, frames, source cache, and $n counter.
  ASSERT_TRUE(session.connect_and_attach(err)) << err;
  EXPECT_TRUE(session.is_attached());
  EXPECT_FALSE(session.is_detached());
  EXPECT_FALSE(session.is_paused());
  EXPECT_TRUE(session.disconnect_reason().empty());
  EXPECT_TRUE(session.line_breakpoints().empty());
  EXPECT_TRUE(session.func_breakpoints().empty());
  EXPECT_TRUE(session.frames().empty());
  EXPECT_TRUE(session.disasm().empty());
  EXPECT_TRUE(session.current_file().empty());
  EXPECT_EQ(session.current_source(), nullptr);

  size_t eval_off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("p 1"));
  bool saw_reset_counter = false;
  for (size_t i = eval_off; i < session.output_lines().size(); ++i) {
    if (session.output_lines()[i].text.find("$1 = 42") != std::string::npos) {
      saw_reset_counter = true;
    }
  }
  EXPECT_TRUE(saw_reset_counter);

  size_t off = session.output_lines().size();
  EXPECT_TRUE(session.execute_command("l /demo/old.lpc:1"));
  bool saw_v2_source = false;
  for (size_t i = off; i < session.output_lines().size(); ++i) {
    if (session.output_lines()[i].text.find("// new source v2") != std::string::npos) {
      saw_v2_source = true;
    }
  }
  EXPECT_TRUE(saw_v2_source);

  EXPECT_FALSE(session.execute_command("q"));
}

}  // namespace

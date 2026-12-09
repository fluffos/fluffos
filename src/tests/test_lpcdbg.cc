#include <gtest/gtest.h>

#include "lpcdbg/dap_client.h"
#include "lpcdbg/session.h"
#include "lpcdbg/syntax.h"
#include "lpcdbg/tui.h"

#include <atomic>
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
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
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
    // Ensure Winsock initialized on Windows via a temporary DapClient object.
    lpcdbg::DapClient winsock_anchor;
    (void)winsock_anchor;

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_NE(listen_fd_, kBadSock);

    int yes = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&yes),
               sizeof(yes));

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
    stop_ = true;
    shutdown_sock(listen_fd_);
    close_sock(listen_fd_);
    listen_fd_ = kBadSock;
    {
      std::lock_guard<std::mutex> lk(mu_);
      if (client_fd_ != kBadSock) {
        shutdown_sock(client_fd_);
        close_sock(client_fd_);
        client_fd_ = kBadSock;
      }
    }
    if (th_.joinable()) th_.join();
  }

  int port() const { return port_; }

  static void send_msg(SockFd fd, const nlohmann::json& msg) {
    std::string wire = lpcdbg::encode_dap_frame(msg);
    size_t off = 0;
    while (off < wire.size()) {
      int n = static_cast<int>(
          ::send(fd, wire.data() + off, static_cast<int>(wire.size() - off), 0));
      if (n <= 0) break;
      off += static_cast<size_t>(n);
    }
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
    while (!stop_.load()) {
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

  // Feed 1 byte at a time to verify partial-header and partial-body handling.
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

TEST(DapFramingTest, RejectsMalformedHeadersAndOversizedPayload) {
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
    if (sp.text == "async" && sp.kind == lpcdbg::TokenKind::Keyword) saw_async = true;
    if (sp.text == "call_out" && sp.kind == lpcdbg::TokenKind::Function) saw_call_out = true;
    if (sp.text == "\"hi \\\"quoted\\\"\"" && sp.kind == lpcdbg::TokenKind::String) saw_str = true;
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
  lpcdbg::DebugSession session(opts);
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
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", res_bps}});
    } else if (cmd == "setFunctionBreakpoints") {
      nlohmann::json res_bps = nlohmann::json::array();
      for (size_t i = 0; i < args["breakpoints"].size(); ++i) {
        res_bps.push_back({{"id", next_bp_id++}, {"verified", false}});
      }
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", res_bps}});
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
            {{{"name", "Locals"}, {"variablesReference", 101}},
             {{"name", "Object variables"}, {"variablesReference", 102}}}}});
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
              {"location", {{"path", "/demo/combat.lpc"}}}}}}});
    } else if (cmd == "next") {
      if (args.value("granularity", "") == "instruction") {
        pc = "0x14000001b";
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

  lpcdbg::DebugSession session(opts);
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
  EXPECT_TRUE(session.execute_command("thread 1"));
  EXPECT_FALSE(stopped_on_thread2);

  EXPECT_TRUE(session.execute_command("layout split"));
  EXPECT_EQ(session.layout(), lpcdbg::LayoutMode::Split);
  EXPECT_TRUE(session.execute_command("si"));
  EXPECT_EQ(session.current_frame()->ip_ref, "0x14000001b");

  // Empty line repeats `si` -> sends next(instruction) again without error.
  EXPECT_TRUE(session.execute_command(""));

  EXPECT_TRUE(session.execute_command("catch uncaught"));
  EXPECT_TRUE(session.execute_command("objects master"));
  EXPECT_TRUE(session.execute_command("d 1"));
  EXPECT_TRUE(session.line_breakpoints().empty());

  // Render TUI across normal and narrow terminal sizes.
  std::string frame_normal = lpcdbg::render_tui_frame(session, "p r", 3, 100, 30, 0);
  EXPECT_NE(frame_normal.find("/demo/combat.lpc"), std::string::npos);
  EXPECT_NE(frame_normal.find("assign_local r"), std::string::npos);
  EXPECT_NE(frame_normal.find("(lpcdbg)"), std::string::npos);

  std::string frame_narrow = lpcdbg::render_tui_frame(session, "long command here", 17, 60, 20, 0);
  EXPECT_FALSE(frame_narrow.empty());

  // Quit returns false and disconnects cleanly.
  EXPECT_FALSE(session.execute_command("q"));
  EXPECT_TRUE(session.is_detached());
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
      MockDapServer::send_resp(fd, req, true, {{"breakpoints", res_bps}});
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

  lpcdbg::DebugSession session(opts);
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
    root = base + "/lpcdbg_dap_only_test";
    demo = root + "/demo";
    combat = demo + "/combat.lpc";
    missing = demo + "/missing.lpc";
#ifdef _WIN32
    ::_mkdir(root.c_str());
    ::_mkdir(demo.c_str());
#else
    ::mkdir(root.c_str(), 0755);
    ::mkdir(demo.c_str(), 0755);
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
    std::remove(combat.c_str());
    std::remove(missing.c_str());
#ifdef _WIN32
    ::_rmdir(demo.c_str());
    ::_rmdir(root.c_str());
#else
    ::rmdir(demo.c_str());
    ::rmdir(root.c_str());
#endif
  }
};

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

  lpcdbg::DebugSession session(opts);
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

}  // namespace

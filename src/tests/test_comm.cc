#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "base/package_api.h"
#include "mainlib.h"
#include "comm.h"
#include "interactive.h"
#include "net/telnet.h"
#include "net/transport.h"
#include "packages/core/ed.h"
#include "user.h"
#include "vm/internal/base/efun_args_inline.h"
#include "vm/internal/base/vm_stack.h"

int replace_interactive(object_t* ob, object_t* obfrom);

namespace {

constexpr char kIAC = static_cast<char>(255);
constexpr char kWONT = static_cast<char>(252);
constexpr char kDO = static_cast<char>(253);
constexpr char kECHO = 1;
constexpr char kSGA = 3;

bool has_telnet_cmd(const std::string& wire, char cmd, char opt) {
  std::string const pat = {kIAC, cmd, opt};
  return wire.find(pat) != std::string::npos;
}

template <typename F>
void RunGuarded(F&& fn) {
  error_context_t econ{};
  save_context(&econ);
  try {
    fn();
  } catch (...) {
    restore_context(&econ);
    ADD_FAILURE() << "unexpected error() during test";
    return;
  }
  pop_context(&econ);
}

struct TransportLog {
  bool closed = false;
  int scheduled = 0;
  std::string written;
};

class LoggingTransport final : public Transport {
 public:
  explicit LoggingTransport(TransportLog* log) : log_(log) {}
  void write(const char* data, size_t len) override { log_->written.append(data, len); }
  int flush() override { return 0; }
  void schedule_command() override { log_->scheduled++; }
  void close() override { log_->closed = true; }

 private:
  TransportLog* log_;
};

void remove_temp_file(const std::string& path) noexcept {
  if (std::remove(path.c_str()) != 0 && errno != ENOENT) {
    ADD_FAILURE() << "remove(" << path << "): " << std::strerror(errno);
  }
}

void cleanup_user(object_t*& ob) {
  if (!ob) return;
  RunGuarded([&] {
    if (ob->interactive) {
      remove_interactive(ob, 0);
    }
    if (!(ob->flags & O_DESTRUCTED)) {
      destruct_object(ob);
    }
  });
  ob = nullptr;
}

}  // namespace

class CommTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    ASSERT_EQ(chdir(TESTSUITE_DIR), 0);
    auto* base = init_main("etc/config.test");
    (void)base;
    vm_start();
  }

  void SetUp() override {
    clear_state();
    outoftime = 0;
  }

  void TearDown() override {
    outoftime = 0;
    clear_state();
    RunGuarded([] { remove_destructed_objects(); });
  }

  interactive_t* fabricate_interactive(object_t* ob, int conn_type = PORT_TYPE_ASCII) {
    interactive_t* ip = user_add();
    ip->ob = ob;
    ip->prompt = "> ";
    ip->phase = ConnPhase::Attached;
    ip->connection_type = conn_type;
    comm_reset_apply_cache(ip);
    ob->interactive = ip;
    ob->flags |= O_ONCE_INTERACTIVE;
    add_ref(ob, "CommTest::fabricate_interactive");
    return ip;
  }

  interactive_t* fabricate_telnet_interactive(object_t* ob, TransportLog* log) {
    interactive_t* ip = fabricate_interactive(ob, PORT_TYPE_TELNET);
    ip->transport = new LoggingTransport(log);
    ip->telnet = net_telnet_init(ip);
    return ip;
  }

  interactive_t* fabricate_ascii_interactive(object_t* ob, TransportLog* log) {
    interactive_t* ip = fabricate_interactive(ob, PORT_TYPE_ASCII);
    ip->transport = new LoggingTransport(log);
    return ip;
  }
};

#ifdef F_GET_CHAR
TEST_F(CommTest, GetCharFromNonInteractiveDaemonLeavesCharmode) {
  object_t* user = nullptr;
  object_t* daemon = nullptr;
  RunGuarded([&] {
    user = load_object_from_source("int dummy() { return 1; }\n", "comm_gc_daemon_user", 1);
    daemon = load_object_from_source(
        "string got = \"\";\n"
        "void cb(string s) { got = s; }\n"
        "void arm() { get_char(\"cb\"); }\n"
        "string query_got() { return got; }\n",
        "comm_gc_daemon_src", 1);
  });
  ASSERT_NE(user, nullptr);
  ASSERT_NE(daemon, nullptr);
  DEFER {
    cleanup_user(user);
    cleanup_user(daemon);
  };

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(user, &log);
  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("arm", daemon, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_EQ(daemon->interactive, nullptr);
  ASSERT_TRUE(ip->iflags & SINGLE_CHAR);
  ASSERT_EQ(ip->input_owner, InputOwner::GetChar);

  // Client ACKs WILL SGA so libtelnet Q-FSM transitions to Q_YES and later emits WONT SGA.
  std::string const ack_sga = {kIAC, kDO, kSGA};
  RunGuarded([&] { comm_telnet_received(ip, ack_sga.data(), ack_sga.size()); });
  log.written.clear();

  RunGuarded([&] {
    comm_telnet_received(ip, "k", 1);
    process_user_command(ip);
  });

  EXPECT_FALSE(ip->iflags & SINGLE_CHAR);
  EXPECT_EQ(ip->input_owner, InputOwner::None);
  EXPECT_TRUE(has_telnet_cmd(log.written, kWONT, kSGA));

  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_got", daemon, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  ASSERT_EQ(ret->type, T_STRING);
  EXPECT_STREQ(ret->u.string, "k");
}

TEST_F(CommTest, GetCharFromOtherInteractiveDoesNotCorruptCaller) {
  object_t* p = nullptr;
  object_t* q = nullptr;
  RunGuarded([&] {
    p = load_object_from_source("int p_tag;\n", "comm_gc_other_p", 1);
    q = load_object_from_source(
        "string got = \"\";\n"
        "void cb(string s) { got = s; }\n"
        "void arm() { get_char(\"cb\"); }\n"
        "string query_got() { return got; }\n",
        "comm_gc_other_q", 1);
  });
  ASSERT_NE(p, nullptr);
  ASSERT_NE(q, nullptr);
  DEFER {
    cleanup_user(p);
    cleanup_user(q);
  };

  TransportLog p_log;
  TransportLog q_log;
  interactive_t* p_ip = fabricate_telnet_interactive(p, &p_log);
  interactive_t* q_ip = fabricate_telnet_interactive(q, &q_log);

  RunGuarded([&] {
    save_command_giver(p);
    safe_apply("arm", q, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_TRUE(p_ip->iflags & SINGLE_CHAR);
  ASSERT_FALSE(q_ip->iflags & SINGLE_CHAR);

  std::string const ack_sga = {kIAC, kDO, kSGA};
  RunGuarded([&] { comm_telnet_received(p_ip, ack_sga.data(), ack_sga.size()); });
  RunGuarded([&] { comm_telnet_received(q_ip, ack_sga.data(), ack_sga.size()); });
  p_log.written.clear();
  q_log.written.clear();

  // Populate typed-ahead line in q's input buffer that must NOT be clobbered when p finishes.
  std::string const q_buf = "untouched\n";
  q_ip->text_end = static_cast<int>(q_buf.copy(q_ip->text, q_buf.size()));
  q_ip->iflags |= CMD_IN_BUF;

  RunGuarded([&] {
    comm_telnet_received(p_ip, "z", 1);
    process_user_command(p_ip);
  });

  EXPECT_FALSE(p_ip->iflags & SINGLE_CHAR);
  EXPECT_TRUE(has_telnet_cmd(p_log.written, kWONT, kSGA));
  EXPECT_FALSE(has_telnet_cmd(q_log.written, kWONT, kSGA));
  EXPECT_TRUE(q_ip->iflags & CMD_IN_BUF);
  EXPECT_EQ(std::string(q_ip->text + q_ip->text_start, q_ip->text_end - q_ip->text_start),
            "untouched\n");

  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_got", q, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  ASSERT_EQ(ret->type, T_STRING);
  EXPECT_STREQ(ret->u.string, "z");
}

TEST_F(CommTest, GetCharTargetDestructedOrExecStillLeavesCharmode) {
  // Part A: destructed sent->ob restores linemode/echo on the live user and falls through to
  // normal input processing.
  object_t* user = nullptr;
  object_t* helper = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string *seen = ({});\n"
        "int process_input(string s) { seen += ({ s }); return 1; }\n"
        "string *query_seen() { return seen; }\n",
        "comm_gc_dest_user", 1);
    helper = load_object_from_source("void arm() { get_char(\"missing_cb\", 1); }\n",
                                     "comm_gc_dest_helper", 1);
  });
  ASSERT_NE(user, nullptr);
  ASSERT_NE(helper, nullptr);
  DEFER {
    cleanup_user(user);
    cleanup_user(helper);
  };

  TransportLog ulog;
  interactive_t* uip = fabricate_telnet_interactive(user, &ulog);
  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("arm", helper, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_TRUE(uip->iflags & SINGLE_CHAR);
  ASSERT_TRUE(uip->iflags & NOECHO);

  std::string const ack = {kIAC, kDO, kSGA, kIAC, kDO, kECHO};
  RunGuarded([&] { comm_telnet_received(uip, ack.data(), ack.size()); });
  RunGuarded([&] {
    destruct_object(helper);
    remove_destructed_objects();
  });
  helper = nullptr;
  ulog.written.clear();

  RunGuarded([&] {
    comm_telnet_received(uip, "a\n", 2);
    process_user_command(uip);
  });
  EXPECT_FALSE(uip->iflags & SINGLE_CHAR);
  EXPECT_FALSE(uip->iflags & NOECHO);
  EXPECT_TRUE(has_telnet_cmd(ulog.written, kWONT, kSGA));
  EXPECT_TRUE(has_telnet_cmd(ulog.written, kWONT, kECHO));

  // Part B: exec(new_body, old_body) inside get_char() callback must still leave charmode on ip.
  object_t* old_body = nullptr;
  object_t* new_body = nullptr;
  RunGuarded([&] {
    new_body = load_object_from_source("int new_tag;\n", "comm_gc_exec_new", 1);
    old_body = load_object_from_source(
        "object dst;\n"
        "void set_dst(object o) { dst = o; }\n"
        "void cb(string s) { exec(dst, this_object()); }\n"
        "void arm() { get_char(\"cb\"); }\n",
        "comm_gc_exec_old", 1);
  });
  ASSERT_NE(old_body, nullptr);
  ASSERT_NE(new_body, nullptr);
  DEFER {
    cleanup_user(old_body);
    cleanup_user(new_body);
  };

  TransportLog elog;
  interactive_t* eip = fabricate_telnet_interactive(old_body, &elog);
  RunGuarded([&] {
    push_object(new_body);
    safe_apply("set_dst", old_body, 1, ORIGIN_DRIVER);
    save_command_giver(old_body);
    safe_apply("arm", old_body, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_TRUE(eip->iflags & SINGLE_CHAR);

  std::string const ack_sga = {kIAC, kDO, kSGA};
  RunGuarded([&] { comm_telnet_received(eip, ack_sga.data(), ack_sga.size()); });
  elog.written.clear();

  RunGuarded([&] {
    comm_telnet_received(eip, "x", 1);
    process_user_command(eip);
  });
  EXPECT_EQ(old_body->interactive, nullptr);
  EXPECT_EQ(new_body->interactive, eip);
  EXPECT_FALSE(eip->iflags & SINGLE_CHAR);
  EXPECT_TRUE(has_telnet_cmd(elog.written, kWONT, kSGA));
}
#endif

#if defined(F_INPUT_TO) && !defined(NO_SNOOP)
TEST_F(CommTest, NoEchoSurvivesEscapeCommandAndRestoresOnConsume) {
  object_t* user = nullptr;
  object_t* snooper = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string pw = \"\";\n"
        "string *cmds = ({});\n"
        "int process_input(string s) { cmds += ({ s }); return 1; }\n"
        "void got_pw(string s) { pw = s; }\n"
        "void arm(int flags) { input_to(\"got_pw\", flags); }\n"
        "string query_pw() { return pw; }\n"
        "string *query_cmds() { return cmds; }\n",
        "comm_noecho_user", 1);
    snooper = load_object_from_source("int tag;\n", "comm_noecho_snooper", 1);
  });
  ASSERT_NE(user, nullptr);
  ASSERT_NE(snooper, nullptr);
  DEFER {
    cleanup_user(user);
    cleanup_user(snooper);
  };

  TransportLog ulog;
  TransportLog slog;
  interactive_t* uip = fabricate_telnet_interactive(user, &ulog);
  (void)fabricate_telnet_interactive(snooper, &slog);
  ASSERT_EQ(new_set_snoop(snooper, user), 1);

  RunGuarded([&] {
    save_command_giver(user);
    push_number(I_NOECHO);
    safe_apply("arm", user, 1, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_TRUE(uip->iflags & NOECHO);

  std::string const ack_echo = {kIAC, kDO, kECHO};
  RunGuarded([&] { comm_telnet_received(uip, ack_echo.data(), ack_echo.size()); });
  ulog.written.clear();
  slog.written.clear();

  // Escaping with '!' while NOECHO is active must NOT clear NOECHO or emit WONT ECHO.
  std::string const esc_cmd = "!who\r\n";
  RunGuarded([&] {
    comm_telnet_received(uip, esc_cmd.data(), esc_cmd.size());
    process_user_command(uip);
  });
  EXPECT_TRUE(uip->iflags & NOECHO);
  EXPECT_NE(uip->input_to, nullptr);
  EXPECT_FALSE(has_telnet_cmd(ulog.written, kWONT, kECHO));

  // Password sent next must stay hidden from snooper and re-enable echo only upon consumption.
  std::string const pw_cmd = "hunter2\r\n";
  RunGuarded([&] {
    comm_telnet_received(uip, pw_cmd.data(), pw_cmd.size());
    process_user_command(uip);
  });
  EXPECT_EQ(slog.written.find("hunter2"), std::string::npos);
  EXPECT_FALSE(uip->iflags & NOECHO);
  EXPECT_EQ(uip->input_to, nullptr);
  EXPECT_TRUE(has_telnet_cmd(ulog.written, kWONT, kECHO));

  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_pw", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  ASSERT_EQ(ret->type, T_STRING);
  EXPECT_STREQ(ret->u.string, "hunter2");

#ifdef OLD_ED
  // I_NOESC must block '!' shell-out even when an ed session is active on the connection.
  RunGuarded([&] {
    save_command_giver(user);
    push_number(I_NOECHO | I_NOESC);
    safe_apply("arm", user, 1, ORIGIN_DRIVER);
    ed_start(nullptr, nullptr, nullptr, 0, nullptr, 0);
    restore_command_giver();
  });
  ASSERT_NE(uip->ed_buffer, nullptr);
  ASSERT_TRUE(uip->iflags & NOESC);

  svalue_t* cmds_before = nullptr;
  RunGuarded([&] { cmds_before = safe_apply("query_cmds", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(cmds_before, nullptr);
  ASSERT_EQ(cmds_before->type, T_ARRAY);
  int const count_before = cmds_before->u.arr->size;

  std::string const bang_ed = "!q\r\n";
  RunGuarded([&] {
    comm_telnet_received(uip, bang_ed.data(), bang_ed.size());
    process_user_command(uip);
  });
  svalue_t* cmds_after = nullptr;
  RunGuarded([&] { cmds_after = safe_apply("query_cmds", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(cmds_after, nullptr);
  ASSERT_EQ(cmds_after->type, T_ARRAY);
  EXPECT_EQ(cmds_after->u.arr->size, count_before) << "I_NOESC must block '!' escape under ed";
  EXPECT_TRUE(uip->iflags & NOECHO);
#endif
}
#endif

#if defined(F_REMOVE_GET_CHAR) && defined(F_GET_CHAR)
TEST_F(CommTest, RemoveGetCharFreesRefClearsModesAndRestoresEcho) {
  object_t* user = nullptr;
  object_t* cb_owner = nullptr;
  RunGuarded([&] {
    user = load_object_from_source("int tag;\n", "comm_rmgc_user", 1);
    cb_owner = load_object_from_source(
        "void cb(string c) {}\n"
        "void arm() { get_char(\"cb\", 1 | 2); }\n"
        "int cancel(object u) { return remove_get_char(u); }\n",
        "comm_rmgc_owner", 1);
  });
  ASSERT_NE(user, nullptr);
  ASSERT_NE(cb_owner, nullptr);
  DEFER {
    cleanup_user(user);
    cleanup_user(cb_owner);
  };

  TransportLog ulog;
  interactive_t* uip = fabricate_telnet_interactive(user, &ulog);
  uint32_t const ref_before = cb_owner->ref;

  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("arm", cb_owner, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_EQ(cb_owner->ref, ref_before + 1);
  ASSERT_TRUE(uip->iflags & SINGLE_CHAR);
  ASSERT_TRUE(uip->iflags & NOECHO);
  ASSERT_TRUE(uip->iflags & NOESC);

  std::string const ack = {kIAC, kDO, kSGA, kIAC, kDO, kECHO};
  RunGuarded([&] { comm_telnet_received(uip, ack.data(), ack.size()); });
  ulog.written.clear();

  svalue_t* ret = nullptr;
  RunGuarded([&] {
    push_object(user);
    ret = safe_apply("cancel", cb_owner, 1, ORIGIN_DRIVER);
  });
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, 1);
  EXPECT_EQ(cb_owner->ref, ref_before);
  EXPECT_EQ(uip->input_to, nullptr);
  EXPECT_EQ(uip->input_owner, InputOwner::None);
  EXPECT_FALSE(uip->iflags & (SINGLE_CHAR | WAS_SINGLE_CHAR | NOECHO | NOESC));
  EXPECT_TRUE(has_telnet_cmd(ulog.written, kWONT, kSGA));
  EXPECT_TRUE(has_telnet_cmd(ulog.written, kWONT, kECHO));

  // Cancel while WAS_SINGLE_CHAR (Escape) then re-arm must not trip input_mode_check().
  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("arm", cb_owner, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  uip->iflags = (uip->iflags & ~SINGLE_CHAR) | WAS_SINGLE_CHAR;
  RunGuarded([&] {
    push_object(user);
    ret = safe_apply("cancel", cb_owner, 1, ORIGIN_DRIVER);
  });
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, 1);
  EXPECT_FALSE(uip->iflags & (SINGLE_CHAR | WAS_SINGLE_CHAR));

  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("arm", cb_owner, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  EXPECT_TRUE(uip->iflags & SINGLE_CHAR);
  EXPECT_FALSE(uip->iflags & WAS_SINGLE_CHAR);

  // Closing connection must fail remove_get_char with -2.
  RunGuarded([&] {
    push_object(user);
    ret = safe_apply("cancel", cb_owner, 1, ORIGIN_DRIVER);
  });
  uip->phase = ConnPhase::Closing;
  RunGuarded([&] {
    push_object(user);
    ret = safe_apply("cancel", cb_owner, 1, ORIGIN_DRIVER);
  });
  uip->phase = ConnPhase::Attached;
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, -2);
}
#endif

#if defined(F_EXEC) && !defined(NO_SNOOP)
TEST_F(CommTest, ExecBreaksSelfAndMultiNodeSnoopCycles) {
  object_t* a = nullptr;
  object_t* b = nullptr;
  object_t* c = nullptr;
  object_t* obs = nullptr;
  RunGuarded([&] {
    a = load_object_from_source("int tag;\n", "comm_snoop_a", 1);
    b = load_object_from_source("int tag;\n", "comm_snoop_b", 1);
    c = load_object_from_source("int tag;\n", "comm_snoop_c", 1);
    obs = load_object_from_source("int tag;\n", "comm_snoop_obs", 1);
  });
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);
  ASSERT_NE(obs, nullptr);
  DEFER {
    cleanup_user(a);
    cleanup_user(b);
    cleanup_user(c);
    cleanup_user(obs);
  };

  TransportLog blog;
  TransportLog clog;
  TransportLog olog;
  interactive_t* bip = fabricate_ascii_interactive(b, &blog);
  interactive_t* cip = fabricate_ascii_interactive(c, &clog);
  (void)fabricate_ascii_interactive(obs, &olog);

  // Part A: Non-interactive `a` snoops `b`, then exec(a, b) -> self-snoop cycle broken cleanly.
  ASSERT_EQ(new_set_snoop(a, b), 1);
  ASSERT_EQ(query_snoop(b), a);
  RunGuarded([&] {
    EXPECT_EQ(replace_interactive(a, b), 1);
    add_message(a, "safe\n", 5);
  });
  EXPECT_EQ(query_snoop(a), nullptr);
  EXPECT_FALSE(a->flags & O_SNOOP);
  EXPECT_FALSE(b->flags & O_SNOOP);
  EXPECT_EQ(query_snooping(a), nullptr);

  // Move interactive back to b, test multi-node cycle: obs -> a? No: obs is separate.
  // Make b snoop c, a snoop b, then exec(a, c) -> would form a <-> b cycle; must detach c!
  RunGuarded([&] { EXPECT_EQ(replace_interactive(b, a), 1); });
  ASSERT_EQ(new_set_snoop(b, c), 1);
  ASSERT_EQ(new_set_snoop(a, b), 1);
  RunGuarded([&] {
    EXPECT_EQ(replace_interactive(a, c), 1);
    add_message(a, "ok_a\n", 5);
    add_message(b, "ok_b\n", 5);
  });
  EXPECT_EQ(query_snoop(a), nullptr);
  EXPECT_FALSE(b->flags & O_SNOOP);
  EXPECT_EQ(query_snoop(b), a);
  EXPECT_EQ(new_set_snoop(obs, a), 1);
  EXPECT_EQ(query_snoop(a), obs);

  // Move c's old interactive back? Now a->interactive is cip, obs -> a. Move it to c (non-cyclic):
  // snoop edge obs -> a stays preserved on c!
  RunGuarded([&] { EXPECT_EQ(replace_interactive(c, a), 1); });
  EXPECT_EQ(query_snoop(c), obs);
  EXPECT_EQ(query_snooping(obs), c);

  // ConnPhase::Closing target must refuse new snoop attachment.
  bip->phase = ConnPhase::Closing;
  EXPECT_EQ(new_set_snoop(a, b), 0);
  bip->phase = ConnPhase::Attached;
  (void)cip;
}
#endif

TEST_F(CommTest, BackspaceDoesNotUnderflowTextStartOrErasePriorNewline) {
  object_t* user = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string *seen = ({});\n"
        "int process_input(string s) { seen += ({ s }); return 1; }\n"
        "string *query_seen() { return seen; }\n",
        "comm_bs_user", 1);
  });
  ASSERT_NE(user, nullptr);
  DEFER { cleanup_user(user); };

  TransportLog ulog;
  interactive_t* ip = fabricate_telnet_interactive(user, &ulog);

  // Two lines in one packet; consume only first line so text_start == 5 ("cmd2" still buffered).
  RunGuarded([&] {
    comm_text_received(ip, "cmd1\ncmd2", 9);
    process_user_command(ip);
  });
  ASSERT_EQ(ip->text_start, 5);
  ASSERT_EQ(ip->text_end, 9);

  // 10 backspaces must clamp at text_start == 5, never underflow text_end < text_start.
  std::string const bs(10, '\b');
  RunGuarded([&] {
    on_user_input(ip, bs.data(), bs.size());
    EXPECT_GE(ip->text_end, ip->text_start);
    EXPECT_EQ(ip->text_start, 5);
    EXPECT_EQ(ip->text_end, 5);
    comm_reserve_input_space(ip, sizeof(ip->text) / 16);
    comm_text_received(ip, "ok\n", 3);
    process_user_command(ip);
  });

  // With "line1\npart" buffered starting at text_start == 0, backspaces stop at '\n'.
  RunGuarded([&] {
    ip->text_start = ip->text_end = 0;
    comm_text_received(ip, "line1\npart", 10);
    comm_text_received(ip, bs.data(), bs.size());
    EXPECT_EQ(ip->text_end, 6);
    EXPECT_EQ(ip->text[5], '\n');
  });

  svalue_t* seen = nullptr;
  RunGuarded([&] { seen = safe_apply("query_seen", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(seen, nullptr);
  ASSERT_EQ(seen->type, T_ARRAY);
  ASSERT_EQ(seen->u.arr->size, 2);
  EXPECT_STREQ(seen->u.arr->item[0].u.string, "cmd1");
  EXPECT_STREQ(seen->u.arr->item[1].u.string, "ok");
}

TEST_F(CommTest, SkipOverlongDiscardsChunksSwallowsCrlfAndHonorsSingleChar) {
  object_t* user = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string *seen = ({});\n"
        "int process_input(string s) { seen += ({ s }); return 1; }\n"
        "string *query_seen() { return seen; }\n",
        "comm_skip_user", 1);
  });
  ASSERT_NE(user, nullptr);
  DEFER { cleanup_user(user); };

  TransportLog ulog;
  interactive_t* ip = fabricate_ascii_interactive(user, &ulog);

  std::string const half(sizeof(ip->text) - 8, 'a');
  RunGuarded([&] {
    comm_text_received(ip, half.data(), half.size());
    // Force overflow into SkippingOverlong (simulate existing queued cmd bit too).
    ip->iflags |= CMD_IN_BUF;
    comm_text_received(ip, "overflow_trigger", 16);
  });
  EXPECT_EQ(ip->input_buf_state, InputBufState::SkippingOverlong);
  EXPECT_TRUE(input_buf_skipping(ip));
  EXPECT_FALSE(ip->iflags & CMD_IN_BUF);
  EXPECT_EQ(ip->text_end, 0);

  // Even if SINGLE_CHAR is temporarily set, un-terminated skip chunks must be discarded, not run.
  ip->iflags |= SINGLE_CHAR;
  RunGuarded([&] {
    comm_text_received(ip, "discarded_bytes", 15);
    EXPECT_EQ(ip->text_end, 0);
    EXPECT_FALSE(ip->iflags & CMD_IN_BUF);
    EXPECT_EQ(process_user_command(ip), 0);
  });
  ip->iflags &= ~SINGLE_CHAR;

  // Split CRLF terminating an overlong line must swallow '\n' cleanly without empty "".
  RunGuarded([&] {
    comm_text_received(ip, "tail\r", 5);
    EXPECT_EQ(ip->input_buf_state, InputBufState::SkippingTrailLf);
    EXPECT_FALSE(ip->iflags & CMD_IN_BUF);
    comm_text_received(ip, "\nrealcmd\n", 9);
    EXPECT_EQ(ip->input_buf_state, InputBufState::Accumulating);
    EXPECT_TRUE(ip->iflags & CMD_IN_BUF);
    process_user_command(ip);
  });

  svalue_t* seen = nullptr;
  RunGuarded([&] { seen = safe_apply("query_seen", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(seen, nullptr);
  ASSERT_EQ(seen->type, T_ARRAY);
  ASSERT_EQ(seen->u.arr->size, 1);
  EXPECT_STREQ(seen->u.arr->item[0].u.string, "realcmd");
}

TEST_F(CommTest, AsciiPortMultiLineCrlfAndOverflowSkip) {
  object_t* user = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string *seen = ({});\n"
        "mixed process_input(string s) { seen += ({ s }); return 1; }\n"
        "string *query_seen() { return seen; }\n",
        "comm_ascii_user", 1);
  });
  ASSERT_NE(user, nullptr);
  DEFER { cleanup_user(user); };

  TransportLog ulog;
  interactive_t* ip = fabricate_ascii_interactive(user, &ulog);

  std::string const multi = "\na\r\nb\r\nc\r\n";
  RunGuarded([&] { comm_ascii_received(ip, multi.data(), multi.size()); });

  // A valid near-MAX_TEXT line split across chunks where chunk 2 is larger
  // than the remaining space in ip->text (but the newline lands inside space)
  // must still be delivered intact rather than overflowing prematurely.
  std::string const near_max_head(MAX_TEXT - 50, 'x');
  std::string const near_max_tail = std::string(30, 'y') + "\n" + std::string(100, 'q') + "\n";
  RunGuarded([&] {
    comm_ascii_received(ip, near_max_head.data(), near_max_head.size());
    comm_ascii_received(ip, near_max_tail.data(), near_max_tail.size());
  });

  std::string big(MAX_TEXT + 50, 'z');
  big += "\nafter\n";
  RunGuarded([&] { comm_ascii_received(ip, big.data(), big.size()); });

  svalue_t* seen = nullptr;
  RunGuarded([&] { seen = safe_apply("query_seen", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(seen, nullptr);
  ASSERT_EQ(seen->type, T_ARRAY);
  ASSERT_EQ(seen->u.arr->size, 7);
  EXPECT_STREQ(seen->u.arr->item[0].u.string, "");
  EXPECT_STREQ(seen->u.arr->item[1].u.string, "a");
  EXPECT_STREQ(seen->u.arr->item[2].u.string, "b");
  EXPECT_STREQ(seen->u.arr->item[3].u.string, "c");
  EXPECT_STREQ(seen->u.arr->item[4].u.string, (near_max_head + std::string(30, 'y')).c_str());
  EXPECT_STREQ(seen->u.arr->item[5].u.string, std::string(100, 'q').c_str());
  EXPECT_STREQ(seen->u.arr->item[6].u.string, "after");
}

TEST_F(CommTest, ProcessInputAndWritePromptSurviveRuntimeError) {
  object_t* user = nullptr;
  object_t* bare = nullptr;
  RunGuarded([&] {
    user = load_object_from_source(
        "string *cmds = ({});\n"
        "int actions = 0;\n"
        "int prompts = 0;\n"
        "void init() { enable_commands(); add_action(\"on_act\", \"look\"); }\n"
        "int on_act(string arg) { actions++; return 1; }\n"
        "mixed process_input(string s) {\n"
        "  if (s == \"look\") error(\"pi boom\");\n"
        "  cmds += ({ s });\n"
        "  return 1;\n"
        "}\n"
        "void write_prompt() {\n"
        "  prompts++;\n"
        "  if (prompts == 1) error(\"wp boom\");\n"
        "}\n"
        "int query_actions() { return actions; }\n"
        "int query_prompts() { return prompts; }\n"
        "string *query_cmds() { return cmds; }\n",
        "comm_err_survive", 1);
    bare = load_object_from_source("int x;\n", "comm_bare_no_applies", 1);
  });
  ASSERT_NE(user, nullptr);
  ASSERT_NE(bare, nullptr);
  DEFER {
    cleanup_user(user);
    cleanup_user(bare);
  };

  TransportLog ulog;
  interactive_t* ip = fabricate_telnet_interactive(user, &ulog);
  ip->iflags |= HAS_PROCESS_INPUT | HAS_WRITE_PROMPT;
  RunGuarded([&] {
    save_command_giver(user);
    safe_apply("init", user, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });

  RunGuarded([&] {
    comm_text_received(ip, "look\n", 5);
    process_user_command(ip);
  });
  EXPECT_TRUE(ip->iflags & HAS_PROCESS_INPUT);
  EXPECT_TRUE(ip->iflags & HAS_WRITE_PROMPT);

  svalue_t* r_act = nullptr;
  RunGuarded([&] { r_act = safe_apply("query_actions", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(r_act, nullptr);
  EXPECT_EQ(r_act->u.number, 0) << "error in process_input() must not bypass to add_action";

  RunGuarded([&] {
    comm_text_received(ip, "ok\n", 3);
    process_user_command(ip);
  });
  svalue_t* r_prompts = nullptr;
  RunGuarded([&] { r_prompts = safe_apply("query_prompts", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(r_prompts, nullptr);
  EXPECT_EQ(r_prompts->u.number, 2);

  svalue_t* r_cmds = nullptr;
  RunGuarded([&] { r_cmds = safe_apply("query_cmds", user, 0, ORIGIN_DRIVER); });
  ASSERT_NE(r_cmds, nullptr);
  ASSERT_EQ(r_cmds->u.arr->size, 1);
  EXPECT_STREQ(r_cmds->u.arr->item[0].u.string, "ok");

  // Missing applies (kNotFound) must still clear the cache bits.
  TransportLog blog;
  interactive_t* bip = fabricate_telnet_interactive(bare, &blog);
  bip->iflags |= HAS_PROCESS_INPUT | HAS_WRITE_PROMPT;
  RunGuarded([&] {
    comm_text_received(bip, "hi\n", 3);
    process_user_command(bip);
  });
  EXPECT_FALSE(bip->iflags & HAS_PROCESS_INPUT);
  EXPECT_FALSE(bip->iflags & HAS_WRITE_PROMPT);
}

TEST_F(CommTest, RecompileAndShadowReArmApplyPresenceCache) {
  std::string const path = std::string(TESTSUITE_DIR) + "/data/commtest_recomp_cache.lpc";
  std::string const sh_path = std::string(TESTSUITE_DIR) + "/data/commtest_shadow_cache.lpc";
  auto write_file = [](const std::string& p, const char* src) {
    std::ofstream f(p);
    ASSERT_TRUE(f.good());
    f << src;
  };
  DEFER {
    remove_temp_file(path);
    remove_temp_file(sh_path);
  };

  write_file(path, "string *cmds = ({});\nint prompts = 0;\n");
  object_t* ob = nullptr;
  RunGuarded([&] { ob = load_object("/data/commtest_recomp_cache", 1); });
  ASSERT_NE(ob, nullptr);
  object_t* sh = nullptr;
  DEFER {
    cleanup_user(ob);
    cleanup_user(sh);
  };

  TransportLog ulog;
  interactive_t* ip = fabricate_telnet_interactive(ob, &ulog);
  ip->iflags |= HAS_PROCESS_INPUT | HAS_WRITE_PROMPT;

  RunGuarded([&] {
    comm_text_received(ip, "miss\n", 5);
    process_user_command(ip);
  });
  ASSERT_FALSE(ip->iflags & HAS_PROCESS_INPUT);
  ASSERT_FALSE(ip->iflags & HAS_WRITE_PROMPT);

  write_file(path,
             "string *cmds = ({});\n"
             "int prompts = 0;\n"
             "mixed process_input(string s) { cmds += ({ s }); return 1; }\n"
             "void write_prompt() { prompts++; }\n"
             "string *query_cmds() { return cmds; }\n"
             "int query_prompts() { return prompts; }\n");
  RunGuarded([&] { recompile_object(ob); });
  EXPECT_TRUE(ip->iflags & HAS_PROCESS_INPUT);
  EXPECT_TRUE(ip->iflags & HAS_WRITE_PROMPT);

  RunGuarded([&] {
    comm_text_received(ip, "reloaded\n", 9);
    process_user_command(ip);
  });
  svalue_t* r_cmds = nullptr;
  RunGuarded([&] { r_cmds = safe_apply("query_cmds", ob, 0, ORIGIN_DRIVER); });
  ASSERT_NE(r_cmds, nullptr);
  ASSERT_EQ(r_cmds->u.arr->size, 1);
  EXPECT_STREQ(r_cmds->u.arr->item[0].u.string, "reloaded");

#ifdef F_SHADOW
  // Shadowing an interactive object whose apply cache bits were cleared must re-arm both bits.
  ip->iflags &= ~(HAS_PROCESS_INPUT | HAS_WRITE_PROMPT);
  write_file(sh_path,
             "string *sh_cmds = ({});\n"
             "int sh_prompts = 0;\n"
             "int attach(object target) { return shadow(target, 1) != 0; }\n"
             "mixed process_input(string s) { sh_cmds += ({ s }); return 1; }\n"
             "void write_prompt() { sh_prompts++; }\n"
             "string *query_sh_cmds() { return sh_cmds; }\n"
             "int query_sh_prompts() { return sh_prompts; }\n");
  RunGuarded([&] { sh = load_object("/data/commtest_shadow_cache", 1); });
  ASSERT_NE(sh, nullptr);
  svalue_t* attach_ret = nullptr;
  RunGuarded([&] {
    push_object(ob);
    attach_ret = safe_apply("attach", sh, 1, ORIGIN_DRIVER);
  });
  ASSERT_NE(attach_ret, nullptr);
  ASSERT_EQ(attach_ret->u.number, 1);
  EXPECT_TRUE(ip->iflags & HAS_PROCESS_INPUT);
  EXPECT_TRUE(ip->iflags & HAS_WRITE_PROMPT);

  RunGuarded([&] {
    comm_text_received(ip, "via_shadow\n", 11);
    process_user_command(ip);
  });
  svalue_t* sh_cmds = nullptr;
  RunGuarded([&] { sh_cmds = safe_apply("query_sh_cmds", sh, 0, ORIGIN_DRIVER); });
  ASSERT_NE(sh_cmds, nullptr);
  ASSERT_EQ(sh_cmds->u.arr->size, 1);
  EXPECT_STREQ(sh_cmds->u.arr->item[0].u.string, "via_shadow");

  svalue_t* sh_prompts = nullptr;
  RunGuarded([&] { sh_prompts = safe_apply("query_sh_prompts", sh, 0, ORIGIN_DRIVER); });
  ASSERT_NE(sh_prompts, nullptr);
  EXPECT_EQ(sh_prompts->u.number, 1);
#endif
}

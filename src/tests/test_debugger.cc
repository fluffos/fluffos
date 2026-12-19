#include <gtest/gtest.h>
#include "base/package_api.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/listener.h>
#include <event2/util.h>

#include <cerrno>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <thread>
#ifndef _WIN32
#include <netinet/in.h>
#include <poll.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "base/internal/scratchpad.h"
#include "base/internal/stralloc.h"
#include "include/function.h"
#include "compiler/internal/compiler.h"
#include "compiler/internal/disassembler.h"
#include "compiler/internal/lexer.h"
#include "backend.h"
#include "mainlib.h"
#include "vm/vm.h"
#include "vm/internal/apply.h"
#include "vm/internal/base/array.h"
#include "vm/internal/base/interpret.h"
#include "vm/internal/base/mapping.h"
#include "vm/internal/base/value.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/hooks.h"
#include "vm/internal/simulate.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"
#include "debugger/eval.h"

namespace {

void remove_temp_file(const char* path) noexcept {
  if (std::remove(path) != 0 && errno != ENOENT) {
    std::fprintf(stderr, "DebuggerTest: failed to remove %s: %s\n", path, std::strerror(errno));
  }
}

}  // namespace

class DebuggerTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() {
    ASSERT_EQ(chdir(TESTSUITE_DIR), 0);
    init_main("etc/config.test");
    vm_start();
  }

 protected:
  static void ResetSession() {
    auto& s = dbg::g_session;
    dbg::breakpoints_clear_all();
    s.bps.clear();
    s.fbps.clear();
    s.fbps_by_fn.clear();
    s.handles.clear();
    s.handle_dedup.clear();
    s.local_root.clear();
    s.source_refs.clear();
    s.ref_sources.clear();
    s.next_source_ref = 1;
    s.disasm_cache.clear();
    s.prog_ids.clear();
    s.id_progs.clear();
    s.coro_tids.clear();
    s.tid_coros.clear();
    s.client_supports_invalidated = false;
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    s.run_state = dbg::RunState::kRunning;
    s.stopped_post_fetch = false;
    s.in_hook = false;
    s.in_error_hook = false;
    s.pause_reason = nullptr;
    s.pause_desc = nullptr;
    dbg::clear_step_state();
    dbg::invalidate_bp_cache();
    s.pre_auth_msgs = 0;
    s.bad_msgs_logged = 0;
    s.bad_token_by_ip.clear();
    s.outq.clear();
    s.inbuf.clear();
    s.frame_state = {};
    s.pending_close_since_ms = 0;
    s.connect_time_ms = 0;
    s.client_addr.clear();
    s.break_uncaught = false;
    s.break_all = false;
    s.last_error.clear();
    s.last_error_caught = false;
    dbg::clear_eval_temps();
    dbg::release_displaced();
    dbg::update_flags();
  }

  void SetUp() override {
    clear_state();
    ResetSession();
  }

  void TearDown() override {
    ResetSession();
    clear_state();
  }

  // Any call that dispatches into LPC (compiling/loading an object can run
  // create()/__INIT and master applies) needs a recovery point, exactly like
  // DriverTest::TestCompileDumpProgWorks in test_lpc.cc -- otherwise an
  // error() thrown with no established error_context hits the driver's
  // fatal() fallback and aborts the whole test binary instead of failing
  // just this one check.
  // callcreate=false (the default) skips create()/__INIT -- fine for tests
  // that only need the compiled program shape. Tests that read an actual
  // global VALUE (setVariable's array/mapping-element cases below need a
  // real array_t*/mapping_t*, not the uninitialized T_NUMBER(0) every
  // global starts as) must pass callcreate=true to run initializers.
  object_t* LoadFixture(const std::string& source, const char* virtual_name,
                        bool callcreate = false) {
    object_t* ob = nullptr;
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object_from_source(source, virtual_name, callcreate ? 1 : 0);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "load_object_from_source(" << virtual_name << ") threw";
      return nullptr;
    }
    pop_context(&econ);
    return ob;
  }

  // Deliberately not torn down: a freshly-loaded object's ref count reflects
  // it being alive in obj_list/otable, not a reference the caller owns, and
  // this test binary is short-lived and process-exit reclaims everything.
  // (destruct_object() followed by free_object() is the correct sequence
  // when teardown is actually needed, but exercising it here isn't worth
  // the risk: it uncovered a pre-existing dangling-obj_list_destruct bug --
  // dealloc_object() never unlinks a fully-freed object from the global
  // obj_list_destruct chain destruct_object() pushed it onto, so a LATER
  // destruct_object() call elsewhere can dereference the stale head --
  // unrelated to this feature and out of scope to fix here.)
};

// Regression for a real bug found while implementing local-name capture:
// debugmalloc.h's own comment says "the digit after + must be unique,
// range is 0-255" -- a GLOBAL id shared across every TAG_* category, not
// just within TAG_PERMANENT, because packages/develop/checkmemory.cc's
// check_string_stats() reads blocks[TAG_SHARED_STRING & 0xff] and
// blocks[TAG_MALLOC_STRING & 0xff], which folds away the category (high
// byte). TAG_LOCAL_NAMES was first picked as TAG_PERMANENT + 41, silently
// colliding with TAG_MALLOC_STRING (TAG_DATA + 41): every local-names
// block then got counted as a live malloc-string, and check_string_stats()
// failed the moment ANY program with captured names (e.g. master.lpc's
// connect()) was still loaded when a Debug-build LPC testsuite run's
// post-file check_memory() fired -- a hard, whole-suite-failing bug that
// only manifests with "debugger port" set, so it's easy to miss in normal
// CI. This doesn't re-run the full check (that needs a live driver boot,
// covered by manual validation -- see the fix commit message); it pins
// the specific arithmetic mistake so it can't silently come back.
TEST_F(DebuggerTest, LocalNamesTagDoesNotCollideWithAnotherCategory) {
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_MALLOC_STRING & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_SHARED_STRING & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_STRING & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_OBJ_VARS & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_LINENUMBERS & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_PROGRAM & 0xff);
  // Tags master added after this branch was cut. TAG_DEFERS took
  // TAG_PERMANENT + 53 -- the very slot TAG_LOCAL_NAMES had been given -- and
  // the merge was textually clean, so only a check like this notices.
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_DEFERS & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_REPLACE_OB & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_SCRATCHPAD & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_PROMISE & 0xff);
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_INTERPRETER & 0xff);
#ifdef PACKAGE_DB
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_DB & 0xff);
#endif
#ifdef PACKAGE_PCRE
  EXPECT_NE(TAG_LOCAL_NAMES & 0xff, TAG_PCRE_CACHE & 0xff);
#endif
}

TEST_F(DebuggerTest, CanonicalPathIsExtensionAndSlashBlind) {
  EXPECT_EQ(dbg::canonical_lpc_path("/std/room.c"), "std/room");
  EXPECT_EQ(dbg::canonical_lpc_path("/std/room.lpc"), "std/room");
  EXPECT_EQ(dbg::canonical_lpc_path("/std/room"), "std/room");
  EXPECT_EQ(dbg::canonical_lpc_path("std/room.c"), "std/room");
  EXPECT_EQ(dbg::canonical_lpc_path(""), "");
  EXPECT_EQ(dbg::canonical_lpc_path(nullptr), "");
}

// Exact hook API no-op contract when no client is attached: this is what
// testsuite/single/tests/efuns/debug_break.lpc pins from the LPC side, and
// what makes the feature truly zero-cost/zero-behavior-change when unused.
TEST_F(DebuggerTest, HookApiIsNoOpWhenDetached) {
  g_lpc_debug_flags = 0;
  EXPECT_EQ(lpc_debugger_attached(), 0);

  lpc_debugger_break();
  EXPECT_EQ(g_lpc_debug_flags, 0u) << "debug_break() must not arm anything while detached";

  lpc_debugger_on_error("test error", 0);
  EXPECT_FALSE(dbg::g_session.is_stopped());

  lpc_debugger_on_program_loaded(nullptr);
  lpc_debugger_on_program_freed(nullptr);
  SUCCEED();
}

TEST_F(DebuggerTest, SetBreakpointsResolvesExactAndSnapsToNextCodeLine) {
  // A small fixture with a blank line (no code) between two statements, and
  // named so canonical_lpc_path("/dbgtest/fixture") matches its filename.
  const char* src =
      "int counter;\n"    // line 1: global decl, no bytecode of its own
      "void bump() {\n"   // line 2
      "\n"                // line 3: blank, no code -- breakpoint must snap
      "  counter++;\n"    // line 4: real code
      "}\n";              // line 5
  object_t* ob = LoadFixture(src, "dbgtest/fixture");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  dbg::djson args = {
      {"source", {{"path", "/dbgtest/fixture.c"}}},
      {"breakpoints", dbg::djson::array({{{"line", 4}}, {{"line", 3}}, {{"line", 999}}})},
  };
  dbg::djson resp = dbg::set_breakpoints_request(args);
  ASSERT_TRUE(resp.contains("breakpoints"));
  auto& bps = resp["breakpoints"];
  ASSERT_EQ(bps.size(), 3u);

  EXPECT_TRUE(bps[0]["verified"].get<bool>());
  EXPECT_EQ(bps[0]["line"].get<int>(), 4) << "exact code line must bind unchanged";

  EXPECT_TRUE(bps[1]["verified"].get<bool>());
  EXPECT_EQ(bps[1]["line"].get<int>(), 4) << "blank line must snap to the next line with code";

  EXPECT_FALSE(bps[2]["verified"].get<bool>()) << "a line past EOF can never verify";
}

TEST_F(DebuggerTest, SetBreakpointsAcceptsValidHitConditionSyntax) {
  object_t* ob = LoadFixture("int c;\nvoid bump() {\n  c++;\n}\n", "dbgtest/hitcond_valid");
  ASSERT_NE(ob, nullptr);

  for (const char* cond : {">= 3", "> 3", "<= 2", "< 2", "== 3", "!= 3", "% 2", "3", ""}) {
    dbg::djson args = {
        {"source", {{"path", "/dbgtest/hitcond_valid.c"}}},
        {"breakpoints", dbg::djson::array({{{"line", 3}, {"hitCondition", cond}}})},
    };
    dbg::djson resp = dbg::set_breakpoints_request(args);
    auto& bps = resp["breakpoints"];
    ASSERT_EQ(bps.size(), 1u) << "cond='" << cond << "'";
    EXPECT_TRUE(bps[0]["verified"].get<bool>()) << "cond='" << cond << "' " << resp.dump();
    EXPECT_FALSE(bps[0].contains("message")) << "cond='" << cond << "' " << resp.dump();
  }
}

TEST_F(DebuggerTest, SetBreakpointsRejectsInvalidHitConditionSyntax) {
  object_t* ob = LoadFixture("int c;\nvoid bump() {\n  c++;\n}\n", "dbgtest/hitcond_invalid");
  ASSERT_NE(ob, nullptr);

  for (const char* cond : {"abc", ">=", "3x", ">= 3 extra", "=="}) {
    dbg::djson args = {
        {"source", {{"path", "/dbgtest/hitcond_invalid.c"}}},
        {"breakpoints", dbg::djson::array({{{"line", 3}, {"hitCondition", cond}}})},
    };
    dbg::djson resp = dbg::set_breakpoints_request(args);
    auto& bps = resp["breakpoints"];
    ASSERT_EQ(bps.size(), 1u) << "cond='" << cond << "'";
    EXPECT_FALSE(bps[0]["verified"].get<bool>())
        << "cond='" << cond << "' must never verify, even though line 3 is real code";
    ASSERT_TRUE(bps[0].contains("message")) << "cond='" << cond << "'";
    EXPECT_FALSE(bps[0]["message"].get<std::string>().empty());
  }
}

// Exercises breakpoint_hit_should_stop() directly against hand-built SrcBp
// entries -- doesn't need a real stopped VM or even a real breakpoint
// address, since the function only touches g_session.bp_by_id/hit_count.
// The instruction hook's own use of it (only calling it when `pc` already
// matched bp_addrs) is covered by dap-smoke.js's repeat-connect hitCondition
// check, which is the only place a real, repeated address hit exists.
TEST_F(DebuggerTest, BreakpointHitShouldStopEvaluatesHitConditions) {
  auto& s = dbg::g_session;
  s.bps.clear();
  s.bp_by_id.clear();

  // Each condition gets its OWN single-element vector (a distinct
  // canonical-path key) so later inserts elsewhere in s.bps can never
  // reallocate -- and thus never invalidate -- an earlier bp's storage.
  auto make_bp = [&](const std::string& cond) -> int {
    int const id = s.next_bp_id++;
    dbg::SrcBp bp;
    bp.id = id;
    bp.hit_condition = cond;
    bp.hit_condition_valid = true;
    auto& list = s.bps["dbgtest/hitcount_probe_" + std::to_string(id)];
    list.push_back(std::move(bp));
    s.bp_by_id[id] = &list.back();
    return id;
  };

  auto hits = [&](int id, int n) {
    std::vector<bool> out;
    for (int i = 0; i < n; i++) {
      out.push_back(dbg::breakpoint_hit_should_stop(id));
    }
    return out;
  };

  EXPECT_EQ(hits(make_bp(""), 3), (std::vector<bool>{true, true, true})) << "unconditional";
  EXPECT_EQ(hits(make_bp(">= 3"), 5), (std::vector<bool>{false, false, true, true, true}));
  EXPECT_EQ(hits(make_bp("3"), 5), (std::vector<bool>{false, false, true, true, true}))
      << "bare number defaults to >=";
  EXPECT_EQ(hits(make_bp("> 3"), 5), (std::vector<bool>{false, false, false, true, true}));
  EXPECT_EQ(hits(make_bp("<= 2"), 4), (std::vector<bool>{true, true, false, false}));
  EXPECT_EQ(hits(make_bp("< 2"), 4), (std::vector<bool>{true, false, false, false}));
  EXPECT_EQ(hits(make_bp("== 3"), 5), (std::vector<bool>{false, false, true, false, false}));
  EXPECT_EQ(hits(make_bp("!= 3"), 5), (std::vector<bool>{true, true, false, true, true}));
  EXPECT_EQ(hits(make_bp("% 2"), 4), (std::vector<bool>{false, true, false, true}));

  s.bps.clear();
  s.bp_by_id.clear();
}

TEST_F(DebuggerTest, BreakpointsOnUnloadedFileStayPending) {
  dbg::djson args = {
      {"source", {{"path", "/dbgtest/never_loaded"}}},
      {"breakpoints", dbg::djson::array({{{"line", 1}}})},
  };
  dbg::djson resp = dbg::set_breakpoints_request(args);
  auto& bps = resp["breakpoints"];
  ASSERT_EQ(bps.size(), 1u);
  EXPECT_FALSE(bps[0]["verified"].get<bool>());
}

TEST_F(DebuggerTest, ProgramFreeInvalidatesItsBreakpointAddresses) {
  // A bare, unattached program (same pattern as test_lpc.cc's
  // TestInMemoryCompileFile) isolates the invalidation hook from object
  // lifecycle entirely -- resolution via the real obj_list walk is already
  // covered by SetBreakpointsResolvesExactAndSnapsToNextCodeLine above.
  program_t* prog = compile_file("int bump() { return 1 + 1; }", "dbgtest_freeme_bare");
  ASSERT_NE(prog, nullptr);
  DEFER {
    if (prog) {
      deallocate_program(prog);
    }
  };

  // Populate the address table the way set_breakpoints_request() would.
  char* addr = prog->program;
  dbg::g_session.bp_addrs[addr].push_back(1);
  dbg::g_session.bp_by_prog[prog].addrs.push_back(addr);
  ASSERT_FALSE(dbg::g_session.bp_addrs.empty());

  // Mirrors test_lpc.cc: a bare compiled program is released with
  // deallocate_program(), not free_prog() (no owner holds a counted ref).
  // This exercises the real hook wired into program.cc, not a direct call.
  deallocate_program(prog);
  prog = nullptr;

  EXPECT_TRUE(dbg::g_session.bp_addrs.empty())
      << "addresses into a freed program must not remain in the live lookup table";
  EXPECT_TRUE(dbg::g_session.bp_by_prog.empty());
}

// Regression test for a compiler line-attribution bug (now fixed) that
// used to make a breakpoint set inside an #include'd HEADER file never
// resolve. breakpoints.cc's scan_program_runs() was always
// written generically (they walk every file referenced in a program's
// file_info table, not just prog->filename, and canonical_lpc_path()'s
// strip_ext_view() only touches .lpc/.c, leaving a .h path equally untouched on
// both the request and compiled-program sides) -- the debugger-side
// machinery was never the problem.
//
// Root cause (compiler-side): a `return <constant>;`/`return;` statement
// can be built ENTIRELY from new_node_no_line() nodes -- CREATE_RETURN
// wrapping a CREATE_NUMBER/CREATE_REAL/CREATE_STRING leaf, or nothing at
// all -- so i_generate_node()'s `if (expr->line && ...)` guard in icode.cc
// never calls switch_to_line() anywhere in that statement's codegen. Its
// bytecode then silently inherits whichever line was already active
// (line_being_generated), which is still its compile-start sentinel value
// of 0 if the statement is the first thing generated in the whole compile
// unit -- exactly what happens when a trivial function is the first thing
// defined in an #include'd header, since the compiler's implicit
// global-include-file prologue contributes no codegen of its own.
// translate_absolute_line() then resolves that bogus abs_line 0 to
// (includer file, line 0) instead of the header's real line.
//
// Fixed by having rule_return_void()/rule_return_expr()
// (grammar_rules_loops.cc) stamp a real line onto every EXPLICIT,
// user-written return statement right after CREATE_RETURN. CREATE_RETURN
// itself deliberately stays new_node_no_line() by default: it also
// synthesizes IMPLICIT returns (rule_func(), rule_primary_expr_anon_func())
// appended well after a body has finished parsing -- sometimes after an
// #include pop into a different file entirely -- where current_line no
// longer means anything for that body, so those call sites must not be
// given a line here.
TEST_F(DebuggerTest, BreakpointInsideIncludedHeaderFileResolves) {
  const char* header_path = "data/dbgtest_header_probe.h";
  DEFER { remove_temp_file(header_path); };
  {
    std::ofstream out(header_path);
    ASSERT_TRUE(out.good());
    out << "int header_fn() {\n"  // line 1
        << "  return 42;\n"       // line 2: the (currently unreachable) target
        << "}\n";                 // line 3
  }

  object_t* ob = LoadFixture(
      "#include \"/data/dbgtest_header_probe.h\"\n"
      "int use_it() { return header_fn(); }\n",
      "dbgtest_header_includer");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  dbg::djson args = {
      {"source", {{"path", "/data/dbgtest_header_probe.h"}}},
      {"breakpoints", dbg::djson::array({{{"line", 2}}})},
  };
  dbg::djson resp = dbg::set_breakpoints_request(args);
  ASSERT_TRUE(resp.contains("breakpoints"));
  auto& bps = resp["breakpoints"];
  ASSERT_EQ(bps.size(), 1u) << resp.dump();
  EXPECT_TRUE(bps[0]["verified"].get<bool>()) << resp.dump();
  EXPECT_EQ(bps[0]["line"].get<int>(), 2) << resp.dump();

  remove_temp_file(header_path);
}

// Hot reload (recompile_object()) re-binds breakpoints into the new
// program, and the client is told when a breakpoint's line moves -- not only
// when a pending breakpoint first binds (DESIGN.md section 18.2, M1). Here two
// lines are inserted above the breakpointed code, so line 2 now has no code
// and the breakpoint snaps further down.
TEST_F(DebuggerTest, HotReloadReportsABreakpointWhoseLineMoved) {
  const char* file = "data/dbgtest_reload.lpc";
  DEFER { remove_temp_file(file); };
  {
    std::ofstream out(file);
    ASSERT_TRUE(out.good());
    out << "int f() {\n"
           "  return 1;\n"
           "}\n";
  }
  object_t* ob = nullptr;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object("/data/dbgtest_reload", 0);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(ob, nullptr);

  dbg::djson resp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/data/dbgtest_reload.lpc"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_TRUE(resp["breakpoints"][0]["verified"].get<bool>()) << resp.dump();
  ASSERT_EQ(resp["breakpoints"][0]["line"].get<int>(), 2) << resp.dump();
  int const bp_id = resp["breakpoints"][0]["id"].get<int>();

  {
    std::ofstream out(file);
    out << "// two lines\n"
           "// inserted\n"
           "int f() {\n"
           "  return 1;\n"
           "}\n";
  }
  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  s.conn_state = dbg::ClientConnState::kAttached;  // breakpoint events go only to an attached client
  s.outq.clear();
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      recompile_object(ob);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "recompile_object threw";
    }
    pop_context(&econ);
  }
  s.conn_state = was_conn;

  int moved_to = 0;
  for (const auto& text : s.outq) {
    dbg::djson m = dbg::djson::parse(text, nullptr, false);
    if (m.is_object() && m.value("event", "") == "breakpoint" &&
        m["body"]["breakpoint"]["id"] == bp_id) {
      moved_to = m["body"]["breakpoint"]["line"].get<int>();
    }
  }
  s.outq.clear();
  EXPECT_GT(moved_to, 2) << "no breakpoint event reported the moved line";

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(ob);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  remove_temp_file(file);
}

// A step that followed its async body across an `await` (the body parked) is
// dropped, with a console note to the client, if that coroutine is freed
// instead of resuming -- cancelled, or its object destructed or recompiled.
// Only a step that started inside the body follows it (DESIGN.md 18.2, M2).
TEST_F(DebuggerTest, StepWaitingOnACoroutineEndsWhenItIsFreed) {
  auto& s = dbg::g_session;
  s.outq.clear();
  s.step_mode = dbg::StepMode::kOver;
  s.step_depth = 3;

  lpc_debugger_on_coroutine_parked(/*id=*/41, /*async_depth=*/5);  // started in a caller
  EXPECT_EQ(s.step_await_coro, 0u);
  EXPECT_EQ(s.step_mode, dbg::StepMode::kOver) << "a caller's step keeps its normal rule";

  lpc_debugger_on_coroutine_parked(/*id=*/42, /*async_depth=*/3);  // started in the body
  EXPECT_EQ(s.step_await_coro, 42u);
  EXPECT_EQ(s.step_mode, dbg::StepMode::kNone) << "nothing stops while it is parked";

  lpc_debugger_on_coroutine_freed(41);  // someone else's coroutine
  EXPECT_EQ(s.step_await_coro, 42u);
  lpc_debugger_on_coroutine_freed(42);
  EXPECT_EQ(s.step_await_coro, 0u);
  bool noted = false;
  for (const auto& text : s.outq) {
    dbg::djson m = dbg::djson::parse(text, nullptr, false);
    noted |= m.is_object() && m.value("event", "") == "output";
  }
  EXPECT_TRUE(noted) << "the client is told the step ended";
  s.outq.clear();
  s.step_mode = dbg::StepMode::kNone;
  dbg::update_flags();
}

// Companion regression test for the OTHER half of the fix: a function with
// NO explicit return has only the IMPLICIT `return 0;` that rule_func()
// itself synthesizes via CREATE_RETURN -- which deliberately keeps
// new_node_no_line() (see the comment on BreakpointInsideIncludedHeaderFileResolves
// above), since capturing current_line there would risk stamping a
// misleading line from whatever rule_func()'s reduction lookahead has
// already advanced past. Without a further fix this function's whole body
// would still resolve to abs_line 0. rule_func() (grammar_rules.cc) closes
// that gap by stamping the FUNCTION's own declaration line -- captured
// early and safely in rule_func_type(), before any lookahead can drift --
// onto the NODE_FUNCTION wrapper node itself, so i_generate_node()'s
// existing line-switch guard fires at function entry regardless of what
// (if anything) is inside.
TEST_F(DebuggerTest, BreakpointOnImplicitReturnHeaderFunctionResolves) {
  const char* header_path = "data/dbgtest_header_probe2.h";
  DEFER { remove_temp_file(header_path); };
  {
    std::ofstream out(header_path);
    ASSERT_TRUE(out.good());
    out << "void header_fn_empty() {\n"  // line 1: no explicit return
        << "}\n";                        // line 2
  }

  object_t* ob = LoadFixture(
      "#include \"/data/dbgtest_header_probe2.h\"\n"
      "int use_it() { header_fn_empty(); return 1; }\n",
      "dbgtest_header_includer2");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  dbg::djson args = {
      {"source", {{"path", "/data/dbgtest_header_probe2.h"}}},
      {"breakpoints", dbg::djson::array({{{"line", 1}}})},
  };
  dbg::djson resp = dbg::set_breakpoints_request(args);
  ASSERT_TRUE(resp.contains("breakpoints"));
  auto& bps = resp["breakpoints"];
  ASSERT_EQ(bps.size(), 1u) << resp.dump();
  EXPECT_TRUE(bps[0]["verified"].get<bool>()) << resp.dump();
  EXPECT_EQ(bps[0]["line"].get<int>(), 1) << resp.dump();

  remove_temp_file(header_path);
}

namespace {
function_t* find_function(program_t* prog, const char* name) {
  for (int i = 0; i < prog->num_functions_defined; i++) {
    if (prog->function_table[i].funcname && std::string(prog->function_table[i].funcname) == name) {
      return &prog->function_table[i];
    }
  }
  return nullptr;
}

// The debugger's local-name table for `fn` (lpc_debugger_local_names(),
// indexed like function_table), or nullptr when none was captured.
const lpc_local_names_t* names_of(program_t* prog, function_t* fn) {
  lpc_local_names_t** table = lpc_debugger_local_names(prog);
  return table ? table[fn - prog->function_table] : nullptr;
}

std::string local_name_str(program_t* prog, function_t* fn, int slot) {
  const lpc_local_names_t* names = names_of(prog, fn);
  if (!names || slot < 0 || slot >= names->count || !names->names[slot]) {
    return "";
  }
  return names->names[slot];
}
}  // namespace

// Regression coverage for the compiler-emitted local/argument name table
// (DESIGN.md §9): captured in rule_func() (grammar_rules.cc) whenever
// "debugger port" is set, consumed by inspect.cc's local_name_for().
// Exercised at the compiler level (lpc_debugger_local_names())
// rather than through a live stopped-VM session -- inspect.cc's own logic
// for resolving it at a real breakpoint is a thin, separately-reviewed
// lookup over this same table.
TEST_F(DebuggerTest, LocalNamesAreCapturedWhenEnabled) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;

  program_t* prog = compile_file(
      "int add(int first, int second) {\n"
      "  int total;\n"
      "  total = first + second;\n"
      "  return total;\n"
      "}\n",
      "dbgtest_local_names");

  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;

  ASSERT_NE(prog, nullptr);
  DEFER { deallocate_program(prog); };
  function_t* fn = find_function(prog, "add");
  ASSERT_NE(fn, nullptr);
  ASSERT_EQ(fn->num_arg, 2);
  ASSERT_EQ(fn->num_local, 1);
  ASSERT_NE(names_of(prog, fn), nullptr);

  EXPECT_EQ(local_name_str(prog, fn, 0), "first");
  EXPECT_EQ(local_name_str(prog, fn, 1), "second");
  EXPECT_EQ(local_name_str(prog, fn, 2), "total");
}

// The feature's whole point is zero behavior/cost change when unused:
// "debugger port" 0 (the default) must produce no local-name table at all.
TEST_F(DebuggerTest, LocalNamesNotCapturedWhenDebuggerPortIsZero) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 0;

  program_t* prog =
      compile_file("int add(int first, int second) { return first + second; }\n",
                   "dbgtest_local_names_off");

  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;

  ASSERT_NE(prog, nullptr);
  DEFER { deallocate_program(prog); };
  ASSERT_GT(prog->num_functions_defined, 0);
  for (int i = 0; i < prog->num_functions_defined; i++) {
    EXPECT_EQ(names_of(prog, &prog->function_table[i]), nullptr);
  }
}

// Capturing names must not change the compiled program: the names live in the
// debugger's own table, not this program's string table, so enabling the
// debugger cannot shift string indexes, widen operands, or push a program
// over the string-count limit (they used to be interned into prog->strings).
TEST_F(DebuggerTest, LocalNamesLeaveTheCompiledProgramUnchanged) {
  const char* src =
      "string greet(string who, int times) { string out = \"\"; int i;\n"
      "  for (i = 0; i < times; i++) out += \"hi \" + who; return out; }\n";
  program_t* off = nullptr;
  program_t* on = nullptr;
  DEFER {
    if (on) deallocate_program(on);
    if (off) deallocate_program(off);
  };
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 0;
  off = compile_file(src, "dbgtest_names_identity");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 47111;
  on = compile_file(src, "dbgtest_names_identity");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;

  ASSERT_NE(off, nullptr);
  ASSERT_NE(on, nullptr);
  function_t* fn = find_function(on, "greet");
  ASSERT_NE(fn, nullptr);
  ASSERT_NE(names_of(on, fn), nullptr);  // names were captured...
  EXPECT_EQ(local_name_str(on, fn, 2), "out");
  // ...without touching the program itself.
  ASSERT_EQ(off->num_strings, on->num_strings);
  for (int i = 0; i < off->num_strings; i++) {
    EXPECT_STREQ(off->strings[i], on->strings[i]) << "string " << i;
  }
  ASSERT_EQ(off->program_size, on->program_size);
  EXPECT_EQ(memcmp(off->program, on->program, off->program_size), 0);
}

// Scoping caveat pinned by DESIGN.md §9's "Scoping honesty" note: a local
// declared inside a for() block goes out of scope via pop_n_locals() before
// the function ends, so rule_func()'s capture (which only sees
// locals_ptr[0..current_number_of_locals) at the very end) can't recover its
// name -- but the runtime SLOT it used stays permanently reserved
// (max_num_locals never shrinks), so a later top-level local can land at a
// higher slot number, leaving a real gap in the middle of the table. Must
// not crash walking that gap, and locals declared after it must still
// resolve correctly.
TEST_F(DebuggerTest, LocalNamesLeaveGapForScopedOutLoopVariable) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;

  program_t* prog = compile_file(
      "int scoped() {\n"
      "  int total;\n"
      "  for (int i = 0; i < 3; i++) {\n"
      "    total += i;\n"
      "  }\n"
      "  int after;\n"
      "  after = total;\n"
      "  return after;\n"
      "}\n",
      "dbgtest_local_names_scoped");

  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;

  ASSERT_NE(prog, nullptr);
  DEFER { deallocate_program(prog); };
  function_t* fn = find_function(prog, "scoped");
  ASSERT_NE(fn, nullptr);
  ASSERT_NE(names_of(prog, fn), nullptr);

  EXPECT_EQ(local_name_str(prog, fn, 0), "total");

  int total_slots = fn->num_arg + fn->num_local;
  bool found_after = false;
  for (int slot = 1; slot < total_slots; slot++) {
    if (local_name_str(prog, fn, slot) == "after") {
      found_after = true;
    }
  }
  EXPECT_TRUE(found_after) << "a local declared after the closed for-loop scope must still "
                              "resolve, even though the loop variable's slot does not";
}

namespace {
svalue_t* fixture_global(object_t* ob, const char* name) {
  lpc_type_t type;
  int idx = find_global_variable(ob->prog, name, &type, 0);
  return idx == -1 ? nullptr : &ob->variables[idx];
}
}  // namespace

// setVariable's object-global path (VarHandle::kObject), which -- unlike
// the frame-scoped arg/local path -- needs no live/stopped VM frame, just a
// resolvable object_t*, so it's exercisable directly here. The frame-scoped
// path is covered end-to-end by tools/dap-smoke.js (a real breakpoint hit
// against a real stopped VM).
TEST_F(DebuggerTest, SetVariableWritesObjectGlobal) {
  object_t* ob = LoadFixture("int counter = 10;\n", "dbgtest_setvar_global", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* counter = fixture_global(ob, "counter");
  ASSERT_NE(counter, nullptr);
  ASSERT_EQ(counter->type, T_NUMBER);
  ASSERT_EQ(counter->u.number, 10);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  std::string err;
  dbg::djson body =
      dbg::set_variable_request({{"variablesReference", ref}, {"name", "counter"}, {"value", "42"}},
                                err);
  EXPECT_FALSE(body.is_null()) << "err: " << err;
  EXPECT_EQ(body["value"].get<std::string>(), "42");
  EXPECT_EQ(counter->type, T_NUMBER);
  EXPECT_EQ(counter->u.number, 42);

  // A string literal must also work, and must correctly release the old
  // (now-overwritten) T_NUMBER value -- nothing to free there, but this
  // pins that assign_svalue(), not a hand-rolled overwrite, is used.
  body = dbg::set_variable_request(
      {{"variablesReference", ref}, {"name", "counter"}, {"value", "\"hello\""}}, err);
  EXPECT_FALSE(body.is_null()) << "err: " << err;
  ASSERT_EQ(counter->type, T_STRING);
  EXPECT_STREQ(counter->u.string, "hello");

  dbg::g_session.handles.clear();
}

TEST_F(DebuggerTest, SetVariableRejectsUnsupportedSyntaxAndLeavesValueUnchanged) {
  object_t* ob = LoadFixture("int counter = 10;\n", "dbgtest_setvar_reject", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* counter = fixture_global(ob, "counter");
  ASSERT_NE(counter, nullptr);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  std::string err;
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", ref}, {"name", "counter"}, {"value", "({1,2,3})"}}, err);
  EXPECT_TRUE(body.is_null());
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(counter->type, T_NUMBER);
  EXPECT_EQ(counter->u.number, 10) << "a rejected write must not touch the target";

  dbg::g_session.handles.clear();
}

TEST_F(DebuggerTest, SetVariableWritesArrayElement) {
  object_t* ob = LoadFixture("mixed *arr = ({100, 200, 300});\n", "dbgtest_setvar_array",
                             /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  ASSERT_EQ(arr_sv->type, T_ARRAY);

  dbg::g_session.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  std::string err;
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", ref}, {"name", "[1]"}, {"value", "999"}}, err);
  EXPECT_FALSE(body.is_null()) << "err: " << err;
  EXPECT_EQ(arr_sv->u.arr->item[0].u.number, 100) << "only index 1 should change";
  EXPECT_EQ(arr_sv->u.arr->item[1].u.number, 999);
  EXPECT_EQ(arr_sv->u.arr->item[2].u.number, 300);

  dbg::g_session.handles.clear();
}

// Use-after-free regression: setVariable writes a scalar over a slot that held
// a COMPOUND value; assign_svalue() frees that compound. Any outstanding
// variablesReference handle that borrowed a raw pointer into the freed value
// (here: a handle for the nested array the client had expanded) is left
// dangling, and the next variables/setVariable on it reads array_t::size off
// freed memory -- a heap-use-after-free (crash / memory disclosure), reachable
// within a single valid stopped session using only documented DAP requests.
// The fix invalidates the whole handle table after any mutating setVariable;
// this test asserts that, and that re-using the stale handle is now a clean
// miss rather than a freed-memory read (it aborts under ASan without the fix).
TEST_F(DebuggerTest, SetVariableOverCompoundInvalidatesAliasingHandles) {
  object_t* ob = LoadFixture("mixed *arr = ({ ({9, 10}), 200 });\n",
                             "dbgtest_setvar_uaf", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  ASSERT_EQ(arr_sv->type, T_ARRAY);
  ASSERT_EQ(arr_sv->u.arr->item[0].type, T_ARRAY) << "arr[0] must be the nested array";

  // Handle 0: the outer array (client expands `arr`).
  dbg::g_session.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr});
  int outer_ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  // Handle 1: the nested array arr[0] (client expands arr[0] -> ({9,10})).
  dbg::g_session.handles.push_back(
      {dbg::VarHandle::kArray, 0, arr_sv->u.arr->item[0].u.arr});
  int inner_ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  // Overwrite the outer element that holds the nested array with a scalar:
  // assign_svalue() frees ({9,10}).  inner_ref now aliases freed memory.
  std::string err;
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", outer_ref}, {"name", "[0]"}, {"value", "42"}}, err);
  ASSERT_FALSE(body.is_null()) << "err: " << err;
  EXPECT_EQ(arr_sv->u.arr->item[0].type, T_NUMBER);
  EXPECT_EQ(arr_sv->u.arr->item[0].u.number, 42);

  // The fix: the mutating write dropped every handle, so the dangling
  // inner_ref can no longer be dereferenced.
  EXPECT_TRUE(dbg::g_session.handles.empty())
      << "setVariable must invalidate handles after freeing a compound";

  // Re-using the stale handle must be a clean miss, NOT a freed-memory read
  // (without the fix this line is a heap-use-after-free that ASan aborts on).
  dbg::djson vars = dbg::build_variables(inner_ref, /*start=*/0, /*count=*/10);
  EXPECT_TRUE(vars["variables"].empty());
  dbg::djson sv = dbg::set_variable_request(
      {{"variablesReference", inner_ref}, {"name", "[0]"}, {"value", "7"}}, err);
  EXPECT_TRUE(sv.is_null());

  dbg::g_session.handles.clear();
}

// Review finding (heap use-after-free): a `pause` can stop BETWEEN two
// instructions while the eval stack holds an lvalue pointing INTO a container
// -- e.g. &a[0]->item[1] while `a[0][1] = k` is half executed. If setVariable
// then displaced the container and freed it, the resumed store wrote freed
// memory. Displaced compound values are now kept (Session::displaced) until
// the client is gone and the VM is idle (release_displaced()).
TEST_F(DebuggerTest, SetVariableKeepsDisplacedValueAliveForAPausedStore) {
  object_t* ob = LoadFixture("mixed *arr = ({ ({9, 10}), 200 });\n",
                             "dbgtest_setvar_inflight", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  array_t* inner = arr_sv->u.arr->item[0].u.arr;
  svalue_t* in_flight = &inner->item[1];  // what a paused index lvalue holds

  dbg::g_session.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr});
  int outer_ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  std::string err;
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", outer_ref}, {"name", "[0]"}, {"value", "42"}}, err);
  ASSERT_FALSE(body.is_null()) << "err: " << err;
  EXPECT_EQ(arr_sv->u.arr->item[0].u.number, 42);
  ASSERT_EQ(dbg::g_session.displaced.size(), 1u);

  // The paused instruction resumes and stores through its lvalue. Without
  // the fix `inner` is freed here and ASan reports a heap-use-after-free.
  svalue_t five{};
  five.type = T_NUMBER;
  five.u.number = 5;
  assign_svalue(in_flight, &five);
  EXPECT_EQ(inner->item[1].u.number, 5);

  // Kept while stopped or in hook, then released once resumed and idle (even
  // while still attached).
  dbg::ClientConnState const was_conn = dbg::g_session.conn_state;
  dbg::RunState const was_run = dbg::g_session.run_state;
  dbg::g_session.conn_state = dbg::ClientConnState::kAttached;
  dbg::g_session.run_state = dbg::RunState::kStopped;
  dbg::release_displaced();
  EXPECT_EQ(dbg::g_session.displaced.size(), 1u) << "kept while VM is stopped";
  dbg::g_session.run_state = dbg::RunState::kRunning;
  dbg::release_displaced();
  EXPECT_TRUE(dbg::g_session.displaced.empty());
  dbg::g_session.run_state = was_run;
  dbg::g_session.conn_state = was_conn;
  dbg::g_session.handles.clear();
}

// Review finding: the driver chdir()s into "mudlib directory" at boot, so
// the mudlib root is the current directory. Prefixing the configured
// directory again broke any relative one ("../lib" -> "../lib/../lib/...").
TEST_F(DebuggerTest, SourceRequestResolvesAgainstTheMudlibRootNotTheConfigString) {
  char* saved = CONFIG_STR(__MUD_LIB_DIR__);
  static char relative[] = "../no-such-dir-relative-to-the-mudlib";
  CONFIG_STR(__MUD_LIB_DIR__) = relative;
  std::string content, err;
  bool const ok = dbg::read_mudlib_file("/single/master.lpc", content, err);
  CONFIG_STR(__MUD_LIB_DIR__) = saved;
  EXPECT_TRUE(ok) << err;
  EXPECT_NE(content.find("valid_debugger"), std::string::npos);
}

// Regression: a client-supplied array element name whose digits overflow an
// int ("[99999999999]") must be rejected cleanly, not throw. parse_index_name
// used std::stoi, which throws std::out_of_range here; that exception would
// unwind out of set_variable_request -> handle_request -> transport_tcp.cc's
// libevent C callback, aborting the whole driver. An attached client is already
// privileged, so this is a robustness/DoS fix, not a privilege boundary.
TEST_F(DebuggerTest, SetVariableRejectsOutOfRangeArrayIndexWithoutThrowing) {
  object_t* ob = LoadFixture("mixed *arr = ({100, 200, 300});\n",
                             "dbgtest_setvar_bigindex", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  ASSERT_EQ(arr_sv->type, T_ARRAY);

  dbg::g_session.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  std::string err;
  // Both an int-overflowing index and a long-but-in-range-of-long index that
  // still exceeds INT_MAX must be rejected without throwing.
  for (const char* bad : {"[99999999999]", "[3000000000]"}) {
    err.clear();
    dbg::djson body = dbg::set_variable_request(
        {{"variablesReference", ref}, {"name", bad}, {"value", "1"}}, err);
    EXPECT_TRUE(body.is_null()) << "index " << bad << " should be rejected";
    EXPECT_FALSE(err.empty());
  }
  // Original array untouched.
  EXPECT_EQ(arr_sv->u.arr->item[0].u.number, 100);
  EXPECT_EQ(arr_sv->u.arr->item[1].u.number, 200);
  EXPECT_EQ(arr_sv->u.arr->item[2].u.number, 300);

  dbg::g_session.handles.clear();
}

TEST_F(DebuggerTest, SetVariableWritesMappingValue) {
  object_t* ob = LoadFixture("mapping m = ([\"hello\": \"world\"]);\n", "dbgtest_setvar_mapping",
                             /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* map_sv = fixture_global(ob, "m");
  ASSERT_NE(map_sv, nullptr);
  ASSERT_EQ(map_sv->type, T_MAPPING);

  dbg::g_session.handles.push_back({dbg::VarHandle::kMapping, 0, map_sv->u.map});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  std::string err;
  // The DAP `name` for a mapping entry is the KEY's preview text (a quoted
  // string here), matching what build_variables() renders.
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", ref}, {"name", "\"hello\""}, {"value", "\"there\""}}, err);
  EXPECT_FALSE(body.is_null()) << "err: " << err;

  svalue_t* val = find_string_in_mapping(map_sv->u.map, "hello");
  ASSERT_NE(val, nullptr);
  ASSERT_EQ(val->type, T_STRING);
  EXPECT_STREQ(val->u.string, "there");

  dbg::g_session.handles.clear();
}

// Regression: the DAP `variables` request carries client-controlled
// `start`/`count` ints straight from JSON. build_variables() paged with
// `for (i = start; i < end; i++)` where `end = min(size, start + count)` and
// NEVER clamped `start` to >= 0. A hostile-or-buggy attached client sending
// {"start":-1} (or any negative start) drove the array/class/buffer/local/
// global render loops to index BEFORE element 0 -- an out-of-bounds heap read
// whose bytes were then serialized straight back to the client as a variable
// preview (memory disclosure), and could crash the driver outright. A large
// positive `start` additionally overflowed the signed `start + count`. An
// attached client is already privileged (and loopback attaches need no
// password), so this is a robustness/OOB-read fix rather than an auth-boundary
// one, but it MUST NOT read out of bounds regardless. ASan/UBSan over this
// test is what actually proves the negative index is never dereferenced.
TEST_F(DebuggerTest, BuildVariablesClampsHostileStartWithoutReadingOutOfBounds) {
  object_t* ob = LoadFixture("mixed *arr = ({100, 200, 300});\n",
                             "dbgtest_vars_hostile_start", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  ASSERT_EQ(arr_sv->type, T_ARRAY);

  dbg::g_session.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr});
  int ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  // Negative start clamps to 0: the full array renders, in order, and no index
  // before [0] is ever touched.
  dbg::djson neg = dbg::build_variables(ref, /*start=*/-1, /*count=*/100);
  ASSERT_TRUE(neg.contains("variables"));
  ASSERT_EQ(neg["variables"].size(), 3u) << neg.dump();
  EXPECT_EQ(neg["variables"][0]["value"].get<std::string>(), "100");
  EXPECT_EQ(neg["variables"][2]["value"].get<std::string>(), "300");

  // Deeply negative start with a small count: still clamped to [0, 3), never a
  // window of negative indices.
  dbg::djson deep = dbg::build_variables(ref, /*start=*/-1000000, /*count=*/5);
  EXPECT_EQ(deep["variables"].size(), 3u) << deep.dump();

  // Huge positive start must not overflow start + count and must page past the
  // end cleanly (empty), not wrap to a negative window.
  dbg::djson big = dbg::build_variables(ref, /*start=*/2147483647, /*count=*/100);
  EXPECT_EQ(big["variables"].size(), 0u) << big.dump();

  // The array itself must be completely untouched by any of the above.
  EXPECT_EQ(arr_sv->u.arr->item[0].u.number, 100);
  EXPECT_EQ(arr_sv->u.arr->item[1].u.number, 200);
  EXPECT_EQ(arr_sv->u.arr->item[2].u.number, 300);

  dbg::g_session.handles.clear();
}

// Object/file introspection (fluffos_objects / fluffos_object / fluffos_files
// custom DAP requests, §8.3): unlike everything above, these work on a
// LIVE, RUNNING mud -- no stopped frame or handle table involved -- so
// they're exercised directly against build_objects_list()/build_object_info()
// without any g_session setup. tools/dap-smoke.js covers the same requests
// end-to-end over the wire; these pin the underlying obj_list-walk logic in
// isolation.
TEST_F(DebuggerTest, BuildObjectsListFindsLoadedObjectByFilter) {
  object_t* ob = LoadFixture("int x;\n", "dbgtest_objlist_probe");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->obname, nullptr);

  dbg::djson resp = dbg::build_objects_list("dbgtest_objlist_probe", 0, 0);
  ASSERT_TRUE(resp.contains("objects"));
  auto& objs = resp["objects"];
  ASSERT_EQ(objs.size(), 1u) << resp.dump();
  EXPECT_EQ(objs[0]["name"].get<std::string>(), std::string("/") + ob->obname);
  EXPECT_EQ(objs[0]["program"].get<std::string>(), std::string("/") + ob->prog->filename);
  EXPECT_FALSE(objs[0]["clone"].get<bool>());

  // A filter matching nothing must report zero matches, not everything.
  dbg::djson miss = dbg::build_objects_list("no_such_object_should_exist_zzz", 0, 0);
  EXPECT_EQ(miss["objects"].size(), 0u);
  EXPECT_EQ(miss["total"].get<int>(), 0);
}

TEST_F(DebuggerTest, BuildObjectsListPaginatesWithStartAndCount) {
  // Two objects sharing a filterable prefix so pagination has >1 match to
  // page across; unfiltered would also match every other object already
  // loaded by prior tests/fixtures in this same (long-lived) driver
  // process, which is exactly why a real total/pagination check needs its
  // own distinguishing filter rather than assuming a clean obj_list.
  ASSERT_NE(LoadFixture("int x;\n", "dbgtest_objpage_a"), nullptr);
  ASSERT_NE(LoadFixture("int x;\n", "dbgtest_objpage_b"), nullptr);

  dbg::djson page0 = dbg::build_objects_list("dbgtest_objpage_", 0, 1);
  EXPECT_EQ(page0["objects"].size(), 1u);
  EXPECT_EQ(page0["total"].get<int>(), 2);

  dbg::djson page1 = dbg::build_objects_list("dbgtest_objpage_", 1, 1);
  EXPECT_EQ(page1["objects"].size(), 1u);
  EXPECT_NE(page0["objects"][0]["name"].get<std::string>(),
            page1["objects"][0]["name"].get<std::string>())
      << "different pages must return different objects, not the same one twice";
}

TEST_F(DebuggerTest, BuildObjectInfoReportsFunctionsAndVariables) {
  // Both globals are given real initializers and loaded with callcreate=true
  // so __INIT() actually runs -- an uninitialized LPC variable's RUNTIME
  // representation is always the generic undefined value (T_NUMBER 0)
  // regardless of its declared static type, so an uninitialized `string`
  // would render as type "int" here, not "string".
  object_t* ob = LoadFixture(
      "int counter = 5;\n"
      "string label = \"hi\";\n"
      "int bump() { return ++counter; }\n"
      "int other() { return 0; }\n",
      "dbgtest_objinfo_probe", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  dbg::djson info = dbg::build_object_info(std::string("/") + ob->obname);
  ASSERT_TRUE(info["found"].get<bool>()) << info.dump();
  EXPECT_EQ(info["name"].get<std::string>(), std::string("/") + ob->obname);
  EXPECT_EQ(info["program"].get<std::string>(), std::string("/") + ob->prog->filename);
  EXPECT_FALSE(info["clone"].get<bool>());
  EXPECT_GE(info["functions"].get<int>(), 2) << "bump() and other() must both be counted";

  auto& vars = info["variables"];
  bool found_counter = false, found_label = false;
  for (auto& v : vars) {
    if (v["name"] == "counter") {
      found_counter = true;
      EXPECT_EQ(v["type"], "int");
    }
    if (v["name"] == "label") {
      found_label = true;
      EXPECT_EQ(v["type"], "string");
    }
  }
  EXPECT_TRUE(found_counter) << vars.dump();
  EXPECT_TRUE(found_label) << vars.dump();

  // A leading-slash-optional, non-existent, or destructed object must
  // report found:false cleanly rather than crashing (the object is
  // re-looked-up by name per request, precisely so destruction between two
  // fluffos/object calls is a clean miss, never a dangling pointer -- §8.3).
  dbg::djson missing = dbg::build_object_info("dbgtest_objinfo_probe_does_not_exist");
  EXPECT_FALSE(missing["found"].get<bool>());

  {
    // destruct_object() can run clean_up()/remove()-style LPC, so it needs
    // the same recovery-point guard as LoadFixture() above.
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(ob);
      pop_context(&econ);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "destruct_object() threw";
    }
  }
  dbg::djson afterDestruct = dbg::build_object_info(std::string("/") + ob->obname);
  EXPECT_FALSE(afterDestruct["found"].get<bool>())
      << "a destructed object must not be reported as found";
}

// T_PROMISE (0x10000) postdates this debugger. It used to fall into the
// default arm of type_name()/preview() and render as type "mixed" with the
// value "<type 0x10000>" -- which is exactly what the local holding another
// async call's result looks like in a stopped frame. Driven through
// build_object_info(), which renders object globals without needing a
// stopped frame (the frame-scoped path shares type_name()/preview()).
TEST_F(DebuggerTest, PromiseGlobalsRenderAsPromiseWithTheirState) {
  object_t* ob = LoadFixture(
      "mixed waiting = promise_create();\n"
      "mixed done = promise_create();\n"
      "void create() { promise_resolve(done, 7); }\n",
      "dbgtest_promise_probe", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  dbg::djson info = dbg::build_object_info(std::string("/") + ob->obname);
  ASSERT_TRUE(info["found"].get<bool>()) << info.dump();
  bool saw_waiting = false, saw_done = false;
  for (auto& v : info["variables"]) {
    if (v["name"] == "waiting") {
      saw_waiting = true;
      EXPECT_EQ(v["type"], "promise") << v.dump();
      EXPECT_EQ(v["value"], "<promise pending>") << v.dump();
    }
    if (v["name"] == "done") {
      saw_done = true;
      EXPECT_EQ(v["type"], "promise") << v.dump();
      EXPECT_EQ(v["value"], "<promise fulfilled>") << v.dump();
    }
  }
  EXPECT_TRUE(saw_waiting && saw_done) << info["variables"].dump();
}

TEST_F(DebuggerTest, BuildFileListListsKnownTestsuiteDirectory) {
  dbg::djson resp = dbg::build_file_list("/single");
  ASSERT_TRUE(resp.contains("files"));
  bool found_master = false;
  for (auto& f : resp["files"]) {
    if (f["name"] == "master.lpc") {
      found_master = true;
      EXPECT_FALSE(f["directory"].get<bool>());
    }
  }
  EXPECT_TRUE(found_master) << resp.dump();
}

TEST_F(DebuggerTest, BuildFileListRejectsPathTraversal) {
  dbg::djson resp = dbg::build_file_list("/../../../etc");
  EXPECT_TRUE(resp.contains("error"));
  ASSERT_TRUE(resp.contains("files"));
  EXPECT_EQ(resp["files"].size(), 0u);
}

TEST_F(DebuggerTest, ReadMudlibFileReturnsRealContentAndRejectsTraversal) {
  std::string content, err;
  ASSERT_TRUE(dbg::read_mudlib_file("/single/master.lpc", content, err)) << err;
  EXPECT_NE(content.find("object connect()"), std::string::npos);

  std::string content2, err2;
  EXPECT_FALSE(dbg::read_mudlib_file("/../../../../etc/passwd", content2, err2));
  EXPECT_FALSE(err2.empty());
}

// Default-deny mudlib gate at attach (docs/apply/master/valid_debugger.md,
// DESIGN.md's security model, item D8). No live transport is needed to
// exercise this: dispatch_message() is the exact entry point the real
// TCP transport calls into (transport_tcp.cc's on_read() handler), and
// transport_send()/transport_kill_client() both already guard on `if (s.client)`
// -- with no live bufferevent* they reduce to queuing into g_session.outq / a
// no-op, so the response can be read straight back out of outq.
// single/master.lpc's valid_debugger() approves everything except a
// "DENY_ME_DEBUGGER" sentinel, which a real client can never present
// (format_peer_ip() always formats an actual peer IP address).
TEST_F(DebuggerTest, AttachSucceedsWhenValidDebuggerApproves) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.outq.clear();
  s.client_addr = "203.0.113.7";  // an arbitrary non-sentinel "real" peer IP

  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"attach","arguments":{}})");

  // A successful attach queues the response FIRST, then an "initialized"
  // event (handle_request()'s attach branch) -- outq.front() is the
  // response; outq.back() would be the event, which has no "success" key.
  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp = dbg::djson::parse(s.outq.front());
  EXPECT_TRUE(resp["success"].get<bool>()) << resp.dump();
  EXPECT_TRUE(s.is_attached());

  // Leave the session as this test found it: update_flags() recomputes
  // g_lpc_debug_flags purely from session state, so a bare `s.conn_state =
  // kDisconnected` without it would leave the real (eval-loop-hot-path) flag
  // stuck reporting ATTACHED after this test returns.
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.outq.clear();
  dbg::update_flags();
}

TEST_F(DebuggerTest, AttachDeniedWhenValidDebuggerRejects) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.outq.clear();
  s.client_addr = "DENY_ME_DEBUGGER";

  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"attach","arguments":{}})");

  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(resp["success"].get<bool>()) << resp.dump();
  EXPECT_FALSE(s.is_attached()) << "master::valid_debugger() denial must not attach the session";

  s.outq.clear();
}

// Regression: a client may send a DAP field whose JSON type is wrong (a
// numeric "type"/"command", a string "seq"). nlohmann's value<T>() THROWS
// type_error.302 on such a mismatch. Some of these reads happen OUTSIDE
// handle_request()'s try/catch -- dispatch_message()'s "type" probe, and
// send_response()'s "seq"/"command" echo, which handle_request()'s own catch
// handler re-invokes. dispatch_message() is the exact entry point the
// transport_tcp.cc's libevent read callback calls; a throw escaping it would
// unwind through the C callback frame and abort the driver. Each of these once
// crashed a live driver (unauthenticated, pre-attach). If dispatch_message()
// throws here, this test binary aborts -- so reaching the assertions at all is
// the core guarantee; the response-shape checks confirm graceful handling.
TEST_F(DebuggerTest, MalformedFieldTypesAreHandledWithoutThrowing) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.client_addr = "203.0.113.7";

  // 1) Non-string "type": rejected before handle_request(), no response queued.
  s.outq.clear();
  dbg::dispatch_message(R"({"type":123})");
  EXPECT_TRUE(s.outq.empty()) << "non-request message must not produce a response";

  // 2) Non-string "command": handle_request() throws reading it, the catch
  //    handler must produce a failure response (and must not itself re-throw).
  s.outq.clear();
  dbg::dispatch_message(R"({"type":"request","seq":1,"command":123})");
  ASSERT_FALSE(s.outq.empty());
  {
    dbg::djson resp = dbg::djson::parse(s.outq.back());
    EXPECT_FALSE(resp["success"].get<bool>()) << resp.dump();
    EXPECT_EQ(resp["request_seq"].get<int>(), 1);
  }

  // 3) Non-integer "seq" on an otherwise valid request: send_response() must
  //    tolerate it (echo request_seq 0), not throw.
  s.outq.clear();
  dbg::dispatch_message(R"({"type":"request","seq":"abc","command":"initialize"})");
  ASSERT_FALSE(s.outq.empty());
  {
    dbg::djson resp = dbg::djson::parse(s.outq.front());
    EXPECT_TRUE(resp["success"].get<bool>()) << resp.dump();
    EXPECT_EQ(resp["request_seq"].get<int>(), 0);
    EXPECT_EQ(resp["command"].get<std::string>(), "initialize");
  }

  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.outq.clear();
  dbg::update_flags();
}

// A client-supplied JSON *number* whose stored form is float -- an outright
// float ({"line":1e18}) OR an integer literal too big for int64
// ({"start":99999999999999999999}, which nlohmann must store as a float) --
// used to reach nlohmann's static_cast<int>(json_float) in value<int>()/
// get<int>(). That cast is undefined behavior when the value is outside int's
// range: under the sanitizer/CI build (-fsanitize=undefined) it calls abort()
// DIRECTLY, which the dispatch try/catch (a C++ exception boundary) cannot
// intercept -- a hostile-or-buggy attached client could crash the whole
// driver. json_to_int()/json_arg_int() must coerce without ever performing
// that UB. This test fails (and, built with ENABLE_SANITIZER, aborts) if any
// coercion regresses to a raw value<int>()/get<int>().
TEST_F(DebuggerTest, ClientJsonIntCoercionNeverInvokesFloatCastUB) {
  using dbg::json_arg_int;
  using dbg::json_to_int;

  // Floats far outside int range: clamp, never UB.
  EXPECT_EQ(json_to_int(dbg::djson(1e18), 7), INT_MAX);
  EXPECT_EQ(json_to_int(dbg::djson(-1e18), 7), INT_MIN);
  EXPECT_EQ(json_to_int(dbg::djson(1e300), 7), INT_MAX);
  EXPECT_EQ(json_to_int(dbg::djson(-1e300), 7), INT_MIN);
  // In-range float truncates toward zero.
  EXPECT_EQ(json_to_int(dbg::djson(2.9), 7), 2);
  EXPECT_EQ(json_to_int(dbg::djson(-2.9), 7), -2);
  // NaN and non-numbers fall back to the default.
  EXPECT_EQ(json_to_int(dbg::djson(std::nan("")), 7), 7);
  EXPECT_EQ(json_to_int(dbg::djson("abc"), 7), 7);
  EXPECT_EQ(json_to_int(dbg::djson(true), 7), 7);
  EXPECT_EQ(json_to_int(dbg::djson::array(), 7), 7);
  // Ordinary integers pass through; oversized integers clamp.
  EXPECT_EQ(json_to_int(dbg::djson(42), 7), 42);
  EXPECT_EQ(json_to_int(dbg::djson(-5), 7), -5);
  EXPECT_EQ(json_to_int(dbg::djson(5000000000LL), 7), INT_MAX);
  EXPECT_EQ(json_to_int(dbg::djson(-5000000000LL), 7), INT_MIN);

  // An integer literal beyond int64 is parsed by nlohmann as a float; the
  // coercion must still be safe (this is the exact shape that aborted).
  dbg::djson huge = dbg::djson::parse("99999999999999999999999999");
  EXPECT_TRUE(huge.is_number_float()) << "precondition: nlohmann stores it as float";
  EXPECT_EQ(json_to_int(huge, 7), INT_MAX);

  // Object-keyed reader: missing key / non-object / present.
  dbg::djson obj = dbg::djson::parse(R"({"line":1e18,"start":3})");
  EXPECT_EQ(json_arg_int(obj, "line", 0), INT_MAX);
  EXPECT_EQ(json_arg_int(obj, "start", 0), 3);
  EXPECT_EQ(json_arg_int(obj, "missing", 9), 9);
  EXPECT_EQ(json_arg_int(dbg::djson::array(), "line", 9), 9);

  // End-to-end through the real dispatch path: an attached client sending the
  // hostile setBreakpoints / variables / stackTrace / setVariable payloads
  // must get an ordinary response, not a driver abort. (These aborted before
  // the fix, on the sanitizer build.)
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kStopped;  // variables/stackTrace/setVariable are gated on being stopped
  for (const char* payload : {
           R"({"type":"request","seq":1,"command":"setBreakpoints","arguments":{"source":{"path":"/x"},"breakpoints":[{"line":1e18}]}})",
           R"({"type":"request","seq":2,"command":"setBreakpoints","arguments":{"source":{"path":"/x"},"lines":[99999999999999999999]}})",
           R"({"type":"request","seq":3,"command":"variables","arguments":{"variablesReference":1e18,"start":-1e18,"count":1e18}})",
           R"({"type":"request","seq":4,"command":"stackTrace","arguments":{"startFrame":1e18,"levels":-1e18}})",
           R"({"type":"request","seq":5,"command":"setVariable","arguments":{"variablesReference":1e18,"name":"x","value":"1"}})",
       }) {
    s.outq.clear();
    dbg::dispatch_message(payload);  // must not abort
    ASSERT_FALSE(s.outq.empty()) << "no response for: " << payload;
  }
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.run_state = dbg::RunState::kRunning;
  s.outq.clear();
  dbg::breakpoints_clear_all();
  dbg::update_flags();
}

// Regression: a deeply-nested "arguments" value must not crash the driver.
// handle_request() used to COPY the arguments object (`djson args =
// msg["arguments"]`). nlohmann's parser and destructor are iterative, but its
// copy constructor recurses once per nesting level, so a client message like
// {"type":"request","command":"initialize","arguments":[[[[...(~100 KB)...]]]]}
// -- well under the 4 MiB inbound cap -- blew the C stack during that copy and
// took the whole driver down with SIGSEGV. Critically the copy happened BEFORE
// the attach/auth gate, so a merely-connected (unauthenticated) client could
// trigger it: a pre-attach DoS. dispatch_message() is the exact entry point
// the transport feeds; the fix binds `args` by const reference (no copy).
// Under ENABLE_SANITIZER this test stack-overflow-aborts without the fix.
TEST_F(DebuggerTest, DeeplyNestedArgumentsDoesNotOverflowStack) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kDisconnected;  // prove the pre-attach reachability
  s.was_authed_session = false;
  s.run_state = dbg::RunState::kRunning;
  s.client = nullptr;

  // Depth chosen well past the observed ~50k overflow threshold on an 8 MiB
  // stack, but small enough to stay far under the 4 MiB message cap.
  const int kDepth = 120000;

  // Deeply-nested array as the arguments value.
  {
    std::string payload = R"({"type":"request","seq":1,"command":"initialize","arguments":)";
    payload += std::string(kDepth, '[');
    payload += std::string(kDepth, ']');
    payload += "}";
    s.outq.clear();
    dbg::dispatch_message(payload);  // must not crash
    // initialize ignores arguments and still answers -> a response was queued,
    // proving we got past the (former) copy without dying.
    EXPECT_FALSE(s.outq.empty());
  }

  // Deeply-nested object as the arguments value (copy ctor recurses on objects
  // too).
  {
    std::string payload = R"({"type":"request","seq":2,"command":"initialize","arguments":)";
    for (int i = 0; i < kDepth; i++) payload += R"({"a":)";
    payload += "1";
    for (int i = 0; i < kDepth; i++) payload += "}";
    payload += "}";
    s.outq.clear();
    dbg::dispatch_message(payload);  // must not crash
    EXPECT_FALSE(s.outq.empty());
  }

  s.outq.clear();
  dbg::update_flags();
}

// Function breakpoints (DAP setFunctionBreakpoints, DESIGN.md 18.3): `fn` or
// `path::fn`, bound to the entry address of each program that DEFINES the
// function -- an inherited one is broken once, in its defining program --
// pending until such a program loads.
TEST_F(DebuggerTest, FunctionBreakpointsBindToDefiningProgramsAndWaitForLoads) {
  const char* base_file = "data/dbgtest_fb_base.lpc";
  const char* child_file = "data/dbgtest_fb_child.lpc";
  DEFER {
    remove_temp_file(child_file);
    remove_temp_file(base_file);
  };
  {
    std::ofstream b(base_file);
    b << "int foo() { return 1; }\n";
    std::ofstream c(child_file);
    c << "inherit \"/data/dbgtest_fb_base\";\nint bar() { return foo() + 1; }\n";
  }
  auto load = [](const char* name) -> object_t* {
    object_t* ob = nullptr;
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object(name, 0);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    return ob;
  };
  object_t* child = load("/data/dbgtest_fb_child");
  ASSERT_NE(child, nullptr);
  program_t* base = child->prog->inherit[0].prog;
  function_t* foo = find_function(base, "foo");
  ASSERT_NE(foo, nullptr);

  auto& s = dbg::g_session;
  dbg::djson resp = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "foo"}},
                                          {{"name", "/data/dbgtest_fb_child::foo"}},
                                          {{"name", "/data/dbgtest_fb_base.c::foo"}},
                                          {{"name", "dbgtest_not_yet_defined"}},
                                          {{"name", ""}}})}});
  auto& r = resp["breakpoints"];
  ASSERT_EQ(r.size(), 5u) << resp.dump();
  EXPECT_TRUE(r[0]["verified"].get<bool>()) << "foo is defined (in the base program)";
  EXPECT_FALSE(r[1]["verified"].get<bool>()) << "the child inherits foo, it does not define it";
  EXPECT_TRUE(r[2]["verified"].get<bool>()) << "path::fn, extension-blind";
  EXPECT_FALSE(r[3]["verified"].get<bool>()) << "pending";
  EXPECT_FALSE(r[4]["verified"].get<bool>());
  EXPECT_TRUE(r[4].contains("message")) << "an empty name is rejected with a reason";

  // Bound once, at foo's entry in its defining program.
  auto it = s.bp_addrs.find(base->program + foo->address);
  ASSERT_NE(it, s.bp_addrs.end());
  ASSERT_FALSE(it->second.empty());
  EXPECT_TRUE(dbg::is_function_breakpoint(it->second.front()));
  int foo_bindings = 0;
  for (const auto& [addr, ids] : s.bp_addrs) {
    for (int id : ids) {
      foo_bindings += (id == r[0]["id"].get<int>());
    }
  }
  EXPECT_EQ(foo_bindings, 1);

  // The pending one binds, with a `changed` event, when a definer loads.
  dbg::ClientConnState const was_conn = s.conn_state;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.outq.clear();
  object_t* later = LoadFixture("int dbgtest_not_yet_defined() { return 7; }\n",
                                "dbgtest_fb_later");
  s.conn_state = was_conn;
  ASSERT_NE(later, nullptr);
  bool bound = false;
  for (const auto& text : s.outq) {
    dbg::djson m = dbg::djson::parse(text, nullptr, false);
    bound |= m.is_object() && m.value("event", "") == "breakpoint" &&
             m["body"]["breakpoint"]["id"] == r[3]["id"] &&
             m["body"]["breakpoint"]["verified"] == true;
  }
  s.outq.clear();
  EXPECT_TRUE(bound) << "pending function breakpoint did not report binding";

  remove_temp_file(child_file);
  remove_temp_file(base_file);
}

// ---- TCP transport framing ('debugger port') ------------------------------

namespace {
struct FrameRun {
  std::string buf;
  std::vector<std::string> got;
  bool feed(std::string_view bytes) {
    return dbg::raw_frame_feed(buf, bytes.data(), bytes.size(), [this](std::string&& m) {
      got.push_back(std::move(m));
      return true;
    });
  }
};
}  // namespace

TEST_F(DebuggerTest, RawFramingDeliversWholeMessagesAcrossArbitrarySplits) {
  std::string const wire =
      "Content-Length: 2\r\n\r\n{}content-length:7\r\n\r\n{\"a\":1}CONTENT-LENGTH:  0\r\n\r\n";
  for (size_t chunk = 1; chunk <= wire.size(); chunk++) {
    FrameRun r;
    for (size_t i = 0; i < wire.size(); i += chunk) {
      ASSERT_TRUE(r.feed(std::string_view(wire).substr(i, chunk))) << "chunk " << chunk;
    }
    ASSERT_EQ(r.got.size(), 3u) << "chunk " << chunk;
    EXPECT_EQ(r.got[0], "{}");
    EXPECT_EQ(r.got[1], "{\"a\":1}");
    EXPECT_EQ(r.got[2], "");
    EXPECT_TRUE(r.buf.empty());
  }
}

TEST_F(DebuggerTest, RawFramingRefusesAnythingButAContentLengthHeader) {
  // A web page's cross-origin fetch() reaches a loopback port as an HTTP
  // request whose body could be a DAP message: refused on the request line,
  // before any of it is delivered -- even when it arrives a byte at a time.
  std::string const http =
      "POST / HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Length: 2\r\n\r\n{}";
  FrameRun r;
  bool ok = true;
  for (char ch : http) {
    ok = r.feed(std::string_view(&ch, 1));
    if (!ok) {
      break;
    }
  }
  EXPECT_FALSE(ok);
  EXPECT_LE(r.buf.size(), 1u);  // refused on the first wrong byte
  EXPECT_TRUE(r.got.empty());

  for (const char* bad : {
           "Content-Length: 2\r\nContent-Type: x\r\n\r\n{}",  // a second header
           "Content-Length: 2\r\nContent-Length: 2\r\n\r\n{}",
           "Content-Length: -1\r\n\r\n",
           "Content-Length: 0x10\r\n\r\n",
           "Content-Length:\r\n\r\n",
           "Content-Length: 99999999999\r\n\r\n",  // over the inbound cap
           "Content-Length 2\r\n\r\n{}",
       }) {
    FrameRun b;
    EXPECT_FALSE(b.feed(bad)) << bad;
    EXPECT_TRUE(b.got.empty()) << bad;
  }

  // An endless header line is not buffered without bound.
  FrameRun endless;
  EXPECT_TRUE(endless.feed("Content-Length: "));
  EXPECT_FALSE(endless.feed(std::string(2048, ' ')));
}

TEST_F(DebuggerTest, RawFramingStopsDeliveringWhenTheSessionEnds) {
  std::string buf;
  int delivered = 0;
  std::string const two = "Content-Length: 2\r\n\r\n{}Content-Length: 2\r\n\r\n{}";
  EXPECT_TRUE(dbg::raw_frame_feed(buf, two.data(), two.size(), [&](std::string&&) {
    delivered++;
    return false;  // e.g. a bad token closed the connection
  }));
  EXPECT_EQ(delivered, 1);
}

TEST_F(DebuggerTest, DisassembleHandlesMaxMemoryReferenceOffsetWithoutOverflow) {
  std::string err;
  dbg::djson huge = dbg::disassemble_request(
      {{"memoryReference", "0x7fffffffffffffff"}, {"offset", 1}, {"instructionCount", 1}}, err);
  EXPECT_TRUE(huge.is_null());
  EXPECT_FALSE(err.empty());

  object_t* ob = LoadFixture("int f() { return 1; }\n", "dbgtest_disasm_offset");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);
  std::string const ref = dbg::instruction_reference(ob->prog, ob->prog->program);
  ASSERT_FALSE(ref.empty());

  err.clear();
  dbg::djson resp = dbg::disassemble_request(
      {{"memoryReference", ref}, {"offset", -4}, {"instructionCount", 3}}, err);
  EXPECT_TRUE(err.empty()) << err;
  ASSERT_FALSE(resp.is_null());
  ASSERT_EQ(resp["instructions"].size(), 3u);
  EXPECT_FALSE(resp["instructions"][0]["instruction"].get<std::string>().empty());
}

TEST_F(DebuggerTest, HitConditionRejectsZeroModuloAndOverflow) {
  object_t* ob = LoadFixture("int c;\nvoid bump() {\n  c++;\n}\n", "dbgtest/hitcond_limits");
  ASSERT_NE(ob, nullptr);

  for (const char* cond :
       {"% 0", "% -3", "999999999999999999999999", ">= 999999999999999999999999"}) {
    dbg::djson args = {
        {"source", {{"path", "/dbgtest/hitcond_limits.c"}}},
        {"breakpoints", dbg::djson::array({{{"line", 3}, {"hitCondition", cond}}})},
    };
    dbg::djson resp = dbg::set_breakpoints_request(args);
    auto& bps = resp["breakpoints"];
    ASSERT_EQ(bps.size(), 1u) << "cond='" << cond << "'";
    EXPECT_FALSE(bps[0]["verified"].get<bool>()) << "cond='" << cond << "'";
    ASSERT_TRUE(bps[0].contains("message")) << "cond='" << cond << "'";
    EXPECT_FALSE(bps[0]["message"].get<std::string>().empty());
  }
}

TEST_F(DebuggerTest, SlashAndUnderscoreCustomRequestsWork) {
  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  bool const was_authed = s.was_authed_session;
  dbg::RunState const was_run = s.run_state;
  bool const was_in_hook = s.in_hook;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kRunning;
  s.in_hook = false;

  auto call = [&](const std::string& json_req) -> dbg::djson {
    s.outq.clear();
    dbg::dispatch_message(json_req);
    EXPECT_FALSE(s.outq.empty()) << json_req;
    return s.outq.empty() ? dbg::djson() : dbg::djson::parse(s.outq.back());
  };

  dbg::djson objs = call(
      R"({"type":"request","seq":1,"command":"fluffos/objects","arguments":{"filter":"master"}})");
  EXPECT_TRUE(objs["success"].get<bool>()) << objs.dump();
  EXPECT_FALSE(objs["body"]["objects"].empty());

  dbg::djson obj = call(
      R"({"type":"request","seq":2,"command":"fluffos/object","arguments":{"name":"/single/master"}})");
  EXPECT_TRUE(obj["success"].get<bool>()) << obj.dump();
  EXPECT_TRUE(obj["body"]["found"].get<bool>());
  EXPECT_TRUE(obj["body"].contains("generation"));
  EXPECT_TRUE(obj["body"].contains("clones"));

  dbg::djson files = call(
      R"({"type":"request","seq":3,"command":"fluffos/files","arguments":{"path":"/single"}})");
  EXPECT_TRUE(files["success"].get<bool>()) << files.dump();
  EXPECT_FALSE(files["body"]["files"].empty());

  dbg::djson feval = call(
      R"({"type":"request","seq":4,"command":"fluffos/eval","arguments":{"expression":"6 * 7"}})");
  EXPECT_TRUE(feval["success"].get<bool>()) << feval.dump();
  EXPECT_EQ(feval["body"]["result"].get<std::string>(), "42");
  EXPECT_EQ(feval["body"]["type"].get<std::string>(), "int");

  dbg::djson geval = call(
      R"({"type":"request","seq":5,"command":"evaluate","arguments":{"expression":"3 + 4"}})");
  EXPECT_TRUE(geval["success"].get<bool>()) << geval.dump();
  EXPECT_EQ(geval["body"]["result"].get<std::string>(), "7");

  // Also test the underscore alias for eval.
  dbg::djson ueval = call(
      R"({"type":"request","seq":6,"command":"fluffos_eval","arguments":{"expression":"10 + 5"}})");
  EXPECT_TRUE(ueval["success"].get<bool>()) << ueval.dump();
  EXPECT_EQ(ueval["body"]["result"].get<std::string>(), "15");

  // Hover while running is rejected cleanly; local var without active frame fails cleanly.
  dbg::djson rhov = call(
      R"({"type":"request","seq":7,"command":"evaluate","arguments":{"expression":"3 + 4","context":"hover"}})");
  EXPECT_FALSE(rhov["success"].get<bool>()) << rhov.dump();

  dbg::djson rloc = call(
      R"({"type":"request","seq":8,"command":"fluffos/eval","arguments":{"expression":"some_local"}})");
  EXPECT_FALSE(rloc["success"].get<bool>()) << rloc.dump();

  s.outq.clear();
  s.conn_state = was_conn;
  s.was_authed_session = was_authed;
  s.run_state = was_run;
  s.in_hook = was_in_hook;
  dbg::update_flags();
}

TEST_F(DebuggerTest, HoverResolvesMemberAndIndexPathsWithoutExecutingCode) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;

  object_t* ob = LoadFixture(
      "promise g_gate;\n"
      "mapping g_map = ([ \"k\": 77, \"nested\": ({ 88 }) ]);\n"
      "int secret_val = 55;\n"
      "void create() { g_gate = promise_create(); }\n"
      "async void parked_hover(int a, int b) {\n"
      "  int *loc_arr = ({ 100, 200 });\n"
      "  mapping loc_map = ([ \"key\": \"val\", \"sub\": this_object(), 0: 321 ]);\n"
      "  buffer loc_buf = allocate_buffer(2);\n"
      "  loc_buf[0] = 65;\n"
      "  if (!sizeof(loc_arr) || !sizeof(loc_map)) return;\n"
      "  await g_gate;\n"
      "}\n",
      "dbgtest_hover_paths", /*callcreate=*/true);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(ob, nullptr);

  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Call(2, 3).apply("parked_hover", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    FAIL() << "parked_hover threw";
  }
  pop_context(&econ);

  dbg::djson threads = dbg::build_threads();
  int coro_tid = -1;
  for (const auto& t : threads["threads"]) {
    if (t["name"].get<std::string>().find("parked_hover") != std::string::npos) {
      coro_tid = t["id"].get<int>();
      break;
    }
  }
  ASSERT_GT(coro_tid, 1) << threads.dump();
  int const frame_id = dbg::kCoroFrameBase + coro_tid;

  auto hover = [&](const std::string& expr, std::string& err) {
    return dbg::evaluate_request(
        {{"frameId", frame_id}, {"context", "hover"}, {"expression", expr}}, err);
  };

  std::string err;
  dbg::djson r1 = hover("loc_arr[1]", err);
  EXPECT_FALSE(r1.is_null()) << err;
  EXPECT_EQ(r1["result"].get<std::string>(), "200");

  dbg::djson r2 = hover("loc_map[\"key\"]", err);
  EXPECT_FALSE(r2.is_null()) << err;
  EXPECT_EQ(r2["result"].get<std::string>(), "\"val\"");

  dbg::djson r3 = hover("loc_map.key", err);
  EXPECT_FALSE(r3.is_null()) << err;
  EXPECT_EQ(r3["result"].get<std::string>(), "\"val\"");

  dbg::djson r4 = hover("g_map.k", err);
  EXPECT_FALSE(r4.is_null()) << err;
  EXPECT_EQ(r4["result"].get<std::string>(), "77");

  dbg::djson r5 = hover("g_map[\"nested\"][0]", err);
  EXPECT_FALSE(r5.is_null()) << err;
  EXPECT_EQ(r5["result"].get<std::string>(), "88");

  dbg::djson r6 = hover("loc_map.sub->secret_val", err);
  EXPECT_FALSE(r6.is_null()) << err;
  EXPECT_EQ(r6["result"].get<std::string>(), "55");

  dbg::djson r7 = hover("loc_buf[0]", err);
  EXPECT_FALSE(r7.is_null()) << err;
  EXPECT_EQ(r7["result"].get<std::string>(), "65");

  dbg::djson r8 = hover("loc_map[0]", err);
  EXPECT_FALSE(r8.is_null()) << err;
  EXPECT_EQ(r8["result"].get<std::string>(), "321");

  dbg::djson r9 = hover("a + b", err);
  EXPECT_FALSE(r9.is_null()) << err;
  EXPECT_EQ(r9["result"].get<std::string>(), "5");

  dbg::djson r10 = hover("loc_map.missing", err);
  EXPECT_FALSE(r10.is_null()) << err;
  EXPECT_EQ(r10["result"].get<std::string>(), "0");

  EXPECT_TRUE(hover("parked_hover(1, 2)", err).is_null());
  EXPECT_TRUE(hover("loc_arr[99]", err).is_null());
}

TEST_F(DebuggerTest, BuildVariablesAndSetVariableReachMappingLastBucket) {
  object_t* ob = LoadFixture(
      "mapping m = ([]); void create() {\n"
      "  for (int i = 0; i < 32; i++) m[\"k\" + i] = i;\n"
      "}\n",
      "dbgtest_mapping_all_buckets", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* map_sv = fixture_global(ob, "m");
  ASSERT_NE(map_sv, nullptr);
  ASSERT_EQ(map_sv->type, T_MAPPING);
  ASSERT_EQ(MAP_COUNT(map_sv->u.map), 32u);

  dbg::g_session.handles.push_back({dbg::VarHandle::kMapping, 0, map_sv->u.map});
  int const ref = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  dbg::djson vars = dbg::build_variables(ref, 0, 100);
  ASSERT_EQ(vars["variables"].size(), 32u) << "last hash bucket must not be skipped";

  for (int i = 0; i < 32; i++) {
    std::string err;
    std::string const key = "\"k" + std::to_string(i) + "\"";
    dbg::djson body = dbg::set_variable_request(
        {{"variablesReference", ref}, {"name", key}, {"value", std::to_string(100 + i)}}, err);
    ASSERT_FALSE(body.is_null()) << "key=" << key << " err=" << err;
    svalue_t* v = find_string_in_mapping(map_sv->u.map, ("k" + std::to_string(i)).c_str());
    ASSERT_NE(v, nullptr);
    EXPECT_EQ(v->u.number, 100 + i);
  }
}

TEST_F(DebuggerTest, DebuggerConfigSecretsProtectedFromLpc) {
  char* saved_pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
  static char test_pw[] = "top-secret-pw";
  CONFIG_STR(__RC_DEBUGGER_PASSWORD__) = test_pw;

  object_t* ob = LoadFixture(
      "int check_pw_blocked() { return catch(get_config(" +
          std::to_string(__RC_DEBUGGER_PASSWORD__) +
          ")) != 0; }\n"
          "int check_set_port_blocked() { return catch(set_config(" +
          std::to_string(__RC_DEBUGGER_PORT__) + ", 9999)) != 0; }\n",
      "dbgtest_rc_protect");
  ASSERT_NE(ob, nullptr);

  auto run_fn = [&](const char* fn) -> LPC_INT {
    error_context_t econ{};
    save_context(&econ);
    LPC_INT res = 0;
    try {
      vm::CallResult r = vm::Call().apply(fn, ob, ORIGIN_DRIVER);
      if (r.is(T_NUMBER)) {
        res = r->u.number;
      }
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << fn << " threw";
    }
    pop_context(&econ);
    return res;
  };

  EXPECT_EQ(run_fn("check_pw_blocked"), 1);
  EXPECT_EQ(run_fn("check_set_port_blocked"), 1);

  CONFIG_STR(__RC_DEBUGGER_PASSWORD__) = saved_pw;
}

TEST_F(DebuggerTest, MudlibFileAccessRejectsBackslashDriveNulAndSymlinkEscape) {
  std::string content, err;
  std::string nul_path = "/single/master.lpc";
  nul_path.insert(7, 1, '\0');
  EXPECT_FALSE(dbg::read_mudlib_file("/\\..\\..\\etc\\passwd", content, err));
  EXPECT_FALSE(dbg::read_mudlib_file("/C:/Windows/System32", content, err));
  EXPECT_FALSE(dbg::read_mudlib_file(nul_path, content, err));

  EXPECT_TRUE(dbg::build_file_list("/\\..\\..").contains("error"));
  EXPECT_TRUE(dbg::build_file_list("/C:/").contains("error"));

#ifndef _WIN32
  const char* link_path = "data/dbgtest_escape_symlink";
  remove_temp_file(link_path);
  if (symlink("/etc", link_path) == 0) {
    DEFER { remove_temp_file(link_path); };
    EXPECT_FALSE(dbg::read_mudlib_file("/data/dbgtest_escape_symlink/hosts", content, err));
    dbg::djson dir = dbg::build_file_list("/data/dbgtest_escape_symlink");
    EXPECT_TRUE(dir.contains("error"));
    dbg::djson parent = dbg::build_file_list("/data");
    bool saw_escape = false;
    for (const auto& e : parent["files"]) {
      if (e["name"] == "dbgtest_escape_symlink") {
        saw_escape = true;
      }
    }
    EXPECT_FALSE(saw_escape) << "directory listing must skip escaping symlinks";
  }
#endif
}

TEST_F(DebuggerTest, SetVariableRefusesTRef) {
  object_t* ob = LoadFixture("mixed *arr = ({ 1 });\n", "dbgtest_tref_setvar", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* slot = &ob->variables[0];
  svalue_t saved_slot = *slot;
  ref_t* refp = make_ref();
  refp->lvalue = &const0;
  slot->type = T_REF;
  slot->subtype = 0;
  slot->u.ref = refp;

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  std::string err;
  dbg::djson body = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "arr"}, {"value", "42"}}, err);
  EXPECT_TRUE(body.is_null());
  EXPECT_NE(err.find("reference"), std::string::npos) << err;
  EXPECT_EQ(slot->type, T_REF);

  kill_ref(refp);
  free_svalue(slot, "DebuggerTest");
  *slot = saved_slot;
}

TEST_F(DebuggerTest, SetVariableLiteralRejectsConcatTrailingEscapeAndFloatOverflow) {
  object_t* ob = LoadFixture("mixed val = 7;\n", "dbgtest_literal_parse", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* val = fixture_global(ob, "val");
  ASSERT_NE(val, nullptr);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  for (const char* bad : {"\"a\" + \"b\"", "\"abc\\", "1e999"}) {
    std::string err;
    dbg::djson res =
        dbg::set_variable_request({{"variablesReference", href}, {"name", "val"}, {"value", bad}}, err);
    EXPECT_TRUE(res.is_null()) << "should reject: " << bad;
    EXPECT_EQ(val->type, T_NUMBER);
    EXPECT_EQ(val->u.number, 7);
  }

  std::string err;
  dbg::djson ok = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "val"}, {"value", "\"a\\\"b\""}}, err);
  ASSERT_FALSE(ok.is_null()) << err;
  ASSERT_EQ(val->type, T_STRING);
  EXPECT_STREQ(val->u.string, "a\"b");
}

TEST_F(DebuggerTest, RawFramingAllowsVscodeJsonRpcContentTypeAndPreAuthLimit) {
  std::string const wire =
      "Content-Type: application/vscode-jsonrpc; charset=utf-8\r\n"
      "Content-Length: 2   \r\n\r\n{}"
      "Content-Length: 7\r\n"
      "Content-Type: application/vscode-jsonrpc\r\n\r\n{\"a\":1}";
  for (size_t chunk = 1; chunk <= wire.size(); chunk++) {
    FrameRun r;
    for (size_t i = 0; i < wire.size(); i += chunk) {
      ASSERT_TRUE(r.feed(std::string_view(wire).substr(i, chunk))) << "chunk " << chunk;
    }
    ASSERT_EQ(r.got.size(), 2u);
    EXPECT_EQ(r.got[0], "{}");
    EXPECT_EQ(r.got[1], "{\"a\":1}");
  }

  std::string buf;
  std::string_view const bad_ct = "Content-Type: text/plain\r\nContent-Length: 2\r\n\r\n{}";
  EXPECT_FALSE(dbg::raw_frame_feed(
      buf, bad_ct.data(), bad_ct.size(), [](std::string&&) { return true; }));

  std::string buf2;
  std::string_view const too_big = "Content-Length: 20000\r\n\r\n";
  EXPECT_FALSE(dbg::raw_frame_feed(
      buf2, too_big.data(), too_big.size(), [](std::string&&) { return true; },
      dbg::kMaxPreAuthMsgBytes));
}

TEST_F(DebuggerTest, MultipleBreakpointsAtSameAddressBothBind) {
  object_t* ob = LoadFixture("int f() {\n  int x = 1;\n  return x;\n}\n", "dbgtest_multi_bp");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  dbg::djson resp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_multi_bp.lpc"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}, {{"line", 2}}})}});
  ASSERT_EQ(resp["breakpoints"].size(), 2u);
  ASSERT_TRUE(resp["breakpoints"][0]["verified"].get<bool>());
  ASSERT_TRUE(resp["breakpoints"][1]["verified"].get<bool>());
  int const id0 = resp["breakpoints"][0]["id"].get<int>();
  int const id1 = resp["breakpoints"][1]["id"].get<int>();

  bool found_both = false;
  for (const auto& [addr, ids] : dbg::g_session.bp_addrs) {
    if (std::find(ids.begin(), ids.end(), id0) != ids.end() &&
        std::find(ids.begin(), ids.end(), id1) != ids.end()) {
      found_both = true;
      break;
    }
  }
  EXPECT_TRUE(found_both) << "both breakpoint IDs must stay bound to the shared address";
}

TEST_F(DebuggerTest, DisassembleNegativeOffsetStaysInProgramNamespace) {
  object_t* ob = LoadFixture("int f() { return 1; }\n", "dbgtest_disasm_ns");
  ASSERT_NE(ob, nullptr);
  std::string const ref = dbg::instruction_reference(ob->prog, ob->prog->program);
  uint64_t const pid = strtoull(ref.c_str(), nullptr, 16) >> 32;

  std::string err;
  dbg::djson resp = dbg::disassemble_request(
      {{"memoryReference", ref}, {"instructionOffset", -100000}, {"instructionCount", 5}}, err);
  ASSERT_TRUE(err.empty()) << err;
  ASSERT_EQ(resp["instructions"].size(), 5u);
  for (const auto& ins : resp["instructions"]) {
    EXPECT_EQ(ins["presentationHint"], "invalid");
    uint64_t const a = strtoull(ins["address"].get<std::string>().c_str(), nullptr, 16);
    EXPECT_EQ(a >> 32, pid) << "padding address must never borrow into pid - 1";
  }
}

TEST_F(DebuggerTest, LocalRootAndSourceReferenceWorkForEditors) {
  auto& s = dbg::g_session;
  s.local_root.clear();
  dbg::djson srcs = dbg::build_loaded_sources();
  int found_ref = 0;
  for (const auto& src : srcs["sources"]) {
    if (src["path"] == "/single/master.lpc" && src.contains("sourceReference")) {
      found_ref = src["sourceReference"].get<int>();
      break;
    }
  }
  ASSERT_GT(found_ref, 0) << srcs.dump();

  s.conn_state = dbg::ClientConnState::kAttached;
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"source","arguments":{"sourceReference":)" +
      std::to_string(found_ref) + R"(}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp = dbg::djson::parse(s.outq.back());
  EXPECT_TRUE(resp["success"].get<bool>()) << resp.dump();
  EXPECT_NE(resp["body"]["content"].get<std::string>().find("valid_debugger"), std::string::npos);

  s.local_root = "C:/mudlib";
  EXPECT_EQ(dbg::canonical_lpc_path("C:\\mudlib\\std\\room.c"), "std/room");
  s.local_root.clear();
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.outq.clear();
  dbg::update_flags();
}

TEST_F(DebuggerTest, InvalidatedEventTimingAndGating) {
  object_t* ob = LoadFixture("mixed x = 1;\nmixed *arr = ({ 10, 20 });\n", "dbgtest_inv_gate",
                             /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);

  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kStopped;
  s.client_supports_invalidated = true;

  s.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const obj_ref = dbg::kHandleBase;

  // Scalar setVariable: response only, no invalidated event, handles stay intact.
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"setVariable","arguments":{"variablesReference":)" +
      std::to_string(obj_ref) + R"(,"name":"x","value":"9"}})");
  ASSERT_EQ(s.outq.size(), 1u);
  EXPECT_FALSE(s.handles.empty());

  // Hover evaluate: response only, no invalidated event.
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":2,"command":"evaluate","arguments":{"expression":"x","frameId":0,"context":"hover"}})");
  ASSERT_EQ(s.outq.size(), 1u);

  // Overwriting a compound global: response FIRST, then `invalidated` event.
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":3,"command":"setVariable","arguments":{"variablesReference":)" +
      std::to_string(obj_ref) + R"(,"name":"arr","value":"5"}})");
  ASSERT_EQ(s.outq.size(), 2u);
  dbg::djson r3 = dbg::djson::parse(s.outq[0]);
  dbg::djson ev3 = dbg::djson::parse(s.outq[1]);
  EXPECT_EQ(r3["type"], "response");
  EXPECT_EQ(ev3["type"], "event");
  EXPECT_EQ(ev3["event"], "invalidated");

  s.outq.clear();
  s.run_state = dbg::RunState::kRunning;
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.client_supports_invalidated = false;
  dbg::update_flags();
}

TEST_F(DebuggerTest, ProgramFreedEmitsUnverifiedBreakpointChangedEvent) {
  program_t* prog = compile_file("int bump() {\n  return 1 + 1;\n}\n", "dbgtest_unverify_on_free");
  ASSERT_NE(prog, nullptr);

  auto& s = dbg::g_session;
  DEFER {
    if (prog) {
      deallocate_program(prog);
    }
    s.outq.clear();
    s.conn_state = dbg::ClientConnState::kDisconnected;
    dbg::update_flags();
  };
  s.conn_state = dbg::ClientConnState::kAttached;
  dbg::djson resp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_unverify_on_free"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_EQ(resp["breakpoints"].size(), 1u);
  EXPECT_FALSE(resp["breakpoints"][0]["verified"].get<bool>());
  int const bp_id = resp["breakpoints"][0]["id"].get<int>();

  s.outq.clear();
  lpc_debugger_on_program_loaded(prog);
  ASSERT_FALSE(s.bp_addrs.empty());

  s.outq.clear();
  deallocate_program(prog);
  prog = nullptr;

  bool saw_unverified = false;
  for (const auto& txt : s.outq) {
    dbg::djson m = dbg::djson::parse(txt, nullptr, false);
    if (m.is_object() && m.value("event", "") == "breakpoint" &&
        m["body"]["breakpoint"]["id"] == bp_id &&
        m["body"]["breakpoint"]["verified"] == false) {
      saw_unverified = true;
    }
  }
  EXPECT_TRUE(saw_unverified);

  s.outq.clear();
  s.conn_state = dbg::ClientConnState::kDisconnected;
  dbg::update_flags();
}

TEST_F(DebuggerTest, BuildObjectInfoClonesExcludesBlueprint) {
  object_t* bp = LoadFixture("void create() {}\n", "dbgtest_clone_bp", /*callcreate=*/true);
  ASSERT_NE(bp, nullptr);

  dbg::djson before = dbg::build_object_info("/dbgtest_clone_bp");
  ASSERT_TRUE(before["found"].get<bool>());
  EXPECT_EQ(before["clones"].get<int>(), 0);

  object_t* saved_ob = current_object;
  if (!current_object) {
    current_object = master_ob;
  }
  error_context_t econ{};
  save_context(&econ);
  object_t* c1 = nullptr;
  object_t* c2 = nullptr;
  try {
    c1 = clone_object("/dbgtest_clone_bp", 0);
    c2 = clone_object("/dbgtest_clone_bp", 0);
  } catch (...) {
    restore_context(&econ);
    ADD_FAILURE() << "clone_object threw";
  }
  pop_context(&econ);
  current_object = saved_ob;
  ASSERT_NE(c1, nullptr);
  ASSERT_NE(c2, nullptr);

  dbg::djson after = dbg::build_object_info("/dbgtest_clone_bp");
  ASSERT_TRUE(after["found"].get<bool>());
  EXPECT_EQ(after["clones"].get<int>(), 2);
}

TEST_F(DebuggerTest, SetBreakpointsSourceReferenceEmptySourceAndCaps) {
  object_t* ob = LoadFixture("int bump() {\n  return 1;\n}\n", "dbgtest_src_ref_bp");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.ref_sources[42] = "/dbgtest_src_ref_bp.lpc";
  dbg::djson by_ref = dbg::set_breakpoints_request(
      {{"source", {{"sourceReference", 42}}}, {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_EQ(by_ref["breakpoints"].size(), 1u);
  EXPECT_TRUE(by_ref["breakpoints"][0]["verified"].get<bool>()) << by_ref.dump();
  EXPECT_EQ(by_ref["breakpoints"][0]["line"].get<int>(), 2);

  // Unknown/empty source must still return 1:1 unverified entries per DAP spec.
  dbg::djson empty_src = dbg::set_breakpoints_request(
      {{"source", {{"path", ""}}}, {"breakpoints", dbg::djson::array({{{"line", 3}}, {{"line", 4}}})}});
  ASSERT_EQ(empty_src["breakpoints"].size(), 2u);
  EXPECT_FALSE(empty_src["breakpoints"][0]["verified"].get<bool>());
  EXPECT_FALSE(empty_src["breakpoints"][1]["verified"].get<bool>());

  // Exceeding kMaxBreakpointsPerFile stores only kMaxBreakpointsPerFile and rejects the excess.
  dbg::djson many = dbg::djson::array();
  for (size_t i = 0; i < dbg::kMaxBreakpointsPerFile + 5; i++) {
    many.push_back({{"line", 2}});
  }
  dbg::djson capped = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_src_ref_bp"}}}, {"breakpoints", std::move(many)}});
  ASSERT_EQ(capped["breakpoints"].size(), dbg::kMaxBreakpointsPerFile + 5);
  EXPECT_EQ(s.bps["dbgtest_src_ref_bp"].size(), dbg::kMaxBreakpointsPerFile);
  EXPECT_FALSE(capped["breakpoints"][dbg::kMaxBreakpointsPerFile]["verified"].get<bool>());
  EXPECT_NE(
      capped["breakpoints"][dbg::kMaxBreakpointsPerFile]["message"].get<std::string>().find("limit"),
      std::string::npos);
}

TEST_F(DebuggerTest, DebuggerTickPreservesPendingCloseWithinTimeoutAndCapsIt) {
  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
  DEFER {
    if (s.client) {
      bufferevent_free(static_cast<struct bufferevent*>(s.client));
      s.client = nullptr;
    }
    for (evutil_socket_t fd : pair) {
      if (fd != -1) {
        evutil_closesocket(fd);
      }
    }
    event_base_free(tmp_base);
  };
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[0]), 0);
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[1]), 0);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);
  pair[0] = -1;

  s.client = bev;
  s.connect_time_ms = dbg::monotonic_ms() - (dbg::kAuthTimeoutSecs + 5) * 1000LL;
  s.conn_state = dbg::ClientConnState::kDrainingClose;
  s.pending_close_since_ms = dbg::monotonic_ms();
  s.client_addr = "127.0.0.1";

  dbg::debugger_tick();
  EXPECT_EQ(s.client, bev) << "draining close must not be aborted before drain deadline";
  EXPECT_TRUE(s.is_closing());

  s.pending_close_since_ms = dbg::monotonic_ms() - dbg::kPendingCloseTimeoutMs - 50;
  dbg::debugger_tick();
  EXPECT_EQ(s.client, nullptr) << "unresponsive draining close must be reaped after deadline";
  EXPECT_FALSE(s.is_closing());
}

TEST_F(DebuggerTest, ShadowedGlobalsResolveToDerivedInHoverAndSetVariable) {
  const char* pfile = "data/dbgtest_shadow_parent.lpc";
  DEFER { remove_temp_file(pfile); };
  {
    std::ofstream out(pfile);
    ASSERT_TRUE(out.good());
    out << "private int secret = 10;\nint pub_x = 1;\n";
  }
  object_t* cob = LoadFixture(
      "inherit \"/data/dbgtest_shadow_parent\";\n"
      "private int secret = 99;\n"
      "int pub_x = 2;\n"
      "int get_secret() { return secret; }\n"
      "int get_pub_x() { return pub_x; }\n",
      "dbgtest_shadow_child", /*callcreate=*/true);
  ASSERT_NE(cob, nullptr);

  // setVariable modifies child's private secret (99 -> 555) and pub_x (2 -> 222).
  std::string err;
  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, cob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  dbg::djson sv1 = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "secret"}, {"value", "555"}}, err);
  ASSERT_FALSE(sv1.is_null()) << err;
  dbg::djson sv2 = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "pub_x"}, {"value", "222"}}, err);
  ASSERT_FALSE(sv2.is_null()) << err;

  auto call_int = [&](const char* fn) -> LPC_INT {
    error_context_t econ{};
    save_context(&econ);
    LPC_INT v = -1;
    try {
      vm::CallResult r = vm::Call().apply(fn, cob, ORIGIN_DRIVER);
      if (r.is(T_NUMBER)) {
        v = r->u.number;
      }
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    return v;
  };
  EXPECT_EQ(call_int("get_secret"), 555);
  EXPECT_EQ(call_int("get_pub_x"), 222);

  // Hover in a stopped child frame resolves child's shadowed globals too.
  function_t* gfn = find_function(cob->prog, "get_secret");
  ASSERT_NE(gfn, nullptr);
  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;
  sp = start_of_stack;
  fp = sp + 1;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(gfn - cob->prog->function_table);
  csp->ob = cob;
  csp->prog = cob->prog;
  csp->num_local_variables = 0;
  current_prog = cob->prog;
  current_object = cob;
  pc = cob->prog->program + gfn->address;

  dbg::djson h = dbg::evaluate_request(
      {{"frameId", 0}, {"context", "hover"}, {"expression", "secret"}}, err);
  EXPECT_FALSE(h.is_null()) << err;
  EXPECT_EQ(h["result"].get<std::string>(), "555");

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;

  remove_temp_file(pfile);
}

TEST_F(DebuggerTest, NullFrameIdTreatedAsOmittedAndCoroutineStackPaginates) {
  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  bool const was_authed = s.was_authed_session;
  dbg::RunState const was_run = s.run_state;
  bool const was_in_hook = s.in_hook;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kRunning;
  s.in_hook = false;

  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"evaluate","arguments":{"expression":"6 + 7","frameId":null,"context":"repl"}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson r1 = dbg::djson::parse(s.outq.back());
  EXPECT_TRUE(r1["success"].get<bool>()) << r1.dump();
  EXPECT_EQ(r1["body"]["result"].get<std::string>(), "13");

  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":10,"command":"evaluate","arguments":{"expression":"x","frameId":null,"context":"hover"}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson r1b = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(r1b["success"].get<bool>()) << r1b.dump();
  EXPECT_NE(r1b["message"].get<std::string>().find("stopped"), std::string::npos);

  s.run_state = dbg::RunState::kStopped;
  s.outq.clear();
  dbg::dispatch_message(R"({"type":"request","seq":2,"command":"scopes","arguments":{"frameId":null}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson r2 = dbg::djson::parse(s.outq.back());
  EXPECT_TRUE(r2["success"].get<bool>()) << r2.dump();
  s.run_state = dbg::RunState::kRunning;

  // Also test coroutine stackTrace pagination (startFrame=1 must return empty stackFrames).
  object_t* ob = LoadFixture(
      "promise p;\n"
      "void create() { p = promise_create(); }\n"
      "async void park_page() { await p; }\n",
      "dbgtest_coro_page", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Call().apply("park_page", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    FAIL() << "park_page threw";
  }
  pop_context(&econ);
  dbg::djson threads = dbg::build_threads();
  int tid = -1;
  for (const auto& t : threads["threads"]) {
    if (t["name"].get<std::string>().find("park_page") != std::string::npos) {
      tid = t["id"].get<int>();
      break;
    }
  }
  ASSERT_GT(tid, 1);
  dbg::djson p0 = dbg::build_coroutine_stack(tid, 0, 1);
  EXPECT_EQ(p0["stackFrames"].size(), 1u);
  EXPECT_EQ(p0["totalFrames"].get<int>(), 1);
  dbg::djson p1 = dbg::build_coroutine_stack(tid, 1, 10);
  EXPECT_EQ(p1["stackFrames"].size(), 0u);
  EXPECT_EQ(p1["totalFrames"].get<int>(), 1);

  s.outq.clear();
  s.conn_state = was_conn;
  s.was_authed_session = was_authed;
  s.run_state = was_run;
  s.in_hook = was_in_hook;
  dbg::update_flags();
}

TEST_F(DebuggerTest, RawFramingUpdatesLimitMidChunkAfterAttach) {
  std::string buf;
  size_t cur_limit = 64;
  std::vector<std::string> delivered;
  std::string const f1 = "Content-Length: 10\r\n\r\n0123456789";
  std::string const big_body(256, 'A');
  std::string const f2 = "Content-Length: 256\r\n\r\n" + big_body;
  std::string const chunk = f1 + f2;

  bool const ok = dbg::raw_frame_feed(
      buf, chunk.data(), chunk.size(),
      [&](std::string&& msg) {
        delivered.push_back(std::move(msg));
        cur_limit = 4096;  // simulates attach flipping authed -> kMaxInboundMsg
        return true;
      },
      [&]() { return cur_limit; });
  EXPECT_TRUE(ok);
  ASSERT_EQ(delivered.size(), 2u);
  EXPECT_EQ(delivered[0], "0123456789");
  EXPECT_EQ(delivered[1], big_body);
}

TEST_F(DebuggerTest, CatchFrameExposesEnclosingLocalsAndErrorStopReportsExactLine) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  object_t* ob = LoadFixture(
      "int f(int x) {\n"
      "  int y = x + 5;\n"
      "  return y;\n"
      "}\n",
      "dbgtest_catch_frame");
  object_t* eob = LoadFixture(
      "int bad() {\n"
      "  error(\"boom\");\n"
      "  return 1;\n"
      "}\n",
      "dbgtest_err_line");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(eob, nullptr);

  function_t* fn = find_function(ob->prog, "f");
  ASSERT_NE(fn, nullptr);
  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 10;
  STACK_INC;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 15;
  fp = start_of_stack;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(fn - ob->prog->function_table);
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->num_local_variables = 2;

  // Nested FRAME_CATCH on top of f(), as inside catch { ... }.
  csp++;
  csp->framekind = FRAME_CATCH;
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->fp = fp;
  csp->num_local_variables = 2;
  current_prog = ob->prog;
  current_object = ob;
  pc = ob->prog->program + fn->address;

  dbg::djson scopes = dbg::build_scopes(0);
  int locals_ref = 0;
  for (const auto& sc : scopes["scopes"]) {
    if (sc["name"].get<std::string>() == "Locals") {
      locals_ref = sc["variablesReference"].get<int>();
    }
  }
  ASSERT_GT(locals_ref, 0) << scopes.dump();
  dbg::djson vars = dbg::build_variables(locals_ref, 0, 10);
  ASSERT_EQ(vars["variables"].size(), 1u);
  EXPECT_EQ(vars["variables"][0]["name"].get<std::string>(), "y");
  EXPECT_EQ(vars["variables"][0]["value"].get<std::string>(), "15");

  std::string err;
  dbg::djson hx =
      dbg::evaluate_request({{"frameId", 0}, {"context", "hover"}, {"expression", "x"}}, err);
  ASSERT_FALSE(hx.is_null()) << err;
  EXPECT_EQ(hx["result"].get<std::string>(), "10");
  dbg::djson hy =
      dbg::evaluate_request({{"frameId", 0}, {"context", "hover"}, {"expression", "y"}}, err);
  ASSERT_FALSE(hy.is_null()) << err;
  EXPECT_EQ(hy["result"].get<std::string>(), "15");

  // Verify post-fetch error stop reports line 2 (the faulting error() call) rather than line 3.
  std::vector<DisasmRow> rows = disassemble_program_rows_vec(eob->prog);
  size_t line3_addr = 0;
  for (const auto& r : rows) {
    if (r.line == 3) {
      line3_addr = r.addr;
      break;
    }
  }
  ASSERT_GT(line3_addr, 0u);
  function_t* efn = find_function(eob->prog, "bad");
  ASSERT_NE(efn, nullptr);
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(efn - eob->prog->function_table);
  csp->ob = eob;
  csp->prog = eob->prog;
  csp->fp = fp;
  csp->num_local_variables = 0;
  current_prog = eob->prog;
  current_object = eob;
  pc = eob->prog->program + line3_addr;

  bool const prev_post_fetch = dbg::g_session.stopped_post_fetch;
  dbg::g_session.stopped_post_fetch = true;
  dbg::djson st = dbg::build_stack_trace(0, 1);
  dbg::g_session.stopped_post_fetch = prev_post_fetch;
  ASSERT_EQ(st["stackFrames"].size(), 1u);
  EXPECT_EQ(st["stackFrames"][0]["line"].get<int>(), 2);

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;
}

TEST_F(DebuggerTest, LpcShutdownReleasesDisplacedValues) {
  auto& s = dbg::g_session;
  svalue_t v{};
  v.type = T_STRING;
  v.subtype = STRING_MALLOC;
  v.u.string = string_copy("shutdown-displaced", "DebuggerTest");
  s.displaced.push_back(v);

  control_stack_t* saved_csp = csp;
  csp = control_stack;  // simulates shutdown() efun called from active LPC
  dbg::release_displaced(false);
  EXPECT_EQ(s.displaced.size(), 1u);
  dbg::release_displaced(true);
  EXPECT_TRUE(s.displaced.empty());
  csp = saved_csp;
}

TEST_F(DebuggerTest, FrameBelowCatchRetainsArgsAndLocals) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  object_t* fob = LoadFixture(
      "int outer_fn(int x) {\n"
      "  int y = x + 5;\n"
      "  return y;\n"
      "}\n",
      "dbgtest_below_catch_outer");
  object_t* bob = LoadFixture("int inner_fn() {\n  return 1;\n}\n", "dbgtest_below_catch_inner");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(fob, nullptr);
  ASSERT_NE(bob, nullptr);
  function_t* ofn = find_function(fob->prog, "outer_fn");
  function_t* bfn = find_function(bob->prog, "inner_fn");
  ASSERT_NE(ofn, nullptr);
  ASSERT_NE(bfn, nullptr);

  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  // Frame 2: outer_fn(x=10) with local y=15.
  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 10;
  STACK_INC;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 15;
  svalue_t* outer_fp = start_of_stack;

  // Frame 1: FRAME_CATCH inside outer_fn (shares outer_fp!).
  // Frame 0: inner_fn() called from inside catch{}, fp past outer_fn's slots.
  svalue_t* inner_fp = sp + 1;
  fp = inner_fp;

  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(ofn - fob->prog->function_table);
  csp->ob = fob;
  csp->prog = fob->prog;
  csp->fp = outer_fp;
  csp->num_local_variables = 2;

  csp++;
  csp->framekind = FRAME_CATCH;
  csp->ob = fob;
  csp->prog = fob->prog;
  csp->fp = outer_fp;  // FRAME_CATCH shares enclosing fp; p[1].fp in Frame 2 == outer_fp
  csp->num_local_variables = 2;

  csp++;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(bfn - bob->prog->function_table);
  // push_control_stack() saves the CALLER's ob/prog/fp (outer_fn inside catch{}),
  // while current_object/current_prog/fp below switch to inner_fn.
  csp->ob = fob;
  csp->prog = fob->prog;
  csp->fp = outer_fp;
  csp->num_local_variables = 0;

  current_prog = bob->prog;
  current_object = bob;
  pc = bob->prog->program + bfn->address;

  // Both Frame 2 (outer_fn directly below FRAME_CATCH) and Frame 1 (FRAME_CATCH directly
  // below inner_fn) share outer_fp and must still see x=10 and y=15 rather than 0 slots.
  for (int fid : {2, 1}) {
    dbg::djson scopes = dbg::build_scopes(fid);
    int args_ref = 0;
    int locals_ref = 0;
    for (const auto& sc : scopes["scopes"]) {
      if (sc["name"].get<std::string>() == "Arguments") {
        args_ref = sc["variablesReference"].get<int>();
      } else if (sc["name"].get<std::string>() == "Locals") {
        locals_ref = sc["variablesReference"].get<int>();
      }
    }
    ASSERT_GT(args_ref, 0) << scopes.dump();
    ASSERT_GT(locals_ref, 0) << scopes.dump();
    dbg::djson avars = dbg::build_variables(args_ref, 0, 10);
    dbg::djson lvars = dbg::build_variables(locals_ref, 0, 10);
    ASSERT_EQ(avars["variables"].size(), 1u) << "frame " << fid;
    ASSERT_EQ(lvars["variables"].size(), 1u) << "frame " << fid;
    EXPECT_EQ(avars["variables"][0]["value"].get<std::string>(), "10");
    EXPECT_EQ(lvars["variables"][0]["value"].get<std::string>(), "15");

    std::string err;
    dbg::djson hx =
        dbg::evaluate_request({{"frameId", fid}, {"context", "hover"}, {"expression", "x"}}, err);
    ASSERT_FALSE(hx.is_null()) << err;
    EXPECT_EQ(hx["result"].get<std::string>(), "10");
    dbg::djson hy =
        dbg::evaluate_request({{"frameId", fid}, {"context", "hover"}, {"expression", "y"}}, err);
    ASSERT_FALSE(hy.is_null()) << err;
    EXPECT_EQ(hy["result"].get<std::string>(), "15");
  }

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;
}

TEST_F(DebuggerTest, StepClearsOnUncaughtErrorAndTopLevelFunptr) {
  auto& s = dbg::g_session;
  object_t* ob = LoadFixture(
      "void fail_now() { error(\"boom\"); }\n"
      "function make_cb() { return function() { return 7; }; }\n"
      "int caught_eval() { catch { error(\"inner\"); }; return 1; }\n",
      "dbgtest_step_leak");
  ASSERT_NE(ob, nullptr);

  dbg::ClientConnState const was_conn = s.conn_state;
  bool const was_authed = s.was_authed_session;
  s.conn_state = dbg::ClientConnState::kAttached;

  // Part A: uncaught error unwind (restore_context) clears stepping.
  s.step_mode = dbg::StepMode::kOut;
  s.step_depth = -100;
  dbg::update_flags();
  ASSERT_TRUE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);
  vm::CallResult r_err = vm::Call().safe_apply("fail_now", ob, ORIGIN_DRIVER);
  EXPECT_FALSE(r_err.ok());
  EXPECT_EQ(s.step_mode, dbg::StepMode::kNone);
  EXPECT_FALSE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);

  // Part B: normal return from top-level function pointer (FRAME_FAKE remains on exit) clears step.
  vm::CallResult cb = vm::Call().safe_apply("make_cb", ob, ORIGIN_DRIVER);
  ASSERT_TRUE(cb.is(T_FUNCTION));
  s.step_mode = dbg::StepMode::kOver;
  s.step_depth = 10;
  dbg::update_flags();
  ASSERT_TRUE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);
  vm::CallResult r_fp = vm::Call().safe_call(cb->u.fp);
  EXPECT_TRUE(r_fp.ok());
  EXPECT_EQ(s.step_mode, dbg::StepMode::kNone);
  EXPECT_FALSE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);

  // Part C: clearing stepping cleans state cleanly.
  s.step_mode = dbg::StepMode::kNone;
  s.conn_state = was_conn;
  s.was_authed_session = was_authed;
  dbg::update_flags();
}

TEST_F(DebuggerTest, RecompileObjectBindsNewGenerationWhenLinesMoveDownWithSurvivingOldProg) {
  const char* bfile = "data/dbgtest_gen_base.lpc";
  const char* cfile = "data/dbgtest_gen_child.lpc";
  DEFER {
    remove_temp_file(bfile);
    remove_temp_file(cfile);
  };
  {
    std::ofstream out(bfile);
    ASSERT_TRUE(out.good());
    out << "int fn() {\n  return 10;\n}\n";
  }
  {
    std::ofstream out(cfile);
    ASSERT_TRUE(out.good());
    out << "inherit \"/data/dbgtest_gen_base\";\nint via_child() { return fn(); }\n";
  }

  object_t* bob = nullptr;
  object_t* cob = nullptr;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      bob = load_object("/data/dbgtest_gen_base", 1);
      cob = load_object("/data/dbgtest_gen_child", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(bob, nullptr);
  ASSERT_NE(cob, nullptr);
  program_t* old_prog = bob->prog;

  dbg::djson set_res = dbg::set_breakpoints_request(
      {{"source", {{"path", "/data/dbgtest_gen_base"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_EQ(set_res["breakpoints"].size(), 1u);
  EXPECT_TRUE(set_res["breakpoints"][0]["verified"].get<bool>());
  EXPECT_EQ(set_res["breakpoints"][0]["line"].get<int>(), 2);

  // Move fn()'s return down from line 2 to line 4 and recompile while child pins old_prog.
  {
    std::ofstream out(bfile);
    ASSERT_TRUE(out.good());
    out << "\n\nint fn() {\n  return 20;\n}\n";
  }
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      recompile_object(bob);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "recompile_object failed";
    }
    pop_context(&econ);
  }

  program_t* new_prog = bob->prog;
  ASSERT_NE(new_prog, old_prog);
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(new_prog), 1u)
      << "new_prog must be bound even when lines moved down and old_prog survives";
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(old_prog), 1u);
  auto& bps = dbg::g_session.bps["data/dbgtest_gen_base"];
  ASSERT_EQ(bps.size(), 1u);
  EXPECT_EQ(bps[0].actual_line, 4);

  // Destructing base frees new_prog while child keeps old_prog: BP must fall back cleanly to line 2.
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(bob);
      remove_destructed_objects();
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(new_prog), 0u);
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(old_prog), 1u);
  ASSERT_EQ(bps.size(), 1u);
  EXPECT_TRUE(bps[0].verified);
  EXPECT_EQ(bps[0].actual_line, 2);

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(cob);
      remove_destructed_objects();
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  EXPECT_FALSE(bps[0].verified);
  remove_temp_file(bfile);
  remove_temp_file(cfile);
}

TEST_F(DebuggerTest, InheritedPrivateVariableDoesNotShadowInheritedPublic) {
  const char* pfile = "data/dbgtest_pub_base.lpc";
  const char* mfile = "data/dbgtest_priv_mix.lpc";
  DEFER {
    remove_temp_file(pfile);
    remove_temp_file(mfile);
  };
  {
    std::ofstream out(pfile);
    ASSERT_TRUE(out.good());
    out << "int x = 10;\n";
  }
  {
    std::ofstream out(mfile);
    ASSERT_TRUE(out.good());
    out << "private int x = 99;\nprivate int only_priv = 77;\n";
  }
  object_t* cob = LoadFixture(
      "inherit \"/data/dbgtest_pub_base\";\n"
      "inherit \"/data/dbgtest_priv_mix\";\n"
      "int read_x() { return x; }\n",
      "dbgtest_priv_shadow_fix", /*callcreate=*/true);
  ASSERT_NE(cob, nullptr);

  // build_variables renders both slots, while hover/setVariable target public x (10), not mixin's private x (99).
  std::string err;
  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, cob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  dbg::djson vars = dbg::build_variables(href, 0, 100);
  bool found_only_priv = false;
  bool found_public_x = false;
  for (const auto& v : vars["variables"]) {
    if (v["name"] == "only_priv") {
      found_only_priv = true;
      EXPECT_EQ(v["value"].get<std::string>(), "77");
    } else if (v["name"] == "x" && v["value"].get<std::string>() == "10") {
      found_public_x = true;
    }
  }
  EXPECT_TRUE(found_only_priv);
  EXPECT_TRUE(found_public_x);

  // Hover in frame resolves x -> 10 (visible inherited public) and only_priv -> 77 (indirect private).
  function_t* rfn = find_function(cob->prog, "read_x");
  ASSERT_NE(rfn, nullptr);
  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;
  sp = start_of_stack;
  fp = sp + 1;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(rfn - cob->prog->function_table);
  csp->ob = cob;
  csp->prog = cob->prog;
  csp->num_local_variables = 0;
  current_prog = cob->prog;
  current_object = cob;
  pc = cob->prog->program + rfn->address;

  dbg::djson hv0 = dbg::evaluate_request(
      {{"frameId", 0}, {"context", "hover"}, {"expression", "x"}}, err);
  ASSERT_FALSE(hv0.is_null()) << err;
  EXPECT_EQ(hv0["result"].get<std::string>(), "10")
      << "indirect private x in mixin must not shadow visible inherited public x";

  dbg::djson hv_priv = dbg::evaluate_request(
      {{"frameId", 0}, {"context", "hover"}, {"expression", "only_priv"}}, err);
  ASSERT_FALSE(hv_priv.is_null()) << err;
  EXPECT_EQ(hv_priv["result"].get<std::string>(), "77");

  dbg::djson sv =
      dbg::set_variable_request({{"variablesReference", href}, {"name", "x"}, {"value", "123"}}, err);
  ASSERT_FALSE(sv.is_null()) << err;
  LPC_INT read_val = -1;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::CallResult r = vm::Call().apply("read_x", cob, ORIGIN_DRIVER);
      if (r.is(T_NUMBER)) {
        read_val = r->u.number;
      }
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "read_x threw";
    }
    pop_context(&econ);
  }
  EXPECT_EQ(read_val, 123);

  dbg::djson hv = dbg::evaluate_request(
      {{"frameId", 0}, {"context", "hover"}, {"expression", "x"}}, err);
  ASSERT_FALSE(hv.is_null()) << err;
  EXPECT_EQ(hv["result"].get<std::string>(), "123");

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;

  remove_temp_file(pfile);
  remove_temp_file(mfile);
}

TEST_F(DebuggerTest, TransportOverflowDrainAndPendingCloseGuard) {
  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
  DEFER {
    s.in_transport_callback = false;
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    if (s.client) {
      bufferevent_free(static_cast<struct bufferevent*>(s.client));
      s.client = nullptr;
    }
    for (evutil_socket_t fd : pair) {
      if (fd != -1) {
        evutil_closesocket(fd);
      }
    }
    event_base_free(tmp_base);
  };
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[0]), 0);
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[1]), 0);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);
  pair[0] = -1;

  s.client = bev;
  s.conn_state = dbg::ClientConnState::kAttached;

  ASSERT_EQ(bufferevent_write(bev, "stale-payload", 13), 0);
  ASSERT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 13u);

  s.in_transport_callback = true;
  dbg::transport_kill_client(false);
  s.in_transport_callback = false;

  EXPECT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 0u)
      << "frozen bufev->output must still drain via evbuffer_unfreeze()";
  EXPECT_TRUE(s.is_closing());
  EXPECT_TRUE(s.is_force_closing());

  // transport_send() must drop subsequent messages while closing.
  dbg::send_event("invalidated", dbg::djson::object());
  EXPECT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 0u);

  // enter_stopped() must refuse to spin when closing is already armed.
  dbg::enter_stopped("pause", nullptr, nullptr, nullptr);
  EXPECT_FALSE(s.is_stopped());

  // Re-buffer bytes and verify transport_shutdown() flushes across the socket via unfreeze.
  s.conn_state = dbg::ClientConnState::kAttached;
  ASSERT_EQ(bufferevent_write(bev, "bye", 3), 0);
  dbg::transport_shutdown();
  EXPECT_EQ(s.client, nullptr);

  fd_set rfds;
  int sel = 0;
  do {
    FD_ZERO(&rfds);
    FD_SET(pair[1], &rfds);
    struct timeval tv{1, 0};
#ifdef _WIN32
    sel = select(0, &rfds, nullptr, nullptr, &tv);
#else
    sel = select(static_cast<int>(pair[1]) + 1, &rfds, nullptr, nullptr, &tv);
#endif
  } while (sel < 0 && errno == EINTR);
  EXPECT_GT(sel, 0);

  char rbuf[16]{};
  int const got = recv(pair[1], rbuf, sizeof(rbuf), 0);
  EXPECT_EQ(got, 3);
  EXPECT_EQ(std::string(rbuf, got > 0 ? static_cast<size_t>(got) : 0), "bye");
}

namespace {
int g_test_err_handler_runs = 0;
void test_count_err_handler() { g_test_err_handler_runs++; }
}  // namespace

TEST_F(DebuggerTest, NonPlainStackSlotsRejectedInSetVariable) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  object_t* cob = LoadFixture("int caller() { return 1; }\n", "dbgtest_nonplain_caller");
  object_t* ob =
      LoadFixture("int f(int a, int b) { int c = 1; return a + b + c; }\n", "dbgtest_nonplain_fn");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(cob, nullptr);
  ASSERT_NE(ob, nullptr);
  function_t* cfn = find_function(cob->prog, "caller");
  function_t* ffn = find_function(ob->prog, "f");
  ASSERT_NE(cfn, nullptr);
  ASSERT_NE(ffn, nullptr);

  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  g_test_err_handler_runs = 0;

  // Put a plain number at slot 0 and a T_ERROR_HANDLER at slot 1 of caller's frame.
  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 42;
  STACK_INC;
  sp->type = T_ERROR_HANDLER;
  sp->subtype = 0;
  sp->u.error_handler = test_count_err_handler;

  svalue_t* caller_fp = start_of_stack;
  fp = caller_fp;  // Simulate setup_variables() failure in frame 0 before fp advances.

  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(cfn - cob->prog->function_table);
  csp->ob = cob;
  csp->prog = cob->prog;
  csp->fp = caller_fp;
  csp->num_local_variables = 0;

  csp++;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(ffn - ob->prog->function_table);
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->fp = caller_fp;
  csp->num_local_variables = 1;  // pushed_args (1) != ffn.num_arg + ffn.num_local (3)

  current_prog = ob->prog;
  current_object = ob;
  pc = cob->prog->program + cfn->address;

  // Uninitialized top frame exposes 0 arg/local slots rather than aliasing caller's stack.
  dbg::djson top_scopes = dbg::build_scopes(0);
  int top_args = 0;
  for (const auto& sc : top_scopes["scopes"]) {
    if (sc["name"].get<std::string>() == "Arguments") {
      top_args = sc["namedVariables"].get<int>();
    }
  }
  EXPECT_EQ(top_args, 0);

  // Even when a top-level frame itself contains a T_ERROR_HANDLER slot, setVariable
  // refuses to copy/overwrite it.
  STACK_INC;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 1;  // c = 1 (so sp - fp + 1 == 3 == ffn->num_arg + ffn->num_local)
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(ffn - ob->prog->function_table);
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->fp = caller_fp;
  csp->num_local_variables = 3;
  current_prog = ob->prog;
  current_object = ob;
  pc = ob->prog->program + ffn->address;

  dbg::djson sc2 = dbg::build_scopes(0);
  int args_ref = 0;
  for (const auto& sc : sc2["scopes"]) {
    if (sc["name"].get<std::string>() == "Arguments") {
      args_ref = sc["variablesReference"].get<int>();
    }
  }
  ASSERT_GT(args_ref, 0);
  std::string err;
  dbg::djson sv = dbg::set_variable_request(
      {{"variablesReference", args_ref}, {"name", "b"}, {"value", "9"}}, err);
  EXPECT_TRUE(sv.is_null());
  EXPECT_EQ(g_test_err_handler_runs, 0)
      << "setVariable must refuse T_ERROR_HANDLER instead of invoking it";

  start_of_stack[1] = const0;
  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;
}

TEST_F(DebuggerTest, BreakpointCapsAndCompilerHardening) {
  object_t* ob = LoadFixture("int bump() {\n  return 1;\n}\n", "dbgtest_bp_expr_caps");
  ASSERT_NE(ob, nullptr);

  std::string too_long_hit(dbg::kMaxHitConditionBytes + 1, '9');
  std::string too_long_cond(dbg::kMaxConditionBytes + 1, '1');
  std::string too_long_log(dbg::kMaxLogMessageBytes + 1, 'a');
  std::string too_long_fn(dbg::kMaxFuncBpNameBytes + 1, 'a');

  dbg::djson sb = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_bp_expr_caps"}}},
       {"breakpoints", dbg::djson::array({
                           {{"line", 2}, {"hitCondition", std::move(too_long_hit)}},
                           {{"line", 2}, {"condition", too_long_cond}},
                           {{"line", 2}, {"logMessage", std::move(too_long_log)}},
                           {{"line", 2}, {"condition", "1 = 2"}},
                           {{"line", 2}, {"logMessage", "{1"}},
                       })}});
  ASSERT_EQ(sb["breakpoints"].size(), 5u);
  for (size_t i = 0; i < 5; i++) {
    EXPECT_FALSE(sb["breakpoints"][i]["verified"].get<bool>());
    EXPECT_TRUE(sb["breakpoints"][i].contains("message"));
  }
  EXPECT_NE(sb["breakpoints"][1]["message"].get<std::string>().find("maximum"), std::string::npos);
  EXPECT_NE(sb["breakpoints"][2]["message"].get<std::string>().find("maximum"), std::string::npos);
  const auto& stored = dbg::g_session.bps["dbgtest_bp_expr_caps"];
  ASSERT_EQ(stored.size(), 5u);
  EXPECT_TRUE(stored[0].hit_condition.empty());
  EXPECT_TRUE(dbg::g_session.bp_addrs.empty());

  dbg::djson sfb = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", std::move(too_long_fn)}},
                                          {{"name", "bump"}, {"condition", std::move(too_long_cond)}},
                                          {{"name", "::bump"}},
                                          {{"name", "/::bump"}}})}});
  ASSERT_EQ(sfb["breakpoints"].size(), 4u);
  EXPECT_FALSE(sfb["breakpoints"][0]["verified"].get<bool>());
  EXPECT_FALSE(sfb["breakpoints"][1]["verified"].get<bool>());
  EXPECT_NE(sfb["breakpoints"][1]["message"].get<std::string>().find("maximum"), std::string::npos);
  EXPECT_FALSE(sfb["breakpoints"][2]["verified"].get<bool>());
  EXPECT_NE(sfb["breakpoints"][2]["message"].get<std::string>().find("path::function"),
            std::string::npos);
  EXPECT_FALSE(sfb["breakpoints"][3]["verified"].get<bool>());
  EXPECT_NE(sfb["breakpoints"][3]["message"].get<std::string>().find("path::function"),
            std::string::npos);
  ASSERT_EQ(dbg::g_session.fbps.size(), 4u);
  EXPECT_TRUE(dbg::g_session.fbps[0].fn.empty());
  EXPECT_TRUE(dbg::g_session.fbps_by_fn.empty());

  size_t const bps_before_path_caps = dbg::g_session.bps.size();
  std::string const too_long_canon_path = "/" + std::string(dbg::kMaxSourcePathBytes + 1, 'a');
  std::string const too_long_raw_path = "/" + std::string(dbg::kMaxSourcePathBytes * 2 + 1, 'a');
  for (const std::string& p : {too_long_canon_path, too_long_raw_path}) {
    std::string bp_err;
    dbg::djson bad_path_res = dbg::set_breakpoints_request(
        {{"source", {{"path", p}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}}})}},
        &bp_err);
    EXPECT_TRUE(bad_path_res.is_null());
    EXPECT_NE(bp_err.find("source path"), std::string::npos);
    EXPECT_EQ(dbg::g_session.bps.size(), bps_before_path_caps);
    EXPECT_EQ(dbg::g_session.bps.count(dbg::canonical_lpc_path(p.c_str())), 0u);
  }

  auto& s = dbg::g_session;
  dbg::ClientConnState const old_conn = s.conn_state;
  bool const old_was_authed = s.was_authed_session;
  std::string const old_root = s.local_root;
  int const old_pre_auth_msgs = s.pre_auth_msgs;
  DEFER {
    s.conn_state = old_conn;
    s.was_authed_session = old_was_authed;
    s.local_root = old_root;
    s.pre_auth_msgs = old_pre_auth_msgs;
    dbg::update_flags();
  };
  s.conn_state = dbg::ClientConnState::kAuthenticating;
  s.local_root = "/mudlib";
  std::string const too_long_root = "/" + std::string(dbg::kMaxSourcePathBytes + 1, 'r');
  for (const char* key : {"localRoot", "mudlibRoot"}) {
    dbg::djson attach_req = {{"seq", 99},
                             {"type", "request"},
                             {"command", "attach"},
                             {"arguments", dbg::djson{{key, too_long_root}}}};
    dbg::dispatch_message(attach_req.dump());
    EXPECT_EQ(s.local_root, "/mudlib") << key;
  }

  for (const std::string& bad_ctrl :
       {std::string("/mud\x01lib"), std::string("/mud\0lib", 8), std::string("/mud\x7flib")}) {
    dbg::djson attach_req = {{"seq", 100},
                             {"type", "request"},
                             {"command", "attach"},
                             {"arguments", dbg::djson{{"localRoot", bad_ctrl}}}};
    dbg::dispatch_message(attach_req.dump());
    EXPECT_EQ(s.local_root, "/mudlib");
  }

  {
    bool const saved_quiet = compiler_diags_quiet;
    DEFER {
      compiler_drop_arena_state();
      scratch_default_arena().reset();
      compiler_diags_quiet = saved_quiet;
    };
    compiler_diags_quiet = true;

    // Constant folding ("a" + ({ "b", "c" })[0]) leaves a nullptr hole in
    // A_STRINGS; both failed-compile clean_parser() and epilog()->free_prog()
    // must handle holes without dereferencing null in free_string().
    program_t* hole_fail = compile_file("string f() { return \"a\" + ({ \"b\", \"c\" })[0] ); }\n",
                                        "__dbgtest_string_hole_fail");
    EXPECT_EQ(hole_fail, nullptr);
    if (hole_fail) {
      free_prog(&hole_fail);
    }

    program_t* hole_prog = compile_file("string f() { return \"a\" + ({ \"b\", \"c\" })[0]; }\n",
                                        "__dbgtest_string_hole");
    ASSERT_NE(hole_prog, nullptr);
    for (unsigned short i = 0; i < hole_prog->num_strings; ++i) {
      EXPECT_NE(hole_prog->strings[i], nullptr) << "slot " << i;
    }
    int const oob_idx = hole_prog->last_inherited + hole_prog->num_functions_defined;
    EXPECT_EQ(get_function_at_index(hole_prog, oob_idx, nullptr, nullptr).first, nullptr);
    free_prog(&hole_prog);

    for (const char* bad_switch : {
             "void f() { switch(0) { case \"a\": case 999999999: ; } }\n",
             "void f() { switch(0) { case \"a\": case ..5: ; } }\n",
             "void f() { switch(0) { case \"a\": case ..0: ; } }\n",
             "void f() { switch(0) { case 0..: case \"a\": ; } }\n",
             "void f() { switch(0) { default: default: ; } }\n",
         }) {
      program_t* bad_sw = compile_file(bad_switch, "__dbgtest_bad_switch");
      EXPECT_EQ(bad_sw, nullptr) << bad_switch;
      if (bad_sw) {
        free_prog(&bad_sw);
      }
    }

    std::string heredoc_block;
    heredoc_block.reserve(11020);
    heredoc_block += "@@E\n";
    heredoc_block.append(11000, '\n');
    heredoc_block += "E\n";
    std::string const ref_wrap_src =
        "string f() { return 0 ? ({ \"x\", \"\", \"z\", " + heredoc_block + ", " +
        heredoc_block + ", " + heredoc_block + ", \"\" + (\"\" + \"x\") }) : \"ok\"; }\n";
    program_t* ref_wrap_prog = compile_file(ref_wrap_src, "__dbgtest_ref_wrap");
    ASSERT_NE(ref_wrap_prog, nullptr);
    free_prog(&ref_wrap_prog);
  }

  for (const std::string& bad_filter :
       {std::string(MAX_OBJECT_NAME_SIZE + 64, 'a'), std::string("\0master", 7)}) {
    dbg::djson obj_res = dbg::build_objects_list(bad_filter, 0, 10);
    EXPECT_EQ(obj_res["total"].get<int>(), 0);
    EXPECT_TRUE(obj_res["objects"].empty());
  }

  ASSERT_NE(LoadFixture("void dbg_ovl_f() {}\n", "dbgtest_ovl_b1"), nullptr);
  ASSERT_NE(LoadFixture("void dbg_ovl_f() {}\n", "dbgtest_ovl_b2"), nullptr);

  {
    auto saved_meh = CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__);
    bool const saved_quiet = compiler_diags_quiet;
    DEFER {
      compiler_drop_arena_state();
      scratch_default_arena().reset();
      compiler_diags_quiet = saved_quiet;
      CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = saved_meh;
    };
    CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 0;
    compiler_diags_quiet = true;
    bool threw = false;
    error_context_t econ{};
    save_context(&econ);
    try {
      std::string const ovl_unwind_src =
          "#pragma warnings\n"
          "inherit \"/dbgtest_ovl_b1\";\n"
          "inherit \"/dbgtest_ovl_b2\";\n"
          "#pragma no_warnings\n"
          "int " +
          std::string(65536, 'a') + ";\n";
      if (program_t* ovl_p = compile_file(ovl_unwind_src, "__dbgtest_yylmax_unwind")) {
        free_prog(&ovl_p);
      }
    } catch (...) {
      restore_context(&econ);
      eval_note_caught_error();
      threw = true;
    }
    pop_context(&econ);
    EXPECT_TRUE(threw);
    EXPECT_EQ(main_file_name(), nullptr);
    EXPECT_EQ(findstring("__dbgtest_yylmax_unwind"), nullptr);

    compiler_drop_arena_state();
    program_t* after_unwind =
        compile_file("#pragma warnings\nvoid dbg_after_unwind() {}\n", "__dbgtest_after_ovl_unwind");
    ASSERT_NE(after_unwind, nullptr);
    EXPECT_TRUE(compiler_diags.empty());
    free_prog(&after_unwind);

    program_t* suppressed = compile_file(
        "#pragma warnings\n"
        "inherit \"/dbgtest_ovl_b1\";\n"
        "inherit \"/dbgtest_ovl_b2\";\n"
        "#pragma no_warnings\n",
        "__dbgtest_ovl_suppressed");
    ASSERT_NE(suppressed, nullptr);
    free_prog(&suppressed);
    compiler_drop_arena_state();
    program_t* after_suppressed = compile_file(
        "#pragma warnings\nvoid dbg_after_suppressed() {}\n", "__dbgtest_after_ovl_suppressed");
    ASSERT_NE(after_suppressed, nullptr);
    EXPECT_TRUE(compiler_diags.empty());
    free_prog(&after_suppressed);

    compiler_drop_arena_state();
    std::string many_strings;
    many_strings.reserve(32770 * 10 + 64);
    many_strings += "mixed f() { return ({";
    for (int k = 0; k < 32770; ++k) {
      many_strings += "\"s";
      many_strings += std::to_string(k);
      many_strings += "\",";
    }
    many_strings += "0 }); }\n";
    program_t* too_many = compile_file(many_strings, "__dbgtest_too_many_strings");
    EXPECT_EQ(too_many, nullptr);
    if (too_many) {
      free_prog(&too_many);
    }
    bool saw_too_many_diag = false;
    for (const auto& d : compiler_diags) {
      if (std::string_view(d.message.c_str(), d.message.size()).find("Too many strings") !=
          std::string_view::npos) {
        saw_too_many_diag = true;
        break;
      }
    }
    EXPECT_TRUE(saw_too_many_diag);
  }

  // Slot-0 string switch: prolog() puts "dbgtest_slot0_switch" in A_STRINGS[0].
  object_t* sw_ob = LoadFixture(
      "int sw(mixed v) { switch(v) { case \"dbgtest_slot0_switch\": return 1; "
      "case \"other\": return 2; default: return 3; } }\n",
      "dbgtest_slot0_switch");
  ASSERT_NE(sw_ob, nullptr);
  auto call_sw = [&](auto&& arg) -> int64_t {
    int64_t out = -1;
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::CallResult r = vm::Call(arg).apply("sw", sw_ob, ORIGIN_DRIVER);
      if (r.is(T_NUMBER)) {
        out = r->u.number;
      }
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "sw threw";
    }
    pop_context(&econ);
    return out;
  };
  EXPECT_EQ(call_sw(std::string_view("dbgtest_slot0_switch")), 1);
  EXPECT_EQ(call_sw(static_cast<LPC_INT>(0)), 3);
  EXPECT_EQ(call_sw(std::string_view("other")), 2);

  // Reversed numeric range case compiles an empty range that falls through to default.
  object_t* rev_ob =
      LoadFixture("int rev(int v) { switch(v) { case 5..1: return 1; default: return 42; } }\n",
                  "dbgtest_rev_range_switch");
  ASSERT_NE(rev_ob, nullptr);
  int64_t rev_out = -1;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::CallResult r = vm::Call(static_cast<LPC_INT>(0)).apply("rev", rev_ob, ORIGIN_DRIVER);
      if (r.is(T_NUMBER)) {
        rev_out = r->u.number;
      }
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "rev threw";
    }
    pop_context(&econ);
  }
  EXPECT_EQ(rev_out, 42);
}

TEST_F(DebuggerTest, PrefixEqWindowsDriveRootCaseInsensitive) {
  auto& s = dbg::g_session;
  std::string const old_root = s.local_root;
  s.local_root = "C:/";
  EXPECT_EQ(dbg::strip_client_root_prefix("c:\\cmds\\foo.lpc"), "/cmds/foo.lpc");
  s.local_root = "C:/mudlib";
  EXPECT_EQ(dbg::strip_client_root_prefix("c:/mudlib/cmds/foo.lpc"), "/cmds/foo.lpc");
  s.local_root = old_root;
}

TEST_F(DebuggerTest, FunctionBreakpointTargetedRebindAndO1Lookup) {
  object_t* ob = LoadFixture(
      "int alpha() { return 1; }\n"
      "int beta() { return 2; }\n",
      "dbgtest_fbp_tgt");
  object_t* other = LoadFixture("int ping() {\n  return 3;\n}\n", "dbgtest_fbp_other_src");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(other, nullptr);

  dbg::djson sres = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_fbp_other_src"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_EQ(sres["breakpoints"].size(), 1u);
  int const src_id = sres["breakpoints"][0]["id"].get<int>();
  EXPECT_FALSE(dbg::is_function_breakpoint(src_id));

  dbg::djson fres = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "alpha"}},
                                          {{"name", "/dbgtest_fbp_tgt::beta"}}})}});
  ASSERT_EQ(fres["breakpoints"].size(), 2u);
  int const f1 = fres["breakpoints"][0]["id"].get<int>();
  int const f2 = fres["breakpoints"][1]["id"].get<int>();
  EXPECT_TRUE(fres["breakpoints"][0]["verified"].get<bool>());
  EXPECT_TRUE(fres["breakpoints"][1]["verified"].get<bool>());
  EXPECT_TRUE(dbg::is_function_breakpoint(f1));
  EXPECT_TRUE(dbg::is_function_breakpoint(f2));

  // Source breakpoint stayed bound in other->prog without disturbance.
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(other->prog), 1u);

  // Replacing function BPs cleans up old f1/f2 bindings cleanly and leaves source BP untouched.
  dbg::djson fres2 = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "/dbgtest_fbp_tgt::beta"}}})}});
  ASSERT_EQ(fres2["breakpoints"].size(), 1u);
  EXPECT_FALSE(dbg::g_session.bp_by_id.count(f1));
  EXPECT_EQ(dbg::g_session.bp_by_prog.count(other->prog), 1u);
}

TEST_F(DebuggerTest, BuildCoroutineStackRejectsNegativeAndOverflowThreadIds) {
  object_t* ob = LoadFixture("int ping() { return 1; }\n", "dbgtest_coro_tid_bounds");
  ASSERT_NE(ob, nullptr);
  function_t* fn = find_function(ob->prog, "ping");
  ASSERT_NE(fn, nullptr);

  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  sp = start_of_stack;
  fp = sp + 1;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(fn - ob->prog->function_table);
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->num_local_variables = 0;
  current_prog = ob->prog;
  current_object = ob;
  pc = ob->prog->program + fn->address;

  for (int bad_tid : {-dbg::kCoroFrameBase, 0, 1, INT_MIN, INT_MAX}) {
    dbg::djson r = dbg::build_coroutine_stack(bad_tid, 0, 10);
    EXPECT_TRUE(r["stackFrames"].empty()) << "tid=" << bad_tid;
    EXPECT_EQ(r["totalFrames"].get<int>(), 0) << "tid=" << bad_tid;
  }

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;
}

TEST_F(DebuggerTest, VariablesAndSetVariableRejectIntMinHandleWithoutUnderflow) {
  dbg::djson vars = dbg::build_variables(INT_MIN, 0, 10);
  EXPECT_TRUE(vars["variables"].empty());

  std::string err;
  dbg::djson sv = dbg::set_variable_request(
      {{"variablesReference", INT_MIN}, {"name", "x"}, {"value", "1"}}, err);
  EXPECT_TRUE(sv.is_null());
  EXPECT_FALSE(err.empty());
}

TEST_F(DebuggerTest, ScanProgGlobalsMemoizesDiamondInheritance) {
  // 16-level diamond DAG (2^16 = 65536 paths if unmemoized) plus left holder defining `target`.
  std::vector<std::string> files;
  std::vector<object_t*> obs;
  DEFER {
    for (const std::string& f : files) {
      remove_temp_file(f.c_str());
    }
  };
  auto load_path = [&](const std::string& vpath, const std::string& code) -> object_t* {
    std::string const disk = vpath.substr(1) + ".lpc";
    files.push_back(disk);
    {
      std::ofstream out(disk);
      EXPECT_TRUE(out.good()) << disk;
      out << code;
    }
    object_t* o = nullptr;
    error_context_t econ{};
    save_context(&econ);
    try {
      o = load_object(vpath.c_str(), 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    if (o) {
      obs.push_back(o);
    }
    return o;
  };

  ASSERT_NE(load_path("/data/dbgtest_dia_d0", ""), nullptr);
  for (int k = 1; k <= 16; k++) {
    std::string const prev = "/data/dbgtest_dia_d" + std::to_string(k - 1);
    std::string const left = "/data/dbgtest_dia_l" + std::to_string(k);
    std::string const right = "/data/dbgtest_dia_r" + std::to_string(k);
    std::string const cur = "/data/dbgtest_dia_d" + std::to_string(k);
    ASSERT_NE(load_path(left, "inherit \"" + prev + "\";\n"), nullptr);
    ASSERT_NE(load_path(right, "inherit \"" + prev + "\";\n"), nullptr);
    ASSERT_NE(load_path(cur, "inherit \"" + left + "\";\ninherit \"" + right + "\";\n"), nullptr);
  }
  ASSERT_NE(load_path("/data/dbgtest_dia_holder", "int target = 42;\n"), nullptr);
  object_t* top = load_path(
      "/data/dbgtest_dia_top",
      "inherit \"/data/dbgtest_dia_holder\";\ninherit \"/data/dbgtest_dia_d16\";\n");
  ASSERT_NE(top, nullptr);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, top});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  std::string err;
  dbg::djson sv = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "target"}, {"value", "99"}}, err);
  ASSERT_FALSE(sv.is_null()) << err;
  EXPECT_EQ(sv["value"].get<std::string>(), "99");

  dbg::djson miss = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "no_such_sym"}, {"value", "1"}}, err);
  EXPECT_TRUE(miss.is_null());

  for (auto it = obs.rbegin(); it != obs.rend(); ++it) {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(*it);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  error_context_t econ{};
  save_context(&econ);
  try {
    remove_destructed_objects();
  } catch (...) {
    restore_context(&econ);
  }
  pop_context(&econ);
  for (const std::string& f : files) {
    remove_temp_file(f.c_str());
  }
}

TEST_F(DebuggerTest, SetBreakpointsRejectsOversizedRequestArraysBeforeUnbinding) {
  object_t* ob = LoadFixture("int alpha() {\n  return 1;\n}\n", "dbgtest_req_cap");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  bool const was_authed = s.was_authed_session;
  s.conn_state = dbg::ClientConnState::kAttached;

  dbg::djson s_ok = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_req_cap"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_TRUE(s_ok["breakpoints"][0]["verified"].get<bool>());
  int const src_id = s_ok["breakpoints"][0]["id"].get<int>();

  dbg::djson f_ok = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "/dbgtest_req_cap::alpha"}}})}});
  ASSERT_TRUE(f_ok["breakpoints"][0]["verified"].get<bool>());
  int const fbp_id = f_ok["breakpoints"][0]["id"].get<int>();

  dbg::djson many_lines = dbg::djson::array();
  for (size_t i = 0; i <= dbg::kMaxBreakpointsPerRequest; i++) {
    many_lines.push_back(2);
  }
  s.outq.clear();
  dbg::djson req1 = {
      {"type", "request"},
      {"seq", 10},
      {"command", "setBreakpoints"},
      {"arguments", {{"source", {{"path", "/dbgtest_req_cap"}}}, {"lines", std::move(many_lines)}}},
  };
  dbg::dispatch_message(req1.dump());
  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp1 = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(resp1["success"].get<bool>());
  EXPECT_FALSE(resp1.contains("body"));
  EXPECT_NE(resp1["message"].get<std::string>().find("too many"), std::string::npos);
  // Existing breakpoint was NOT cleared when oversized request was rejected.
  EXPECT_EQ(s.bp_by_id.count(src_id), 1u);

  dbg::djson many_fbps = dbg::djson::array();
  for (size_t i = 0; i <= dbg::kMaxBreakpointsPerRequest; i++) {
    many_fbps.push_back({{"name", "alpha"}});
  }
  s.outq.clear();
  dbg::djson req2 = {
      {"type", "request"},
      {"seq", 11},
      {"command", "setFunctionBreakpoints"},
      {"arguments", {{"breakpoints", std::move(many_fbps)}}},
  };
  dbg::dispatch_message(req2.dump());
  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp2 = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(resp2["success"].get<bool>());
  EXPECT_FALSE(resp2.contains("body"));
  EXPECT_NE(resp2["message"].get<std::string>().find("too many"), std::string::npos);
  EXPECT_EQ(s.bp_by_id.count(fbp_id), 1u);

  s.outq.clear();
  s.conn_state = was_conn;
  s.was_authed_session = was_authed;
  dbg::update_flags();
}

TEST_F(DebuggerTest, RawFrameFeedStatefulChunkedAndLinear) {
  std::string body(65536, 'x');
  std::string const hdr =
      "Content-Type: application/vscode-jsonrpc;" + std::string(900, ' ') +
      "charset=utf-8\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n";
  std::string const wire = hdr + body;

  dbg::RawFrameState state{};
  std::string buf;
  std::vector<std::string> delivered;
  auto deliver = [&](std::string&& msg) {
    delivered.push_back(std::move(msg));
    return true;
  };
  auto cap = []() { return dbg::kMaxInboundMsg; };

  bool checked_mid_body = false;
  for (size_t i = 0; i < wire.size(); i++) {
    ASSERT_TRUE(dbg::raw_frame_feed(buf, state, &wire[i], 1, deliver, cap)) << "failed at " << i;
    if (i == hdr.size() + 10) {
      EXPECT_TRUE(state.have_hdr);
      EXPECT_EQ(state.body_len, body.size());
      EXPECT_GE(buf.capacity(), state.body_off + state.body_len);
      checked_mid_body = true;
    }
  }
  EXPECT_TRUE(checked_mid_body);
  ASSERT_EQ(delivered.size(), 1u);
  EXPECT_EQ(delivered[0], body);
  EXPECT_FALSE(state.have_hdr);
  EXPECT_TRUE(buf.empty());

  // Split "\r\n\r\n" right after "\r" and two pipelined frames in one pass.
  std::string const f1 = "Content-Length: 2\r\n\r\n{}";
  std::string const f2 = "Content-Length: 2\r\n\r\n[]";
  delivered.clear();
  size_t const split = std::string("Content-Length: 2\r\n\r").size();
  ASSERT_TRUE(dbg::raw_frame_feed(buf, state, f1.data(), split, deliver, cap));
  EXPECT_FALSE(state.have_hdr);
  ASSERT_TRUE(
      dbg::raw_frame_feed(buf, state, (f1.substr(split) + f2).data(), f1.size() - split + f2.size(),
                          deliver, cap));
  ASSERT_EQ(delivered.size(), 2u);
  EXPECT_EQ(delivered[0], "{}");
  EXPECT_EQ(delivered[1], "[]");

  // Reject malformed "\rX" after header line and reset parser state.
  std::string const bad = "Content-Length: 2\r\n\rX";
  EXPECT_FALSE(dbg::raw_frame_feed(buf, state, bad.data(), bad.size(), deliver, cap));
  EXPECT_FALSE(state.have_hdr);
}

TEST_F(DebuggerTest, RegisterAddrHighFanoutDeduplicatesAndCleansUp) {
  object_t* ob = LoadFixture("void create() {}\n", "dbgtest_fbp_fanout");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  s.conn_state = dbg::ClientConnState::kAttached;
  DEFER {
    dbg::breakpoints_clear_all();
    s.conn_state = was_conn;
  };

  dbg::djson bps = dbg::djson::array();
  for (int i = 0; i < 100; i++) {
    bps.push_back({{"name", "create"}});
  }
  dbg::djson res = dbg::set_function_breakpoints_request({{"breakpoints", std::move(bps)}});
  ASSERT_EQ(res["breakpoints"].size(), 100u);
  for (size_t i = 0; i < res["breakpoints"].size(); i++) {
    EXPECT_EQ(res["breakpoints"][i]["verified"].get<bool>(), i < dbg::kMaxBpsPerAddr) << i;
  }
  EXPECT_FALSE(s.bp_addr_pos.empty());
  EXPECT_FALSE(s.bp_bound_addrs.empty());
  EXPECT_FALSE(s.bp_addr_meta.empty());
  EXPECT_GE(s.total_bp_bindings, dbg::kMaxBpsPerAddr);

  const function_t* fcreate = nullptr;
  for (int i = 0; i < ob->prog->num_functions_defined; i++) {
    if (ob->prog->function_table[i].funcname &&
        strcmp(ob->prog->function_table[i].funcname, "create") == 0) {
      fcreate = &ob->prog->function_table[i];
      break;
    }
  }
  ASSERT_NE(fcreate, nullptr);
  auto ait = s.bp_addrs.find(ob->prog->program + fcreate->address);
  ASSERT_NE(ait, s.bp_addrs.end());
  EXPECT_EQ(ait->second.size(), dbg::kMaxBpsPerAddr);

  dbg::djson cleared = dbg::set_function_breakpoints_request({{"breakpoints", dbg::djson::array()}});
  EXPECT_TRUE(cleared["breakpoints"].empty());
  EXPECT_TRUE(s.bp_addr_pos.empty());
  EXPECT_TRUE(s.bp_bound_addrs.empty());
  EXPECT_TRUE(s.bp_addr_meta.empty());
  EXPECT_EQ(s.total_bp_bindings, 0u);
}

TEST_F(DebuggerTest, HoverPathCapsLengthAndDepth) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  DEFER { CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port; };
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;

  object_t* ob = LoadFixture(
      "promise g_gate;\n"
      "object a;\n"
      "void create() { g_gate = promise_create(); a = this_object(); }\n"
      "async void parked_chain() {\n"
      "  await g_gate;\n"
      "}\n",
      "dbgtest_hover_cap", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Call().apply("parked_chain", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    FAIL() << "parked_chain threw";
  }
  pop_context(&econ);

  dbg::djson threads = dbg::build_threads();
  int coro_tid = -1;
  for (const auto& t : threads["threads"]) {
    if (t["name"].get<std::string>().find("parked_chain") != std::string::npos) {
      coro_tid = t["id"].get<int>();
      break;
    }
  }
  ASSERT_GT(coro_tid, 1) << threads.dump();
  int const frame_id = dbg::kCoroFrameBase + coro_tid;

  std::string err;
  dbg::djson ok = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", "a->a"}}, err);
  ASSERT_FALSE(ok.is_null()) << err;

  std::string too_complex = "a";
  for (size_t i = 0; i < dbg::kMaxAstNodes + 5; i++) {
    too_complex += "->a";
  }
  err.clear();
  dbg::djson bad_complex = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", std::move(too_complex)}}, err);
  EXPECT_TRUE(bad_complex.is_null());
  EXPECT_EQ(err, "expression exceeds maximum complexity");

  std::string too_nested(dbg::kMaxParseDepth + 2, '(');
  too_nested += "a";
  too_nested.append(dbg::kMaxParseDepth + 2, ')');
  err.clear();
  dbg::djson bad_nest = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", std::move(too_nested)}}, err);
  EXPECT_TRUE(bad_nest.is_null());
  EXPECT_EQ(err, "expression nesting exceeds maximum depth");

  err.clear();
  dbg::djson bad_len = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", std::string(5000, 'a')}}, err);
  EXPECT_TRUE(bad_len.is_null());
  EXPECT_EQ(err, "expression exceeds maximum length");
}

#ifndef _WIN32
TEST_F(DebuggerTest, EnterStoppedPreservesOutoftimeAndHookCredit) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t cfd = -1;
  DEFER {
    dbg::detach_client(true);
    dbg::transport_shutdown();
    if (cfd != -1) {
      evutil_closesocket(cfd);
    }
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
    s.outq.clear();
  };

  evutil_socket_t lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_GE(lfd, 0);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  cfd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(cfd, 0);

  struct sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = sin.sin_port;
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(connect(cfd, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);

  for (int i = 0; i < 50 && !s.client; i++) {
    dbg::transport_pump();
    if (!s.client) {
      usleep(1000);
    }
  }
  ASSERT_NE(s.client, nullptr);

  s.conn_state = dbg::ClientConnState::kAttached;
  std::string const body = "{\"type\":\"request\",\"seq\":1,\"command\":\"continue\"}";
  std::string const wire = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
  size_t sent = 0;
  while (sent < wire.size()) {
    ssize_t const n = send(cfd, wire.data() + sent, wire.size() - sent, 0);
    ASSERT_GT(n, 0);
    sent += static_cast<size_t>(n);
  }

  outoftime = 1;
  hooks_restore_eval_state(HookEvalState{123, 456, 0, 0});
  dbg::enter_stopped("breakpoint", nullptr, nullptr, nullptr);

  EXPECT_EQ(outoftime, 1);
  EXPECT_EQ(hooks_eval_credit(), 123);
  HookEvalState const st = hooks_save_and_clear_eval_state();
  EXPECT_EQ(st.credit, 123);
  EXPECT_EQ(st.allow_used, 456);
  EXPECT_EQ(st.exempt, 0);
}
#endif

TEST_F(DebuggerTest, UnbindSingleIdIsTargetedNotFullScan) {
  object_t* ob_fn = LoadFixture("void create() {}\n", "dbgtest_unbind_fn");
  object_t* ob_src = LoadFixture("int foo() {\n  return 1;\n}\n", "dbgtest_unbind_src");
  ASSERT_NE(ob_fn, nullptr);
  ASSERT_NE(ob_src, nullptr);

  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  s.conn_state = dbg::ClientConnState::kAttached;
  DEFER {
    dbg::breakpoints_clear_all();
    s.conn_state = was_conn;
  };

  dbg::djson fbps = dbg::djson::array();
  for (int i = 0; i < 100; i++) {
    fbps.push_back({{"name", "create"}});
  }
  dbg::djson fres = dbg::set_function_breakpoints_request({{"breakpoints", std::move(fbps)}});
  ASSERT_EQ(fres["breakpoints"].size(), 100u);
  size_t const fn_bound_before = s.bp_bound_addrs.size();
  EXPECT_EQ(fn_bound_before, dbg::kMaxBpsPerAddr);

  // Setting/replacing an unloaded file never populates bp_bound_addrs.
  dbg::djson pending = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_never_loaded_target"}}},
       {"breakpoints", dbg::djson::array({{{"line", 5}}})}});
  ASSERT_EQ(pending["breakpoints"].size(), 1u);
  EXPECT_FALSE(pending["breakpoints"][0]["verified"].get<bool>());
  EXPECT_EQ(s.bp_bound_addrs.size(), dbg::kMaxBpsPerAddr);

  // Repeatedly replace/clear a single loaded source breakpoint while kMaxBpsPerAddr fn BPs stay live.
  for (int iter = 0; iter < 200; iter++) {
    dbg::djson set_one = dbg::set_breakpoints_request(
        {{"source", {{"path", "/dbgtest_unbind_src"}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
    ASSERT_EQ(set_one["breakpoints"].size(), 1u);
    ASSERT_TRUE(set_one["breakpoints"][0]["verified"].get<bool>());

    dbg::djson clr_one = dbg::set_breakpoints_request(
        {{"source", {{"path", "/dbgtest_unbind_src"}}},
         {"breakpoints", dbg::djson::array()}});
    EXPECT_TRUE(clr_one["breakpoints"].empty());
  }

  EXPECT_EQ(s.bp_bound_addrs.size(), dbg::kMaxBpsPerAddr);
  EXPECT_FALSE(s.bp_addrs.empty());
  EXPECT_FALSE(s.bp_addr_meta.empty());
  EXPECT_FALSE(s.bp_addr_pos.empty());

  dbg::breakpoints_clear_all();
  EXPECT_TRUE(s.bp_addrs.empty());
  EXPECT_TRUE(s.bp_addr_meta.empty());
  EXPECT_TRUE(s.bp_addr_pos.empty());
  EXPECT_TRUE(s.bp_bound_addrs.empty());
  EXPECT_TRUE(s.bp_by_prog.empty());
  EXPECT_EQ(s.total_bp_bindings, 0u);
}

TEST_F(DebuggerTest, LogicalAssignShortCircuitValidatesStaleCodepointLvalue) {
  object_t* ob = LoadFixture(
      "mixed gs;\n"
      "int callee_cp(int ref r, mixed nv) {\n"
      "  gs = nv;\n"
      "  return (r ||= 1);\n"
      "}\n"
      "int run_cp(mixed nv) {\n"
      "  gs = \"hello\";\n"
      "  return callee_cp(ref gs[0], nv);\n"
      "}\n",
      "dbgtest_stale_cp_lor", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto call_expect_error = [&](const svalue_t& arg) {
    bool threw = false;
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call(vm::Value::copy(&arg)).apply("run_cp", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      threw = true;
    }
    pop_context(&econ);
    EXPECT_TRUE(threw);
  };

  svalue_t num_arg{};
  num_arg.type = T_NUMBER;
  num_arg.subtype = 0;
  num_arg.u.number = 42;
  call_expect_error(num_arg);

  vm::Value empty_str = vm::Value::str_constant("");
  error_context_t econ{};
  bool threw_empty = false;
  save_context(&econ);
  try {
    vm::Call(std::move(empty_str)).apply("run_cp", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    threw_empty = true;
  }
  pop_context(&econ);
  EXPECT_TRUE(threw_empty);
}

TEST_F(DebuggerTest, EvalCapabilitiesAndRunningEvalWork) {
  auto& s = dbg::g_session;
  dbg::ClientConnState const was_conn = s.conn_state;
  bool const was_authed = s.was_authed_session;
  dbg::RunState const was_run = s.run_state;
  bool const was_in_hook = s.in_hook;
  DEFER {
    dbg::breakpoints_clear_all();
    s.outq.clear();
    s.conn_state = was_conn;
    s.was_authed_session = was_authed;
    s.run_state = was_run;
    s.in_hook = was_in_hook;
    dbg::update_flags();
  };

  auto call = [&](const std::string& json_req) -> dbg::djson {
    s.outq.clear();
    dbg::dispatch_message(json_req);
    EXPECT_FALSE(s.outq.empty()) << json_req;
    return s.outq.empty() ? dbg::djson() : dbg::djson::parse(s.outq.back());
  };

  dbg::djson init_res = call(R"({"type":"request","seq":1,"command":"initialize","arguments":{}})");
  ASSERT_TRUE(init_res["success"].get<bool>()) << init_res.dump();
  EXPECT_TRUE(init_res["body"]["supportsConditionalBreakpoints"].get<bool>());
  EXPECT_TRUE(init_res["body"]["supportsLogPoints"].get<bool>());
  EXPECT_TRUE(init_res["body"]["supportsEvaluateForHovers"].get<bool>());

  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kRunning;
  s.in_hook = false;

  dbg::djson watch_run = call(
      R"({"type":"request","seq":2,"command":"evaluate","arguments":{"expression":"1 + 1","context":"watch"}})");
  EXPECT_TRUE(watch_run["success"].get<bool>()) << watch_run.dump();
  EXPECT_EQ(watch_run["body"]["result"].get<std::string>(), "2");

  dbg::djson hover_run = call(
      R"({"type":"request","seq":3,"command":"evaluate","arguments":{"expression":"a","context":"hover"}})");
  EXPECT_FALSE(hover_run["success"].get<bool>()) << hover_run.dump();
  EXPECT_NE(hover_run["message"].get<std::string>().find("stopped"), std::string::npos);

  for (const char* cmd : {"fluffos/eval", "fluffos_eval"}) {
    dbg::djson fe = call(std::string(R"({"type":"request","seq":4,"command":")") + cmd +
                         R"(","arguments":{"expression":"6 * 7"}})");
    EXPECT_TRUE(fe["success"].get<bool>()) << fe.dump();
    EXPECT_EQ(fe["body"]["result"].get<std::string>(), "42");
  }

  s.run_state = dbg::RunState::kStopped;
  dbg::djson repl_stop = call(
      R"({"type":"request","seq":5,"command":"evaluate","arguments":{"expression":"1 + 1","context":"repl"}})");
  EXPECT_TRUE(repl_stop["success"].get<bool>()) << repl_stop.dump();
  EXPECT_EQ(repl_stop["body"]["result"].get<std::string>(), "2");

  dbg::djson def_stop = call(
      R"({"type":"request","seq":6,"command":"evaluate","arguments":{"expression":"1 + 1"}})");
  EXPECT_TRUE(def_stop["success"].get<bool>()) << def_stop.dump();
  EXPECT_EQ(def_stop["body"]["result"].get<std::string>(), "2");

  dbg::djson fe_stop = call(
      R"({"type":"request","seq":7,"command":"fluffos/eval","arguments":{"expression":"6 * 7"}})");
  EXPECT_TRUE(fe_stop["success"].get<bool>()) << fe_stop.dump();
  EXPECT_EQ(fe_stop["body"]["result"].get<std::string>(), "42");

  object_t* ob = LoadFixture("int f() { return 1; }\n", "dbgtest_eval_bps");
  ASSERT_NE(ob, nullptr);

  dbg::djson sb = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_eval_bps"}}},
       {"breakpoints", dbg::djson::array({
                           {{"line", 1}, {"condition", "1"}},
                           {{"line", 1}, {"logMessage", "x={1}"}},
                       })}});
  ASSERT_EQ(sb["breakpoints"].size(), 2u);
  EXPECT_TRUE(sb["breakpoints"][0]["verified"].get<bool>()) << sb.dump();
  EXPECT_TRUE(sb["breakpoints"][1]["verified"].get<bool>()) << sb.dump();
  EXPECT_FALSE(s.bp_addrs.empty());

  dbg::djson fbp = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "f"}, {"condition", "1"}, {"logMessage", "{2}"}}})}});
  ASSERT_EQ(fbp["breakpoints"].size(), 1u);
  EXPECT_TRUE(fbp["breakpoints"][0]["verified"].get<bool>()) << fbp.dump();
  EXPECT_FALSE(s.fbps_by_fn.empty());
}

TEST_F(DebuggerTest, DisassembleForeachGlobalAndZeroFuncProgram) {
  object_t* ob = LoadFixture(
      "int g_item;\n"
      "mixed g_key;\n"
      "mixed g_val;\n"
      "int sum_arr(int *a) {\n"
      "  int s = 0;\n"
      "  foreach (g_item in a) {\n"
      "    s += g_item;\n"
      "  }\n"
      "  return s;\n"
      "}\n"
      "int sum_map(mapping m) {\n"
      "  int s = 0;\n"
      "  foreach (g_key, g_val in m) {\n"
      "    s++;\n"
      "  }\n"
      "  return s;\n"
      "}\n",
      "dbgtest_disasm_foreach_global");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  std::vector<DisasmRow> rows = disassemble_program_rows_vec(ob->prog);
  int arr_global = 0;
  int map_global = 0;
  for (const auto& r : rows) {
    EXPECT_EQ(r.operands.find("<truncated>"), std::string::npos)
        << r.mnemonic << " " << r.operands;
    if (r.mnemonic == "foreach") {
      if (r.operands.find("(array | string) global ") != std::string::npos) {
        arr_global++;
      } else if (r.operands.find("(mapping) global ") != std::string::npos) {
        map_global++;
      }
    }
  }
  EXPECT_EQ(arr_global, 1);
  EXPECT_EQ(map_global, 1);

  dbg::djson j = dump_prog_json(ob->prog, 1 | 2);
  ASSERT_FALSE(j.is_null());
  ASSERT_TRUE(j.contains("programs"));

  object_t* zero = LoadFixture("int only_uninit;\n", "dbgtest_zero_funcs");
  ASSERT_NE(zero, nullptr);
  ASSERT_NE(zero->prog, nullptr);
  EXPECT_EQ(zero->prog->num_functions_defined, 0);
  std::vector<DisasmRow> zrows = disassemble_program_rows_vec(zero->prog);
  EXPECT_TRUE(zrows.empty());
  dbg::djson zj = dump_prog_json(zero->prog, 1 | 2);
  EXPECT_TRUE(zj.contains("programs"));

  for (const std::string& bad_ref :
       {std::string(" 0x100000000"), std::string("+0x100000000"), std::string("-0x100000000"),
        std::string("0x100000000\0x", 13)}) {
    std::string err;
    dbg::djson bad = dbg::disassemble_request(
        {{"memoryReference", bad_ref}, {"offset", 0}, {"instructionCount", 1}}, err);
    EXPECT_TRUE(bad.is_null());
    EXPECT_EQ(err, "bad memoryReference");
  }
}

TEST_F(DebuggerTest, UnnamedFunctionParameterFallsBackToArgIndex) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  DEFER { CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port; };

  program_t* prog = compile_file("int take_second(int, int y) { return y; }\n",
                                 "dbgtest_unnamed_param");
  ASSERT_NE(prog, nullptr);
  DEFER { deallocate_program(prog); };

  function_t* fn = find_function(prog, "take_second");
  ASSERT_NE(fn, nullptr);
  ASSERT_EQ(fn->num_arg, 2);
  EXPECT_EQ(local_name_str(prog, fn, 0), "");
  EXPECT_EQ(local_name_str(prog, fn, 1), "y");

  // Also verify inspect.cc falls back to "arg0" for the unnamed slot.
  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  char* saved_pc = pc;
  DEFER {
    csp = saved_csp;
    sp = saved_sp;
    fp = saved_fp;
    current_prog = saved_prog;
    pc = saved_pc;
    dbg::g_session.handles.clear();
  };

  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 11;
  STACK_INC;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 22;
  fp = start_of_stack;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = static_cast<long>(fn - prog->function_table);
  csp->ob = nullptr;
  csp->prog = prog;
  csp->fp = fp;
  csp->num_local_variables = fn->num_arg + fn->num_local;
  current_prog = prog;
  pc = prog->program + fn->address;

  dbg::djson scopes = dbg::build_scopes(0);
  int args_ref = 0;
  for (const auto& sc : scopes["scopes"]) {
    if (sc["name"] == "Arguments") {
      args_ref = sc["variablesReference"].get<int>();
    }
  }
  ASSERT_GT(args_ref, 0) << scopes.dump();
  dbg::djson vars = dbg::build_variables(args_ref, 0, 10);
  ASSERT_EQ(vars["variables"].size(), 2u) << vars.dump();
  EXPECT_EQ(vars["variables"][0]["name"].get<std::string>(), "arg0");
  EXPECT_EQ(vars["variables"][0]["value"].get<std::string>(), "11");
  EXPECT_EQ(vars["variables"][1]["name"].get<std::string>(), "y");
  EXPECT_EQ(vars["variables"][1]["value"].get<std::string>(), "22");
}

#ifndef _WIN32
TEST_F(DebuggerTest, SteppingAcrossActiveLpcHookDoesNotStopOrCancel) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t cfd = -1;
  DEFER {
    hooks_clear();
    dbg::breakpoints_clear_all();
    dbg::detach_client(true);
    dbg::transport_shutdown();
    if (cfd != -1) {
      evutil_closesocket(cfd);
    }
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
    s.outq.clear();
  };

  evutil_socket_t lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_GE(lfd, 0);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  cfd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(cfd, 0);

  struct sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = sin.sin_port;
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(connect(cfd, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);

  for (int i = 0; i < 50 && !s.client; i++) {
    dbg::transport_pump();
    if (!s.client) {
      usleep(1000);
    }
  }
  ASSERT_NE(s.client, nullptr);

  object_t* ob = LoadFixture(
      "#include <hooks.h>\n"
      "int hook_calls;\n"
      "mixed on_time_hook(int id, object actor, object caller, object target, string fn, mixed *args) {\n"
      "  hook_calls++;\n"
      "  return 0;\n"
      "}\n"
      "void arm() {\n"
      "  hook_attach(\"efun:time\", (: on_time_hook :), ([ \"label\": \"dbg_step_hook\" ]), HOOK_BEFORE);\n"
      "}\n"
      "int run_stepped() {\n"
      "  int a = time();\n"                // line 11
      "  int b = 42 + (a < 0 ? 1 : 0);\n"  // line 12
      "  return b;\n"                      // line 13
      "}\n",
      "dbgtest_step_hook", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  s.conn_state = dbg::ClientConnState::kAttached;
  dbg::djson bres = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_step_hook"}}},
       {"breakpoints", dbg::djson::array({{{"line", 11}}})}});
  ASSERT_EQ(bres["breakpoints"].size(), 1u);
  ASSERT_TRUE(bres["breakpoints"][0]["verified"].get<bool>()) << bres.dump();
  dbg::update_flags();

  vm::CallResult arm_res = vm::Call().safe_apply("arm", ob, ORIGIN_DRIVER);
  ASSERT_TRUE(arm_res.ok());

  int stop_count = 0;
  std::string first_stop_reason;
  std::string second_stop_reason;
  std::string second_top_func;
  int second_top_line = 0;

  std::string rx_buf;
  auto read_msg = [&](int timeout_ms, dbg::djson& out) -> bool {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
      size_t const hdr_end = rx_buf.find("\r\n\r\n");
      if (hdr_end != std::string::npos) {
        size_t cl = 0;
        std::string const hdr = rx_buf.substr(0, hdr_end);
        size_t const p = hdr.find("Content-Length:");
        if (p != std::string::npos) {
          cl = static_cast<size_t>(std::strtoull(hdr.c_str() + p + 15, nullptr, 10));
        }
        if (rx_buf.size() - (hdr_end + 4) >= cl) {
          std::string const body = rx_buf.substr(hdr_end + 4, cl);
          rx_buf.erase(0, hdr_end + 4 + cl);
          out = dbg::djson::parse(body, nullptr, false);
          return !out.is_discarded();
        }
      }
      auto now = std::chrono::steady_clock::now();
      if (now >= deadline) {
        return false;
      }
      int const rem_ms = static_cast<int>(
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
      struct pollfd pfd{cfd, POLLIN, 0};
      int const pr = poll(&pfd, 1, rem_ms > 0 ? rem_ms : 1);
      if (pr < 0 && errno == EINTR) {
        continue;
      }
      if (pr <= 0) {
        return false;
      }
      char tmp[4096];
      ssize_t const n = recv(cfd, tmp, sizeof(tmp), 0);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return false;
      }
      rx_buf.append(tmp, static_cast<size_t>(n));
    }
  };

  int next_seq = 1;
  auto send_req = [&](const std::string& cmd, const dbg::djson& arguments) {
    dbg::djson req = {
        {"type", "request"}, {"seq", next_seq++}, {"command", cmd}, {"arguments", arguments}};
    std::string const body = req.dump();
    std::string const wire = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    size_t off = 0;
    while (off < wire.size()) {
      ssize_t const n = send(cfd, wire.data() + off, wire.size() - off, 0);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        break;
      }
      off += static_cast<size_t>(n);
    }
  };

  std::thread client_thr([&]() {
    bool sent_final_continue = false;
    DEFER {
      if (!sent_final_continue) {
        shutdown(cfd, SHUT_RDWR);
      }
    };
    for (int iter = 0; iter < 32; iter++) {
      dbg::djson msg;
      if (!read_msg(5000, msg)) {
        break;
      }
      std::string const mtype = msg.value("type", "");
      if (mtype == "event" && msg.value("event", "") == "stopped") {
        stop_count++;
        std::string const reason = msg["body"].value("reason", "");
        if (stop_count == 1) {
          first_stop_reason = reason;
          send_req("next", {{"threadId", 1}});
        } else if (stop_count == 2) {
          second_stop_reason = reason;
          send_req("stackTrace", {{"threadId", 1}, {"startFrame", 0}, {"levels", 5}});
        } else {
          send_req("continue", {{"threadId", 1}});
        }
      } else if (mtype == "response" && msg.value("command", "") == "stackTrace" &&
                 msg.value("success", false)) {
        const auto& frames = msg["body"]["stackFrames"];
        if (frames.is_array() && !frames.empty()) {
          second_top_func = frames[0].value("name", "");
          second_top_line = frames[0].value("line", 0);
        }
        sent_final_continue = true;
        send_req("continue", {{"threadId", 1}});
        break;
      }
    }
  });

  vm::CallResult run_res = vm::Call().safe_apply("run_stepped", ob, ORIGIN_DRIVER);
  client_thr.join();

  ASSERT_TRUE(run_res.is(T_NUMBER));
  EXPECT_EQ(run_res->u.number, 42);
  svalue_t* hc = fixture_global(ob, "hook_calls");
  ASSERT_NE(hc, nullptr);
  EXPECT_GE(hc->u.number, 1);
  EXPECT_EQ(stop_count, 2);
  EXPECT_EQ(first_stop_reason, "breakpoint");
  EXPECT_EQ(second_stop_reason, "step");
  EXPECT_EQ(second_top_func, "run_stepped (/dbgtest_step_hook)");
  EXPECT_EQ(second_top_line, 12);
}
#endif

TEST_F(DebuggerTest, PipelinedRunControlPreservesPauseAndRejectsDuplicateResume) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kStopped;
  s.step_mode = dbg::StepMode::kNone;

  auto call = [&](const std::string& cmd, const std::string& args_json) -> dbg::djson {
    s.outq.clear();
    dbg::dispatch_message(R"({"type":"request","seq":1,"command":")" + cmd +
                          R"(","arguments":)" + args_json + "}");
    EXPECT_FALSE(s.outq.empty()) << cmd;
    return s.outq.empty() ? dbg::djson() : dbg::djson::parse(s.outq.back());
  };

  dbg::djson c1 = call("continue", R"({"threadId":1})");
  ASSERT_TRUE(c1["success"].get<bool>()) << c1.dump();
  EXPECT_EQ(s.run_state, dbg::RunState::kResuming);

  dbg::djson p = call("pause", R"({"threadId":1})");
  ASSERT_TRUE(p["success"].get<bool>()) << p.dump();
  EXPECT_EQ(s.run_state, dbg::RunState::kResumingPauseArmed);
  EXPECT_TRUE(s.is_pause_armed());
  EXPECT_TRUE(g_lpc_debug_flags & LPC_DEBUG_PAUSE_ARMED);

  for (const char* dup_cmd : {"next", "stepIn", "stepOut", "continue"}) {
    dbg::djson r = call(dup_cmd, R"({"threadId":1})");
    EXPECT_FALSE(r["success"].get<bool>()) << dup_cmd << " " << r.dump();
    EXPECT_EQ(r["message"].get<std::string>(), "not stopped");
    EXPECT_EQ(s.step_mode, dbg::StepMode::kNone);
  }
}

// debug_break() from an evaluate while already stopped has to survive
// continue: the VM stops again on the next instruction.
TEST_F(DebuggerTest, DebugBreakDuringStopSurvivesContinue) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kStopped;
  s.step_mode = dbg::StepMode::kNone;

  lpc_debugger_break();
  EXPECT_EQ(s.run_state, dbg::RunState::kStoppedPauseArmed);
  EXPECT_STREQ(s.pause_reason, "breakpoint");
  EXPECT_STREQ(s.pause_desc, "debug_break()");

  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"continue","arguments":{"threadId":1}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson c1 = dbg::djson::parse(s.outq.back());
  ASSERT_TRUE(c1["success"].get<bool>()) << c1.dump();
  EXPECT_EQ(s.run_state, dbg::RunState::kResumingPauseArmed);
  EXPECT_STREQ(s.pause_desc, "debug_break()");
  EXPECT_TRUE(s.is_pause_armed());
  EXPECT_TRUE(g_lpc_debug_flags & LPC_DEBUG_PAUSE_ARMED);

  control_stack_t* saved_csp = csp;
  csp = &control_stack[0] - 1;
  s.run_state = dbg::RunState::kStoppedPauseArmed;
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":2,"command":"stepIn","arguments":{"threadId":1}})");
  csp = saved_csp;
  ASSERT_FALSE(s.outq.empty());
  dbg::djson step = dbg::djson::parse(s.outq.back());
  ASSERT_TRUE(step["success"].get<bool>()) << step.dump();
  EXPECT_EQ(s.run_state, dbg::RunState::kResumingPauseArmed);
  EXPECT_STREQ(s.pause_desc, "debug_break()");
  EXPECT_NE(s.step_mode, dbg::StepMode::kNone);
}

TEST_F(DebuggerTest, HeaderBreakpointsLeadingSlashRecompileInitAndReplaceProgram) {
  // Part A: leading-slash header in file_info & moved header line during recompile_object()
  const char* hfile = "data/dbgtest_hdr_recomp.h";
  const char* lfile = "data/dbgtest_hdr_recomp_host.lpc";
  object_t* host = nullptr;
  DEFER {
    if (host && !(host->flags & O_DESTRUCTED)) {
      error_context_t econ{};
      save_context(&econ);
      try {
        destruct_object(host);
        remove_destructed_objects();
      } catch (...) {
        restore_context(&econ);
      }
      pop_context(&econ);
    }
    remove_temp_file(hfile);
    remove_temp_file(lfile);
  };
  {
    std::ofstream hout(hfile);
    ASSERT_TRUE(hout.good());
    hout << "int hdr_val() {\n  return 1;\n}\n";
    std::ofstream lout(lfile);
    ASSERT_TRUE(lout.good());
    lout << "#include \"/data/dbgtest_hdr_recomp.h\"\nint g = hdr_val();\n";
  }

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      host = load_object("/data/dbgtest_hdr_recomp_host", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(host, nullptr);

  dbg::djson b1 = dbg::set_breakpoints_request(
      {{"source", {{"path", "/data/dbgtest_hdr_recomp.h"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
  ASSERT_EQ(b1["breakpoints"].size(), 1u);
  EXPECT_TRUE(b1["breakpoints"][0]["verified"].get<bool>()) << b1.dump();
  EXPECT_EQ(b1["breakpoints"][0]["line"].get<int>(), 2);
  int const hdr_bp_id = b1["breakpoints"][0]["id"].get<int>();

  {
    std::ofstream hout(hfile);
    ASSERT_TRUE(hout.good());
    hout << "\n\nint hdr_val() {\n  return 1;\n}\n";
  }
  dbg::g_session.conn_state = dbg::ClientConnState::kAttached;
  dbg::g_session.outq.clear();
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      recompile_object(host);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "recompile_object failed";
    }
    pop_context(&econ);
  }
  auto& hbps = dbg::g_session.bps["data/dbgtest_hdr_recomp.h"];
  ASSERT_EQ(hbps.size(), 1u);
  EXPECT_TRUE(hbps[0].verified);
  EXPECT_EQ(hbps[0].actual_line, 4);
  EXPECT_FALSE(dbg::g_session.bp_addrs.empty());
  int moved_line = 0;
  for (const auto& text : dbg::g_session.outq) {
    dbg::djson m = dbg::djson::parse(text, nullptr, false);
    if (m.is_object() && m.value("event", "") == "breakpoint" &&
        m["body"]["breakpoint"]["id"] == hdr_bp_id) {
      moved_line = m["body"]["breakpoint"]["line"].get<int>();
    }
  }
  EXPECT_EQ(moved_line, 4);
  dbg::g_session.outq.clear();

  // Part B: replace_program() swaps child->prog to base->prog; freeing child's old prog must
  // mark child's source breakpoint unverified rather than mistaking base for child.
  const char* rp_base = "data/dbgtest_rp_base.lpc";
  const char* rp_child = "data/dbgtest_rp_child.lpc";
  object_t* bob = nullptr;
  object_t* cob = nullptr;
  DEFER {
    for (object_t* o : {cob, bob}) {
      if (o && !(o->flags & O_DESTRUCTED)) {
        error_context_t econ{};
        save_context(&econ);
        try {
          destruct_object(o);
        } catch (...) {
          restore_context(&econ);
        }
        pop_context(&econ);
      }
    }
    error_context_t econ{};
    save_context(&econ);
    try {
      remove_destructed_objects();
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    remove_temp_file(rp_child);
    remove_temp_file(rp_base);
  };
  {
    std::ofstream bout(rp_base);
    ASSERT_TRUE(bout.good());
    bout << "int base_fn() { return 7; }\n";
    std::ofstream cout(rp_child);
    ASSERT_TRUE(cout.good());
    cout << "inherit \"/data/dbgtest_rp_base\";\n"
            "int child_only_var;\n"
            "void create() {\n"
            "  replace_program(\"/data/dbgtest_rp_base\");\n"
            "}\n";
  }
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      bob = load_object("/data/dbgtest_rp_base", 1);
      cob = load_object("/data/dbgtest_rp_child", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(bob, nullptr);
  ASSERT_NE(cob, nullptr);

  dbg::djson rpb = dbg::set_breakpoints_request(
      {{"source", {{"path", "/data/dbgtest_rp_child.lpc"}}},
       {"breakpoints", dbg::djson::array({{{"line", 4}}})}});
  ASSERT_EQ(rpb["breakpoints"].size(), 1u);
  EXPECT_TRUE(rpb["breakpoints"][0]["verified"].get<bool>()) << rpb.dump();

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      remove_destructed_objects();
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_STREQ(cob->prog->filename, "data/dbgtest_rp_base.lpc");
  auto& cbps = dbg::g_session.bps["data/dbgtest_rp_child"];
  ASSERT_EQ(cbps.size(), 1u);
  EXPECT_FALSE(cbps[0].verified);
}

TEST_F(DebuggerTest, SetVariableRefusesInflightLvalueAndAllowsForeach) {
  object_t* ob = LoadFixture("int x = 1;\n", "dbgtest_lvalue_foreach", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* slot = fixture_global(ob, "x");
  ASSERT_NE(slot, nullptr);
  ASSERT_EQ(slot->type, T_NUMBER);
  ASSERT_EQ(slot->u.number, 1);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;

  svalue_t* saved_sp = sp;
  DEFER {
    sp = saved_sp;
    dbg::g_session.handles.clear();
  };

  sp = start_of_stack;
  STACK_INC;
  sp->type = T_LVALUE;
  sp->subtype = 0;
  sp->u.lvalue = slot;

  std::string err;
  dbg::djson blocked =
      dbg::set_variable_request({{"variablesReference", href}, {"name", "x"}, {"value", "42"}}, err);
  EXPECT_TRUE(blocked.is_null());
  EXPECT_NE(err.find("lvalue"), std::string::npos);
  EXPECT_EQ(slot->u.number, 1);

  err.clear();
  sp->subtype = LVALUE_FOREACH;
  dbg::djson allowed =
      dbg::set_variable_request({{"variablesReference", href}, {"name", "x"}, {"value", "42"}}, err);
  EXPECT_FALSE(allowed.is_null()) << err;
  EXPECT_EQ(slot->u.number, 42);
}

TEST_F(DebuggerTest, NonLoopbackBindRefusedWithoutPasswordAndAuthTimeoutThrottles) {
  auto& s = dbg::g_session;
  EXPECT_FALSE(dbg::transport_init({0, "0.0.0.0", /*require_loopback=*/true}));
  EXPECT_TRUE(s.listeners.empty());

  int const saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  char* const saved_addr = CONFIG_STR(__RC_DEBUGGER_ADDRESS__);
  char* const saved_pw = CONFIG_STR(__RC_DEBUGGER_PASSWORD__);
  static char nonloop_addr[] = "0.0.0.0";
  static char empty_pw[] = "";
  DEFER {
    if (s.enabled) {
      lpc_debugger_shutdown();
    }
    CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
    CONFIG_STR(__RC_DEBUGGER_ADDRESS__) = saved_addr;
    CONFIG_STR(__RC_DEBUGGER_PASSWORD__) = saved_pw;
  };
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 47119;
  CONFIG_STR(__RC_DEBUGGER_ADDRESS__) = nonloop_addr;
  CONFIG_STR(__RC_DEBUGGER_PASSWORD__) = empty_pw;
  lpc_debugger_init();
  EXPECT_FALSE(s.enabled);

  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
  DEFER {
    if (s.client) {
      bufferevent_free(static_cast<struct bufferevent*>(s.client));
      s.client = nullptr;
    }
    for (evutil_socket_t fd : pair) {
      if (fd != -1) {
        evutil_closesocket(fd);
      }
    }
    event_base_free(tmp_base);
  };
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[0]), 0);
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[1]), 0);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);
  pair[0] = -1;

  s.client = bev;
  s.conn_state = dbg::ClientConnState::kAuthenticating;
  s.client_addr = "198.51.100.7";
  s.connect_time_ms = dbg::monotonic_ms() - (dbg::kAuthTimeoutSecs + 2) * 1000LL;
  dbg::debugger_tick();
  EXPECT_EQ(s.client, nullptr);
  EXPECT_EQ(s.bad_token_by_ip.count("198.51.100.7"), 1u);

  s.client_addr = "198.51.100.8";
  s.conn_state = dbg::ClientConnState::kAuthenticating;
  s.pre_auth_msgs = dbg::kMaxPreAuthMsgs;
  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"threads"})");
  EXPECT_EQ(s.bad_token_by_ip.count("198.51.100.8"), 1u);
}

TEST_F(DebuggerTest, FileListPaginatesAndReadMudlibFileWorks) {
  dbg::djson full = dbg::build_file_list("/single");
  ASSERT_FALSE(full.contains("error")) << full.dump();
  ASSERT_TRUE(full.contains("files"));
  int const total = full["total"].get<int>();
  EXPECT_GE(total, 3);
  EXPECT_EQ(static_cast<int>(full["files"].size()), total);
  EXPECT_FALSE(full["truncated"].get<bool>());

  dbg::djson page = dbg::build_file_list("/single", 1, 2);
  ASSERT_FALSE(page.contains("error")) << page.dump();
  EXPECT_EQ(page["total"].get<int>(), total);
  ASSERT_EQ(page["files"].size(), 2u);
  EXPECT_EQ(page["files"][0], full["files"][1]);
  EXPECT_EQ(page["files"][1], full["files"][2]);

  std::string content, err;
  EXPECT_TRUE(dbg::read_mudlib_file("/single/master.lpc", content, err)) << err;
  EXPECT_NE(content.find("valid_debugger"), std::string::npos);
  EXPECT_FALSE(dbg::read_mudlib_file("/single", content, err));
}

TEST_F(DebuggerTest, CleanDisconnectDoesNotThrottleWhileUnauthCloseDoes) {
  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  struct bufferevent* bev1 = nullptr;
  struct bufferevent* bev2 = nullptr;
  evutil_socket_t p1[2] = {-1, -1};
  evutil_socket_t p2[2] = {-1, -1};
  DEFER {
    s.client = nullptr;
    if (bev1) {
      bufferevent_free(bev1);
    }
    if (bev2) {
      bufferevent_free(bev2);
    }
    for (evutil_socket_t fd : {p1[0], p1[1], p2[0], p2[1]}) {
      if (fd != -1) {
        evutil_closesocket(fd);
      }
    }
    event_base_free(tmp_base);
  };

#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, p1), 0);
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, p2), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, p1), 0);
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, p2), 0);
#endif
  ASSERT_EQ(evutil_make_socket_nonblocking(p1[0]), 0);
  ASSERT_EQ(evutil_make_socket_nonblocking(p2[0]), 0);
  bev1 = bufferevent_socket_new(tmp_base, p1[0], BEV_OPT_CLOSE_ON_FREE);
  if (bev1) p1[0] = -1;
  bev2 = bufferevent_socket_new(tmp_base, p2[0], BEV_OPT_CLOSE_ON_FREE);
  if (bev2) p2[0] = -1;
  ASSERT_NE(bev1, nullptr);
  ASSERT_NE(bev2, nullptr);

  // Clean authenticated disconnect: must NOT add peer to bad_token_by_ip.
  dbg::on_client_established(bev1, "198.51.100.11");
  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"attach","arguments":{}})");
  ASSERT_TRUE(s.is_attached());
  ASSERT_TRUE(s.was_authed_session);

  dbg::dispatch_message(R"({"type":"request","seq":2,"command":"disconnect"})");
  EXPECT_FALSE(s.is_attached());
  EXPECT_TRUE(s.is_closing());
  EXPECT_TRUE(s.was_authed_session);
  if (s.client == bev1) {
    dbg::on_client_closed(bev1);
  } else {
    bev1 = nullptr;
  }
  EXPECT_EQ(s.bad_token_by_ip.count("198.51.100.11"), 0u);
  EXPECT_TRUE(s.client_addr.empty());

  // Unauthenticated close: MUST record peer IP for bad-token throttling.
  dbg::on_client_established(bev2, "198.51.100.12");
  dbg::on_client_closed(bev2);
  EXPECT_EQ(s.bad_token_by_ip.count("198.51.100.12"), 1u);
  EXPECT_TRUE(s.client_addr.empty());
}

TEST_F(DebuggerTest, HeaderAndPrimaryHotReloadEdgeCases) {
  auto load_p = [](const char* vpath) -> object_t* {
    object_t* ob = nullptr;
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object(vpath, 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    return ob;
  };
  auto recomp_p = [](object_t* ob) {
    error_context_t econ{};
    save_context(&econ);
    try {
      recompile_object(ob);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "recompile_object failed";
    }
    pop_context(&econ);
  };
  auto destr_p = [](object_t* ob, bool sweep) {
    if (!ob || (ob->flags & O_DESTRUCTED)) {
      return;
    }
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(ob);
      if (sweep) {
        remove_destructed_objects();
      }
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  };

  auto& s = dbg::g_session;

  // (a) #ifdef MODE_A vs #else header: recompiling #else object must NOT bind wrong branch.
  {
    const char* hfile = "data/dbgtest_hr_ifdef.h";
    const char* cfile = "data/dbgtest_hr_ifdef_c.lpc";
    const char* afile = "data/dbgtest_hr_ifdef_a.lpc";
    object_t* ob_c = nullptr;
    object_t* ob_a = nullptr;
    DEFER {
      destr_p(ob_a, false);
      destr_p(ob_c, true);
      remove_temp_file(hfile);
      remove_temp_file(cfile);
      remove_temp_file(afile);
      dbg::breakpoints_clear_all();
    };
    {
      std::ofstream hout(hfile);
      hout << "#ifdef MODE_A\nint mode_fn() { return 1; }\n#else\nint mode_fn() { return 2; }\n#endif\n";
      std::ofstream cout(cfile);
      cout << "#define MODE_A\n#include \"/data/dbgtest_hr_ifdef.h\"\n";
      std::ofstream aout(afile);
      aout << "#include \"/data/dbgtest_hr_ifdef.h\"\nint dummy() { return mode_fn(); }\n";
    }
    ob_c = load_p("/data/dbgtest_hr_ifdef_c");
    ob_a = load_p("/data/dbgtest_hr_ifdef_a");
    ASSERT_NE(ob_c, nullptr);
    ASSERT_NE(ob_a, nullptr);

    dbg::djson res = dbg::set_breakpoints_request(
        {{"source", {{"path", "/data/dbgtest_hr_ifdef.h"}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
    ASSERT_TRUE(res["breakpoints"][0]["verified"].get<bool>()) << res.dump();
    EXPECT_EQ(s.bps["data/dbgtest_hr_ifdef.h"][0].bound_count, 1);

    {
      std::ofstream aout(afile);
      aout << "#include \"/data/dbgtest_hr_ifdef.h\"\nint dummy() { return mode_fn() + 1; }\n";
    }
    recomp_p(ob_a);
    EXPECT_EQ(s.bp_by_prog.count(ob_a->prog), 0u);
    auto& hbp = s.bps["data/dbgtest_hr_ifdef.h"][0];
    EXPECT_EQ(hbp.bound_count, 1);
    EXPECT_EQ(hbp.actual_line, 2);
    EXPECT_FALSE(hbp.rebind_on_free);
  }

  // (b) Mixed UP + DOWN header breakpoint moves during recompile_object().
  {
    const char* hfile = "data/dbgtest_hr_mix.h";
    const char* lfile = "data/dbgtest_hr_mix_host.lpc";
    object_t* host = nullptr;
    DEFER {
      destr_p(host, true);
      remove_temp_file(hfile);
      remove_temp_file(lfile);
      s.conn_state = dbg::ClientConnState::kDisconnected;
      s.outq.clear();
      dbg::breakpoints_clear_all();
    };
    {
      std::ofstream hout(hfile);
      hout << "// L1\n"
              "// L2\n"
              "int up_fn() { return 10; }\n"
              "// L4\n"
              "int down_fn() { return 20; }\n";
      std::ofstream lout(lfile);
      lout << "#include \"/data/dbgtest_hr_mix.h\"\nint g = down_fn();\n";
    }
    host = load_p("/data/dbgtest_hr_mix_host");
    ASSERT_NE(host, nullptr);

    dbg::djson res = dbg::set_breakpoints_request(
        {{"source", {{"path", "/data/dbgtest_hr_mix.h"}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}}, {{"line", 5}}})}});
    ASSERT_EQ(res["breakpoints"].size(), 2u);
    ASSERT_TRUE(res["breakpoints"][0]["verified"].get<bool>());
    ASSERT_TRUE(res["breakpoints"][1]["verified"].get<bool>());
    int const id_up = res["breakpoints"][0]["id"].get<int>();
    int const id_dn = res["breakpoints"][1]["id"].get<int>();

    {
      std::ofstream hout(hfile);
      hout << "// L1\n"
              "int up_fn() { return 10; }\n"
              "// L3\n"
              "// L4\n"
              "// L5\n"
              "// L6\n"
              "int down_fn() { return 20; }\n";
    }
    s.conn_state = dbg::ClientConnState::kAttached;
    s.outq.clear();
    recomp_p(host);

    auto& bps = s.bps["data/dbgtest_hr_mix.h"];
    ASSERT_EQ(bps.size(), 2u);
    EXPECT_EQ(bps[0].actual_line, 2);
    EXPECT_EQ(bps[1].actual_line, 7);
    EXPECT_FALSE(bps[0].rebind_on_free);
    EXPECT_FALSE(bps[1].rebind_on_free);
    EXPECT_EQ(s.bp_by_prog.count(host->prog), 1u);

    int saw_up = 0;
    int saw_dn = 0;
    for (const auto& text : s.outq) {
      dbg::djson m = dbg::djson::parse(text, nullptr, false);
      if (m.is_object() && m.value("event", "") == "breakpoint") {
        int const bid = m["body"]["breakpoint"]["id"].get<int>();
        if (bid == id_up) {
          saw_up = m["body"]["breakpoint"]["line"].get<int>();
        } else if (bid == id_dn) {
          saw_dn = m["body"]["breakpoint"]["line"].get<int>();
        }
      }
    }
    EXPECT_EQ(saw_up, 2);
    EXPECT_EQ(saw_dn, 7);
  }

  // (c) destruct(old); load_object(path); before remove_destructed_objects() with moved-down header.
  {
    const char* hfile = "data/dbgtest_hr_dl.h";
    const char* lfile = "data/dbgtest_hr_dl_host.lpc";
    object_t* ob_old = nullptr;
    object_t* ob_new = nullptr;
    DEFER {
      destr_p(ob_old, false);
      destr_p(ob_new, true);
      remove_temp_file(hfile);
      remove_temp_file(lfile);
      dbg::breakpoints_clear_all();
    };
    {
      std::ofstream hout(hfile);
      hout << "int dl_fn() {\n  return 1;\n}\n";
      std::ofstream lout(lfile);
      lout << "#include \"/data/dbgtest_hr_dl.h\"\nint g = dl_fn();\n";
    }
    ob_old = load_p("/data/dbgtest_hr_dl_host");
    ASSERT_NE(ob_old, nullptr);

    dbg::djson res = dbg::set_breakpoints_request(
        {{"source", {{"path", "/data/dbgtest_hr_dl.h"}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}}})}});
    ASSERT_TRUE(res["breakpoints"][0]["verified"].get<bool>());

    {
      std::ofstream hout(hfile);
      hout << "\n\nint dl_fn() {\n  return 1;\n}\n";
    }
    destr_p(ob_old, /*sweep=*/false);
    ob_new = load_p("/data/dbgtest_hr_dl_host");
    ASSERT_NE(ob_new, nullptr);

    auto& hbps = s.bps["data/dbgtest_hr_dl.h"];
    ASSERT_EQ(hbps.size(), 1u);
    EXPECT_TRUE(hbps[0].verified);
    EXPECT_EQ(hbps[0].actual_line, 4);
    EXPECT_EQ(s.bp_by_prog.count(ob_new->prog), 1u);
  }

  // (d) Multi-generation primary hot reload: v1 (line 4) freed on v2 (shortened, no code >= 4)
  // while child still pins v0 (line 6) -> actual_line must update to 6.
  {
    const char* bfile = "data/dbgtest_hr_pg_base.lpc";
    const char* cfile = "data/dbgtest_hr_pg_child.lpc";
    object_t* bob = nullptr;
    object_t* cob = nullptr;
    DEFER {
      destr_p(cob, false);
      destr_p(bob, true);
      remove_temp_file(cfile);
      remove_temp_file(bfile);
      s.conn_state = dbg::ClientConnState::kDisconnected;
      s.outq.clear();
      dbg::breakpoints_clear_all();
    };
    {
      std::ofstream bout(bfile);
      bout << "\n\n\n\nint base_fn() {\n  return 6;\n}\n";  // return 6 at line 6
      std::ofstream cout(cfile);
      cout << "inherit \"/data/dbgtest_hr_pg_base\";\nint via() { return base_fn(); }\n";
    }
    bob = load_p("/data/dbgtest_hr_pg_base");
    cob = load_p("/data/dbgtest_hr_pg_child");
    ASSERT_NE(bob, nullptr);
    ASSERT_NE(cob, nullptr);

    {
      std::ofstream bout(bfile);
      bout << "\n\nint base_fn() {\n  return 4;\n}\n";  // v1: return 4 at line 4
    }
    recomp_p(bob);

    dbg::djson res = dbg::set_breakpoints_request(
        {{"source", {{"path", "/data/dbgtest_hr_pg_base"}}},
         {"breakpoints", dbg::djson::array({{{"line", 4}}})}});
    ASSERT_TRUE(res["breakpoints"][0]["verified"].get<bool>());
    int const bp_id = res["breakpoints"][0]["id"].get<int>();
    auto& bps = s.bps["data/dbgtest_hr_pg_base"];
    ASSERT_EQ(bps.size(), 1u);
    EXPECT_EQ(bps[0].actual_line, 4);
    EXPECT_EQ(bps[0].bound_count, 2);

    {
      std::ofstream bout(bfile);
      bout << "int only_var;\n";  // v2: 1 line, no code >= 4
    }
    s.conn_state = dbg::ClientConnState::kAttached;
    s.outq.clear();
    recomp_p(bob);

    EXPECT_TRUE(bps[0].verified);
    EXPECT_EQ(bps[0].bound_count, 1);
    EXPECT_EQ(bps[0].actual_line, 6);
    int moved_to = 0;
    for (const auto& text : s.outq) {
      dbg::djson m = dbg::djson::parse(text, nullptr, false);
      if (m.is_object() && m.value("event", "") == "breakpoint" &&
          m["body"]["breakpoint"]["id"] == bp_id) {
        moved_to = m["body"]["breakpoint"]["line"].get<int>();
      }
    }
    EXPECT_EQ(moved_to, 6);
  }
}

TEST_F(DebuggerTest, SafeEvaluatorPrecedenceOperatorsAndLiterals) {
  std::string err;
  auto eval_ok = [&](const char* expr) -> dbg::EvalValue {
    dbg::EvalValue v;
    EXPECT_TRUE(dbg::eval_expr_text(expr, nullptr, v, err)) << "expr: " << expr << " err: " << err;
    return v;
  };
  auto eval_fail = [&](const char* expr) {
    dbg::EvalValue v;
    EXPECT_FALSE(dbg::eval_expr_text(expr, nullptr, v, err)) << "expected failure for: " << expr;
  };

  // Arithmetic, literals (decimal, hex, binary, digit separators '_', unicode escapes, char, float)
  EXPECT_EQ(eval_ok("1 + 2 * 3 - 4 / 2 + 10 % 3 /* c */").sv().u.number, 6);
  EXPECT_EQ(eval_ok("(1 + 2) * 3").sv().u.number, 9);
  EXPECT_EQ(eval_ok("0x1a_00 + 0b101_0 + 010 + 08 + 1_000 + 'A'").sv().u.number,
            0x1a00 + 10 + 10 + 8 + 1000 + 65);
  EXPECT_EQ(eval_ok("'\\n' + '\\x41' + 'é'").sv().u.number, 10 + 65 + 0xe9);
  EXPECT_EQ(eval_ok("\"\\u00e9\" == \"é\" && \"\\uD83D\\uDE00\" == \"\\U0001F600\"").sv().u.number, 1);
  EXPECT_NEAR(eval_ok("1_2.5_0 + 2 * 0.25").sv().u.real, 13.0, 1e-9);

  // Precedence & short-circuiting
  EXPECT_EQ(eval_ok("1 | 2 ^ 3 & 6").sv().u.number, 1 | (2 ^ (3 & 6)));
  EXPECT_EQ(eval_ok("1 + 2 << 1 == 6").sv().u.number, 1);
  EXPECT_EQ(eval_ok("1 < 2 && 3 >= 3").sv().u.number, 1);
  EXPECT_EQ(eval_ok("0 && (1 / 0)").sv().u.number, 0);
  EXPECT_EQ(eval_ok("1 || (1 / 0)").sv().u.number, 1);
  EXPECT_EQ(eval_ok("0 ? (1 / 0) : 42").sv().u.number, 42);
  EXPECT_EQ(eval_ok("0.0 ? 1 : 2").sv().u.number, 2);
  EXPECT_EQ(eval_ok("1 ? 10 : 0 ? 20 : 30").sv().u.number, 10);
  EXPECT_EQ(eval_ok("0 ?? 99").sv().u.number, 0);
  EXPECT_EQ(eval_ok("([ \"a\": 1 ])[\"missing\"] ?? 99").sv().u.number, 99);
  EXPECT_EQ(eval_ok("undefinedp(([ \"a\": 1 ]).missing)").sv().u.number, 1);
  EXPECT_EQ(eval_ok("nullp(([ ])[\"missing\"]) && !nullp(0)").sv().u.number, 1);
  EXPECT_EQ(eval_ok("!0 && (!0.0 == 0) && !!\"\" && !\"x\" == 0").sv().u.number, 1);

  // Casts & string concatenation
  EXPECT_EQ(eval_ok("(int)3.9 + (int)(-2.7)").sv().u.number, 1);
  EXPECT_NEAR(eval_ok("(float)5 / 2").sv().u.real, 2.5, 1e-9);
  {
    dbg::EvalValue v = eval_ok("\"n=\" + (string)42 + \", \" + 1.5");
    ASSERT_EQ(v.sv().type, T_STRING);
    EXPECT_STREQ(v.sv().u.string, "n=42, 1.5");
  }

  // Indexing & slicing (including 1..3 lexer disambiguation & UTF-8 grapheme EGC)
  EXPECT_EQ(eval_ok("({ 10, 20, 30 })[<1]").sv().u.number, 30);
  EXPECT_EQ(eval_ok("sizeof(({ 10, 20, 30, 40 })[1..2])").sv().u.number, 2);
  EXPECT_EQ(eval_ok("({ 10, 20, 30, 40 })[1..2][0]").sv().u.number, 20);
  EXPECT_EQ(eval_ok("({ 10, 20, 30, 40 })[<2..<1][1]").sv().u.number, 40);
  EXPECT_EQ(eval_ok("({ 10, 20, 30 })[..1][1]").sv().u.number, 20);
  EXPECT_EQ(eval_ok("({ 10, 20, 30 })[1..][0]").sv().u.number, 20);
  EXPECT_EQ(eval_ok("\"abcdef\"[1..3] == \"bcd\"").sv().u.number, 1);
  EXPECT_EQ(eval_ok("\"abc\"[<1]").sv().u.number, 'c');
  EXPECT_EQ(eval_ok("\"café\"[3]").sv().u.number, 0xe9);
  EXPECT_EQ(eval_ok("\"café\"[1..3] == \"afé\"").sv().u.number, 1);
  EXPECT_EQ(eval_ok("sizeof(\"café\") == 4 && strlen(\"café\") == 4").sv().u.number, 1);

  // Array set ops & mapping + immutability
  EXPECT_EQ(eval_ok("sizeof(({ 1, 2 }) + ({ 3 }))").sv().u.number, 3);
  EXPECT_EQ(eval_ok("sizeof(({ 1, 2, 3 }) - ({ 2 }))").sv().u.number, 2);
  EXPECT_EQ(eval_ok("(({ 1, 2, 2 }) & ({ 2, 3 }))[0]").sv().u.number, 2);
  EXPECT_EQ(eval_ok("sizeof(({ 1, 1 }) | ({ 1, 2 }))").sv().u.number, 3);
  EXPECT_EQ(eval_ok("(([ \"a\": 1 ]) + ([ \"b\": 2 ])).b").sv().u.number, 2);
  EXPECT_EQ(eval_ok("(([ \"a\": ({ 10, 20 })[0..1] ])).a[1]").sv().u.number, 20);
  EXPECT_EQ(eval_ok("( { 1, 2 } )[1]").sv().u.number, 2);

  // Large 100-element array set ops run O(N+M) within kMaxEvalSteps.
  {
    std::string a = "({ ";
    std::string b = "({ ";
    for (int i = 0; i < 100; i++) {
      if (i > 0) {
        a += ", ";
        b += ", ";
      }
      a += std::to_string(i);
      b += std::to_string(i + 50);
    }
    a += " })";
    b += " })";
    EXPECT_EQ(eval_ok(("sizeof(" + a + " - " + b + ")").c_str()).sv().u.number, 50);
    EXPECT_EQ(eval_ok(("sizeof(" + a + " & " + b + ")").c_str()).sv().u.number, 50);
    EXPECT_EQ(eval_ok(("sizeof(" + a + " | " + b + ")").c_str()).sv().u.number, 150);
  }

  // Near-limit depth succeeds while exceeding kMaxParseDepth fails
  std::string ok_deep(dbg::kMaxParseDepth - 2, '(');
  ok_deep += "7";
  ok_deep.append(dbg::kMaxParseDepth - 2, ')');
  EXPECT_EQ(eval_ok(ok_deep.c_str()).sv().u.number, 7);

  // Long flat chain works without hitting parse nesting depth limit
  std::string flat = "1";
  for (int i = 0; i < 45; i++) flat += " + 1";
  EXPECT_EQ(eval_ok(flat.c_str()).sv().u.number, 46);

  // Safety & adversarial rejections
  eval_fail("");
  eval_fail("1 = 2");
  eval_fail("1 += 2");
  eval_fail("1 ??= 2");
  eval_fail("1 ||= 2");
  eval_fail("1 &&= 2");
  eval_fail("({ 1, \"unterminated");
  eval_fail("1++");
  eval_fail("1 / 0");
  eval_fail("1 % 0");
  eval_fail("(-9223372036854775807 - 1) / -1");
  eval_fail("abs(-9223372036854775807 - 1)");
  eval_fail("1 << 64");
  eval_fail("1 >> -1");
  eval_fail("(int)1e30");
  eval_fail("1.0 / 0.0");
  eval_fail("({ 1, 2 })[<(-9223372036854775807 - 1)]");
  eval_fail("\"abc\"[<(-9223372036854775807 - 1)]");
  eval_fail("\"ab\\x00cd\"");
  eval_fail("\"\\8\"");
  eval_fail("\"\\xff\"");
  eval_fail("unknown_fn(1)");
  eval_fail("({ 1 })[5]");

  std::string deep(dbg::kMaxParseDepth + 2, '(');
  deep += "1";
  deep.append(dbg::kMaxParseDepth + 2, ')');
  eval_fail(deep.c_str());

  std::string long_expr(dbg::kMaxExprBytes + 10, '1');
  eval_fail(long_expr.c_str());
}

TEST_F(DebuggerTest, SafeEvaluatorBuiltinsAndObjectTraversal) {
  const char* pfile = "data/dbgtest_eval_base.lpc";
  DEFER { remove_temp_file(pfile); };
  {
    std::ofstream out(pfile);
    ASSERT_TRUE(out.good());
    out << "int base_fn() { return 1; }\n";
  }
  object_t* ob = LoadFixture(
      "inherit \"/data/dbgtest_eval_base\";\n"
      "int g_x = 12;\n"
      "int *g_arr = ({ 5, 10, 15 });\n"
      "mapping g_map = ([ \"k\": 77, \"n\": 88 ]);\n"
      "buffer g_buf = allocate_buffer(3);\n"
      "int child_fn() { return g_x; }\n"
      "void create() { g_buf[0] = 65; g_buf[1] = 66; g_buf[2] = 67; }\n",
      "dbgtest_eval_builtins", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kRunning;

  dbg::FrameRegs fake_frame;
  fake_frame.ob = ob;
  fake_frame.prog = ob->prog;
  std::string err;

  auto eval_ob = [&](const char* expr) -> dbg::EvalValue {
    dbg::EvalValue v;
    EXPECT_TRUE(dbg::eval_expr_text(expr, &fake_frame, v, err)) << "expr: " << expr << " err: " << err;
    return v;
  };
  auto eval_fail = [&](const char* expr) {
    dbg::EvalValue v;
    EXPECT_FALSE(dbg::eval_expr_text(expr, &fake_frame, v, err)) << "should fail: " << expr;
  };

  EXPECT_EQ(eval_ob("this_object() == find_object(\"/dbgtest_eval_builtins\")").sv().u.number, 1);
  EXPECT_EQ(eval_ob("find_object(\"/definitely_missing_obj\") == 0 && !undefinedp(find_object(\"/definitely_missing_obj\"))").sv().u.number, 1);
  EXPECT_EQ(eval_ob("(find_object(\"/definitely_missing_obj\") ?? 99) == 0").sv().u.number, 1);
  EXPECT_EQ(eval_ob("(\"p=\" + this_object()) == \"p=/dbgtest_eval_builtins\" && (this_object() + \"!\") == \"/dbgtest_eval_builtins!\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("objectp(this_object()) && !clonep(this_object())").sv().u.number, 1);
  EXPECT_EQ(eval_ob("file_name() == \"/dbgtest_eval_builtins\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("base_name() == \"/dbgtest_eval_builtins\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("base_name(\"/std/room#42\") == \"/std/room\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("sizeof(g_arr) == 3 && sizeof(g_map) == 2 && sizeof(g_buf) == 3").sv().u.number, 1);
  EXPECT_EQ(eval_ob("typeof(g_arr) == \"array\" && arrayp(g_arr) && pointerp(g_arr)").sv().u.number, 1);
  EXPECT_EQ(eval_ob("mapp(g_map) && bufferp(g_buf) && intp(g_x) && !nullp(g_x) && !nullp(0)").sv().u.number, 1);
  EXPECT_EQ(eval_ob("g_buf[0] == 65 && g_buf[<1] == 67 && sizeof(g_buf[0..1]) == 2").sv().u.number, 1);
  EXPECT_EQ(eval_ob("sizeof(g_buf + \"D\") == 4 && (g_buf + ({ 68 }))[3] == 68").sv().u.number, 1);
  EXPECT_EQ(eval_ob("sizeof(keys(g_map)) == 2 && sizeof(values(g_map)) == 2").sv().u.number, 1);
  EXPECT_EQ(eval_ob("member_array(10, g_arr) == 1 && member_array('B', \"ABC\") == 1").sv().u.number, 1);
  EXPECT_EQ(eval_ob("member_array(0, ({ 0.0 })) == -1").sv().u.number, 1);
  EXPECT_EQ(eval_ob("sizeof(inherit_list()) == 1 && sizeof(deep_inherit_list()) >= 1").sv().u.number, 1);
  EXPECT_EQ(eval_ob("inherits(\"/data/dbgtest_eval_base\", this_object()) == 1").sv().u.number, 1);
  EXPECT_EQ(eval_ob("function_exists(\"base_fn\", this_object()) == \"/data/dbgtest_eval_base\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("lower_case(\"AbC\") == \"abc\" && upper_case(\"aBc\") == \"ABC\"").sv().u.number, 1);
  EXPECT_EQ(eval_ob("strsrch(\"hello world\", \"world\") == 6 && strsrch(\"ababa\", \"ba\", 1) == 3").sv().u.number, 1);
  EXPECT_EQ(
      eval_ob(
          "strsrch(\"😀abc\", 0) == 4 && strsrch(\"abc\", 0) == 3 && "
          "strsrch(\"abc\", '\\0', 1) == 3 && strsrch(\"café\", '\\0') == 4 && "
          "strsrch(\"a\\r\\nb\", 0) == 3")
          .sv()
          .u.number,
      1);
  EXPECT_EQ(eval_ob("implode(explode(\"a,b,c\", \",\"), \"-\") == \"a-b-c\"").sv().u.number, 1);
  if (CONFIG_INT(__RC_REVERSIBLE_EXPLODE_STRING__)) {
    EXPECT_EQ(eval_ob("sizeof(explode(\"a\", \"a\")) == 2 && sizeof(explode(\"café\", \"\")) == 4").sv().u.number, 1);
  } else {
    EXPECT_EQ(eval_ob("sizeof(explode(\"a\", \"a\")) == 0 && sizeof(explode(\"café\", \"\")) == 4").sv().u.number, 1);
  }
  EXPECT_EQ(eval_ob("to_int(\"42\") == 42 && undefinedp(to_int(\"nope\"))").sv().u.number, 1);
  EXPECT_EQ(eval_ob("to_int(g_buf + ({ 68 }))").sv().u.number, 0x41424344);
  EXPECT_NEAR(eval_ob("to_float(\"2.5\")").sv().u.real, 2.5, 1e-9);
  EXPECT_EQ(eval_ob("abs(-7) == 7 && min(3, 1, 9) == 1 && max(({ 3, 1, 9 })) == 9").sv().u.number, 1);
  EXPECT_EQ(eval_ob("min(({ 9, 2, 7 }), 1) == 1 && max(({ 2, 9, 7 }), 1) == 1").sv().u.number, 1);
  EXPECT_EQ(eval_ob("arrayp(objects()) && sizeof(objects()) > 0 && arrayp(users())").sv().u.number, 1);
  EXPECT_EQ(eval_ob("arrayp(all_inventory()) && arrayp(deep_inventory()) && arrayp(deep_inventory(({ this_object() })))").sv().u.number, 1);
  EXPECT_EQ(eval_ob("!environment() && !first_inventory() && !first_inventory(\"/dbgtest_eval_builtins\")").sv().u.number, 1);
  EXPECT_EQ(eval_ob("!next_inventory() && !next_inventory(this_object())").sv().u.number, 1);
  EXPECT_EQ(eval_ob("!interactive(this_object()) && !living() && !living(this_object())").sv().u.number, 1);
  EXPECT_EQ(eval_ob("!this_player(1) && !this_player(0)").sv().u.number, 1);
  EXPECT_EQ(eval_ob("!previous_object() && !previous_object(-2) && arrayp(previous_object(-1))").sv().u.number, 1);
  EXPECT_EQ(eval_ob("query_ip_number(this_object()) == 0").sv().u.number, 1);

  // Calling arbitrary LPC functions must be rejected at parse time
  eval_fail("child_fn()");
  eval_fail("this_object()->child_fn()");
  eval_fail("g_x = 99");
}

TEST_F(DebuggerTest, ConditionalBreakpointsAndLogpointsWorkSafely) {
  object_t* ob = LoadFixture(
      "int g_seen = 0;\n"
      "int hit_me(int x) {\n"
      "  int y = x * 2;\n"
      "  g_seen = y;\n"
      "  return y;\n"
      "}\n",
      "dbgtest_cond_log_bp", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  // Invalid condition & logMessage must be rejected as verified: false and never bind.
  dbg::djson bad_bp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_cond_log_bp.lpc"}}},
       {"breakpoints",
        dbg::djson::array({{{"line", 4}, {"condition", "x =="}},
                           {{"line", 4}, {"logMessage", "unclosed {x"}},
                           {{"line", 4}, {"logMessage", "bad } brace"}}})}});
  ASSERT_EQ(bad_bp["breakpoints"].size(), 3u);
  for (const auto& b : bad_bp["breakpoints"]) {
    EXPECT_FALSE(b["verified"].get<bool>()) << b.dump();
    EXPECT_TRUE(b.contains("message")) << b.dump();
  }
  EXPECT_TRUE(s.bp_addrs.empty());

  dbg::djson bad_fbp = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "hit_me"}, {"condition", "x = 1"}}})}});
  ASSERT_EQ(bad_fbp["breakpoints"].size(), 1u);
  EXPECT_FALSE(bad_fbp["breakpoints"][0]["verified"].get<bool>());
  EXPECT_TRUE(s.bp_addrs.empty());

  // Logpoint parser handles {{ }}, trailing spaces before }, and ({...}) literals.
  std::vector<dbg::LogPart> parts;
  std::string perr;
  ASSERT_TRUE(dbg::parse_log_message("{{val}}={ 1 + 2 } arr={ ({ 10, 20 })[1] } str={ \"a}b\" }",
                                     parts, perr))
      << perr;
  EXPECT_EQ(dbg::format_log_message(parts, nullptr), "{val}=3 arr=20 str=a}b");

  // Condition evaluation gates hit_count and logpoints emit log without stopping.
  dbg::djson good_bp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_cond_log_bp.lpc"}}},
       {"breakpoints",
        dbg::djson::array({{{"line", 4},
                            {"condition", "g_seen == 999"},
                            {"hitCondition", ">= 1"}},
                           {{"line", 4},
                            {"condition", "g_seen == 0"},
                            {"hitCondition", "== 2"}},
                           {{"line", 4}, {"logMessage", "seen={ g_seen }, next={ g_seen + 1 }"}}})}});
  ASSERT_EQ(good_bp["breakpoints"].size(), 3u);
  for (const auto& b : good_bp["breakpoints"]) {
    EXPECT_TRUE(b["verified"].get<bool>()) << b.dump();
  }
  int const false_id = good_bp["breakpoints"][0]["id"].get<int>();
  int const cond_hit_id = good_bp["breakpoints"][1]["id"].get<int>();
  int const log_id = good_bp["breakpoints"][2]["id"].get<int>();

  dbg::FrameRegs f;
  f.ob = ob;
  f.prog = ob->prog;
  std::string log_out;
  std::string err_out;

  EXPECT_EQ(dbg::evaluate_breakpoint_hit(false_id, &f, &log_out, &err_out),
            dbg::BpHitAction::kSkip);
  ASSERT_NE(s.bp_by_id[false_id], nullptr);
  EXPECT_EQ(s.bp_by_id[false_id]->hit_count, 0) << "false condition must not bump hit_count";

  EXPECT_EQ(dbg::evaluate_breakpoint_hit(cond_hit_id, &f, &log_out, &err_out),
            dbg::BpHitAction::kSkip);
  ASSERT_NE(s.bp_by_id[cond_hit_id], nullptr);
  EXPECT_EQ(s.bp_by_id[cond_hit_id]->hit_count, 1);
  EXPECT_EQ(dbg::evaluate_breakpoint_hit(cond_hit_id, &f, &log_out, &err_out),
            dbg::BpHitAction::kStop);
  ASSERT_NE(s.bp_by_id[cond_hit_id], nullptr);
  EXPECT_EQ(s.bp_by_id[cond_hit_id]->hit_count, 2);

  EXPECT_EQ(dbg::evaluate_breakpoint_hit(log_id, &f, &log_out, &err_out), dbg::BpHitAction::kLog);
  EXPECT_EQ(log_out, "seen=0, next=1");

  // Runtime condition error pauses (kStop) and throttles error output after kMaxBpErrorLogs.
  dbg::djson err_bp = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_cond_log_bp.lpc"}}},
       {"breakpoints", dbg::djson::array({{{"line", 4}, {"condition", "1 / 0"}}})}});
  ASSERT_EQ(err_bp["breakpoints"].size(), 1u);
  int const err_id = err_bp["breakpoints"][0]["id"].get<int>();
  for (int attempt = 0; attempt < dbg::kMaxBpErrorLogs + 2; attempt++) {
    EXPECT_EQ(dbg::evaluate_breakpoint_hit(err_id, &f, &log_out, &err_out), dbg::BpHitAction::kStop);
    if (attempt < dbg::kMaxBpErrorLogs) {
      EXPECT_NE(err_out.find("division by zero"), std::string::npos);
    } else {
      EXPECT_TRUE(err_out.empty());
    }
  }
}

TEST_F(DebuggerTest, EvalTempsArePinnedAndCleanedUpAndCappedSafely) {
  object_t* ob = LoadFixture(
      "mapping g_m = ([ \"a\": 1, \"b\": 2 ]);\n",
      "dbgtest_eval_temps_pin", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.run_state = dbg::RunState::kStopped;
  DEFER { dbg::clear_eval_temps(); s.handles.clear(); s.handle_dedup.clear(); s.run_state = dbg::RunState::kRunning; };

  std::string err;
  dbg::djson ev = dbg::evaluate_request(
      {{"expression", "find_object(\"/dbgtest_eval_temps_pin\")->g_m + ([ \"c\": 3 ])"},
       {"context", "repl"}},
      err, /*allow_frame=*/false);
  // While allow_frame=false (or stopped=false), handles must NOT be created.
  EXPECT_FALSE(ev.is_null()) << err;
  EXPECT_EQ(ev["variablesReference"].get<int>(), 0);
  EXPECT_TRUE(s.eval_temps.empty());

  // When allow_frame=true and stopped=true with an empty stack, global expr pins temporary.
  dbg::djson ev_pin = dbg::evaluate_request(
      {{"expression", "find_object(\"/dbgtest_eval_temps_pin\")->g_m + ([ \"c\": 3 ])"},
       {"context", "repl"}},
      err, /*allow_frame=*/true);
  ASSERT_FALSE(ev_pin.is_null()) << err;
  int const vref = ev_pin["variablesReference"].get<int>();
  ASSERT_GT(vref, 0);
  ASSERT_EQ(s.eval_temps.size(), 1u);
  EXPECT_GT(s.eval_temp_bytes, 0u);

  dbg::djson vars = dbg::build_variables(vref, 0, 10);
  EXPECT_EQ(vars["variables"].size(), 3u);

  // When eval_temp_bytes would exceed kMaxEvalTempBytes, compound results return variablesReference=0.
  size_t const saved_temp_bytes = s.eval_temp_bytes;
  s.eval_temp_bytes = dbg::kMaxEvalTempBytes - 4;
  dbg::djson ev_byte_capped = dbg::evaluate_request(
      {{"expression", "({ 1, 2, 3, 4 })"}, {"context", "repl"}}, err, /*allow_frame=*/true);
  ASSERT_FALSE(ev_byte_capped.is_null()) << err;
  EXPECT_EQ(ev_byte_capped["variablesReference"].get<int>(), 0);
  s.eval_temp_bytes = saved_temp_bytes;

  // When eval_temps is already at cap, new compound results return variablesReference=0 safely.
  while (s.eval_temps.size() < dbg::kMaxEvalTemps) {
    svalue_t dummy = const0;
    s.eval_temps.push_back(dummy);
  }
  dbg::djson ev_capped = dbg::evaluate_request(
      {{"expression", "({ 1, 2, 3 })"}, {"context", "repl"}}, err, /*allow_frame=*/true);
  ASSERT_FALSE(ev_capped.is_null()) << err;
  EXPECT_EQ(ev_capped["variablesReference"].get<int>(), 0);

  dbg::clear_eval_temps();
  EXPECT_TRUE(s.eval_temps.empty());
  EXPECT_TRUE(s.eval_temp_ptrs.empty());
  EXPECT_EQ(s.eval_temp_bytes, 0u);
}

TEST_F(DebuggerTest, ReboundFunctionalAndStaleCoroutineGlobalsAreSafe) {
  object_t* ob_a = LoadFixture("int g_a = 11;\n", "dbgtest_rebound_a", /*callcreate=*/true);
  object_t* ob_b = LoadFixture("int g_b = 22;\n", "dbgtest_rebound_b", /*callcreate=*/true);
  ASSERT_NE(ob_a, nullptr);
  ASSERT_NE(ob_b, nullptr);

  std::string err;
  EXPECT_NE(dbg::resolve_global_var(ob_a, "g_a", err, ob_a->prog, 0), nullptr) << err;
  EXPECT_EQ(dbg::resolve_global_var(ob_b, "g_a", err, ob_a->prog, 0), nullptr);
  EXPECT_FALSE(err.empty());

  int const saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  DEFER { CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port; };

  const char* coro_file = "data/dbgtest_coro_reload.lpc";
  DEFER { remove_temp_file(coro_file); };
  {
    std::ofstream out(coro_file);
    ASSERT_TRUE(out.good());
    out << "promise g_gate;\n"
           "int g_val = 42;\n"
           "void create() { g_gate = promise_create(); }\n"
           "async void parked_fn(int x) {\n"
           "  int loc = x + 10;\n"
           "  if (!loc) return;\n"
           "  await g_gate;\n"
           "}\n";
  }

  object_t* ob_c = nullptr;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      ob_c = load_object("/data/dbgtest_coro_reload", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(ob_c, nullptr);

  object_t* caller = LoadFixture(
      "void trigger(object t) { t->parked_fn(5); }\n",
      "dbgtest_coro_caller", /*callcreate=*/true);
  ASSERT_NE(caller, nullptr);

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call(ob_c).apply("trigger", caller, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "trigger failed";
    }
    pop_context(&econ);
  }

  dbg::djson threads = dbg::build_threads();
  int coro_tid = -1;
  for (const auto& t : threads["threads"]) {
    if (t["name"].get<std::string>().find("parked_fn") != std::string::npos) {
      coro_tid = t["id"].get<int>();
      break;
    }
  }
  ASSERT_GT(coro_tid, 1) << threads.dump();
  int const frame_id = dbg::kCoroFrameBase + coro_tid;

  dbg::FrameRegs live{};
  ASSERT_TRUE(dbg::get_frame_regs(frame_id, live));
  EXPECT_EQ(live.ob, ob_c);
  EXPECT_EQ(live.prev_ob, caller);
  EXPECT_TRUE(live.is_coro);

  auto eval_coro = [&](const std::string& expr, std::string& e) {
    return dbg::evaluate_request({{"frameId", frame_id}, {"context", "watch"}, {"expression", expr}}, e);
  };
  EXPECT_EQ(eval_coro("loc", err)["result"].get<std::string>(), "15");
  EXPECT_EQ(eval_coro("g_val", err)["result"].get<std::string>(), "42");
  EXPECT_EQ(eval_coro("previous_object() == find_object(\"/dbgtest_coro_caller\")", err)["result"]
                .get<std::string>(),
            "1");

  {
    std::ofstream out(coro_file);
    ASSERT_TRUE(out.good());
    out << "int g_extra = 99;\n"
           "promise g_gate;\n"
           "int g_val = 42;\n"
           "void create() { g_gate = promise_create(); }\n"
           "async void parked_fn(int x) {\n"
           "  int loc = x + 10;\n"
           "  if (!loc) return;\n"
           "  await g_gate;\n"
           "}\n";
  }
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      recompile_object(ob_c);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "recompile_object threw";
    }
    pop_context(&econ);
  }

  dbg::FrameRegs stale{};
  ASSERT_TRUE(dbg::get_frame_regs(frame_id, stale));
  EXPECT_EQ(stale.ob, nullptr);
  EXPECT_EQ(stale.prev_ob, nullptr);
  EXPECT_TRUE(stale.is_coro);

  EXPECT_EQ(eval_coro("loc", err)["result"].get<std::string>(), "15");
  EXPECT_TRUE(eval_coro("g_val", err).is_null());
  EXPECT_EQ(eval_coro("previous_object()", err)["result"].get<std::string>(), "0");
}

TEST_F(DebuggerTest, SafeEvaluatorBoundsAllocAndTraversalCaps) {
  object_t* ob = LoadFixture(
      "string g_big = implode(allocate(70000, \"A\"), \"\");\n",
      "dbgtest_eval_bounds", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  object_t* root = LoadFixture("", "dbgtest_inv_root", /*callcreate=*/true);
  object_t* ch_b = LoadFixture("void create() { move_object(find_object(\"/dbgtest_inv_root\")); }\n",
                               "dbgtest_inv_b", /*callcreate=*/true);
  object_t* ch_a = LoadFixture("void create() { move_object(find_object(\"/dbgtest_inv_root\")); }\n",
                               "dbgtest_inv_a", /*callcreate=*/true);
  object_t* ch_a1 = LoadFixture("void create() { move_object(find_object(\"/dbgtest_inv_a\")); }\n",
                                "dbgtest_inv_a1", /*callcreate=*/true);
  object_t* ch_b1 = LoadFixture("void create() { move_object(find_object(\"/dbgtest_inv_b\")); }\n",
                                "dbgtest_inv_b1", /*callcreate=*/true);
  ASSERT_NE(root, nullptr);
  ASSERT_NE(ch_a, nullptr);
  ASSERT_NE(ch_a1, nullptr);
  ASSERT_NE(ch_b, nullptr);
  ASSERT_NE(ch_b1, nullptr);

  dbg::FrameRegs frame;
  frame.ob = ob;
  frame.prog = ob->prog;
  std::string err;

  auto eval_ok = [&](const char* expr) -> dbg::EvalValue {
    dbg::EvalValue v;
    EXPECT_TRUE(dbg::eval_expr_text(expr, &frame, v, err)) << "expr: " << expr << " err: " << err;
    return v;
  };
  auto eval_fail = [&](const char* expr) {
    dbg::EvalValue v;
    EXPECT_FALSE(dbg::eval_expr_text(expr, &frame, v, err)) << "should fail: " << expr;
  };

  eval_fail("lower_case(g_big)");
  eval_fail("upper_case(g_big)");
  eval_fail("g_big + g_big + g_big + g_big + g_big + g_big + g_big + g_big + g_big");

  // Pre-order DFS: [a, a1, b, b1] (LPC array `==` compares pointer identity, so verify elements)
  auto expect_str_array = [&](const char* expr, std::initializer_list<const char*> want) {
    dbg::EvalValue v = eval_ok(expr);
    ASSERT_EQ(v.sv().type, T_ARRAY) << expr;
    array_t* arr = v.sv().u.arr;
    ASSERT_EQ(arr->size, static_cast<int>(want.size())) << expr;
    int i = 0;
    for (const char* s : want) {
      ASSERT_EQ(arr->item[i].type, T_STRING) << expr << "[" << i << "]";
      EXPECT_STREQ(arr->item[i].u.string, s) << expr << "[" << i << "]";
      i++;
    }
  };
  {
    dbg::EvalValue v = eval_ok("deep_inventory(find_object(\"/dbgtest_inv_root\"))");
    ASSERT_EQ(v.sv().type, T_ARRAY);
    ASSERT_EQ(v.sv().u.arr->size, 4);
    EXPECT_EQ(v.sv().u.arr->item[0].u.ob, ch_a);
    EXPECT_EQ(v.sv().u.arr->item[1].u.ob, ch_a1);
    EXPECT_EQ(v.sv().u.arr->item[2].u.ob, ch_b);
    EXPECT_EQ(v.sv().u.arr->item[3].u.ob, ch_b1);
  }
  {
    dbg::EvalValue v = eval_ok(
        "deep_inventory(({ find_object(\"/dbgtest_inv_a\"), find_object(\"/dbgtest_inv_b\") }))");
    ASSERT_EQ(v.sv().type, T_ARRAY);
    ASSERT_EQ(v.sv().u.arr->size, 4);
    EXPECT_EQ(v.sv().u.arr->item[0].u.ob, ch_a);
    EXPECT_EQ(v.sv().u.arr->item[1].u.ob, ch_a1);
    EXPECT_EQ(v.sv().u.arr->item[2].u.ob, ch_b);
    EXPECT_EQ(v.sv().u.arr->item[3].u.ob, ch_b1);
  }
  {
    dbg::EvalValue v = eval_ok("deep_inventory(({ find_object(\"/dbgtest_inv_a1\") }))");
    ASSERT_EQ(v.sv().type, T_ARRAY);
    ASSERT_EQ(v.sv().u.arr->size, 1);
    EXPECT_EQ(v.sv().u.arr->item[0].u.ob, ch_a1);
  }

  // explode modes including empty delimiter, non-reversible trailing sep, and SANE_EXPLODE_STRING
  expect_str_array("explode(\"abc\", \"\")", {"a", "b", "c"});
  if (!CONFIG_INT(__RC_REVERSIBLE_EXPLODE_STRING__)) {
    expect_str_array("explode(\"a:b:\", \":\")", {"a", "b"});
    expect_str_array("explode(\":a:\", \":\")", {"a"});
    if (CONFIG_INT(__RC_SANE_EXPLODE_STRING__)) {
      expect_str_array("explode(\"::a::\", \":\")", {"", "a", ""});
    } else {
      expect_str_array("explode(\"::a::\", \":\")", {"a", ""});
    }
  }

  // format_log_message caps output at kMaxFormattedBytes (4096) and stops evaluating further parts.
  std::vector<dbg::LogPart> parts;
  std::string tmpl;
  for (int i = 0; i < 20; ++i) {
    tmpl += "{g_big} ";
  }
  tmpl += "TAIL_MARKER";
  ASSERT_TRUE(dbg::parse_log_message(tmpl, parts, err)) << err;
  std::string formatted = dbg::format_log_message(parts, &frame);
  EXPECT_LE(formatted.size(), 4096u);
  EXPECT_GT(formatted.size(), 512u);
  EXPECT_EQ(formatted.find("TAIL_MARKER"), std::string::npos);
}

TEST_F(DebuggerTest, Round2EvalEdgeCasesAndPrecisionAndMemory) {
  object_t* dead_child = LoadFixture(
      "function make_fn() { return (: 1 + 1 :); }\n",
      "dbgtest_r2_dead_child", /*callcreate=*/true);
  ASSERT_NE(dead_child, nullptr);

  object_t* ob = LoadFixture(
      "int helper() { return 7; }\n"
      "function g_f_local = (: helper :);\n"
      "function g_f_efun = (: abs :);\n"
      "function g_f_arg = (: abs, -5 :);\n"
      "function g_f_dead;\n"
      "object g_dead_ob;\n"
      "string g_kmp_hay = implode(allocate(50000, \"a\"), \"\");\n"
      "string g_kmp_ndl = implode(allocate(20000, \"a\"), \"\") + \"b\";\n"
      "string g_kmp_rndl = \"b\" + implode(allocate(20000, \"a\"), \"\");\n"
      "string g_kmp_huge = implode(allocate(70000, \"aa\"), \"\");\n"
      "string g_bn_huge = \"foo#\" + implode(allocate(70000, \"aa\"), \"\");\n"
      "string g_sh_huge;\n"
      "mapping g_sparse = ([]); \n"
      "void set_dead(function f, object o) { g_f_dead = f; g_dead_ob = o; }\n"
      "void create() {\n"
      "  g_sh_huge = keys(([ \"S\" + g_kmp_huge : 1 ]))[0];\n"
      "  for (int i = 0; i < 4096; i++) g_sparse[\"k\" + i] = i;\n"
      "  for (int i = 0; i < 4095; i++) map_delete(g_sparse, \"k\" + i);\n"
      "}\n",
      "dbgtest_eval_r2", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::CallResult fn = vm::Call().apply("make_fn", dead_child, ORIGIN_DRIVER);
      ASSERT_TRUE(fn.ok());
      vm::Call(fn.take(), dead_child).apply("set_dead", ob, ORIGIN_DRIVER);
      destruct_object(dead_child);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "setup for dead funptr failed";
    }
    pop_context(&econ);
  }

  dbg::FrameRegs frame;
  frame.ob = ob;
  frame.prog = ob->prog;
  std::string err;

  auto eval_ok = [&](const char* expr) -> dbg::EvalValue {
    dbg::EvalValue v;
    EXPECT_TRUE(dbg::eval_expr_text(expr, &frame, v, err)) << "expr: " << expr << " err: " << err;
    return v;
  };
  auto eval_fail = [&](const char* expr) {
    dbg::EvalValue v;
    EXPECT_FALSE(dbg::eval_expr_text(expr, &frame, v, err)) << "should fail: " << expr;
  };

  // Virtual trailing NUL byte index on ASCII strings matches LPC VM semantics.
  EXPECT_EQ(eval_ok("\"abc\"[3] == 0 && \"\"[0] == 0").sv().u.number, 1);
  eval_fail("\"abc\"[4]");

  // 64-bit integer precision preserved in min()/max() past 2^53.
  EXPECT_EQ(eval_ok("max(9007199254740992, 9007199254740993)").sv().u.number, 9007199254740993LL);
  EXPECT_EQ(eval_ok("min(9007199254740992, 9007199254740993)").sv().u.number, 9007199254740992LL);
  EXPECT_EQ(eval_ok("max(({ 9007199254740992, 9007199254740993 }), 1)").sv().u.number, 1);

  // Subnormal and underflowing finite float literals accepted; overflow rejected.
  EXPECT_EQ(eval_ok("1e-310 > 0.0 && 1e-400 == 0.0").sv().u.number, 1);
  eval_fail("1e400");

  // functionp() returns FluffOS FP_* flags.
  EXPECT_EQ(eval_ok("functionp(g_f_local)").sv().u.number & FP_MASK, FP_LOCAL);
  EXPECT_EQ(eval_ok("functionp(g_f_efun)").sv().u.number, FP_EFUN);
  EXPECT_EQ(eval_ok("functionp(g_f_arg)").sv().u.number, FP_EFUN | FP_HAS_ARGUMENTS);
  EXPECT_NE(eval_ok("functionp(g_f_dead)").sv().u.number & FP_OWNER_DESTED, 0);

  // CRLF and UTF-8 EGC boundaries + linear KMP in strsrch/explode.
  EXPECT_EQ(eval_ok("strsrch(\"a\\r\\nb\", \"b\")").sv().u.number, 2);
  EXPECT_EQ(eval_ok("strsrch(\"a\\r\\nb\", \"\\n\")").sv().u.number, -1);
  EXPECT_EQ(eval_ok("strsrch(\"a\\r\\nb\", \"\\r\\n\")").sv().u.number, 1);
  EXPECT_EQ(eval_ok("strsrch(\"a\\r\\nb\\r\\nc\", \"\\r\\n\", 1)").sv().u.number, 3);
  EXPECT_EQ(eval_ok("strsrch(\"café\", \"é\")").sv().u.number, 3);
  EXPECT_EQ(eval_ok("strsrch(\"ab\", \"\", 1)").sv().u.number, 2);

  EXPECT_EQ(eval_ok("implode(explode(\"a\\r\\nb\\r\\n\", \"\\r\\n\"), \"|\")").sv().u.string,
            std::string("a|b"));
  EXPECT_EQ(eval_ok("sizeof(explode(\"a\\r\\nb\", \"\\n\"))").sv().u.number, 1);
  EXPECT_EQ(eval_ok("implode(explode(\"é:é:é\", \":\"), \"-\")").sv().u.string,
            std::string("é-é-é"));

  // A match inside a cluster (e + U+0301) is skipped from either direction, at the ends and between.
  EXPECT_EQ(eval_ok("strsrch(\"xe\u0301e\", \"e\")").sv().u.number, 2);
  EXPECT_EQ(eval_ok("strsrch(\"exe\u0301\", \"e\", 1)").sv().u.number, 0);
  EXPECT_EQ(eval_ok("implode(explode(\"ae\u0301beb\", \"e\"), \"|\")").sv().u.string,
            std::string("ae\u0301b|b"));
  EXPECT_EQ(eval_ok("implode(explode(\"e\u0301beb\", \"e\"), \"|\")").sv().u.string,
            std::string("e\u0301b|b"));
  EXPECT_EQ(eval_ok("implode(explode(\"beb\u0301\", \"b\"), \"|\")").sv().u.string,
            std::string("eb\u0301"));
  EXPECT_EQ(eval_ok("implode(explode(\"ebe\u0301\", \"\u0301\"), \"|\")").sv().u.string,
            std::string("ebe\u0301"));
  EXPECT_EQ(eval_ok("implode(explode(\"é:é::\", \":\"), \"|\")").sv().u.string,
            std::string("é|é|"));
  EXPECT_EQ(eval_ok("strsrch(\"\u0301xe\u0301\", \"\u0301\", 1)").sv().u.number, 0);

  EXPECT_EQ(eval_ok("strsrch(g_kmp_hay, g_kmp_ndl)").sv().u.number, -1);
  EXPECT_EQ(eval_ok("strsrch(g_kmp_hay, g_kmp_rndl, 1)").sv().u.number, -1);
  EXPECT_EQ(eval_ok("sizeof(explode(g_kmp_hay, g_kmp_ndl))").sv().u.number, 1);

  // Round 3 checks: member_array NUL semantics, explode early-outs, KMP transient alloc cap.
  EXPECT_EQ(eval_ok("member_array(0, \"abc\")").sv().u.number, 3);
  EXPECT_EQ(eval_ok("member_array(0, \"\")").sv().u.number, 0);
  EXPECT_EQ(eval_ok("member_array(0, \"abc\", 2)").sv().u.number, 3);
  EXPECT_EQ(eval_ok("implode(explode(\"a\", g_kmp_ndl), \"\")").sv().u.string, std::string("a"));
  EXPECT_EQ(eval_ok("implode(explode(\"abc\", \"é\"), \"\")").sv().u.string, std::string("abc"));
  eval_fail("strsrch(g_kmp_huge, g_kmp_huge)");
  EXPECT_EQ(eval_ok("implode(explode(\"a\", g_kmp_huge), \"\")").sv().u.string, std::string("a"));

  // Round 4 checks: destructed T_OBJECT collapse, base_name bounded scan, explode UTF-8 del early-out, mapping key cap.
  EXPECT_EQ(
      eval_ok(
          "g_dead_ob == 0 && !g_dead_ob && !(g_dead_ob ? 1 : 0) && (g_dead_ob ?? 42) == 42 && "
          "undefinedp(g_dead_ob) && nullp(g_dead_ob) && typeof(g_dead_ob) == \"int\" && "
          "intp(g_dead_ob) && !objectp(g_dead_ob) && ([ 0: 99 ])[g_dead_ob] == 99")
          .sv()
          .u.number,
      1);
  eval_fail("g_dead_ob->make_fn");
  EXPECT_EQ(eval_ok("base_name(g_bn_huge)").sv().u.string, std::string("foo"));
  eval_fail("base_name(g_kmp_huge)");
  EXPECT_EQ(eval_ok("implode(explode(\"é\", g_kmp_huge), \"\")").sv().u.string, std::string("é"));
  eval_fail("([ g_kmp_huge : 1 ])");
  {
    std::string multi = "typeof(function_exists(g_sh_huge))";
    for (int i = 1; i < 70; ++i) {
      multi += " + typeof(function_exists(g_sh_huge))";
    }
    eval_fail(multi.c_str());
  }

  // Sparse mapping pinning accounts for bucket table bytes in eval_temp_bytes.
  auto& s = dbg::g_session;
  s.run_state = dbg::RunState::kStopped;
  DEFER { dbg::clear_eval_temps(); s.handles.clear(); s.handle_dedup.clear(); s.run_state = dbg::RunState::kRunning; };
  dbg::djson ev_sparse = dbg::evaluate_request(
      {{"expression", "find_object(\"/dbgtest_eval_r2\")->g_sparse"}, {"context", "repl"}},
      err, /*allow_frame=*/true);
  ASSERT_FALSE(ev_sparse.is_null()) << err;
  EXPECT_GT(ev_sparse["variablesReference"].get<int>(), 0);
  EXPECT_GE(s.eval_temp_bytes, 4096u * sizeof(void*));
}

TEST_F(DebuggerTest, HandleBreakpointHitOutqDetachIsFreeFromUaf) {
  object_t* ob = LoadFixture(
      "int f() {\n"
      "  int x = 1;\n"
      "  return x;\n"
      "}\n",
      "dbgtest_bp_uaf", /*callcreate=*/false);
  ASSERT_NE(ob, nullptr);

  const char* lpc_path = "/dbgtest_bp_uaf.lpc";
  dbg::djson resp = dbg::set_breakpoints_request(
      {{"source", {{"path", lpc_path}}},
       {"breakpoints",
        dbg::djson::array({{{"line", 2}, {"logMessage", "lp1"}},
                           {{"line", 2}, {"logMessage", "lp2"}},
                           {{"line", 2}}})}});
  ASSERT_EQ(resp["breakpoints"].size(), 3u) << resp.dump();
  ASSERT_TRUE(resp["breakpoints"][0]["verified"].get<bool>()) << resp.dump();
  ASSERT_FALSE(dbg::g_session.bp_addrs.empty());

  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
  char* const saved_pc = pc;
  program_t* const saved_prog = current_prog;
  DEFER {
    pc = saved_pc;
    current_prog = saved_prog;
    if (s.client) {
      bufferevent_free(static_cast<struct bufferevent*>(s.client));
      s.client = nullptr;
    }
    for (evutil_socket_t fd : pair) {
      if (fd != -1) {
        evutil_closesocket(fd);
      }
    }
    event_base_free(tmp_base);
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    dbg::update_flags();
  };
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[0]), 0);
  ASSERT_EQ(evutil_make_socket_nonblocking(pair[1]), 0);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);
  pair[0] = -1;

  s.client = bev;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.in_transport_callback = false;
  s.in_hook = false;
  s.run_state = dbg::RunState::kRunning;
  dbg::update_flags();

  char* const target_pc = s.bp_addrs.begin()->first;

  // Pre-fill outbound buffer right below kMaxOutqBytes so the first logpoint's output event
  // overflows kMaxOutqBytes, kills client synchronously, and clears s.bp_addrs mid-loop.
  std::string chunk(65536, 'x');
  struct evbuffer* outb = bufferevent_get_output(bev);
  size_t remaining = dbg::kMaxOutqBytes - 10;
  while (remaining > 0) {
    size_t const add = std::min(remaining, chunk.size());
    ASSERT_EQ(evbuffer_add(outb, chunk.data(), add), 0);
    remaining -= add;
  }

  current_prog = ob->prog;
  pc = target_pc;
  lpc_debugger_instruction_hook();

  EXPECT_FALSE(s.is_attached());
  EXPECT_EQ(s.client, nullptr);
  EXPECT_TRUE(s.bp_addrs.empty());
  EXPECT_FALSE(s.is_stopped());
}

TEST_F(DebuggerTest, PipelinedInspectAndSetVarRejectedDuringResuming) {
  object_t* ob = LoadFixture(
      "int g_val = 42;\n"
      "mapping g_map = ([ \"k\": 1 ]);\n",
      "dbgtest_pipe_resume", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.run_state = dbg::RunState::kStopped;
  s.client_supports_invalidated = true;
  s.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const obj_ref = dbg::kHandleBase;
  DEFER {
    dbg::clear_eval_temps();
    s.handles.clear();
    s.handle_dedup.clear();
    s.client_supports_invalidated = false;
    s.run_state = dbg::RunState::kRunning;
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    s.outq.clear();
    dbg::update_flags();
  };

  auto call = [&](const std::string& req_json) -> dbg::djson {
    s.outq.clear();
    dbg::dispatch_message(req_json);
    EXPECT_FALSE(s.outq.empty()) << req_json;
    return s.outq.empty() ? dbg::djson() : dbg::djson::parse(s.outq.front());
  };

  dbg::djson cont =
      call(R"({"type":"request","seq":1,"command":"continue","arguments":{"threadId":1}})");
  ASSERT_TRUE(cont["success"].get<bool>()) << cont.dump();
  ASSERT_EQ(s.run_state, dbg::RunState::kResuming);

  for (const char* req : {
           R"({"type":"request","seq":2,"command":"stackTrace","arguments":{"threadId":1}})",
           R"({"type":"request","seq":3,"command":"scopes","arguments":{"frameId":0}})",
           R"({"type":"request","seq":4,"command":"variables","arguments":{"variablesReference":1}})",
           R"({"type":"request","seq":5,"command":"disassemble","arguments":{"memoryReference":"0"}})",
       }) {
    dbg::djson r = call(req);
    EXPECT_FALSE(r["success"].get<bool>()) << req << " -> " << r.dump();
    EXPECT_EQ(r["message"].get<std::string>(), "not stopped") << req;
  }

  dbg::djson sv_r = call(
      R"({"type":"request","seq":6,"command":"setVariable","arguments":{"variablesReference":)" +
      std::to_string(obj_ref) + R"(,"name":"g_val","value":"99"}})");
  EXPECT_FALSE(sv_r["success"].get<bool>()) << sv_r.dump();
  EXPECT_EQ(sv_r["message"].get<std::string>(), "not stopped");
  EXPECT_EQ(s.outq.size(), 1u);
  svalue_t* g_sv = fixture_global(ob, "g_val");
  ASSERT_NE(g_sv, nullptr);
  EXPECT_EQ(g_sv->u.number, 42);

  dbg::djson hov = call(
      R"({"type":"request","seq":7,"command":"evaluate","arguments":{"expression":"1 + 1","context":"hover"}})");
  EXPECT_FALSE(hov["success"].get<bool>()) << hov.dump();
  EXPECT_NE(hov["message"].get<std::string>().find("stopped"), std::string::npos);

  dbg::djson ev = call(
      R"({"type":"request","seq":8,"command":"evaluate","arguments":{"expression":"find_object(\"/dbgtest_pipe_resume\")->g_map","context":"repl"}})");
  EXPECT_TRUE(ev["success"].get<bool>()) << ev.dump();
  EXPECT_EQ(ev["body"]["variablesReference"].get<int>(), 0);
  EXPECT_TRUE(s.eval_temps.empty());
}

TEST_F(DebuggerTest, CoroutineFreedClearsAllStepStateOnNormalPath) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kAttached;
  s.step_mode = dbg::StepMode::kOver;
  s.step_await_coro = 42;
  s.step_await_mode = dbg::StepMode::kOver;
  s.step_depth = 3;
  s.step_file = "foo.lpc";
  s.step_line = 10;
  s.step_instruction = true;
  s.outq.clear();
  dbg::update_flags();
  ASSERT_TRUE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);
  DEFER {
    dbg::clear_step_state();
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    s.outq.clear();
    dbg::update_flags();
  };

  lpc_debugger_on_coroutine_freed(42);

  EXPECT_EQ(s.step_mode, dbg::StepMode::kNone);
  EXPECT_EQ(s.step_await_coro, 0u);
  EXPECT_EQ(s.step_await_mode, dbg::StepMode::kNone);
  EXPECT_EQ(s.step_depth, 0);
  EXPECT_TRUE(s.step_file.empty());
  EXPECT_EQ(s.step_line, 0);
  EXPECT_FALSE(s.step_instruction);
  EXPECT_FALSE(g_lpc_debug_flags & LPC_DEBUG_STEPPING);
  ASSERT_FALSE(s.outq.empty());
  dbg::djson ev = dbg::djson::parse(s.outq.back());
  EXPECT_EQ(ev["event"], "output");
}

TEST_F(DebuggerTest, ReattachRejectedWhileAlreadyAttached) {
  auto& s = dbg::g_session;
  s.conn_state = dbg::ClientConnState::kDisconnected;
  s.was_authed_session = false;
  s.client_addr = "203.0.113.7";
  s.outq.clear();
  DEFER {
    s.conn_state = dbg::ClientConnState::kDisconnected;
    s.was_authed_session = false;
    s.local_root.clear();
    s.client_addr.clear();
    s.outq.clear();
    dbg::update_flags();
  };

  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"attach","arguments":{"localRoot":"/first"}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson r1 = dbg::djson::parse(s.outq.front());
  ASSERT_TRUE(r1["success"].get<bool>()) << r1.dump();
  ASSERT_TRUE(s.is_attached());
  EXPECT_EQ(s.local_root, "/first");

  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":2,"command":"attach","arguments":{"localRoot":"/evil"}})");
  ASSERT_EQ(s.outq.size(), 1u);
  dbg::djson r2 = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(r2["success"].get<bool>()) << r2.dump();
  EXPECT_NE(r2["message"].get<std::string>().find("already attached"), std::string::npos);
  EXPECT_TRUE(s.is_attached());
  EXPECT_EQ(s.local_root, "/first");
}

#ifndef _WIN32
TEST_F(DebuggerTest, FastReconnectPreemptsDrainingCloseClient) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));

  evutil_socket_t c1 = -1;
  evutil_socket_t c2 = -1;
  DEFER {
    dbg::detach_client(true);
    dbg::transport_shutdown();
    if (c1 != -1) evutil_closesocket(c1);
    if (c2 != -1) evutil_closesocket(c2);
    s.bad_token_by_ip.clear();
    s.outq.clear();
  };
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t const lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_GE(lfd, 0);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  struct sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = sin.sin_port;
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  auto send_frame = [](evutil_socket_t fd, const std::string& json_body) {
    std::string const wire =
        "Content-Length: " + std::to_string(json_body.size()) + "\r\n\r\n" + json_body;
    size_t sent = 0;
    while (sent < wire.size()) {
      ssize_t const n = send(fd, wire.data() + sent, wire.size() - sent, 0);
      ASSERT_GT(n, 0);
      sent += static_cast<size_t>(n);
    }
  };

  c1 = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(c1, 0);
  ASSERT_EQ(connect(c1, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);
  for (int i = 0; i < 50 && !s.client; ++i) {
    dbg::transport_pump();
    if (!s.client) usleep(1000);
  }
  ASSERT_NE(s.client, nullptr);
  struct bufferevent* const bev1 = s.client;

  send_frame(c1, R"({"type":"request","seq":1,"command":"attach","arguments":{}})");
  for (int i = 0; i < 50 && !s.is_attached(); ++i) {
    dbg::transport_pump();
    if (!s.is_attached()) usleep(1000);
  }
  ASSERT_TRUE(s.is_attached());
  ASSERT_TRUE(s.was_authed_session);

  // Put client 1 into kDrainingClose with its disconnect response buffered (disable EV_WRITE so the
  // event loop does not drain bev1 before on_accept handles client 2).
  evutil_socket_t const fd1 = bufferevent_getfd(bev1);
  ASSERT_NE(fd1, -1);
  ASSERT_EQ(bufferevent_disable(bev1, EV_WRITE), 0);
  dbg::dispatch_message(R"({"type":"request","seq":2,"command":"disconnect"})");
  ASSERT_EQ(s.client, bev1);
  ASSERT_EQ(s.conn_state, dbg::ClientConnState::kDrainingClose);
  EXPECT_EQ(g_lpc_debug_flags, 0u);
  struct evbuffer* const bev1_out = bufferevent_get_output(bev1);
  ASSERT_NE(bev1_out, nullptr);
  EXPECT_GT(evbuffer_get_length(bev1_out), 0u);

  // Reconnect immediately from client 2: on_accept must flush bev1, close it, and accept client 2.
  c2 = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(c2, 0);
  ASSERT_EQ(connect(c2, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);
  for (int i = 0; i < 50 && s.conn_state == dbg::ClientConnState::kDrainingClose; ++i) {
    dbg::transport_pump();
    if (s.conn_state == dbg::ClientConnState::kDrainingClose) usleep(1000);
  }
  ASSERT_NE(s.client, nullptr);
  EXPECT_EQ(s.conn_state, dbg::ClientConnState::kAuthenticating);
  EXPECT_NE(bufferevent_getfd(s.client), fd1);
  EXPECT_TRUE(s.bad_token_by_ip.empty());

  // Client 1 must have received its flushed disconnect response before being closed.
  char c1_buf[512];
  std::string c1_bytes;
  for (int i = 0; i < 50; ++i) {
    struct pollfd pfd{c1, POLLIN, 0};
    int pr = 0;
    do {
      pr = poll(&pfd, 1, 20);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0) break;
    ssize_t const n = recv(c1, c1_buf, sizeof(c1_buf), 0);
    if (n <= 0) break;
    c1_bytes.append(c1_buf, static_cast<size_t>(n));
  }
  EXPECT_NE(c1_bytes.find("\"command\":\"disconnect\""), std::string::npos);

  // Client 2 must be able to attach immediately without spurious single-client rejection.
  send_frame(c2, R"({"type":"request","seq":1,"command":"attach","arguments":{}})");
  for (int i = 0; i < 50 && !s.is_attached(); ++i) {
    dbg::transport_pump();
    if (!s.is_attached()) usleep(1000);
  }
  EXPECT_TRUE(s.is_attached());
}

TEST_F(DebuggerTest, UnauthenticatedDrainingClosePreemptRejectsReconnectingPeer) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));

  evutil_socket_t c1 = -1;
  evutil_socket_t c2 = -1;
  DEFER {
    dbg::detach_client(true);
    dbg::transport_shutdown();
    if (c1 != -1) evutil_closesocket(c1);
    if (c2 != -1) evutil_closesocket(c2);
    s.bad_token_by_ip.clear();
    s.outq.clear();
  };
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t const lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_GE(lfd, 0);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  struct sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = sin.sin_port;
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  c1 = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(c1, 0);
  ASSERT_EQ(connect(c1, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);
  for (int i = 0; i < 50 && !s.client; ++i) {
    dbg::transport_pump();
    if (!s.client) usleep(1000);
  }
  ASSERT_NE(s.client, nullptr);
  ASSERT_EQ(s.conn_state, dbg::ClientConnState::kAuthenticating);
  ASSERT_FALSE(s.was_authed_session);

  // Hold bev1 in kDrainingClose from an unauthenticated disconnect so bad_token_by_ip
  // has not been recorded yet when client 2 connects from the same loopback IP.
  ASSERT_EQ(bufferevent_disable(s.client, EV_WRITE), 0);
  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"disconnect"})");
  ASSERT_EQ(s.conn_state, dbg::ClientConnState::kDrainingClose);
  ASSERT_TRUE(s.bad_token_by_ip.empty());

  c2 = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(c2, 0);
  ASSERT_EQ(connect(c2, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);
  for (int i = 0; i < 50 && s.conn_state == dbg::ClientConnState::kDrainingClose; ++i) {
    dbg::transport_pump();
    if (s.conn_state == dbg::ClientConnState::kDrainingClose) usleep(1000);
  }
  EXPECT_EQ(s.client, nullptr);
  EXPECT_EQ(s.bad_token_by_ip.count("127.0.0.1"), 1u);

  struct pollfd pfd{c2, POLLIN | POLLHUP, 0};
  int pr = 0;
  do {
    pr = poll(&pfd, 1, 100);
  } while (pr < 0 && errno == EINTR);
  EXPECT_GT(pr, 0);
  char buf[32];
  ssize_t const n = recv(c2, buf, sizeof(buf), 0);
  EXPECT_LE(n, 0);
}

TEST_F(DebuggerTest, EnterStoppedClearsPauseArmedFlag) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));

  evutil_socket_t c1 = -1;
  DEFER {
    dbg::detach_client(true);
    dbg::transport_shutdown();
    if (c1 != -1) evutil_closesocket(c1);
    s.bad_token_by_ip.clear();
    s.outq.clear();
  };
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t const lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_GE(lfd, 0);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  struct sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = sin.sin_port;
  dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

  auto send_frame = [](evutil_socket_t fd, const std::string& json_body) {
    std::string const wire =
        "Content-Length: " + std::to_string(json_body.size()) + "\r\n\r\n" + json_body;
    size_t sent = 0;
    while (sent < wire.size()) {
      ssize_t const n = send(fd, wire.data() + sent, wire.size() - sent, 0);
      ASSERT_GT(n, 0);
      sent += static_cast<size_t>(n);
    }
  };

  c1 = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(c1, 0);
  ASSERT_EQ(connect(c1, reinterpret_cast<const struct sockaddr*>(&dst), sizeof(dst)), 0);
  for (int i = 0; i < 50 && !s.client; ++i) {
    dbg::transport_pump();
    if (!s.client) usleep(1000);
  }
  ASSERT_NE(s.client, nullptr);

  send_frame(c1, R"({"type":"request","seq":1,"command":"attach","arguments":{}})");
  for (int i = 0; i < 50 && !s.is_attached(); ++i) {
    dbg::transport_pump();
    if (!s.is_attached()) usleep(1000);
  }
  ASSERT_TRUE(s.is_attached());

  dbg::dispatch_message(R"({"type":"request","seq":2,"command":"pause","arguments":{"threadId":1}})");
  ASSERT_TRUE(s.is_pause_armed());
  ASSERT_NE(g_lpc_debug_flags & LPC_DEBUG_PAUSE_ARMED, 0u);

  struct ProbeCtx {
    evutil_socket_t fd = -1;
    bool ran = false;
    bool was_stopped = false;
    bool pause_armed_while_stopped = true;
    uint32_t flags_while_stopped = 0;
  } ctx{c1};

  auto on_probe = [](evutil_socket_t /*fd*/, short /*what*/, void* arg) {
    auto* p = static_cast<ProbeCtx*>(arg);
    p->ran = true;
    p->was_stopped = dbg::g_session.is_stopped();
    p->pause_armed_while_stopped = dbg::g_session.is_pause_armed();
    p->flags_while_stopped = g_lpc_debug_flags;
    std::string const body = R"({"type":"request","seq":3,"command":"continue","arguments":{"threadId":1}})";
    std::string const wire = "Content-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    size_t sent = 0;
    while (sent < wire.size()) {
      ssize_t const n = send(p->fd, wire.data() + sent, wire.size() - sent, 0);
      if (n <= 0) break;
      sent += static_cast<size_t>(n);
    }
  };
  struct timeval tv{0, 0};
  ASSERT_EQ(event_base_once(s.base, -1, EV_TIMEOUT, on_probe, &ctx, &tv), 0);

  dbg::enter_stopped("pause", nullptr, nullptr, nullptr);

  EXPECT_TRUE(ctx.ran);
  EXPECT_TRUE(ctx.was_stopped);
  EXPECT_FALSE(ctx.pause_armed_while_stopped);
  EXPECT_EQ(ctx.flags_while_stopped & LPC_DEBUG_PAUSE_ARMED, 0u);
  EXPECT_NE(ctx.flags_while_stopped & LPC_DEBUG_ATTACHED, 0u);
  EXPECT_EQ(s.run_state, dbg::RunState::kRunning);
  EXPECT_EQ(g_lpc_debug_flags & LPC_DEBUG_PAUSE_ARMED, 0u);
}
#endif

TEST_F(DebuggerTest, UnwindHooksAreNoexcept) {
  static_assert(noexcept(lpc_debugger_on_program_freed(nullptr)));
  static_assert(noexcept(lpc_debugger_on_coroutine_freed(0)));
  static_assert(noexcept(lpc_debugger_on_eval_exit()));
  static_assert(noexcept(lpc_local_names_free(nullptr)));
  lpc_debugger_on_program_freed(nullptr);
  lpc_debugger_on_coroutine_freed(0);
  lpc_debugger_on_eval_exit();
  lpc_local_names_free(nullptr);
}

#include <gtest/gtest.h>
#include "base/package_api.h"

#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/listener.h>
#include <event2/util.h>

#include <climits>
#include <cmath>
#include <cstdio>
#include <fstream>
#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include "packages/core/heartbeat.h"
#include "base/internal/scratchpad.h"
#include "base/internal/stralloc.h"
#include "compiler/internal/compiler.h"
#include "compiler/internal/disassembler.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/lexer_utils.h"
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
#include "vm/internal/simul_efun.h"
#include "vm/internal/simulate.h"

#include "debugger/debug_hook.h"
#include "debugger/debugger.h"

class DebuggerTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() {
    chdir(TESTSUITE_DIR);
    init_main("etc/config.test");
    vm_start();
  }

 protected:
  void SetUp() override {
    clear_state();
    dbg::breakpoints_clear_all();
    dbg::g_session.bps.clear();
    dbg::g_session.handles.clear();
    dbg::g_session.handle_dedup.clear();
    dbg::release_stop_pinned();
    dbg::g_session.local_root.clear();
    dbg::g_session.source_refs.clear();
    dbg::g_session.ref_sources.clear();
    dbg::g_session.next_source_ref = 1;
    dbg::g_session.disasm_cache.clear();
    dbg::g_session.client_supports_invalidated = false;
  }

  void TearDown() override {
    dbg::breakpoints_clear_all();
    dbg::eval_cache_clear();
    dbg::g_session.handles.clear();
    dbg::g_session.handle_dedup.clear();
    dbg::release_stop_pinned();
    dbg::g_session.local_root.clear();
    dbg::g_session.source_refs.clear();
    dbg::g_session.ref_sources.clear();
    dbg::g_session.next_source_ref = 1;
    dbg::g_session.disasm_cache.clear();
    dbg::g_session.client_supports_invalidated = false;
    bool const was_attached = dbg::g_session.attached;
    dbg::g_session.attached = false;
    dbg::release_displaced();
    dbg::g_session.attached = was_attached;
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
  EXPECT_FALSE(dbg::g_session.stopped);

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
    dbg::SrcBp bp;
    bp.id = s.next_bp_id++;
    bp.hit_condition = cond;
    bp.hit_condition_valid = true;
    auto& list = s.bps["dbgtest/hitcount_probe_" + std::to_string(bp.id)];
    list.push_back(bp);
    s.bp_by_id[bp.id] = &list.back();
    return bp.id;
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

  // Populate the address table the way set_breakpoints_request() would.
  char* addr = prog->program;
  dbg::g_session.bp_addrs[addr].push_back(1);
  dbg::g_session.bp_by_prog[prog].addrs.push_back(addr);
  ASSERT_FALSE(dbg::g_session.bp_addrs.empty());

  // Mirrors test_lpc.cc: a bare compiled program is released with
  // deallocate_program(), not free_prog() (no owner holds a counted ref).
  // This exercises the real hook wired into program.cc, not a direct call.
  deallocate_program(prog);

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

  std::remove(header_path);
}

// Hot reload (recompile_object()) re-binds breakpoints into the new
// program, and the client is told when a breakpoint's line moves -- not only
// when a pending breakpoint first binds (DESIGN.md section 18.2, M1). Here two
// lines are inserted above the breakpointed code, so line 2 now has no code
// and the breakpoint snaps further down.
TEST_F(DebuggerTest, HotReloadReportsABreakpointWhoseLineMoved) {
  const char* file = "data/dbgtest_reload.lpc";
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
  bool const was_attached = s.attached;
  s.attached = true;  // breakpoint events go only to an attached client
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
  s.attached = was_attached;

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
  std::remove(file);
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

  std::remove(header_path);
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
  function_t* fn = find_function(prog, "add");
  ASSERT_NE(fn, nullptr);
  ASSERT_EQ(fn->num_arg, 2);
  ASSERT_EQ(fn->num_local, 1);
  ASSERT_NE(names_of(prog, fn), nullptr);

  EXPECT_EQ(local_name_str(prog, fn, 0), "first");
  EXPECT_EQ(local_name_str(prog, fn, 1), "second");
  EXPECT_EQ(local_name_str(prog, fn, 2), "total");

  deallocate_program(prog);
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
  ASSERT_GT(prog->num_functions_defined, 0);
  for (int i = 0; i < prog->num_functions_defined; i++) {
    EXPECT_EQ(names_of(prog, &prog->function_table[i]), nullptr);
  }
  deallocate_program(prog);
}

// Capturing names must not change the compiled program: the names live in the
// debugger's own table, not this program's string table, so enabling the
// debugger cannot shift string indexes, widen operands, or push a program
// over the string-count limit (they used to be interned into prog->strings).
TEST_F(DebuggerTest, LocalNamesLeaveTheCompiledProgramUnchanged) {
  const char* src =
      "string greet(string who, int times) { string out = \"\"; int i;\n"
      "  for (i = 0; i < times; i++) out += \"hi \" + who; return out; }\n";
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 0;
  program_t* off = compile_file(src, "dbgtest_names_identity");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 47111;
  program_t* on = compile_file(src, "dbgtest_names_identity");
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
  deallocate_program(off);
  deallocate_program(on);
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

  deallocate_program(prog);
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
  bool const was_attached = dbg::g_session.attached;
  bool const was_stopped = dbg::g_session.stopped;
  dbg::g_session.attached = true;
  dbg::g_session.stopped = true;
  dbg::release_displaced();
  EXPECT_EQ(dbg::g_session.displaced.size(), 1u) << "kept while VM is stopped";
  dbg::g_session.stopped = false;
  dbg::release_displaced();
  EXPECT_TRUE(dbg::g_session.displaced.empty());
  dbg::g_session.stopped = was_stopped;
  dbg::g_session.attached = was_attached;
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

// Optional mudlib-side veto at attach (docs/apply/master/valid_debugger.md,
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
  s.attached = false;
  s.authed = false;
  s.outq.clear();
  s.client_addr = "203.0.113.7";  // an arbitrary non-sentinel "real" peer IP

  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"attach","arguments":{}})");

  // A successful attach queues the response FIRST, then an "initialized"
  // event (handle_request()'s attach branch) -- outq.front() is the
  // response; outq.back() would be the event, which has no "success" key.
  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp = dbg::djson::parse(s.outq.front());
  EXPECT_TRUE(resp["success"].get<bool>()) << resp.dump();
  EXPECT_TRUE(s.attached);

  // Leave the session as this test found it: update_flags() recomputes
  // g_lpc_debug_flags purely from session state, so a bare `s.attached =
  // false` without it would leave the real (eval-loop-hot-path) flag
  // stuck reporting ATTACHED after this test returns.
  s.attached = false;
  s.authed = false;
  s.outq.clear();
  dbg::update_flags();
}

TEST_F(DebuggerTest, AttachDeniedWhenValidDebuggerRejects) {
  auto& s = dbg::g_session;
  s.attached = false;
  s.authed = false;
  s.outq.clear();
  s.client_addr = "DENY_ME_DEBUGGER";

  dbg::dispatch_message(R"({"type":"request","seq":1,"command":"attach","arguments":{}})");

  ASSERT_FALSE(s.outq.empty());
  dbg::djson resp = dbg::djson::parse(s.outq.back());
  EXPECT_FALSE(resp["success"].get<bool>()) << resp.dump();
  EXPECT_FALSE(s.attached) << "master::valid_debugger() denial must not attach the session";
  EXPECT_FALSE(s.authed);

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
  s.attached = false;
  s.authed = false;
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

  s.attached = false;
  s.authed = false;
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
  s.attached = true;
  s.authed = true;
  s.stopped = true;  // variables/stackTrace/setVariable are gated on being stopped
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
  s.attached = false;
  s.authed = false;
  s.stopped = false;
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
  s.attached = false;  // prove the pre-attach reachability
  s.authed = false;
  s.stopped = false;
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
  bool const was_attached = s.attached;
  s.attached = true;
  s.outq.clear();
  object_t* later = LoadFixture("int dbgtest_not_yet_defined() { return 7; }\n",
                                "dbgtest_fb_later");
  s.attached = was_attached;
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

  std::remove(child_file);
  std::remove(base_file);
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

TEST_F(DebuggerTest, EvaluatePinsExistingHandlesAgainstMutation) {
  object_t* ob = LoadFixture(
      "mixed *arr = ({ ({ 11, 22 }), 99 });\n"
      "int drop() { arr = 0; return 1; }\n",
      "dbgtest_eval_pin", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);
  ASSERT_EQ(arr_sv->type, T_ARRAY);
  ASSERT_EQ(arr_sv->u.arr->item[0].type, T_ARRAY);

  auto& s = dbg::g_session;
  bool const was_attached = s.attached;
  bool const was_stopped = s.stopped;
  s.attached = true;
  s.stopped = true;
  s.handles.push_back({dbg::VarHandle::kArray, 0, arr_sv->u.arr->item[0].u.arr});
  int inner_ref = dbg::kHandleBase + static_cast<int>(s.handles.size()) - 1;

  std::string err;
  s.outq.clear();
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", "/dbgtest_eval_pin"}, {"expression", "drop()"}}, err);
  ASSERT_FALSE(res.is_null()) << err;
  EXPECT_EQ(res["result"].get<std::string>(), "1");
  EXPECT_EQ(arr_sv->type, T_NUMBER);

  // Inner array was dropped by drop(), so without handle pinning this reads freed memory.
  dbg::djson vars = dbg::build_variables(inner_ref, 0, 10);
  ASSERT_EQ(vars["variables"].size(), 2u);
  EXPECT_EQ(vars["variables"][0]["value"].get<std::string>(), "11");
  EXPECT_EQ(vars["variables"][1]["value"].get<std::string>(), "22");

  s.handles.clear();
  s.outq.clear();
  s.stopped = was_stopped;
  s.attached = was_attached;
}

TEST_F(DebuggerTest, EvalCacheClearedOnProgramFreeAndMarkedForCheckMemory) {
  object_t* ob = LoadFixture("int val = 42;\n", "dbgtest_eval_cache", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  std::string err;
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", "/dbgtest_eval_cache"}, {"expression", "val + 1"}}, err);
  ASSERT_FALSE(res.is_null()) << err;
  EXPECT_EQ(res["result"].get<std::string>(), "43");
  ASSERT_FALSE(dbg::g_session.eval_cache.empty());

  static int marked_count;
  marked_count = 0;
  lpc_debugger_mark_programs([](program_t* p) {
    if (p) {
      marked_count++;
    }
  });
  EXPECT_GE(marked_count, 1);

  // An unrelated program load/free must not thrash cached eval entries...
  program_t* dummy = compile_file("int z() { return 1; }", "dbgtest_eval_cache_drop");
  ASSERT_NE(dummy, nullptr);
  size_t const cached_before_dummy_free = dbg::g_session.eval_cache.size();
  deallocate_program(dummy);
  EXPECT_EQ(dbg::g_session.eval_cache.size(), cached_before_dummy_free);

  // ...while destructing the target object evicts its cached eval entries.
  lpc_debugger_on_object_destructed(ob);
  EXPECT_TRUE(dbg::g_session.eval_cache.empty());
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

TEST_F(DebuggerTest, LogpointHandlesBracesInStringsAndEscapedBraces) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  object_t* ob = LoadFixture("int fn(int a) {\n  return a;\n}\n", "dbgtest_logpoint_fmt");
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);
  function_t* fn = find_function(ob->prog, "fn");
  ASSERT_NE(fn, nullptr);
  int const findex = static_cast<int>(fn - ob->prog->function_table);

  auto& s = dbg::g_session;
  s.bps.clear();
  s.bp_by_id.clear();
  dbg::SrcBp bp;
  bp.id = s.next_bp_id++;
  bp.verified = true;
  bp.log_message = "x={{ok}} {sprintf(\"{%d}\", a)}";
  auto& list = s.bps["dbgtest_logpoint_fmt"];
  list.push_back(bp);
  s.bp_by_id[bp.id] = &list.back();

  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  // Push one live frame (argument a = 2) on top of the stack for breakpoint_hit().
  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 2;
  fp = sp;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = findex;
  csp->ob = ob;
  csp->prog = ob->prog;
  current_prog = ob->prog;
  current_object = ob;
  pc = ob->prog->program + fn->address;

  s.outq.clear();
  std::string err;
  dbg::BpAction act = dbg::breakpoint_hit(bp.id, err);

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;

  EXPECT_EQ(act, dbg::BpAction::kSkip) << err;
  ASSERT_FALSE(s.outq.empty());
  dbg::djson ev = dbg::djson::parse(s.outq.back());
  EXPECT_EQ(ev["event"].get<std::string>(), "output");
  EXPECT_EQ(ev["body"]["output"].get<std::string>(), "x={ok} {2}\n");

  s.outq.clear();
  s.bps.clear();
  s.bp_by_id.clear();
}

TEST_F(DebuggerTest, SlashAndUnderscoreCustomRequestsWork) {
  auto& s = dbg::g_session;
  bool const was_attached = s.attached;
  bool const was_authed = s.authed;
  bool const was_stopped = s.stopped;
  bool const was_in_hook = s.in_hook;
  s.attached = true;
  s.authed = true;
  s.stopped = false;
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

  dbg::djson geval = call(
      R"({"type":"request","seq":5,"command":"evaluate","arguments":{"expression":"3 + 4"}})");
  EXPECT_TRUE(geval["success"].get<bool>()) << geval.dump();
  EXPECT_EQ(geval["body"]["result"].get<std::string>(), "7");

  // Also test the underscore alias for eval.
  dbg::djson ueval = call(
      R"({"type":"request","seq":6,"command":"fluffos_eval","arguments":{"expression":"10 + 5"}})");
  EXPECT_TRUE(ueval["success"].get<bool>()) << ueval.dump();
  EXPECT_EQ(ueval["body"]["result"].get<std::string>(), "15");

  s.outq.clear();
  s.attached = was_attached;
  s.authed = was_authed;
  s.stopped = was_stopped;
  s.in_hook = was_in_hook;
  dbg::update_flags();
}

TEST_F(DebuggerTest, EvaluateHandlesDeepControlStackWithoutThrowing) {
  control_stack_t* saved_csp = csp;
  csp = control_stack_last;
  std::string err;
  dbg::djson res = dbg::evaluate_object_request({{"expression", "1 + 1"}}, err);
  csp = saved_csp;
  EXPECT_TRUE(res.is_null());
  EXPECT_NE(err.find("too deep"), std::string::npos) << err;
}

TEST_F(DebuggerTest, EvaluatePreservesCatchValue) {
  svalue_t saved = catch_value;
  catch_value.type = T_STRING;
  catch_value.subtype = STRING_MALLOC;
  catch_value.u.string = string_copy("outer-caught", "DebuggerTest");

  std::string err;
  dbg::djson res = dbg::evaluate_object_request({{"expression", "error(\"inner-boom\")"}}, err);
  EXPECT_TRUE(res.is_null());
  EXPECT_NE(err.find("inner-boom"), std::string::npos) << err;
  EXPECT_EQ(catch_value.type, T_STRING);
  EXPECT_STREQ(catch_value.u.string, "outer-caught");

  free_svalue(&catch_value, "DebuggerTest");
  catch_value = saved;
}

TEST_F(DebuggerTest, HoverResolvesMemberAndIndexPathsWithoutExecutingCode) {
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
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

  // Hover must work even when debugger eval is disabled (no compilation/execution).
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 0;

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

  EXPECT_TRUE(hover("a + b", err).is_null());
  EXPECT_TRUE(hover("parked_hover(1, 2)", err).is_null());
  EXPECT_TRUE(hover("loc_arr[99]", err).is_null());
  EXPECT_TRUE(hover("loc_map.missing", err).is_null());

  CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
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
          "int check_set_eval_blocked() { return catch(set_config(" +
          std::to_string(__RC_DEBUGGER_EVAL__) +
          ", 0)) != 0; }\n"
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
  EXPECT_EQ(run_fn("check_set_eval_blocked"), 1);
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
  std::remove(link_path);
  if (symlink("/etc", link_path) == 0) {
    DEFER { std::remove(link_path); };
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

TEST_F(DebuggerTest, SetVariableRefusesTRefAndFloatZeroIsFalsy) {
  svalue_t fzero{};
  fzero.type = T_REAL;
  fzero.u.real = 0.0;
  EXPECT_FALSE(dbg::lpc_value_is_true(&fzero));
  fzero.u.real = -0.0;
  EXPECT_FALSE(dbg::lpc_value_is_true(&fzero));
  fzero.u.real = 0.5;
  EXPECT_TRUE(dbg::lpc_value_is_true(&fzero));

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

  s.attached = true;
  s.authed = true;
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
  s.attached = false;
  s.authed = false;
  s.outq.clear();
  dbg::update_flags();
}

TEST_F(DebuggerTest, EvalProgramBreakoutDoesNotPoisonInheritFile) {
  if (inherit_file) {
    FREE(inherit_file);
    inherit_file = nullptr;
  }
  inherit_file_source.clear();

  std::string err;
  dbg::djson res = dbg::evaluate_object_request(
      {{"expression", "0) }); } inherit \"/no_such_eval_file\"; int x() { return ({ (0"}}, err);
  EXPECT_TRUE(res.is_null());
  EXPECT_FALSE(err.empty());
  EXPECT_EQ(inherit_file, nullptr);
  EXPECT_TRUE(inherit_file_source.empty());
}

TEST_F(DebuggerTest, InvalidatedEventTimingAndGating) {
  object_t* ob = LoadFixture("mixed x = 1;\nmixed *arr = ({ 10, 20 });\n", "dbgtest_inv_gate",
                             /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  svalue_t* arr_sv = fixture_global(ob, "arr");
  ASSERT_NE(arr_sv, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  s.stopped = true;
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

  // Watch evaluate (non-mutating object eval): response only, no invalidated event.
  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":2,"command":"evaluate","arguments":{"expression":"x + 1","context":"watch"}})");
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
  s.stopped = false;
  s.attached = false;
  s.authed = false;
  s.client_supports_invalidated = false;
  dbg::update_flags();
}

TEST_F(DebuggerTest, ProgramFreedEmitsUnverifiedBreakpointChangedEvent) {
  program_t* prog = compile_file("int bump() {\n  return 1 + 1;\n}\n", "dbgtest_unverify_on_free");
  ASSERT_NE(prog, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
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
  s.attached = false;
  dbg::update_flags();
}

TEST_F(DebuggerTest, EvalBreakoutGlobalsOverrideAndDirectivesBlocked) {
  object_t* ob = LoadFixture("int secret = 7;\nint foo() { return 1; }\n",
                             "dbgtest_eval_breakout", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  const char* breakout_exprs[] = {
      "1), 1 }); }\nint _evil_g = 99;\nint dummy() { return ({ (1",
      "foo()); }\nint foo() { return 42; }\nint dummy() { return ({ (1",
      "1), 1 }); }\nclass EvilCls { int x; }\nint dummy() { return ({ (1",
      "1), 1 }); }\npublic;\nint dummy() { return ({ (1",
      "1\n#include \"/single/master.lpc\"\n+ 1",
      "1\n#echo pwned\n+ 1",
      "1\n#line 999\n+ 1",
  };
  for (const char* expr : breakout_exprs) {
    std::string err;
    dbg::djson res =
        dbg::evaluate_object_request({{"object", "/dbgtest_eval_breakout"}, {"expression", expr}},
                                     err);
    EXPECT_TRUE(res.is_null()) << "expr unexpectedly compiled/ran: " << expr << " -> " << res;
    EXPECT_FALSE(err.empty()) << expr;
  }

  // Anonymous functions inside eval expressions must continue to work.
  std::string err;
  dbg::djson ok = dbg::evaluate_object_request(
      {{"object", "/dbgtest_eval_breakout"},
       {"expression", "evaluate(function(int x) { return x + 1; }, 41)"}},
      err);
  ASSERT_FALSE(ok.is_null()) << err;
  EXPECT_EQ(ok["result"].get<std::string>(), "42");
}

TEST_F(DebuggerTest, EvalPreservesNumVarargsAndLvalueState) {
  int const saved_num_varargs = num_varargs;
  int const saved_lv_owner_type = lv_owner_type;
  refed_t* const saved_lv_owner = lv_owner;

  num_varargs = 3;
  lv_owner_type = T_STRING;
  lv_owner = nullptr;

  std::string err;
  dbg::djson res = dbg::evaluate_object_request({{"expression", "({ 10, 20 })"}}, err);
  EXPECT_FALSE(res.is_null()) << err;
  EXPECT_EQ(num_varargs, 3);
  EXPECT_EQ(lv_owner_type, T_STRING);

  num_varargs = saved_num_varargs;
  lv_owner_type = saved_lv_owner_type;
  lv_owner = saved_lv_owner;
}

TEST_F(DebuggerTest, FailedEvalPreservesStoppedFrameRefsAndMapLock) {
  object_t* ob = LoadFixture("int probe(int x) {\n  return x;\n}\n", "dbgtest_ref_preserve");
  ASSERT_NE(ob, nullptr);
  function_t* fn = find_function(ob->prog, "probe");
  ASSERT_NE(fn, nullptr);
  int const findex = static_cast<int>(fn - ob->prog->function_table);

  control_stack_t* saved_csp = csp;
  svalue_t* saved_sp = sp;
  svalue_t* saved_fp = fp;
  program_t* saved_prog = current_prog;
  object_t* saved_ob = current_object;
  char* saved_pc = pc;

  sp = start_of_stack;
  sp->type = T_NUMBER;
  sp->subtype = 0;
  sp->u.number = 5;
  fp = sp;
  csp = control_stack;
  csp->framekind = FRAME_FUNCTION;
  csp->fr.table_index = findex;
  csp->ob = ob;
  csp->prog = ob->prog;
  csp->num_local_variables = 1;
  current_prog = ob->prog;
  current_object = ob;
  pc = ob->prog->program + fn->address;

  mapping_t* m = allocate_mapping(2);
  ASSERT_NE(m, nullptr);
  m->count |= MAP_LOCKED;

  ref_t* refp = make_ref();
  refp->csp = csp;
  refp->lvalue = sp;
  refp->sv.type = T_MAPPING;
  refp->sv.subtype = 0;
  refp->sv.u.map = m;
  m->ref++;

  svalue_t out = const0;
  std::string err;
  bool const ok = dbg::evaluate_in_frame(0, "1 / 0", &out, err);
  EXPECT_FALSE(ok);
  EXPECT_NE(refp->lvalue, nullptr) << "failed eval must not invalidate paused frame's ref_t";
  EXPECT_NE(m->count & MAP_LOCKED, 0) << "failed eval must not unlock paused frame's mapping";

  refp->ref = 0;
  kill_ref(refp);
  free_mapping(m);

  csp = saved_csp;
  sp = saved_sp;
  fp = saved_fp;
  current_prog = saved_prog;
  current_object = saved_ob;
  pc = saved_pc;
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

TEST_F(DebuggerTest, EvalCacheEvictsInheritedEntriesOnRecompileAndReplaceProgram) {
  const char* file = "data/dbgtest_eval_reload.lpc";
  {
    std::ofstream out(file);
    ASSERT_TRUE(out.good());
    out << "int val = 10;\nint read_val() { return 10; }\n";
  }
  object_t* ob = nullptr;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object("/data/dbgtest_eval_reload", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  ASSERT_NE(ob, nullptr);
  program_t* old_prog = ob->prog;
  ASSERT_NE(dbg::instruction_reference(old_prog, old_prog->program), "");
  ASSERT_EQ(dbg::g_session.prog_ids.count(old_prog), 1u);

  std::string err;
  dbg::djson r1 = dbg::evaluate_object_request(
      {{"object", "/data/dbgtest_eval_reload"}, {"expression", "read_val() + 1"}}, err);
  ASSERT_FALSE(r1.is_null()) << err;
  EXPECT_EQ(r1["result"].get<std::string>(), "11");
  ASSERT_FALSE(dbg::g_session.eval_cache.empty());
  EXPECT_TRUE(dbg::g_session.eval_cache.begin()->first.inherited);

  {
    std::ofstream out(file);
    out << "int val = 20;\nint read_val() { return 20; }\n";
  }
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

  // Inherited eval_cache entry must have been evicted so old_prog actually freed.
  EXPECT_EQ(dbg::g_session.prog_ids.count(old_prog), 0u)
      << "eval_cache pinned old_prog across recompile_object()";

  dbg::djson r2 = dbg::evaluate_object_request(
      {{"object", "/data/dbgtest_eval_reload"}, {"expression", "read_val() + 2"}}, err);
  ASSERT_FALSE(r2.is_null()) << err;
  EXPECT_EQ(r2["result"].get<std::string>(), "22");
  ASSERT_FALSE(dbg::g_session.eval_cache.empty());

  lpc_debugger_on_program_replaced(ob->prog);
  EXPECT_TRUE(dbg::g_session.eval_cache.empty());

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
  std::remove(file);
}

TEST_F(DebuggerTest, DebuggerTickPreservesPendingCloseWithinTimeoutAndCapsIt) {
  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  evutil_make_socket_nonblocking(pair[0]);
  evutil_make_socket_nonblocking(pair[1]);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);

  s.client = bev;
  s.authed = false;
  s.connect_time_ms = dbg::monotonic_ms() - (dbg::kAuthTimeoutSecs + 5) * 1000LL;
  s.pending_close = true;
  s.pending_close_since_ms = dbg::monotonic_ms();
  s.client_addr = "127.0.0.1";

  dbg::debugger_tick();
  EXPECT_EQ(s.client, bev) << "pending_close must not be aborted before drain deadline";
  EXPECT_TRUE(s.pending_close);

  s.pending_close_since_ms = dbg::monotonic_ms() - dbg::kPendingCloseTimeoutMs - 50;
  dbg::debugger_tick();
  EXPECT_EQ(s.client, nullptr) << "unresponsive pending_close must be reaped after deadline";
  EXPECT_FALSE(s.pending_close);

  evutil_closesocket(pair[1]);
  event_base_free(tmp_base);
}

TEST_F(DebuggerTest, ShadowedGlobalsResolveToDerivedInHoverSetVariableAndEval) {
  const char* pfile = "data/dbgtest_shadow_parent.lpc";
  {
    std::ofstream out(pfile);
    ASSERT_TRUE(out.good());
    out << "private int secret = 10;\nint pub_x = 1;\n";
  }
  object_t* cob = LoadFixture(
      "inherit \"/data/dbgtest_shadow_parent\";\n"
      "private int secret = 99;\n"
      "int pub_x = 2;\n"
      "int get_secret() { return secret; }\n",
      "dbgtest_shadow_child", /*callcreate=*/true);
  ASSERT_NE(cob, nullptr);

  // Evaluate reads child's private secret (99), not parent's (10).
  std::string err;
  dbg::djson ev =
      dbg::evaluate_object_request({{"object", "/dbgtest_shadow_child"}, {"expression", "secret"}},
                                   err);
  ASSERT_FALSE(ev.is_null()) << err;
  EXPECT_EQ(ev["result"].get<std::string>(), "99");

  // setVariable modifies child's private secret (99 -> 555) and pub_x (2 -> 222).
  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, cob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  dbg::djson sv1 = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "secret"}, {"value", "555"}}, err);
  ASSERT_FALSE(sv1.is_null()) << err;
  dbg::djson sv2 = dbg::set_variable_request(
      {{"variablesReference", href}, {"name", "pub_x"}, {"value", "222"}}, err);
  ASSERT_FALSE(sv2.is_null()) << err;

  dbg::djson ev_after =
      dbg::evaluate_object_request({{"object", "/dbgtest_shadow_child"},
                                    {"expression", "get_secret() * 1000 + pub_x"}},
                                   err);
  ASSERT_FALSE(ev_after.is_null()) << err;
  EXPECT_EQ(ev_after["result"].get<std::string>(), "555222");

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

  std::remove(pfile);
}

TEST_F(DebuggerTest, NullFrameIdTreatedAsOmittedAndCoroutineStackPaginates) {
  auto& s = dbg::g_session;
  bool const was_attached = s.attached;
  bool const was_authed = s.authed;
  bool const was_stopped = s.stopped;
  bool const was_in_hook = s.in_hook;
  s.attached = true;
  s.authed = true;
  s.stopped = false;
  s.in_hook = false;

  s.outq.clear();
  dbg::dispatch_message(
      R"({"type":"request","seq":1,"command":"evaluate","arguments":{"expression":"6 + 7","frameId":null,"context":"repl"}})");
  ASSERT_FALSE(s.outq.empty());
  dbg::djson r1 = dbg::djson::parse(s.outq.back());
  EXPECT_TRUE(r1["success"].get<bool>()) << r1.dump();
  EXPECT_EQ(r1["body"]["result"].get<std::string>(), "13");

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
  s.attached = was_attached;
  s.authed = was_authed;
  s.stopped = was_stopped;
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

  svalue_t out = const0;
  std::string err;
  ASSERT_TRUE(dbg::evaluate_in_frame(0, "x + y", &out, err)) << err;
  EXPECT_EQ(out.u.number, 25);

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

    svalue_t out = const0;
    std::string err;
    ASSERT_TRUE(dbg::evaluate_in_frame(fid, "x + y", &out, err)) << err;
    EXPECT_EQ(out.u.number, 25);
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

  bool const was_attached = s.attached;
  bool const was_authed = s.authed;
  s.attached = true;
  s.authed = true;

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

  // Part C: nested debugger evaluate() with s.in_eval=true preserves armed stepping.
  s.step_mode = dbg::StepMode::kOver;
  s.step_depth = 0;
  dbg::update_flags();
  std::string err;
  dbg::djson ev = dbg::evaluate_object_request(
      {{"object", "/dbgtest_step_leak"}, {"expression", "caught_eval()"}}, err);
  ASSERT_FALSE(ev.is_null()) << err;
  EXPECT_EQ(s.step_mode, dbg::StepMode::kOver);

  s.step_mode = dbg::StepMode::kNone;
  s.attached = was_attached;
  s.authed = was_authed;
  dbg::update_flags();
}

TEST_F(DebuggerTest, EvalCacheClearsOnSimulEfunDestructReload) {
  ASSERT_NE(simul_efun_ob, nullptr);
  object_t* ob = LoadFixture("int ping() { return 1; }\n", "dbgtest_se_reload");
  ASSERT_NE(ob, nullptr);

  std::string err;
  dbg::djson r = dbg::evaluate_object_request(
      {{"object", "/dbgtest_se_reload"}, {"expression", "ping() + 2"}}, err);
  ASSERT_FALSE(r.is_null()) << err;
  EXPECT_EQ(r["result"].get<std::string>(), "3");
  ASSERT_FALSE(dbg::g_session.eval_cache.empty());

  {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(simul_efun_ob);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "destruct_object(simul_efun_ob) threw";
    }
    pop_context(&econ);
  }

  EXPECT_TRUE(dbg::g_session.eval_cache.empty())
      << "destruct_object(simul_efun_ob) must clear eval_cache";
}

TEST_F(DebuggerTest, RecompileObjectBindsNewGenerationWhenLinesMoveDownWithSurvivingOldProg) {
  const char* bfile = "data/dbgtest_gen_base.lpc";
  const char* cfile = "data/dbgtest_gen_child.lpc";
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
  std::remove(bfile);
  std::remove(cfile);
}

TEST_F(DebuggerTest, InheritedPrivateVariableDoesNotShadowInheritedPublic) {
  const char* pfile = "data/dbgtest_pub_base.lpc";
  const char* mfile = "data/dbgtest_priv_mix.lpc";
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

  std::string err;
  dbg::djson ev_x = dbg::evaluate_object_request(
      {{"object", "/dbgtest_priv_shadow_fix"}, {"expression", "x"}}, err);
  ASSERT_FALSE(ev_x.is_null()) << err;
  EXPECT_EQ(ev_x["result"].get<std::string>(), "10")
      << "indirect private x in mixin must not shadow visible inherited public x";

  // Indirect private with no visible namesake remains inspectable.
  dbg::djson ev_priv = dbg::evaluate_object_request(
      {{"object", "/dbgtest_priv_shadow_fix"}, {"expression", "only_priv"}}, err);
  ASSERT_FALSE(ev_priv.is_null()) << err;
  EXPECT_EQ(ev_priv["result"].get<std::string>(), "77");

  // setVariable on object handle targets public x (10), updating read_x(), not mixin's private x.
  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, cob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  dbg::djson sv =
      dbg::set_variable_request({{"variablesReference", href}, {"name", "x"}, {"value", "123"}}, err);
  ASSERT_FALSE(sv.is_null()) << err;
  dbg::djson ev_fn = dbg::evaluate_object_request(
      {{"object", "/dbgtest_priv_shadow_fix"}, {"expression", "read_x()"}}, err);
  ASSERT_FALSE(ev_fn.is_null()) << err;
  EXPECT_EQ(ev_fn["result"].get<std::string>(), "123");

  // Hover in frame also sees 123 (visible x), not 99 (mixin private x).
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

  std::remove(pfile);
  std::remove(mfile);
}

TEST_F(DebuggerTest, TransportOverflowDrainAndPendingCloseGuard) {
  auto& s = dbg::g_session;
  struct event_base* tmp_base = event_base_new();
  ASSERT_NE(tmp_base, nullptr);
  evutil_socket_t pair[2] = {-1, -1};
#ifdef _WIN32
  ASSERT_EQ(evutil_socketpair(AF_INET, SOCK_STREAM, 0, pair), 0);
#else
  ASSERT_EQ(evutil_socketpair(AF_UNIX, SOCK_STREAM, 0, pair), 0);
#endif
  evutil_make_socket_nonblocking(pair[0]);
  evutil_make_socket_nonblocking(pair[1]);
  struct bufferevent* bev = bufferevent_socket_new(tmp_base, pair[0], BEV_OPT_CLOSE_ON_FREE);
  ASSERT_NE(bev, nullptr);

  s.client = bev;
  s.authed = true;
  s.attached = true;
  s.pending_close = false;
  s.force_close = false;

  bufferevent_write(bev, "stale-payload", 13);
  ASSERT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 13u);

  s.in_transport_callback = true;
  dbg::transport_kill_client(false);
  s.in_transport_callback = false;

  EXPECT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 0u)
      << "frozen bufev->output must still drain via evbuffer_unfreeze()";
  EXPECT_TRUE(s.pending_close);
  EXPECT_TRUE(s.force_close);

  // transport_send() must drop subsequent messages while pending_close is true.
  dbg::send_event("invalidated", dbg::djson::object());
  EXPECT_EQ(evbuffer_get_length(bufferevent_get_output(bev)), 0u);

  // enter_stopped() must refuse to spin when pending_close is already armed.
  dbg::enter_stopped("pause", nullptr, nullptr, nullptr);
  EXPECT_FALSE(s.stopped);

  // Re-buffer bytes and verify transport_shutdown() flushes across the socket via unfreeze.
  s.pending_close = false;
  s.force_close = false;
  bufferevent_write(bev, "bye", 3);
  dbg::transport_shutdown();
  EXPECT_EQ(s.client, nullptr);

  char rbuf[16]{};
  int const got = recv(pair[1], rbuf, sizeof(rbuf), 0);
  EXPECT_EQ(got, 3);
  EXPECT_EQ(std::string(rbuf, got > 0 ? static_cast<size_t>(got) : 0), "bye");

  s.attached = false;
  s.authed = false;
  s.pending_close = false;
  s.force_close = false;
  evutil_closesocket(pair[1]);
  event_base_free(tmp_base);
}

namespace {
int g_test_err_handler_runs = 0;
void test_count_err_handler() { g_test_err_handler_runs++; }
}  // namespace

TEST_F(DebuggerTest, NonPlainStackSlotsRejectedInEvalAndSetVariable) {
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

  // Even when a top-level frame itself contains a T_ERROR_HANDLER slot, eval and setVariable
  // refuse to copy/overwrite it.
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

  svalue_t out = const0;
  std::string err;
  ASSERT_TRUE(dbg::evaluate_in_frame(0, "a + 1", &out, err)) << err;
  EXPECT_EQ(out.u.number, 43);
  EXPECT_EQ(g_test_err_handler_runs, 0) << "eval must never copy or free T_ERROR_HANDLER slots";

  dbg::djson sc2 = dbg::build_scopes(0);
  int args_ref = 0;
  for (const auto& sc : sc2["scopes"]) {
    if (sc["name"].get<std::string>() == "Arguments") {
      args_ref = sc["variablesReference"].get<int>();
    }
  }
  ASSERT_GT(args_ref, 0);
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

TEST_F(DebuggerTest, PreprocessorDefineBombRejectedInDebuggerEval) {
  object_t* ob = LoadFixture("int val = 5;\n", "dbgtest_pp_bomb", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  const char* blocked[] = {
      "#define M0 1+1\n#define M1 M0+M0\nM1",
      "#undef SOME_MACRO\n1",
      "#if 0\n#include \"/single/master.lpc\"\n#endif\n1",
      "#pragma strict_types\n1",
      "#warn nope\n1",
      "#error nope\n1",
  };
  for (const char* expr : blocked) {
    std::string err;
    dbg::djson res =
        dbg::evaluate_object_request({{"object", "/dbgtest_pp_bomb"}, {"expression", expr}}, err);
    EXPECT_TRUE(res.is_null()) << "directive unexpectedly compiled: " << expr;
    EXPECT_FALSE(err.empty());
  }

  // Lambdas and ordinary expressions remain functional.
  std::string err;
  dbg::djson ok = dbg::evaluate_object_request(
      {{"object", "/dbgtest_pp_bomb"}, {"expression", "evaluate((: val + 3 :))"}}, err);
  ASSERT_FALSE(ok.is_null()) << err;
  EXPECT_EQ(ok["result"].get<std::string>(), "8");
}

TEST_F(DebuggerTest, BreakpointExpressionCapsAndLinearLogpoint) {
  object_t* ob = LoadFixture("int bump() {\n  return 1;\n}\n", "dbgtest_bp_expr_caps");
  ASSERT_NE(ob, nullptr);

  std::string too_long_expr(dbg::kMaxBpExprBytes + 1, '1');
  std::string too_long_hit(dbg::kMaxHitConditionBytes + 1, '9');
  std::string too_long_fn(dbg::kMaxFuncBpNameBytes + 1, 'a');

  dbg::djson sb = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_bp_expr_caps"}}},
       {"breakpoints", dbg::djson::array({
                           {{"line", 2}, {"hitCondition", too_long_hit}},
                           {{"line", 2}, {"condition", too_long_expr}},
                           {{"line", 2}, {"logMessage", too_long_expr}},
                       })}});
  ASSERT_EQ(sb["breakpoints"].size(), 3u);
  for (size_t i = 0; i < 3; i++) {
    EXPECT_FALSE(sb["breakpoints"][i]["verified"].get<bool>());
    EXPECT_TRUE(sb["breakpoints"][i].contains("message"));
  }
  const auto& stored = dbg::g_session.bps["dbgtest_bp_expr_caps"];
  ASSERT_EQ(stored.size(), 3u);
  EXPECT_TRUE(stored[0].hit_condition.empty());
  EXPECT_TRUE(stored[1].condition.empty());
  EXPECT_TRUE(stored[2].log_message.empty());
  EXPECT_TRUE(stored[2].compiled_log_expr.empty());

  dbg::djson sfb = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", too_long_fn}},
                                          {{"name", "bump"}, {"condition", too_long_expr}}})}});
  ASSERT_EQ(sfb["breakpoints"].size(), 2u);
  EXPECT_FALSE(sfb["breakpoints"][0]["verified"].get<bool>());
  EXPECT_FALSE(sfb["breakpoints"][1]["verified"].get<bool>());
  ASSERT_EQ(dbg::g_session.fbps.size(), 2u);
  EXPECT_TRUE(dbg::g_session.fbps[0].name.empty());
  EXPECT_TRUE(dbg::g_session.fbps[1].bp.condition.empty());

  // Pathological unmatched '{' and unclosed-quote sequences compile logpoint in O(N).
  std::string nasty;
  for (int i = 0; i < 1000; i++) {
    nasty += "{\"";
  }
  nasty += "ok={{z}} val={1+2}";
  dbg::djson log_res = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_bp_expr_caps"}}},
       {"breakpoints", dbg::djson::array({{{"line", 2}, {"logMessage", nasty}}})}});
  ASSERT_EQ(log_res["breakpoints"].size(), 1u);
  EXPECT_TRUE(log_res["breakpoints"][0]["verified"].get<bool>());
  const auto& log_bp = dbg::g_session.bps["dbgtest_bp_expr_caps"][0];
  EXPECT_NE(log_bp.compiled_log_expr.find("${1+2}"), std::string::npos);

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
  bool const old_attached = s.attached;
  bool const old_authed = s.authed;
  std::string const old_root = s.local_root;
  int const old_pre_auth_msgs = s.pre_auth_msgs;
  DEFER {
    s.attached = old_attached;
    s.authed = old_authed;
    s.local_root = old_root;
    s.pre_auth_msgs = old_pre_auth_msgs;
    dbg::update_flags();
  };
  s.attached = true;
  s.authed = true;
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
    auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
    DEFER { CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval; };
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;
    std::string eval_err;
    std::string const too_long_eval(dbg::kMaxEvalExprBytes + 1, '1');
    dbg::djson eval_res =
        dbg::evaluate_object_request({{"expression", too_long_eval}}, eval_err);
    EXPECT_TRUE(eval_res.is_null());
    EXPECT_NE(eval_err.find("expression exceeds maximum length"), std::string::npos);

    // Constant folding ("a" + ({ "b", "c" })[0]) leaves a nullptr hole in
    // A_STRINGS; both failed-compile clean_parser() and epilog()->free_prog()
    // must handle holes without dereferencing null in free_string().
    eval_err.clear();
    eval_res = dbg::evaluate_object_request({{"expression", "\"a\" + ({ \"b\", \"c\" })[0] )"}},
                                            eval_err);
    EXPECT_TRUE(eval_res.is_null());
    EXPECT_FALSE(eval_err.empty());

    eval_err.clear();
    eval_res = dbg::evaluate_object_request({{"expression", "\"a\" + ({ \"b\", \"c\" })[0]"}},
                                            eval_err);
    EXPECT_FALSE(eval_res.is_null()) << eval_err;
    EXPECT_EQ(eval_res["result"].get<std::string>(), "\"ab\"");
    dbg::eval_cache_clear();

    program_t* hole_prog =
        compile_file("string f() { return \"a\" + ({ \"b\", \"c\" })[0]; }\n",
                     "__dbgtest_string_hole");
    ASSERT_NE(hole_prog, nullptr);
    for (unsigned short i = 0; i < hole_prog->num_strings; ++i) {
      EXPECT_NE(hole_prog->strings[i], nullptr) << "slot " << i;
    }
    free_prog(&hole_prog);

    for (const char* bad_switch : {
             "catch { switch(0) { case \"a\": case 999999999: ; } }",
             "catch { switch(0) { case \"a\": case ..5: ; } }",
             "catch { switch(0) { default: default: ; } }",
         }) {
      eval_err.clear();
      eval_res = dbg::evaluate_object_request({{"expression", bad_switch}}, eval_err);
      EXPECT_TRUE(eval_res.is_null()) << bad_switch;
      EXPECT_FALSE(eval_err.empty()) << bad_switch;
    }

    std::string heredoc_block;
    heredoc_block.reserve(11020);
    heredoc_block += "@@E\n";
    heredoc_block.append(11000, '\n');
    heredoc_block += "E\n";
    std::string const ref_wrap_expr =
        "0 ? ({ \"x\", \"\", \"z\", " + heredoc_block + ", " + heredoc_block + ", " +
        heredoc_block + ", \"\" + (\"\" + \"x\") }) : \"ok\"";
    eval_err.clear();
    eval_res = dbg::evaluate_object_request({{"expression", ref_wrap_expr}}, eval_err);
    EXPECT_FALSE(eval_res.is_null()) << eval_err;
    if (!eval_res.is_null()) {
      EXPECT_EQ(eval_res["result"].get<std::string>(), "\"ok\"");
    }
    dbg::eval_cache_clear();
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
      (void)compile_file(ovl_unwind_src, "__dbgtest_yylmax_unwind");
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

TEST_F(DebuggerTest, DebuggerEvalSkipsGetIncludePathAndPinsContextProg) {
  // 1. init_include_path() skips APPLY_GET_INCLUDE_PATH when g_compile.debugger_eval is true,
  // preserving apply_ret_value instead of executing master::get_include_path().
  free_svalue(&apply_ret_value, "DebuggerTest");
  apply_ret_value.type = T_NUMBER;
  apply_ret_value.subtype = 0;
  apply_ret_value.u.number = 987654;
  bool const prev_eval = g_compile.debugger_eval;
  g_compile.vm_context = &g_driver_vm_context;
  g_compile.debugger_eval = true;
  current_file = make_shared_string("/clone/mgip1");
  init_include_path();
  EXPECT_EQ(apply_ret_value.type, T_NUMBER);
  EXPECT_EQ(apply_ret_value.u.number, 987654);

  // Sanity: without debugger_eval, master::get_include_path("/clone/mgip1") runs.
  g_compile.debugger_eval = false;
  init_include_path();
  EXPECT_EQ(apply_ret_value.type, T_ARRAY);

  deinit_include_path();
  free_string(current_file);
  current_file = nullptr;
  g_compile.debugger_eval = prev_eval;
  free_svalue(&apply_ret_value, "DebuggerTest");
  apply_ret_value = const0;

  // 2. Parked coroutine whose owner was recompiled (ctx_prog != ob->prog) safely evaluates
  // and does not retain a freed ctx_prog in eval_cache after coroutine teardown.
  const char* file = "data/dbgtest_coro_ctx_pin.lpc";
  DEFER { std::remove(file); };
  {
    std::ofstream out(file);
    ASSERT_TRUE(out.good());
    out << "promise p;\n"
           "void create() { p = promise_create(); }\n"
           "int tag() { return 100; }\n"
           "async int sleeper(int seed) {\n"
           "  await p;\n"
           "  return seed + tag();\n"
           "}\n";
  }
  auto saved_port = CONFIG_INT(__RC_DEBUGGER_PORT__);
  CONFIG_INT(__RC_DEBUGGER_PORT__) = 4711;
  object_t* ob = nullptr;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      ob = load_object("/data/dbgtest_coro_ctx_pin", 1);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
  ASSERT_NE(ob, nullptr);
  program_t* old_prog = ob->prog;
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call(5).apply("sleeper", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "sleeper threw";
    }
    pop_context(&econ);
  }

  // Recompile ob with v2 so ob->prog != old_prog, leaving the parked coroutine's old_prog at ref=1.
  {
    std::ofstream out(file);
    ASSERT_TRUE(out.good());
    out << "promise p;\n"
           "void create() { p = promise_create(); }\n"
           "int tag() { return 200; }\n"
           "async int sleeper(int seed) {\n"
           "  await p;\n"
           "  return seed + tag();\n"
           "}\n";
  }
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
  ASSERT_NE(ob->prog, old_prog);

  dbg::djson threads = dbg::build_threads();
  int tid = -1;
  for (const auto& t : threads["threads"]) {
    if (t["name"].get<std::string>().find("sleeper") != std::string::npos) {
      tid = t["id"].get<int>();
      break;
    }
  }
  ASSERT_GT(tid, 1);

  std::string err;
  dbg::djson res = dbg::evaluate_request(
      {{"frameId", dbg::kCoroFrameBase + tid}, {"expression", "seed + tag()"}, {"context", "repl"}},
      err);
  ASSERT_FALSE(res.is_null()) << err;
  EXPECT_EQ(res["result"].get<std::string>(), "205");
  ASSERT_FALSE(dbg::g_session.eval_cache.empty());

  // Destroying ob abandons the parked coroutine (freeing old_prog), which must evict its entry.
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      destruct_object(ob);
      remove_destructed_objects();
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
  }
  EXPECT_TRUE(dbg::g_session.eval_cache.empty());
  std::remove(file);
}

TEST_F(DebuggerTest, RunCaughtPreservesMudlibErrorRestrictDestructAndHeartbeat) {
  object_t* ob = LoadFixture("int val = 1;\n", "dbgtest_runcaught_globals");
  ASSERT_NE(ob, nullptr);

  object_t* const orig_restrict = hook_get_restrict_destruct();
  int const orig_num_obs = hook_get_num_objects_this_thread();
  int const orig_num_err = hook_get_num_error();
  int const orig_mud_err = hook_get_num_mudlib_error();
  object_t* const orig_hb = g_current_heartbeat_obj;

  hook_set_restrict_destruct(ob);
  hook_set_num_objects_this_thread(3);
  hook_set_num_error(1);
  hook_set_num_mudlib_error(1);
  g_current_heartbeat_obj = ob;

  std::string err;
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", "/dbgtest_runcaught_globals"}, {"expression", "1 / 0"}}, err);
  EXPECT_TRUE(res.is_null());

  EXPECT_EQ(hook_get_restrict_destruct(), ob);
  EXPECT_EQ(hook_get_num_objects_this_thread(), 3);
  EXPECT_EQ(hook_get_num_error(), 1);
  EXPECT_EQ(hook_get_num_mudlib_error(), 1);
  EXPECT_EQ(g_current_heartbeat_obj, ob);

  hook_set_restrict_destruct(orig_restrict);
  hook_set_num_objects_this_thread(orig_num_obs);
  hook_set_num_error(orig_num_err);
  hook_set_num_mudlib_error(orig_mud_err);
  g_current_heartbeat_obj = orig_hb;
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

TEST_F(DebuggerTest, LogpointReverseDpLinearOnEscapedQuotesAndExactOnEdgeCases) {
  object_t* ob = LoadFixture("int bump() {\n  return 1;\n}\n", "dbgtest_logpoint_dp");
  ASSERT_NE(ob, nullptr);

  // Adversarial escaped-quote witnesses (~8100 chars): must complete in O(N) time.
  std::string s_witness = "{'" ;
  for (int i = 0; i < 2700; i++) {
    s_witness += "\\'{";
  }
  s_witness += "a'";

  std::string d_witness = "{\"";
  for (int i = 0; i < 2700; i++) {
    d_witness += "\\\"{";
  }
  d_witness += "a\"";

  auto& s = dbg::g_session;
  auto set_log = [&](const std::string& msg) {
    dbg::djson r = dbg::set_breakpoints_request(
        {{"source", {{"path", "/dbgtest_logpoint_dp"}}},
         {"breakpoints", dbg::djson::array({{{"line", 2}, {"logMessage", msg}}})}});
    EXPECT_TRUE(r["breakpoints"][0]["verified"].get<bool>()) << msg;
    return s.bps["dbgtest_logpoint_dp"][0].compiled_log_expr;
  };

  EXPECT_EQ(set_log(s_witness)[0], '`');
  EXPECT_EQ(set_log(d_witness)[0], '`');
  EXPECT_EQ(set_log("{\"a\\\"}\"}"), "`${\"a\\\"}\"}`");
  EXPECT_EQ(set_log("{\"a\\\\\"}"), "`${\"a\\\\\"}`");
  EXPECT_EQ(set_log("{}"), "`${}`");
  EXPECT_EQ(set_log("{{a}} {1+2}"), "`{a} ${1+2}`");
  EXPECT_EQ(set_log("{\"unclosed {x}"), "`{\"unclosed ${x}`");
}

TEST_F(DebuggerTest, ScanProgGlobalsMemoizesDiamondInheritance) {
  // 16-level diamond DAG (2^16 = 65536 paths if unmemoized) plus left holder defining `target`.
  std::vector<std::string> files;
  std::vector<object_t*> obs;
  DEFER {
    for (const std::string& f : files) {
      std::remove(f.c_str());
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
    std::remove(f.c_str());
  }
}

TEST_F(DebuggerTest, SetBreakpointsRejectsOversizedRequestArraysBeforeUnbinding) {
  object_t* ob = LoadFixture("int alpha() {\n  return 1;\n}\n", "dbgtest_req_cap");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  bool const was_attached = s.attached;
  bool const was_authed = s.authed;
  s.attached = true;
  s.authed = true;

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
  s.attached = was_attached;
  s.authed = was_authed;
  dbg::update_flags();
}

TEST_F(DebuggerTest, DebuggerEvalBlocksLocalFunctionRefAndOobFunctionIndex) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER { CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval; };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob_noinit = LoadFixture("int helper() {\n  return 7;\n}\n", "dbgtest_fn_idx_noinit");
  ASSERT_NE(ob_noinit, nullptr);
  ASSERT_NE(ob_noinit->prog, nullptr);
  int const oob_idx =
      ob_noinit->prog->last_inherited + ob_noinit->prog->num_functions_defined;
  EXPECT_EQ(get_function_at_index(ob_noinit->prog, oob_idx, nullptr, nullptr).first, nullptr);

  object_t* ob = LoadFixture(
      "int g = 42;\n"
      "void set_g(int v) { g = v; }\n"
      "int get_g() { return g; }\n",
      "dbgtest_fn_idx_init", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call(99).apply("set_g", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "set_g threw";
    }
    pop_context(&econ);
  }

  std::string err;
  dbg::djson ok1 = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "get_g()"}}, err);
  ASSERT_FALSE(ok1.is_null()) << err;
  EXPECT_EQ(ok1["result"].get<std::string>(), "99");

  dbg::djson ok2 = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "evaluate((: get_g :))"}}, err);
  ASSERT_FALSE(ok2.is_null()) << err;
  EXPECT_EQ(ok2["result"].get<std::string>(), "99");

  const char* blocked[] = {
      "(: __dbg_eval :)",
      "evaluate((: __dbg_eval :))",
      "__dbg_eval",
      "__dbg_eval()",
      "function() { bogus(); return (: bogus :); }",
      "function() { int x = 1; x(); }",
  };
  for (const char* expr : blocked) {
    err.clear();
    dbg::djson bad =
        dbg::evaluate_object_request({{"object", ob->obname}, {"expression", expr}}, err);
    EXPECT_TRUE(bad.is_null()) << "expr unexpectedly succeeded: " << expr << " -> " << bad.dump();
    EXPECT_FALSE(err.empty()) << "missing error for: " << expr;

    err.clear();
    dbg::djson bad_noinit = dbg::evaluate_object_request(
        {{"object", ob_noinit->obname}, {"expression", expr}}, err);
    EXPECT_TRUE(bad_noinit.is_null())
        << "noinit expr unexpectedly succeeded: " << expr << " -> " << bad_noinit.dump();
  }

  // Re-check initialized global was never reset by re-running __INIT.
  err.clear();
  dbg::djson check_g = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "get_g()"}}, err);
  ASSERT_FALSE(check_g.is_null()) << err;
  EXPECT_EQ(check_g["result"].get<std::string>(), "99");
}

TEST_F(DebuggerTest, DebuggerEvalSkipsGlobalIncludeAndBlocksFilenameInjection) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    free_svalue(&apply_ret_value, "DebuggerTest");
    apply_ret_value = const0;
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture("int ok() { return 1; }\n", "dbgtest_no_glf");
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  free_svalue(&apply_ret_value, "DebuggerTest");
  apply_ret_value.type = T_NUMBER;
  apply_ret_value.subtype = 0;
  apply_ret_value.u.number = 987654;

  dbg::eval_cache_clear();
  std::string err;
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "1 + 1"}}, err);
  ASSERT_FALSE(res.is_null()) << err;
  EXPECT_EQ(res["result"].get<std::string>(), "2");
  EXPECT_EQ(apply_ret_value.type, T_NUMBER);
  EXPECT_EQ(apply_ret_value.u.number, 987654);

  err.clear();
  dbg::djson pp = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "#define DBG_X 1\nDBG_X"}}, err);
  EXPECT_TRUE(pp.is_null());

  const char* orig_filename = ob->prog->filename;
  const char* evil_filename = make_shared_string("data/bad\"; #define DBG_INJ 123\n//.lpc");
  DEFER {
    dbg::eval_cache_clear();
    ob->prog->filename = orig_filename;
    free_string(evil_filename);
  };
  ob->prog->filename = evil_filename;
  dbg::eval_cache_clear();

  err.clear();
  dbg::djson res_evil = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "1 + 1"}}, err);
  ASSERT_FALSE(res_evil.is_null()) << err;
  EXPECT_EQ(res_evil["result"].get<std::string>(), "2");

  err.clear();
  dbg::djson res_inj = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "DBG_INJ"}}, err);
  EXPECT_TRUE(res_inj.is_null());
}

TEST_F(DebuggerTest, DebuggerEvalPreservesOutoftimeAndHookEvalState) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int hits = 0;\n"
      "int spin() {\n"
      "  int i = 0;\n"
      "  while (1) {\n"
      "    i++;\n"
      "  }\n"
      "  return i;\n"
      "}\n",
      "dbgtest_eval_timer");
  ASSERT_NE(ob, nullptr);

  outoftime = 1;
  std::string err;
  dbg::djson ok = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "1 + 1"}}, err);
  ASSERT_FALSE(ok.is_null()) << err;
  EXPECT_EQ(ok["result"].get<std::string>(), "2");
  EXPECT_EQ(outoftime, 1);
  eval_budget_reset();

  hooks_restore_eval_state(HookEvalState{123, 456, 1, 0});
  EvalLimitSnapshot const snap = eval_limit_save();
  EXPECT_EQ(hooks_eval_credit(), 0);
  EXPECT_EQ(g_hook_eval_active, 0);
  EXPECT_GT(snap.hook_state.saved_at_ns, 0);
  set_eval(10000);
  eval_limit_restore(snap);
  EXPECT_EQ(hooks_eval_credit(), 123);
  EXPECT_EQ(g_hook_eval_active, 1);
  HookEvalState const restored = hooks_save_and_clear_eval_state();
  EXPECT_EQ(restored.credit, 123);
  EXPECT_EQ(restored.allow_used, 456);
  EXPECT_EQ(restored.exempt, 1);

#ifdef __linux__
  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };

  dbg::djson bp_res = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_eval_timer"}}},
       {"breakpoints", dbg::djson::array({{{"line", 5}, {"condition", "++hits < 0"}}})}});
  ASSERT_EQ(bp_res["breakpoints"].size(), 1u);
  ASSERT_TRUE(bp_res["breakpoints"][0]["verified"].get<bool>());
  s.break_uncaught = true;
  dbg::update_flags();

  bool threw = false;
  for (int iter = 0; iter < 10; iter++) {
    s.last_error.clear();
    dbg::djson before_res = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "hits"}}, err);
    ASSERT_FALSE(before_res.is_null()) << err;
    int64_t const hits_before = std::stoll(before_res["result"].get<std::string>());

    threw = false;
    error_context_t econ{};
    save_context(&econ);
    try {
      set_eval(static_cast<uint64_t>(2000 + iter * 500));
      vm::Call().apply("spin", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      threw = true;
    }
    pop_context(&econ);
    int const expired = outoftime;
    std::string const err_text = s.last_error;
    set_eval(0);
    eval_budget_reset();
    EXPECT_TRUE(threw) << "iter=" << iter;
    EXPECT_EQ(expired, 1) << "iter=" << iter;
    EXPECT_NE(err_text.find("Too long evaluation"), std::string::npos) << err_text;
    err.clear();
    dbg::djson hits_res = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "hits"}}, err);
    ASSERT_FALSE(hits_res.is_null()) << err;
    EXPECT_GT(std::stoll(hits_res["result"].get<std::string>()), hits_before) << "iter=" << iter;
  }
#endif
}

TEST_F(DebuggerTest, RunCaughtTracksSavedCatchValueInCheckMemory) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    free_svalue(&catch_value, "DebuggerTest catch_value");
    catch_value = const1;
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture("int ping() { return 1; }\n", "dbgtest_catch_val");
  ASSERT_NE(ob, nullptr);

  array_t* arr = allocate_empty_array(2);
  arr->item[0].type = T_NUMBER;
  arr->item[0].subtype = 0;
  arr->item[0].u.number = 111;
  arr->item[1].type = T_NUMBER;
  arr->item[1].subtype = 0;
  arr->item[1].u.number = 222;
  free_svalue(&catch_value, "DebuggerTest catch_value");
  catch_value.type = T_ARRAY;
  catch_value.subtype = 0;
  catch_value.u.arr = arr;

  std::string err;
#if defined(DEBUGMALLOC) && defined(DEBUGMALLOC_EXTENSIONS)
  dbg::djson mem_res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "check_memory(4)"}}, err);
  ASSERT_FALSE(mem_res.is_null()) << err;
  EXPECT_EQ(mem_res["result"].get<std::string>().find("Bad ref count"), std::string::npos)
      << mem_res.dump();
#else
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "({ 1, 2 })"}}, err);
  ASSERT_FALSE(res.is_null()) << err;
#endif
  EXPECT_EQ(catch_value.type, T_ARRAY);
  EXPECT_EQ(catch_value.u.arr, arr);
  EXPECT_EQ(arr->ref, 1);
  EXPECT_EQ(arr->item[0].u.number, 111);
  EXPECT_EQ(arr->item[1].u.number, 222);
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
  bool const was_attached = s.attached;
  s.attached = true;
  DEFER {
    dbg::breakpoints_clear_all();
    s.attached = was_attached;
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
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_PORT__) = saved_port;
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
  };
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

  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 0;
  std::string err;
  dbg::djson ok = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", "a->a"}}, err);
  ASSERT_FALSE(ok.is_null()) << err;

  std::string deep = "a";
  for (int i = 0; i < 70; i++) {
    deep += "->a";
  }
  err.clear();
  dbg::djson bad_deep = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", deep}}, err);
  EXPECT_TRUE(bad_deep.is_null());
  EXPECT_EQ(err, "hover path too deep");

  err.clear();
  dbg::djson bad_len = dbg::evaluate_request(
      {{"frameId", frame_id}, {"context", "hover"}, {"expression", std::string(5000, 'a')}}, err);
  EXPECT_TRUE(bad_len.is_null());
  EXPECT_EQ(err, "hover expression too long");
}

TEST_F(DebuggerTest, DebuggerEvalBlocksTargetDefinedDbgEvalAndEfunOverride) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    free_svalue(&apply_ret_value, "DebuggerTest");
    apply_ret_value = const0;
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int g = 42;\n"
      "void set_g(int v) { g = v; }\n"
      "int get_g() { return g; }\n"
      "int __dbg_eval() { return 777; }\n",
      "dbgtest_target_dbg_eval", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call(99).apply("set_g", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      FAIL() << "set_g threw";
    }
    pop_context(&econ);
  }

  free_svalue(&apply_ret_value, "DebuggerTest");
  apply_ret_value.type = T_NUMBER;
  apply_ret_value.subtype = 0;
  apply_ret_value.u.number = 987654;

  const char* blocked[] = {
      "__dbg_eval()",
      "(: __dbg_eval :)",
      "evaluate((: __dbg_eval :))",
      "efun::write(1)",
      "efun::new(\"/single/master\")",
      "(: efun::write :)",
  };
  std::string err;
  for (const char* expr : blocked) {
    err.clear();
    dbg::djson res = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", expr}}, err);
    EXPECT_TRUE(res.is_null()) << "expr unexpectedly succeeded: " << expr << " -> " << res.dump();
    EXPECT_FALSE(err.empty()) << "missing error for: " << expr;
  }

  EXPECT_EQ(apply_ret_value.type, T_NUMBER);
  EXPECT_EQ(apply_ret_value.u.number, 987654);

  err.clear();
  dbg::djson check_g = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "get_g()"}}, err);
  ASSERT_FALSE(check_g.is_null()) << err;
  EXPECT_EQ(check_g["result"].get<std::string>(), "99");
}

TEST_F(DebuggerTest, DebuggerEvalRefusesInflightStackLvalue) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER { CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval; };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int *ga = ({ 10, 20 });\n"
      "int flag = 1;\n"
      "int get0() { return ga[0]; }\n",
      "dbgtest_inflight_lv", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);
  ASSERT_LT(sp + 4, end_of_stack);

  dbg::g_session.handles.push_back({dbg::VarHandle::kObject, 0, ob});
  int const href = dbg::kHandleBase + static_cast<int>(dbg::g_session.handles.size()) - 1;
  DEFER { dbg::g_session.handles.clear(); };

  {
    svalue_t* const saved_sp = sp;
    DEFER { sp = saved_sp; };

    unsigned char dummy_byte = 65;
    sp++;
    sp->type = T_LVALUE;
    sp->subtype = 0;
    sp->u.lvalue = &ob->variables[0];

    std::string err;
    dbg::djson bad1 = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "ga = 0"}}, err);
    EXPECT_TRUE(bad1.is_null());
    EXPECT_NE(err.find("lvalue"), std::string::npos) << err;

    err.clear();
    dbg::djson bad_sv1 =
        dbg::set_variable_request({{"variablesReference", href}, {"name", "ga"}, {"value", "0"}}, err);
    EXPECT_TRUE(bad_sv1.is_null());
    EXPECT_NE(err.find("lvalue"), std::string::npos) << err;

    sp->type = T_LVALUE_BYTE;
    sp->subtype = 0;
    sp->u.lvalue_byte = &dummy_byte;

    err.clear();
    dbg::djson bad2 = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "ga = 0"}}, err);
    EXPECT_TRUE(bad2.is_null());
    EXPECT_NE(err.find("lvalue"), std::string::npos) << err;

    err.clear();
    dbg::djson bad_sv2 =
        dbg::set_variable_request({{"variablesReference", href}, {"name", "ga"}, {"value", "0"}}, err);
    EXPECT_TRUE(bad_sv2.is_null());
    EXPECT_NE(err.find("lvalue"), std::string::npos) << err;

    // F_FOREACH loop-variable T_LVALUE (LVALUE_FOREACH) must NOT block eval or setVariable.
    sp->type = T_LVALUE;
    sp->subtype = LVALUE_FOREACH;
    sp->u.lvalue = &ob->variables[0];

    err.clear();
    dbg::djson ok_fe_eval = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "ga[0]"}}, err);
    ASSERT_FALSE(ok_fe_eval.is_null()) << err;
    EXPECT_EQ(ok_fe_eval["result"].get<std::string>(), "10");

    err.clear();
    dbg::djson ok_fe_sv = dbg::set_variable_request(
        {{"variablesReference", href}, {"name", "flag"}, {"value", "99"}}, err);
    ASSERT_FALSE(ok_fe_sv.is_null()) << err;
    EXPECT_EQ(ok_fe_sv["value"].get<std::string>(), "99");
  }

  std::string err;
  dbg::djson ok = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "ga[0]"}}, err);
  ASSERT_FALSE(ok.is_null()) << err;
  EXPECT_EQ(ok["result"].get<std::string>(), "10");
}

#ifndef _WIN32
TEST_F(DebuggerTest, EnterStoppedPreservesOutoftimeAndHookCredit) {
  auto& s = dbg::g_session;
  ASSERT_TRUE(dbg::transport_init({0, "127.0.0.1", true}));
  ASSERT_FALSE(s.listeners.empty());

  evutil_socket_t lfd = evconnlistener_get_fd(s.listeners[0]);
  ASSERT_NE(lfd, -1);
  struct sockaddr_in sin{};
  socklen_t slen = sizeof(sin);
  ASSERT_EQ(getsockname(lfd, reinterpret_cast<struct sockaddr*>(&sin), &slen), 0);

  evutil_socket_t cfd = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_NE(cfd, -1);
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

  s.attached = true;
  s.authed = true;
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
  bool const was_attached = s.attached;
  s.attached = true;
  DEFER {
    dbg::breakpoints_clear_all();
    s.attached = was_attached;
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

TEST_F(DebuggerTest, DebuggerEvalAndConditionsWorkInsideForeachLoop) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER { CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval; };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int cond_hits = 0;\n"      // line 1
      "int g_x = 0;\n"            // line 2
      "int async_sum = 0;\n"      // line 3
      "promise gate;\n"           // line 4
      "void create() { gate = promise_create(); }\n"  // line 5
      "int local_foreach(int *a) {\n"                 // line 6
      "  int s = 0;\n"                                // line 7
      "  foreach (int x in a) {\n"                    // line 8
      "    s += x;\n"                                 // line 9
      "  }\n"                                         // line 10
      "  return s;\n"                                 // line 11
      "}\n"                                           // line 12
      "int global_foreach(int *a) {\n"                // line 13
      "  int s = 0;\n"                                // line 14
      "  foreach (g_x in a) {\n"                      // line 15
      "    s += g_x;\n"                               // line 16
      "  }\n"                                         // line 17
      "  return s;\n"                                 // line 18
      "}\n"                                           // line 19
      "int mapping_foreach(mapping m) {\n"            // line 20
      "  int s = 0;\n"                                // line 21
      "  foreach (string k, int v in m) {\n"          // line 22
      "    s += v;\n"                                 // line 23
      "  }\n"                                         // line 24
      "  return s;\n"                                 // line 25
      "}\n"                                           // line 26
      "async void async_foreach(int *a) {\n"          // line 27
      "  int s = 0;\n"                                // line 28
      "  foreach (int x in a) {\n"                    // line 29
      "    await gate;\n"                             // line 30
      "    s += x;\n"                                 // line 31
      "  }\n"                                         // line 32
      "  async_sum = s;\n"                            // line 33
      "}\n"                                           // line 34
      "int run_all() {\n"                             // line 35
      "  int t = local_foreach(({ 1, 2, 3 }));\n"     // line 36
      "  t += global_foreach(({ 4, 5 }));\n"          // line 37
      "  t += mapping_foreach(([ \"a\": 6, \"b\": 7 ]));\n"  // line 38
      "  async_foreach(({ 8, 9 }));\n"                // line 39
      "  return t;\n"                                 // line 40
      "}\n"                                           // line 41
      "void open_gate() { promise_resolve(gate, 1); }\n",    // line 42
      "dbgtest_foreach_bp", /*callcreate=*/true);
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };

  dbg::djson bp_res = dbg::set_breakpoints_request(
      {{"source", {{"path", "/dbgtest_foreach_bp"}}},
       {"breakpoints", dbg::djson::array({
                           {{"line", 9}, {"condition", "++cond_hits < 0"}},
                           {{"line", 16}, {"condition", "++cond_hits < 0"}},
                           {{"line", 23}, {"condition", "++cond_hits < 0"}},
                           {{"line", 31}, {"condition", "++cond_hits < 0"}},
                       })}});
  ASSERT_EQ(bp_res["breakpoints"].size(), 4u);
  int const expected_lines[4] = {9, 16, 23, 31};
  for (size_t i = 0; i < 4; i++) {
    ASSERT_TRUE(bp_res["breakpoints"][i]["verified"].get<bool>()) << bp_res.dump();
    EXPECT_EQ(bp_res["breakpoints"][i]["line"].get<int>(), expected_lines[i]) << bp_res.dump();
  }
  dbg::update_flags();

  int64_t run_val = -1;
  error_context_t econ{};
  save_context(&econ);
  try {
    vm::CallResult run_res = vm::Call().apply("run_all", ob, ORIGIN_DRIVER);
    if (run_res.is(T_NUMBER)) {
      run_val = run_res->u.number;
    }
  } catch (...) {
    restore_context(&econ);
    FAIL() << "run_all threw";
  }
  pop_context(&econ);
  EXPECT_EQ(run_val, 28);
  EXPECT_TRUE(s.last_error.empty()) << s.last_error;

  add_gametick_event(0, [ob]() {
    error_context_t iecon{};
    save_context(&iecon);
    try {
      vm::Call().apply("open_gate", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&iecon);
    }
    pop_context(&iecon);
  });
  backend_run_one_gametick();
  for (int pass = 0; pass < 32 && g_event_base; pass++) {
    std::string perr;
    dbg::djson cur = dbg::evaluate_object_request(
        {{"object", ob->obname}, {"expression", "async_sum"}}, perr);
    if (!cur.is_null() && cur["result"].get<std::string>() == "17") {
      break;
    }
    event_base_loop(g_event_base, EVLOOP_ONCE | EVLOOP_NONBLOCK);
  }

  EXPECT_TRUE(s.last_error.empty()) << s.last_error;
  std::string err;
  dbg::djson hits_res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "cond_hits"}}, err);
  ASSERT_FALSE(hits_res.is_null()) << err;
  EXPECT_EQ(hits_res["result"].get<std::string>(), "9");

  err.clear();
  dbg::djson async_res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "async_sum"}}, err);
  ASSERT_FALSE(async_res.is_null()) << err;
  EXPECT_EQ(async_res["result"].get<std::string>(), "17");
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

TEST_F(DebuggerTest, StackedNonStoppingBreakpointsRespectEvalBudget) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int hits = 0;\n"
      "int work() {\n"
      "  return 1;\n"
      "}\n",
      "dbgtest_stacked_bps");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };
  s.break_uncaught = true;

  // All platforms: pre-expired outer budget aborts before running stacked conditions.
  dbg::djson bps16 = dbg::djson::array();
  for (int i = 0; i < 16; i++) {
    bps16.push_back({{"name", "work"}, {"condition", "++hits < 0"}});
  }
  dbg::djson res16 = dbg::set_function_breakpoints_request({{"breakpoints", std::move(bps16)}});
  ASSERT_EQ(res16["breakpoints"].size(), 16u);
  dbg::update_flags();

  outoftime = 1;
  bool threw_pre = false;
  error_context_t econ1{};
  save_context(&econ1);
  try {
    vm::Call().apply("work", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ1);
    threw_pre = true;
  }
  pop_context(&econ1);
  std::string const err_pre = s.last_error;
  set_eval(0);
  eval_budget_reset();
  EXPECT_TRUE(threw_pre);
  EXPECT_NE(err_pre.find("Too long evaluation"), std::string::npos) << err_pre;
  std::string err;
  dbg::djson hits0 = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "hits"}}, err);
  ASSERT_FALSE(hits0.is_null()) << err;
  EXPECT_EQ(std::stoll(hits0["result"].get<std::string>()), 0);

#ifdef __linux__
  // Linux timer: 64 slow duplicate function BPs under a 15ms outer budget must abort early.
  dbg::djson bps64 = dbg::djson::array();
  for (int i = 0; i < 64; i++) {
    bps64.push_back(
        {{"name", "work"},
         {"condition", "sizeof(map(allocate(2000), (: $1 :))) < 0 || ++hits < 0"}});
  }
  dbg::djson res64 = dbg::set_function_breakpoints_request({{"breakpoints", std::move(bps64)}});
  ASSERT_EQ(res64["breakpoints"].size(), 64u);
  for (const auto& b : res64["breakpoints"]) {
    ASSERT_TRUE(b["verified"].get<bool>());
  }
  dbg::update_flags();

  s.last_error.clear();
  int64_t const t0_ns = dbg::steady_now_ns();
  bool threw_linux = false;
  error_context_t econ2{};
  save_context(&econ2);
  try {
    set_eval(15000);
    vm::Call().apply("work", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ2);
    threw_linux = true;
  }
  pop_context(&econ2);
  int64_t const elapsed_ms = (dbg::steady_now_ns() - t0_ns) / 1000000LL;
  int const expired = outoftime;
  std::string const err_linux = s.last_error;
  set_eval(0);
  eval_budget_reset();

  EXPECT_TRUE(threw_linux);
  EXPECT_EQ(expired, 1);
  EXPECT_NE(err_linux.find("Too long evaluation"), std::string::npos) << err_linux;
  EXPECT_LT(elapsed_ms, 500);
  err.clear();
  dbg::djson hits_res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "hits"}}, err);
  ASSERT_FALSE(hits_res.is_null()) << err;
  EXPECT_LT(std::stoll(hits_res["result"].get<std::string>()), 64);
#endif
}

#ifdef __linux__
TEST_F(DebuggerTest, DebuggerEvalCompileTimeoutDoesNotLeaveExecutionUnmetered) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  uint64_t const saved_max_cost = max_eval_cost;
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    max_eval_cost = saved_max_cost;
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;
  max_eval_cost = 1;  // 1us: compilation deterministically outruns timer

  object_t* ob = LoadFixture("int ping() { return 1; }\n", "dbgtest_compile_timeout");
  ASSERT_NE(ob, nullptr);

  int64_t const t0_ns = dbg::steady_now_ns();
  std::string err;
  dbg::djson res = dbg::evaluate_object_request(
      {{"object", ob->obname},
       {"expression", "evaluate(function() { int i = 0; while (1) i++; return i; })"}},
      err);
  int64_t const elapsed_ms = (dbg::steady_now_ns() - t0_ns) / 1000000LL;
  EXPECT_TRUE(res.is_null()) << res.dump();
  EXPECT_LT(elapsed_ms, 500);
  EXPECT_NE(err.find("Too long evaluation"), std::string::npos) << err;
}
#endif

TEST_F(DebuggerTest, StackedUnconditionalBpStillStopsAfterEvalBudgetSpent) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int hits = 0;\n"
      "int target() {\n"
      "  return 1;\n"
      "}\n",
      "dbgtest_stacked_uncond_bp");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };
  s.break_uncaught = true;

  dbg::djson fbps = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({
                           {{"name", "target"}, {"condition", "++hits < 0"}},
                           {{"name", "target"}},
                       })}});
  ASSERT_EQ(fbps["breakpoints"].size(), 2u);
  ASSERT_TRUE(fbps["breakpoints"][0]["verified"].get<bool>());
  ASSERT_TRUE(fbps["breakpoints"][1]["verified"].get<bool>());
  int const uncond_id = fbps["breakpoints"][1]["id"].get<int>();
  ASSERT_TRUE(s.bp_by_id.count(uncond_id));
  ASSERT_EQ(s.bp_by_id[uncond_id]->hit_count, 0);
  dbg::update_flags();

  outoftime = 1;
  bool threw = false;
  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Call().apply("target", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    threw = true;
  }
  pop_context(&econ);
  std::string const err_text = s.last_error;
  set_eval(0);
  eval_budget_reset();

  EXPECT_TRUE(threw);
  EXPECT_NE(err_text.find("Too long evaluation"), std::string::npos) << err_text;
  ASSERT_TRUE(s.bp_by_id.count(uncond_id));
  EXPECT_EQ(s.bp_by_id[uncond_id]->hit_count, 1);

  std::string err;
  dbg::djson hits_res = dbg::evaluate_object_request(
      {{"object", ob->obname}, {"expression", "hits"}}, err);
  ASSERT_FALSE(hits_res.is_null()) << err;
  EXPECT_EQ(std::stoll(hits_res["result"].get<std::string>()), 0);
}

TEST_F(DebuggerTest, BreakpointConditionErrorAndSingleBpTimeoutStillReportStopError) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  uint64_t const saved_max_cost = max_eval_cost;
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    max_eval_cost = saved_max_cost;
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int zero = 0;\n"
      "int target() {\n"
      "  return 1;\n"
      "}\n",
      "dbgtest_cond_err_report");
  ASSERT_NE(ob, nullptr);

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };

  // Part A: real runtime errors inside a condition report kStopError even inside hook.
  dbg::djson fbp_div = dbg::set_function_breakpoints_request(
      {{"breakpoints", dbg::djson::array({{{"name", "target"}, {"condition", "1 / zero"}}})}});
  ASSERT_EQ(fbp_div["breakpoints"].size(), 1u);
  ASSERT_TRUE(fbp_div["breakpoints"][0]["verified"].get<bool>());
  dbg::update_flags();

  s.last_error.clear();
  error_context_t econ1{};
  save_context(&econ1);
  try {
    vm::Call().apply("target", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ1);
    FAIL() << "target threw on condition error";
  }
  pop_context(&econ1);
  EXPECT_NE(s.last_error.find("breakpoint condition"), std::string::npos) << s.last_error;
  EXPECT_NE(s.last_error.find("Division by zero"), std::string::npos) << s.last_error;

#ifdef __linux__
  // Part B: single-BP 500ms timeout while outer 2s budget remains still reports kStopError.
  max_eval_cost = 2000000;
  dbg::djson fbp_loop = dbg::set_function_breakpoints_request(
      {{"breakpoints",
        dbg::djson::array(
            {{{"name", "target"},
              {"condition", "evaluate(function() { int i = 0; while (1) i++; return 1; })"}}})}});
  ASSERT_EQ(fbp_loop["breakpoints"].size(), 1u);
  ASSERT_TRUE(fbp_loop["breakpoints"][0]["verified"].get<bool>());
  dbg::update_flags();

  s.last_error.clear();
  int64_t const t0_ns = dbg::steady_now_ns();
  error_context_t econ2{};
  save_context(&econ2);
  try {
    set_eval(2000000);
    vm::Call().apply("target", ob, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ2);
    FAIL() << "target threw unexpectedly with 1.5s outer budget remaining";
  }
  pop_context(&econ2);
  int64_t const elapsed_ms = (dbg::steady_now_ns() - t0_ns) / 1000000LL;
  int const expired_after = outoftime;
  set_eval(0);
  eval_budget_reset();

  EXPECT_EQ(expired_after, 0);
  EXPECT_LT(elapsed_ms, 1500);
  EXPECT_NE(s.last_error.find("breakpoint condition"), std::string::npos) << s.last_error;
  EXPECT_NE(s.last_error.find("Too long evaluation"), std::string::npos) << s.last_error;
#endif
}

#ifdef __linux__
TEST_F(DebuggerTest, NonStoppingBpHardDeadlineDefeatsCatchAndDeferReset) {
  auto saved_eval = CONFIG_INT(__RC_DEBUGGER_EVAL__);
  auto saved_meh = CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__);
  auto saved_hooks = CONFIG_INT(__RC_HOOKS_ENABLED__);
  uint64_t const saved_max_eval_cost = max_eval_cost;
  DEFER {
    CONFIG_INT(__RC_DEBUGGER_EVAL__) = saved_eval;
    CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = saved_meh;
    CONFIG_INT(__RC_HOOKS_ENABLED__) = saved_hooks;
    max_eval_cost = saved_max_eval_cost;
    eval_limit_set_hard_deadline_ns(0);
    set_eval(0);
    eval_budget_reset();
    hooks_restore_eval_state(HookEvalState{});
  };
  CONFIG_INT(__RC_DEBUGGER_EVAL__) = 1;

  object_t* ob = LoadFixture(
      "int hook_id;\n"
      "int work() {\n"
      "  return 1;\n"
      "}\n"
      "mixed spin_hook(int id, object actor, object caller, object target, string fn,\n"
      "                mixed *args) {\n"
      "  int i;\n"
      "  while (1) i++;\n"
      "  return 0;\n"
      "}\n"
      "void attach_spin_hook() {\n"
      "  hook_id = hook_attach(\"efun:time\", (: spin_hook :), ([]), 0);\n"
      "}\n"
      "void detach_spin_hook() {\n"
      "  if (hook_id) {\n"
      "    catch(hook_detach(hook_id));\n"
      "    hook_id = 0;\n"
      "  }\n"
      "}\n"
      "void arm_error_probe() {\n"
      "  \"/single/master\"->set_error_probe(function() { int i; while (1) i++; });\n"
      "}\n"
      "void clear_error_probe() {\n"
      "  \"/single/master\"->set_error_probe(0);\n"
      "}\n",
      "dbgtest_bp_hard_deadline");
  ASSERT_NE(ob, nullptr);

  auto call_void = [&](const char* fn) {
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call().apply(fn, ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      ADD_FAILURE() << "call_void(" << fn << ") threw";
    }
    pop_context(&econ);
  };

  auto& s = dbg::g_session;
  s.attached = true;
  s.authed = true;
  DEFER { dbg::detach_client(false); };
  s.break_uncaught = true;

  auto run_cond = [&](const char* label, const char* cond) {
    dbg::djson fbp = dbg::set_function_breakpoints_request(
        {{"breakpoints", dbg::djson::array({{{"name", "work"}, {"condition", cond}}})}});
    ASSERT_EQ(fbp["breakpoints"].size(), 1u) << label;
    ASSERT_TRUE(fbp["breakpoints"][0]["verified"].get<bool>()) << label;
    dbg::update_flags();

    s.last_error.clear();
    int64_t const t0_ns = dbg::steady_now_ns();
    bool threw = false;
    error_context_t econ{};
    save_context(&econ);
    try {
      set_eval(15000);
      vm::Call().apply("work", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
      threw = true;
    }
    pop_context(&econ);
    int64_t const elapsed_ms = (dbg::steady_now_ns() - t0_ns) / 1000000LL;
    int const expired = outoftime;
    std::string const err_text = s.last_error;
    max_eval_cost = saved_max_eval_cost;
    set_eval(0);
    eval_budget_reset();

    EXPECT_TRUE(threw) << label;
    EXPECT_EQ(expired, 1) << label;
    EXPECT_LT(elapsed_ms, 500) << label;
    EXPECT_NE(err_text.find("Too long evaluation"), std::string::npos) << label << ": " << err_text;
  };

  // Subtest A: catch(error(...)) with mudlib error handler enabled cannot reset budget.
  CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 1;
  run_cond("catch_reset",
           "evaluate(function() { int i; while (1) { catch(error(\"x\")); "
           "for (i = 0; i < 1000; i++); } })");

  // Subtest B: defer() handlers queued before expiry cannot re-arm max_eval_cost on unwind.
  CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 0;
  run_cond("defer_reset",
           "evaluate(function() { int k; for (k = 0; k < 5; k++) "
           "defer(function() { int i; while (1) i++; }); while (1) k++; })");

  // Subtest C: normal-return defer() hitting the hard deadline cannot wipe outoftime back to 0.
  CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 0;
  run_cond("normal_return_defer_bypass",
           "evaluate(function() { evaluate(function() { "
           "defer(function() { int i; while (1) i++; }); return 1; }); "
           "int j; while (1) j++; return 1; })");

  // Subtest D: outermost hook handler hitting hard deadline cannot wipe outoftime via eval_budget_reset().
  {
    CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 0;
    CONFIG_INT(__RC_HOOKS_ENABLED__) = 1;
    DEFER {
      max_eval_cost = saved_max_eval_cost;
      set_eval(0);
      eval_budget_reset();
      call_void("detach_spin_hook");
    };
    call_void("attach_spin_hook");
    run_cond("hook_handler_bypass",
             "evaluate(function() { time(); int j; while (1) j++; return 1; })");
  }

  // Subtest E: uncaught mudlib_error_handler() inside defer() cannot clear outoftime with timer disarmed.
  {
    CONFIG_INT(__RC_MUDLIB_ERROR_HANDLER__) = 1;
    DEFER {
      max_eval_cost = saved_max_eval_cost;
      set_eval(0);
      eval_budget_reset();
      call_void("clear_error_probe");
    };
    call_void("arm_error_probe");

    dbg::djson fbp = dbg::set_function_breakpoints_request(
        {{"breakpoints",
          dbg::djson::array(
              {{{"name", "work"},
                {"condition",
                 "evaluate(function() { evaluate(function() { "
                 "defer(function() { int i; set_eval_limit(2); set_eval_limit(0); "
                 "while (1) i++; }); return 1; }); int j; while (1) j++; return 1; })"}}})}});
    ASSERT_EQ(fbp["breakpoints"].size(), 1u);
    ASSERT_TRUE(fbp["breakpoints"][0]["verified"].get<bool>());
    dbg::update_flags();

    s.last_error.clear();
    int64_t const t0_ns = dbg::steady_now_ns();
    error_context_t econ{};
    save_context(&econ);
    try {
      set_eval(15000);
      vm::Call().apply("work", ob, ORIGIN_DRIVER);
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);
    int64_t const elapsed_ms = (dbg::steady_now_ns() - t0_ns) / 1000000LL;
    max_eval_cost = saved_max_eval_cost;
    set_eval(0);
    eval_budget_reset();

    EXPECT_LT(elapsed_ms, 500);
    EXPECT_NE(s.last_error.find("Too long evaluation"), std::string::npos) << s.last_error;
  }
}
#endif

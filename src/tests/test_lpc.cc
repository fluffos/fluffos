#include <gtest/gtest.h>

#include <fstream>
#include "base/package_api.h"
#include "packages_missing_efuns.autogen.h"

#include "mainlib.h"

#include "comm.h"
#include "interactive.h"
#include "net/telnet.h"
#include "net/tls.h"
#include "net/transport.h"
#include "net/transport_native.h"
#include "net/websocket.h"
#include "net/ws_ascii.h"
#include "packages/core/mssp.h"
#include "user.h"
#include "libtelnet.h"
#include <event2/buffer.h>
#include <event2/bufferevent.h>
#include <event2/event.h>
#include <event2/util.h>
#include <libwebsockets.h>
#include <openssl/x509_vfy.h>
#include <unicode/ucnv.h>
#ifdef HAVE_ZLIB
#include <zlib.h>
#endif
#include "compiler/internal/compiler.h"
#include "vm/internal/base/apply_cache.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/base/efun_args_inline.h"
#include "packages/core/reclaim.h"

namespace {
// Runs `fn` (arbitrary LPC-triggering driver code -- load_object_from_source,
// destruct_object, free_object, ... can all run create()/__INIT/applies)
// under a proper recovery point, matching the pattern DriverTest's other
// tests use inline. Without this, an error() thrown with no established
// error_context hits the driver's fatal() fallback and aborts the whole
// test binary instead of failing just one check.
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
}  // namespace

// Test fixture class
class DriverTest : public ::testing::Test {
 public:
  static void SetUpTestSuite() {
    ASSERT_EQ(chdir(TESTSUITE_DIR), 0);
    // Initialize libevent, This should be done before executing LPC.
    auto* base = init_main("etc/config.test");
    vm_start();
  }

 protected:
  void SetUp() override { clear_state(); }

  void TearDown() override { clear_state(); }
};

TEST_F(DriverTest, TestCompileDumpProgWorks) {
  current_object = master_ob;
  const char* file = "single/master.c";
  struct object_t* obj = nullptr;

  error_context_t econ{};
  save_context(&econ);
  try {
    obj = find_object(file);
  } catch (...) {
    restore_context(&econ);
    FAIL();
  }
  pop_context(&econ);

  ASSERT_NE(obj, nullptr);
  ASSERT_NE(obj->prog, nullptr);

  dump_prog(obj->prog, stdout, 1 | 2);

  free_object(&obj, "DriverTest::TestCompileDumpProgWorks");
}

// ---- The C++ value and call API (value.h, efun_args.h) ----

TEST_F(DriverTest, ValueOwnsItsReference) {
  array_t* arr = allocate_array(1);
  {
    vm::Value held = vm::Value::addref(arr);
    EXPECT_EQ(arr->ref, 2u);
    vm::Value moved = std::move(held);
    /* Do not inspect `held` after the move (Coverity USE_AFTER_MOVE). The
     * transfer is proven by the ref count staying at 2 and by release(). */
    EXPECT_EQ(moved.type(), T_ARRAY);
    EXPECT_EQ(arr->ref, 2u);
    svalue_t raw = moved.release();
    EXPECT_EQ(moved.type(), T_NUMBER);
    vm::Value back = vm::Value::owned(raw);
    EXPECT_EQ(arr->ref, 2u);
  }
  EXPECT_EQ(arr->ref, 1u);
  free_array(arr);
}

TEST_F(DriverTest, ValueIsReleasedByAnErrorUnwind) {
  array_t* arr = allocate_array(1);
  bool errored = false;
  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Value held = vm::Value::addref(arr);
    error("ValueIsReleasedByAnErrorUnwind\n");
  } catch (...) {
    errored = true;
    restore_context(&econ);
  }
  if (!errored) {
    pop_context(&econ);
  }
  EXPECT_TRUE(errored);
  EXPECT_EQ(arr->ref, 1u);
  free_array(arr);
}

TEST_F(DriverTest, CallPopsPushesItNeverHandsToACall) {
  svalue_t* const before = sp;
  array_t* arr = allocate_array(1);
  {
    vm::Call call;
    call.push(vm::Value::addref(arr));
    call.push(1);
    EXPECT_EQ(sp, before + 2);
    EXPECT_EQ(call.arg(1).number(), 1);
    EXPECT_EQ(arr->ref, 2u);
  }
  EXPECT_EQ(sp, before);
  EXPECT_EQ(arr->ref, 1u);
  free_array(arr);
}

TEST_F(DriverTest, CallConstructorPushesItsArgumentsInOrder) {
  svalue_t* const before = sp;
  RunGuarded([] {
    current_object = master_ob;
    object_t* ob = find_object("/clone/efun_api_probe");
    ASSERT_NE(ob, nullptr);
    vm::CallResult r = vm::Call("y", 3).apply("echo", ob, ORIGIN_DRIVER);
    ASSERT_TRUE(r.is(T_STRING));
    EXPECT_EQ(r.string_view(), "y3");
  });
  EXPECT_EQ(sp, before);

  array_t* arr = allocate_array(1);
  {
    vm::Call call(vm::Value::addref(arr), 1);
    EXPECT_EQ(call.argc(), 2);
    EXPECT_EQ(sp, before + 2);
    EXPECT_EQ(call.arg(0).array(), arr);
    EXPECT_EQ(call.arg(1).number(), 1);
  }
  EXPECT_EQ(sp, before);
  EXPECT_EQ(arr->ref, 1u);
  free_array(arr);
}

TEST_F(DriverTest, CallReleasesPushesOnAnErrorUnwind) {
  svalue_t* const before = sp;
  array_t* arr = allocate_array(1);
  /* buried: something was left pushed over the pending arguments when the
   * error was thrown (a callee's half-built frame), so the destructor must
   * leave them to restore_context(); otherwise it pops them itself */
  for (bool buried : {false, true}) {
    bool errored = false;
    error_context_t econ{};
    save_context(&econ);
    try {
      vm::Call call;
      call.push(vm::Value::addref(arr));
      call.push(1);
      if (buried) {
        push_number(2);
      }
      error("CallReleasesPushesOnAnErrorUnwind\n");
    } catch (...) {
      errored = true;
      restore_context(&econ);
    }
    if (!errored) {
      pop_context(&econ);
    }
    EXPECT_TRUE(errored);
    EXPECT_EQ(sp, before) << "buried=" << buried;
    EXPECT_EQ(arr->ref, 1u) << "buried=" << buried;
  }
  free_array(arr);
}

TEST_F(DriverTest, CallResultStatuses) {
  svalue_t* const before = sp;
  RunGuarded([] {
    current_object = master_ob;
    object_t* ob = find_object("/clone/efun_api_probe");
    ASSERT_NE(ob, nullptr);

    {
      vm::Call call;
      call.push(std::string_view("x"));
      call.push(7);
      vm::CallResult r = call.apply("echo", ob, ORIGIN_DRIVER);
      ASSERT_TRUE(r.ok());
      ASSERT_TRUE(r.is(T_STRING));
      EXPECT_FALSE(r.is(T_NUMBER));
      EXPECT_EQ(r.string_view(), "x7");
      /* an owned copy: another call does not disturb it */
      vm::CallResult other = vm::Call().apply("no_such_function", ob, ORIGIN_DRIVER);
      EXPECT_EQ(other.status(), vm::CallResult::kNotFound);
      EXPECT_EQ(other.get(), nullptr);
      EXPECT_FALSE(other);
      /* reads as 0, but is not a number the callee returned */
      EXPECT_EQ(other->type, T_NUMBER);
      EXPECT_FALSE(other.is(T_NUMBER));
      EXPECT_STREQ(r->u.string, "x7");
      vm::Value taken = r.take();
      EXPECT_EQ(taken.type(), T_STRING);
    }
    {
      vm::CallResult r = vm::Call().safe_apply("boom", ob, ORIGIN_DRIVER);
      EXPECT_EQ(r.status(), vm::CallResult::kError);
    }
    {
      object_t* saved = master_ob;
      master_ob = nullptr;
      vm::Call call;
      call.push(1);
      vm::CallResult r = call.safe_apply_master(APPLY_VALID_READ);
      vm::CallResult r2 = vm::Call().apply_master(APPLY_VALID_READ);
      master_ob = saved;
      EXPECT_EQ(r.status(), vm::CallResult::kNoMaster);
      EXPECT_EQ(r2.status(), vm::CallResult::kNoMaster);
      EXPECT_TRUE(master_approved(r, "CallResultStatuses"));
    }
    EXPECT_FALSE(master_approved(vm::CallResult(vm::CallResult::kError), "CallResultStatuses"));
  });
  EXPECT_EQ(sp, before);
}

TEST_F(DriverTest, EfunArgsReplacesItsWindowWithTheResult) {
  svalue_t* const before = sp;
  array_t* arr = allocate_array(1);
  push_array(arr); /* the window's reference; arr keeps ours */
  push_number(5);
  {
    vm::EfunArgs f = vm::EfunArgs::over_top(2, F_SIZEOF);
    EXPECT_EQ(f.argc(), 2);
    EXPECT_EQ(f[1].number(), 5);
    vm::Value moved = f.take(0);
    EXPECT_EQ(f[0].type(), T_NUMBER);
    EXPECT_EQ(arr->ref, 2u);
    f.finish(moved.release());
  }
  ASSERT_EQ(sp, before + 1);
  EXPECT_EQ(sp->type, T_ARRAY);
  EXPECT_EQ(sp->u.arr, arr);
  pop_stack();
  EXPECT_EQ(arr->ref, 1u);
  free_array(arr);
}

TEST_F(DriverTest, ValueRefedAndAsObjectOnDestructed) {
  RunGuarded([] {
    current_object = master_ob;
    object_t* ob = find_object("/clone/efun_api_probe");
    ASSERT_NE(ob, nullptr);
    vm::Value held = vm::Value::addref(ob);
    EXPECT_TRUE(held.is(T_OBJECT));
    EXPECT_TRUE(held.as_object().is(T_OBJECT));

    add_ref(ob, "ValueRefedAndAsObjectOnDestructed");
    destruct_object(ob);
    EXPECT_TRUE(ob->flags & O_DESTRUCTED);
    EXPECT_FALSE(held.as_object().is(T_OBJECT));

    /* addref on destructed leaves the caller's ref alone */
    unsigned short const before = ob->ref;
    vm::Value denied = vm::Value::addref(ob);
    EXPECT_FALSE(denied.is(T_OBJECT));
    EXPECT_EQ(ob->ref, before);

    /* refed takes over a held ref and drops it when the object is dead */
    vm::Value dropped = vm::Value::refed(ob);
    EXPECT_FALSE(dropped.is(T_OBJECT));
    EXPECT_EQ(ob->ref, before - 1);
  });
}

TEST_F(DriverTest, ValueUnlinkStringIsWritableAndUnique) {
  char* shared = string_copy("abc", "ValueUnlinkString");
  vm::Value a = vm::Value::str_malloced(shared);
  vm::Value b = vm::Value::copy(a.get());
  EXPECT_EQ(a->u.string, b->u.string);
  char* p = a.unlink_string();
  EXPECT_NE(p, b->u.string);
  p[0] = 'z';
  EXPECT_STREQ(a->u.string, "zbc");
  EXPECT_STREQ(b->u.string, "abc");
}

TEST_F(DriverTest, ValueUnlinkStringSurvivesErrorUnwind) {
  bool errored = false;
  error_context_t econ{};
  save_context(&econ);
  try {
    vm::Value s = vm::Value::str_copy("tmp");
    char* p = s.unlink_string();
    p[0] = 'X';
    error("ValueUnlinkStringSurvivesErrorUnwind\n");
  } catch (...) {
    errored = true;
    restore_context(&econ);
  }
  if (!errored) {
    pop_context(&econ);
  }
  EXPECT_TRUE(errored);
}

TEST_F(DriverTest, EfunArgsForgetTakePushedAndResync) {
  svalue_t* const before = sp;
  array_t* arr = allocate_array(1);
  push_array(arr);
  {
    vm::EfunArgs f = vm::EfunArgs::over_top(1, F_SIZEOF);
    EXPECT_EQ(arr->ref, 2u);
    f.forget(0); /* zero the slot without releasing */
    EXPECT_EQ(f[0].type(), T_NUMBER);
    EXPECT_EQ(arr->ref, 2u); /* forgotten ref is now ours to free */
    free_array(arr);
    EXPECT_EQ(arr->ref, 1u);
    push_number(99);
    vm::Value pushed = f.take_pushed();
    EXPECT_TRUE(pushed.is(T_NUMBER));
    EXPECT_EQ(pushed->u.number, 99);
    f.resync();
    EXPECT_EQ(f.argc(), 1); /* the zeroed argument slot remains */
    f.finish(const0);
  }
  EXPECT_EQ(sp, before + 1);
  pop_stack();
  EXPECT_EQ(sp, before);
  free_array(arr);
}

TEST_F(DriverTest, CallDiscardPopsItsPushes) {
  svalue_t* const before = sp;
  array_t* arr = allocate_array(1);
  {
    vm::Call call;
    call.push(vm::Value::addref(arr));
    call.push(2);
    EXPECT_EQ(sp, before + 2);
    call.discard();
    EXPECT_EQ(sp, before);
    EXPECT_EQ(arr->ref, 1u);
  }
  free_array(arr);
}

TEST_F(DriverTest, TypedObjectPointerStaleAfterDestructApply) {
  /* A typed object_t* parameter is a borrow: after LPC that destructs it,
   * the pointer is dangling while f[i] still tells the truth. */
  RunGuarded([] {
    current_object = master_ob;
    object_t* ob = find_object("/clone/efun_api_probe");
    ASSERT_NE(ob, nullptr);
    push_object(ob);
    vm::EfunArgs f = vm::EfunArgs::over_top(1, F_SIZEOF);
    object_t* borrowed = f[0].object();
    EXPECT_EQ(borrowed, ob);
    destruct_object(ob);
    EXPECT_FALSE(f[0].is(T_OBJECT)); /* slot zeroed by remove_object_from_stack */
    f.finish(const0);
  });
}

TEST_F(DriverTest, TestInMemoryCompileFile) {
  program_t* prog = nullptr;

  prog = compile_file("void test() {}", "test");

  ASSERT_NE(prog, nullptr);
  deallocate_program(prog);
}

TEST_F(DriverTest, TestInMemoryCompileFileFail) {
  program_t* prog = nullptr;
  prog = compile_file("aksdljfaljdfiasejfaeslfjsaef", "test");

  ASSERT_EQ(prog, nullptr);
}

TEST_F(DriverTest, TestValidLPC_FunctionDeafultArgument) {
  const char* source = R"(
// default case
void test1() {
}

// default case
void test2(int a, int b) {
  ASSERT_EQ(a, 1);
  ASSERT_EQ(b, 2);
}

// varargs
void test3(int a, int* b ...) {
  ASSERT_EQ(a, 1);
  ASSERT_EQ(b[0], 2);
  ASSERT_EQ(b[1], 3);
  ASSERT_EQ(b[2], 4);
  ASSERT_EQ(b[3], 5);
}

// can have multiple trailing arguments with a FP for calculating default value
void test4(int a, string b: (: "str" :), int c: (: 0 :)) {
  switch(a) {
    case 1: {
      ASSERT_EQ("str", b);
      ASSERT_EQ(0, c);
      break;
    }
    case 2: {
      ASSERT_EQ("aaa", b);
      ASSERT_EQ(0, c);
      break;
    }
    case 3: {
      ASSERT_EQ("bbb", b);
      ASSERT_EQ(3, c);
      break;
    }
  }
}

void do_tests() {
    test1();
    test2(1, 2);
    test3(1, 2, 3, 4, 5);
    // direct call
    test4(1);
    test4(2, "aaa");
    test4(3, "bbb", 3);
    // apply
    this_object()->test4(1);
    this_object()->test4(2, "aaa");
    this_object()->test4(3, "bbb", 3);
}
  )";
  auto* prog = compile_file(source, "test");

  ASSERT_NE(prog, nullptr);
  dump_prog(prog, stdout, 1 | 2);
  deallocate_program(prog);
}

TEST_F(DriverTest, TestLPC_FunctionInherit) {
  // Load the inherited object first
  error_context_t econ{};
  save_context(&econ);
  try {
    auto obj = find_object("/single/tests/compiler/function");
    ASSERT_NE(obj, nullptr);

    auto obj2 = find_object("/single/tests/compiler/function_inherit");
    ASSERT_NE(obj2, nullptr);

    auto obj3 = find_object("/single/tests/compiler/function_inherit_2");
    ASSERT_NE(obj3, nullptr);

    dump_prog(obj3->prog, stdout, 1 | 2);
  } catch (...) {
    restore_context(&econ);
    FAIL();
  }
  pop_context(&econ);
}

// move_object() lazily calls try_reset() on the destination just before
// linking the moved item into it. reset() is arbitrary LPC and can
// self-destruct the destination as a perfectly ordinary side effect (no
// error() involved, so safe_apply() inside try_reset() doesn't catch it).
// move_object() must recheck O_DESTRUCTED afterward instead of linking the
// item into (or out of) an object that's no longer live.
TEST_F(DriverTest, TestMoveObjectDestructDuringReset) {
  auto saved_lazy_resets = CONFIG_INT(__RC_LAZY_RESETS__);
  auto saved_no_resets = CONFIG_INT(__RC_NO_RESETS__);
  auto saved_gametick = g_current_gametick;
  CONFIG_INT(__RC_LAZY_RESETS__) = 1;
  CONFIG_INT(__RC_NO_RESETS__) = 0;
  // try_reset()'s "is a reset due" check is next_reset < g_current_gametick;
  // the test harness never pumps the backend loop, so make sure the clock
  // side of that comparison is unambiguously past whatever next_reset ends
  // up being.
  g_current_gametick += 1000000;

  current_object = master_ob;
  object_t* dest = nullptr;
  object_t* item = nullptr;
  bool errored = false;

  error_context_t econ{};
  save_context(&econ);
  try {
    dest = find_object("/clone/move_object_reset_dest");
    item = find_object("/clone/move_object_item");
    ASSERT_NE(dest, nullptr);
    ASSERT_NE(item, nullptr);
    // Loading an object already schedules its first reset in the future
    // (call_create() -> set_nextreset()); force it due now so
    // try_reset() actually fires inside move_object() below.
    dest->next_reset = 0;
    dest->flags &= ~O_RESET_STATE;
    move_object(item, dest);
  } catch (...) {
    errored = true;
    restore_context(&econ);
  }
  if (!errored) {
    pop_context(&econ);
  }

  CONFIG_INT(__RC_LAZY_RESETS__) = saved_lazy_resets;
  CONFIG_INT(__RC_NO_RESETS__) = saved_no_resets;
  g_current_gametick = saved_gametick;

  // dest self-destructed out of reset(); move_object() must have errored
  // out instead of linking item into it.
  EXPECT_TRUE(errored);
  ASSERT_NE(dest, nullptr);
  EXPECT_TRUE(dest->flags & O_DESTRUCTED);
  ASSERT_NE(item, nullptr);
  EXPECT_EQ(item->super, nullptr);
}

// present(str, env) with lazy resets: if try_reset(env) destructs env, the
// 2-arg form must return 0 — not fall through to 1-arg present() that
// searches current_object / its environment.
TEST_F(DriverTest, TestPresentDestructEnvDuringReset) {
#ifndef NO_ENVIRONMENT
  auto saved_lazy_resets = CONFIG_INT(__RC_LAZY_RESETS__);
  auto saved_no_resets = CONFIG_INT(__RC_NO_RESETS__);
  auto saved_gametick = g_current_gametick;
  CONFIG_INT(__RC_LAZY_RESETS__) = 1;
  CONFIG_INT(__RC_NO_RESETS__) = 0;
  g_current_gametick += 1000000;

  current_object = master_ob;
  object_t* env = nullptr;
  object_t* searcher = nullptr;
  svalue_t* ret = nullptr;

  error_context_t econ{};
  save_context(&econ);
  try {
    env = find_object("/clone/present_reset_dest");
    searcher = find_object("/clone/present_reset_searcher");
    ASSERT_NE(env, nullptr);
    ASSERT_NE(searcher, nullptr);
    // A second object with id("sword") living under the searcher: the buggy
    // path (present as 1-arg) would find this; the fixed path returns 0.
    object_t* decoy = clone_object("/clone/present_reset_dest", 0);
    ASSERT_NE(decoy, nullptr);
    decoy->flags |= O_RESET_STATE; /* already "reset"; don't self-destruct on move */
    decoy->next_reset = g_current_gametick + 1000000;
    searcher->flags |= O_RESET_STATE;
    searcher->next_reset = g_current_gametick + 1000000;
    move_object(decoy, searcher);

    env->next_reset = 0;
    env->flags &= ~O_RESET_STATE;

    push_object(env);
    current_object = searcher;
    ret = safe_apply("probe", searcher, 1, ORIGIN_DRIVER);
  } catch (...) {
    restore_context(&econ);
    CONFIG_INT(__RC_LAZY_RESETS__) = saved_lazy_resets;
    CONFIG_INT(__RC_NO_RESETS__) = saved_no_resets;
    g_current_gametick = saved_gametick;
    FAIL() << "unexpected error() during present-after-reset probe";
    return;
  }
  pop_context(&econ);

  CONFIG_INT(__RC_LAZY_RESETS__) = saved_lazy_resets;
  CONFIG_INT(__RC_NO_RESETS__) = saved_no_resets;
  g_current_gametick = saved_gametick;

  ASSERT_NE(env, nullptr);
  EXPECT_TRUE(env->flags & O_DESTRUCTED);
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->type, T_NUMBER);
  EXPECT_EQ(ret->u.number, 0);
#endif
}

// issue #968: with "reversible explode string" semantics, a string made
// entirely of delimiters must still split into n+1 empty fields so that
// implode(explode(s, d), d) == s.
TEST_F(DriverTest, ExplodeReversibleAllDelimiters) {
  array_t* v = explode_string("a", 1, "a", 1, true);
  ASSERT_EQ(v->size, 2);
  EXPECT_STREQ(v->item[0].u.string, "");
  EXPECT_STREQ(v->item[1].u.string, "");
  char* joined = implode_string(v, "a", 1);
  EXPECT_STREQ(joined, "a");
  FREE_MSTR(joined);
  free_array(v);

  v = explode_string("abab", 4, "ab", 2, true);
  ASSERT_EQ(v->size, 3);
  joined = implode_string(v, "ab", 2);
  EXPECT_STREQ(joined, "abab");
  FREE_MSTR(joined);
  free_array(v);

  // Non-reversible behavior is unchanged: no fields at all. (The result
  // is the static the_null_array; nothing to free.)
  v = explode_string("a", 1, "a", 1, false);
  EXPECT_EQ(v->size, 0);
}

// issue #1366: explode() became superlinear in token count because
// EGCIterator::reset() rescanned the remaining string for ASCII on every
// delimiter. Pin the many-token ASCII split. config.test sets
// `maximum array size` to 100000; stay well under that.
TEST_F(DriverTest, ExplodeManyAsciiTokens) {
  constexpr int kTokens = 8000;
  std::string s;
  s.reserve(kTokens * 11);
  for (int i = 0; i < kTokens; i++) {
    if (i) s.push_back(' ');
    s += "abcdefghij";
  }
  array_t* v = explode_string(s.c_str(), static_cast<int>(s.size()), " ", 1, false);
  ASSERT_EQ(v->size, kTokens);
  EXPECT_STREQ(v->item[0].u.string, "abcdefghij");
  EXPECT_STREQ(v->item[kTokens - 1].u.string, "abcdefghij");
  free_array(v);
}

// strstr used to accept a delimiter that started inside the counted
// length and ran into bytes past it (left behind by trailing-delimiter
// trim). ASCII find/rfind was already correct; the non-ASCII strstr
// path then let sourcelen go negative and SIGSEGV'd. Pin both.
TEST_F(DriverTest, ExplodeDelimiterMustNotMatchPastCountedLength) {
  array_t* v = explode_string("ab---", 5, "--", 2, false);
  ASSERT_EQ(v->size, 1);
  EXPECT_STREQ(v->item[0].u.string, "ab-");
  free_array(v);

  // Three dashes: one trailing `--` is skipped, leftover dash stays in
  // the field. Five dashes: two trailing `--`, skip one, keep one empty.
  std::string han3 = "\xe4\xbd\xa0---";  // 你---
  v = explode_string(han3.c_str(), static_cast<int>(han3.size()), "--", 2, false);
  ASSERT_EQ(v->size, 1);
  EXPECT_STREQ(v->item[0].u.string, "\xe4\xbd\xa0-");
  free_array(v);

  std::string han = "\xe4\xbd\xa0-----";  // 你-----
  v = explode_string(han.c_str(), static_cast<int>(han.size()), "--", 2, false);
  ASSERT_EQ(v->size, 2);
  EXPECT_STREQ(v->item[0].u.string, "\xe4\xbd\xa0-");
  EXPECT_STREQ(v->item[1].u.string, "");
  free_array(v);

  v = explode_string(han.c_str(), static_cast<int>(han.size()), "--", 2, true);
  ASSERT_EQ(v->size, 3);
  EXPECT_STREQ(v->item[0].u.string, "\xe4\xbd\xa0-");
  EXPECT_STREQ(v->item[1].u.string, "");
  EXPECT_STREQ(v->item[2].u.string, "");
  char* joined = implode_string(v, "--", 2);
  EXPECT_STREQ(joined, han.c_str());
  FREE_MSTR(joined);
  free_array(v);

  std::string cafe = "caf\xc3\xa9 text\n\n\n\n\n";
  v = explode_string(cafe.c_str(), static_cast<int>(cafe.size()), "\n\n", 2, false);
  ASSERT_EQ(v->size, 2);
  EXPECT_STREQ(v->item[0].u.string, "caf\xc3\xa9 text\n");
  EXPECT_STREQ(v->item[1].u.string, "");
  free_array(v);

  std::string cr = "a\r\nb-----";
  v = explode_string(cr.c_str(), static_cast<int>(cr.size()), "--", 2, false);
  ASSERT_EQ(v->size, 2);
  EXPECT_STREQ(v->item[0].u.string, "a\r\nb-");
  EXPECT_STREQ(v->item[1].u.string, "");
  free_array(v);
}

// Trailing-delimiter walk reset()s to a shrinking prefix once per match.
// Pin many trailing ASCII delimiters (sibling of ExplodeManyAsciiTokens).
TEST_F(DriverTest, ExplodeManyTrailingDelimiters) {
  constexpr int kDelims = 8000;
  std::string s = "x";
  s.append(kDelims, ' ');
  array_t* v = explode_string(s.c_str(), static_cast<int>(s.size()), " ", 1, false);
  ASSERT_EQ(v->size, kDelims);  // "x" plus (n-1) trailing empties after skipping one
  EXPECT_STREQ(v->item[0].u.string, "x");
  EXPECT_STREQ(v->item[kDelims - 1].u.string, "");
  free_array(v);
}

// Regression test for a heap-use-after-free in dealloc_object()
// (src/vm/internal/base/object.cc): destruct_object() pushes the object
// onto the global obj_list_destruct queue (simulate.cc); on the unfixed
// binary, dealloc_object() never unlinked the object from that queue when
// its ref count hit 0, so a same-call-sequence destruct+free of object A
// left obj_list_destruct pointing at freed memory. The very next
// destruct_object() call anywhere -- here, on an unrelated object B --
// then wrote through that dangling head pointer. Fails under ASan on the
// unfixed binary; on a plain build it would silently corrupt whatever
// memory A's address gets reused for.
TEST_F(DriverTest, DestructThenImmediateFreeDoesNotDangleObjListDestruct) {
  object_t* a = nullptr;
  object_t* b = nullptr;
  RunGuarded([&] { a = load_object_from_source("void bump() {}\n", "lifecycle_head_a", 0); });
  RunGuarded([&] { b = load_object_from_source("void bump() {}\n", "lifecycle_head_b", 0); });
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  RunGuarded([&] {
    destruct_object(a);
    free_object(&a, "DestructThenImmediateFreeDoesNotDangleObjListDestruct");
  });
  RunGuarded([&] {
    destruct_object(b);
    free_object(&b, "DestructThenImmediateFreeDoesNotDangleObjListDestruct");
  });
}

// Regression test for the general (not just head) case of the same bug:
// destructing A, B, C in order chains obj_list_destruct as C -> B -> A.
// Freeing the MIDDLE object (B) directly -- exactly what reclaim_objects()
// does when it finds a stray reference to an already-destructed object --
// must correctly relink C's neighbor pointer to skip the freed B, or a
// later destruct_object() call (which touches the current head's
// neighbor pointers) dereferences freed memory.
TEST_F(DriverTest, MidChainFreeKeepsObjListDestructWalkable) {
  object_t* a = nullptr;
  object_t* b = nullptr;
  object_t* c = nullptr;
  object_t* d = nullptr;
  RunGuarded([&] { a = load_object_from_source("void bump() {}\n", "lifecycle_mid_a", 0); });
  RunGuarded([&] { b = load_object_from_source("void bump() {}\n", "lifecycle_mid_b", 0); });
  RunGuarded([&] { c = load_object_from_source("void bump() {}\n", "lifecycle_mid_c", 0); });
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);
  ASSERT_NE(c, nullptr);

  RunGuarded([&] { destruct_object(a); });
  RunGuarded([&] { destruct_object(b); });
  RunGuarded([&] { destruct_object(c); });

  // Free the middle object directly, simulating reclaim_objects() dropping
  // a stray reference to a destructed object mid-queue.
  RunGuarded([&] { free_object(&b, "MidChainFreeKeepsObjListDestructWalkable"); });

  // Destructing (and freeing) a 4th object exercises the current
  // obj_list_destruct head's neighbor pointers -- on the unfixed binary
  // this is where the stale link left by the mid-chain free above would
  // be dereferenced.
  RunGuarded([&] { d = load_object_from_source("void bump() {}\n", "lifecycle_mid_d", 0); });
  ASSERT_NE(d, nullptr);
  RunGuarded([&] {
    destruct_object(d);
    free_object(&d, "MidChainFreeKeepsObjListDestructWalkable");
  });

  RunGuarded([&] { free_object(&c, "MidChainFreeKeepsObjListDestructWalkable"); });
  RunGuarded([&] { free_object(&a, "MidChainFreeKeepsObjListDestructWalkable"); });
}

// Regression test for an object-ref over-decrement in the destruct sweep:
// the obj_list_destruct queue used to ride on next_all/prev_all, which DEBUG
// builds immediately reuse for the obj_list_dangling leak-hunting list.
// Once a sweep left a still-referenced survivor behind (its next_all now
// encoding the dangling chain), the NEXT sweep's next_all walk strayed from
// the fresh queue into the dangling chain and ran destruct2() -- and its
// free_object() -- on the survivor a second time, deallocating an object
// other holders still referenced (issue #1327's corruption class). The
// queue now rides its own next_destruct link.
TEST_F(DriverTest, SweepDoesNotRevisitSurvivorsOfPreviousSweep) {
  object_t* a = nullptr;
  object_t* b = nullptr;
  RunGuarded([&] { a = load_object_from_source("void bump() {}\n", "lifecycle_sweep_a", 0); });
  RunGuarded([&] { b = load_object_from_source("void bump() {}\n", "lifecycle_sweep_b", 0); });
  ASSERT_NE(a, nullptr);
  ASSERT_NE(b, nullptr);

  // Simulate an LPC variable still referencing a across its destruct.
  add_ref(a, "SweepDoesNotRevisitSurvivorsOfPreviousSweep");

  RunGuarded([&] { destruct_object(a); });
  RunGuarded([&] { remove_destructed_objects(); });  // a survives: we hold a ref

  RunGuarded([&] { destruct_object(b); });
  RunGuarded([&] { remove_destructed_objects(); });  // must not destruct2(a) again

  // Releasing our reference must be the deallocating drop; on the unfixed
  // binary the second sweep already freed a and this is a use-after-free
  // (caught by ASan) / double dealloc.
  RunGuarded([&] { free_object(&a, "SweepDoesNotRevisitSurvivorsOfPreviousSweep"); });
}

namespace {
// A holder whose mapping key and object variable both reference `x`, so a
// reclaim walk of the holder must drop exactly two references to it.
const char* const kReclaimHolderSource =
    "mapping m;\n"
    "object o;\n"
    "void hold(object x) { m = ([ x : 1 ]); o = x; }\n"
    "int held() { return sizeof(m); }\n";

void reclaim_holder_hold(object_t* h, object_t* x) {
  RunGuarded([&] {
    current_object = master_ob;
    vm::Call(vm::Value::object(x)).apply("hold", h, ORIGIN_DRIVER);
  });
}

LPC_INT reclaim_holder_held(object_t* h) {
  LPC_INT n = -1;
  RunGuarded([&] {
    current_object = master_ob;
    vm::CallResult r = vm::Call().apply("held", h, ORIGIN_DRIVER);
    ASSERT_TRUE(r.is(T_NUMBER));
    n = r->u.number;
  });
  return n;
}
}  // namespace

// The incremental reclaim pass ('reclaim slice budget') walks the object list
// a step at a time and must clear what a whole walk clears: here a mapping
// key and a variable, both referencing a destructed object.
TEST_F(DriverTest, IncrementalReclaimPassClearsReferencesStepByStep) {
  object_t* x = nullptr;
  object_t* h = nullptr;
  RunGuarded([&] { x = load_object_from_source("void bump() {}\n", "reclaim_inc_x", 0); });
  RunGuarded([&] { h = load_object_from_source(kReclaimHolderSource, "reclaim_inc_h", 0); });
  ASSERT_NE(x, nullptr);
  ASSERT_NE(h, nullptr);
  // Our own reference keeps x allocated once the pass drops the holder's two;
  // the destructed-object sweep below releases the one obj_list held.
  add_ref(x, "IncrementalReclaimPassClearsReferencesStepByStep");
  reclaim_holder_hold(h, x);
  RunGuarded([&] { destruct_object(x); });
  RunGuarded([&] { remove_destructed_objects(); });
  ASSERT_EQ(reclaim_holder_held(h), 1);
  auto const before = x->ref;  // ours + the mapping key + `o`

  ASSERT_FALSE(reclaim_pass_running());
  reclaim_pass_start();
  ASSERT_TRUE(reclaim_pass_running());
  int steps = 1;
  while (!reclaim_pass_step(std::chrono::microseconds(0))) {
    steps++;
  }
  EXPECT_FALSE(reclaim_pass_running());
  // A zero budget walks one object a step, and the list holds more than one.
  EXPECT_GT(steps, 1);
  EXPECT_EQ(x->ref, before - 2);
  EXPECT_GE(reclaim_pass_cleaned(), 2);
  EXPECT_EQ(reclaim_holder_held(h), 0);

  free_object(&x, "IncrementalReclaimPassClearsReferencesStepByStep");
  RunGuarded([&] {
    destruct_object(h);
    free_object(&h, "IncrementalReclaimPassClearsReferencesStepByStep");
  });
}

// The pass rests on the next object it will walk. Destructing that object
// between steps must move the pass on to the rest of the list, not end it
// there or leave it pointing at an object that has left obj_list.
TEST_F(DriverTest, IncrementalReclaimPassSurvivesDestructOfItsNextObject) {
  object_t* x = nullptr;
  object_t* h = nullptr;
  object_t* k = nullptr;
  RunGuarded([&] { x = load_object_from_source("void bump() {}\n", "reclaim_cur_x", 0); });
  RunGuarded([&] { h = load_object_from_source(kReclaimHolderSource, "reclaim_cur_h", 0); });
  ASSERT_NE(x, nullptr);
  ASSERT_NE(h, nullptr);
  add_ref(x, "IncrementalReclaimPassSurvivesDestructOfItsNextObject");
  reclaim_holder_hold(h, x);
  RunGuarded([&] { destruct_object(x); });
  RunGuarded([&] { remove_destructed_objects(); });
  auto const before = x->ref;  // ours + the mapping key + `o`

  // Newest objects are linked at the head, so k is where the pass starts and
  // h lies behind it. We hold no reference to k: the sweep frees it, so a
  // cursor left resting on it would be a use after free.
  RunGuarded([&] { k = load_object_from_source("void bump() {}\n", "reclaim_cur_k", 0); });
  ASSERT_NE(k, nullptr);
  ASSERT_EQ(obj_list, k);
  reclaim_pass_start();
  RunGuarded([&] { destruct_object(k); });
  RunGuarded([&] { remove_destructed_objects(); });

  while (!reclaim_pass_step(std::chrono::microseconds(0))) {
  }
  EXPECT_EQ(x->ref, before - 2);
  EXPECT_EQ(reclaim_holder_held(h), 0);

  free_object(&x, "IncrementalReclaimPassSurvivesDestructOfItsNextObject");
  RunGuarded([&] {
    destruct_object(h);
    free_object(&h, "IncrementalReclaimPassSurvivesDestructOfItsNextObject");
  });
}

// Companion GTest for the "intended use" replace_program() demo
// (testsuite/clone/replace_program/demo_poly_*.lpc) -- the
// legitimate runtime-polymorphism counterpart to the redundant
// self-target no-op bug fixed elsewhere in replace_program.cc. See the
// shell fixture's header comment for the full pattern writeup.
//
// /single/tests/efuns/replace_program_polymorphism_demo.lpc (the LPC-level
// companion) can only observe that a swap got PENDING: replace_programs()
// only runs off the backend's gametick queue (vm.cc's
// remove_destructed_objects(), reached via add_gametick_event() /
// call_remove_destructed_objects() in backend.cc), and the LPC test
// harness's single top-level -ftest run never yields back to the real
// event loop mid-suite, so no gametick ever elapses between two test
// files. This GTest uses the same technique this file already
// establishes for the sibling obj_list_destruct sweep (see
// SweepDoesNotRevisitSurvivorsOfPreviousSweep above): call
// remove_destructed_objects() directly to force replace_programs() to run
// synchronously, so we can prove the shell ACTUALLY becomes its chosen
// concrete class -- not merely that a swap got queued.
//
// Coverage note: relying solely on the shell's real random() path would
// make branch coverage probabilistic -- each of goblin/wolf/ghost only
// ~1/3 likely per run, and wolf/ghost specifically (the two species whose
// var_offset within the shell is nonzero, see
// demo_poly_shell.lpc's inherit order) hit only
// ~2/3 of runs combined, so a var_offset regression could pass a given CI
// run roughly 1/3 of the time. This test keeps ONE random-path clone (to
// keep exercising that real spawn-table randomness genuinely works) and
// adds THREE deterministic clones via create()'s forced_species argument
// (one per species), so all three -- including both nonzero-var_offset
// ones -- land unconditionally on every run.
TEST_F(DriverTest, ReplaceProgramPolymorphicShellDemoLandsForReal) {
  object_t* ob = nullptr;
  // find_object() loads (and runs create() on) the shell's blueprint.
  // With no forced_species argument, create() exercises the real runtime
  // decision via random() among the 3 concrete candidate types -- which
  // one it lands on doesn't matter below, only that it lands on exactly
  // one of them, consistently, before vs. after the swap.
  RunGuarded(
      [&] { ob = find_object("/clone/replace_program/demo_poly_shell"); });
  ASSERT_NE(ob, nullptr);

  // Pre-sweep: this is still, literally, the shell's own program -- which
  // already contains all 3 candidates' code (replace_program() can only
  // target something already inherited, see the shell fixture's header),
  // so all 3 markers resolve...
  EXPECT_NE(safe_apply("is_goblin", ob, 0, ORIGIN_DRIVER), nullptr);
  EXPECT_NE(safe_apply("is_wolf", ob, 0, ORIGIN_DRIVER), nullptr);
  EXPECT_NE(safe_apply("is_ghost", ob, 0, ORIGIN_DRIVER), nullptr);
  // ...and so does the shell's own (about-to-be-shed) machinery.
  svalue_t* shell_marker = safe_apply("shell_only_marker", ob, 0, ORIGIN_DRIVER);
  ASSERT_NE(shell_marker, nullptr);
  ASSERT_EQ(shell_marker->type, T_STRING);
  EXPECT_STREQ(shell_marker->u.string, "shell");

  // Deterministic clones: one per species, via create()'s forced_species
  // argument (demo_poly_shell.lpc's create(string
  // forced_species)). clone_object() (vm/internal/simulate.h) takes its
  // create() arguments off the top of the LPC stack -- push the species
  // string, then pass a count of 1 -- and, unlike find_object(), asserts a
  // live current_object (DEBUG_CHECK in simulate.cc), so set one first,
  // matching the convention other tests in this file use (e.g.
  // TestCompileDumpProgWorks above).
  object_t* goblin_ob = nullptr;
  object_t* wolf_ob = nullptr;
  object_t* ghost_ob = nullptr;
  RunGuarded([&] {
    current_object = master_ob;
    push_constant_string("goblin");
    goblin_ob = clone_object("/clone/replace_program/demo_poly_shell", 1);
  });
  RunGuarded([&] {
    current_object = master_ob;
    push_constant_string("wolf");
    wolf_ob = clone_object("/clone/replace_program/demo_poly_shell", 1);
  });
  RunGuarded([&] {
    current_object = master_ob;
    push_constant_string("ghost");
    ghost_ob = clone_object("/clone/replace_program/demo_poly_shell", 1);
  });
  ASSERT_NE(goblin_ob, nullptr);
  ASSERT_NE(wolf_ob, nullptr);
  ASSERT_NE(ghost_ob, nullptr);

  // Force the deferred sweep that an ordinary run only ever reaches via
  // the backend's tick queue. replace_programs() (replace_program.cc)
  // walks the ENTIRE obj_list_replace queue unconditionally, so one call
  // lands all 4 pending objects (the random one plus the 3 forced ones)
  // together.
  RunGuarded([&] { remove_destructed_objects(); });

  // Post-sweep: the shell has genuinely become exactly ONE concrete
  // class -- exactly one of the 3 markers still resolves...
  bool goblin = safe_apply("is_goblin", ob, 0, ORIGIN_DRIVER) != nullptr;
  bool wolf = safe_apply("is_wolf", ob, 0, ORIGIN_DRIVER) != nullptr;
  bool ghost = safe_apply("is_ghost", ob, 0, ORIGIN_DRIVER) != nullptr;
  EXPECT_EQ(goblin + wolf + ghost, 1)
      << "expected exactly one candidate to survive the swap; got goblin="
      << goblin << " wolf=" << wolf << " ghost=" << ghost;

  // ...and attack_damage()/query_hp() agree with whichever one it is --
  // proving the swap didn't just add the chosen candidate's marker
  // alongside the others, it made this object literally BE that
  // candidate's own compiled program (var_offset-correct and all).
  //
  // apply()/safe_apply() both return a pointer into ONE shared static
  // (apply_ret_value, see vm/internal/apply.cc) -- it must be consumed
  // (copied out) before the next apply() call, or a second call silently
  // overwrites what the first call's pointer points to.
  svalue_t* dmg_sv = safe_apply("attack_damage", ob, 0, ORIGIN_DRIVER);
  ASSERT_NE(dmg_sv, nullptr);
  ASSERT_EQ(dmg_sv->type, T_NUMBER);
  LPC_INT dmg = dmg_sv->u.number;

  svalue_t* hp_sv = safe_apply("query_hp", ob, 0, ORIGIN_DRIVER);
  ASSERT_NE(hp_sv, nullptr);
  ASSERT_EQ(hp_sv->type, T_NUMBER);
  LPC_INT hp = hp_sv->u.number;

  if (goblin) {
    EXPECT_EQ(dmg, 3);
    EXPECT_EQ(hp, 8);
  } else if (wolf) {
    EXPECT_EQ(dmg, 5);
    EXPECT_EQ(hp, 12);
  } else if (ghost) {
    EXPECT_EQ(dmg, 2);
    EXPECT_EQ(hp, 6);
  }

  // The shell's own machinery, and the other 2 candidates', are
  // genuinely GONE -- shed for real, not merely shadowed by an override
  // -- proving this was a real structural transformation, matching what
  // replace_programs()'s variable-trimming code actually does, not just
  // an additive change.
  EXPECT_EQ(safe_apply("shell_only_marker", ob, 0, ORIGIN_DRIVER), nullptr);

  // Now the deterministic part: each forced clone must have landed on
  // EXACTLY its forced species, not merely "some" species -- this is what
  // actually pins var_offset correctness for wolf/ghost on every run.
  struct Expected {
    object_t* obj;
    const char* label;
    bool want_goblin, want_wolf, want_ghost;
    LPC_INT want_dmg, want_hp;
  };
  Expected cases[] = {
      {goblin_ob, "goblin", true, false, false, 3, 8},
      {wolf_ob, "wolf", false, true, false, 5, 12},
      {ghost_ob, "ghost", false, false, true, 2, 6},
  };
  for (auto& c : cases) {
    bool c_goblin = safe_apply("is_goblin", c.obj, 0, ORIGIN_DRIVER) != nullptr;
    bool c_wolf = safe_apply("is_wolf", c.obj, 0, ORIGIN_DRIVER) != nullptr;
    bool c_ghost = safe_apply("is_ghost", c.obj, 0, ORIGIN_DRIVER) != nullptr;
    EXPECT_EQ(c_goblin, c.want_goblin) << "forced_species=" << c.label;
    EXPECT_EQ(c_wolf, c.want_wolf) << "forced_species=" << c.label;
    EXPECT_EQ(c_ghost, c.want_ghost) << "forced_species=" << c.label;

    svalue_t* c_dmg_sv = safe_apply("attack_damage", c.obj, 0, ORIGIN_DRIVER);
    ASSERT_NE(c_dmg_sv, nullptr) << "forced_species=" << c.label;
    ASSERT_EQ(c_dmg_sv->type, T_NUMBER);
    EXPECT_EQ(c_dmg_sv->u.number, c.want_dmg) << "forced_species=" << c.label;

    svalue_t* c_hp_sv = safe_apply("query_hp", c.obj, 0, ORIGIN_DRIVER);
    ASSERT_NE(c_hp_sv, nullptr) << "forced_species=" << c.label;
    ASSERT_EQ(c_hp_sv->type, T_NUMBER);
    EXPECT_EQ(c_hp_sv->u.number, c.want_hp) << "forced_species=" << c.label;

    EXPECT_EQ(safe_apply("shell_only_marker", c.obj, 0, ORIGIN_DRIVER), nullptr)
        << "forced_species=" << c.label;
  }
}

// Regression GTest for Bug 1 and Bug 2 (see
// replace_program_bug1_last_call_wins.lpc / replace_program_bug2_private_flags.lpc
// and the /clone/replace_program/replace_bug1_*/replace_bug2_* fixtures for the full
// scenario writeups). Both bugs are fixes to the SAME no-op fast path in
// f_replace_program() (src/packages/core/replace_program.cc), both are
// only observable by forcing the deferred sweep synchronously (see
// ReplaceProgramPolymorphicShellDemoLandsForReal above for why an
// LPC-level test alone can't observe this), and both are otherwise
// mechanically identical: clone a fixture, assert its pre-swap state,
// force ONE shared remove_destructed_objects() sweep (it walks the
// entire obj_list_replace queue unconditionally, so a single call lands
// every pending entry from both scenarios together -- exactly what a
// real backend tick does when multiple objects have pending swaps), then
// assert each fixture's post-swap state. Kept as two clearly-labeled
// SCOPED_TRACE blocks rather than two full test functions: a failure in
// either block still names exactly which scenario broke.
//
// Bug 1: the no-op fast path used to return early WITHOUT consulting an
// already-pending entry, so a genuine first call followed by a no-op
// second call left the FIRST call's stale target pending instead of the
// second (last) call's target -- violating
// retrieve_replace_program_entry()'s "last call wins" contract, which
// every OTHER repeated-replace_program()-call case in the driver honors.
//
// Bug 2: replace_program_is_noop() used to compare only resolved
// function_t* IDENTITY between cur_prog and new_prog, missing that the
// SAME function can carry genuinely different, behaviorally-relevant
// ACCESS flags depending on which program's own function_flags[] you
// read it through -- copy_new_function() (compiler.cc) demotes 'private'
// to 'hidden' when a function is copied down an inherit edge, purely as
// a side effect of being inherited, with no change to the underlying
// bytecode/function_t. Bug 2's block proves this is a REAL, observable
// behavioral difference (not just a theoretical flag mismatch) by
// exercising apply.cc's actual permission check via a self-call-other,
// both pre- and post-swap.
// Debug-only: stack_in_use_as_temporary and break_point() both exist only
// under DEBUG (interpret.cc), so there is nothing to check in a release
// build -- and nothing to link against either.
#ifdef DEBUG
TEST_F(DriverTest, ForeachTemporariesRestoredOnUnwind) {
  // foreach bumps stack_in_use_as_temporary so break_point() knows the
  // temporaries sitting above fp are legitimate, and F_EXIT_FOREACH retires
  // them. An error thrown out of the loop never reaches that opcode, so only
  // the unwind can put the counter back -- and error_context_t does not carry
  // it. Before this was fixed, one catch() of an error inside a foreach left
  // the count at 1 for the life of the process, and break_point() only checks
  // the stack when the count is ZERO: the check silently stopped running for
  // all later LPC. Nothing in the LPC suite can observe that, hence a unit
  // test reading the counter directly.
  extern int stack_in_use_as_temporary;
  error_context_t econ{};
  save_context(&econ);
  try {
    auto* ob = find_object("/clone/foreach_unwind");
    ASSERT_NE(ob, nullptr);
    current_object = master_ob;

    int const before = stack_in_use_as_temporary;
    apply("caught_in_foreach", ob, 0, ORIGIN_DRIVER);
    EXPECT_EQ(before, stack_in_use_as_temporary)
        << "catch() of an error inside a foreach leaked temporaries";

    apply("caught_in_nested_foreach", ob, 0, ORIGIN_DRIVER);
    EXPECT_EQ(before, stack_in_use_as_temporary)
        << "the same, unwinding through two open loops";
    pop_context(&econ);
  } catch (const char* e) {
    restore_context(&econ);
    pop_context(&econ);
    FAIL() << "unexpected error: " << e;
  }
}
#endif  // DEBUG

TEST_F(DriverTest, MissingEfunTableNamesOnlyAbsentPackages) {
  // packages_missing_efuns.autogen.h lists the efuns of packages this build
  // does NOT have, so "Undefined function hash" can say which package `hash`
  // would have come from (#1352). The note is only trustworthy if a hit means
  // exactly "not compiled in" -- an entry naming an efun this driver DOES
  // have would attach it to an ordinary typo'd call instead. The generator
  // scans only disabled packages' spec files; this pins that it stays so.
  //
  // A build with every package enabled leaves the table empty, which is a
  // valid outcome and not a reason to fail.
  for (const auto& entry : missing_efuns) {
    if (entry.name == nullptr) {
      break;  // sentinel; an all-packages-enabled build has only this
    }
    ASSERT_NE(entry.package, nullptr);
    EXPECT_STRNE(entry.name, "") << "an entry with no efun name";
    EXPECT_EQ(0, strncmp(entry.package, "PACKAGE_", 8))
        << "package should be a PACKAGE_* option, got: " << entry.package;

    ident_hash_elem_t* ihe = lookup_ident(entry.name);
    EXPECT_FALSE(ihe != nullptr && (ihe->token & IHE_EFUN))
        << entry.name << " is listed as needing " << entry.package
        << " but this driver HAS it as an efun -- the note would be wrong";
  }
}

TEST_F(DriverTest, ReplaceProgramLandedSwapSemantics) {
  // --- Bug 1 setup: last-call-wins -------------------------------------
  object_t* bug1_ob = nullptr;
  // find_object() loads (and runs create() on) the shell's blueprint --
  // same technique as the polymorphism demo test above.
  RunGuarded([&] { bug1_ob = find_object("/clone/replace_program/replace_bug1_shell"); });
  ASSERT_NE(bug1_ob, nullptr);
  {
    SCOPED_TRACE("bug1: last-call-wins after a no-op second call");
    // Pre-sweep: still literally the shell's own program, which already
    // contains both Y's and BASE's content (replace_program() can only
    // target something already inherited). Note base_marker() is present
    // both pre-sweep AND if the object ends up landing on BASE -- it
    // does NOT discriminate "never swapped" from "correctly swapped to
    // BASE", by design (the shell is a bare passthrough of BASE, so they
    // are functionally identical). Neither does y_marker(): BASE itself
    // inherits Y, so y_marker() stays resolvable on EVERY possible
    // outcome here (unswapped shell, landed on Y, or landed on BASE) --
    // it cannot discriminate anything either. The only way to tell
    // exactly which program the object structurally ended up with is to
    // check ob->prog->filename directly, below.
    EXPECT_NE(safe_apply("y_marker", bug1_ob, 0, ORIGIN_DRIVER), nullptr);
    EXPECT_NE(safe_apply("base_marker", bug1_ob, 0, ORIGIN_DRIVER), nullptr);
    ASSERT_NE(bug1_ob->prog, nullptr);
    EXPECT_STREQ(bug1_ob->prog->filename, "clone/replace_program/replace_bug1_shell.lpc");
  }

  // --- Bug 2 setup: private access flags survive the swap --------------
  object_t* bug2_ob = nullptr;
  RunGuarded([&] { bug2_ob = find_object("/clone/replace_program/replace_bug2_wrapper"); });
  ASSERT_NE(bug2_ob, nullptr);
  {
    SCOPED_TRACE("bug2: private-flags-affect-self-call-permission, pre-swap");
    // Pre-sweep: ob->prog is still literally the wrapper's own compiled
    // program. Its own function_flags entry for secret() was demoted
    // from the base's DECL_PRIVATE to DECL_HIDDEN by copy_new_function()
    // purely because it got copied down an inherit edge -- apply()'s
    // permission check requires DECL_PRIVATE for a self-call-other, and
    // DECL_HIDDEN doesn't meet that bar, so this must be REJECTED
    // (evaluates to 0), not succeed.
    svalue_t* pre = safe_apply("try_call_secret_via_self", bug2_ob, 0, ORIGIN_DRIVER);
    ASSERT_NE(pre, nullptr);
    ASSERT_EQ(pre->type, T_NUMBER);
    EXPECT_EQ(pre->u.number, 0)
        << "expected the self-call to be rejected pre-swap (the wrapper's "
           "own copy of secret() is DECL_HIDDEN, not DECL_PRIVATE)";
  }

  // Force the deferred sweep that an ordinary run only ever reaches via
  // the backend's tick queue -- ONE call lands both bug1_ob's and
  // bug2_ob's pending entries together.
  RunGuarded([&] { remove_destructed_objects(); });

  {
    SCOPED_TRACE("bug1: last-call-wins after a no-op second call");
    // Post-sweep: last-call-wins means the object must have
    // STRUCTURALLY become BASE's own compiled program (the second/last
    // call's target) -- not Y's (the stale first call's target, what the
    // unfixed driver incorrectly produced), and not still the shell's
    // own (i.e. not "no swap happened at all", which a wrongly-taken
    // no-op fast path on BOTH calls could also produce).
    ASSERT_NE(bug1_ob->prog, nullptr);
    EXPECT_STREQ(bug1_ob->prog->filename, "clone/replace_program/replace_bug1_base.lpc")
        << "expected the object to have structurally become BASE (the "
           "second/last call's target); landing on Y or staying as the "
           "shell both indicate the no-op second call was mishandled";
  }

  {
    SCOPED_TRACE("bug2: private-flags-affect-self-call-permission, post-swap");
    // Post-sweep: Bug 2's fix correctly refused the no-op fast path (the
    // DECL_PRIVATE vs. DECL_HIDDEN mismatch on secret() was detected),
    // so a real pending swap got registered and landed -- ob->prog is
    // genuinely the base program now, whose own function_flags entry for
    // secret() is DECL_PRIVATE, which DOES meet apply()'s self-call bar.
    ASSERT_NE(bug2_ob->prog, nullptr);
    EXPECT_STREQ(bug2_ob->prog->filename, "clone/replace_program/replace_bug2_private_base.lpc");
    svalue_t* post = safe_apply("try_call_secret_via_self", bug2_ob, 0, ORIGIN_DRIVER);
    ASSERT_NE(post, nullptr);
    ASSERT_EQ(post->type, T_NUMBER);
    EXPECT_EQ(post->u.number, 42)
        << "expected the self-call to succeed post-swap (the base's own "
           "secret() is genuinely DECL_PRIVATE)";
  }
}

// ---------------------------------------------------------------------------
// net_dead teardown stress tests (issue #1327).
//
// remove_interactive(ob, 0) runs the net_dead() apply -- arbitrary LPC --
// and then tears the connection down. The classic linkdead idiom has
// net_dead() call exec() to re-home the connection into a fresh "ghost"
// body; exec() releases ob's interactive reference and moves both ip->ob
// and the counted ref to the new body. The teardown used to keep operating
// on the ORIGINAL ob: it freed the ip the new body still pointed at, nulled
// the wrong object's ->interactive, and decremented ob's refcount a second
// time -- draining a live object toward ref 0 (the "ref count 0, but not
// destructed" fatal). These tests fabricate a minimal transport-less
// interactive (all the teardown's transport/telnet/translator branches are
// null-guarded) and hammer every net_dead shape, asserting exact refcount
// deltas each iteration.
// ---------------------------------------------------------------------------

namespace {

interactive_t* fabricate_interactive(object_t* ob) {
  interactive_t* ip = user_add();  // zeroed; transport/telnet/trans all null
  ip->phase = ConnPhase::Attached;
  ip->ob = ob;
  ip->prompt = "> ";
  ob->interactive = ip;
  ob->flags |= O_ONCE_INTERACTIVE;
  add_ref(ob, "fabricate_interactive");  // the connection's ref, as new_user takes
  return ip;
}

// Reads an object-typed global out of a (possibly destructed, not yet swept)
// object's variable block without running LPC.
object_t* read_object_global(object_t* ob, int index) {
  if (!ob->prog || index >= ob->prog->num_variables_total) {
    return nullptr;
  }
  svalue_t* v = &ob->variables[index];
  return v->type == T_OBJECT ? v->u.ob : nullptr;
}

}  // namespace

// net_dead() exec()s the connection into a ghost: the teardown must release
// the ghost's interactive state, not the old body's.
TEST_F(DriverTest, NetDeadExecGhostStress) {
  const char* src =
      "object ghost;\n"
      "void net_dead() { ghost = new(\"/clone/testob1\"); exec(ghost, this_object()); }\n";

  for (int i = 0; i < 150; i++) {
    object_t* body = nullptr;
    std::string name = "netdead_exec_" + std::to_string(i);
    RunGuarded([&] { body = load_object_from_source(src, name.c_str(), 0); });
    ASSERT_NE(body, nullptr);

    uint32_t const ref_before = body->ref;
    fabricate_interactive(body);
    ASSERT_EQ(body->ref, ref_before + 1);

    RunGuarded([&] { remove_interactive(body, 0); });

    // exec() released the interactive ref net_dead's connection held on
    // body; the teardown must have released the GHOST's, not body's again.
    EXPECT_EQ(body->interactive, nullptr);
    EXPECT_FALSE(body->flags & O_DESTRUCTED);
    EXPECT_EQ(body->ref, ref_before) << "iteration " << i;
    EXPECT_TRUE(users().empty());

    object_t* ghost = read_object_global(body, 0);
    ASSERT_NE(ghost, nullptr);
    EXPECT_FALSE(ghost->flags & O_DESTRUCTED);
    // The unfixed teardown left ghost->interactive pointing at the freed ip.
    EXPECT_EQ(ghost->interactive, nullptr) << "iteration " << i;
    EXPECT_TRUE(ghost->flags & O_ONCE_INTERACTIVE);

    RunGuarded([&] { destruct_object(ghost); });
    RunGuarded([&] {
      destruct_object(body);
      free_object(&body, "NetDeadExecGhostStress");
    });
    if (i % 16 == 0) {
      RunGuarded([&] { remove_destructed_objects(); });
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });
}

// Baseline: net_dead() that leaves the connection alone. The teardown
// releases exactly the one interactive ref.
TEST_F(DriverTest, NetDeadPlainStress) {
  const char* src = "int dead;\nvoid net_dead() { dead++; }\n";

  for (int i = 0; i < 100; i++) {
    object_t* body = nullptr;
    std::string name = "netdead_plain_" + std::to_string(i);
    RunGuarded([&] { body = load_object_from_source(src, name.c_str(), 0); });
    ASSERT_NE(body, nullptr);

    uint32_t const ref_before = body->ref;
    fabricate_interactive(body);
    RunGuarded([&] { remove_interactive(body, 0); });

    EXPECT_EQ(body->interactive, nullptr);
    EXPECT_EQ(body->ref, ref_before) << "iteration " << i;
    EXPECT_TRUE(users().empty());
    // net_dead must actually have run.
    EXPECT_EQ(body->variables[0].type, T_NUMBER);
    EXPECT_EQ(body->variables[0].u.number, 1);

    RunGuarded([&] {
      destruct_object(body);
      free_object(&body, "NetDeadPlainStress");
    });
    if (i % 16 == 0) {
      RunGuarded([&] { remove_destructed_objects(); });
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });
}

// net_dead() destructs the body itself: the recursive remove_interactive()
// from destruct_object() must be absorbed by the Closing-phase guard
// (conn_closing()), and the outer teardown still releases exactly one
// interactive ref.
TEST_F(DriverTest, NetDeadSelfDestructStress) {
  const char* src = "void net_dead() { destruct(this_object()); }\n";

  for (int i = 0; i < 100; i++) {
    object_t* body = nullptr;
    std::string name = "netdead_selfdestruct_" + std::to_string(i);
    RunGuarded([&] { body = load_object_from_source(src, name.c_str(), 0); });
    ASSERT_NE(body, nullptr);

    uint32_t const ref_before = body->ref;
    fabricate_interactive(body);
    RunGuarded([&] { remove_interactive(body, 0); });

    EXPECT_TRUE(body->flags & O_DESTRUCTED);
    EXPECT_EQ(body->interactive, nullptr);
    EXPECT_EQ(body->ref, ref_before) << "iteration " << i;
    EXPECT_TRUE(users().empty());

    RunGuarded([&] { free_object(&body, "NetDeadSelfDestructStress"); });
    if (i % 16 == 0) {
      RunGuarded([&] { remove_destructed_objects(); });
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });
}

// net_dead() exec()s to a ghost AND destructs the old body: teardown must
// follow the connection to the ghost while the destruct path skips the
// (already cleared) old body's interactive.
TEST_F(DriverTest, NetDeadExecThenDestructStress) {
  const char* src =
      "object ghost;\n"
      "void net_dead() {\n"
      "  ghost = new(\"/clone/testob1\");\n"
      "  exec(ghost, this_object());\n"
      "  destruct(this_object());\n"
      "}\n";

  for (int i = 0; i < 100; i++) {
    object_t* body = nullptr;
    std::string name = "netdead_execdestruct_" + std::to_string(i);
    RunGuarded([&] { body = load_object_from_source(src, name.c_str(), 0); });
    ASSERT_NE(body, nullptr);

    fabricate_interactive(body);
    RunGuarded([&] { remove_interactive(body, 0); });

    EXPECT_TRUE(body->flags & O_DESTRUCTED);
    EXPECT_EQ(body->interactive, nullptr);
    EXPECT_TRUE(users().empty());

    // body is destructed but unswept, so its variable block still holds the
    // ghost; the teardown must have cleaned the ghost's connection state.
    object_t* ghost = read_object_global(body, 0);
    ASSERT_NE(ghost, nullptr);
    EXPECT_FALSE(ghost->flags & O_DESTRUCTED);
    EXPECT_EQ(ghost->interactive, nullptr) << "iteration " << i;

    RunGuarded([&] { destruct_object(ghost); });
    RunGuarded([&] { free_object(&body, "NetDeadExecThenDestructStress"); });
    if (i % 16 == 0) {
      RunGuarded([&] { remove_destructed_objects(); });
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });
}

// The destruct-driven teardown (dested=1) never runs net_dead() and always
// operates on the original body.
TEST_F(DriverTest, RemoveInteractiveDestructedStress) {
  const char* src = "int dead;\nvoid net_dead() { dead++; }\n";

  for (int i = 0; i < 100; i++) {
    object_t* body = nullptr;
    std::string name = "netdead_dested_" + std::to_string(i);
    RunGuarded([&] { body = load_object_from_source(src, name.c_str(), 0); });
    ASSERT_NE(body, nullptr);

    uint32_t const ref_before = body->ref;
    fabricate_interactive(body);
    RunGuarded([&] { remove_interactive(body, 1); });

    EXPECT_EQ(body->interactive, nullptr);
    EXPECT_EQ(body->ref, ref_before) << "iteration " << i;
    EXPECT_TRUE(users().empty());
    // dested=1 must NOT run the net_dead apply.
    EXPECT_EQ(body->variables[0].u.number, 0);

    RunGuarded([&] {
      destruct_object(body);
      free_object(&body, "RemoveInteractiveDestructedStress");
    });
    if (i % 16 == 0) {
      RunGuarded([&] { remove_destructed_objects(); });
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });
}

// ---------------------------------------------------------------------------
// LPC run while the driver is using a connection removes the user.
//
// Input processing keeps using the interactive after it runs LPC: libtelnet
// is still parsing the rest of the buffer when an apply or hook returns into
// telnet_recv(), and the text path goes on to fill ip->text. Any of that LPC
// may destruct the user, and remove_interactive() used to free the
// interactive and its telnet handle on the spot -- every later byte of the
// buffer was then a heap use-after-free. These drive real telnet / text
// bytes (and output, for the net:write hook) through a fabricated
// connection whose LPC destructs the user partway through.
// ---------------------------------------------------------------------------

namespace {

constexpr char kIAC = static_cast<char>(255);
constexpr char kSB = static_cast<char>(250);
constexpr char kSE = static_cast<char>(240);
constexpr char kWILL = static_cast<char>(251);
constexpr char kTTYPE = 24;
constexpr char kNAWS = 31;
constexpr char kNEW_ENVIRON = 39;

// Records what the connection did; outlives the transport, which
// remove_interactive() deletes.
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

interactive_t* fabricate_telnet_interactive(object_t* ob, TransportLog* log) {
  interactive_t* ip = fabricate_interactive(ob);
  ip->connection_type = PORT_TYPE_TELNET;
  ip->transport = new LoggingTransport(log);
  ip->telnet = net_telnet_init(ip);
  return ip;
}

// Loads `src`, gives it a telnet connection, feeds `input` through `feed`
// and checks the connection was torn down cleanly by the user's own
// destruct.
template <typename Feed>
void ExpectUserDestructedMidway(const char* src, const char* name, const std::string& input,
                                const char* arm, Feed&& feed) {
  object_t* body = nullptr;
  RunGuarded([&] { body = load_object_from_source(src, name, 0); });
  ASSERT_NE(body, nullptr);

  uint32_t const ref_before = body->ref;
  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  if (arm) {
    RunGuarded([&] { safe_apply(arm, body, 0, ORIGIN_DRIVER); });
  }

  RunGuarded([&] { feed(ip, input); });

  EXPECT_TRUE(body->flags & O_DESTRUCTED);
  EXPECT_EQ(body->interactive, nullptr);
  EXPECT_TRUE(log.closed);
  // Nothing after the destruct may reach the gone connection.
  EXPECT_EQ(log.scheduled, 0);
  EXPECT_TRUE(users().empty());
  // The connection's reference was released once input processing let go.
  EXPECT_EQ(body->ref, ref_before);

  RunGuarded([&] {
    if (!(body->flags & O_DESTRUCTED)) {
      destruct_object(body);  // failed above: don't leak its hook / user
    }
    free_object(&body, name);
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

void FeedTelnet(interactive_t* ip, const std::string& in) {
  comm_telnet_received(ip, in.data(), in.size());
}

void FeedText(interactive_t* ip, const std::string& in) {
  comm_text_received(ip, in.data(), in.size());
}

// A NAWS report, then more negotiation and a command line: everything after
// the SB is parsed by libtelnet after window_size() has run.
std::string NawsThenMore() {
  std::string s = {kIAC, kSB, kNAWS, 0, 80, 0, 24, kIAC, kSE};
  s += {kIAC, kWILL, kNAWS};
  s += {kIAC, kSB, kNAWS, 0, 100, 0, 40, kIAC, kSE};
  s += "look\r\n";
  return s;
}

}  // namespace

// Saving a closing user's ed buffer calls the master
// (get_save_file_name), and LPC there may destruct the user. That
// destruct saves the same buffer again, nested, and frees it; the outer save
// then wrote from freed memory (ASan: heap-use-after-free). The buffer is now
// detached before the apply, so the nested save finds none.
TEST_F(DriverTest, EdSaveSurvivesUserDestructedByMaster) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "void go() { ed(\"/data/zz_ed_reentry\"); }\n"
        "void arm() { master()->set_ed_save_probe((: destruct($1) :)); }\n",
        "ed_save_reentry", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  RunGuarded([&] {
    save_command_giver(body);
    safe_apply("go", body, 0, ORIGIN_DRIVER);
    restore_command_giver();
  });
  ASSERT_NE(ip->ed_buffer, nullptr);
  RunGuarded([&] { safe_apply("arm", body, 0, ORIGIN_DRIVER); });

  RunGuarded([&] { remove_interactive(body, 0); });
  svalue_t* r = nullptr;
  RunGuarded([&] { r = safe_apply("query_ed_save_probe_result", master_ob, 0, ORIGIN_DRIVER); });
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->type, T_STRING);
  if (r->type == T_STRING) EXPECT_STREQ(r->u.string, "ran");
  EXPECT_TRUE(body->flags & O_DESTRUCTED);

  RunGuarded([&] { free_object(&body, "EdSaveSurvivesUserDestructedByMaster"); });
  RunGuarded([&] { remove_destructed_objects(); });
}

// A reset attempt on a program with no reset() stops further resets
// (O_WILL_RESET cleared). recompile_object() swapping in a program that has
// one must re-arm it, as loading does; it re-derived O_WILL_CLEAN_UP but
// not this, so the new reset() never ran.
TEST_F(DriverTest, RecompileReArmsReset) {
  std::string const path = std::string(TESTSUITE_DIR) + "/data/zz_recompile_reset.lpc";
  auto write = [&](const char* src) {
    std::ofstream f(path);
    f << src;
  };
  write("int x;\n");
  object_t* ob = nullptr;
  RunGuarded([&] { ob = load_object("/data/zz_recompile_reset", 1); });
  ASSERT_NE(ob, nullptr);
  RunGuarded([&] { reset_object(ob); });  // finds no reset()
  EXPECT_FALSE(ob->flags & O_WILL_RESET);

  write("int x;\nvoid reset() { x++; }\n");
  RunGuarded([&] { recompile_object(ob); });
  EXPECT_TRUE(ob->flags & O_WILL_RESET);

  if (unlink(path.c_str()) != 0 && errno != ENOENT) {
    ADD_FAILURE() << "unlink " << path << ": " << strerror(errno);
  }
  RunGuarded([&] { destruct_object(ob); });
  RunGuarded([&] { remove_destructed_objects(); });
}

// Telnet options follow what the client negotiated, and the config.
namespace {
constexpr char kDO = static_cast<char>(253);
constexpr char kDONT = static_cast<char>(254);
constexpr char kWONT = static_cast<char>(252);
constexpr char kGMCP = static_cast<char>(201);
constexpr char kCOMPRESS2 = 86;

// Runs `body` against a fresh telnet user (created after `setup`, so the
// option table reflects the config at connection time), then tears it down.
template <typename Setup, typename Body>
void WithTelnetUser(const char* name, Setup&& setup, Body&& body) {
  object_t* ob = nullptr;
  RunGuarded([&] { ob = load_object_from_source("int x;\n", name, 0); });
  ASSERT_NE(ob, nullptr);
  setup();
  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(ob, &log);
  body(ip, log);
  RunGuarded([&] { remove_interactive(ob, 0); });
  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, name);
  });
  RunGuarded([&] { remove_destructed_objects(); });
}
}  // namespace

// `enable gmcp : 0` refuses a client's DO GMCP: answered WONT and never
// enabled. (libtelnet's static option table offered WILL, and a release
// build then enabled GMCP anyway.)
TEST_F(DriverTest, TelnetDisabledOptionIsRefused) {
  auto const saved = CONFIG_INT(__RC_ENABLE_GMCP__);
  WithTelnetUser(
      "telnet_gmcp_off", [] { CONFIG_INT(__RC_ENABLE_GMCP__) = 0; },
      [](interactive_t* ip, TransportLog& log) {
        log.written.clear();
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kDO, kGMCP}); });
        EXPECT_FALSE(ip->iflags & USING_GMCP);
        EXPECT_NE(log.written.find(std::string{kIAC, kWONT, kGMCP}), std::string::npos);
      });
  CONFIG_INT(__RC_ENABLE_GMCP__) = saved;
}

// A client that turns an option off (DONT) turns it off for the driver too.
TEST_F(DriverTest, TelnetDontTurnsOptionOff) {
  auto const saved = CONFIG_INT(__RC_ENABLE_GMCP__);
  WithTelnetUser(
      "telnet_gmcp_dont", [] { CONFIG_INT(__RC_ENABLE_GMCP__) = 1; },
      [](interactive_t* ip, TransportLog&) {
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kDO, kGMCP}); });
        EXPECT_TRUE(ip->iflags & USING_GMCP);
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kDONT, kGMCP}); });
        EXPECT_FALSE(ip->iflags & USING_GMCP);
      });
  CONFIG_INT(__RC_ENABLE_GMCP__) = saved;
}

// The peer picks the number of ZMP arguments and no error context exists while
// its bytes are parsed: a message above "maximum array size" is dropped.
TEST_F(DriverTest, TelnetZmpArgumentsAreBounded) {
  constexpr char kZMP = 93;
  auto const saved_max = CONFIG_INT(__MAX_ARRAY_SIZE__);
  auto const saved_zmp = CONFIG_INT(__RC_ENABLE_ZMP__);
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "int seen = -1;\n"
        "void zmp_command(string cmd, string *args) { seen = sizeof(args); }\n"
        "int take() { int n = seen; seen = -1; return n; }\n",
        "telnet_zmp_bounded", 0);
  });
  ASSERT_NE(ob, nullptr);
  CONFIG_INT(__RC_ENABLE_ZMP__) = 1;
  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(ob, &log);
  FeedTelnet(ip, std::string{kIAC, kDO, kZMP});
  CONFIG_INT(__MAX_ARRAY_SIZE__) = 1000;
  for (int const args : {0, 1, 999, 1000, 1001, 16000}) {
    // The command, then `args` empty arguments.
    std::string in = std::string{kIAC, kSB, kZMP} + "a";
    in += std::string(1 + args, '\0') + std::string{kIAC, kSE};
    FeedTelnet(ip, in);
    EXPECT_FALSE(log.closed);
    svalue_t* ret = safe_apply("take", ob, 0, ORIGIN_DRIVER);
    ASSERT_NE(ret, nullptr);
    EXPECT_EQ(ret->u.number, args <= 1000 ? args : -1);
  }
  CONFIG_INT(__MAX_ARRAY_SIZE__) = saved_max;
  CONFIG_INT(__RC_ENABLE_ZMP__) = saved_zmp;
  RunGuarded([&] { remove_interactive(ob, 0); });
  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "telnet_zmp_bounded");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// When `enable zmp : 0`, ZMP subnegotiation messages are ignored.
TEST_F(DriverTest, TelnetZmpDisabledIsIgnored) {
  constexpr char kZMP = 93;
  auto const saved_zmp = CONFIG_INT(__RC_ENABLE_ZMP__);
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "int calls;\n"
        "void zmp_command(string cmd, string *args) { calls++; }\n"
        "int get_calls() { return calls; }\n",
        "telnet_zmp_disabled", 0);
  });
  ASSERT_NE(ob, nullptr);
  CONFIG_INT(__RC_ENABLE_ZMP__) = 0;
  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(ob, &log);
  std::string in = std::string{kIAC, kSB, kZMP} + "a" + std::string(1, '\0') +
                   std::string{kIAC, kSE};
  FeedTelnet(ip, in);
  EXPECT_FALSE(log.closed);
  EXPECT_FALSE(ip->iflags & USING_ZMP);
  svalue_t* ret = safe_apply("get_calls", ob, 0, ORIGIN_DRIVER);
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, 0);
  CONFIG_INT(__RC_ENABLE_ZMP__) = saved_zmp;
  RunGuarded([&] { remove_interactive(ob, 0); });
  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "telnet_zmp_disabled");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// MSSP payloads whose length equals a libtelnet buffer quantum (512, 2048) must
// not read past buffer + size, and a trailing bare MSSP_VAL must not leave an
// uninitialized entry in ev.mssp.values.
TEST_F(DriverTest, TelnetMsspExactBufferQuantumNoOverread) {
  constexpr char kMSSP = 70;
  constexpr char kVAR = 1;
  constexpr char kVAL = 2;
  std::vector<std::string> payloads = {
      std::string(1, kVAR) + std::string(511, 'A'),
      std::string{kVAR, 'K', kVAL} + std::string(509, 'V'),
      std::string(1, kVAR) + std::string(2047, 'B'),
      std::string{kVAR, 'K', kVAL},
  };
  for (size_t n = 0; n < payloads.size(); n++) {
    SCOPED_TRACE(n);
    WithTelnetUser(
        "telnet_mssp_bounds", [] {},
        [&](interactive_t* ip, TransportLog& log) {
          std::string frame = std::string{kIAC, kSB, kMSSP} + payloads[n] + std::string{kIAC, kSE};
          RunGuarded([&] { FeedTelnet(ip, frame); });
          EXPECT_FALSE(log.closed);
        });
  }
}

// When enable gmcp/msdp/mssp are 0, subnegotiations must not trigger applies
// or responses.
TEST_F(DriverTest, TelnetDisabledSubnegotiationsAreIgnored) {
  constexpr char kMSSP = 70;
  constexpr char kMSDP = 69;
  auto const saved_gmcp = CONFIG_INT(__RC_ENABLE_GMCP__);
  auto const saved_msdp = CONFIG_INT(__RC_ENABLE_MSDP__);
  auto const saved_mssp = CONFIG_INT(__RC_ENABLE_MSSP__);
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "int gmcp_calls, msdp_calls;\n"
        "void gmcp(string s) { gmcp_calls++; }\n"
        "void msdp(string s) { msdp_calls++; }\n"
        "int total_calls() { return gmcp_calls + msdp_calls; }\n",
        "telnet_disabled_subs", 0);
  });
  ASSERT_NE(ob, nullptr);
  CONFIG_INT(__RC_ENABLE_GMCP__) = 0;
  CONFIG_INT(__RC_ENABLE_MSDP__) = 0;
  CONFIG_INT(__RC_ENABLE_MSSP__) = 0;
  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(ob, &log);
  log.written.clear();
  RunGuarded([&] {
    FeedTelnet(ip, std::string{kIAC, kSB, kGMCP} + "Core.Ping" + std::string{kIAC, kSE});
    FeedTelnet(ip, std::string{kIAC, kSB, kMSDP} + "LIST" + std::string{kIAC, kSE});
    FeedTelnet(ip, std::string{kIAC, kSB, kMSSP, 1, 'K', 2, 'V', kIAC, kSE});
  });
  EXPECT_FALSE(log.closed);
  EXPECT_TRUE(log.written.empty());
  svalue_t* ret = safe_apply("total_calls", ob, 0, ORIGIN_DRIVER);
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, 0);
  CONFIG_INT(__RC_ENABLE_GMCP__) = saved_gmcp;
  CONFIG_INT(__RC_ENABLE_MSDP__) = saved_msdp;
  CONFIG_INT(__RC_ENABLE_MSSP__) = saved_mssp;
  RunGuarded([&] { remove_interactive(ob, 0); });
  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "telnet_disabled_subs");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// Saved values from a peer (MUD mode ports and sockets) are restored with no
// error context around them: sizes above the limits are an error return.
TEST_F(DriverTest, RestoreFromPeerSurvivesOversizedValues) {
  auto const saved = CONFIG_INT(__MAX_ARRAY_SIZE__);
  CONFIG_INT(__MAX_ARRAY_SIZE__) = 1000;
  auto restore = [](const char* open, int elements, const char* close) {
    std::string text = open;
    for (int i = 0; i < elements; i++) text += "0,";
    text += close;
    svalue_t v = const0;
    int const rc = restore_svalue_from_peer(text.data(), &v);
    free_svalue(&v, "RestoreFromPeerSurvivesOversizedValues");
    return rc;
  };
  EXPECT_EQ(restore("({", 1000, "})"), 0);
  EXPECT_NE(restore("({", 1001, "})"), 0);
  EXPECT_NE(restore("(/", 1001, "/)"), 0);
  EXPECT_EQ(restore("({", 3, "})"), 0);
  // An oversized array inside a mapping, as value and as key: the unfinished
  // mapping around it is freed.
  auto const mappings = num_mappings;
  EXPECT_EQ(restore("([\"a\":({", 1000, "}),])"), 0);
  EXPECT_NE(restore("([1:2,\"a\":({", 1001, "}),])"), 0);
  EXPECT_NE(restore("([1:([2:3,]),({4,}):({", 1001, "}),])"), 0);
  EXPECT_NE(restore("([1:2,({", 1001, "}):5,])"), 0);
  EXPECT_EQ(num_mappings, mappings);
  CONFIG_INT(__MAX_ARRAY_SIZE__) = saved;
}

// The PEER starting compression (negotiated WILL + SB COMPRESS2) does not
// mark the driver's own output as compressed.
TEST_F(DriverTest, TelnetPeerCompressionIsNotOurs) {
  WithTelnetUser(
      "telnet_peer_compress", [] {},
      [](interactive_t* ip, TransportLog& log) {
        RunGuarded([&] {
          FeedTelnet(ip, std::string{kIAC, kWILL, kCOMPRESS2, kIAC, kSB, kCOMPRESS2, kIAC, kSE});
        });
        EXPECT_FALSE(log.closed);
        EXPECT_FALSE(ip->iflags & USING_COMPRESS);
      });
}

// FluffOS still allows client-to-server MCCP2 when properly negotiated.
TEST_F(DriverTest, TelnetAllowsClientWillCompress2) {
  WithTelnetUser(
      "telnet_allow_will_compress2", [] {},
      [](interactive_t* ip, TransportLog& log) {
        log.written.clear();
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kWILL, kCOMPRESS2}); });
        EXPECT_FALSE(log.closed);
        EXPECT_FALSE(ip->iflags & USING_COMPRESS);
        EXPECT_NE(log.written.find(std::string{kIAC, kDO, kCOMPRESS2}), std::string::npos);
      });
}

// Outbound server-to-client MCCP2 still works when the client sends DO COMPRESS2.
TEST_F(DriverTest, TelnetOutboundCompress2StillWorks) {
  WithTelnetUser(
      "telnet_outbound_compress2", [] {},
      [](interactive_t* ip, TransportLog& log) {
        log.written.clear();
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kDO, kCOMPRESS2}); });
        EXPECT_TRUE(ip->iflags & USING_COMPRESS);
        EXPECT_NE(log.written.find(std::string{kIAC, kSB, kCOMPRESS2, kIAC, kSE}),
                  std::string::npos);
      });
}

// The MCCPv1 start marker (IAC SB 85 WILL SE) is discarded. Its last byte may
// come in a later read, or another byte may come instead. No data event may
// reach outside the buffer, and what follows is ordinary input.
TEST_F(DriverTest, TelnetMccp1MarkerSplitAcrossReads) {
  const std::string marker{kIAC, kSB, 85 /* COMPRESS, MCCPv1 */, kWILL};
  const std::string whole = marker + std::string{kSE} + "ping\n";
  std::vector<std::vector<std::string>> cases = {
      {whole},
      {marker, std::string{kSE}, "ping\n"},
      {marker + "ping\n"},                               // no SE at all
      {marker + std::string{kIAC}, std::string{kSE} + "ping\n"},
      {marker + std::string{kIAC, kWILL}, std::string{1 /* ECHO */} + "ping\n"},
  };
  for (size_t cut = 1; cut < whole.size(); cut++) {
    cases.push_back({whole.substr(0, cut), whole.substr(cut)});
  }
  for (size_t n = 0; n < cases.size(); n++) {
    SCOPED_TRACE(n);
    WithTelnetUser(
        "telnet_mccp1_split", [] {},
        [&](interactive_t* ip, TransportLog& log) {
          for (const auto& read : cases[n]) {
            RunGuarded([&] { FeedTelnet(ip, read); });
          }
          EXPECT_FALSE(log.closed);
          EXPECT_EQ(std::string(ip->text, ip->text_end), "ping\n");
        });
  }
}

#ifdef HAVE_ZLIB
// Unnegotiated SB COMPRESS2 followed by zlib data must disconnect immediately.
TEST_F(DriverTest, TelnetRejectsUnnegotiatedCompress2Bomb) {
  WithTelnetUser(
      "telnet_unneg_compress2_bomb", [] {},
      [](interactive_t* ip, TransportLog& log) {
        std::string plain = "ping\n";
        plain.append(64 * 1024, 'A');
        uLongf comp_len = compressBound(plain.size());
        std::string comp(comp_len, '\0');
        ASSERT_EQ(compress2(reinterpret_cast<Bytef*>(comp.data()), &comp_len,
                            reinterpret_cast<const Bytef*>(plain.data()), plain.size(),
                            Z_BEST_COMPRESSION),
                  Z_OK);
        comp.resize(comp_len);

        std::string frame = std::string{kIAC, kSB, kCOMPRESS2, kIAC, kSE} + comp;
        RunGuarded([&] { FeedTelnet(ip, frame); });

        // conn_close(ip) frees ip when comm_telnet_received's scope exits.
        EXPECT_TRUE(log.closed);
        EXPECT_TRUE(users().empty());
      });
}

// Negotiated client-to-server COMPRESS2 delivers normal input, and
// auto-disconnects the client when inflated output exceeds the safeguard cap.
TEST_F(DriverTest, TelnetClientCompress2WorksAndAutoDisconnectsOnBomb) {
  WithTelnetUser(
      "telnet_client_compress2_bomb", [] {},
      [](interactive_t* ip, TransportLog& log) {
        log.written.clear();
        RunGuarded([&] { FeedTelnet(ip, std::string{kIAC, kWILL, kCOMPRESS2}); });
        ASSERT_FALSE(log.closed);
        EXPECT_NE(log.written.find(std::string{kIAC, kDO, kCOMPRESS2}), std::string::npos);

        z_stream zs{};
        ASSERT_EQ(deflateInit(&zs, Z_BEST_COMPRESSION), Z_OK);
        auto compress_chunk = [&](const std::string& in) {
          std::string out(deflateBound(&zs, in.size()) + 64, '\0');
          zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
          zs.avail_in = static_cast<uInt>(in.size());
          zs.next_out = reinterpret_cast<Bytef*>(out.data());
          zs.avail_out = static_cast<uInt>(out.size());
          EXPECT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
          out.resize(out.size() - zs.avail_out);
          return out;
        };

        std::string start_and_ping =
            std::string{kIAC, kSB, kCOMPRESS2, kIAC, kSE} + compress_chunk("ping\n");
        RunGuarded([&] { FeedTelnet(ip, start_and_ping); });
        ASSERT_FALSE(log.closed);
        EXPECT_FALSE(ip->iflags & USING_COMPRESS);
        EXPECT_NE(std::string(ip->text, ip->text_end).find("ping\n"), std::string::npos);

        std::string bomb_comp = compress_chunk(std::string(1024 * 1024, '\0'));
        deflateEnd(&zs);

        RunGuarded([&] { FeedTelnet(ip, bomb_comp); });
        // conn_close(ip) frees ip when comm_telnet_received's scope exits.
        EXPECT_TRUE(log.closed);
        EXPECT_TRUE(users().empty());
      });
}

// A NEW-ENVIRON message inside compressed input is an ordinary message: it does
// not restart decompression, and what follows it in the stream still arrives.
TEST_F(DriverTest, TelnetEnvironInsideCompressedInput) {
  for (const std::string& vars : {std::string{}, std::string{0 /* VAR */, 'A', 1 /* VALUE */, '1'}}) {
    WithTelnetUser(
        "telnet_environ_compressed", [] {},
        [&](interactive_t* ip, TransportLog& log) {
          std::string plain = std::string{kIAC, kSB, kNEW_ENVIRON, 0 /* IS */} + vars;
          plain += std::string{kIAC, kSE} + "ping\n";
          uLongf comp_len = compressBound(plain.size());
          std::string comp(comp_len, '\0');
          ASSERT_EQ(compress2(reinterpret_cast<Bytef*>(comp.data()), &comp_len,
                              reinterpret_cast<const Bytef*>(plain.data()), plain.size(),
                              Z_BEST_COMPRESSION),
                    Z_OK);
          comp.resize(comp_len);
          FeedTelnet(ip, std::string{kIAC, kWILL, kCOMPRESS2, kIAC, kSB, kCOMPRESS2, kIAC, kSE} +
                             comp);
          EXPECT_FALSE(log.closed);
          EXPECT_NE(std::string(ip->text, ip->text_end).find("ping\n"), std::string::npos);
        });
  }
}

// The same marker inside compressed input, with WILL as the last byte of one
// decompressed block of 1024 bytes.
TEST_F(DriverTest, TelnetMccp1MarkerAtEndOfInflatedBlock) {
  const std::string pad(1020, 'x');
  const std::string plain =
      pad + std::string{kIAC, kSB, 85 /* COMPRESS, MCCPv1 */, kWILL, kSE} + "ping\n";
  uLongf comp_len = compressBound(plain.size());
  std::string comp(comp_len, '\0');
  ASSERT_EQ(compress2(reinterpret_cast<Bytef*>(comp.data()), &comp_len,
                      reinterpret_cast<const Bytef*>(plain.data()), plain.size(),
                      Z_BEST_COMPRESSION),
            Z_OK);
  comp.resize(comp_len);
  WithTelnetUser(
      "telnet_mccp1_inflated", [] {},
      [&](interactive_t* ip, TransportLog& log) {
        RunGuarded([&] {
          FeedTelnet(ip, std::string{kIAC, kWILL, kCOMPRESS2, kIAC, kSB, kCOMPRESS2, kIAC, kSE} +
                             comp);
        });
        EXPECT_FALSE(log.closed);
        EXPECT_EQ(std::string(ip->text, ip->text_end), pad + "ping\n");
      });
}

// Negotiated inbound COMPRESS2 in libtelnet inflates normal input, but aborts
// and disables compression when inflated output exceeds the per-call bound.
TEST_F(DriverTest, LibtelnetInflateBoundsZipBomb) {
  struct State {
    std::string data;
    std::vector<std::string> errors;
    int compress_off = 0;
    int compress_on = 0;
  } st;

  auto eh = [](telnet_t*, telnet_event_t* ev, void* ud) {
    auto* s = static_cast<State*>(ud);
    switch (ev->type) {
      case TELNET_EV_DATA:
        s->data.append(ev->data.buffer, ev->data.size);
        break;
      case TELNET_EV_COMPRESS:
        if (ev->compress.state) {
          s->compress_on++;
        } else {
          s->compress_off++;
        }
        break;
      case TELNET_EV_ERROR:
        s->errors.emplace_back(ev->error.msg);
        break;
      default:
        break;
    }
  };

  static const telnet_telopt_t opts[] = {
      {TELNET_TELOPT_COMPRESS2, TELNET_WONT, TELNET_DO},
      {-1, 0, 0},
  };
  telnet_t* t = telnet_init(opts, eh, 0, &st);
  ASSERT_NE(t, nullptr);

  // Negotiate inbound COMPRESS2.
  const std::string will_c2{kIAC, kWILL, kCOMPRESS2};
  telnet_recv(t, will_c2.data(), will_c2.size());

  // Compress a small normal payload and a 1 MiB zero bomb using one stream.
  z_stream zs{};
  ASSERT_EQ(deflateInit(&zs, Z_BEST_COMPRESSION), Z_OK);
  auto compress_chunk = [&](const std::string& in) {
    std::string out(deflateBound(&zs, in.size()) + 64, '\0');
    zs.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(in.data()));
    zs.avail_in = static_cast<uInt>(in.size());
    zs.next_out = reinterpret_cast<Bytef*>(out.data());
    zs.avail_out = static_cast<uInt>(out.size());
    EXPECT_EQ(deflate(&zs, Z_SYNC_FLUSH), Z_OK);
    out.resize(out.size() - zs.avail_out);
    return out;
  };

  std::string small = compress_chunk("hello\r\n");
  std::string start_and_small = std::string{kIAC, kSB, kCOMPRESS2, kIAC, kSE} + small;
  telnet_recv(t, start_and_small.data(), start_and_small.size());

  EXPECT_EQ(st.compress_on, 1);
  EXPECT_EQ(st.data, "hello\r\n");
  EXPECT_TRUE(st.errors.empty());

  st.data.clear();
  std::string bomb_plain(1024 * 1024, '\0');
  std::string bomb_comp = compress_chunk(bomb_plain);
  deflateEnd(&zs);

  const size_t max_hard_out = 256 * 1024;
  const size_t max_ratio_out = (bomb_comp.size() > max_hard_out / 16)
                                   ? max_hard_out
                                   : (bomb_comp.size() * 16 < 4096 ? 4096 : bomb_comp.size() * 16);

  telnet_recv(t, bomb_comp.data(), bomb_comp.size());

  EXPECT_LE(st.data.size(), max_ratio_out);
  EXPECT_LT(st.data.size(), bomb_plain.size());
  EXPECT_EQ(st.compress_off, 1);
  bool saw_limit_error = false;
  for (const auto& msg : st.errors) {
    if (msg.find("inflate() output limit exceeded") != std::string::npos) {
      saw_limit_error = true;
    }
  }
  EXPECT_TRUE(saw_limit_error);

  telnet_free(t);
}
#endif

// An apply run for a telnet event (window_size) destructs the user.
TEST_F(DriverTest, TelnetApplyDestructsUserMidBuffer) {
  ExpectUserDestructedMidway("void window_size(int w, int h) { destruct(this_object()); }\n",
                             "telnet_destruct_naws", NawsThenMore(), nullptr, FeedTelnet);
}

// receive_environ() runs once per variable of ONE event: the first call
// destructs the user, the second must not run on the gone connection.
TEST_F(DriverTest, TelnetEnvironApplyDestructsUser) {
  std::string in = {kIAC, kSB, kNEW_ENVIRON, 0 /* IS */};
  in += {0 /* VAR */, 'A', 1 /* VALUE */, '1'};
  in += {0 /* VAR */, 'B', 1 /* VALUE */, '2'};
  in += {kIAC, kSE};
  in += "look\r\n";
  ExpectUserDestructedMidway(
      "int calls;\n"
      "void receive_environ(string var, string val) { calls++; destruct(this_object()); }\n",
      "telnet_destruct_environ", in, nullptr, FeedTelnet);
}

// A net:telnet hook destructs the user before the driver's own handler runs.
TEST_F(DriverTest, TelnetHookDestructsUser) {
  ExpectUserDestructedMidway(
      "#include <hooks.h>\n"
      "void on_telnet(int id, object user, string event, string option, string payload) {\n"
      "  destruct(this_object());\n"
      "}\n"
      "void arm() {\n"
      "  hook_attach(\"net:telnet\", (: on_telnet :), ([ \"label\": \"destruct-telnet\" ]),\n"
      "              HOOK_BEFORE);\n"
      "}\n",
      "telnet_destruct_hook", NawsThenMore(), "arm", FeedTelnet);
}

// A net:read hook destructs the user before its bytes are buffered, on both
// the telnet data path and the plain-text (websocket ascii) path.
TEST_F(DriverTest, NetReadHookDestructsUser) {
  const char* src =
      "#include <hooks.h>\n"
      "void on_read(int id, object user, int len, string data) {\n"
      "  destruct(this_object());\n"
      "}\n"
      "void arm() {\n"
      "  hook_attach(\"net:read\", (: on_read :), ([ \"label\": \"destruct-read\" ]), "
      "HOOK_BEFORE);\n"
      "}\n";
  ExpectUserDestructedMidway(src, "net_read_destruct_telnet", "look\r\nsay hi\r\n", "arm",
                             FeedTelnet);
  ExpectUserDestructedMidway(src, "net_read_destruct_text", "look\r\nsay hi\r\n", "arm", FeedText);
}

// A net:write hook destructs the user it is writing to: add_message() must
// not go on to the gone connection, before (BEFORE) or after (AFTER) the
// payload is handed to it.
TEST_F(DriverTest, NetWriteHookDestructsUser) {
  for (const char* kind : {"HOOK_BEFORE", "HOOK_AFTER"}) {
    std::string const src = std::string(
                                "#include <hooks.h>\n"
                                "void on_write(int id, object user, int len, string data) {\n"
                                "  destruct(this_object());\n"
                                "}\n"
                                "void arm() {\n"
                                "  hook_attach(\"net:write\", (: on_write :), ([ \"label\": "
                                "\"destruct-write\" ]), ") +
                            kind + ");\n}\n";
    std::string const name = std::string("net_write_destruct_") + kind;
    ExpectUserDestructedMidway(src.c_str(), name.c_str(), "hello\n", "arm",
                               [](interactive_t* ip, const std::string& out) {
                                 add_message(ip->ob, out.data(), static_cast<int>(out.size()));
                               });
  }
}

// request_term_type() asks the client for its next terminal type with a
// complete IAC SB TTYPE SEND IAC SE (RFC 1091). It used to send only the
// header IAC SB 0x01 -- option ECHO, no SEND, never terminated -- so an MTTS
// client never saw a request after the driver's first one.
TEST_F(DriverTest, RequestTermTypeSendsTtypeSend) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source("void ask() { request_term_type(); }\n", "request_ttype", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  fabricate_telnet_interactive(body, &log);
  log.written.clear();

  RunGuarded([&] { safe_apply("ask", body, 0, ORIGIN_DRIVER); });
  std::string const ttype_send = {kIAC, kSB, kTTYPE, 1 /* SEND */, kIAC, kSE};
  EXPECT_EQ(log.written, ttype_send);

  // Each call is one whole request: an MTTS client steps its cycle per call.
  log.written.clear();
  RunGuarded([&] { safe_apply("ask", body, 0, ORIGIN_DRIVER); });
  EXPECT_EQ(log.written, ttype_send);

  RunGuarded([&] { remove_interactive(body, 0); });
  RunGuarded([&] {
    destruct_object(body);
    free_object(&body, "request_ttype");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// The mxp_tag apply, run for a buffered command, destructs the user; the
// command must not then be dispatched on the freed connection.
TEST_F(DriverTest, MxpTagApplyDestructsUser) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source("int mxp_tag(string tag) { destruct(this_object()); }\n",
                                   "mxp_tag_destruct", 0);
  });
  ASSERT_NE(body, nullptr);

  uint32_t const ref_before = body->ref;
  interactive_t* ip = fabricate_interactive(body);
  ip->iflags |= USING_MXP | CMD_IN_BUF;
  std::string const cmd = " [1z\n";
  ip->text_end = static_cast<int>(cmd.copy(ip->text, cmd.size()));

  RunGuarded([&] { process_user_command(ip); });

  EXPECT_TRUE(body->flags & O_DESTRUCTED);
  EXPECT_EQ(body->interactive, nullptr);
  EXPECT_TRUE(users().empty());
  EXPECT_EQ(body->ref, ref_before);

  RunGuarded([&] {
    if (!(body->flags & O_DESTRUCTED)) {
      destruct_object(body);
    }
    free_object(&body, "MxpTagApplyDestructsUser");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// Entering character mode with a keystroke already typed ahead (the "a" after
// the "x" line whose process_input() called get_char()) makes that keystroke
// the next command: it is delivered on the next run, not left waiting for
// another packet behind a stale CMD_IN_BUF.
TEST_F(DriverTest, GetCharDeliversTypedAheadKeystroke) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "mixed got;\n"
        "void cb(string c) { got = c; }\n"
        "mixed process_input(string s) { get_char(\"cb\"); return 1; }\n"
        "string query_got() { return got; }\n",
        "get_char_typeahead", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  ip->iflags |= HAS_PROCESS_INPUT | CMD_IN_BUF;
  std::string const input = "x\na";
  ip->text_end = static_cast<int>(input.copy(ip->text, input.size()));

  RunGuarded([&] { process_user_command(ip); });  // "x": process_input -> get_char
  EXPECT_TRUE(ip->iflags & SINGLE_CHAR);
  EXPECT_TRUE(ip->iflags & CMD_IN_BUF);
  EXPECT_NE(ip->input_to, nullptr);
  EXPECT_EQ(std::string(ip->text + ip->text_start, ip->text_end - ip->text_start), "a");
  RunGuarded([&] { process_user_command(ip); });  // the scheduled keystroke
  EXPECT_EQ(ip->input_to, nullptr);

  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_got", body, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  ASSERT_EQ(ret->type, T_STRING);
  EXPECT_STREQ(ret->u.string, "a");

  RunGuarded([&] { remove_interactive(body, 0); });
  RunGuarded([&] {
    destruct_object(body);
    free_object(&body, "GetCharDeliversTypedAheadKeystroke");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// A command that used up its eval budget must not take the user's prompt
// with it: print_prompt() gives write_prompt() a budget of its own. (It
// used to run on the exhausted one, die on its first opcode, and clear
// HAS_WRITE_PROMPT -- the custom prompt gone for the rest of the session.)
TEST_F(DriverTest, WritePromptAfterExhaustedCommand) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "int prompts;\n"
        "void write_prompt() { prompts++; }\n"
        "int query_prompts() { return prompts; }\n",
        "write_prompt_exhausted", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  ip->iflags |= HAS_WRITE_PROMPT | CMD_IN_BUF;
  std::string const cmd = "look\n";
  ip->text_end = static_cast<int>(cmd.copy(ip->text, cmd.size()));

  outoftime = 1;  // what an eval-cost error leaves while the command unwinds
  RunGuarded([&] { process_user_command(ip); });
  outoftime = 0;

  EXPECT_TRUE(ip->iflags & HAS_WRITE_PROMPT);
  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_prompts", body, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  EXPECT_EQ(ret->u.number, 1);

  RunGuarded([&] { remove_interactive(body, 0); });
  RunGuarded([&] {
    destruct_object(body);
    free_object(&body, "WritePromptAfterExhaustedCommand");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// process_input() running out of eval budget is the end of that command:
// the apply stays enabled (it used to be cleared for the rest of the
// session, as for a broken apply), and the command is not re-run through
// the parser on the exhausted budget.
TEST_F(DriverTest, ProcessInputSurvivesExhaustedCommand) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "mixed process_input(string s) { return 1; }\n"
        "void write_prompt() { }\n",
        "process_input_exhausted", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  ip->iflags |= HAS_PROCESS_INPUT | HAS_WRITE_PROMPT | CMD_IN_BUF;
  std::string const cmd = "look\n";
  ip->text_end = static_cast<int>(cmd.copy(ip->text, cmd.size()));

  outoftime = 1;  // what an eval-cost error leaves while the command unwinds
  RunGuarded([&] { process_user_command(ip); });
  outoftime = 0;

  EXPECT_TRUE(ip->iflags & HAS_PROCESS_INPUT);
  EXPECT_TRUE(ip->iflags & HAS_WRITE_PROMPT);

  RunGuarded([&] { remove_interactive(body, 0); });
  RunGuarded([&] {
    destruct_object(body);
    free_object(&body, "ProcessInputSurvivesExhaustedCommand");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// A line read in Escape mode goes to the pending get_char() whole; that ends
// the escape. The callback arming another get_char() then enters plain Char
// mode (the escape flag used to survive, leaving the connection in both
// modes at once: a Debug fatal, and a later '!' line switched the client to
// character mode with nothing pending). The real route into Escape with a
// line left for the get_char() runs through an OLD_ED session ('!' typed
// while ed owns the input); the flags are set directly here.
TEST_F(DriverTest, LineInEscapeModeEndsTheEscape) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "mixed got;\n"
        "void cb2(string c) { }\n"
        "void cb(string c) { got = c; get_char(\"cb2\"); }\n"
        "mixed process_input(string s) { get_char(\"cb\"); return 1; }\n"
        "string query_got() { return got; }\n",
        "get_char_escape_line", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  ip->iflags |= HAS_PROCESS_INPUT | CMD_IN_BUF;
  std::string input = "x\n";
  ip->text_end = static_cast<int>(input.copy(ip->text, input.size()));
  RunGuarded([&] { process_user_command(ip); });  // process_input -> get_char
  ASSERT_TRUE(ip->iflags & SINGLE_CHAR);

  ip->iflags = (ip->iflags & ~SINGLE_CHAR) | WAS_SINGLE_CHAR;  // Escape
  input = "hello\n";
  ip->text_start = 0;
  ip->text_end = static_cast<int>(input.copy(ip->text, input.size()));
  ip->iflags |= CMD_IN_BUF;
  RunGuarded([&] { process_user_command(ip); });  // to cb, which re-arms
  EXPECT_TRUE(ip->iflags & SINGLE_CHAR);
  EXPECT_FALSE(ip->iflags & WAS_SINGLE_CHAR);

  svalue_t* ret = nullptr;
  RunGuarded([&] { ret = safe_apply("query_got", body, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ret, nullptr);
  ASSERT_EQ(ret->type, T_STRING);
  EXPECT_STREQ(ret->u.string, "hello");

  RunGuarded([&] { remove_interactive(body, 0); });
  RunGuarded([&] {
    destruct_object(body);
    free_object(&body, "LineInEscapeModeEndsTheEscape");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// write_prompt(), run after a command, destructs the user -- returning
// normally (process_user_command() then sent a GA and rescheduled on the
// gone connection) or erroring (print_prompt() fell back to the default
// prompt on it).
TEST_F(DriverTest, WritePromptDestructsUser) {
  for (const char* body_src :
       {"void write_prompt() { destruct(this_object()); }\n",
        "void write_prompt() { destruct(this_object()); error(\"x\"); }\n"}) {
    ExpectUserDestructedMidway(body_src, "write_prompt_destruct", "look\n", nullptr,
                               [](interactive_t* ip, const std::string& cmd) {
                                 ip->iflags |= HAS_WRITE_PROMPT | USING_TELNET | CMD_IN_BUF;
                                 ip->text_end = static_cast<int>(cmd.copy(ip->text, cmd.size()));
                                 process_user_command(ip);
                               });
  }
}

// Compiler-internal '#' functions (#global_init#, default-arg closures) must
// never enter apply_lookup_table, so no named apply can reach them.
TEST_F(DriverTest, ApplyCacheExcludesInternalInitFunctions) {
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "int g = 42;\n"
        "int get_g(int x : (: 1 :)) { return g + x; }\n",
        "apply_cache_no_init", 0);
  });
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  // Trigger apply_lookup_table population via a real function name.
  EXPECT_NE(apply_cache_lookup("get_g", ob->prog).progp, nullptr);
  EXPECT_EQ(apply_cache_lookup("#global_init#", ob->prog).progp, nullptr);
  EXPECT_EQ(safe_apply("#global_init#", ob, 0, ORIGIN_INTERNAL), nullptr);

  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "ApplyCacheExcludesInternalInitFunctions");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// Unterminated quoted strings inside peer containers must fail restore_size()
// with -1 (not 0), and huge integers/exponents must not trigger signed overflow.
TEST_F(DriverTest, RestoreFromPeerRejectsUnterminatedStringsAndHugeNumbers) {
  for (const char* bad : {"([\"", "({\"", "(/\"", "([\"abc", "({\"abc\\"}) {
    std::string text = bad;
    svalue_t v = const0;
    EXPECT_NE(restore_svalue_from_peer(text.data(), &v), 0) << "input: " << bad;
    free_svalue(&v, "RestoreFromPeerRejectsUnterminatedStringsAndHugeNumbers:bad");
  }
  for (const char* num : {"99999999999999999999", "-99999999999999999999", "1e+99999999999",
                          "1.5e-99999999999"}) {
    std::string text = num;
    svalue_t v = const0;
    EXPECT_EQ(restore_svalue_from_peer(text.data(), &v), 0) << "input: " << num;
    free_svalue(&v, "RestoreFromPeerRejectsUnterminatedStringsAndHugeNumbers:num");
  }
}

// Malformed container delimiters must never advance past the NUL terminator
// (regression test for AFL++-discovered heap-buffer-overflow in restore_array()).
TEST_F(DriverTest, RestoreFromPeerRejectsMalformedDelimitersNoOverread) {
  auto const mappings_before = num_mappings;
  for (std::string_view const bad : {
           "({0a\"::::,1,2,})([\"",
           "(/0a\"::::,1,2,/)([\"",
           "([0a\"::::,1:2,])([\"",
           "([1:0a\"::::,2:3,])([\"",
           "({\"a\"b})",
           "([\"a\"b:1,])",
           "([\"a\":1\"b\",])",
           "({1,/)",
           "(/1,})",
           "({([])]),})",
       }) {
    // Use an exact-sized heap allocation so ASan flags any 1-byte overread.
    char* buf = static_cast<char*>(malloc(bad.size() + 1));
    ASSERT_NE(buf, nullptr);
    memcpy(buf, bad.data(), bad.size());
    buf[bad.size()] = '\0';
    svalue_t v = const0;
    EXPECT_NE(restore_svalue_from_peer(buf, &v), 0) << "input: " << bad;
    free_svalue(&v, "RestoreFromPeerRejectsMalformedDelimitersNoOverread");
    free(buf);
  }
  EXPECT_EQ(num_mappings, mappings_before);
}

// Top-level and nested empty containers must round-trip cleanly (regression
// test: restore_size() already advanced *str past "])" for top-level "([])").
TEST_F(DriverTest, RestoreFromPeerEmptyContainersAndSubtypeInit) {
  auto check_empty = [](std::string_view input, int expected_type) {
    char* buf = static_cast<char*>(malloc(input.size() + 1));
    ASSERT_NE(buf, nullptr);
    memcpy(buf, input.data(), input.size());
    buf[input.size()] = '\0';
    svalue_t v = const0;
    EXPECT_EQ(restore_svalue_from_peer(buf, &v), 0) << "input: " << input;
    EXPECT_EQ(v.type, expected_type) << "input: " << input;
    if (expected_type == T_MAPPING) {
      EXPECT_EQ(v.u.map->count, 0u);
    } else if (expected_type == T_ARRAY || expected_type == T_CLASS) {
      EXPECT_EQ(v.u.arr->size, 0u);
    }
    free_svalue(&v, "RestoreFromPeerEmptyContainersAndSubtypeInit");
    free(buf);
  };
  check_empty("([])", T_MAPPING);
  check_empty("({})", T_ARRAY);
  check_empty("(//)", T_CLASS);

  // Non-matching peer text must initialize subtype to 0 (no garbage subtype).
  std::string junk = "abc";
  svalue_t v{};
  v.subtype = T_UNDEFINED;
  EXPECT_EQ(restore_svalue_from_peer(junk.data(), &v), 0);
  EXPECT_EQ(v.type, T_NUMBER);
  EXPECT_EQ(v.u.number, 0);
  EXPECT_EQ(v.subtype, 0);
}

// Multiple CRLF-delimited lines delivered in one PORT_TYPE_ASCII read must not
// corrupt subsequent lines with leading NULs or stall the final line.
TEST_F(DriverTest, PortAsciiMultipleCrlfLinesNoNulCorruption) {
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "string *lines = ({});\n"
        "int process_input(string s) { lines += ({ s }); return 1; }\n"
        "string *take() { string *r = lines; lines = ({}); return r; }\n",
        "port_ascii_crlf", 1);
  });
  ASSERT_NE(ob, nullptr);

  bufferevent* pair[2] = {nullptr, nullptr};
  ASSERT_EQ(bufferevent_pair_new(g_event_base, 0, pair), 0);
  bufferevent_enable(pair[0], EV_READ | EV_WRITE);
  bufferevent_enable(pair[1], EV_READ | EV_WRITE);

  interactive_t* ip = fabricate_interactive(ob);
  ip->connection_type = PORT_TYPE_ASCII;
  ip->ev_buffer = pair[0];

  auto feed_and_check = [&](std::string_view input, const std::vector<std::string>& expected) {
    evbuffer_add(bufferevent_get_output(pair[1]), input.data(), input.size());
    RunGuarded([&] { comm_native_read_user_data(ip); });
    EXPECT_EQ(ip->text_start, 0);
    EXPECT_EQ(ip->text_end, 0);
    svalue_t* ret = nullptr;
    RunGuarded([&] { ret = safe_apply("take", ob, 0, ORIGIN_DRIVER); });
    ASSERT_NE(ret, nullptr);
    ASSERT_EQ(ret->type, T_ARRAY);
    ASSERT_EQ(ret->u.arr->size, expected.size());
    for (size_t i = 0; i < expected.size(); i++) {
      ASSERT_EQ(ret->u.arr->item[i].type, T_STRING);
      EXPECT_EQ(std::string(ret->u.arr->item[i].u.string, SVALUE_STRLEN(&ret->u.arr->item[i])),
                expected[i]);
    }
  };

  feed_and_check("a\r\nb\r\nc\r\n", {"a", "b", "c"});
  feed_and_check("a\r\n\nb\n", {"a", "", "b"});

  ip->ev_buffer = nullptr;
  RunGuarded([&] { remove_interactive(ob, 0); });
  bufferevent_free(pair[0]);
  bufferevent_free(pair[1]);
  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "PortAsciiMultipleCrlfLinesNoNulCorruption");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

#ifdef HAVE_ZLIB
// A malformed IAC SB COMPRESS2 IAC <non-SE> must not activate inflate.
TEST_F(DriverTest, LibtelnetMalformedCompress2SubnegDoesNotActivateInflate) {
  struct State {
    std::string data;
    int compress_on = 0;
  } st;
  auto eh = [](telnet_t*, telnet_event_t* ev, void* ud) {
    auto* s = static_cast<State*>(ud);
    if (ev->type == TELNET_EV_DATA) {
      s->data.append(ev->data.buffer, ev->data.size);
    } else if (ev->type == TELNET_EV_COMPRESS && ev->compress.state) {
      s->compress_on++;
    }
  };
  static const telnet_telopt_t opts[] = {
      {TELNET_TELOPT_COMPRESS2, TELNET_WONT, TELNET_DO},
      {-1, 0, 0},
  };
  telnet_t* t = telnet_init(opts, eh, 0, &st);
  ASSERT_NE(t, nullptr);

  constexpr char kNOP = static_cast<char>(241);
  std::string in = {kIAC, kWILL, kCOMPRESS2, kIAC, kSB, kCOMPRESS2, kIAC, kNOP};
  in += "ping\n";
  telnet_recv(t, in.data(), in.size());

  EXPECT_EQ(st.compress_on, 0);
  EXPECT_EQ(st.data, "ping\n");
  telnet_free(t);
}
#endif

// ICU transcoding in on_telnet_data() must not leak or over-read on valid,
// invalid, or split GBK byte sequences.
TEST_F(DriverTest, TelnetDataTranscodingNoLeakOrOverread) {
  WithTelnetUser(
      "telnet_gbk_trans", [] {},
      [](interactive_t* ip, TransportLog& log) {
        UErrorCode ec = U_ZERO_ERROR;
        ip->trans = ucnv_open("GBK", &ec);
        ASSERT_TRUE(U_SUCCESS(ec)) << u_errorName(ec);
        // Valid GBK ("你好"), truncated lead byte, invalid sequence, ASCII tail.
        // Note: "\xff" is invalid in GBK; follow with ASCII after a clean byte boundary.
        std::string in = "\xc4\xe3\xba\xc3";
        RunGuarded([&] { FeedTelnet(ip, in); });
        RunGuarded([&] { FeedTelnet(ip, "\xc4"); });
        RunGuarded([&] { FeedTelnet(ip, "\xe3\xff\xfe\xffhello\n"); });
        EXPECT_FALSE(log.closed);
        EXPECT_NE(std::string(ip->text, ip->text_end).find("hello\n"), std::string::npos);

        // Also exercise the >4096-byte overflow fallback path (each GBK "你"
        // expands from 2 bytes to 3 UTF-8 bytes: 2000*2 = 4000B -> 6000B UTF-8).
        std::string big_gbk;
        big_gbk.reserve(4000);
        for (int i = 0; i < 2000; i++) {
          big_gbk.append("\xc4\xe3", 2);
        }
        ip->text_start = ip->text_end = 0;
        RunGuarded([&] { FeedTelnet(ip, big_gbk); });
        EXPECT_FALSE(log.closed);
        EXPECT_GT(ip->text_end, 0);
      });
}

// If master::get_mud_stats() closes the user, on_telnet_do_mssp() must not
// keep writing to the closed connection's telnet handle.
TEST_F(DriverTest, TelnetMsspSurvivesMasterClosingUser) {
  object_t* body = nullptr;
  RunGuarded([&] {
    body = load_object_from_source(
        "#include <hooks.h>\n"
        "int hid;\n"
        "mixed on_miss(int id, mixed *args...) {\n"
        "  destruct(this_object());\n"
        "  return ({ ([ \"NAME\": \"x\" ]) });\n"
        "}\n"
        "void arm() {\n"
        "  hid = hook_attach(\"apply:miss\", (: on_miss :),\n"
        "                    ([ \"object\": master(), \"function\": \"get_mud_stats\" ]),\n"
        "                    HOOK_DECIDE);\n"
        "}\n",
        "telnet_mssp_close", 0);
  });
  ASSERT_NE(body, nullptr);

  TransportLog log;
  interactive_t* ip = fabricate_telnet_interactive(body, &log);
  RunGuarded([&] { safe_apply("arm", body, 0, ORIGIN_DRIVER); });
  log.written.clear();

  {
    InteractiveScope const scope;
    object_t* saved_co = current_object;
    current_object = body;
    RunGuarded([&] { on_telnet_do_mssp(ip); });
    current_object = saved_co;
  }
  EXPECT_TRUE(log.closed);
  EXPECT_TRUE(log.written.empty());
  EXPECT_TRUE(users().empty());

  RunGuarded([&] {
    if (!(body->flags & O_DESTRUCTED)) {
      destruct_object(body);
    }
    free_object(&body, "TelnetMsspSurvivesMasterClosingUser");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

// tls_verify_callback() must tolerate a null current cert from OpenSSL.
TEST_F(DriverTest, TlsVerifyCallbackHandlesNullCert) {
  X509_STORE_CTX* ctx = X509_STORE_CTX_new();
  ASSERT_NE(ctx, nullptr);
  EXPECT_EQ(tls_verify_callback(0, ctx), 0);
  X509_STORE_CTX_free(ctx);
}

// Backspaces arriving while ip->text_start > 0 must not decrement ip->text_end
// below ip->text_start (which later triggered a negative-length memmove).
TEST_F(DriverTest, LineModeBackspaceDoesNotUnderflowTextStart) {
  WithTelnetUser(
      "telnet_bs_underflow", [] {},
      [](interactive_t* ip, TransportLog& /*log*/) {
        RunGuarded([&] { FeedTelnet(ip, "cmd1\ncmd2"); });
        RunGuarded([&] { comm_run_scheduled_command(ip); });
        EXPECT_GT(ip->text_start, 0);
        RunGuarded([&] { FeedTelnet(ip, "\x08\x08\x08\x08\x08\x08"); });
        EXPECT_GE(ip->text_end, ip->text_start);
        std::string const pad(2048, 'A');
        RunGuarded([&] { FeedTelnet(ip, pad); });
        EXPECT_GE(ip->text_end, ip->text_start);
      });

  // Same invariant on ws_ascii (comm_text_received).
  WithTelnetUser(
      "ws_ascii_bs_underflow", [] {},
      [](interactive_t* ip, TransportLog& /*log*/) {
        ip->connection_type = PORT_TYPE_WEBSOCKET;
        RunGuarded([&] { comm_text_received(ip, "cmd1\ncmd2", 9); });
        RunGuarded([&] { comm_run_scheduled_command(ip); });
        EXPECT_GT(ip->text_start, 0);
        RunGuarded([&] { comm_text_received(ip, "\x08\x08\x08\x08\x08\x08", 6); });
        EXPECT_GE(ip->text_end, ip->text_start);
        std::string const pad(2048, 'B');
        RunGuarded([&] { comm_text_received(ip, pad.data(), pad.size()); });
        EXPECT_GE(ip->text_end, ip->text_start);
      });
}

// Pipelined input arriving during ConnPhase::PreLogon must stay buffered and
// must not schedule or execute commands as master_ob.
TEST_F(DriverTest, PreLogonPipelinedInputDoesNotRunBeforeAttach) {
  TransportLog log;
  interactive_t* ip = user_add();
  ip->phase = ConnPhase::PreLogon;
  ip->connection_type = PORT_TYPE_WEBSOCKET;
  ip->ob = master_ob;
  ip->prompt = "> ";
  ip->transport = new LoggingTransport(&log);

  RunGuarded([&] { comm_text_received(ip, "hello\n", 6); });
  EXPECT_TRUE((ip->iflags & CMD_IN_BUF) != 0);
  EXPECT_EQ(log.scheduled, 0);
  int ran = -1;
  RunGuarded([&] { ran = process_user_command(ip); });
  EXPECT_EQ(ran, 0);

  delete ip->transport;
  ip->transport = nullptr;
  user_del(ip);
  FREE(ip);
  EXPECT_TRUE(users().empty());
}

// Exercise ws_ascii_truncate_bytes() (including >2048B invalid UTF-8 in Debug)
// and live libwebsockets ws_ascii upgrade, held-back UTF-8 flush, binary-frame
// rejection, and invalid X-Real-IP refusal.
TEST_F(DriverTest, WsAsciiTruncateAndLiveLwsLifecycle) {
  // Split 2-, 3-, and 4-byte UTF-8 sequences.
  const std::string_view s2 = "a\xc3";
  EXPECT_EQ(ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(s2.data()), s2.size()),
            1u);
  const std::string_view s3 = "a\xe2\x82";
  EXPECT_EQ(ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(s3.data()), s3.size()),
            1u);
  const std::string_view s4 = "a\xf0\x9f\x98";
  EXPECT_EQ(ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(s4.data()), s4.size()),
            1u);
  const std::string_view lead_only = "\xe2";
  EXPECT_EQ(ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(lead_only.data()),
                                    lead_only.size()),
            0u);
  // >2048 bytes of invalid UTF-8 must not overflow the Debug log buffer.
  std::string const bad_big(2500, static_cast<char>(0xff));
  EXPECT_LE(ws_ascii_truncate_bytes(reinterpret_cast<const unsigned char*>(bad_big.data()),
                                    bad_big.size()),
            bad_big.size());

  const char* saved_www = CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__);
  if (!saved_www) {
    CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__) = const_cast<char*>("../src/www");
  }
  DEFER { CONFIG_STR(__RC_WEBSOCKET_HTTP_DIR__) = const_cast<char*>(saved_www); };

  port_def_t port{};
  port.kind = PORT_TYPE_WEBSOCKET;
  port.port = 4001;
  port.ev_conn = nullptr;
  port.fd = -1;
  port.lws_context = init_websocket_context(g_event_base, &port);
  ASSERT_NE(port.lws_context, nullptr);
  lws_set_log_level(LLL_ERR, nullptr);

#ifdef _WIN32
  constexpr int kSocketPairFamily = AF_INET;
#else
  constexpr int kSocketPairFamily = AF_UNIX;
#endif

  auto send_masked = [](evutil_socket_t fd, uint8_t opcode, std::string_view payload) {
    std::vector<uint8_t> frame;
    frame.push_back(static_cast<uint8_t>(0x80 | (opcode & 0x0f)));
    frame.push_back(static_cast<uint8_t>(0x80 | payload.size()));
    const uint8_t mask[4] = {0x11, 0x22, 0x33, 0x44};
    frame.insert(frame.end(), mask, mask + 4);
    for (size_t i = 0; i < payload.size(); i++) {
      frame.push_back(static_cast<uint8_t>(payload[i]) ^ mask[i & 3]);
    }
    EXPECT_EQ(send(fd, reinterpret_cast<const char*>(frame.data()), static_cast<int>(frame.size()),
                   0),
              static_cast<int>(frame.size()));
  };
  auto drain = [](evutil_socket_t fd, std::string& out) {
    char buf[4096];
    for (int i = 0; i < 8; i++) {
      int n = recv(fd, buf, static_cast<int>(sizeof(buf)), 0);
      if (n <= 0) break;
      out.append(buf, static_cast<size_t>(n));
    }
  };
  auto pump = [&](evutil_socket_t fd, std::string& out, int rounds = 8) {
    for (int i = 0; i < rounds; i++) {
      event_base_loop(g_event_base, EVLOOP_NONBLOCK);
      if (fd != -1) drain(fd, out);
    }
  };

  // Session (a): valid ws_ascii upgrade + X-Real-IP + held-back UTF-8 + binary rejection.
  std::vector<object_t*> created;
  auto track = [&]() {
    for (interactive_t* ip : users()) {
      if (ip && ip->ob && ip->ob != master_ob && !(ip->ob->flags & O_DESTRUCTED)) {
        if (std::find(created.begin(), created.end(), ip->ob) == created.end()) {
          add_ref(ip->ob, "WsAsciiTruncateAndLiveLwsLifecycle");
          created.push_back(ip->ob);
        }
      }
    }
  };

  {
    evutil_socket_t sv[2] = {-1, -1};
    ASSERT_EQ(evutil_socketpair(kSocketPairFamily, SOCK_STREAM, 0, sv), 0);
    ASSERT_EQ(evutil_make_socket_nonblocking(sv[0]), 0);
    ASSERT_EQ(evutil_make_socket_nonblocking(sv[1]), 0);
    struct lws* wsi = init_user_websocket(port.lws_context, sv[0]);
    ASSERT_NE(wsi, nullptr);

    std::string const req =
        "GET / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Protocol: ascii\r\n"
        "X-Real-IP: 127.0.0.1\r\n\r\n";
    ASSERT_EQ(send(sv[1], req.data(), static_cast<int>(req.size()), 0),
              static_cast<int>(req.size()));

    std::string wire;
    pump(sv[1], wire, 12);
    EXPECT_NE(wire.find("101 Switching Protocols"), std::string::npos);
    track();

    ASSERT_FALSE(users().empty());
    interactive_t* ip = users().front();
    ASSERT_EQ(ip->phase, ConnPhase::Attached);

    // Send a TEXT frame.
    send_masked(sv[1], 0x1, "look\n");
    pump(sv[1], wire, 8);
    track();

    // Send an incomplete 3-byte UTF-8 sequence (must hold back without spinning),
    // then complete it and verify the full sequence arrives.
    if (!users().empty() && users().front()->phase == ConnPhase::Attached) {
      object_t* ob = users().front()->ob;
      add_message(ob, "\xe2", 1);
      std::string chunk1;
      pump(sv[1], chunk1, 6);
      EXPECT_TRUE(chunk1.empty());
      add_message(ob, "\x82\xac", 2);
      std::string chunk2;
      pump(sv[1], chunk2, 6);
      EXPECT_NE(chunk2.find("\xe2\x82\xac"), std::string::npos);
    }

    // Sending a BINARY frame on ws_ascii must be rejected and close the session.
    send_masked(sv[1], 0x2, "bad");
    for (int i = 0; i < 16 && !users().empty(); i++) {
      pump(sv[1], wire, 2);
    }
    EXPECT_TRUE(users().empty());
    evutil_closesocket(sv[1]);
    pump(-1, wire, 4);
  }

  // Session (b): invalid X-Real-IP must be refused cleanly.
  {
    evutil_socket_t sv[2] = {-1, -1};
    ASSERT_EQ(evutil_socketpair(kSocketPairFamily, SOCK_STREAM, 0, sv), 0);
    ASSERT_EQ(evutil_make_socket_nonblocking(sv[0]), 0);
    ASSERT_EQ(evutil_make_socket_nonblocking(sv[1]), 0);
    struct lws* wsi = init_user_websocket(port.lws_context, sv[0]);
    ASSERT_NE(wsi, nullptr);

    std::string const req =
        "GET / HTTP/1.1\r\n"
        "Host: localhost\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
        "Sec-WebSocket-Version: 13\r\n"
        "Sec-WebSocket-Protocol: ascii\r\n"
        "X-Real-IP: bad-ip\r\n\r\n";
    ASSERT_EQ(send(sv[1], req.data(), static_cast<int>(req.size()), 0),
              static_cast<int>(req.size()));

    std::string wire;
    pump(sv[1], wire, 12);
    EXPECT_TRUE(users().empty());
    evutil_closesocket(sv[1]);
    pump(-1, wire, 4);
  }

  for (object_t* ob : created) {
    if (ob) {
      if (!(ob->flags & O_DESTRUCTED)) {
        RunGuarded([&] { destruct_object(ob); });
      }
      free_object(&ob, "WsAsciiTruncateAndLiveLwsLifecycle");
    }
  }
  RunGuarded([&] { remove_destructed_objects(); });

  close_websocket_context(port.lws_context);
  EXPECT_TRUE(users().empty());
}

TEST_F(DriverTest, FindLineOnZeroLengthProgramDoesNotOobRead) {
  object_t* ob = nullptr;
  RunGuarded([&] { ob = load_object_from_source("", "zero_prog_find_line", 0); });
  ASSERT_NE(ob, nullptr);
  ASSERT_NE(ob->prog, nullptr);

  const char* file = nullptr;
  int line = 99;
  get_explicit_line_number_info(ob->prog->program, ob->prog, &file, &line);
  ASSERT_NE(file, nullptr);
  EXPECT_STREQ(file, "(no line numbers)");
  EXPECT_EQ(line, 0);

  RunGuarded([&] {
    destruct_object(ob);
    free_object(&ob, "FindLineOnZeroLengthProgramDoesNotOobRead");
  });
  RunGuarded([&] { remove_destructed_objects(); });
}

TEST_F(DriverTest, GlobalModifiersAndInheritedPrivateAndClassReturnRemap) {
  std::string const base_path = std::string(TESTSUITE_DIR) + "/data/zz_priv_mod_base.lpc";
  std::string const caller_path = std::string(TESTSUITE_DIR) + "/data/zz_priv_mod_caller.lpc";
  auto write_file = [](const std::string& p, const char* src) {
    std::ofstream f(p);
    ASSERT_TRUE(f.good()) << p;
    f << src;
  };
  object_t* base = nullptr;
  object_t* caller = nullptr;
  DEFER {
    if (unlink(base_path.c_str()) != 0 && errno != ENOENT) {
      ADD_FAILURE() << "unlink " << base_path << ": " << strerror(errno);
    }
    if (unlink(caller_path.c_str()) != 0 && errno != ENOENT) {
      ADD_FAILURE() << "unlink " << caller_path << ": " << strerror(errno);
    }
    RunGuarded([&] {
      if (caller) {
        destruct_object(caller);
        free_object(&caller, "GlobalModifiersAndInheritedPrivateAndClassReturnRemap");
      }
      if (base) {
        destruct_object(base);
        free_object(&base, "GlobalModifiersAndInheritedPrivateAndClassReturnRemap");
      }
      remove_destructed_objects();
    });
  };
  write_file(base_path,
             "class BaseBox { string tag; }\n"
             "private int secret_var = 77;\n"
             "private int secret_fn() { return 88; }\n"
             "public:\n"
             "private int hidden_override() { return 11; }\n"
             "int pub_default() { return 22; }\n"
             "private:\n"
             "public int public_override() { return 33; }\n"
             "int priv_default() { return 44; }\n"
             "public class BaseBox make_box() {\n"
             "  class BaseBox b = new(class BaseBox);\n"
             "  b->tag = \"base\";\n"
             "  return b;\n"
             "}\n");
  write_file(caller_path,
             "mixed ext_call(object target, string fn) {\n"
             "  return call_other(target, fn);\n"
             "}\n");

  RunGuarded([&] {
    base = load_object("/data/zz_priv_mod_base", 1);
    caller = load_object("/data/zz_priv_mod_caller", 1);
  });
  ASSERT_NE(base, nullptr);
  ASSERT_NE(caller, nullptr);

  // Verify external call_other respects explicit modifier overriding global modifier.
  auto call_ext = [&](const char* fn) -> svalue_t* {
    svalue_t* r = nullptr;
    RunGuarded([&] {
      push_object(base);
      push_constant_string(fn);
      r = apply("ext_call", caller, 2, ORIGIN_DRIVER);
    });
    return r;
  };
  svalue_t* r = call_ext("hidden_override");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->type, T_NUMBER);
  EXPECT_EQ(r->u.number, 0);

  r = call_ext("pub_default");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->type, T_NUMBER);
  EXPECT_EQ(r->u.number, 22);

  r = call_ext("public_override");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->type, T_NUMBER);
  EXPECT_EQ(r->u.number, 33);

  r = call_ext("priv_default");
  ASSERT_NE(r, nullptr);
  EXPECT_EQ(r->type, T_NUMBER);
  EXPECT_EQ(r->u.number, 0);

  // Inherited DECL_HIDDEN functions and variables must be rejected across
  // functional refs, function constructors, and foreach loop variables.
  const char* const bad_hidden_uses[] = {
      "inherit \"/data/zz_priv_mod_base\";\nfunction f() { return (: secret_fn :); }\n",
      "inherit \"/data/zz_priv_mod_base\";\nfunction f() { return (: secret_fn() :); }\n",
      "inherit \"/data/zz_priv_mod_base\";\nfunction f() { return (: secret_var :); }\n",
      "inherit \"/data/zz_priv_mod_base\";\nvoid f() { foreach (secret_var in ({ 1 })) {} }\n",
  };
  for (const char* src : bad_hidden_uses) {
    program_t* bad = compile_file(src, "/zz_hidden_child", &g_driver_vm_context);
    EXPECT_EQ(bad, nullptr) << src;
    if (bad) deallocate_program(bad);
  }

  // Child defines its own class first so parent's BaseBox has a DIFFERENT
  // class index in parent vs child; strict return-type check on make_box()->tag
  // validates fix_class_type() remapping in validate_function_call(), and the
  // untyped overload validates prog initialization when exact_types == 0.
  program_t* good_child = compile_file(
      "#pragma strict_types\n"
      "class ChildFirst { int z; }\n"
      "inherit \"/data/zz_priv_mod_base\";\n"
      "string f() { return make_box()->tag; }\n",
      "/zz_cls_remap_child", &g_driver_vm_context);
  ASSERT_NE(good_child, nullptr);
  deallocate_program(good_child);

  object_t* untyped_child = nullptr;
  RunGuarded([&] {
    untyped_child = load_object_from_source(
        "class ChildFirst { int z; }\n"
        "inherit \"/data/zz_priv_mod_base\";\n"
        "f() { return make_box()->tag; }\n",
        "zz_cls_remap_untyped", 0);
  });
  ASSERT_NE(untyped_child, nullptr);
  DEFER {
    RunGuarded([&] {
      destruct_object(untyped_child);
      free_object(&untyped_child, "GlobalModifiersAndInheritedPrivateAndClassReturnRemap");
      remove_destructed_objects();
    });
  };
  svalue_t* ur = nullptr;
  RunGuarded([&] { ur = apply("f", untyped_child, 0, ORIGIN_DRIVER); });
  ASSERT_NE(ur, nullptr);
  ASSERT_EQ(ur->type, T_STRING);
  EXPECT_STREQ(ur->u.string, "base");
}

TEST_F(DriverTest, ReturnFromForeachAndTimeExpressionRestoresTemporaries) {
#ifdef DEBUG
  extern int stack_in_use_as_temporary;
#endif
  object_t* ob = nullptr;
  RunGuarded([&] {
    ob = load_object_from_source(
        "int ret_val() {\n"
        "  foreach (int x in ({ 10, 20 })) return x;\n"
        "  return -1;\n"
        "}\n"
        "int ret_ref() {\n"
        "  int *a = ({ 7, 8 });\n"
        "  foreach (int ref x in a) return x;\n"
        "  return -1;\n"
        "}\n"
        "mapping ret_map() {\n"
        "  mapping m = ([ \"k\": 99 ]);\n"
        "  foreach (string k, int v in m) return m;\n"
        "  return 0;\n"
        "}\n"
        "mapping ret_map_ref() {\n"
        "  mapping m = ([ \"k\": 99 ]);\n"
        "  foreach (string k, int ref v in m) return m;\n"
        "  return 0;\n"
        "}\n"
        "int ret_catch() {\n"
        "  foreach (int x in ({ 1, 2 })) { return 10 + catch { return 42; }; }\n"
        "  return -1;\n"
        "}\n"
        "int ret_catch_div0() {\n"
        "  int z = 0;\n"
        "  foreach (int x in ({ 1, 2 })) {\n"
        "    mixed e = catch { int q = 1 / z; return q; };\n"
        "    return stringp(e) ? 77 : -1;\n"
        "  }\n"
        "  return -1;\n"
        "}\n"
        "int ret_foreach_te() {\n"
        "  foreach (int x in ({ 1, 2 })) { time_expression { return 55; }; }\n"
        "  return -1;\n"
        "}\n"
        "int ret_te_only() {\n"
        "  time_expression { return 88; };\n"
        "  return -1;\n"
        "}\n"
        "int ret_foreach_lam() {\n"
        "  int s = 0;\n"
        "  foreach (int x in ({ 1, 2 })) {\n"
        "    function fn = (: catch { return 21; } :);\n"
        "    s += evaluate(fn);\n"
        "  }\n"
        "  return s;\n"
        "}\n"
        "int mutate_returned_map() {\n"
        "  mapping m = ret_map();\n"
        "  m[\"extra\"] = 123;\n"
        "  return m[\"extra\"];\n"
        "}\n"
        "int mutate_returned_map_ref() {\n"
        "  mapping m = ret_map_ref();\n"
        "  map_delete(m, \"k\");\n"
        "  m[\"extra\"] = 123;\n"
        "  return m[\"extra\"];\n"
        "}\n",
        "foreach_return_temps", 0);
  });
  ASSERT_NE(ob, nullptr);
  DEFER {
    RunGuarded([&] {
      destruct_object(ob);
      free_object(&ob, "ReturnFromForeachAndTimeExpressionRestoresTemporaries");
      remove_destructed_objects();
    });
  };

  struct Case {
    const char* fn;
    LPC_INT expected;
  } const cases[] = {
      {"ret_val", 10},      {"ret_ref", 7},     {"ret_catch", 42},
      {"ret_catch_div0", 77}, {"ret_foreach_te", 55}, {"ret_te_only", 88},
      {"ret_foreach_lam", 42}, {"mutate_returned_map", 123}, {"mutate_returned_map_ref", 123},
  };
#ifdef DEBUG
  int const before = stack_in_use_as_temporary;
#endif
  for (const Case& c : cases) {
    svalue_t* r = nullptr;
    RunGuarded([&] { r = apply(c.fn, ob, 0, ORIGIN_DRIVER); });
    ASSERT_NE(r, nullptr) << c.fn;
    ASSERT_EQ(r->type, T_NUMBER) << c.fn;
    EXPECT_EQ(r->u.number, c.expected) << c.fn;
#ifdef DEBUG
    EXPECT_EQ(stack_in_use_as_temporary, before) << c.fn;
#endif
  }
}

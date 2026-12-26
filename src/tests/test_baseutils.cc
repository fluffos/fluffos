#include <gtest/gtest.h>
#include "base/std.h"

#include "base/internal/file.h"
#include "base/internal/port.h"
#include "base/internal/strput.h"
#include "base/internal/outbuf.h"
#include "base/internal/rc.h"
#include "base/internal/stats.h"
#include "base/internal/stralloc.h"

#include <ctime>
#include <set>
#include <cstring>
#include <string>
#include <utility>

// legal_path() is the driver's path sanitizer: everything reachable from LPC
// file efuns goes through it, but only its happy path was exercised.

TEST(LegalPath, AcceptsPlainRelativePaths) {
  EXPECT_EQ(1, legal_path(""));
  EXPECT_EQ(1, legal_path("foo"));
  EXPECT_EQ(1, legal_path("foo/bar.c"));
  EXPECT_EQ(1, legal_path("foo/bar/baz"));
  EXPECT_EQ(1, legal_path(".hidden"));
  EXPECT_EQ(1, legal_path("foo/.hidden"));
  EXPECT_EQ(1, legal_path("foo/..bar"));  // '..' only as a whole component is bad
}

TEST(LegalPath, RejectsNullAndAbsolutePaths) {
  EXPECT_EQ(0, legal_path(nullptr));
  EXPECT_EQ(0, legal_path("/"));
  EXPECT_EQ(0, legal_path("/foo"));
}

TEST(LegalPath, RejectsParentDirectoryTraversal) {
  EXPECT_EQ(0, legal_path(".."));
  EXPECT_EQ(0, legal_path("../foo"));
  EXPECT_EQ(0, legal_path("foo/.."));
  EXPECT_EQ(0, legal_path("foo/../bar"));
  EXPECT_EQ(0, legal_path("foo/bar/../../etc"));
  EXPECT_EQ(0, legal_path("./foo"));
  EXPECT_EQ(0, legal_path("foo/./bar"));
}

// A trailing '.' is deliberately allowed, and everything after the first '#'
// must be a clone id (digits only).
TEST(LegalPath, AllowsTrailingDotAndCloneIds) {
  EXPECT_EQ(1, legal_path("foo/."));
  EXPECT_EQ(1, legal_path("foo#123"));
  EXPECT_EQ(1, legal_path("foo#"));  // nothing after '#' to validate
}

TEST(LegalPath, RejectsNonCloneHashes) {
  EXPECT_EQ(0, legal_path("foo#bar"));
  EXPECT_EQ(0, legal_path("foo#123abc"));
  EXPECT_EQ(0, legal_path("foo#12#34"));  // a second '#' is not a digit
}

// strput()/strput_int(): bounded string appending used all over the driver's
// message formatting. The truncation branch is the interesting one.

TEST(StrPut, CopiesAndReturnsEndOfString) {
  char buf[16] = {};
  char* end = buf + sizeof(buf);

  char* p = strput(buf, end, "abc");
  EXPECT_STREQ("abc", buf);
  EXPECT_EQ(buf + 3, p);

  p = strput(p, end, "de");
  EXPECT_STREQ("abcde", buf);
  EXPECT_EQ(buf + 5, p);

  p = strput(p, end, "");
  EXPECT_STREQ("abcde", buf);
  EXPECT_EQ(buf + 5, p);
}

TEST(StrPut, TruncatesAtLimitAndStaysNulTerminated) {
  char buf[8] = {};
  char* end = buf + sizeof(buf);

  char* p = strput(buf, end, "abc");
  p = strput(p, end, "defghijkl");

  EXPECT_STREQ("abcdefg", buf);
  EXPECT_EQ(buf + 7, p);
  EXPECT_EQ('\0', buf[7]);

  // appending at the limit keeps the buffer terminated
  p = strput(p, end, "xyz");
  EXPECT_STREQ("abcdefg", buf);
  EXPECT_EQ(buf + 7, p);
}

TEST(StrPut, IntFormatsSignedValues) {
  char buf[32] = {};
  char* end = buf + sizeof(buf);

  char* p = strput_int(buf, end, 0);
  EXPECT_STREQ("0", buf);
  EXPECT_EQ(buf + 1, p);

  p = strput_int(buf, end, -12345);
  EXPECT_STREQ("-12345", buf);
  EXPECT_EQ(buf + 6, p);

  strput_int(buf, end, 2147483647);
  EXPECT_STREQ("2147483647", buf);
}

TEST(StrPut, IntTruncatesAtLimit) {
  char buf[4] = {};
  char* p = strput_int(buf, buf + sizeof(buf), 123456);

  EXPECT_STREQ("123", buf);
  EXPECT_EQ(buf + 3, p);
}

// port.cc: random_number()/secure_random_number() guard against the
// non-positive range that would be UB in uniform_int_distribution.

TEST(RandomNumber, NonPositiveRangeReturnsZero) {
  EXPECT_EQ(0, random_number(0));
  EXPECT_EQ(0, random_number(-1));
  EXPECT_EQ(0, random_number(-1000000));
  EXPECT_EQ(0, secure_random_number(0));
  EXPECT_EQ(0, secure_random_number(-42));
}

TEST(RandomNumber, StaysInRangeAndCoversIt) {
  EXPECT_EQ(0, random_number(1));
  EXPECT_EQ(0, secure_random_number(1));

  std::set<int64_t> seen;
  for (int i = 0; i < 2000; i++) {
    auto n = random_number(4);
    ASSERT_GE(n, 0);
    ASSERT_LT(n, 4);
    seen.insert(n);

    auto s = secure_random_number(4);
    ASSERT_GE(s, 0);
    ASSERT_LT(s, 4);
  }
  // 2000 draws from 4 buckets: every value is expected (P(miss) ~ 4*0.75^2000).
  EXPECT_EQ(4u, seen.size());
}

TEST(PortClocks, CurrentTimeAndUsecClockAgree) {
  auto now = get_current_time();
  EXPECT_NEAR(static_cast<double>(now), static_cast<double>(::time(nullptr)), 5.0);

  long sec = 0, usec = -1;
  get_usec_clock(&sec, &usec);
  EXPECT_GE(usec, 0);
  EXPECT_LT(usec, 1000000);
  EXPECT_NEAR(static_cast<double>(sec), static_cast<double>(now), 5.0);
}

TEST(PortClocks, CpuTimesAreMonotonic) {
  unsigned long secs = 0, usecs = 0;
  ASSERT_EQ(1, get_cpu_times(&secs, &usecs));

  // burn a little cpu
  volatile double x = 0;
  for (int i = 0; i < 1000000; i++) {
    x += i;
  }

  unsigned long secs2 = 0, usecs2 = 0;
  ASSERT_EQ(1, get_cpu_times(&secs2, &usecs2));
  EXPECT_GE(secs2 * 1000000UL + usecs2, secs * 1000000UL + usecs);
}

TEST(PortDir, CurrentDirIsAnAbsolutePath) {
  char buf[1024] = {};
  ASSERT_EQ(buf, get_current_dir(buf, sizeof(buf)));
  EXPECT_FALSE(std::string(buf).empty());

  // a buffer that cannot hold the path fails instead of overflowing
  char tiny[2] = {};
  EXPECT_EQ(nullptr, get_current_dir(tiny, sizeof(tiny)));
}

// ---------------------------------------------------------------------------
// LPCStringBuilder (base/internal/outbuf.h): text built straight into a
// malloced LPC string, handed over without a copy, freed by its destructor.

class LPCStringBuilderTest : public ::testing::Test {
 protected:
  static void SetUpTestSuite() {
    static bool initialized = false;
    if (!initialized) {
      config_init();
      init_strings();
      initialized = true;
    }
  }
  void SetUp() override {
    saved_max_ = CONFIG_INT(__MAX_STRING_LENGTH__);
    strings_before_ = allocd_strings;
  }
  void TearDown() override {
    CONFIG_INT(__MAX_STRING_LENGTH__) = saved_max_;
    // Every builder in the test has been destroyed or released and freed:
    // no LPC string outlives it.
    EXPECT_EQ(strings_before_, allocd_strings);
  }
  int saved_max_ = 0;
  uint64_t strings_before_ = 0;
};

TEST_F(LPCStringBuilderTest, EmptyBuilderHasNoText) {
  LPCStringBuilder sb;
  EXPECT_TRUE(sb.empty());
  EXPECT_EQ(0, sb.size());
  EXPECT_STREQ("", sb.c_str());
  EXPECT_EQ(nullptr, sb.data());
  EXPECT_EQ("", sb.view());
  EXPECT_EQ(nullptr, sb.release());  // nothing written: no string
}

TEST_F(LPCStringBuilderTest, ReleaseHandsOverAnExactlySizedLPCString) {
  LPCStringBuilder sb;
  sb.append("abc");
  sb.append('-');
  sb.appendf("%d/%s", 42, "x");
  outbuf_add(&sb, "!");
  outbuf_addv(&sb, "[%02d]", 7);
  EXPECT_EQ("abc-42/x![07]", sb.view());

  char* s = sb.release();
  ASSERT_NE(nullptr, s);
  EXPECT_STREQ("abc-42/x![07]", s);
  EXPECT_EQ(sizeof("abc-42/x![07]") - 1, MSTR_SIZE(s));  // trimmed to the text
  EXPECT_TRUE(sb.empty());             // the builder no longer owns it
  EXPECT_EQ(nullptr, sb.release());
  FREE_MSTR(s);
}

TEST_F(LPCStringBuilderTest, DestructorAndClearFreeTheText) {
  uint64_t const before = allocd_strings;
  {
    LPCStringBuilder sb;
    sb.append("owned");
    EXPECT_EQ(before + 1, allocd_strings);
  }
  EXPECT_EQ(before, allocd_strings);

  LPCStringBuilder sb;
  sb.append("cleared");
  sb.clear();
  EXPECT_EQ(before, allocd_strings);
  EXPECT_TRUE(sb.empty());
  sb.append("again");  // usable after clear()
  EXPECT_EQ("again", sb.view());
}

TEST_F(LPCStringBuilderTest, MovingTransfersOwnership) {
  LPCStringBuilder a;
  a.append("one");
  LPCStringBuilder b(std::move(a));
  EXPECT_TRUE(a.empty());  // NOLINT(bugprone-use-after-move): defined empty
  EXPECT_EQ("one", b.view());

  LPCStringBuilder c;
  c.append("two");
  c = std::move(b);  // c's old text is freed (checked in TearDown)
  EXPECT_EQ("one", c.view());
  EXPECT_TRUE(b.empty());  // NOLINT(bugprone-use-after-move)
}

TEST_F(LPCStringBuilderTest, StopsAtTheMaximumStringLength) {
  CONFIG_INT(__MAX_STRING_LENGTH__) = 10;
  LPCStringBuilder sb;
  sb.append("0123456");
  EXPECT_FALSE(sb.full());
  sb.append("789abc");  // only "789" fits
  EXPECT_EQ("0123456789", sb.view());
  EXPECT_TRUE(sb.full());
  sb.append('z');
  sb.appendf("%s", "more");
  EXPECT_EQ("0123456789", sb.view());

  int got = -1;
  sb.reserve_tail(5, &got);
  EXPECT_EQ(0, got);
}

TEST_F(LPCStringBuilderTest, ReserveTailAndCommitWriteInPlace) {
  LPCStringBuilder sb;
  sb.append("ab");
  int got = 0;
  char* p = sb.reserve_tail(3, &got);
  ASSERT_EQ(3, got);
  memcpy(p, "cde", 3);
  sb.commit(3);
  EXPECT_EQ("abcde", sb.view());
  EXPECT_STREQ("abcde", sb.c_str());  // commit keeps it NUL-terminated

  CONFIG_INT(__MAX_STRING_LENGTH__) = 8;
  p = sb.reserve_tail(10, &got);  // only 3 more fit
  EXPECT_EQ(3, got);
  memset(p, 'x', got);
  sb.commit(got);
  EXPECT_EQ("abcdexxx", sb.view());
}

TEST_F(LPCStringBuilderTest, ReserveTailDoesNotExceedRequestWhenDoublingHitsMaxLength) {
  CONFIG_INT(__MAX_STRING_LENGTH__) = 20;
  LPCStringBuilder sb;
  sb.append("0123456789ab");  // MSTR_SIZE == 12, size_ == 12

  int got = 0;
  char* p = sb.reserve_tail(2, &got);  // (12 + 2) * 2 = 28 > 20, 8 bytes remain
  ASSERT_EQ(2, got);
  memcpy(p, "cd", 2);
  sb.commit(2);
  EXPECT_EQ("0123456789abcd", sb.view());

  p = sb.reserve_tail(10, &got);  // only 6 bytes remain
  EXPECT_EQ(6, got);
}

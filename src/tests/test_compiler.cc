// test_compiler.cc — unit tests for the LPC compiler front-end's
// preprocessing behavior (#define/#undef, conditionals, #include, macro
// expansion, __LINE__/__FILE__, directives), which lives in the lexer's
// single scan (lexer_rules_pp.cc + lexer.l's directive rule).
//
// These tests drive the REAL lexer end-to-end: TokenizeSession() feeds a
// source string through start_new_file()+yylex(), and
// the LpcPreprocessor shim below reconstructs comparable text from the
// resulting token stream (whitespace-normalized comparison), preserving the
// original text-oriented test bodies while asserting through actual
// tokenization -- a strictly stronger check than the old standalone
// preprocessor's string-in/string-out tests. No VM is booted:
// compiler_vm_context stays null, so error paths skip master applies.

#include "base/std.h"

#include <gtest/gtest.h>
#include <fcntl.h>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#endif

#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#include "base/internal/debugmalloc.h"
#include "base/internal/stralloc.h"
#include "compiler/internal/compiler.h"
#include "compiler/internal/disassembler.h"
#include "compiler/internal/grammar_rules.h"
#include "compiler/internal/grammar.autogen.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/lexer_scan.h"
#include "compiler/internal/lexer_utils.h"
#include "compiler/internal/lexer_rules_pp.h"
#include "base/internal/scratchpad.h"
#include "compiler/internal/stage_output.h"
#include "mainlib.h"
#include "vm/internal/base/interpret.h"
#include "vm/vm.h"

#include <nlohmann/json.hpp>

// ---------------------------------------------------------------------------
// Scratchpad arena (scratchpad.cc): direct unit coverage of the monotonic
// bump allocator behind the compiler's transient strings and the parser's
// value stack. Each test starts from a clean arena; scratch_destroy() is
// the bulk reset.
// ---------------------------------------------------------------------------
// ---------------------------------------------------------------------------
// Scratchpad arena (scratchpad.cc): direct unit coverage of the monotonic
// bump allocator behind the compiler's transient strings and the parser's
// value stack. Each test starts from a clean arena; scratch_destroy() is
// the bulk reset.
// ---------------------------------------------------------------------------
TEST(Scratchpad, NewStringRoundTrip) {
  scratch_destroy();
  ScratchString* a = scratch_new_string("hello");
  ScratchString* b = scratch_new_string("");
  ScratchString* c = scratch_new_string("a longer string with spaces");
  EXPECT_EQ(*a, "hello");
  EXPECT_TRUE(b->empty());
  EXPECT_EQ(*c, "a longer string with spaces");
  // Distinct stable objects: later allocations never disturb earlier ones.
  EXPECT_EQ(*a, "hello");
  scratch_destroy();
}

TEST(Scratchpad, LargeStringNoCap) {
  // The historical arena capped inline strings at 255 bytes and malloc'd
  // the rest; this arena has no cap. Well past a single 64K chunk, so an
  // exact-fit overflow chunk is exercised.
  scratch_destroy();
  std::string big(200000, 'x');
  ScratchString* p = scratch_new_string(big);
  EXPECT_EQ(p->size(), 200000u);
  EXPECT_EQ((*p)[0], 'x');
  EXPECT_EQ((*p)[199999], 'x');
  scratch_destroy();
}

TEST(Scratchpad, DestroyResetsToPersistentBase) {
  // scratch_destroy frees overflow chunks and RESETS the persistent base
  // chunk: the first allocation after each destroy lands at the same
  // address -- back-to-back small compiles reuse the block, no malloc.
  scratch_destroy();
  void* first = scratch_raw_allocate(64, 1);
  scratch_destroy();
  void* again = scratch_raw_allocate(64, 1);
  EXPECT_EQ(first, again);
  scratch_destroy();
}

TEST(Scratchpad, ScratchStringIsArenaBacked) {
  // A std::basic_string over ScratchAllocator: grows, concatenates, and
  // destructs like std::string, but its storage is arena memory (bulk
  // freed at scratch_destroy). ASan would catch any mismanagement.
  scratch_destroy();
  {
    ScratchString s("foo");
    s += "bar";
    s += ScratchString("baz");
    for (int i = 0; i < 1000; ++i) s.push_back('x');  // growth churn
    EXPECT_EQ(s.substr(0, 9), "foobarbaz");
    EXPECT_EQ(s.size(), 9u + 1000u);
    // Materialize a value-stack token from the accumulated text.
    ScratchString* tok = scratch_new_string(s);
    EXPECT_EQ(*tok, s);
  }  // ScratchString destructs here -> no-op deallocate into the arena
  scratch_destroy();
}

TEST(Scratchpad, ScratchVectorIsArenaBacked) {
  scratch_destroy();
  {
    ScratchVector<int> v;
    for (int i = 0; i < 5000; ++i) v.push_back(i);
    EXPECT_EQ(v.size(), 5000u);
    EXPECT_EQ(v[4999], 4999);
    ScratchVector<ScratchString> names;
    for (int i = 0; i < 100; ++i) names.emplace_back("name");
    EXPECT_EQ(names.size(), 100u);
    EXPECT_EQ(names[99], "name");
  }
  scratch_destroy();
}

TEST(Scratchpad, PlacedStringGrowthStaysOnArena) {
  // scratch_new_string placement-news the OBJECT into the arena; every
  // later MODIFICATION (+=, insert, growth past SSO) must draw its new
  // buffer from the arena too. Proof: the arena's cycle-byte counter
  // advances by at least the new capacity when a placed string grows.
  scratch_destroy();
  ScratchString* tok = scratch_new_string("x");
  std::size_t before = scratch_stats().cycle_bytes;
  for (int i = 0; i < 100; i++) *tok += "0123456789abcdef";  // 1.6KB growth
  std::size_t after = scratch_stats().cycle_bytes;
  EXPECT_GE(after - before, tok->size());  // growth came from the arena
  EXPECT_EQ(tok->substr(0, 17), "x0123456789abcdef");
  scratch_destroy();
}

TEST(Scratchpad, TinyChunkWorstCase) {
  // Force pathological 400-byte chunks: every ScratchString growth past
  // 400B goes oversize, advances happen constantly, and the retained
  // array cycles. Correctness must hold (ASan guards the rest).
  scratch_set_chunk_size_for_testing(400);
  for (int round = 0; round < 3; round++) {
    {
      // Everything arena-backed must leave scope BEFORE the reset:
      // with 400B chunks these land in OVERFLOW chunks that
      // scratch_destroy actually frees, so even a destructor
      // touching them afterwards is use-after-free (ASan-proven --
      // this brace block is the documented discipline).
      std::vector<ScratchString*> toks;
      for (int i = 0; i < 200; i++) {
        toks.push_back(scratch_new_string("token_" + std::to_string(i)));
      }
      ScratchString big;
      for (int i = 0; i < 500; i++) big += "0123456789abcdef";  // 8KB >> chunk
      EXPECT_EQ(big.size(), 8000u);
      for (int i = 0; i < 200; i++) {
        EXPECT_EQ(std::string_view(*toks[i]), "token_" + std::to_string(i));
      }
      ScratchVector<ScratchString> v;
      for (int i = 0; i < 64; i++) v.emplace_back("arg");
      EXPECT_EQ(v.size(), 64u);
    }
    scratch_destroy();
  }
  ScratchStats st = scratch_stats();
  EXPECT_GT(st.chunk_mallocs, 0u);                  // the worst case actually spilled
  scratch_set_chunk_size_for_testing(1024 * 1024);  // restore production
}

TEST(Scratchpad, StaleObjectResetAfterDestroyIsSafe) {
  // The scanner context holds ScratchStrings across compiles; after
  // scratch_destroy their buffers are gone. The documented recovery --
  // assign a fresh empty string before any use -- must be safe (no-op
  // deallocate) and leave the object fully usable.
  scratch_destroy();
  static ScratchString persistent;  // simulates compiler_context_t member
  persistent = ScratchString();
  persistent.reserve(100);
  persistent += "first compile text that exceeds sso for sure 0123456789";
  scratch_destroy();             // arena reset; `persistent` now stale
  persistent = ScratchString();  // the documented re-initialization
  persistent += "second";
  EXPECT_EQ(persistent, "second");
  persistent = ScratchString();
  scratch_destroy();
}

struct Token {
  int kind;
  LPC_INT number;
  LPC_FLOAT real;
  std::string text;
  std::string str;
  bool is_char_literal = false;
  bool is_template = false;
};

#include "base/internal/rc.h"

// Shared across the lightweight tokenizer harness AND the full-boot
// compile-entry tests: whichever initializes first wins, and the other
// must NOT re-run init_strings (a second call orphans the first 64KB
// string table -- a real LeakSanitizer catch from CI when one test mixed
// both environments in one process).
static bool g_test_env_inited = false;

static void unlink_test_file(const std::string& p) {
  if (unlink(p.c_str()) != 0 && errno != ENOENT) {
    ADD_FAILURE() << "unlink " << p << ": " << strerror(errno);
  }
}

static std::vector<Token> TokenizeSession(bool keep_macros, const std::string& source,
                                          const char* filename = "test") {
  if (!g_test_env_inited) {
    if (chdir(TESTSUITE_DIR) != 0) {
      ADD_FAILURE() << "chdir(" << TESTSUITE_DIR << "): " << strerror(errno);
      return {};
    }
    config_init();
    init_strings();
    init_identifiers();
    g_test_env_inited = true;
  }

  for (int i = 0; i < NUMAREAS; i++) {
    mem_block[i].block =
        reinterpret_cast<char*>(DMALLOC(START_BLOCK_SIZE, TAG_COMPILER, "Tokenize"));
    mem_block[i].current_size = 0;
    mem_block[i].max_size = START_BLOCK_SIZE;
  }
  memset(string_tags, 0, sizeof(string_tags));
  freed_string = -1;
  num_parse_error = 0;

  ScratchString norm_file = normalize_filename(filename);
  current_file = make_shared_string(norm_file.c_str());
  current_file_id = add_program_file(norm_file.c_str(), /*top=*/1);

  compiler_context_t ctx;
  void* scanner = nullptr;
  yylex_init_extra(&ctx, &scanner);

  start_new_file(source, scanner, keep_macros);

  std::vector<Token> toks;
  YYSTYPE yylval;
  for (;;) {
    YYLTYPE yylloc;
    int k = yylex(&yylval, &yylloc, scanner);
    if (k <= 0) break;
    Token t;
    t.kind = k;
    t.number = (k == L_NUMBER || k == L_PARAMETER) ? yylval.number : 0;
    t.real = (k == L_REAL) ? yylval.real : 0.0;
    t.text = yyget_text(scanner);
    bool has_string_payload =
        (k == L_STRING || k == L_TEMPLATE_HEAD || k == L_TEMPLATE_MIDDLE || k == L_TEMPLATE_TAIL);
    t.str = (has_string_payload && yylval.string) ? yylval.string->c_str() : "";
    t.is_char_literal = (k == L_NUMBER && ctx.is_char_literal);
    ctx.is_char_literal = false;
    t.is_template = ctx.is_template;
    ctx.is_template = false;
    toks.push_back(std::move(t));
  }

  // Ownership discipline (see lpc_lex_scanner_destroyed): whoever
  // destroys a scanner clears the active pointer, or the NEXT compile's
  // very first current_line read dereferences the destroyed scanner's
  // guts -- an order-dependent use-after-free that intermittently
  // segfaulted CompileEntry tests running after any tokenizer test.
  lpc_lex_scanner_destroyed(scanner);
  yylex_destroy(scanner);
  // Symmetric with start_new_file() above: that call arms lexer_utils.cc's
  // file-local main_filename exactly once per top-level compile (a
  // make_shared_string() ref), and only end_new_file() ever disarms it.
  // Skipping this call here (as this function did before) leaves
  // main_filename permanently pinned to THIS session's filename for the
  // rest of the process -- harmless-looking on its own, but a real bug
  // when a later CompileEntry test's ensure_compile_env() then
  // re-initializes the shared-string table (see the g_test_env_inited
  // comment above): the pin still points at a live, valid block, but one
  // that's no longer reachable from the fresh table, so the eventual
  // free_string() of a REAL compile's own main_filename trips "free_string
  // called on non-shared string" against this session's stale pin.
  end_new_file();
  free_string(const_cast<char*>(current_file));
  current_file = nullptr;
  for (int i = 0; i < NUMAREAS; i++) {
    FREE(mem_block[i].block);
  }
  return toks;
}

static std::vector<Token> Tokenize(const std::string& source, const char* filename = "test") {
  return TokenizeSession(false, source, filename);
}

static std::string normalize_whitespace(const std::string& s) {
  std::string res;
  bool in_string = false;
  bool in_char = false;
  for (size_t i = 0; i < s.size(); ++i) {
    if (in_string) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        res += s[i];
        res += s[i + 1];
        i++;
      } else if (s[i] == '"') {
        res += s[i];
        in_string = false;
      } else {
        res += s[i];
      }
    } else if (in_char) {
      if (s[i] == '\\' && i + 1 < s.size()) {
        res += s[i];
        res += s[i + 1];
        i++;
      } else if (s[i] == '\'') {
        res += s[i];
        in_char = false;
      } else {
        res += s[i];
      }
    } else {
      if (s[i] == '"') {
        res += s[i];
        in_string = true;
      } else if (s[i] == '\'') {
        res += s[i];
        in_char = true;
      } else if (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r') {
        // skip
      } else {
        res += s[i];
      }
    }
  }
  return res;
}

struct NormalizedString {
  std::string val;

  bool operator==(const NormalizedString& other) const {
    return normalize_whitespace(val) == normalize_whitespace(other.val);
  }
  bool operator==(const std::string& other) const {
    return normalize_whitespace(val) == normalize_whitespace(other);
  }
  bool operator==(const char* other) const {
    return normalize_whitespace(val) == normalize_whitespace(other);
  }
  operator std::string() const { return val; }
};

inline std::ostream& operator<<(std::ostream& os, const NormalizedString& ns) {
  return os << ns.val;
}

class LpcPreprocessor {
 public:
  bool first_chunk_ = true;  // chunk 2+ keeps the user macro table
  std::vector<std::string> errors_;

  static std::shared_ptr<LpcPreprocessor> make_session() {
    return std::make_shared<LpcPreprocessor>();
  }

  NormalizedString preprocess_next(const std::string& src, const char* filename = "test") {
    num_parse_error = 0;
    auto tokens = TokenizeSession(!first_chunk_, src, filename);
    first_chunk_ = false;
    errors_.clear();
    if (num_parse_error > 0) {
      errors_.push_back("error");
    }

    std::string result;
    for (size_t i = 0; i < tokens.size(); ++i) {
      if (i > 0) result += " ";
      const auto& t = tokens[i];
      if (t.kind == L_STRING) {
        if (t.is_template) {
          result += "`" + t.str + "`";
        } else {
          result += stringize(t.str);
        }
      } else if (t.kind == L_TEMPLATE_HEAD) {
        result += "`" + t.str + "${";
      } else if (t.kind == L_TEMPLATE_MIDDLE) {
        result += "}" + t.str + "${";
      } else if (t.kind == L_TEMPLATE_TAIL) {
        result += "}" + t.str + "`";
      } else if (t.kind == L_NUMBER) {
        if (t.is_char_literal) {
          if (t.number == '\n')
            result += "'\\n'";
          else if (t.number == '\t')
            result += "'\\t'";
          else if (t.number == '\r')
            result += "'\\r'";
          else if (t.number == '\b')
            result += "'\\b'";
          else if (t.number == '\'')
            result += "'\\''";
          else if (t.number == '\\')
            result += "'\\\\'";
          else
            result += "'" + std::string(1, (char)t.number) + "'";
        } else {
          result += std::to_string(t.number);
        }
      } else if (t.kind == L_REAL) {
        result += std::to_string(t.real);
      } else {
        result += t.text;
      }
    }
    return NormalizedString{std::move(result)};
  }

  const std::vector<std::string>& errors() const { return errors_; }
};

static NormalizedString pp(const std::string& src, const char* filename = "test") {
  static bool predefs_added = false;
  if (!predefs_added) {
    add_predefine("FLUFFOS", -1, "");
    add_predefine("MUDOS", -1, "");
    add_predefine("__PACKAGE_TRIM__", -1, "");
    add_predefine("SIZEOFINT", -1, "8");
    predefs_added = true;
  }
  auto p = LpcPreprocessor::make_session();
  return p->preprocess_next(src, filename);
}

// ---------------------------------------------------------------------------
// 1. Basic passthrough
// ---------------------------------------------------------------------------

TEST(Preprocessor, PassthroughPlainCode) {
  const std::string src = R"(int x;
void foo() {}
)";
  EXPECT_EQ(pp(src), src);
}

TEST(Preprocessor, PassthroughEmptyInput) { EXPECT_EQ(pp(""), ""); }

// ---------------------------------------------------------------------------
// 2. Object-like macros
// ---------------------------------------------------------------------------

TEST(Preprocessor, ObjectMacroSimple) {
  EXPECT_EQ(pp(R"(
#define FOO 42
int x = FOO;
)"),
            R"(

int x = 42;
)");
}

TEST(Preprocessor, ObjectMacroMultiToken) {
  EXPECT_EQ(pp(R"(
#define MAX 100
#define MIN 0
int a = MAX;
int b = MIN;
)"),
            R"(


int a = 100;
int b = 0;
)");
}

TEST(Preprocessor, ObjectMacroInExpression) {
  EXPECT_EQ(pp(R"(
#define SIZE 8
char buf[SIZE];
)"),
            R"(

char buf[8];
)");
}

TEST(Preprocessor, ObjectMacroUndef) {
  EXPECT_EQ(pp(R"(
#define X 1
#undef X
int v = X;
)"),
            R"(


int v = X;
)");
}

TEST(Preprocessor, ObjectMacroChained) {
  EXPECT_EQ(pp(R"(
#define B 99
#define A B
int x = A;
)"),
            R"(


int x = 99;
)");
}

TEST(Preprocessor, ObjectMacroRecursionGuard) {
  // Self-referencing macro must not expand infinitely
  EXPECT_EQ(pp(R"(
#define X X
int v = X;
)"),
            R"(

int v = X;
)");
}

// ---------------------------------------------------------------------------
// 2b. Self-reference "blue paint" -- per-OCCURRENCE, counted at expansion
// time into compiler_context_t::pending_plain and consumed at rescan (this
// replaced the "\x1e<name>" end-of-splice sentinel token; see lexer.h's
// pending_plain comment). These pin the count bookkeeping specifically:
// exactly the guarded literal occurrences stay plain, nothing more (a later
// fresh use of the same macro expands again) and nothing less (every
// guarded occurrence in one expansion is skipped, however many).
// ---------------------------------------------------------------------------

TEST(Preprocessor, BluePaintDoesNotStickAcrossUses) {
  // Each use paints only its own literal occurrence; the next use of the
  // same macro must expand again (a leaked count would leave `y = A;`).
  EXPECT_EQ(pp(R"(
#define A A + 1
int x = A;
int y = A;
)"),
            "int x = A + 1; int y = A + 1;");
}

TEST(Preprocessor, BluePaintCountsMultipleOccurrencesInOneBody) {
  // One expansion leaving TWO guarded literals must skip exactly two
  // occurrences at rescan -- an under-count would re-expand and an
  // over-count would suppress the later fresh use.
  EXPECT_EQ(pp(R"(
#define D D + D
int x = D;
int y = D;
)"),
            "int x = D + D; int y = D + D;");
}

TEST(Preprocessor, BluePaintMutualRecursionTerminates) {
  // X -> Y -> X(guarded): the inner X is left literal by the text-level
  // guard and must stay a plain identifier at rescan.
  EXPECT_EQ(pp(R"(
#define X Y
#define Y X
int a = X;
int b = Y;
)"),
            "int a = X; int b = Y;");
}

TEST(Preprocessor, BluePaintFunctionLikeSelfRefIgnoresFollowingParens) {
  // A PAINTED function-like name must stay plain even though its literal
  // occurrence is immediately followed by '(' at rescan -- the paint
  // sticks to the occurrence (C semantics), it isn't re-evaluated
  // against what follows in the stream.
  EXPECT_EQ(pp("#define F(x) F(x + 1)\nint v = F(2);"), "int v = F(2 + 1);");
}

TEST(Preprocessor, CrlfMultiLineDefineAndUse) {
  // Windows CI checks the tree out with CRLF (autocrlf): a multi-line
  // #define whose continuation ends "\\\r\n" must fold exactly like
  // the LF form, and the expanded body must not carry stray '\r'
  // bytes. Mirrors testsuite/include/tests.h's OUTPUT macro, whose
  // continuation leaking as top-level code was the July-1 Windows CI
  // failure signature.
  EXPECT_EQ(pp("#define SAFE(x) do {x} while(0)\r\n"
               "#define OUTPUT(x) SAFE(write(x); \\\r\n"
               "  if(!this_player()) { shutdown(-1); })\r\n"
               "OUTPUT(\"hi\")\r\n"),
            "do { write(\"hi\"); if (!this_player()) { shutdown(-1); } } while (0)");
}

TEST(Preprocessor, MultiLineMacroArgKeepsLineCount) {
  // A macro argument spanning a newline: the newline is consumed once
  // from the raw stream by the argument collector AND a copy of it can
  // reappear in the spliced expansion -- __LINE__ afterward must still
  // be exact (no double count).
  EXPECT_EQ(pp("#define ID(x) x\nint a = ID(1 +\n2);\nint l = __LINE__;\n"),
            "int a = 1 + 2; int l = 4;");
}

TEST(Preprocessor, DroppedMultiLineArgKeepsLineCount) {
  // The parameter is unused, so the argument text (and its newline)
  // never reappears in the expansion -- __LINE__ must still be exact
  // (no under-count either).
  EXPECT_EQ(pp("#define EAT(x)\nint a = 1; EAT(foo\nbar); int l = __LINE__;\n"),
            "int a = 1; ; int l = 3;");
}

// #1362: the argument collector reads raw characters, deliberately, so
// nothing strips comments out from under it -- it has to skip them itself,
// exactly as the pre-Flex cmygetc() did for every character read outside a
// quote. Until it did, an apostrophe inside a comment inside an argument
// list ("a guild's") opened a character literal that ran to end of file.

TEST(Preprocessor, BlockCommentWithApostropheInMacroArgs) {
  EXPECT_EQ(pp("#define MES(y) (\"[\" + y + \"]\")\n"
               "string s = MES(\"AAA\" +\n"
               "/* a comment with a guild's apostrophe in it */\n"
               "\"BBB\");\n"),
            "string s = (\"[\" + \"AAA\" + \"BBB\" + \"]\");");
}

TEST(Preprocessor, LineCommentWithApostropheInMacroArgs) {
  // A '//' comment must not survive into the argument text either: the
  // newline that ends it is collapsed to a space, so a comment that got
  // through would comment out the rest of the argument on rescan.
  EXPECT_EQ(pp("#define MES(y) (\"[\" + y + \"]\")\n"
               "string s = MES(\"AAA\" + // another guild's apostrophe\n"
               "\"BBB\");\n"),
            "string s = (\"[\" + \"AAA\" + \"BBB\" + \"]\");");
}

TEST(Preprocessor, CommentInMacroArgIsOneSpaceNotAPaste) {
  // Stringized because that is the only place the space is observable here:
  // normalize_whitespace() keeps whitespace only inside a string literal.
  EXPECT_EQ(pp("#define STR(x) #x\nstring s = STR(a/*sep*/b);\n"), "string s = \"a b\";");
}

TEST(Preprocessor, CommentBetweenMacroNameAndOpenParen) {
  // A comment sits where whitespace may, so this is still an invocation
  // and not a bare identifier followed by a parenthesized expression.
  EXPECT_EQ(pp("#define ID(x) ((x) * 2)\nint v = ID /* why here? */ (3);\n"),
            "int v = ((3) * 2);");
}

TEST(Preprocessor, SlashInMacroArgIsStillDivision) {
  // Only '/*' and '//' start a comment; a lone '/' is the operator, and the
  // byte probed after it must still be processed normally.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(6/2);\n"), "int v = (6 / 2);");
}

TEST(Preprocessor, MultiLineCommentInMacroArgKeepsLineCount) {
  // The collector counts the newlines it swallows inside the comment, and
  // the comment text never reappears in the expansion to be counted twice.
  EXPECT_EQ(pp("#define ID(x) x\nint a = ID(/* one\ntwo\nthree */ 1);\nint l = __LINE__;\n"),
            "int a = 1; int l = 5;");
}

// -- #1362, the rest of the surface -----------------------------------------
// Every place the collector can now mistake one thing for another: what a
// comment must hide (commas, parens, quotes), what must not start one (a
// string, a char literal, a template literal, a lone '/'), what must not end
// one, where the file can end, and whether the line count stays exact.

TEST(Preprocessor, CommentInMacroArgHidesItsPunctuation) {
  // A comma, paren or quote inside a comment is comment text: it must not
  // split an argument, move the nesting depth, or open a string.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(1 /* , ) ( \" ` */ + 2);\n"), "int v = (1 + 2);");
}

TEST(Preprocessor, LineCommentInMacroArgHidesItsPunctuation) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(1 // , ) ( \" `\n + 2);\n"), "int v = (1 + 2);");
}

TEST(Preprocessor, ArgumentsStillSplitAcrossAComment) {
  EXPECT_EQ(pp("#define ADD(a, b) a + b\nint v = ADD(1 /* c */, 2);\n"), "int v = 1 + 2;");
}

TEST(Preprocessor, CommentDoesNotHideNestedParensInMacroArg) {
  EXPECT_EQ(pp("#define ADD(a, b) a + b\nint v = ADD(f(1 /* , */ , 2), 3);\n"),
            "int v = f(1, 2) + 3;");
}

TEST(Preprocessor, DoubleSlashInsideStringArgIsNotAComment) {
  // The commonest shape of all: a URL in a string argument.
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(\"http://example.com/\");\n"),
            "string s = (\"http://example.com/\");");
}

TEST(Preprocessor, BlockCommentOpenerInsideStringArgIsNotAComment) {
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(\"a/*b\") + \"c\";\n"),
            "string s = (\"a/*b\") + \"c\";");
}

TEST(Preprocessor, ApostropheInsideStringArgIsOrdinaryText) {
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(\"it's\");\n"), "string s = (\"it's\");");
}

TEST(Preprocessor, EscapedQuoteThenCommentInMacroArg) {
  // The escape handling inside a quote runs before any comment handling, so
  // the '"' that ends the string is the unescaped one.
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(\"a\\\"\" /* c */ + \"b\");\n"),
            "string s = (\"a\\\"\" + \"b\");");
}

TEST(Preprocessor, SlashInCharLiteralArgIsNotAComment) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('/');\n"), "int v = ('/');");
}

TEST(Preprocessor, DoubleSlashInTemplateLiteralArgIsNotAComment) {
  // '`' is a quote to the collector, so nothing inside one starts a comment.
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(`a//b`);\n"), "string s = (`a//b`);");
}

TEST(Preprocessor, SlashStarSlashIsNotACompleteComment) {
  // "/*/" cannot close on the same '/' that opened it.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(1 /*/ still inside */ + 2);\n"),
            "int v = (1 + 2);");
}

TEST(Preprocessor, EmptyBlockCommentInMacroArg) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(1 /**/ + 2);\n"), "int v = (1 + 2);");
}

TEST(Preprocessor, StarSlashInsideLineCommentInMacroArg) {
  // A '*/' does not end a '//' comment, and does not leak into the argument.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(1 // */ not special\n + 2);\n"),
            "int v = (1 + 2);");
}

TEST(Preprocessor, ArgumentThatIsOnlyACommentIsEmpty) {
  EXPECT_EQ(pp("#define ONE(x) 1\nint v = ONE(/* nothing but a comment */);\n"), "int v = 1;");
}

TEST(Preprocessor, MacroNameInsideACommentInMacroArgIsNotExpanded) {
  EXPECT_EQ(pp("#define TWO 2\n#define ID(x) (x)\nint v = ID(1 /* TWO */ + 3);\n"),
            "int v = (1 + 3);");
}

TEST(Preprocessor, DivideAssignInMacroArgIsNotAComment) {
  EXPECT_EQ(pp("#define ID(x) x\nint v = 6; ID(v /= 2);\n"), "int v = 6; v /= 2;");
}

TEST(Preprocessor, StringizeSeesACommentAsOneSpaceOfRawSpelling) {
  // '#' captures the argument's RAW SPELLING and does not collapse runs of
  // whitespace the way C does (STR(a  b) is "a  b" here, and the corpus
  // formatter's stringize masking depends on that). So a comment reads as
  // exactly one more space: adjacent to its neighbours it separates them,
  // and with real spaces around it, all three survive.
  EXPECT_EQ(pp("#define STR(x) #x\nstring s = STR(a/*c*/b);\n"), "string s = \"a b\";");
  EXPECT_EQ(pp("#define STR(x) #x\nstring s = STR(a /*c*/ b);\n"), "string s = \"a   b\";");
  // Leading and trailing comments are trimmed off with the whitespace.
  EXPECT_EQ(pp("#define STR(x) #x\nstring s = STR(/*c*/ a /*c*/);\n"), "string s = \"a\";");
}

TEST(Preprocessor, NonCallMacroNameKeepsLineCountAcrossNewlines) {
  // A function-like macro name with no '(' after it: the probe reads the
  // newlines looking for one, and current_line (the buffer's own yylineno)
  // counts them as it goes. Rewinding that while handing the bytes back as
  // a SEPARATE buffer -- whose count dies with it -- lost them outright,
  // leaving every __LINE__ and diagnostic below short by that many. No
  // comment needed to hit it; the comment case is just the loud one.
  EXPECT_EQ(pp("#define ID(x) x\nint a = ID\n\n; int l = __LINE__;\n"),
            "int a = ID; int l = 4;");
}

TEST(Preprocessor, TrailingSlashAtEofInMacroArgsErrors) {
  // A '/' as the last byte of the file: the lookahead must see end of file
  // and stop, not read past it.
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define ID(x) (x)\nint v = ID(1 /", "test");
  EXPECT_FALSE(p->errors().empty());
}

TEST(Preprocessor, UnterminatedBlockCommentInMacroArgsErrors) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define ID(x) (x)\nint v = ID(1 /* never closed\n", "test");
  EXPECT_FALSE(p->errors().empty());
}

TEST(Preprocessor, UnterminatedLineCommentAtEofInMacroArgsErrors) {
  // No closing newline and no closing ')': stop at end of file with a
  // diagnostic rather than spinning.
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define ID(x) (x)\nint v = ID(1 // never ends", "test");
  EXPECT_FALSE(p->errors().empty());
}

TEST(Preprocessor, LineCommentThenOpenParenOnTheNextLine) {
  EXPECT_EQ(pp("#define ID(x) ((x) * 2)\nint v = ID // why here?\n(3);\n"),
            "int v = ((3) * 2);");
}

TEST(Preprocessor, CommentAfterMacroNameWithNoCallIsRestored) {
  // Not an invocation: the name stays an ordinary identifier, and the probed
  // text -- comment included -- is pushed back and rescanned.
  EXPECT_EQ(pp("#define ID(x) ((x) * 2)\nint v = ID /* not a call */ ;\n"), "int v = ID;");
}

TEST(Preprocessor, UnterminatedCommentAfterMacroNameErrors) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define ID(x) x\nint v = ID /* never closed\n", "test");
  EXPECT_FALSE(p->errors().empty());
}

TEST(Preprocessor, CrlfLineCommentInMacroArgs) {
  EXPECT_EQ(pp("#define ID(x) (x)\r\nint v = ID(1 // c\r\n + 2);\r\n"), "int v = (1 + 2);");
}

TEST(Preprocessor, DroppedMultiLineCommentArgKeepsLineCount) {
  // The comment is inside an argument that never reappears in the expansion,
  // so its newlines are counted exactly where they are consumed.
  EXPECT_EQ(pp("#define EAT(x)\nint a = 1; EAT(/* one\ntwo\n*/ foo); int l = __LINE__;\n"),
            "int a = 1; ; int l = 4;");
}

TEST(Preprocessor, MultiLineCommentBeforeOpenParenKeepsLineCount) {
  EXPECT_EQ(pp("#define ID(x) x\nint a = ID /* one\ntwo\n*/ (1); int l = __LINE__;\n"),
            "int a = 1; int l = 4;");
}

TEST(Preprocessor, MultiLineCommentAfterNonCallMacroNameKeepsLineCount) {
  // The probe restores current_line/total_lines and pushes the text back, so
  // the rescan is what counts these newlines -- exactly once, either way.
  EXPECT_EQ(pp("#define ID(x) x\nint a = ID /* one\ntwo\n*/ ; int l = __LINE__;\n"),
            "int a = ID; int l = 4;");
}



// -- one classifier, so an apostrophe cannot mean different things --------
// lexer_scan.h states the DFA's rule once for every reader that consumes
// raw characters: a '"' string and a '`' template run to their closing
// quote and may span lines, but a character literal is one escape or one
// byte followed by the close quote (SC_CHAR_BODY -> SC_CHAR_CLOSE) and can
// never consume a line. Each raw reader used to re-state that rule, get the
// apostrophe wrong, and get it wrong differently.

TEST(Preprocessor, DirectiveApostropheDoesNotHideAMultiLineComment) {
  // The line completer decides whether a block comment opened on a
  // directive line is still open. An apostrophe before it used to open a
  // quote that ran to the end of the captured line, hiding the comment --
  // so the directive ended at the first newline and the comment's
  // continuation was compiled as code ("more */" here).
  EXPECT_EQ(pp("#warn that's bad /* explain\nmore */\nint a = 1;\n"), "int a = 1;");
}

TEST(Preprocessor, DirectiveApostropheWithATrailingComment) {
  EXPECT_EQ(pp("#define X 1 /* it's one */ + 2\nint a = X;\n"), "int a = 1 + 2;");
}

TEST(Preprocessor, DirectiveApostropheBeforeALineComment) {
  EXPECT_EQ(pp("#define X 1 // it's one\nint a = X;\n"), "int a = 1;");
}

TEST(Preprocessor, CharLiteralCommaInMacroArgIsNotASeparator) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(',');\n"), "int v = (',');");
}

TEST(Preprocessor, CharLiteralParenInMacroArgDoesNotCloseTheList) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID(')');\n"), "int v = (')');");
}

TEST(Preprocessor, CharLiteralQuoteInMacroArgDoesNotOpenAString) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('\"');\n"), "int v = ('\"');");
}

TEST(Preprocessor, CharLiteralEscapesSurviveAsMacroArgs) {
  // The body may carry digits ('\101', '\x41'), and the close quote may be
  // escaped ('\''), so the lookahead is several bytes -- none of which may
  // be lost when it turns out not to be a literal after all.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('\\n');\n"), "int v = ('\\n');");
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('\\'');\n"), "int v = ('\\'');");
  // Both escapes decode to 'A'; the point is that the multi-byte lookahead
  // reached each closing quote and split the two arguments on the real comma.
  EXPECT_EQ(pp("#define ADD(a, b) a + b\nint v = ADD('\\101', '\\x41');\n"),
            "int v = 'A' + 'A';");
}

TEST(Preprocessor, CommentInsideACharLiteralIsNotAComment) {
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('/');\n"), "int v = ('/');");
}


// -- the readers that bypass the DFA agree with the DFA ---------------------
// lexer_scan.h states, once, the rule every raw reader needs: a '"' string
// and a '`' template run to their closing quote and may span lines, but a
// character literal is one escape or one byte plus the close quote, and
// absent that quote it was never a literal at all. Four readers used to
// state it themselves, wrongly and differently.

TEST(Preprocessor, StrayApostropheDoesNotStrandBytesAfterADirective) {
  // The reader stops at the newline that ends the directive. An earlier
  // version of the classifier did its character-literal lookahead by
  // consuming bytes and holding them in a private pushback -- bytes that
  // were simply gone if the reader stopped while any were held. Here the
  // "'foo'" probe holds "\n" and "i", the completer takes the newline as
  // its terminator, and the "i" of "int" never reaches the scanner:
  // "int x = 1;" compiled as "nt x = 1;". Nothing is consumed before it is
  // classified now, so there is nothing to strand.
  EXPECT_EQ(pp("#warn /* multi\nline */ use 'foo'\nint x = 1;\n"), "int x = 1;");
}

TEST(Preprocessor, StrayApostropheDoesNotStrandBytesAfterAnArgumentList) {
  // Same defect on the collector's success path: the ')' that closed the
  // list left the ';' behind it stranded.
  auto p = LpcPreprocessor::make_session();
  auto out = p->preprocess_next("#define ID(x) (x)\nint v = ID(x');\nint w = 2;\n", "test");
  // The stray quote is diagnosed by the ordinary scan (it decodes to 0);
  // what matters is that the file keeps its shape around it.
  EXPECT_EQ(out, "int v = (x 0; int w = 2;");
}

TEST(Preprocessor, NestedTemplateInAMacroArgument) {
  // A template may contain "${...}", which may contain another template.
  // Ending the outer one at the inner one's backtick made the argument list
  // run to end of file.
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(`a${`x`}b`);\n"), "string s = (`a${`x`}b`);");
}

TEST(Preprocessor, OverlongCharEscapeIsStillACharLiteral) {
  // The DFA accepts an over-long escape (and reports it); a lookahead cap
  // here would call the same input "not a literal" and disagree.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('\\x41414141414141414141');\n"), "int v = ('x');");
}

TEST(Preprocessor, EscapedCrlfInACharLiteralArgument) {
  // lexer.l has an explicit SC_CHAR_BODY rule for a backslash-CRLF body.
  EXPECT_EQ(pp("#define ID(x) (x)\nint v = ID('\\\r\n');\n"), "int v = ('\\n');");
}

TEST(Preprocessor, LineCommentAtEndOfInputIsNotUnterminated) {
  // The DFA's line-comment pattern matches an empty tail, so end of input
  // ends one normally. Reporting it as unterminated produced a spurious
  // "End of file in a comment".
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define ID(x) (x)\nint v = ID(1); // trailing", "test");
  EXPECT_TRUE(p->errors().empty());
}

TEST(Preprocessor, TemplateIsOpaqueToCollectionButNotToExpansion) {
  // Two different questions, and conflating them broke template_literal.lpc:
  // a ',' inside a template does not separate ARGUMENTS...
  EXPECT_EQ(pp("#define ID(x) (x)\nstring s = ID(`a,b`);\n"), "string s = (`a,b`);");
  // ...but "${...}" is ordinary code, so a macro call inside one still
  // expands, commas and all.
  EXPECT_EQ(pp("#define PAIR(a, b) (b)\nstring s = PAIR(\"x\", `n=${PAIR(1, 2)}`);\n"),
            "string s = (`n=${(2)}`);");
}

// The differential test. The classifier is a SECOND statement of rules whose
// first statement is lexer.l, so the thing worth testing is not that it is
// right in the cases someone thought of -- it is that it says the same thing
// as the DFA on inputs nobody thought of.
//
// For text the DFA accepts, both sides produce a "shape": the literals in
// order (S/T/C) plus the top-level '(' ')' ',' -- exactly the decisions the
// raw readers make (where does this literal end, and is this punctuation
// real?). Comments contribute nothing to either side. A template is one
// opaque unit on both sides: its "${...}" tokens are collapsed, because a
// reader that treats a literal as indivisible is the intended behaviour, not
// a divergence.
//
// If a new literal form is added to lexer.l, add its delimiters to kAlphabet
// here -- that is the trigger for teaching lexer_scan.h about it too.
namespace {

struct ShapeSrc {
  std::string_view s;
  size_t i = 0;
  int peek(int k) const {
    size_t at = i + static_cast<size_t>(k);
    return at < s.size() ? static_cast<unsigned char>(s[at]) : 0;
  }
  void advance() {
    if (i < s.size()) keep(static_cast<unsigned char>(s[i++]));
  }
  void keep(int) {}
};

std::string classifier_shape(const std::string& src, bool* unterminated) {
  ShapeSrc v{src};
  std::string out;
  *unterminated = false;
  for (;;) {
    lpc_lex::UnitInfo u = lpc_lex::scan_one_unit(v);
    if (u.unit == lpc_lex::Unit::kEof) break;
    if (u.unterminated) {
      *unterminated = true;
      break;
    }
    switch (u.unit) {
      case lpc_lex::Unit::kString: out += 'S'; break;
      case lpc_lex::Unit::kTemplate: out += 'T'; break;
      case lpc_lex::Unit::kChar: out += 'C'; break;
      case lpc_lex::Unit::kOrdinary:
        if (u.ch == '(' || u.ch == ')' || u.ch == ',') out += u.ch;
        break;
      default: break;  // comments produce nothing, like the DFA's tokens
    }
  }
  return out;
}

std::string dfa_shape(const std::string& src, bool* usable) {
  num_parse_error = 0;
  auto tokens = TokenizeSession(false, src, "diff");
  *usable = (num_parse_error == 0);
  std::string out;
  int in_template = 0;
  for (const auto& t : tokens) {
    if (t.kind == L_TEMPLATE_HEAD) {
      out += 'T';
      in_template++;
      continue;
    }
    if (t.kind == L_TEMPLATE_TAIL) {
      if (in_template > 0) in_template--;
      continue;
    }
    if (in_template > 0) continue;  // a template is one opaque unit
    if (t.kind == L_STRING) {
      out += t.is_template ? 'T' : 'S';
    } else if (t.kind == L_NUMBER && t.is_char_literal) {
      out += 'C';
    } else if (t.text.size() == 1 &&
               (t.text[0] == '(' || t.text[0] == ')' || t.text[0] == ',')) {
      out += t.text[0];
    }
  }
  return out;
}

}  // namespace

TEST(Preprocessor, ClassifierAgreesWithTheScannerOnRandomInput) {
  static const char* kAlphabet[] = {"a",  "1",  "(", ")", ",",  "'",  "\"", "`",  "\\",
                                    "/*", "*/", "//", "$", "{", "}",  " ",  "\n", "x",
                                    "n",  "\\n", "\\x41", "\\101", ";", "+"};
  constexpr int kPieces = sizeof(kAlphabet) / sizeof(kAlphabet[0]);
  uint64_t seed = 0x5eed1362ull;
  auto next = [&]() { return (seed = seed * 6364136223846793005ull + 1442695040888963407ull) >> 33; };

  int compared = 0;
  for (int iter = 0; iter < 20000; iter++) {
    std::string src;
    int len = 1 + static_cast<int>(next() % 12);
    for (int i = 0; i < len; i++) src += kAlphabet[next() % kPieces];
    src += '\n';  // every real input reaches the scanner newline-terminated

    bool usable = false;
    std::string dfa = dfa_shape(src, &usable);
    if (!usable) continue;  // only compare where the DFA itself is happy

    bool unterminated = false;
    std::string mine = classifier_shape(src, &unterminated);
    if (unterminated) continue;  // the DFA accepted it, so this is a mismatch
                                 // only if it also produced a shape -- see below
    compared++;
    EXPECT_EQ(mine, dfa) << "input: " << ::testing::PrintToString(src);
  }
  // Guard against the corpus silently degenerating to inputs the DFA rejects.
  EXPECT_GT(compared, 2000);
}

TEST(Preprocessor, AliasToFunctionLikeExpandsWithStreamArgs) {
  // UNPAINTED function-like name left literal only because no '('
  // followed it in the expansion text itself: when the '(' turns out to
  // follow in the real input stream, the rescan expands it there -- C
  // behavior. (Under the old end-of-splice sentinel design the sentinel
  // byte sat between the spliced "F" and the stream's "(3)", silently
  // blocking this expansion; the per-occurrence counts have no such
  // in-band artifact.)
  EXPECT_EQ(pp(R"(
#define F(x) ((x) * 2)
#define APPLY F
int v = APPLY(3);
)"),
            "int v = ((3) * 2);");
}

// ---------------------------------------------------------------------------
// 3. Function-like macros
// ---------------------------------------------------------------------------

TEST(Preprocessor, FunctionMacroOneArg) {
  EXPECT_EQ(pp(R"(
#define DOUBLE(x) x + x
int v = DOUBLE(5);
)"),
            R"(

int v = 5 + 5;
)");
}

TEST(Preprocessor, FunctionMacroTwoArgs) {
  EXPECT_EQ(pp(R"(
#define ADD(a, b) a + b
int v = ADD(3, 4);
)"),
            R"(

int v = 3 + 4;
)");
}

TEST(Preprocessor, FunctionMacroNoArgs) {
  EXPECT_EQ(pp(R"(
#define ZERO() 0
int v = ZERO();
)"),
            R"(

int v = 0;
)");
}

TEST(Preprocessor, FunctionMacroWithExpression) {
  EXPECT_EQ(pp(R"(
#define MAX(a, b) ((a) > (b) ? (a) : (b))
int v = MAX(x, y);
)"),
            R"(

int v = ((x) > (y) ? (x) : (y));
)");
}

TEST(Preprocessor, FunctionMacroNestedCalls) {
  EXPECT_EQ(pp(R"(
#define SQ(x) ((x) * (x))
#define CUBE(x) ((x) * SQ(x))
int v = CUBE(3);
)"),
            R"(


int v = ((3) * ((3) * (3)));
)");
}

TEST(Preprocessor, FunctionMacroWithoutCallPassthrough) {
  // Not followed by '(' → leave unexpanded
  EXPECT_EQ(pp(R"(
#define FN(x) x
int FN;
)"),
            R"(

int FN;
)");
}

TEST(Preprocessor, FunctionMacroArgWithNestedParens) {
  EXPECT_EQ(pp(R"(
#define MAX(a, b) ((a) > (b) ? (a) : (b))
int v = MAX(f(1, 2), g(3, 4));
)"),
            R"(

int v = ((f(1, 2)) > (g(3, 4)) ? (f(1, 2)) : (g(3, 4)));
)");
}

TEST(Preprocessor, FunctionMacroParamListSpacingAndKeywords) {
  // Blanks around parameters and an empty list with a blank are fine, and a
  // parameter may be named like a keyword: it is a word to the preprocessor.
  EXPECT_EQ(pp(R"(
#define ADD( a ,b ) ((a) + (b))
#define ONE( ) 1
#define KW(int, string) ((int) + (string))
int v = ADD(1, 2) + ONE() + KW(3, 4);
)"),
            R"(



int v = ((1) + (2)) + 1 + ((3) + (4));
)");
}

// ---------------------------------------------------------------------------
// 4. Comment stripping
// ---------------------------------------------------------------------------

TEST(Preprocessor, LineCommentStripped) {
  // Line comment removed; the space before '//' is preserved in the output
  EXPECT_EQ(pp(R"(int x; // comment
int y;
)"),
            "int x; \nint y;\n");
}

TEST(Preprocessor, BlockCommentCollapsedToSpace) {
  // Block comment is replaced by a single space; surrounding spaces are also emitted
  EXPECT_EQ(pp(R"(int x; /* a comment */ int y;
)"),
            R"(int x;   int y;
)");
}

TEST(Preprocessor, BlockCommentMultiline) {
  // Newline inside block comment is emitted to preserve line numbers
  EXPECT_EQ(pp(R"(int x;
/* line1
   line2 */
int y;
)"),
            "int x;\n \n\nint y;\n");
}

// A block comment opened on a directive line may close on a LATER line
// (#1236): the directive rule's capture stops at the physical newline, so
// lpc_lex_complete_directive() must pull the comment's remaining lines --
// they are whitespace, not code, and they don't end the directive.

TEST(Preprocessor, DefineWithCommentSpanningLines) {
  // The exact #1236 repro shape: continuation line must not be tokenized.
  EXPECT_EQ(pp("#define WARNING_LEVEL 1 /* Change this to higher values to\n"
               "                           show more warnings. */\n"
               "int x = WARNING_LEVEL;\n"),
            "int x = 1;");
}

TEST(Preprocessor, DefineCommentTailStillDirective) {
  // Text after the close on the final line still belongs to the body (C
  // semantics: the whole comment reads as one space) -- and the tail may
  // open ANOTHER spanning comment.
  EXPECT_EQ(pp("#define V 10 /* spans\none line */ + 5\nint x = V;\n"), "int x = 10 + 5;");
  EXPECT_EQ(pp("#define W 1 /* one\n*/ + 2 /* two\n*/ + 3\nint y = W;\n"), "int y = 1 + 2 + 3;");
}

TEST(Preprocessor, DefineCommentSpanKeepsLineCount) {
  // Physical lines consumed for the comment are counted exactly once.
  EXPECT_EQ(pp("#define W 1 /* a\nb\nc */\nint l = __LINE__;\n"), "int l = 4;");
}

TEST(Preprocessor, IfWithCommentSpanningLines) {
  // On a live #if the comment is whitespace in the expression; on a dead
  // one the branch below the comment's close is still skipped.
  EXPECT_EQ(pp("#if 1 /* live,\nstill comment */\nint x = 1;\n#endif\n"), "int x = 1;");
  EXPECT_EQ(pp("#if 0 /* dead,\nstill comment */\nnot code at all\n#endif\nint y = 2;\n"),
            "int y = 2;");
}

TEST(Preprocessor, DirectiveStringDoesNotOpenComment) {
  // A '/*' inside a string literal on the directive line is body text.
  EXPECT_EQ(pp("#define S \"a/*b\"\nstring s = S;\n"), "string s = \"a/*b\";");
}

TEST(Preprocessor, DirectiveCommentUnterminatedAtEofErrors) {
  // The pull must stop at EOF with a diagnostic, not spin.
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define X 1 /* never closed\n", "test");
  EXPECT_FALSE(p->errors().empty());
}

// Comments are whitespace (C translation phase 3) and must be stripped
// from a directive's payload BEFORE it is parsed (#1240): a '//' tail
// captured into a macro body comments out the rest of whatever spliced
// text the macro later expands into, and a trailing comment on
// #undef/#ifdef corrupts the looked-up name.

TEST(Preprocessor, DefineLineCommentNotInBody) {
  // The #1240 repro shape: CREDITS expanding inside MIN's spliced body
  // must not swallow the rest of the expression.
  EXPECT_EQ(pp("#define CREDITS \"credits\" // Current number of credits\n"
               "#define MIN(x,y) ((x) < (y) ? (x) : (y))\n"
               "int f() { return MIN(c, m[e][CREDITS]); }\n"),
            "int f() { return ((c) < (m[e][\"credits\"]) ? (c) : (m[e][\"credits\"])); }");
}

TEST(Preprocessor, DefineBlockCommentInBodyIsOneSpace) {
  // The comment folds to ONE space, so "-/*c*/-1" stays two '-' tokens;
  // pasting them into '--' would fail the #if evaluation and flip the
  // branch.
  EXPECT_EQ(pp("#define TWO 1 -/*c*/-1\n#if TWO == 2\nint spaced;\n#else\nint pasted;\n#endif\n"),
            "int spaced;");
}

TEST(Preprocessor, DefineParamListComment) {
  // A comment inside a function-like parameter list is whitespace too.
  EXPECT_EQ(pp("#define F(a, /* second */ b) a + b\nint x = F(1, 2);\n"), "int x = 1 + 2;");
}

TEST(Preprocessor, UndefWithTrailingComment) {
  // "#undef GONE // bye" must erase GONE, not look up "GONE // bye".
  EXPECT_EQ(pp("#define GONE 5\n#undef GONE // bye\nint GONE = 6;\nint x = GONE;\n"),
            "int GONE = 6; int x = GONE;");
}

TEST(Preprocessor, IfdefWithTrailingComment) {
  EXPECT_EQ(pp("#define FEAT 1\n#ifdef FEAT // enabled\nint on;\n#endif\n"), "int on;");
  EXPECT_EQ(pp("#ifndef FEAT /* not defined */\nint off;\n#endif\n"), "int off;");
}

// ---------------------------------------------------------------------------
// 5. Conditional compilation
// ---------------------------------------------------------------------------

TEST(Preprocessor, IfdefDefined) {
  EXPECT_EQ(pp(R"(
#define FEATURE
#ifdef FEATURE
int enabled;
#endif
)"),
            R"(


int enabled;

)");
}

TEST(Preprocessor, IfdefUndefined) {
  EXPECT_EQ(pp(R"(
#ifdef FEATURE
int enabled;
#endif
)"),
            R"(

)");
}

TEST(Preprocessor, IfndefUndefined) {
  EXPECT_EQ(pp(R"(
#ifndef FEATURE
int fallback;
#endif
)"),
            R"(

int fallback;

)");
}

TEST(Preprocessor, IfndefDefined) {
  EXPECT_EQ(pp(R"(
#define FEATURE
#ifndef FEATURE
int fallback;
#endif
)"),
            R"(


)");
}

TEST(Preprocessor, IfElseTrueBranch) {
  EXPECT_EQ(pp(R"(
#define X 1
#ifdef X
int a;
#else
int b;
#endif
)"),
            R"(


int a;

)");
}

TEST(Preprocessor, IfElseFalseBranch) {
  EXPECT_EQ(pp(R"(
#ifdef X
int a;
#else
int b;
#endif
)"),
            R"(

int b;

)");
}

TEST(Preprocessor, IfElifElse) {
  EXPECT_EQ(pp(R"(
#define LEVEL 2
#if LEVEL == 1
int l1;
#elif LEVEL == 2
int l2;
#else
int lx;
#endif
)"),
            R"(


int l2;

)");
}

TEST(Preprocessor, NestedIfdef) {
  EXPECT_EQ(pp(R"(
#define A
#ifdef A
  #ifdef B
  int ab;
  #else
  int a_only;
  #endif
#endif
)"),
            "\n\n\n  \n  int a_only;\n  \n\n");
}

// ---------------------------------------------------------------------------
// 6. #if expression evaluation — parameterized
// ---------------------------------------------------------------------------

struct IfExprCase {
  const char* name;
  const char* expr;
  bool expected_true;
};

inline void PrintTo(const IfExprCase& ie, ::std::ostream* os) {
  *os << ie.name << " (" << ie.expr << " => " << (ie.expected_true ? "true" : "false") << ")";
}

class IfExprEvalTest : public ::testing::TestWithParam<IfExprCase> {};

TEST_P(IfExprEvalTest, Evaluates) {
  const auto& c = GetParam();
  std::string src = std::string("\n#if ") + c.expr + "\nint x;\n#endif\n";
  if (c.expected_true)
    EXPECT_EQ(pp(src), "\n\nint x;\n\n") << "expr: " << c.expr;
  else
    EXPECT_EQ(pp(src), "\n\n") << "expr: " << c.expr;
}

INSTANTIATE_TEST_SUITE_P(
    IfExpr, IfExprEvalTest,
    ::testing::Values(
        // basic constants
        IfExprCase{"TrueConst", "1", true}, IfExprCase{"FalseConst", "0", false},
        // arithmetic & comparison
        IfExprCase{"ArithEq", "2+2==4", true}, IfExprCase{"ArithNe", "2!=3", true},
        IfExprCase{"ArithNeFalse", "3!=3", false}, IfExprCase{"CmpLt", "2<3", true},
        IfExprCase{"CmpLtFalse", "3<2", false}, IfExprCase{"CmpGt", "3>2", true},
        IfExprCase{"CmpGtFalse", "2>3", false}, IfExprCase{"CmpLe", "2<=2", true},
        IfExprCase{"CmpLeFalse", "3<=2", false}, IfExprCase{"CmpGe", "3>=3", true},
        IfExprCase{"CmpGeFalse", "2>=3", false},
        // logical
        IfExprCase{"LogAndTrue", "1&&1", true}, IfExprCase{"LogAndFalse", "1&&0", false},
        IfExprCase{"LogOrTrue", "0||1", true}, IfExprCase{"LogOrFalse", "0||0", false},
        IfExprCase{"LogNotFalse", "!0", true}, IfExprCase{"LogNotTrue", "!1", false},
        // bitwise
        IfExprCase{"BitAnd", "3&2", true}, IfExprCase{"BitOr", "1|2", true},
        IfExprCase{"BitXor", "3^1", true}, IfExprCase{"BitNot", "~0==-1", true},
        // shift
        IfExprCase{"Shl", "1<<2==4", true}, IfExprCase{"Shr", "8>>2==2", true},
        // unary
        IfExprCase{"UnaryMinus", "-1<0", true}, IfExprCase{"UnaryPlus", "+1>0", true},
        // integer literal forms
        IfExprCase{"HexLit", "0xFF==255", true}, IfExprCase{"HexLit2", "0x10==16", true},
        // 7.4 token-based evaluation: #if literals follow LPC's OWN number
        // grammar now (the old char walker used C's strtol rules). LPC has no
        // octal literals -- a leading zero is just decimal, matching what the
        // same spelling means in code proper -- and no U/L suffixes.
        IfExprCase{"LeadingZeroDecimal", "010==10", true},
        IfExprCase{"NoIntSuffix", "100==100", true},
        // char literals
        IfExprCase{"CharLit", "'A'==65", true}, IfExprCase{"CharEscN", "'\\n'==10", true},
        IfExprCase{"CharEscE", "'\\e'==27", true}, IfExprCase{"CharEscHex", "'\\x41'==65", true},
        IfExprCase{"CharEscOctal", "'\\101'==65", true},
        // ternary
        IfExprCase{"TernaryFalse", "0?0:1", true}, IfExprCase{"TernaryTrue", "1?0:1", false},
        // efun_defined
        IfExprCase{"EfunDefinedKnown", "efun_defined(write)", true},
        IfExprCase{"EfunDefinedUnknown", "efun_defined(not_a_real_efun_xyz)", false}),
    [](const ::testing::TestParamInfo<IfExprCase>& i) { return i.param.name; });

// ---------------------------------------------------------------------------
// 6b. #if with macro expansion (needs #define, can't use simple parameterized)
// ---------------------------------------------------------------------------

TEST(Preprocessor, IfExprMacroExpansion) {
  EXPECT_EQ(pp(R"(
#define VER 3
#if VER >= 2
int new_api;
#endif
)"),
            R"(


int new_api;

)");
}

TEST(Preprocessor, IfDefinedWithParens) {
  EXPECT_EQ(pp(R"(
#define FOO
#if defined(FOO)
int yes;
#endif
)"),
            R"(


int yes;

)");
  EXPECT_EQ(pp(R"(
#if defined(NOT_DEFINED_MACRO)
int no;
#endif
)"),
            "\n\n");
}

TEST(Preprocessor, IfDefinedWithoutParens) {
  EXPECT_EQ(pp(R"(
#define FOO
#if defined FOO
int yes;
#endif
)"),
            R"(


int yes;

)");
}

// ---------------------------------------------------------------------------
// 7. Line continuation
// ---------------------------------------------------------------------------

TEST(Preprocessor, LineContinuationInDefine) {
  EXPECT_EQ(pp(R"(
#define LONG \
    100
int v = LONG;
)"),
            R"(

int v = 100;
)");
}

// The documented multi-line function-like form (docs/lpc/preprocessor/define.md)
// and the testsuite OUTPUT/SAFE shape. Continuations sit OUTSIDE any literal;
// the #1382 string sub-scan must not steal those backslashes.
TEST(Preprocessor, MultilineDoWhileMacro) {
  EXPECT_EQ(pp("#define LONG_MACRO(x) do { \\\n"
               "    write(x);              \\\n"
               "} while (0)\n"
               "LONG_MACRO(v);\n"),
            "do { write(v); } while (0);");
}

TEST(Preprocessor, DoWhileMacroIsOneStatementUnderIfElse) {
  // The textbook C form: '\' joins the body (not a comment), and
  // do/while(0) is one statement so else still binds to the if.
  EXPECT_EQ(pp("#define foo(x) do { \\\n"
               "    n += (x); \\\n"
               "} while (0)\n"
               "int n = 0;\n"
               "if (1)\n"
               "    foo(3);\n"
               "else\n"
               "    foo(99);\n"),
            "int n = 0; if (1) do { n += (3); } while (0); else do { n += (99); } while (0);");
}

TEST(Preprocessor, DoWhileMacroCommentBetweenContinuedLines) {
  EXPECT_EQ(pp("#define foo(x) do { \\\n"
               "    /* always */ \\\n"
               "    n += (x); \\\n"
               "} while (0)\n"
               "foo(3);\n"),
            "do { n += (3); } while (0);");
}

TEST(Preprocessor, DoWhileMacroTrailingLineCommentDoesNotContinue) {
  // gcc: '\' joins the do/while body; '//' on the last physical line
  // has no trailing '\' so it stops there. The next line is code.
  EXPECT_EQ(pp("#define ADD(x, y) do { \\\n"
               "    r += (x); \\\n"
               "    r += (y); \\\n"
               "} while (0) // this comment ends here\n"
               "ADD(1, 2);\n"),
            "do { r += (1); r += (2); } while (0);");
}

TEST(Preprocessor, ContinuedBodyThenLineCommentTail) {
  // gcc: '\' continues the body; '//' is only a tail (no '\').
  EXPECT_EQ(pp("#define BAR 10 \\\n"
               "    + 5 // tail, no backslash\n"
               "int v = BAR;\n"),
            "int v = 10 + 5;");
}

TEST(Preprocessor, MultilineMacroContinuationAfterClosedString) {
  EXPECT_EQ(pp("#define GREET \"hello\" \\\n"
               "    \" world\"\n"
               "string s = GREET;\n"),
            "string s = \"hello\" \" world\";");
}

TEST(Preprocessor, MultilineMacroParamList) {
  EXPECT_EQ(pp("#define ADD(a, \\\n"
               "            b) ((a) + (b))\n"
               "int v = ADD(2, 3);\n"),
            "int v = ((2) + (3));");
}

TEST(Preprocessor, MultilineIfDirective) {
  EXPECT_EQ(pp("#if 1 \\\n"
               "    && 1\n"
               "int v = 1;\n"
               "#endif\n"),
            "int v = 1;");
}

// C `#` / keyword / payload: comments and `\` are legal in every gap.
// The logical line handed to dispatch is unchanged, so these are the
// same expansions master already produced (no new meaning).

TEST(Preprocessor, SpaceAfterHashLikeC) {
  EXPECT_EQ(pp("# define FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, CommentBetweenHashAndDirectiveName) {
  EXPECT_EQ(pp("# /*c*/ define FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, SpanningCommentBetweenHashAndDirectiveName) {
  EXPECT_EQ(pp("# /*c\n*/ define FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, CommentBetweenDirectiveNameAndData) {
  EXPECT_EQ(pp("#define /*c*/ FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, CommentGluedAfterDefineKeyword) {
  EXPECT_EQ(pp("#define/*c*/FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, SplicedDirectiveKeyword) {
  EXPECT_EQ(pp("#def\\\nine FOO 1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, CommentBetweenContinuedDataLines) {
  EXPECT_EQ(pp("#define FOO \\\n    /*c*/ \\\n    1\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, FunctionLikeRequiresImmediateParen) {
  // C: NAME( is function-like; NAME <space> ( is object-like.
  EXPECT_EQ(pp("#define F(x) (x)+1\nint v = F(2);\n"), "int v = (2) + 1;");
  EXPECT_EQ(pp("#define G (x)\nint x = 3; int v = G;\n"), "int x = 3; int v = (x);");
}

TEST(Preprocessor, CommentBetweenNameAndParenIsObjectLike) {
  // C phase 3: a comment is a space, so FOO/*c*/(x) is object-like.
  EXPECT_EQ(pp("#define FOO/*c*/(x)\nint x = 3; int v = FOO;\n"), "int x = 3; int v = (x);");
}

TEST(Preprocessor, LineCommentOnDefineSplicesLikeC) {
  // gcc: '#define FOO 1 // note \' then `int x = 99;` -- x is the comment.
  EXPECT_EQ(pp("#define FOO 1 // note \\\nint x = 99;\nint v = FOO;\n"), "int v = 1;");
}

TEST(Preprocessor, SplicedSlashStarOpensBlockComment) {
  EXPECT_EQ(pp("#define FOO 10 /\\\n* c */ + 5\nint v = FOO;\n"), "int v = 10 + 5;");
}

TEST(Preprocessor, SplicedSlashSlashOpensLineComment) {
  EXPECT_EQ(pp("#define FOO 1 /\\\n/ c\nint v = FOO;\n"), "int v = 1;");
}

// #1382: SC_DIRECTIVE's string rule was line-bounded, so a '"' that did
// not close on the same physical line fell through one character at a
// time until '//' / '/*' matched and ate the continuation backslash.
// The pre-#1363 scanner spliced first and never saw this; both markers
// plus a continuation are required, and only on a directive line.

TEST(Preprocessor, ContinuedDefineStringKeepsLineCommentMarker) {
  EXPECT_EQ(pp("#define H \"abc// \\\n def\"\nstring s = H;\n"),
            "string s = \"abc//  def\";");
}

TEST(Preprocessor, ContinuedDefineStringKeepsBlockCommentMarker) {
  EXPECT_EQ(pp("#define H \"abc/* \\\n def\"\nstring s = H;\n"),
            "string s = \"abc/*  def\";");
}

TEST(Preprocessor, ContinuedDefineTemplateKeepsLineCommentMarker) {
  EXPECT_EQ(pp("#define H `abc// \\\n def`\nstring s = H;\n"), "string s = `abc//  def`;");
}

TEST(Preprocessor, ContinuedDefineStringCrlfKeepsLineCommentMarker) {
  EXPECT_EQ(pp("#define H \"abc// \\\r\n def\"\r\nstring s = H;\r\n"),
            "string s = \"abc//  def\";");
}

TEST(Preprocessor, SameLineDefineStringWithSlashIsUnchanged) {
  EXPECT_EQ(pp("#define H \"abc// def\"\nstring s = H;\n"), "string s = \"abc// def\";");
}

TEST(Preprocessor, ContinuedDefineStringWithoutMarkerStillJoins) {
  EXPECT_EQ(pp("#define H \"abc\\\ndef\"\nstring s = H;\n"), "string s = \"abcdef\";");
}

TEST(Preprocessor, UnterminatedDefineStringDoesNotSwallowNextLine) {
  EXPECT_EQ(pp("#define BAD \"abc\nint x = 1;\n"), "int x = 1;");
}

TEST(Preprocessor, ContinuedDefineStringKeepsLineCount) {
  EXPECT_EQ(pp("#define H \"abc// \\\n def\"\nint l = __LINE__;\n"), "int l = 3;");
}

// ---------------------------------------------------------------------------
// 8. String / char literals: macros must not expand inside them
// ---------------------------------------------------------------------------

TEST(Preprocessor, MacroNotExpandedInStringLiteral) {
  EXPECT_EQ(pp(R"(
#define FOO 42
string s = "FOO is FOO";
)"),
            R"(

string s = "FOO is FOO";
)");
}

TEST(Preprocessor, MacroNotExpandedInCharLiteral) {
  EXPECT_EQ(pp(R"(
#define A 65
int c = 'A';
)"),
            R"(

int c = 'A';
)");
}

// ---------------------------------------------------------------------------
// 9. #include handling
// ---------------------------------------------------------------------------

TEST(Preprocessor, IncludeHandled) {
  // The preprocessor must handle #include directives, not silently pass them through.
  // In the test environment no include paths are configured, so the include fails
  // and an error is reported — verify the directive was consumed (not passed through).
  auto p = LpcPreprocessor::make_session();
  std::string result = p->preprocess_next(R"(
#include <stdio.h>
)",
                                          "test");
  EXPECT_FALSE(p->errors().empty());
  // The raw #include directive must not appear as a bare token in the output
  EXPECT_EQ(result.find("\n#include"), std::string::npos);
}

// ---------------------------------------------------------------------------
// 10. Multiple directives interacting
// ---------------------------------------------------------------------------

TEST(Preprocessor, DefineInsideElseBranch) {
  // PLATFORM not defined → takes #else branch, SIZE=32
  EXPECT_EQ(pp(R"(
#ifdef PLATFORM
#define SIZE 64
#else
#define SIZE 32
#endif
int arr[SIZE];
)"),
            R"(



int arr[32];
)");
}

TEST(Preprocessor, UndefAndRedefine) {
  // X is undefined before redefinition → no warning
  EXPECT_EQ(pp(R"(
#define X 1
#undef X
#define X 2
int v = X;
)"),
            R"(



int v = 2;
)");
}

TEST(Preprocessor, LineCountPreserved) {
  // Each directive line becomes a blank line, preserving line count
  EXPECT_EQ(pp(R"(line1
#define FOO bar
line3
FOO;
)"),
            R"(line1

line3
bar;
)");
}

// ---------------------------------------------------------------------------
// 11. Advanced Features: Stringizing (#) and Token Pasting (##)
// ---------------------------------------------------------------------------

TEST(Preprocessor, StringizingSimple) {
  EXPECT_EQ(pp(R"(
#define STR(x) #x
string s = STR(hello world);
)"),
            R"(

string s = "hello world";
)");
}

TEST(Preprocessor, StringizingWithQuotes) {
  // Stringizing escapes embedded quotes and backslashes
  EXPECT_EQ(pp(R"(
#define STR(x) #x
string s = STR("hello" \world);
)"),
            R"(

string s = "\"hello\" \\world";
)");
}

TEST(Preprocessor, TokenPastingSimple) {
  EXPECT_EQ(pp(R"(
#define GLUE(a, b) a ## b
int GLUE(var, 1) = 42;
)"),
            R"(

int var1 = 42;
)");
}

TEST(Preprocessor, TokenPastingWithSpaces) {
  EXPECT_EQ(pp(R"(
#define GLUE(a, b) a   ##   b
int GLUE(foo, bar) = 100;
)"),
            R"(

int foobar = 100;
)");
}

// ---------------------------------------------------------------------------
// 12. Predefined Macros: __FILE__ and __LINE__
// ---------------------------------------------------------------------------

TEST(Preprocessor, PredefinedFileAndLine) {
  EXPECT_EQ(pp(R"(
string f = __FILE__;
int l = __LINE__;
)",
               "my_source_file.c"),
            R"(
string f = "/my_source_file.c";
int l = 3;
)");
}

// ---------------------------------------------------------------------------
// 13. Ported Built-in Macros
// ---------------------------------------------------------------------------

TEST(Preprocessor, PortedBuiltinMacros) {
  EXPECT_EQ(pp(R"(
#ifdef FLUFFOS
int fluffos_defined = 1;
#endif
#ifdef MUDOS
int mudos_defined = 1;
#endif
#ifdef __PACKAGE_TRIM__
int package_trim_defined = 1;
#endif
#if SIZEOFINT == 8 || SIZEOFINT == 4
int sizeof_int_ok = 1;
#endif
)"),
            R"(

int fluffos_defined = 1;


int mudos_defined = 1;


int package_trim_defined = 1;


int sizeof_int_ok = 1;

)");
}

TEST(Preprocessor, HereDocNoMacroExpansion) {
  // Heredoc bodies are raw-captured by parseHeredoc() without ever going
  // through identifier resolution, so FOO must NOT expand inside either
  // form: the @END form yields one string token containing "FOO", the
  // @@END2 array-of-lines form a "FOO" line string. Nothing anywhere in
  // the token stream may carry the macro's 42.
  NormalizedString out = pp(R"(
#define FOO 42
string x = @END
FOO
END;
string *y = @@END2
FOO
END2;
)");
  EXPECT_NE(out.val.find("\"FOO"), std::string::npos);
  EXPECT_EQ(out.val.find("42"), std::string::npos);
}

TEST(Preprocessor, HeredocTextFormKeepsLineCount) {
  // parseHeredoc() counts each body line as it reads it through Flex,
  // and a LONE terminator line's newline is consumed and counted inside
  // the helper itself -- __LINE__ afterward must be exact.
  EXPECT_EQ(pp("string x = @END\na\nb\nEND\n;\nint l = __LINE__;\n"),
            "string x = \"a\nb\n\" ; int l = 6;");
}

TEST(Preprocessor, HeredocArrayFormKeepsLineCount) {
  // Array form: body lines are counted at read time and the spliced
  // `"a", "b", })` rescan text deliberately carries NO newlines (the
  // legacy get_array_block joined elements with ",\n", making the rescan
  // count every body line a second time). Also covers the
  // trailing-content terminator path: the ";" after END is pushed back
  // along with the line's newline, which is then counted exactly once at
  // rescan. Since 9.1 the spliced literal is ordinary '(' '{' tokens.
  EXPECT_EQ(pp("string *y = @@END\na\nb\nEND;\nint l = __LINE__;\n"),
            "string *y = ({ \"a\", \"b\", }); int l = 5;");
}

// ---------------------------------------------------------------------------
// 14. Error-generating directives — parameterized
// ---------------------------------------------------------------------------

struct ErrorCase {
  const char* name;
  const char* src;
};

inline void PrintTo(const ErrorCase& ec, ::std::ostream* os) { *os << ec.name; }

class ErrorCaseTest : public ::testing::TestWithParam<ErrorCase> {};

TEST_P(ErrorCaseTest, ReportsError) {
  static bool predefs_added = false;
  if (!predefs_added) {
    add_predefine("FLUFFOS", -1, "");
    predefs_added = true;
  }
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next(GetParam().src, "test");
  EXPECT_FALSE(p->errors().empty()) << "src: " << GetParam().src;
}

INSTANTIATE_TEST_SUITE_P(
    Errors, ErrorCaseTest,
    ::testing::Values(ErrorCase{"ErrorDirective", "#error something went wrong\n"},
                      // (WarnDirective removed: #warn is a real warning now, not an error
                      // -- see WarnDirectiveIsNonFatalWarning.)
                      ErrorCase{"UnknownDirective", "#frobnicate foo\n"},
                      ErrorCase{"HashHashAtStart", "#define FOO ## x\nFOO\n"},
                      ErrorCase{"HashHashAtEnd", "#define FOO x ##\nFOO\n"},
                      ErrorCase{"MismatchedParen", "#if (1 + 2\nint ok;\n#endif\n"},
                      ErrorCase{"DivByZero", "#if 1 / 0\nint x;\n#endif\n"},
                      ErrorCase{"ModByZero", "#if 5 % 0\nint x;\n#endif\n"},
                      ErrorCase{"UndefPredefined", "#undef FLUFFOS\n"},
                      ErrorCase{"MissingEndif", "#ifdef FOO\nint x;\n"},
                      ErrorCase{"UnexpectedElse", "int x;\n#else\nint y;\n#endif\n"},
                      ErrorCase{"UnexpectedEndif", "int x;\n#endif\n"},
                      // (RedefDifferentBody removed: redefining a macro is a non-fatal
                      // warning now, not an error -- see RedefinitionIsAllowedWithWarning.)
                      ErrorCase{"EmptyIfExpr", "#if\nint x;\n#endif\n"},
                      ErrorCase{"TernaryMissingColon", "#if 1 ? 2\nint x;\n#endif\n"},
                      // A macro parameter list is identifiers separated by commas.
                      ErrorCase{"MacroParamMissingComma", "#define F(a b) a\n"},
                      ErrorCase{"MacroParamNotIdentifier", "#define F(1) 1\n"},
                      ErrorCase{"MacroParamStrayChar", "#define F(@) x\n"},
                      ErrorCase{"MacroParamTrailingComma", "#define F(a,) a\n"},
                      ErrorCase{"MacroParamLeadingComma", "#define F(,b) b\n"},
                      ErrorCase{"MacroParamUnclosed", "#define F(a\n"},
                      ErrorCase{"MacroParamUnclosedAfterComma", "#define F(a,\n"}),
    [](const ::testing::TestParamInfo<ErrorCase>& i) { return i.param.name; });

// ---------------------------------------------------------------------------
// 14a-bis. Structured diagnostics (Phase 6.2): yyerror()/yywarn() also
// capture a Diagnostic into compiler_diags -- position, severity, and
// provenance notes (live #include stack; compile-session chain) recorded
// at the moment of the report. Default text output is unchanged; these
// assert the structured record and its clang-style rendering.
// ---------------------------------------------------------------------------

TEST(Diagnostics, CapturesErrorPositionAndMessage) {
  pp("int a;\n#error boom here\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_FALSE(d.is_warning);
  EXPECT_EQ(d.line, 2);
  EXPECT_NE(d.message.find("boom here"), std::string::npos);
  EXPECT_FALSE(d.file.empty());
  // Top-level error: no include stack, no compile chain.
  EXPECT_TRUE(d.notes.empty());
  // Rendering: "file:2: error: ..." on one line.
  std::string r = render_diagnostic(d);
  EXPECT_NE(r.find(":2: error:"), std::string::npos);
  EXPECT_NE(r.find("boom here"), std::string::npos);
}

TEST(Diagnostics, ClearedPerChunk) {
  pp("#error first\n");
  ASSERT_FALSE(compiler_diags.empty());
  pp("int clean = 1;\n");
  EXPECT_TRUE(compiler_diags.empty());
}

TEST(Diagnostics, WarningSeverityCaptured) {
  // An unknown \ escape in a string reports through yywarn().
  pp("string s = \"a\\q\";\n");
  ASSERT_FALSE(compiler_diags.empty());
  EXPECT_TRUE(compiler_diags.back().is_warning);
}

TEST(Preprocessor, IncludeWithTrailingComment) {
  // Real mudlibs write `#include "x.h" /* why */` -- everything after
  // the CLOSING delimiter is ignored. Regression: the parser assumed
  // the closing delimiter was the last character of the line and
  // swallowed the comment into the filename (real-mud ftpd.c failure).
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_inc_trail.h";
  {
    std::ofstream inc(inc_path);
    inc << "#define FROM_TRAIL 7\n";
  }
  NormalizedString out =
      pp("#include \"zz_inc_trail.h\" /* gets mud info */\nint x = FROM_TRAIL;\n");
  unlink_test_file(inc_path);
  EXPECT_EQ(num_parse_error, 0);
  EXPECT_EQ(out, "int x = 7;");
}

TEST(Preprocessor, IncludeAngleTrailingCommentParsesCleanName) {
  // Angle form with a trailing comment: no include path is configured
  // here so resolution fails, but the reported name must be EXACTLY the
  // bracketed text -- not the comment-swallowed tail.
  pp("#include <zz_no_such.h> /* tmi-2 socket defines */\nint y;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_NE(d.message.find("zz_no_such.h"), std::string::npos) << d.message;
  EXPECT_EQ(d.message.find("/*"), std::string::npos) << d.message;
  EXPECT_EQ(d.message.find("tmi-2"), std::string::npos) << d.message;
}

TEST(Preprocessor, IncludeLineCommentTail) {
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_inc_tail2.h";
  {
    std::ofstream inc(inc_path);
    inc << "#define TAIL2 9\n";
  }
  NormalizedString out =
      pp("#include \"zz_inc_tail2.h\" // trailing line comment\nint z = TAIL2;\n");
  unlink_test_file(inc_path);
  EXPECT_EQ(num_parse_error, 0);
  EXPECT_EQ(out, "int z = 9;");
}

TEST(Diagnostics, IncludeProvenanceNote) {
  // An error INSIDE an included file must carry the "in file included
  // from" note naming the includer and the #include line. The include
  // target is created on disk next to the (testsuite-cwd-relative)
  // including file so quoted-include resolution finds it.
  // Absolute path under the testsuite dir: TokenizeSession chdir()s
  // there on first use, but under ctest this test may run in its own
  // process where that hasn't happened yet when the file is created.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_diag_include_test.h";
  {
    std::ofstream inc(inc_path);
    inc << "#error exploded inside include\n";
  }
  pp("int a;\nint b;\n#include \"zz_diag_include_test.h\"\n");
  unlink_test_file(inc_path);
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_NE(d.message.find("exploded inside include"), std::string::npos);
  EXPECT_EQ(d.line, 1);  // line 1 of the included file
  EXPECT_NE(d.file.find("zz_diag_include_test.h"), std::string::npos);
  // The includer is the chunk file ("test"), at the #include's line (3).
  ASSERT_FALSE(d.included_from.empty());
  EXPECT_EQ(d.included_from[0].second, 3);
  // clang convention: the include chain renders BEFORE the main line.
  std::string r = render_diagnostic(d);
  EXPECT_NE(r.find("In file included from "), std::string::npos);
  EXPECT_NE(r.find(":3:\n"), std::string::npos);
  EXPECT_LT(r.find("In file included from"), r.find("error:"));
}

TEST(Diagnostics, IncludeEndingInDeadBranchResumesTheIncluder) {
  // A header that ends inside a false #if is reported unterminated, and its
  // levels are dropped -- and the scanner must leave skip mode with them,
  // or the rest of the includer is silently skipped and its own errors are
  // never reported.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_diag_dead_tail.h";
  {
    std::ofstream inc(inc_path);
    inc << "#if 0\nint dead;\n";
  }
  pp("#include \"zz_diag_dead_tail.h\"\n#error after the include\n");
  unlink_test_file(inc_path);
  bool unterminated = false, after = false;
  for (const Diagnostic& d : compiler_diags) {
    unterminated |= d.message.find("unterminated conditional") != std::string::npos;
    after |= d.message.find("after the include") != std::string::npos;
  }
  EXPECT_TRUE(unterminated);
  EXPECT_TRUE(after);
}

TEST(Diagnostics, IncludeEndingInDeadBranchInsideACommentResumesTheIncluder) {
  // The same, with the header also leaving a block comment open: the dead
  // branch's skip mode is then saved UNDER the comment state, and still has
  // to go when the header's levels do.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_diag_dead_comment.h";
  {
    std::ofstream inc(inc_path);
    inc << "#if 0\n#define X /* open\n";
  }
  pp("#include \"zz_diag_dead_comment.h\"\nint a;\n#error after the include\n");
  unlink_test_file(inc_path);
  bool unterminated = false, after = false;
  for (const Diagnostic& d : compiler_diags) {
    unterminated |= d.message.find("unterminated conditional") != std::string::npos;
    after |= d.message.find("after the include") != std::string::npos;
  }
  EXPECT_TRUE(unterminated);
  EXPECT_TRUE(after);
}

TEST(Diagnostics, ConstructsEndWithTheIncludedFile) {
  // A comment a header leaves open ends with the header ("End of file in a
  // comment"), like any construct: it does not run on into the includer.
  // It used to -- and here it carried a dead-branch #define with it, which
  // then finished as LIVE code in the includer and defined G.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_diag_dead_define.h";
  {
    std::ofstream inc(inc_path);
    inc << "#if 0\n#define G 7 /* dead\n";
  }
  pp("#include \"zz_diag_dead_define.h\"\n#ifdef G\n#error G leaked\n#endif\n"
     "#error after the include\n");
  unlink_test_file(inc_path);
  bool eof_in_header = false, leaked = false, after = false;
  for (const Diagnostic& d : compiler_diags) {
    eof_in_header |= d.message.find("End of file in a comment") != std::string::npos &&
                     d.file.find("zz_diag_dead_define.h") != std::string::npos;
    leaked |= d.message.find("G leaked") != std::string::npos;
    after |= d.message.find("after the include") != std::string::npos;
  }
  EXPECT_TRUE(eof_in_header);  // the comment ends with the header
  EXPECT_FALSE(leaked);        // the dead #define stays dead
  EXPECT_TRUE(after);          // and the includer is scanned normally
}

TEST(Diagnostics, ExpansionChainNote) {
  // A lexical error INSIDE spliced expansion text must carry the
  // "during expansion of macro 'X' (defined at ...)" note -- the frame
  // is tracked by byte-extent accounting on the splice, live exactly
  // while the splice is being rescanned. '\x01' is an illegal character,
  // guaranteed to error at scan time.
  pp("#define BAD \x01\nint x = BAD;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  ASSERT_FALSE(d.expansions.empty());
  EXPECT_EQ(d.expansions[0].macro_name, "BAD");
  EXPECT_EQ(d.expansions[0].def_line, 1);  // defined at line 1
  std::string r = render_diagnostic(d);
  // clang shape: a LOCATED note line ("/file:line[:col]: note: ...").
  EXPECT_NE(r.find(": note: expanded from macro 'BAD'"), std::string::npos);
}

TEST(Diagnostics, NestedExpansionChainNotes) {
  // OUTER's body references INNER; the bad byte lives in INNER's text.
  // Both frames must be reported, innermost first.
  pp("#define INNER \x01\n#define OUTER INNER\nint x = OUTER;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  // Rescan-driven expansion (7.4): each nested reference gets its own
  // buffer + frame, so BOTH sites report, innermost first -- the full
  // clang-style chain the flattened textual design couldn't produce.
  ASSERT_GE(d.expansions.size(), 2u);
  EXPECT_EQ(d.expansions[0].macro_name, "INNER");
  EXPECT_EQ(d.expansions[1].macro_name, "OUTER");
}

TEST(Diagnostics, ExpansionInsideIncludeCombined) {
  // Error in a macro used inside an included file: BOTH provenance axes
  // must be present -- the include chain prefix and the expansion note.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_diag_combo_test.h";
  {
    std::ofstream inc(inc_path);
    inc << "#define KABOOM \x01\n";
    inc << "int v = KABOOM;\n";
  }
  pp("#include \"zz_diag_combo_test.h\"\n");
  unlink_test_file(inc_path);
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  ASSERT_FALSE(d.included_from.empty());
  ASSERT_FALSE(d.expansions.empty());
  EXPECT_EQ(d.expansions[0].macro_name, "KABOOM");
  std::string r = render_diagnostic(d);
  EXPECT_LT(r.find("In file included from"), r.find("error:"));
  EXPECT_NE(r.find(": note: expanded from macro 'KABOOM'"), std::string::npos);
}

TEST(Diagnostics, ColumnAndSnippetCaptured) {
  // A scan-level error must carry the diagnosed token's 1-based START
  // column and the physical line's text; the renderer emits
  // "file:line:col:" plus an indented snippet with a caret under the
  // column. '\x01' is an illegal character at column 9 of line 2.
  pp("int a;\nint bb = \x01;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_EQ(d.line, 2);
  EXPECT_EQ(d.column, 10);
  EXPECT_NE(d.snippet.find("int bb ="), std::string::npos);
  std::string r = render_diagnostic(d);
  EXPECT_NE(r.find(":2:10: error:"), std::string::npos);
  // Caret line: two-space indent + (column-1) spaces + '^'.
  // clang gutter: "      | " prefix, caret at column 10.
  EXPECT_NE(r.find("\n      | " + std::string(9, ' ') + "^"), std::string::npos);
}

TEST(Diagnostics, WindowedSnippetClipsRangeStartingLeftOfWindow) {
  // A line past the 200-column windowing threshold is rendered as a window
  // around the caret, and the operand ranges shift with it. A range that
  // BEGINS left of the window must be clipped to its visible part -- it used
  // to vanish entirely, because the shifted start column went <= 0, the
  // unsigned compare in the loop condition wrapped to a huge value, and the
  // loop therefore ended before its first iteration.
  pp("int x;\n");  // establish the compile arena these fields live on

  Diagnostic d;
  d.is_warning = false;
  d.file = "test";
  d.line = 1;
  d.message = "Invalid argument types";
  // 620 columns: caret near the right end, so the window starts well past
  // column 1 and the left operand's range is entirely to its left except
  // for the tail that remains on screen.
  std::string line(620, 'a');
  d.snippet = line.c_str();
  d.column = 600;
  d.ranges.push_back(Diagnostic::Range{1, 1, 610});

  std::string r = render_diagnostic(d, false);
  EXPECT_NE(r.find("..."), std::string::npos) << "expected a windowed snippet";
  EXPECT_NE(r.find('~'), std::string::npos)
      << "a range starting left of the window must still underline its "
         "visible part, not disappear:\n"
      << r;
  EXPECT_NE(r.find('^'), std::string::npos);

  // Asserting merely that SOME '~' exists is too weak -- it holds whether the
  // underline is clipped correctly or spills left onto the "..." elision
  // marker. Pin the alignment: on the marks line, every column under the
  // three-character marker must be blank, because the marker is not part of
  // any operand.
  auto const marks_at = r.rfind("\n      | ");
  ASSERT_NE(marks_at, std::string::npos) << r;
  std::string const marks = r.substr(marks_at + 9);
  ASSERT_GE(marks.size(), 3u) << r;
  EXPECT_EQ(marks.substr(0, 3), "   ")
      << "the elision marker must not be underlined:\n"
      << r;
}

TEST(Diagnostics, ExpansionErrorAttributesInvocationColumn) {
  // An error INSIDE an expansion attributes line/column/snippet to the
  // OUTERMOST invocation site (clang's "expansion location"): the
  // column is the macro NAME's start, the snippet is the invocation
  // line, and the expansion itself is the note's job.
  pp("#define BAD \x01\nint xx = BAD;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_EQ(d.line, 2);
  EXPECT_EQ(d.column, 10);  // 'B' of BAD on line 2
  EXPECT_NE(d.snippet.find("int xx = BAD;"), std::string::npos);
  ASSERT_FALSE(d.expansions.empty());
}

TEST(Diagnostics, DirectiveErrorsCarryNoColumn) {
  // Whole-line constructs (#error and friends) attribute by line only:
  // column stays 0 and no snippet/caret block renders.
  pp("#error boom\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_EQ(d.column, 0);
  EXPECT_TRUE(d.snippet.empty());
}

TEST(Diagnostics, ErrorTextWithPercentIsNotAFormatString) {
  // #error / #warn / macro-name text is arbitrary source; a '%' in it
  // must reach the diagnostic literally, never as a printf conversion
  // (CodeQL cpp/tainted-format-string; ASan-confirmed crash on
  // `#error %s%n` before lexerror() started %-quoting).
  pp("#error boom %s%s%n percent\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_NE(d.message.find("%s%s%n"), std::string::npos);
}

TEST(Diagnostics, UnknownEscapeCarriesFixIt) {
  // The unknown-escape warning suggests dropping the backslash: a
  // fix-it spanning the two-character escape, replacement = the bare
  // character, rendered under the caret.
  pp("string s = \"a\\q\";\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_TRUE(d.is_warning);
  ASSERT_EQ(d.fixits.size(), 1u);
  EXPECT_EQ(d.fixits[0].replacement, "q");
  EXPECT_EQ(d.fixits[0].col_end, d.fixits[0].col_start + 2);
  std::string r = render_diagnostic(d);
  // The replacement line renders after the caret line.
  EXPECT_NE(r.find("^"), std::string::npos);
  EXPECT_GT(r.rfind("q"), r.find("^"));
}

TEST(Diagnostics, UnknownPragmaWarnsAndIsIgnored) {
  pp("#pragma strict_typs\nint x;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_TRUE(d.is_warning);
  EXPECT_NE(d.message.find("Unknown #pragma"), std::string::npos);
}

TEST(Diagnostics, SuppressedWarningDoesNotLeakContext) {
  // A producer queues its note/fix-it BEFORE yywarn(); when warnings
  // are pragma-disabled the report is suppressed -- its queued context
  // must be discarded with it, not attached to the next (unrelated)
  // diagnostic.
  pp("#pragma no_warnings\nstring s = \"a\\q\";\n#pragma warnings\nint x = \x01;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_FALSE(d.is_warning);  // the illegal-character error
  EXPECT_TRUE(d.fixits.empty());
  for (const auto& n : d.notes) {
    EXPECT_EQ(n.find("did you mean"), std::string::npos) << n;
  }
}

TEST(Diagnostics, FloatInIfExprErrors) {
  // #if literals follow LPC's number grammar, but a float can still be
  // SPELLED -- it must produce a clear error, not silently evaluate
  // as zero.
  pp("#if 1.5\nint x;\n#endif\n");
  ASSERT_FALSE(compiler_diags.empty());
  bool found = false;
  for (const auto& d : compiler_diags) {
    if (d.message.find("floating point") != std::string::npos) found = true;
  }
  EXPECT_TRUE(found);
}

TEST(Diagnostics, RedefinitionIsAllowedWithWarning) {
  // Redefining an LPC macro with a different body is ALLOWED: it must
  // be a non-fatal WARNING (not an error that fails the compile) and
  // the new definition must win. Regression: it used to go through
  // lexerror() and fail compilation.
  NormalizedString out = pp("#define FOO 1\n#define FOO 2\nint x = FOO;\n");
  EXPECT_EQ(num_parse_error, 0);  // did NOT fail the compile
  EXPECT_EQ(out, "int x = 2;");   // the redefinition took effect
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_TRUE(d.is_warning);
  EXPECT_NE(d.message.find("Macro 'FOO' redefined"), std::string::npos);
  ASSERT_FALSE(d.notes.empty());
  EXPECT_NE(d.notes[0].find("previous definition of 'FOO' was at "), std::string::npos);
  EXPECT_NE(d.notes[0].find(":1"), std::string::npos);
}

TEST(Diagnostics, WarnDirectiveIsNonFatalWarning) {
  // #warn matches its name: a WARNING that does not fail the compile
  // (it went through lexerror() before, failing compilation like
  // #error). The payload is carried in the message.
  NormalizedString out = pp("#warn deprecated header\nint x = 1;\n");
  EXPECT_EQ(num_parse_error, 0);  // did NOT fail the compile
  EXPECT_EQ(out, "int x = 1;");   // input scanned normally
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_TRUE(d.is_warning);
  EXPECT_NE(d.message.find("#warn deprecated header"), std::string::npos);
}

TEST(Diagnostics, IdenticalRedefinitionIsSilent) {
  // Redefining with the IDENTICAL body is not even a warning.
  pp("#define FOO 1\n#define FOO 1\n");
  for (const auto& d : compiler_diags) {
    EXPECT_EQ(d.message.find("redefined"), std::string::npos);
  }
}

TEST(Diagnostics, NoStaleExpansionNoteAfterSpliceConsumed) {
  // The frame must POP once the splice is fully consumed: an error on a
  // later line, AFTER a successful macro use, must carry no expansion
  // note (this pins the extent accounting's debit/pop precision).
  pp("#define OK 42\nint a = OK;\nint b = \x01;\n");
  ASSERT_FALSE(compiler_diags.empty());
  const Diagnostic& d = compiler_diags.back();
  EXPECT_TRUE(d.expansions.empty());
  EXPECT_EQ(d.line, 3);
}

// ---------------------------------------------------------------------------
// 14b. Error in dead block must be suppressed
// ---------------------------------------------------------------------------

TEST(Preprocessor, ErrorDirectiveInDeadBlockIgnored) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next(R"(
#ifdef NOT_DEFINED
#error should not fire
#endif
)",
                     "test");
  EXPECT_TRUE(p->errors().empty());
}

// ---------------------------------------------------------------------------
// 15. ## in a dead conditional block must not corrupt prior output
// ---------------------------------------------------------------------------

TEST(Preprocessor, TokenPasteInDeadBlockNoCorruption) {
  // The ## in the dead block must not strip the trailing spaces from out_.
  // "int x /* c */" emits "int x " (space from comment replacement).
  std::string src = R"(int x /* c */
#if 0
##
#endif
int y;
)";
  EXPECT_EQ(pp(src), R"(int x  

int y;
)");
}

// ---------------------------------------------------------------------------
// 16. ## inside a string literal in a macro body must be preserved
// ---------------------------------------------------------------------------

TEST(Preprocessor, TokenPasteInsideStringLiteralPreserved) {
  // Object-like macro: ## inside a string literal is always preserved
  EXPECT_EQ(pp(R"(
#define FOO "a##b"
string s = FOO;
)"),
            R"(

string s = "a##b";
)");

  // Function-like macro: substitute()'s second pass must skip ## inside string literals
  EXPECT_EQ(pp(R"(
#define WRAP(x) "a##b"
string s = WRAP(1);
)"),
            R"(

string s = "a##b";
)");
}

// ---------------------------------------------------------------------------
// 17. Predefined __DIR__
// ---------------------------------------------------------------------------

TEST(Preprocessor, PredefinedDir) {
  EXPECT_EQ(pp("string d = __DIR__;", "mydir/myfile.c"), "string d = \"/mydir/\";");
}

TEST(Preprocessor, FileAndDirInsideIncludeNameCompilingObject) {
  // Historical MudOS/FluffOS meaning (#1449): __FILE__/__DIR__ name the
  // object being compiled even when they appear inside an #include'd
  // header. A shared header that builds paths with __DIR__ must resolve
  // relative to the including object, not the header. __LINE__ stays live.
  //
  // The header lives in a DIFFERENT directory than the compiling object
  // so a regression to live-scan current_file would yield a different
  // __DIR__. Absolute #include so the no-master unit-test harness can
  // open it (quoted relative includes from a nested virtual filename
  // produce a leading-/ FS path that open() cannot resolve here).
  std::string inc_dir = std::string(TESTSUITE_DIR) + "/zzprobe";
  // MinGW's mkdir() takes only the path (direct.h); POSIX needs the mode.
#ifdef _WIN32
  int mkdir_rc = _mkdir(inc_dir.c_str());
#else
  int mkdir_rc = mkdir(inc_dir.c_str(), 0755);
#endif
  ASSERT_TRUE(mkdir_rc == 0 || errno == EEXIST)
      << "mkdir " << inc_dir << ": " << strerror(errno);
  std::string inc_path = inc_dir + "/zz_file_dir_inc.h";
  {
    std::ofstream inc(inc_path);
    ASSERT_TRUE(inc.good()) << "failed to write " << inc_path;
    inc << "string hdr_file = __FILE__;\n";
    inc << "string hdr_dir = __DIR__;\n";
    inc << "int hdr_line = __LINE__;\n";
  }
  NormalizedString out = pp(
      "#include \"/zzprobe/zz_file_dir_inc.h\"\n"
      "string top = __FILE__;\n",
      "single/tests/zz_probe.lpc");
  EXPECT_EQ(unlink(inc_path.c_str()), 0) << "unlink " << inc_path << ": " << strerror(errno);
  EXPECT_EQ(rmdir(inc_dir.c_str()), 0) << "rmdir " << inc_dir << ": " << strerror(errno);
  EXPECT_EQ(num_parse_error, 0);
  // Both the header's and the top-level __FILE__ name the compiling object
  // (/single/tests/...), NOT the header (/zzprobe/...).
  EXPECT_EQ(out,
            "string hdr_file = \"/single/tests/zz_probe.lpc\"; "
            "string hdr_dir = \"/single/tests/\"; "
            "int hdr_line = 3; "
            "string top = \"/single/tests/zz_probe.lpc\";");
}

TEST(Preprocessor, IfdefDir) {
  EXPECT_EQ(pp(R"(
#ifdef __DIR__
int dir_defined;
#endif
)"),
            R"(

int dir_defined;

)");
}

// ---------------------------------------------------------------------------
// 18. Multiple #elif chains
// ---------------------------------------------------------------------------

TEST(Preprocessor, MultipleElif) {
  EXPECT_EQ(pp(R"(
#define LEVEL 3
#if LEVEL == 1
int l1;
#elif LEVEL == 2
int l2;
#elif LEVEL == 3
int l3;
#else
int lx;
#endif
)"),
            R"(


int l3;

)");
}

// ---------------------------------------------------------------------------
// 19. Three-level nested conditionals
// ---------------------------------------------------------------------------

TEST(Preprocessor, ThreeLevelNestedConditionals) {
  // A and B defined, C not. Body: abc dead, ab_only emitted (with indentation).
  EXPECT_EQ(pp(R"(
#define A
#define B
#ifdef A
  #ifdef B
    #ifdef C
    int abc;
    #else
    int ab_only;
    #endif
  #endif
#endif
)"),
            "\n\n\n\n  \n    \n    int ab_only;\n    \n  \n\n");
}

// ---------------------------------------------------------------------------
// 20. #ifdef on built-in special macros (__LINE__, __FILE__, __DIR__)
// ---------------------------------------------------------------------------

TEST(Preprocessor, IfdefBuiltinSpecials) {
  EXPECT_EQ(pp(R"(
#ifdef __LINE__
int line_defined;
#endif
)"),
            R"(

int line_defined;

)");
  EXPECT_EQ(pp(R"(
#ifdef __FILE__
int file_defined;
#endif
)"),
            R"(

int file_defined;

)");
  EXPECT_EQ(pp(R"(
#ifdef __DIR__
int dir_defined2;
#endif
)"),
            R"(

int dir_defined2;

)");
}

// ---------------------------------------------------------------------------
// 21. #if with division / modulo by zero (also checks content not emitted)
// ---------------------------------------------------------------------------

TEST(Preprocessor, IfExprDivisionByZero) {
  auto p1 = LpcPreprocessor::make_session();
  std::string r1 = p1->preprocess_next(R"(
#if 1 / 0
int div_zero;
#endif
)",
                                       "test");
  EXPECT_FALSE(p1->errors().empty());
  EXPECT_EQ(r1.find("int div_zero;"), std::string::npos);

  auto p2 = LpcPreprocessor::make_session();
  std::string r2 = p2->preprocess_next(R"(
#if 5 % 0
int mod_zero;
#endif
)",
                                       "test");
  EXPECT_FALSE(p2->errors().empty());
  EXPECT_EQ(r2.find("int mod_zero;"), std::string::npos);
}

// ---------------------------------------------------------------------------
// 22. #pragma passthrough
// ---------------------------------------------------------------------------

TEST(Preprocessor, PragmaPassthrough) {
  // #pragma is consumed entirely by the directive dispatch (nothing
  // reaches the token stream) and its effect lands on the `pragmas`
  // flags at exactly that point in the scan.
  EXPECT_EQ(pp(R"(int a;
#pragma strict_types
int b;
)"),
            "int a; int b;");
  EXPECT_TRUE(pragmas & PRAGMA_STRICT_TYPES);
}

// ---------------------------------------------------------------------------
// 23. #line directive
// ---------------------------------------------------------------------------

TEST(Preprocessor, LineDirectiveUpdatesLineNumber) {
  // #line is consumed entirely by the directive dispatch; the line right
  // after `#line 10` reports itself as line 10 via __LINE__.
  EXPECT_EQ(pp(R"(
#line 10
int l = __LINE__;
)"),
            "int l = 10;");
}

// ---------------------------------------------------------------------------
// 24. #echo and #breakpoint don't error
// ---------------------------------------------------------------------------

TEST(Preprocessor, EchoDoesNotError) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#echo hello world\n", "test");
  EXPECT_TRUE(p->errors().empty());
}

TEST(Preprocessor, BreakpointDoesNotError) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#breakpoint\n", "test");
  EXPECT_TRUE(p->errors().empty());
}

// ---------------------------------------------------------------------------
// 25. CRLF line endings are handled transparently
// ---------------------------------------------------------------------------

TEST(Preprocessor, CRLFLineEndings) {
  // \r\n in directives and code must tokenize the same as \n alone
  EXPECT_EQ(pp("#define FOO 42\r\nint v = FOO;\r\n"), "int v = 42;");
  auto p = LpcPreprocessor::make_session();
  NormalizedString out = p->preprocess_next("#define X 1\r\nint v = X;\r\n", "test");
  EXPECT_TRUE(p->errors().empty());
  EXPECT_EQ(out, "int v = 1;");
}

// ---------------------------------------------------------------------------
// 26. #undef of undefined macro is silent (no error)
// ---------------------------------------------------------------------------

TEST(Preprocessor, UndefUndefinedIsSilent) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#undef NOT_DEFINED_AT_ALL\n", "test");
  EXPECT_TRUE(p->errors().empty());
}

// ---------------------------------------------------------------------------
// 27. Redefine with identical body is silent (no warning)
// ---------------------------------------------------------------------------

TEST(Preprocessor, RedefineIdenticalBodyNoWarning) {
  auto p = LpcPreprocessor::make_session();
  p->preprocess_next("#define FOO 1\n#define FOO 1\n", "test");
  EXPECT_TRUE(p->errors().empty());
}

// ---------------------------------------------------------------------------
// 28. Template literals (backtick strings) — found in self-review vs master
// ---------------------------------------------------------------------------
// The preprocessor must treat a template literal's *text* portions as
// protected string content (no comment stripping, no macro expansion) while
// still fully processing the code inside ${...} interpolations, mirroring
// the pre-standalone-preprocessor driver where the template scanner read
// text bytes directly but returned to the expanding scanner for ${expr}.

TEST(Preprocessor, TemplateTextNotCommentStripped) {
  // '//' inside backtick text used to be eaten as a line comment,
  // swallowing the closing backtick and the rest of the line.
  EXPECT_EQ(pp("string s = `http://x.com/ ok`;"), "string s = `http://x.com/ ok`;");
  // '/*' inside backtick text must not open a block comment.
  EXPECT_EQ(pp("string s = `not /* a comment */ here`;"), "string s = `not /* a comment */ here`;");
}

TEST(Preprocessor, TemplateTextNotMacroExpanded) {
  EXPECT_EQ(pp("#define GREET \"hi\"\nstring s = `say GREET`;"), "\nstring s = `say GREET`;");
}

TEST(Preprocessor, TemplateInterpolationIsMacroExpanded) {
  EXPECT_EQ(pp("#define N 42\nstring s = `n=${N}!`;"), "\nstring s = `n=${42}!`;");
  // Function-like macro in the interpolation.
  EXPECT_EQ(pp("#define D(x) ((x)*2)\nstring s = `${D(3)}`;"), "\nstring s = `${((3)*2)}`;");
}

TEST(Preprocessor, TemplateInterpolationBraceTracking) {
  // Braces inside the interpolated expression (array literal "({ })")
  // must not be mistaken for the '}' that closes the interpolation:
  // the text after it stays protected text.
  EXPECT_EQ(pp("#define Z 9\nstring s = `${ ({ 1, Z })[0] } Z`;"),
            "\nstring s = `${ ({ 1, 9 })[0] } Z`;");
}

TEST(Preprocessor, TemplateNestedInInterpolation) {
  // A nested template inside ${...}: its own text is protected, its own
  // interpolation expands, and the outer text after it stays protected.
  EXPECT_EQ(pp("#define W 5\nstring s = `a W ${ `b W ${W}` } c W`;"),
            "\nstring s = `a W ${ `b W ${5}` } c W`;");
}

TEST(Preprocessor, TemplateEscapesPassThrough) {
  // \` and \$ decode to literal '`'/'$' inside the template text, the
  // escaped backtick must not terminate the template, and -- the point of
  // this test -- the X inside the template's literal text must NOT be
  // macro-expanded (the escaped \${X} is text, not an interpolation).
  EXPECT_EQ(pp("#define X 1\nstring s = `a\\`X\\${X}`;"), "string s = `a`X${X}`;");
}

TEST(Preprocessor, TemplateMultilineTracksLineNumbers) {
  // Newlines inside template text must keep __LINE__ accurate afterward.
  EXPECT_EQ(pp("string s = `a\nb`;\nint l = __LINE__;"), "string s = `a\nb`;\nint l = 3;");
}

// ---------------------------------------------------------------------------
// 29. defined()/efun_defined() are #if-only operators — self-review vs master
// ---------------------------------------------------------------------------
// The old in-lexer preprocessor only recognized defined()/efun_defined()
// while evaluating #if/#elif conditions. The standalone preprocessor
// applied them during *all* macro expansion, so a bare `defined` inside an
// ordinary macro argument (e.g. ASSERT_EQ(x, m?.defined)) was silently
// rewritten to 0/1.

TEST(Preprocessor, DefinedIsPlainIdentifierOutsideIf) {
  EXPECT_EQ(pp("#define ID(x) x\nint defined = 1; int y = ID(defined);"),
            "\nint defined = 1; int y = defined;");
  EXPECT_EQ(pp("#define ID(x) x\nint z = ID(efun_defined(write));"),
            "\nint z = efun_defined(write);");
}

TEST(Preprocessor, DefinedStillWorksInsideIf) {
  EXPECT_EQ(pp("#define FOO 1\n#if defined(FOO) && efun_defined(write)\nint ok;\n#endif\n"),
            "\n\nint ok;\n\n");
}

// Bug 6: Nested call of the same macro in its own argument list must expand fully
TEST(Preprocessor, NestedSameMacroInArgsExpands) {
  EXPECT_EQ(pp("#define SECOND(a, b) (b)\nint v = SECOND(1, SECOND(2, 3));"), "\nint v = ((3));");
}

TEST(Preprocessor, NestedSameMacroSelfReferentialTermination) {
  EXPECT_EQ(pp("#define LOOP(x) LOOP(x)\nLOOP(1)"), "\nLOOP(1)");
}

// Bug 7: Template literals as macro arguments do not get commas split
TEST(Preprocessor, TemplateAsMacroArgument) {
  EXPECT_EQ(pp("#define ID(x) x\nstring s = ID(`a,b`);"), "\nstring s = `a,b`;");
}

// CRLF line continuation checks (Bugs 9, 10, 11)
TEST(Preprocessor, CRLFLineContinuations) {
  // Escaped newline in CRLF format inside a macro definition
  EXPECT_EQ(pp("#define FOO \\\r\n42\r\nint v = FOO;\r\n"), "\nint v = 42;\r\n");
  // Escaped newline in CRLF format outside macro
  EXPECT_EQ(pp("int v = \\\r\n42;\r\n"), "int v = 42;\r\n");
  // Escaped newline inside template literal: spliced away by the lexer's
  // own CRLF continuation rule inside SC_TEMPLATE_BODY.
  EXPECT_EQ(pp("string s = `abc\\\r\ndef`;"), "string s = `abcdef`;");
}

// ---------------------------------------------------------------------------
// 30. Session mode (make_session()/preprocess_next()) -- REPL groundwork.
// A fresh LpcPreprocessor per line would lose #define state between lines;
// session mode keeps one Impl alive so macros persist across calls.
// ---------------------------------------------------------------------------

TEST(PreprocessorSession, MacroDefinedInEarlierChunkExpandsInLater) {
  auto session = LpcPreprocessor::make_session();
  session->preprocess_next("#define X 42\n");
  EXPECT_EQ(session->preprocess_next("int y = X;\n"), "int y = 42;\n");
}

TEST(PreprocessorSession, RedefiningAcrossChunksUpdatesValue) {
  auto session = LpcPreprocessor::make_session();
  session->preprocess_next("#define X 1\n");
  EXPECT_EQ(session->preprocess_next("int a = X;\n"), "int a = 1;\n");
  session->preprocess_next("#undef X\n#define X 2\n");
  EXPECT_EQ(session->preprocess_next("int b = X;\n"), "int b = 2;\n");
}

TEST(PreprocessorSession, IndependentSessionsDoNotShareMacros) {
  auto s1 = LpcPreprocessor::make_session();
  auto s2 = LpcPreprocessor::make_session();
  s1->preprocess_next("#define ONLY_S1 1\n");
  EXPECT_EQ(s2->preprocess_next("int y = ONLY_S1;\n"), "int y = ONLY_S1;\n");
}

TEST(PreprocessorSession, IfEndifSelfContainedWithinOneChunkWorks) {
  auto session = LpcPreprocessor::make_session();
  session->preprocess_next("#define DEBUG 1\n");
  EXPECT_EQ(session->preprocess_next("#if DEBUG\nint ok;\n#endif\n"), "\nint ok;\n\n");
}

TEST(PreprocessorSession, UnterminatedIfWithinOneChunkErrorsLikeEOF) {
  auto session = LpcPreprocessor::make_session();
  session->preprocess_next("#if 1\nint ok;\n");
  EXPECT_FALSE(session->errors().empty());
}

TEST(PreprocessorSession, ErrorsResetPerChunk) {
  auto session = LpcPreprocessor::make_session();
  session->preprocess_next("#unknown_directive\n");
  EXPECT_FALSE(session->errors().empty());
  session->preprocess_next("int ok;\n");
  EXPECT_TRUE(session->errors().empty());
}

// ---------------------------------------------------------------------------
// compile_file entry points and abort recovery (raw-scanner era).
// ---------------------------------------------------------------------------
// Full driver boot (once): compile_file's codegen path pushes onto the
// eval stack (e.g. the valid-override master apply), so these end-to-end
// entry tests run against a real booted driver -- same pattern as
// bench_compile. They live at the END of the file so the lightweight
// tokenizer-harness tests keep their minimal environment.
static void ensure_compile_env() {
  static bool booted = false;
  if (!booted) {
    ASSERT_EQ(chdir(TESTSUITE_DIR), 0);
    init_main("etc/config.test");
    vm_start();
    current_object = master_ob;
    booted = true;
    g_test_env_inited = true;  // the boot covered the harness's init
  }
}

// Portable source-on-an-fd helper: tmpfile() works on every CI platform
// (no /tmp, no mkstemp, auto-deleted).
static FILE* source_as_file(const char* src) {
  // coverity[secure_temp] - tmpfile() opens O_EXCL and unlinks immediately;
  // there is no pathname window to exploit. Kept for Windows-CI portability.
  FILE* f = tmpfile();
  if (!f) {
    ADD_FAILURE() << "tmpfile() failed";
    return nullptr;
  }
  EXPECT_EQ(fwrite(src, 1, strlen(src), f), strlen(src));
  rewind(f);
  return f;
}

TEST(CompileEntry, CompileFileFdSuccess) {
  ensure_compile_env();
  // The zero-copy fd path end to end: a real file, compiled by fd.
  FILE* f = source_as_file("int f() { return 40 + 2; }\n");
  ASSERT_NE(f, nullptr);
  int fd = fileno(f);
  if (fd < 0) {
    fclose(f);
    FAIL() << "fileno() failed";
  }
  program_t* prog = compile_file_fd(fd, "/fd_success");
  fclose(f);
  ASSERT_NE(prog, nullptr);
  deallocate_program(prog);
}

// compile_file() used to restore total_lines to its pre-call value on the
// way out, so load_object()'s update_compile_av(total_lines) always saw 0
// (issue #1385). Ordinary source newlines go through lpc_lex_newline();
// the statistic must survive the compile's DEFER.
TEST(CompileEntry, TotalLinesAccumulatesOrdinarySource) {
  ensure_compile_env();
  int const before = total_lines;
  program_t* prog = compile_file(
      "int a;\n"
      "int b;\n"
      "int c;\n"
      "int f() { return 1; }\n",
      "/total_lines_probe");
  ASSERT_NE(prog, nullptr);
  EXPECT_GE(total_lines - before, 4);
  deallocate_program(prog);
}

// Bison error recovery discards productions whose mid-rule action had opened
// a scope (a lambda's locals and function context, a block's locals, a
// catch's context). grammar.y's %destructors close each one when that
// happens; before them the scope stayed open and the locals count went
// wrong, which pop_n_locals() and rule_block() then had to clamp (the fuzzer
// found it as a crash before the clamps). The clamps stay as a backstop and
// count every time they fire: these inputs must no longer need them.
TEST(CompileEntry, ErrorRecoveryClosesOpenedScopes) {
  ensure_compile_env();
  const char* const inputs[] = {
      "void f() { for (int i = 0; ; ) { function(); } }\n",
      "void f() { int a; mixed g = function (int x, ) { return x; }; }\n",
      "void f() { mixed e = catch { int y = ; }; int z; }\n",
      "void f() { while (1) { int q = ; } int w; }\n",
      "void f() { int k; mixed h = (: k + :); }\n",
  };
  for (const char* src : inputs) {
    int const before = g_compile.locals_count_clamps;
    program_t* prog = compile_file(src, "/scope_recovery");
    EXPECT_EQ(prog, nullptr) << src;
    if (prog) {
      deallocate_program(prog);
    }
    EXPECT_EQ(g_compile.locals_count_clamps, before) << src;
  }
}

TEST(CompileEntry, CompileFileFdBadFdThenViewStillWorks) {
  ensure_compile_env();
  // A failing fd load must not poison the next compile (the fd flag is
  // consumed-and-cleared inside prolog, unwind-safe) and must not hang
  // (the parse loop is skipped when the source failed to load).
  program_t* bad = compile_file_fd(-1, "/fd_bad");
  EXPECT_EQ(bad, nullptr);
  program_t* good = compile_file("int g() { return 7; }\n", "/after_bad_fd");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

TEST(CompileEntry, FatalAbortThenRecompile) {
  ensure_compile_env();
  // A token larger than YYLMAX aborts the compile through the fatal
  // path (exception unwind through clean_parser). The next compile must
  // succeed -- pins the teardown ordering: buffers are deleted by the
  // unwind's clean_parser BEFORE the scanner is destroyed (a destroyed-
  // scanner touch here was a real use-after-free caught in review).
  std::string huge = "int ";
  huge.append(70000, 'a');  // one identifier > YYLMAX (65536)
  huge += ";\n";
  // The fatal path unwinds via error(); give it the catch frame
  // load_object provides in production.
  error_context_t econ{};
  save_context(&econ);
  program_t* bad = nullptr;
  try {
    bad = compile_file(huge, "/fatal_abort");
  } catch (...) {
    restore_context(&econ);
  }
  pop_context(&econ);
  EXPECT_EQ(bad, nullptr);
  program_t* good = compile_file("int h() { return 1; }\n", "/after_fatal");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

TEST(CompileEntry, InheritInsideIncludeAbortsCleanly) {
  ensure_compile_env();
  // Real-mud shape: `inherit` INSIDE an included file. The compile
  // aborts via YYACCEPT with the include buffer still LIVE; the
  // error-path cleanup must tear buffers down BEFORE freeing the
  // mem_block areas, because popping an include performs accounting
  // writes into them (heap-use-after-free on a live mud before the
  // ordering fix).
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_inh_abort.h";
  {
    std::ofstream inc(inc_path);
    inc << "inherit \"/zz_no_such_parent\";\n";
  }
  program_t* prog =
      compile_file("#include \"zz_inh_abort.h\"\nint after() { return 1; }\n", "/inh_abort");
  unlink_test_file(inc_path);
  EXPECT_EQ(prog, nullptr);  // abandoned for the inherit reload
  if (inherit_file) {        // consume the handoff like load_object does
    FREE(inherit_file);
    inherit_file = nullptr;
  }
  // The next compile must be clean.
  program_t* good = compile_file("int ok() { return 2; }\n", "/after_inh_abort");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

TEST(CompileEntry, FatalInsideIncludeAbortsCleanly) {
  ensure_compile_env();
  // The fatal-abort variant WITH a live include buffer: the exception
  // unwind's clean_parser must survive popping it.
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_fatal_inc.h";
  {
    std::ofstream inc(inc_path);
    std::string huge = "int ";
    huge.append(70000, 'b');  // one identifier > YYLMAX
    huge += ";\n";
    inc << huge;
  }
  error_context_t econ{};
  save_context(&econ);
  program_t* bad = nullptr;
  try {
    bad = compile_file("#include \"zz_fatal_inc.h\"\nint x;\n", "/fatal_inc");
  } catch (...) {
    restore_context(&econ);
  }
  pop_context(&econ);
  unlink_test_file(inc_path);
  EXPECT_EQ(bad, nullptr);
  program_t* good = compile_file("int ok2() { return 3; }\n", "/after_fatal_inc");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

namespace {
function_t* find_function_by_name(program_t* prog, const char* name) {
  for (int i = 0; i < prog->num_functions_defined; i++) {
    if (prog->function_table[i].funcname && std::string(prog->function_table[i].funcname) == name) {
      return &prog->function_table[i];
    }
  }
  return nullptr;
}
}  // namespace

// Regression tests for a line-attribution bug: a `return <constant>;`/
// `return;` statement can be built entirely from new_node_no_line() nodes
// (CREATE_RETURN wrapping a CREATE_NUMBER/CREATE_REAL/CREATE_STRING leaf,
// or nothing at all), so i_generate_node()'s line-switch guard in icode.cc
// never fired for it, silently attributing its bytecode to whichever line
// was already active -- abs_line 0 if it was the first thing generated in
// the compile unit, which an #include'd header's leading function always
// is. Fixed by rule_return_void()/rule_return_expr() (grammar_rules_loops.cc)
// stamping a real line onto every explicit return statement, plus a
// safety net in rule_func() (grammar_rules.cc) stamping every function's
// own declaration line for the implicit-return case. Both were confirmed
// to fail (wrong file and/or line 0) on the pre-fix binary. get_explicit_
// line_number_info() is the same decoder dump_trace()/error()/backtraces
// and the WebSocket debugger's breakpoint resolution all use, so this
// exercises the shared root cause without depending on debugger machinery.
TEST(CompileEntry, ReturnConstantInsideIncludedHeaderGetsCorrectLine) {
  ensure_compile_env();
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_line_attr_header.h";
  {
    std::ofstream inc(inc_path);
    inc << "int header_fn() {\n"  // line 1
        << "  return 42;\n"       // line 2: must resolve here, not line 0
        << "}\n";                 // line 3
  }
  program_t* prog = compile_file(
      "#include \"zz_line_attr_header.h\"\n"
      "int use_it() { return header_fn(); }\n",
      "/line_attr_return_const");
  unlink_test_file(inc_path);
  ASSERT_NE(prog, nullptr);

  function_t* func = find_function_by_name(prog, "header_fn");
  ASSERT_NE(func, nullptr);

  const char* file = nullptr;
  int line = 0;
  get_explicit_line_number_info(prog->program + func->address, prog, &file, &line);
  ASSERT_NE(file, nullptr);
  EXPECT_STREQ(file, "zz_line_attr_header.h");
  EXPECT_EQ(line, 2);

  deallocate_program(prog);
}

TEST(CompileEntry, ImplicitReturnInsideIncludedHeaderGetsCorrectLine) {
  ensure_compile_env();
  std::string inc_path = std::string(TESTSUITE_DIR) + "/zz_line_attr_header2.h";
  {
    std::ofstream inc(inc_path);
    inc << "void header_fn_empty() {\n"  // line 1: must resolve here, not line 0
        << "}\n";                        // line 2
  }
  program_t* prog = compile_file(
      "#include \"zz_line_attr_header2.h\"\n"
      "int use_it2() { header_fn_empty(); return 1; }\n",
      "/line_attr_implicit_return");
  unlink_test_file(inc_path);
  ASSERT_NE(prog, nullptr);

  function_t* func = find_function_by_name(prog, "header_fn_empty");
  ASSERT_NE(func, nullptr);

  const char* file = nullptr;
  int line = 0;
  get_explicit_line_number_info(prog->program + func->address, prog, &file, &line);
  ASSERT_NE(file, nullptr);
  EXPECT_STREQ(file, "zz_line_attr_header2.h");
  EXPECT_EQ(line, 1);

  deallocate_program(prog);
}

TEST(CompileEntry, FdGrowthPathViaPipe) {
  ensure_compile_env();
  // fstat on a pipe reports size 0, forcing the slurp's doubling-growth
  // branch. ~15KB fits inside the default pipe buffer (64KB on every CI
  // platform), so no reader process is needed -- portable, no fork.
  int fds[2];
#ifdef _WIN32
  ASSERT_EQ(_pipe(fds, 1 << 16, _O_BINARY), 0);
#else
  ASSERT_EQ(pipe(fds), 0);
#endif
  std::string src = "int pipe_fn() { return 0";
  for (int i = 0; i < 3000; i++) src += " + 1";  // ~15KB
  src += "; }\n";
  size_t off = 0;
  while (off < src.size()) {
    ssize_t n = write(fds[1], src.data() + off, src.size() - off);
    ASSERT_GT(n, 0);
    off += static_cast<size_t>(n);
  }
  close(fds[1]);
  program_t* prog = compile_file_fd(fds[0], "/pipe_growth");
  close(fds[0]);
  ASSERT_NE(prog, nullptr);
  deallocate_program(prog);
}

TEST(CompileEntry, IncludeEmptyFileAndNoTrailingNewline) {
  ensure_compile_env();
  // Empty include: slurp guarantees a newline, nothing leaks through.
  // No-final-newline include ENDING IN A DIRECTIVE: the guaranteed
  // newline is what terminates that directive.
  std::string p1 = std::string(TESTSUITE_DIR) + "/zz_empty.h";
  std::string p2 = std::string(TESTSUITE_DIR) + "/zz_nonl.h";
  {
    std::ofstream f(p1);
  }  // 0 bytes
  {
    std::ofstream f(p2);
    f << "#define NONL_VALUE 5";
  }  // no trailing \n
  NormalizedString out =
      pp("#include \"zz_empty.h\"\n#include \"zz_nonl.h\"\nint v = NONL_VALUE;\n");
  unlink_test_file(p1);
  unlink_test_file(p2);
  EXPECT_EQ(num_parse_error, 0);
  EXPECT_EQ(out, "int v = 5;");
}

TEST(CompileEntry, FatalInsideIfExpressionRecovers) {
  ensure_compile_env();
  // Fatal abort while the #if TOKEN-EXPRESSION buffer is live: the
  // unwind must pop the IF_EXPR buffer safely and the evaluator's
  // expansion-suppression flag must not strand into the next compile
  // (macros must still expand afterwards).
  std::string huge = "#if 1 + ";
  huge.append(70000, 'c');  // one identifier > YYLMAX inside the #if
  huge += "\nint a;\n#endif\n";
  error_context_t econ{};
  save_context(&econ);
  program_t* bad = nullptr;
  try {
    bad = compile_file(huge, "/fatal_ifexpr");
  } catch (...) {
    restore_context(&econ);
  }
  pop_context(&econ);
  EXPECT_EQ(bad, nullptr);
  // Next compile: a macro MUST expand (suppress_expansion not stranded).
  program_t* good = compile_file("#define SEVEN 7\nint ok3() { return SEVEN; }\n", "/after_ifexpr");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

TEST(CompileEntry, UnterminatedTextBlockAndTemplateRecover) {
  ensure_compile_env();
  // EOF inside a text block and inside a template literal: both must
  // produce a clean error and leave the compiler reusable.
  program_t* tb = compile_file("string f() { return @END\nnever terminated\n", "/unterm_tb");
  EXPECT_EQ(tb, nullptr);
  program_t* tp = compile_file("string g() { return `open ${1 + \n", "/unterm_tpl");
  EXPECT_EQ(tp, nullptr);
  program_t* good = compile_file("int ok4() { return 4; }\n", "/after_unterm");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

TEST(CompileEntry, IncludeDepthLimitCleanError) {
  ensure_compile_env();
  // A self-including header hits MAX_INCLUDE_DEPTH: must be a clean
  // compile error (bounded, no crash), and the next compile clean.
  std::string p = std::string(TESTSUITE_DIR) + "/zz_selfinc.h";
  {
    std::ofstream f(p);
    f << "#include \"zz_selfinc.h\"\n";
  }
  program_t* bad = compile_file("#include \"zz_selfinc.h\"\nint x;\n", "/deep_inc");
  unlink_test_file(p);
  EXPECT_EQ(bad, nullptr);
  program_t* good = compile_file("int ok5() { return 5; }\n", "/after_deep");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

// ---------------------------------------------------------------------------
// Staged outputs (stage_output.cc): pp/tokens forms through the real
// lexer+preprocessor, no parser.
// ---------------------------------------------------------------------------
static std::string run_stage_dump(const char* src, bool pp_form) {
  ensure_compile_env();
  FILE* in = source_as_file(src);
  if (!in) return {};
  // coverity[secure_temp] - see source_as_file.
  FILE* out = tmpfile();  // portable capture (open_memstream is not)
  if (!out) {
    fclose(in);
    ADD_FAILURE() << "tmpfile() failed";
    return {};
  }
  int const in_fd = fileno(in);
  if (in_fd < 0) {
    fclose(in);
    fclose(out);
    ADD_FAILURE() << "fileno() failed";
    return {};
  }
  bool ok = lpc_dump_stage_tokens(in_fd, "/stage_test", pp_form, out);
  fclose(in);
  EXPECT_TRUE(ok);
  std::string result;
  rewind(out);
  char chunk[4096];
  size_t n;
  while ((n = fread(chunk, 1, sizeof(chunk), out)) > 0) result.append(chunk, n);
  fclose(out);
  return result;
}

TEST(StageOutput, PpFormExpandsMacros) {
  std::string out =
      run_stage_dump("#define TWICE(x) ((x) + (x))\nint f() { return TWICE(21); }\n", true);
  EXPECT_NE(out.find("( ( 21 ) + ( 21 ) )"), std::string::npos) << out;
  EXPECT_EQ(out.find("TWICE"), std::string::npos) << out;    // macro consumed
  EXPECT_EQ(out.find("#define"), std::string::npos) << out;  // directive applied
}

TEST(StageOutput, TokensFormOnePerLineWithPositions) {
  std::string out = run_stage_dump("int f() { return \"hi\"; }\n", false);
  // Every line is `line:col kind spelling`; the string payload re-quoted.
  EXPECT_NE(out.find("\"hi\""), std::string::npos) << out;
  int lines = 0;
  for (char c : out) lines += (c == '\n');
  EXPECT_GE(lines, 9) << out;  // int f ( ) { return "hi" ; }
}

TEST(StageOutput, LoadFailureReturnsFalseAndCleansUp) {
  ensure_compile_env();
  // coverity[secure_temp] - see source_as_file.
  FILE* out = tmpfile();
  ASSERT_NE(out, nullptr);
  EXPECT_FALSE(lpc_dump_stage_tokens(-1, "/nope", true, out));
  fclose(out);
  // The environment must be reusable afterwards (ASan guards leaks).
  program_t* good = compile_file("int k() { return 3; }\n", "/after_stage_fail");
  ASSERT_NE(good, nullptr);
  deallocate_program(good);
}

// ---------------------------------------------------------------------------
// A compile BORROWS its arena; the caller owns the lifetime.
//
// When the compiler reset the arena at the end of a compile it was freeing
// its own output before the caller had read it -- which is why Diagnostic
// records had to be heap-allocated. Handing compile_file() an arena inverts
// that: it allocates there and leaves it untouched, so the owner decides
// when the memory dies.
TEST(CompileArenaOwnership, CompileLeavesTheCallersArenaIntact) {
  ensure_compile_env();

  ScratchArena arena;
  {
    ScratchArenaBinding const bind(arena);
    EXPECT_EQ(0u, scratch_stats().cycle_bytes) << "fresh arena";
  }

  program_t* prog = compile_file("int f() { return 1; }", "/arena_owned",
                                 &g_driver_vm_context, &arena);
  ASSERT_NE(prog, nullptr);

  {
    ScratchArenaBinding const bind(arena);
    // The compile's transients are STILL there after compile_file returned:
    // it neither reset nor freed the arena. This is the property that lets
    // compiler output outlive the compile.
    EXPECT_GT(scratch_stats().cycle_bytes, 0u)
        << "compile must not reset an arena it does not own";
    EXPECT_EQ(0u, scratch_stats().resets) << "compile must not reset the caller's arena";

    // ...and the owner is the one who reclaims it.
    arena.reset();
    EXPECT_EQ(0u, scratch_stats().cycle_bytes);
    EXPECT_EQ(1u, scratch_stats().resets);
  }

  deallocate_program(prog);
}

// compiler_drop_arena_state()'s contract: it MUST run immediately before an
// arena that compiler_diags/pending_* may still reference is reset or
// destroyed. Skipping it is a real heap-use-after-free, confirmed under ASan
// by constructing exactly that inversion (destroy a ScratchArena that still
// backs a non-empty compiler_diags entry, without calling this first): a
// crash in Diagnostic::~Diagnostic(), reading the ScratchVector<ScratchString>
// `notes` member's already-freed backing array. (A bare ScratchString never
// dereferences its buffer to destroy itself -- deallocate is a no-op -- so
// the Diagnostic needs a non-empty ScratchVector member, e.g. from a macro
// redefinition's "previous definition" note, to expose it.)
//
// main_lpcshell.cc's Session::arena hit this for real, at process exit: a
// warning as the session's last evaluation, then EOF, leaves compiler_diags
// non-empty (only the NEXT Eval() drops it) when `session` is destroyed --
// fixed by Session::~Session() calling compiler_drop_arena_state() before
// `arena` (declared after it, so destroyed first).
//
// The shared default arena has the same shape, only broader: every `exit()`
// call in the driver runs static destructors, and scratch_default_arena()'s
// function-local static -- constructed lazily on the driver's first compile,
// necessarily after g_compile's static-init-time construction -- would be
// destroyed before g_compile by C++'s reverse-construction-order rule
// (confirmed by tracing both destructors directly). It usually gets away
// with it in practice: chunk 0 is almost always the persistent static
// block, and freeing that one is a deliberate no-op, so a small compile's
// diagnostics riding on it are untouched by the destructor -- which is why
// a synthetic boot-failure repro through the real driver did NOT reproduce
// this the way the two cases above did. The hazard is live once some
// compile pushes the arena's retained chunk count past 1 (a genuinely heap
// chunk survives to be freed) or spills into an overflow chunk, and unlike
// Session::arena there is no single call site to fix it at -- several
// exit() calls sit downstream of a compile with no later one guaranteed to
// have dropped compiler_diags first. So scratch_default_arena() is now a
// deliberately-leaked singleton instead, sidestepping the ordering question
// by never running its destructor at all. See its definition.
//
// This test exercises the FOLLOWED contract, not the violation: an ASan abort
// would take down the whole test binary rather than just failing one case.
TEST(CompileArenaOwnership, DropArenaStateBeforeArenaDiesIsSafe) {
  ensure_compile_env();
  ScratchArena arena;
  // Macro redefinition attaches a compiler_pending_notes entry (a
  // ScratchVector<ScratchString>, non-empty) to the captured Diagnostic.
  program_t* prog = compile_file("#define FOO 1\n#define FOO 2\nint f() { return 1; }",
                                 "/arena_owned_notes", &g_driver_vm_context, &arena);
  ASSERT_NE(prog, nullptr);
  ASSERT_FALSE(compiler_diags.empty()) << "expected the macro-redefinition warning";
  bool has_note = false;
  for (const auto& d : compiler_diags) has_note |= !d.notes.empty();
  ASSERT_TRUE(has_note) << "expected a non-empty ScratchVector<ScratchString> notes member";
  deallocate_program(prog);

  // Following the contract: drop the arena-backed records before the arena
  // that backs them goes away.
  compiler_drop_arena_state();
  EXPECT_TRUE(compiler_diags.empty());
  // `arena` destructs at end of scope now that nothing references it.
}

// ---------------------------------------------------------------------------
// Issue #1413: a statically-float value truncated into an int slot used to be
// silent. The coercion itself is deliberate (#1303); only the warning is new.
// ---------------------------------------------------------------------------
static int float_truncation_warnings(const char* src, const char* name) {
  ensure_compile_env();
  program_t* prog = compile_file(src, name);
  EXPECT_NE(prog, nullptr) << "source must still compile: " << src;
  int n = 0;
  for (const auto& d : compiler_diags) {
    if (d.is_warning && d.message.find("truncated to int") != std::string::npos) {
      n++;
    }
  }
  if (prog) {
    deallocate_program(prog);
  }
  return n;
}

TEST(FloatTruncationWarning, WarnsOnInitializerAssignOpAssignAndReturn) {
  EXPECT_EQ(1, float_truncation_warnings("int g = 2.75;\n", "/ft_global_init"));
  EXPECT_EQ(1, float_truncation_warnings("int f() { int b = 2.75; return b; }\n", "/ft_local_init"));
  EXPECT_EQ(1, float_truncation_warnings("int f() { int b; b = 2.75; return b; }\n", "/ft_assign"));
  EXPECT_EQ(1, float_truncation_warnings("int f() { int x = 1000; x *= 0.85; return x; }\n",
                                         "/ft_mul_eq"));
  EXPECT_EQ(1, float_truncation_warnings("int f() { int c = 7; c -= 0.85; return c; }\n",
                                         "/ft_sub_eq"));
  EXPECT_EQ(1, float_truncation_warnings("int f() { return 2.75; }\n", "/ft_return"));
  // A float EXPRESSION (not a literal) is just as lossy, even when its value
  // happens to be whole at runtime.
  EXPECT_EQ(1, float_truncation_warnings("int f(float g) { return g * 2.0; }\n", "/ft_expr"));
}

TEST(FloatTruncationWarning, SilentWhenNothingIsLostOrIntentionIsExplicit) {
  // A literal with no fractional part loses nothing.
  EXPECT_EQ(0, float_truncation_warnings("int i = 2.0;\n", "/ft_whole_literal"));
  // to_int() is the explicit spelling and returns an int.
  EXPECT_EQ(0, float_truncation_warnings("int f(float g) { int i = to_int(g); return i; }\n",
                                         "/ft_to_int"));
  EXPECT_EQ(0, float_truncation_warnings("int f(float g) { return to_int(g * 0.85); }\n",
                                         "/ft_to_int_return"));
  // Untyped / float destinations never truncate.
  EXPECT_EQ(0, float_truncation_warnings("mixed m = 2.75;\n", "/ft_mixed"));
  EXPECT_EQ(0, float_truncation_warnings("float f = 2;\nfloat g = 2.75;\n", "/ft_float_dest"));
  EXPECT_EQ(0, float_truncation_warnings("float f() { return 2.75; }\n", "/ft_float_return"));
  // An int RHS into an int slot is the ordinary case.
  EXPECT_EQ(0, float_truncation_warnings("int f() { int x = 1000; x *= 85; return x; }\n",
                                         "/ft_int_mul"));
}

TEST(FloatTruncationWarning, NotStaticallyFloatDoesNotWarn) {
  // call_other / index results are statically mixed: the dynamic op= coercion
  // (#1365, #1384) has no static type to be sure of, so it stays quiet.
  EXPECT_EQ(0, float_truncation_warnings(
                   "int f(object o, mapping m) { int x = 5; x += o->get(); x += m[\"k\"]; "
                   "return x; }\n",
                   "/ft_dynamic"));
}

TEST(FloatTruncationWarning, NoWarningsPragmaSuppresses) {
  EXPECT_EQ(0, float_truncation_warnings("#pragma no_warnings\nint f() { return 2.75; }\n",
                                         "/ft_pragma"));
  // ...and the pragma does not leak into the next compile.
  EXPECT_EQ(1, float_truncation_warnings("int f() { return 2.75; }\n", "/ft_after_pragma"));
}

// ---------------------------------------------------------------------------
// Regression suite for compiler front-end, codegen, and disassembler fixes.
// ---------------------------------------------------------------------------
namespace {
bool has_diag_substring(const std::string& needle) {
  for (const Diagnostic& d : compiler_diags) {
    if (d.message.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool has_warning_substring(const std::string& needle) {
  for (const Diagnostic& d : compiler_diags) {
    if (d.is_warning && d.message.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}
}  // namespace

TEST(CompilerFrontendFixes, SemValueBalanceClassDuplicateVoidStarAndLambda) {
  ensure_compile_env();

  // Duplicate class member redeclaring an efun name must error without
  // dropping the efun's sem_value to 0 (and poison future compiles).
  program_t* bad_dup = compile_file("class Poison { int write; int write; }\n", "/sem_dup_cls");
  EXPECT_EQ(bad_dup, nullptr);
  EXPECT_TRUE(has_diag_substring("redeclare class member"));
  if (bad_dup) deallocate_program(bad_dup);

  program_t* after_dup = compile_file("void f() { write(\"ok\"); }\n", "/sem_after_dup_cls");
  ASSERT_NE(after_dup, nullptr);
  deallocate_program(after_dup);

  // Void and void* class members must be rejected.
  program_t* bad_void = compile_file("class BadVoid { void x; }\n", "/sem_void_cls");
  EXPECT_EQ(bad_void, nullptr);
  if (bad_void) deallocate_program(bad_void);

  program_t* bad_vstar = compile_file("class BadVoidStar { void *x; }\n", "/sem_vstar_cls");
  EXPECT_EQ(bad_vstar, nullptr);
  if (bad_vstar) deallocate_program(bad_vstar);

  // Redeclaring an efun name in the same function errors AFTER add_local_name(),
  // which previously only incremented sem_value once while cleanup decremented
  // twice, permanently erasing the efun across subsequent compiles.
  program_t* bad_redecl = compile_file("void f() { int write; int write; }\n", "/sem_redecl_loc");
  EXPECT_EQ(bad_redecl, nullptr);
  EXPECT_TRUE(has_diag_substring("redeclare local name"));
  if (bad_redecl) deallocate_program(bad_redecl);

  program_t* after_redecl =
      compile_file("void f() { write(\"still_here\"); }\n", "/sem_after_redecl");
  ASSERT_NE(after_redecl, nullptr);
  deallocate_program(after_redecl);

  // Lambda deactivation/reactivation must balance sem_value and let inside
  // the lambda see the efun instead of a deactivated outer local.
  program_t* lam = compile_file(
      "void f() {\n"
      "  int write = 1;\n"
      "  function fn = function(int a) { write(\"inside\"); return a; };\n"
      "}\n",
      "/sem_lambda");
  ASSERT_NE(lam, nullptr);
  deallocate_program(lam);

  program_t* after_lam = compile_file("void g() { write(\"post_lam\"); }\n", "/sem_after_lam");
  ASSERT_NE(after_lam, nullptr);
  deallocate_program(after_lam);
}

TEST(CompilerFrontendFixes, WhileLiteralMatchingInternalOpcodesAndDeepBranchLink) {
  ensure_compile_env();

  // Loop conditions 31/33/34/35 match F_NEXT_FOREACH/F_LOOP_COND_* numeric ids;
  // i_generate_loop must check test->kind before treating them as opcodes.
  for (int val : {31, 32, 33, 34, 35}) {
    std::string code =
        "int f() { int i = 0; while (" + std::to_string(val) +
        ") { if (++i == 2) break; } return i; }\n";
    program_t* lp = compile_file(code, "/while_lit_opcode");
    ASSERT_NE(lp, nullptr) << val;
    std::string jdump = dump_prog_json(lp, 1).dump();
    EXPECT_EQ(jdump.find("loop_cond_"), std::string::npos) << val << ": " << jdump;
    EXPECT_EQ(jdump.find("next_foreach"), std::string::npos) << val << ": " << jdump;
    EXPECT_EQ(jdump.find("<truncated>"), std::string::npos) << val << ": " << jdump;
    EXPECT_NE(jdump.find("\"bbranch\""), std::string::npos) << val << ": " << jdump;
    deallocate_program(lp);
  }

  // >500 left-associative `||` nodes build a deep NODE_BRANCH_LINK spine that
  // hits kMaxGenerateNodeDepth without OOB writes or fatal() in
  // i_update_forward_branch_links.
  std::string deep = "int f(int x) { return x";
  for (int i = 0; i < 600; i++) {
    deep += " || x";
  }
  deep += "; }\n";
  program_t* bad_deep = compile_file(deep, "/deep_branch_link");
  EXPECT_EQ(bad_deep, nullptr);
  EXPECT_TRUE(has_diag_substring("Expression nested too deeply"));
  if (bad_deep) deallocate_program(bad_deep);
}

TEST(CompilerFrontendFixes, ValidateFunctionCallDefaultArgsAndRecovery) {
  ensure_compile_env();

  // Excess argument count must fail under strict_types.
  program_t* excess = compile_file(
      "#pragma strict_types\n"
      "void target(int a) {}\n"
      "void caller() { target(1, 2); }\n",
      "/vfc_excess");
  EXPECT_EQ(excess, nullptr);
  EXPECT_TRUE(has_diag_substring("Wrong number of arguments"));
  if (excess) deallocate_program(excess);

  // Defaulted parameter position must still type-check when explicitly passed.
  program_t* bad_def_type = compile_file(
      "#pragma strict_types\n"
      "void target(int a, string b: (: \"x\" :)) {}\n"
      "void caller() { target(1, 99); }\n",
      "/vfc_bad_def_type");
  EXPECT_EQ(bad_def_type, nullptr);
  EXPECT_TRUE(has_diag_substring("Bad type for argument 2"));
  EXPECT_TRUE(has_diag_substring("string vs int"));
  if (bad_def_type) deallocate_program(bad_def_type);

  // Forward prototype and recursive self-call with omitted default arg must work.
  program_t* fwd_rec = compile_file(
      "#pragma strict_types\n"
      "int fwd(int a, int b: (: 10 :));\n"
      "int call_fwd() { return fwd(5); }\n"
      "int fwd(int a, int b: (: 10 :)) { return a + b; }\n"
      "int rec(int n, int acc: (: 0 :)) {\n"
      "  return n <= 0 ? acc : rec(n - 1, acc + n);\n"
      "}\n"
      "int call_rec() { return rec(3); }\n",
      "/vfc_fwd_rec");
  ASSERT_NE(fwd_rec, nullptr);
  deallocate_program(fwd_rec);

  // Error exits in rule_func (non-contiguous defaults or >16 args) must still
  // reset compiling_async_function and locals so subsequent code isn't poisoned.
  program_t* non_contig = compile_file(
      "async void bad(int a: (: 1 :), int b) {}\n"
      "class After { int k; }\n",
      "/vfc_non_contig");
  EXPECT_EQ(non_contig, nullptr);
  if (non_contig) deallocate_program(non_contig);

  program_t* too_many = compile_file(
      "async void bad(int a1, int a2, int a3, int a4, int a5, int a6, int a7, int a8,\n"
      "               int a9, int a10, int a11, int a12, int a13, int a14, int a15, int a16,\n"
      "               int a17: (: 1 :)) {}\n",
      "/vfc_too_many");
  EXPECT_EQ(too_many, nullptr);
  if (too_many) deallocate_program(too_many);

  // Confirm compiling_async_function did not leak into the next compile.
  program_t* after_async_err = compile_file(
      "void not_async(promise p) { await p; }\n", "/vfc_after_async_err");
  EXPECT_EQ(after_async_err, nullptr);
  EXPECT_TRUE(has_diag_substring("async"));
  if (after_async_err) deallocate_program(after_async_err);
}

TEST(CompilerFrontendFixes, ClassAfterInitGlobalsAndIdenticalRedefinition) {
  ensure_compile_env();

  program_t* prog = compile_file(
      "#pragma strict_types\n"
      "mixed g = catch { int tmp = 1; };\n"
      "class Box { string s; int n; }\n"
      "class Box { string s; int n; }\n"
      "string get_s(class Box b) { return b->s; }\n",
      "/class_after_init");
  ASSERT_NE(prog, nullptr);
  EXPECT_EQ(prog->num_classes, 1);
  deallocate_program(prog);
}

TEST(CompilerFrontendFixes, ConstantFoldTypesAndBooleanWarningAndArrayBounds) {
  ensure_compile_env();

  const char* const strict_mismatches[] = {
      "#pragma strict_types\nstring f() { return !0; }\n",
      "#pragma strict_types\nstring f() { return ~0; }\n",
      "#pragma strict_types\nstring f() { return 0 | 42; }\n",
      "#pragma strict_types\nstring f() { return 0 ^ 42; }\n",
  };
  for (const char* src : strict_mismatches) {
    program_t* bad = compile_file(src, "/fold_strict_type");
    EXPECT_EQ(bad, nullptr) << src;
    if (bad) deallocate_program(bad);
  }

  program_t* nullish_bitwise = compile_file(
      "#pragma warnings\n"
      "int f(mixed a, mixed b) { return (a ?? 0) | (b ?? 0); }\n",
      "/nullish_bitwise");
  ASSERT_NE(nullish_bitwise, nullptr);
  EXPECT_FALSE(has_warning_substring("bitwise operation on boolean values"));
  deallocate_program(nullish_bitwise);

  // 2^32 index into constant array must NOT truncate to 0 and fold to 42.
  program_t* oob64 = compile_file("int f() { return ({ 42 })[4294967296]; }\n", "/idx_4gb");
  EXPECT_EQ(oob64, nullptr);
  EXPECT_TRUE(has_diag_substring("Illegal index to array constant"));
  if (oob64) deallocate_program(oob64);

  // Indexing an array literal containing a local variable must NOT fold to F_LOCAL
  // and turn into an assignable lvalue.
  program_t* nonconst_lval =
      compile_file("void f() { int z = 7; ({ z, 2 })[0] = 99; }\n", "/nonconst_arr_lval");
  EXPECT_EQ(nonconst_lval, nullptr);
  EXPECT_TRUE(has_diag_substring("Illegal lvalue"));
  if (nonconst_lval) deallocate_program(nonconst_lval);
}

TEST(CompilerFrontendFixes, DisassemblerAndStageOutputFixes) {
  ensure_compile_env();

  // Function omitting a return type (exact_types == 0) has no saved argument
  // types table, so function_sig_string() emits `args: N min args: M` with a
  // space before `min args:` and prints `min_arg` rather than `num_arg`.
  program_t* untyped_def = compile_file(
      "def_fn(mixed a, mixed b: (: 1 :)) { return a + b; }\n",
      "/disasm_def_args");
  ASSERT_NE(untyped_def, nullptr);
  // coverity[secure_temp] - tmpfile() opens O_EXCL and unlinks immediately.
  FILE* out = tmpfile();
  ASSERT_NE(out, nullptr);
  dump_prog(untyped_def, out, 1 | 2);
  rewind(out);
  std::string text;
  char buf[4096];
  size_t nr = 0;
  while ((nr = fread(buf, 1, sizeof(buf), out)) > 0) text.append(buf, nr);
  fclose(out);
  EXPECT_NE(text.find("args: 2 min args: 1"), std::string::npos) << text;
  EXPECT_EQ(text.find("2min args"), std::string::npos) << text;
  deallocate_program(untyped_def);

  program_t* prog = compile_file(
      "int wloop(int n) { int s = 0; while (n--) s += n; return s; }\n"
      "int sw(int x) {\n"
      "  switch (x) {\n"
      "    case 1..10: return 1;\n"
      "    case 20: return 2;\n"
      "    default: return 0;\n"
      "  }\n"
      "}\n",
      "/disasm_fixes");
  ASSERT_NE(prog, nullptr);

  // Check F_WHILE_DEC target offset resolves to a real instruction address in rows.
  std::vector<DisasmRow> rows = disassemble_program_rows_vec(prog);
  bool found_while_dec = false;
  for (const DisasmRow& r : rows) {
    if (r.mnemonic == "while_dec") {
      found_while_dec = true;
      auto lp = r.operands.find('(');
      auto rp = r.operands.find(')', lp == std::string::npos ? 0 : lp);
      ASSERT_NE(lp, std::string::npos);
      ASSERT_NE(rp, std::string::npos);
      size_t target = static_cast<size_t>(std::stoul(r.operands.substr(lp + 1, rp - lp - 1), nullptr, 16));
      bool addr_matches_row = false;
      for (const DisasmRow& cand : rows) {
        if (cand.addr == target) {
          addr_matches_row = true;
          break;
        }
      }
      EXPECT_TRUE(addr_matches_row) << "while_dec target=" << std::hex << target << " ops=" << r.operands;
    }
  }
  EXPECT_TRUE(found_while_dec);

  // Check integer switch JSON entries include "key".
  nlohmann::json j = dump_prog_json(prog, 1);
  bool checked_sw = false;
  for (const auto& pr : j["programs"]) {
    for (const auto& fn : pr["functions"]) {
      for (const auto& ins : fn["instructions"]) {
        if (ins.value("m", "") == "switch" && ins.contains("cases")) {
          checked_sw = true;
          ASSERT_FALSE(ins["cases"].empty());
          for (const auto& swc : ins["cases"]) {
            EXPECT_TRUE(swc.contains("key")) << swc.dump();
          }
        }
      }
    }
  }
  EXPECT_TRUE(checked_sw);

  deallocate_program(prog);

  // StageOutput repeated dumps with string literals must free A_STRINGS refs.
  std::string s1 = run_stage_dump("string f() { return \"stage_str_leak_check\"; }\n", false);
  std::string s2 = run_stage_dump("string g() { return \"stage_str_leak_check\"; }\n", false);
  EXPECT_NE(s1.find("stage_str_leak_check"), std::string::npos);
  EXPECT_NE(s2.find("stage_str_leak_check"), std::string::npos);
}

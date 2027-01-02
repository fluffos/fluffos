%{
/*
 * lexer.l — Flex scanner for the LPC lexer.
 *
 * This is the driver's ONE scan over LPC source: preprocessing is part of
 * lexing, not a separate pass. The main
 * file's content IS the base buffer (lpc_lex_set_source); macro
 * splices and #include contents are in-memory buffers pushed on Flex's
 * buffer stack. Every byte is read exactly once, one token's worth of
 * work at a time, one yylex() pull per parser token.
 *
 * Whitespace, comments, operators/punctuation, numeric literals,
 * identifiers, '(' compound tokens (array/mapping/function-pointer open),
 * function-pointer $N params, char literals, and string literals are all
 * matched natively by Flex's DFA (several via exclusive start conditions
 * -- SC_CHAR_BODY/SC_CHAR_CLOSE, SC_BLOCK_COMMENT, SC_STRING_BODY,
 * SC_TEMPLATE_BODY).
 *
 * Preprocessor directives are one anchored rule capturing the whole '#'
 * line, dispatched to lexer_rules_pp.cc (macro table, #if conditional
 * stack + the SC_COND_SKIP dead-branch mode, #include as a pushed buffer
 * holding the file's whole content -- see lexer_utils.cc's
 * lpc_lex_handle_include -- #pragma/#line applied in place).
 * Macro EXPANSION happens at identifier-resolution time
 * (lpc_lex_resolve_identifier in lexer_utils.cc): the expanded body is
 * pushed as a fresh Flex buffer (lpc_lex_push_string_buffer, defined in
 * this file's trailer), the helper returns LPC_TOKEN_RESCAN (no token),
 * and the identifier rule falls through so the SAME yylex() frame keeps
 * scanning the pushed body; the buffer pops back to the parent at its
 * <<EOF>>. Nesting is therefore iterative -- one Flex buffer per level,
 * no C-stack recursion -- bounded by kLpcMaxExpansionNesting (65535).
 * A name matching any LIVE expansion buffer resolves as a plain
 * identifier (buffer-lifetime self-reference guard, C-preprocessor
 * style). Expansion provenance for diagnostics is one frame per live
 * expansion buffer (see lexer_utils.cc). Because string/template/char
 * bodies are scanned by their own start conditions and never reach
 * identifier resolution, "no macro expansion inside strings" falls out
 * for free.
 *
 * Only heredocs and main-file EOF still trigger explicit Flex rules that
 * call into standalone parse*() helpers in lexer_utils.cc -- a heredoc's
 * closing terminator is supplied at compile time by the LPC source itself
 * (e.g. "@END ... END"), not known until then, so it can't be expressed
 * as a static Flex pattern. Those helpers (and the macro-argument
 * collector) read through Flex itself via lpc_lex_getc() -- a thin
 * wrapper over the generated yyinput() -- so they drain Flex's own buffer
 * before touching fresh input, and no rewind/flush choreography is needed
 * around them. Only genuinely invalid
 * input reaches the catch-all `.` rule at the bottom.
 *
 * Include order: grammar_rules.h MUST come before grammar.autogen.h
 * because grammar.autogen.h references decl_t / func_block_t from it.
 *
 * Buffer management is entirely Flex-native: the base buffer bulk-reads
 * the main file as the base in-memory buffer; splices (macro expansions, pushbacks
 * of probed bytes) and #include contents are pushed as in-memory buffers
 * on the buffer STACK, each popped at its own <<EOF>> (or drained through
 * lpc_lex_getc()); the parent buffer's position is preserved by Flex's
 * own bookkeeping, so no rewind/flush choreography exists anywhere.
 */
#include "base/std.h"

#include <cstdlib>
#include <string>

#include "compiler/internal/compiler.h"
#include "compiler/internal/lexer.h"
#include "compiler/internal/grammar_rules.h"
#include "compiler/internal/grammar.autogen.h"
#include "compiler/internal/lexer_rules.h"
#include "compiler/internal/lexer_rules_pp.h"
#include "efuns.autogen.h"

// %option array sizes yytext as char[YYLMAX]. The generated default (8K)
// was unreachable while the old ring buffer capped physical lines at
// MAXLINE (4K); with that cap gone, give every token the same 64K
// headroom the ring gave a whole compile unit, and route the overflow
// into a graceful compile abort instead of flex's stock exit(2) -- see
// lpc_lex_fatal (compiler.cc). (Bounding the run patterns with {1,4096}
// repeats was tried and reverted: flex expands bounded repeats by
// duplicating DFA states, ballooning the generated scanner to over a
// million lines.) The #undef silences flex's own default definition
// (8192, emitted earlier in the generated file) -- a redefine warning
// now that CI regenerates the scanner on every platform.
#ifdef YYLMAX
#undef YYLMAX
#endif
#define YYLMAX 65536
#define YY_FATAL_ERROR(msg) lpc_lex_fatal(msg)

// Column tracking (Phase 8.1): %option yylineno does NOT maintain
// yycolumn -- convention is to do it in YY_USER_ACTION. The matched
// token's START column is snapshotted into the scanner context for
// diagnostics (clang's caret points at the construct's start), then the
// running column advances past the match -- recomputed from the last
// newline for matches that contain one. Like yylineno, yycolumn is
// per-buffer storage (yy_bs_column), so expansion/include pushes isolate
// and restore columns automatically. Tabs count as one column; rendering
// decides display width. EOF pseudo-actions bypass YY_RULE_SETUP, so this
// never runs with stale yyleng.
#define YY_USER_ACTION                                        \
  yyextra->token_start_column = yycolumn;                     \
  /* Write through THIS frame's own parameter, never the yylloc  \
   * macro (yyg->yylloc_r): a nested yylex() -- the #if evaluator \
   * pulls -- repoints yylloc_r at its own shorter-lived location \
   * and the suspended outer frame would write through the stale  \
   * pointer (ASan stack-use-after-return). */                    \
  yylloc_param->first_line = yylloc_param->last_line = current_line; \
  yylloc_param->first_column = yycolumn + 1;                  \
  {                                                           \
    /* Walk back to just past the match's last newline. A      \
     * pointer, not a signed index: never below yytext, and     \
     * nothing for an analyser to read as a negative index      \
     * (Coverity CID 1690752 flagged the index form). */        \
    const char* const uac_end_ = yytext + yyleng;             \
    const char* uac_p_ = uac_end_;                            \
    while (uac_p_ != yytext && uac_p_[-1] != '\n') {          \
      --uac_p_;                                               \
    }                                                         \
    if (uac_p_ != yytext) {                                   \
      yycolumn = static_cast<int>(uac_end_ - uac_p_);         \
    } else {                                                  \
      yycolumn += yyleng;                                     \
    }                                                         \
  }                                                           \
  yylloc_param->last_column = yycolumn;

// yyless() adjusts yylineno for returned newlines but NOT yycolumn; every
// yyless() in the rules goes through this wrapper, which rewinds the
// column to just past the kept prefix (all call sites keep a newline-free
// prefix -- "(" or nothing). The returned text is then re-matched and
// re-counted by YY_USER_ACTION as usual.
#define LPC_YYLESS(n)                                   \
  do {                                                  \
    yycolumn = yyextra->token_start_column + (n);       \
    yyless(n);                                          \
  } while (0)

// All template/string states moved to struct compiler_context_t in lexer.h

// Roughly matches the old MAXLINE-based "String too long" cap. Called
// after every append to str_accum below, not just the bulk-growth ones
// (ordinary-run/raw-newline): the original's cap counted every outer
// iteration -- one escape sequence or one raw character each -- so a
// string built entirely out of short escapes (e.g. thousands of "\n")
// must hit the same cap a long run of ordinary text would. The check +
// recovery logic lives in lpc_lex_accum_overflow() (lexer_rules.cc, see
// its header comment); only this skeleton stays a macro, because it must
// `return` out of whichever Flex rule invokes it and BEGIN() is private
// to the generated scanner.
#define STR_CHECK_OVERFLOW()                                              \
  do {                                                                    \
    int lpc_str_tok_ = lpc_lex_accum_overflow(yyscanner, yylval_param,    \
                                              YY_START == SC_TEMPLATE_BODY); \
    if (lpc_str_tok_) {                                                   \
      BEGIN(INITIAL);                                                     \
      return lpc_str_tok_;                                                \
    }                                                                     \
  } while (0)

// YY_INPUT: constant EOF. EVERY input -- the main file included -- is an
// in-memory buffer installed via yy_scan_bytes (lpc_lex_set_source for
// the base, lpc_lex_push_string_buffer for splices/includes), and those
// buffers never request a refill (yy_fill_buffer == 0). The only buffer
// that could ever call here is the defensive placeholder base in
// lpc_lex_push_string_buffer; report end-of-input for it.
#define YY_INPUT(buf, result, max_size) \
    (void)(buf); (void)(max_size); result = 0;

// Defined in the trailer below (uses the generated yyinput()).


%}

%option noyywrap nounput nodefault
%option noyyalloc noyyfree noyyrealloc
    /* No never-interactive: every buffer here is in memory and already
     * non-interactive (yy_scan_buffer sets that, and the one yy_create_buffer
     * below pins it), so the option only chose flex's code path. Since flex
     * 2.6.5 that path is broken (westes/flex#885): when a NUL has no
     * transition, the skeleton no longer backs up to the last accepting
     * position (it tests M4_NOT_MODE_INTERACTIVE, which flex never defines),
     * so the token before a NUL swallows it and the embedded-NUL rule below
     * never fires. */
%option 8bit
%option array
%option reentrant
%option bison-bridge
%option bison-locations
%option stack
%option yylineno
%option extra-type="struct compiler_context_t *"

WS          [ \t\r\n\v\f]
WS_NO_NL    [ \t\r\v\f]

/* SC_CHAR_BODY / SC_CHAR_CLOSE: character literal 'c' -- exactly one body
 * char/escape, then a closing quote. See the "'" rule below.
 * SC_BLOCK_COMMENT: a C-style block comment. Unlike heredocs, the closing
 * delimiter is fixed (not a runtime-supplied terminator), so this is a good
 * native-Flex fit despite scanning an unbounded body. Entered via
 * yy_push_state()/left via yy_pop_state() (%option stack) rather than a
 * plain BEGIN(), so any state that should tolerate an embedded comment can
 * reuse it and automatically resume wherever it was, instead of needing
 * its own copy of the comment rules or hand-rolled "return to" tracking.
 * See the block-comment open rule below.
 * SC_STRING_BODY: a double-quoted string literal. Like block comments, the
 * closing delimiter is fixed; unlike comments, the preprocessor does NOT
 * strip these before the lexer sees them (it only skips over quoted text
 * to avoid macro-expanding inside it), so this one is a genuinely reached
 * part of the grammar. See the '"' open rule below.
 * SC_TEMPLATE_BODY: a backtick template literal `...${expr}...`. Scans the
 * literal-text fragment between backtick/interpolation boundaries the same
 * way SC_STRING_BODY does; the interpolated expr itself is scanned by the
 * ordinary top-level rules (Flex returns to INITIAL for it), with '{'/'}'
 * brace-depth tracking (on the plain '{'/'}' rules below) to find the
 * matching '}' that ends the interpolation and resumes SC_TEMPLATE_BODY.
 * A backtick literal with no interpolation at all is returned as a plain
 * L_STRING instead, so it folds into ordinary string concatenation. See
 * the "`" open rule below and template_nesting/template_brace_depth above.
 * SC_HEREDOC_TERM: the "@"/"@@" prefix and terminator identifier of a
 * heredoc (e.g. "@END" in "@END\nbody\nEND\n"). Only this *opening* piece
 * is native -- the heredoc *body* is matched against the terminator at
 * runtime (the terminator is supplied by the LPC source itself, not known
 * until compile time), which structurally can't be a static Flex pattern,
 * so that part stays a hand-written helper (parseHeredoc() in
 * lexer_utils.cc, reading the body line-by-line through lpc_lex_getc()).
 * See the heredoc rules below.
 *
 * SC_COND_SKIP: inside a false #if/#ifdef branch -- lines are consumed
 * without tokenizing, watching only for the nested/closing conditional
 * directives. See the directive rules below.
 * SC_DIRECTIVE -> SC_DIRECTIVE_WORD -> SC_DIRECTIVE_DATA: a '#' line
 * is three phases, and a comment or backslash-continuation is legal
 * in every gap (and inside the data). SC_DIRECTIVE is the header
 * (whitespace after '#'). SC_DIRECTIVE_WORD is the keyword
 * (`define` / `if` / `include` / ...), which may itself be split by
 * `\\\n`. SC_DIRECTIVE_DATA is the payload and is allowed to span
 * physical lines the same way -- `\\\n` and a block comment that
 * closes later (#1236) do not end it. Splice is first (C phase 2):
 * `\\\n` is dropped before a comment-open is decided, so a slash
 * held across a continuation still opens a comment, and a '//'
 * comment runs to the logical newline. SC_DIRECTIVE_SLASH holds that
 * pending slash; SC_DIRECTIVE_LINE_COMMENT is the '//' tail. A '"'
 * or '`' in the data pushes SC_DIRECTIVE_STRING / SC_DIRECTIVE_TEMPLATE
 * so comment markers inside a literal cannot match the comment rules
 * (#1382). A raw newline still ends the directive: an unterminated
 * quote is not a spanning literal. */
%x SC_CHAR_BODY
%x SC_CHAR_CLOSE
%x SC_BLOCK_COMMENT
%x SC_STRING_BODY
%x SC_TEMPLATE_BODY
%x SC_HEREDOC_TERM
%x SC_HEREDOC_AFTER_TERM
%x SC_COND_SKIP
%x SC_DIRECTIVE
%x SC_DIRECTIVE_WORD
%x SC_DIRECTIVE_DATA
%x SC_DIRECTIVE_SLASH
%x SC_DIRECTIVE_LINE_COMMENT
%x SC_DIRECTIVE_STRING
%x SC_DIRECTIVE_TEMPLATE

%%

    /* Embedded NUL bytes: LPC source is text -- a raw 0x00 anywhere in the
     * input is corrupt or crafted, never legitimate. It also cannot be left
     * to the ordinary rules: Flex scans an in-buffer NUL through its
     * end-of-buffer machinery (yy_try_NUL_trans/yy_get_previous_state), and
     * when the DFA state preceding the NUL has no NUL transition that
     * machinery falls back to yy_last_accepting_state -- which the forward
     * scan has just clobbered with the end-of-buffer PSEUDO-accepting state
     * (accept value YY_END_OF_BUFFER); for a 0-2 character token prefix the
     * re-walk in yy_get_previous_state() records no real accepting state
     * either (it only records states BEFORE each prefix character), so the
     * scanner re-enters the same YY_END_OF_BUFFER action with identical
     * pointers forever -- the AFL-found compiler hang, minimized to any
     * byte followed by a NUL. The fix is the one flex itself provides:
     * make sure a RULE can always match the NUL so yy_try_NUL_trans()
     * succeeds. The two optional (.|\n) arms give every 0-, 1- and
     * 2-character token prefix a NUL transition -- exactly the prefixes
     * whose re-walk can record no accepting state (any longer prefix has
     * an accepting interior state: every single character starts an
     * accepting state in every start condition except a backslash in the
     * string/template/char escape states, and after that backslash every
     * "\c" pair is accepted by an escape rule). Placed FIRST so it wins
     * every same-length tie: a NUL is reported as an error in every start
     * condition, never absorbed (the negated character classes below all
     * exclude \x00 for the same reason; only the preprocessor-directive
     * line rule deliberately still absorbs NULs so its whole-line capture
     * stays intact -- lpc_lex_on_directive() rejects those). This pattern
     * can never match NUL-free input (it must end in the NUL), so it is
     * invisible to every legitimate compile; progress is guaranteed
     * because every match consumes at least the NUL itself. */
<*>(.|\n)?(.|\n)?\x00 {
          lpc_lex_count_newlines(yytext, yyleng);
          lexerror("Illegal embedded NUL byte (0x00) in source");
        }

{WS_NO_NL} { /* ignore */ }
\n          { lpc_lex_newline(yyscanner); }
"\\"\r?\n   { lpc_lex_newline(yyscanner); }

    /* SC_BLOCK_COMMENT is a reusable sub-scan: entered via yy_push_state()
     * / left via yy_pop_state() (%option stack), not a plain BEGIN(), so
     * whichever state had a comment-open in it gets control back where it
     * left off, instead of each needing its own copy of these rules.
     * THE LITERAL AND COMMENT RULES HERE ARE MIRRORED BY HAND in
     * lexer_scan.h -- teach it any new form, or #1362 recurs (AGENTS.md). */
"/*"    { yy_push_state(SC_BLOCK_COMMENT, yyscanner); }
"//"[^\n\x00]*  { /* line comment; trailing newline handled by the \n rule */ }

    /* Block comment body: matched natively, no outp access. A lone slash
     * is kept out of the ordinary-run pattern below (it gets its own rule
     * instead) so that a nested comment-open sequence starting right after
     * some other character is still recognized as its own two-character
     * unit and triggers the warning, rather than the slash being swept up
     * together with the preceding character by the catch-all run. */
<SC_BLOCK_COMMENT>"/*"      { if (lpc_lex_emitting()) yywarn("/* found in comment."); }
<SC_BLOCK_COMMENT>"*"+"/"   { yy_pop_state(yyscanner); }
<SC_BLOCK_COMMENT>"*"+      { /* run of '*' not (yet) followed by the closing '/' */ }
<SC_BLOCK_COMMENT>\n        { lpc_lex_newline(yyscanner); }
<SC_BLOCK_COMMENT>[^*/\n\x00]+  { /* ordinary comment text */ }
<SC_BLOCK_COMMENT>"/"       { /* lone slash, not the start of a nested comment-open */ }
<SC_BLOCK_COMMENT><<EOF>>   {
              /* Every state-specific <<EOF>> rule pops a drained pushed
               * buffer first (lpc_lex_pop_splice_if_any) and keeps
               * scanning in the same start condition -- the construct
               * simply continues into the parent buffer's bytes. Only
               * genuine end-of-input is the error/finalize case. */
              if (!lpc_lex_pop_splice_if_any(yyscanner)) {
                lexerror("End of file in a comment");
                yy_pop_state(yyscanner);
              }
            }

"0"[xX][0-9a-fA-F](_?[0-9a-fA-F])* { yyextra->is_char_literal = false; return lpc_lex_number_hex(yylval_param, yytext, yyleng); }
"0"[bB][01](_?[01])* { yyextra->is_char_literal = false; return lpc_lex_number_bin(yylval_param, yytext, yyleng); }
[0-9](_?[0-9])*"."(_?[0-9])+([eE][+-]?[0-9](_?[0-9])*)? { return lpc_lex_number_real(yylval_param, yytext, yyleng); }
[0-9](_?[0-9])*"."[eE][+-]?[0-9](_?[0-9])* { return lpc_lex_number_real(yylval_param, yytext, yyleng); }
%{
    /* Exponent WITHOUT a fraction ("1e3", "2E-5") is a float too. The
     * mandatory [eE] keeps this clear of integers, identifiers ("e3"
     * alone is an identifier; "1e" with no exponent digits falls back
     * to NUMBER(1) IDENT(e)), and the "1..5" range split. */
%}
[0-9](_?[0-9])*[eE][+-]?[0-9](_?[0-9])* { return lpc_lex_number_real(yylval_param, yytext, yyleng); }
%{
    /* A trailing '.' with no fraction digits (e.g. "1.") is still a valid
     * float (including at EOF of a macro expansion buffer like #define ONE 1.).
     * Match integer + ".." explicitly as a longer alternative that rewinds ".."
     * so "1..5" stays NUMBER(1) RANGE NUMBER(5). */
%}
[0-9](_?[0-9])*".." {
          yyextra->is_char_literal = false;
          LPC_YYLESS(yyleng - 2);
          yylloc_param->last_column = yycolumn;
          return lpc_lex_number_dec(yylval_param, yytext, yyleng);
        }
[0-9](_?[0-9])*"." { return lpc_lex_number_real(yylval_param, yytext, yyleng); }
[0-9](_?[0-9])* { yyextra->is_char_literal = false; return lpc_lex_number_dec(yylval_param, yytext, yyleng); }

    /* Note: '##' token pasting exists only INSIDE macro bodies (resolved
     * by substitute() before a body is ever spliced into the input); a
     * bare '##' in ordinary code is invalid and falls through to the '.'
     * catch-all like any other illegal character.
     *
     */
[a-zA-Z_][a-zA-Z0-9_]* {
          int tok = lpc_lex_resolve_identifier(yylval_param, yylloc_param, yyscanner);
          if (tok != LPC_TOKEN_RESCAN) return tok;
          /* The identifier was a macro reference: its expansion (possibly
           * empty) was pushed as a fresh buffer and no token was produced.
           * Fall through and keep scanning in THIS yylex() frame -- same
           * pattern as the <<EOF>> buffer pops below. Nesting is iterative
           * (one Flex buffer per level, no C-stack frame), which is what
           * lets expansion chains kLpcMaxExpansionNesting deep work. */
        }

    /* String literals: fully native via SC_STRING_BODY, no outp access.
     * Escapes are decoded rule-by-rule into str_accum (declared above) as
     * they're matched; the scratchpad allocation happens once, at the
     * closing quote. Two intentional deviations from the original
     * hand-written version (an
     * embedded-NUL quirk on octal \8/\9, and simplified error messages on
     * a handful of malformed \u/\U corners) and one fixed-as-a-side-effect
     * inconsistency (\u/\U now decode the same way regardless of string
     * length, where the original silently stopped decoding them past the
     * first 255 bytes of a string). */
\"      { yyextra->str_accum.clear(); BEGIN(SC_STRING_BODY); }

    /* Template literals `...${expr}...`: the literal-text fragments are
     * scanned natively via SC_TEMPLATE_BODY, sharing SC_STRING_BODY's
     * escape-decoding rules below wherever the two genuinely agree (every
     * rule tagged <SC_STRING_BODY,SC_TEMPLATE_BODY> or joined with the "|"
     * same-action continuation is reused, not duplicated); only the
     * pieces that differ get their own rule -- the delimiter itself, the
     * plain-text-run/bare-newline handling (a template strips bare
     * newlines instead of preserving them), '$'/backtick-vs-quote escapes,
     * and \u/\U (template literals don't support them -- see
     * docs/lpc/types/strings.md). "${" ends the fragment and hands control
     * back to INITIAL to scan the interpolated expression (the matching
     * '}' is found via the brace-depth tracking on the plain '{'/'}' rules
     * further below). */
`      {
          yyextra->str_accum.clear();
          yyextra->template_stack.push_back(
              TemplateFrame{0, lpc_lex_include_depth(), false, false});
          BEGIN(SC_TEMPLATE_BODY);
        }

<SC_STRING_BODY>\r\n {
          lpc_lex_newline(yyscanner);
          yyextra->str_accum += '\n';
          STR_CHECK_OVERFLOW();
        }
    /* Template CRLF is dropped entirely (no append) -- NOT shared with the
     * string rule above, which preserves it as a lone '\n'; this is the
     * two-character-match counterpart to the bare-\n rule below, both
     * following the "bare newline removed, not preserved" template rule.
     * Genuinely distinct action, not just a distinct pattern, so a plain
     * <SC_STRING_BODY,SC_TEMPLATE_BODY> tag would be wrong here. */
<SC_TEMPLATE_BODY>\r\n { lpc_lex_newline(yyscanner); }
<SC_STRING_BODY>[^\\\"\r\n\x00]+ |
<SC_TEMPLATE_BODY>[^\\`$\r\n\x00]+ {
          yyextra->str_accum.append(yytext, yyleng);
          STR_CHECK_OVERFLOW();
        }
<SC_STRING_BODY>\n {
          lpc_lex_newline(yyscanner);
          yyextra->str_accum += '\n';
          STR_CHECK_OVERFLOW();
        }
<SC_TEMPLATE_BODY>\n { lpc_lex_newline(yyscanner); /* newlines are removed, not preserved */ }
<SC_STRING_BODY,SC_TEMPLATE_BODY>\r { yyextra->str_accum += '\r'; STR_CHECK_OVERFLOW(); }
<SC_TEMPLATE_BODY>"$"  { yyextra->str_accum += '$'; STR_CHECK_OVERFLOW(); }
<SC_STRING_BODY>"\""   {
          BEGIN(INITIAL);
          return lpc_lex_string_close(yyscanner, yylval_param);
        }
<SC_TEMPLATE_BODY>"${" {
          BEGIN(INITIAL);
          return lpc_lex_template_head_or_middle(yyscanner, yylval_param);
        }
<SC_TEMPLATE_BODY>`      {
          BEGIN(INITIAL);
          return lpc_lex_template_tail_or_string(yyscanner, yylval_param);
        }
<SC_STRING_BODY,SC_TEMPLATE_BODY><<EOF>> {
          if (!lpc_lex_pop_splice_if_any(yyscanner)) {
            lexerror(YY_START == SC_TEMPLATE_BODY ? "End of file in template literal"
                                                   : "End of file in string");
            if (YY_START == SC_TEMPLATE_BODY && !yyextra->template_stack.empty()) {
              yyextra->template_stack.pop_back();
            }
            BEGIN(INITIAL);
            // At the end of an #include'd file or #if expression buffer the literal
            // ends with the buffer and scanning goes on: the INITIAL <<EOF>> rule
            // pops back cleanly. Only the end of all input ends the scan.
            if (lpc_lex_top_buffer_kind() != LPC_BUF_INCLUDE &&
                lpc_lex_top_buffer_kind() != LPC_BUF_IF_EXPR) {
              return YYEOF;
            }
          }
        }

<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\\r\n" { lpc_lex_newline(yyscanner); }
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\\n"  { lpc_lex_newline(yyscanner); }
    /* Simple one-character escapes, all decoded through the one shared
     * table (lpc_lex_simple_escape, lexer_rules.cc). Which escapes each
     * context RECOGNIZES is expressed by these per-context character
     * classes -- e.g. \` in a plain string still falls to the
     * unknown-escape rule below with its warning -- but the decode mapping
     * itself exists exactly once for string, template, AND char-literal
     * bodies. */
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\"[ntrbae\\] |
<SC_STRING_BODY>"\\\"" |
<SC_TEMPLATE_BODY>"\\"[`$] {
          yyextra->str_accum += static_cast<char>(lpc_lex_simple_escape(yytext[1]));
          STR_CHECK_OVERFLOW();
        }
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\"[0-7]+ {
          lpc_lex_append_octal_escape(yyscanner, yytext, YY_START == SC_TEMPLATE_BODY);
          STR_CHECK_OVERFLOW();
        }
    /* Deviation from the original (documented in the migration plan): '\8'
     * and '\9' aren't valid octal digits. The original's strtoll() there
     * consumed zero characters and left them unconsumed, which -- via a
     * chain of implicit fallthrough -- appended a NUL byte to the string
     * followed by a literal '8'/'9', an obscure and almost certainly
     * unintended embedded-NUL quirk. Reported directly as an error here
     * instead of replicating that. */
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\"[89]  {
          lpc_lex_append_bad_octal_escape(yyscanner, YY_START == SC_TEMPLATE_BODY);
        }
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\x"[0-9a-fA-F]+ {
          lpc_lex_append_hex_escape(yyscanner, yytext, YY_START == SC_TEMPLATE_BODY);
          STR_CHECK_OVERFLOW();
        }
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\x"   {
          lpc_lex_append_bad_hex_escape(yyscanner, YY_START == SC_TEMPLATE_BODY);
          STR_CHECK_OVERFLOW();
        }
    /* \uXXXX\uYYYY: a UTF-16 surrogate pair, matched and decoded as one
     * unit (the lead's second hex digit is 8-B, the trail's is C-F --
     * exactly the D800-DBFF / DC00-DFFF ranges). Ordered before the lone
     * "\uXXXX" rule below only for readability; Flex's longest-match rule
     * already prefers this 12-character form over the 6-character one
     * whenever both could apply. String-only: template literals don't
     * support \u/\U. */
<SC_STRING_BODY>"\\u"[dD][89abAB][0-9a-fA-F][0-9a-fA-F]"\\u"[dD][c-fC-F][0-9a-fA-F][0-9a-fA-F] {
          lpc_lex_append_unicode_pair_escape(yyscanner, yytext);
          STR_CHECK_OVERFLOW();
        }
    /* A lone \uXXXX not part of a valid pair above: either a genuine
     * single (non-surrogate) code point, or a malformed/unpaired
     * surrogate. Deviation from the original (documented in the migration
     * plan): several of the original's distinct error messages for the
     * different ways a surrogate can fail to pair up are consolidated
     * into these two -- nobody writes malformed surrogate pairs on
     * purpose, and both still report a clear error and recover. */
<SC_STRING_BODY>"\\u"[0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F] {
          lpc_lex_append_unicode_escape(yyscanner, yytext);
          STR_CHECK_OVERFLOW();
        }
<SC_STRING_BODY>"\\u"   { lexerror("Illegal unicode sequence."); }
<SC_STRING_BODY>"\\U"[0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F][0-9a-fA-F] {
          lpc_lex_append_long_unicode_escape(yyscanner, yytext, yyleng);
          STR_CHECK_OVERFLOW();
        }
<SC_STRING_BODY>"\\U"   { lexerror("Illegal unicode sequence."); }
<SC_STRING_BODY,SC_TEMPLATE_BODY>"\\".   {
          lpc_lex_append_unknown_escape(yyscanner, yytext, YY_START == SC_TEMPLATE_BODY);
          STR_CHECK_OVERFLOW();
        }

    /* Character literals 'c': fully native via two exclusive start
     * conditions -- SC_CHAR_BODY matches exactly one escape sequence or raw
     * byte, SC_CHAR_CLOSE then requires the closing quote. No outp access
     * at all: unlike strings/heredocs, a char literal's body is exactly one
     * grammar unit, so there's no scratchpad allocator or multi-byte
     * accumulation for Flex to sidestep. */
"'"                     { BEGIN(SC_CHAR_BODY); }
    /* Simple escapes decode through the same shared table as
     * string/template bodies (lpc_lex_simple_escape); char literals
     * recognize the ['"] quotes that strings/templates warn about, per
     * this rule's character class. */
<SC_CHAR_BODY>"\\"[ntrbae'"\\] {
          yylval_param->number = lpc_lex_simple_escape(yytext[1]);
          BEGIN(SC_CHAR_CLOSE);
        }
<SC_CHAR_BODY>"\\"[0-7]+ { yylval_param->number = lpc_lex_char_octal_escape(yytext); BEGIN(SC_CHAR_CLOSE); }
<SC_CHAR_BODY>"\\"[89]  {
          // Deviation from the original hand-written scanner (documented in
          // historical note): '\8'/'\9' aren't valid octal, so
          // the original's strtoll() there consumed zero digits and fell
          // through to its "missing closing quote" check, reporting the
          // same "Illegal character constant" error by a different path.
          // Reported directly here instead of replicating that fallthrough.
          lexerror("Illegal character constant");
          yylval_param->number = 0;
          BEGIN(SC_CHAR_CLOSE);
        }
<SC_CHAR_BODY>"\\x"[0-9a-fA-F]+ { yylval_param->number = lpc_lex_char_hex_escape(yytext); BEGIN(SC_CHAR_CLOSE); }
<SC_CHAR_BODY>"\\x"     { yylval_param->number = lpc_lex_char_bad_hex_escape(); BEGIN(SC_CHAR_CLOSE); }
<SC_CHAR_BODY>"\\\r\n" |
<SC_CHAR_BODY>"\\\n"    {
          yylval_param->number = '\n';
          lpc_lex_newline(yyscanner);
          BEGIN(SC_CHAR_CLOSE);
        }
<SC_CHAR_BODY>"\\".     { yylval_param->number = lpc_lex_char_unknown_escape(yytext); BEGIN(SC_CHAR_CLOSE); }
    /* Matches the original's unconditional raw-byte fallback: any
     * non-backslash byte is the body char, including a literal quote (an
     * empty-looking char literal treats the immediate closing quote as the
     * body, then fails the following closing-quote check) or a literal
     * embedded newline (current_line is NOT incremented here -- only an
     * escaped newline counts as a line break, matching upstream). */
<SC_CHAR_BODY>[^\\\x00]     {
          yylval_param->number = static_cast<unsigned char>(yytext[0]);
          BEGIN(SC_CHAR_CLOSE);
        }
<SC_CHAR_CLOSE>"'"     {
          BEGIN(INITIAL);
          reinterpret_cast<compiler_context_t *>(yyget_extra(yyscanner))->is_char_literal = true;
          return L_NUMBER;
        }
    /* The three ways a char literal fails to close share one recovery
     * (lpc_lex_char_error: report, zero yylval_param->number, return L_NUMBER).
     * The zeroing matters even at EOF -- the original's closing-quote
     * check reset the value on ANY failure, and refill_buffer()'s
     * synthesized trailing newline means a source of just "'" reaches
     * <SC_CHAR_CLOSE><<EOF>> with yylval_param->number already set to '\n' by
     * the body rule (real bug found in self-review: it leaked through as
     * 10 instead of 0). The non-EOF failure pushes the offending byte
     * back for the next scan, matching the original. */
<SC_CHAR_BODY><<EOF>>  {
          if (!lpc_lex_pop_splice_if_any(yyscanner)) {
            yyextra->is_char_literal = false;
            BEGIN(INITIAL);
            return lpc_lex_char_error(yylval_param);
          }
        }
<SC_CHAR_CLOSE><<EOF>> {
          if (!lpc_lex_pop_splice_if_any(yyscanner)) {
            yyextra->is_char_literal = false;
            BEGIN(INITIAL);
            return lpc_lex_char_error(yylval_param);
          }
        }
<SC_CHAR_CLOSE>.|\n    {
          yyextra->is_char_literal = false;
          LPC_YYLESS(0);
          BEGIN(INITIAL);
          return lpc_lex_char_error(yylval_param);
        }

    /* $N function-pointer parameters: fully native -- this token's
     * grammar (an optional run of digits) needs no helper beyond decoding
     * the number. */
"$"[0-9]+ {
          int result = lpc_lex_function_param(yylval_param, yytext, yyleng, yyscanner);
          if (result != kLpcLexFunctionParamRetry) return result;
          /* Over-long $N (reported): no token produced; keep scanning in
           * THIS yylex() frame. Error reporting stops after a few parse
           * errors but scanning does not, so the old recursive-yylex
           * retry let a run of consecutive bad $N tokens nest a C-stack
           * frame each. */
        }
"$"     { return lpc_lex_function_param(yylval_param, yytext, yyleng, yyscanner); }

    /* '(' compound tokens, reduced by 9.1/9.2 to just "(:" (one
     * function-pointer-open token; the named-vs-anonymous split lives in
     * the grammar) plus its "(::" longest-match guard. Array "({" and mapping "([" literals are
     * ORDINARY '(' '{' / '(' '[' token pairs now -- the grammar pairs
     * them (their closers always were separate '}' ')' tokens),
     * whitespace between flows through the normal rules, and the plain
     * '{' rule's template-brace tracking covers the array-literal case
     * with no special-casing. */
"("{WS}*"::" {
          // '(' followed by the "::" scope operator, not a function-pointer
          // open. Put everything but '(' back -- whitespace included -- and
          // let "::" scan as its own L_COLON_COLON token next; Flex's own
          // whitespace/newline rules re-tokenize any pushed-back whitespace.
          LPC_YYLESS(1);
          return '(';
        }
"("{WS}*":" {
          /* 9.2: "(:" is one token; the named-vs-anonymous split lives in
           * the GRAMMAR now (shift-preference on the ':'/',' lookahead
           * after a defined name). Only push a parser function context when
           * driven by Bison (kNormalParse), never in #if or token dumps. */
          lpc_lex_count_newlines(yytext, yyleng);
          if (yyextra->scan_mode == LpcScanMode::kNormalParse) {
            push_function_context();
          }
          return L_FUNCTION_OPEN;
        }
"("     { return '('; }


    /* Preprocessor directives -- ONE anchored rule, serving BOTH scan
     * modes (emit and SC_COND_SKIP dead-branch), captures the whole
     * logical line ('#' first on its line, backslash-continuations folded
     * in) and hands it to lpc_lex_on_directive() in lexer_rules_pp.cc,
     * which parses the line once and does everything: #define/#undef
     * mutate the session macro table, #if/#ifdef/#elif/#else/#endif drive
     * the conditional stack, #include pushes onto the input-source stack,
     * #pragma/#line/#error/#warn/#echo apply immediately; in skip mode it
     * only tracks conditional nesting and dispatches the directive that
     * ends the dead branch (dead code is consumed by the SC_COND_SKIP
     * rules below without being tokenized -- it may be syntactically
     * invalid on purpose). The returned action is the only thing left for
     * this rule to do: the start-condition transition. Because this is
     * the one and only scan -- there is no separate preprocessor pass
     * anymore -- applying each directive's effect right here IS
     * position-correct by construction: a mid-file `#pragma no_warnings`
     * affects exactly the code after it, and a #line reset lines up with
     * the token stream, with a single current_line counter that nothing
     * else fights.
     */
<INITIAL,SC_COND_SKIP>^[ \t]*"#" {
    /* A directive is scanned, not captured-then-repaired. C does this
     * as phases 2 (backslash-newline splice), 3 (comments -> space),
     * then 4 (the '#' line). We do the same in one scan: three start
     * conditions, comments and '\\\n' legal in every gap, payload in
     * SC_DIRECTIVE_DATA allowed to span physical lines. The text handed
     * to lpc_lex_on_directive is still one logical line -- the same
     * bytes the old single-state soup accumulated -- so existing
     * #define / #if / #include parsing does not change. */
    yyextra->directive_accum.assign(yytext, yyleng);
    yyextra->directive_line = current_line;
    yyextra->directive_template_braces.clear();
    yy_push_state(SC_DIRECTIVE, yyscanner);
}

    /* Comments are whitespace (C phase 3), folded HERE. Splice is first
     * (C phase 2): a slash is held until the next non-continuation byte
     * so a comment-open split by a backslash-newline is still a comment,
     * and a '//' tail runs to the logical newline. The block form reuses
     * SC_BLOCK_COMMENT so a comment that closes on a LATER line (#1236)
     * costs nothing special and does not end the directive. A comment
     * after the keyword ends the word (a comment is a space, so define
     * glued to FOO via a comment is `define` then payload `FOO`, never
     * the keyword `defineFOO`). BEGIN before the pending-slash push so
     * a word-ending comment returns to DATA. */
<SC_DIRECTIVE,SC_DIRECTIVE_DATA>"/" {
    yy_push_state(SC_DIRECTIVE_SLASH, yyscanner);
}
<SC_DIRECTIVE_WORD>"/" {
    BEGIN(SC_DIRECTIVE_DATA);
    yy_push_state(SC_DIRECTIVE_SLASH, yyscanner);
}
<SC_DIRECTIVE_SLASH>"\\"\r?\n {
    lpc_lex_newline(yyscanner);
}
<SC_DIRECTIVE_SLASH>"*" {
    yy_pop_state(yyscanner);
    yyextra->directive_accum += ' ';
    yy_push_state(SC_BLOCK_COMMENT, yyscanner);
}
<SC_DIRECTIVE_SLASH>"/" {
    yy_pop_state(yyscanner);
    yyextra->directive_accum += ' ';
    yy_push_state(SC_DIRECTIVE_LINE_COMMENT, yyscanner);
}
<SC_DIRECTIVE_SLASH>\n {
    yyextra->directive_accum += '/';
    yy_pop_state(yyscanner);
    LPC_YYLESS(0);
}
<SC_DIRECTIVE_SLASH><<EOF>> {
    yyextra->directive_accum += '/';
    yy_pop_state(yyscanner);
}
<SC_DIRECTIVE_SLASH>[^\n\x00] {
    yyextra->directive_accum += '/';
    yy_pop_state(yyscanner);
    LPC_YYLESS(0);
}

    /* '//' body: discarded. A backslash-newline splices; a raw newline
     * is pushed back so the parent state ends the directive. */
<SC_DIRECTIVE_LINE_COMMENT>"\\"\r?\n {
    lpc_lex_newline(yyscanner);
}
<SC_DIRECTIVE_LINE_COMMENT>"\\" { /* lone backslash, not a splice */ }
<SC_DIRECTIVE_LINE_COMMENT>[^\n\x00\\]+ { /* discarded */ }
<SC_DIRECTIVE_LINE_COMMENT>\n {
    yy_pop_state(yyscanner);
    LPC_YYLESS(0);
}
<SC_DIRECTIVE_LINE_COMMENT><<EOF>> {
    yy_pop_state(yyscanner);
}

    /* A backslash-continuation is dropped and counted in every phase:
     * the keyword may be split (`#def\` `ine`), and so may the data
     * (`#define FOO \` `1`). Nothing downstream folds these out. */
<SC_DIRECTIVE,SC_DIRECTIVE_WORD,SC_DIRECTIVE_DATA>"\\"\r?\n {
    lpc_lex_newline(yyscanner);
}

<SC_DIRECTIVE>[ \t]+ { yyextra->directive_accum.append(yytext, yyleng); }
<SC_DIRECTIVE>[a-zA-Z_] {
    yyextra->directive_accum += yytext[0];
    BEGIN(SC_DIRECTIVE_WORD);
}
<SC_DIRECTIVE>. {
    LPC_YYLESS(0);
    BEGIN(SC_DIRECTIVE_DATA);
}

<SC_DIRECTIVE_WORD>[a-zA-Z0-9_]+ {
    yyextra->directive_accum.append(yytext, yyleng);
}
<SC_DIRECTIVE_WORD>[ \t]+ {
    yyextra->directive_accum.append(yytext, yyleng);
    BEGIN(SC_DIRECTIVE_DATA);
}
<SC_DIRECTIVE_WORD>. {
    LPC_YYLESS(0);
    BEGIN(SC_DIRECTIVE_DATA);
}

    /* Payload. Character literals stay the DFA's one-escape-or-one-byte
     * form so a lone apostrophe (`#warn that's`) cannot swallow a line.
     * A '"' / '`' pushes a sub-scan so comment markers inside a literal
     * that spans a continuation stay data (#1382). A raw newline still
     * ends the directive -- an unterminated quote is not a spanning
     * literal. */
<SC_DIRECTIVE_DATA>'(\\([0-7]+|x[0-9a-fA-F]+|[^\n\x00])|[^\\'\n\x00])' {
    yyextra->directive_accum.append(yytext, yyleng);
}
<SC_DIRECTIVE_DATA>\" {
    yyextra->directive_accum += '"';
    yy_push_state(SC_DIRECTIVE_STRING, yyscanner);
}
<SC_DIRECTIVE_DATA>` {
    yyextra->directive_accum += '`';
    yy_push_state(SC_DIRECTIVE_TEMPLATE, yyscanner);
}
<SC_DIRECTIVE_DATA>"{" {
    yyextra->directive_accum += '{';
    if (!yyextra->directive_template_braces.empty()) {
        yyextra->directive_template_braces.back()++;
    }
}
<SC_DIRECTIVE_DATA>"}" {
    yyextra->directive_accum += '}';
    if (!yyextra->directive_template_braces.empty()) {
        if (yyextra->directive_template_braces.back() == 0) {
            yyextra->directive_template_braces.pop_back();
            yy_pop_state(yyscanner);
        } else {
            yyextra->directive_template_braces.back()--;
        }
    }
}
<SC_DIRECTIVE_DATA>[^\n\x00] { yyextra->directive_accum += yytext[0]; }

<SC_DIRECTIVE_STRING>\" {
    yyextra->directive_accum += '"';
    yy_pop_state(yyscanner);
}
<SC_DIRECTIVE_TEMPLATE>` {
    yyextra->directive_accum += '`';
    yy_pop_state(yyscanner);
}
<SC_DIRECTIVE_TEMPLATE>"${" {
    yyextra->directive_accum.append("${", 2);
    yyextra->directive_template_braces.push_back(0);
    yy_push_state(SC_DIRECTIVE_DATA, yyscanner);
}
<SC_DIRECTIVE_TEMPLATE>"$" {
    yyextra->directive_accum += '$';
}
<SC_DIRECTIVE_STRING,SC_DIRECTIVE_TEMPLATE>"\\"\r?\n {
    lpc_lex_newline(yyscanner);
}
<SC_DIRECTIVE_STRING,SC_DIRECTIVE_TEMPLATE>"\\"[^\n\x00] {
    yyextra->directive_accum.append(yytext, yyleng);
}
<SC_DIRECTIVE_STRING>[^\\\"\n\x00]+ {
    yyextra->directive_accum.append(yytext, yyleng);
}
<SC_DIRECTIVE_TEMPLATE>[^\\`$\n\x00]+ {
    yyextra->directive_accum.append(yytext, yyleng);
}
<SC_DIRECTIVE_STRING,SC_DIRECTIVE_TEMPLATE>"\\" {
    yyextra->directive_accum += '\\';
}
<SC_DIRECTIVE_STRING,SC_DIRECTIVE_TEMPLATE>\n {
    yy_pop_state(yyscanner);
    LPC_YYLESS(0);
}
<SC_DIRECTIVE_STRING,SC_DIRECTIVE_TEMPLATE><<EOF>> {
    yy_pop_state(yyscanner);
}

<SC_DIRECTIVE,SC_DIRECTIVE_WORD,SC_DIRECTIVE_DATA>\n {
    while (!yyextra->directive_template_braces.empty()) {
        yyextra->directive_template_braces.pop_back();
        yy_pop_state(yyscanner);
        yy_pop_state(yyscanner);
    }
    yy_pop_state(yyscanner);
    lpc_lex_newline(yyscanner);
    LpcDirectiveAction act = lpc_lex_on_directive(
        yyextra->directive_accum.c_str(), (int)yyextra->directive_accum.size(),
        yyscanner, YY_START == SC_COND_SKIP, yyextra->directive_line);
    if (act == LpcDirectiveAction::kEnterSkip) {
        BEGIN(SC_COND_SKIP);
    } else if (act == LpcDirectiveAction::kExitSkip) {
        BEGIN(INITIAL);
    }
}

    /* End of input ends the directive too -- and ends it HERE, without
     * reaching into a parent buffer: a '#' at the start of a pushed
     * splice must not turn that buffer's parent into directive text.
     * BEGIN() between the three phases does not push, so one pop still
     * restores INITIAL / SC_COND_SKIP. */
<SC_DIRECTIVE,SC_DIRECTIVE_WORD,SC_DIRECTIVE_DATA><<EOF>> {
    while (!yyextra->directive_template_braces.empty()) {
        yyextra->directive_template_braces.pop_back();
        yy_pop_state(yyscanner);
        yy_pop_state(yyscanner);
    }
    yy_pop_state(yyscanner);
    LpcDirectiveAction act = lpc_lex_on_directive(
        yyextra->directive_accum.c_str(), (int)yyextra->directive_accum.size(),
        yyscanner, YY_START == SC_COND_SKIP, yyextra->directive_line);
    if (act == LpcDirectiveAction::kEnterSkip) {
        BEGIN(SC_COND_SKIP);
    } else if (act == LpcDirectiveAction::kExitSkip) {
        BEGIN(INITIAL);
    }
}

    /* Dead-branch text, never tokenized -- skips comments, string literals,
     * and backslash line continuations so '#' on a continued/commented line
     * cannot prematurely close a dead conditional branch. */
<SC_COND_SKIP>^[ \t]+ { /* leading whitespace not followed by '#' (^[ \t]*"#" wins if '#' follows) */ }
<SC_COND_SKIP>"/*" { yy_push_state(SC_BLOCK_COMMENT, yyscanner); }
<SC_COND_SKIP>"//"([^\n\x00\\]|"\\"\r?\n|"\\")* { lpc_lex_count_newlines(yytext, yyleng); }
<SC_COND_SKIP>\"([^\\\"\n\x00]|"\\"\r?\n|"\\"[^\n\x00])*\" { lpc_lex_count_newlines(yytext, yyleng); }
<SC_COND_SKIP>"\\"\r?\n { lpc_lex_newline(yyscanner); yy_set_bol(0); }
<SC_COND_SKIP>[^ \t/\"\\\n\x00#][^/\"\\\n\x00]* { /* dead-branch text */ }
<SC_COND_SKIP>[^\n\x00] { /* dead-branch single char */ }
<SC_COND_SKIP>\n { lpc_lex_newline(yyscanner); }

    /* Heredoc "@"/"@@" prefix and terminator identifier: split into
     * SC_HEREDOC_TERM (before terminator) -> SC_HEREDOC_AFTER_TERM (after
     * terminator, or after whitespace with missing terminator) so trailing
     * content or leading whitespace cannot overwrite/supply a terminator. */
"@""@"?  {
          yyextra->heredoc_terminator.clear();
          yyextra->heredoc_is_array = (yyleng == 2);
          BEGIN(SC_HEREDOC_TERM);
        }
<SC_HEREDOC_TERM>[a-zA-Z0-9_]+ {
          yyextra->heredoc_terminator.assign(yytext, yyleng);
          BEGIN(SC_HEREDOC_AFTER_TERM);
        }
<SC_HEREDOC_TERM>[ \t\v\f\r]+ {
          BEGIN(SC_HEREDOC_AFTER_TERM);
        }
<SC_HEREDOC_TERM,SC_HEREDOC_AFTER_TERM>{WS_NO_NL}*\n {
          lpc_lex_newline(yyscanner);
          BEGIN(INITIAL);
          int tok = lpc_lex_start_heredoc(yylval_param, yylloc_param, yyscanner);
          if (tok != LPC_TOKEN_RESCAN) return tok;
        }
<SC_HEREDOC_AFTER_TERM>[ \t\v\f\r]+ { /* skip horizontal whitespace between terminator and body/EOF */ }
<SC_HEREDOC_TERM,SC_HEREDOC_AFTER_TERM><<EOF>> {
          if (!lpc_lex_pop_splice_if_any(yyscanner)) {
            lexerror("Illegal terminator");
            BEGIN(INITIAL);
            if (lpc_lex_top_buffer_kind() != LPC_BUF_INCLUDE &&
                lpc_lex_top_buffer_kind() != LPC_BUF_IF_EXPR) {
              return YYEOF;
            }
          }
        }
<SC_HEREDOC_TERM,SC_HEREDOC_AFTER_TERM>. {
          LPC_YYLESS(0);
          BEGIN(INITIAL);
          int tok = lpc_lex_start_heredoc(yylval_param, yylloc_param, yyscanner);
          if (tok != LPC_TOKEN_RESCAN) return tok;
        }

"++"    { yylval_param->number = '+'; return L_INC_DEC; }
"+="    { yylval_param->number = F_ADD_EQ; return L_ASSIGN; }
"+"     { return '+'; }
"->"    { return L_ARROW; }
"--"    { yylval_param->number = '-'; return L_INC_DEC; }
"-="    { yylval_param->number = F_SUB_EQ; return L_ASSIGN; }
"-"     { return '-'; }

"&&="   { yylval_param->number = F_LAND_EQ; return L_ASSIGN; }
"&&"    { return L_LAND; }
"&="    { yylval_param->number = F_AND_EQ; return L_ASSIGN; }
"&"     { return '&'; }

"||="   { yylval_param->number = F_LOR_EQ; return L_ASSIGN; }
"||"    { return L_LOR; }
"|="    { yylval_param->number = F_OR_EQ; return L_ASSIGN; }
"|"     { return '|'; }

"^="    { yylval_param->number = F_XOR_EQ; return L_ASSIGN; }
"^"     { return '^'; }

"<<="   { yylval_param->number = F_LSH_EQ; return L_ASSIGN; }
"<<"    { yylval_param->number = F_LSH; return L_SHIFT; }
"<="    { yylval_param->number = F_LE; return L_ORDER; }
"<"     { return '<'; }

">>="   { yylval_param->number = F_RSH_EQ; return L_ASSIGN; }
">>"    { yylval_param->number = F_RSH; return L_SHIFT; }
">="    { yylval_param->number = F_GE; return L_ORDER; }
">"     { yylval_param->number = F_GT; return L_ORDER; }

"*="    { yylval_param->number = F_MULT_EQ; return L_ASSIGN; }
"*"     { return '*'; }

"%="    { yylval_param->number = F_MOD_EQ; return L_ASSIGN; }
"%"     { return '%'; }

"/="    { yylval_param->number = F_DIV_EQ; return L_ASSIGN; }
"/"     { return '/'; }

"=="    { yylval_param->number = F_EQ; return L_EQ_NE; }
"="     { yylval_param->number = F_ASSIGN; return L_ASSIGN; }

"??="   { yylval_param->number = F_NULLISH_EQ; return L_ASSIGN; }
"??"    { return L_QUESTION_QUESTION; }
    /* Optional chaining "?." (mapping member/bracket access, e.g. m?.key,
     * m?.[idx]): only recognized when followed by an identifier-start char
     * or '[', so a ternary's float branch ("cond ? .5 : x") still lexes as
     * '?' then the ".5" float literal, not "?." followed by "5". */
"?."/[A-Za-z_\[]  { return L_OPTIONAL_DOT; }
"?"     { return '?'; }

"!="    { yylval_param->number = F_NE; return L_EQ_NE; }
"!"     { return '!'; }

"::"    { return L_COLON_COLON; }
":"     { return ':'; }

"..."   { return L_DOT_DOT_DOT; }
".."    { return L_RANGE; }
    /* Optional chaining bracket form "m.?[idx]" -- the only grammar
     * production for L_DOT_OPTIONAL requires a following '[', so no
     * lookahead disambiguation is needed here the way "?." above needs one:
     * a literal '?' right after '.' was already a syntax error otherwise. */
".?"    { return L_DOT_OPTIONAL; }
"."     { return '.'; }

")"     { return ')'; }
    /* '{'/'}' inside a template literal's ${...} interpolation need brace-
     * depth tracking so the '}' that ends the interpolation (depth back to
     * 0) can be told apart from one that's merely part of the interpolated
     * expression itself. See SC_TEMPLATE_BODY above. */
"{"     {
          lpc_lex_brace_open(yyscanner);
          return '{';
        }
"}"     {
          if (!lpc_lex_brace_close(yyscanner)) return '}';
          /* This '}' ends a template interpolation: swallow it, switch
           * back to the fragment scan, and keep scanning in THIS yylex()
           * frame (the old recursive yylex() here only ever nested one
           * transient level, but the fall-through form is uniform with
           * the other no-token rules). */
          BEGIN(SC_TEMPLATE_BODY);
        }
"["     { return '['; }
"]"     { return ']'; }
";"     { return ';'; }
","     { return ','; }
"~"     { return '~'; }

<<EOF>> {
          if (lpc_lex_pushed_depth() > 0) {
            if (lpc_lex_top_buffer_kind() == LPC_BUF_IF_EXPR) {
              // A #if expression buffer ran dry: end the evaluator's
              // token pull exactly here -- never continue into the
              // parent input.
              lpc_lex_pop_pushed_buffer(yyscanner);
              return LPC_IFEXPR_END;
            }
            // A pushed buffer (splice or #include content) ran dry: pop
            // back to the parent buffer (which resumes at exactly the
            // position it left off; an include pop also restores
            // current_file/current_line) and keep scanning -- no return,
            // Flex continues in whatever start condition is active.
            lpc_lex_pop_pushed_buffer(yyscanner);
          } else {
            // Genuine end of the main file. Flex's EOF state is sticky:
            // any further next() calls land here again and return the
            // same end-of-tokens signal.
            return parseMainEof(yylval_param, yyscanner);
          }
        }

.       {
          // Nothing above matched: genuinely invalid input. No outp
          // rewind/flush needed -- lpc_lex_badlex() only inspects the
          // character value, it doesn't touch outp or Flex's buffer.
          return lpc_lex_badlex(static_cast<unsigned char>(yytext[0]), yyscanner);
        }

%%

// Where the scanner's held character belongs. During a rule action Flex
// writes a NUL just past yytext to terminate it, and keeps the byte it
// replaced in yy_hold_char. Up to 2.6.15 that spot was always the scan
// position, yy_c_buf_p: yyinput() moved the NUL along with each character
// it read. From 2.6.16 ("end yytext at the token after input()") the NUL
// stays at the end of the token, recorded in yy_hold_ptr, while yyinput()
// advances yy_c_buf_p past it. Code here that flushes or reports the held
// character must use this, never yy_c_buf_p: after a raw read on 2.6.16+
// the two differ, and writing the held character at yy_c_buf_p overwrites
// the next unread byte (every function-like macro call lost the character
// after its ')' to a stray '(').
#if YY_FLEX_MAJOR_VERSION > 2 || \
    (YY_FLEX_MAJOR_VERSION == 2 &&  \
     (YY_FLEX_MINOR_VERSION > 6 || (YY_FLEX_MINOR_VERSION == 6 && YY_FLEX_SUBMINOR_VERSION >= 16)))
#define LPC_YY_HOLD_PTR(yyg) ((yyg)->yy_hold_ptr)
#else
#define LPC_YY_HOLD_PTR(yyg) ((yyg)->yy_c_buf_p)
#endif

// Read ONE character from the scanner's input, through Flex itself (its
// buffer, then YY_INPUT) -- the official mechanism for helpers that must
// consume raw characters mid-rule (heredoc bodies, macro-argument
// collection) without desynchronizing from the DFA's own prefetch.
// Returns 0 at end of input (and for a genuine NUL byte, which LPC source
// treats as end-of-input anyway -- matching the legacy raw readers).
// A pushed splice buffer running dry mid-read is popped and the read
// continues from the parent buffer -- the cross-boundary case a raw
// reader must survive (a function-like macro's `(args)` following a
// splice that ends with the macro's name). Wrapped here because Flex
// generates yyinput() as static, private to lexer.autogen.cc.
int lpc_lex_getc(void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  for (;;) {
    if (YY_CURRENT_BUFFER &&
        yyg->yy_c_buf_p >= &YY_CURRENT_BUFFER_LVALUE->yy_ch_buf[yyg->yy_n_chars]) {
      if (!lpc_lex_top_is_transparent()) return 0;
      lpc_lex_pop_pushed_buffer(yyscanner);
      continue;
    }
    int c = yyinput(yyscanner);
    if (c > 0) {
      // yyinput() maintains yylineno but not yycolumn -- keep the raw
      // readers' column upkeep here (8.1's enumerated bypass site).
      if (c == '\n') {
        yycolumn = 0;
      } else {
        yycolumn++;
      }
      return c;
    }
    if (!lpc_lex_top_is_transparent()) return c;
    lpc_lex_pop_pushed_buffer(yyscanner);
  }
}

// Delete every live flex buffer (pushed splices AND the base) while their
// arena-backed structs are still valid -- MUST run before scratch_destroy
// (compiler.cc's epilog and error cleanup both call the lexer_utils
// wrapper lpc_lex_teardown_active). After this the scanner holds no
// buffers; the next lpc_lex_set_source materializes a fresh base.
// An #include'd file's conditional levels end with the file
// (lpc_lex_close_file_conditionals); so does the dead-branch skip mode they
// implied. Every construct a file opens ends with it too (comments, literals
// and directives cannot cross an include edge: lpc_lex_pop_splice_if_any),
// so at that point the skip mode, if any, is the current start condition --
// nothing of the file is left saved on the start-condition stack.
void lpc_lex_leave_cond_skip(void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  if (YY_START == SC_COND_SKIP) {
    BEGIN(INITIAL);
  }
}

void lpc_lex_teardown(void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  while (lpc_lex_pushed_depth() > 0) {
    lpc_lex_pop_pushed_buffer(yyscanner);
  }
  if (YY_CURRENT_BUFFER) {
    yy_delete_buffer(YY_CURRENT_BUFFER, yyscanner);
    YY_CURRENT_BUFFER_LVALUE = NULL;
  }
}

// THE splice mechanism (see lexer.h): push `text` as a fresh Flex buffer on
// top of the current one. Composing yy_scan_bytes() with the buffer STACK
// needs care: yy_scan_bytes()'s internal yy_switch_to_buffer() REPLACES
// the current top-of-stack slot rather than pushing, so the "flush the
// old buffer's position, advance the stack top" half of
// yypush_buffer_state() must be done manually FIRST -- the internal
// switch then lands in a fresh, already-advanced slot instead of
// clobbering (and later double-freeing) the live one. ASan caught the
// naive yypush_buffer_state(yy_scan_string(...)) composition as a
// heap-use-after-free on the very first macro expansion (see
// the compiler README / git history).
// In-place push: `base`/`size` follow the lpc_lex_set_source contract
// (writable arena memory, two '\0' sentinels included in size). The text
// is scanned where it lies -- zero copy, zero flex text allocation.
void lpc_lex_push_prepared_buffer(char *base, size_t size, int kind, void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  yyensure_buffer_stack(yyscanner);
  if (!YY_CURRENT_BUFFER) {
    /* Pushing before the first yylex() call (start_new_file's global
     * include file): Flex normally creates the base buffer lazily at
     * yylex() entry, so materialize it now -- otherwise this push would
     * land in slot 0 AS the base, and its eventual yypop_buffer_state()
     * would find no parent to reload, leaving yy_c_buf_p dangling into
     * the freed buffer (ASan-verified heap-use-after-free). */
    YY_CURRENT_BUFFER_LVALUE = yy_create_buffer(yyin, YY_BUF_SIZE, yyscanner);
    /* yy_create_buffer() asks isatty() about yyin, which is stdin once this
     * scanner has run; a terminal must not make the buffer interactive. */
    YY_CURRENT_BUFFER_LVALUE->yy_is_interactive = 0;
    yy_load_buffer_state(yyscanner);
  }
  /* Same bookkeeping yypush_buffer_state() does before switching: flush
   * the scan position into the old buffer's state so scanning resumes
   * exactly here when the pushed buffer pops. */
  *LPC_YY_HOLD_PTR(yyg) = yyg->yy_hold_char;
  YY_CURRENT_BUFFER_LVALUE->yy_buf_pos = yyg->yy_c_buf_p;
  YY_CURRENT_BUFFER_LVALUE->yy_n_chars = yyg->yy_n_chars;
  yyg->yy_buffer_stack_top++;
  YY_BUFFER_STATE nb = nullptr;
  {
    FlexArenaAllocScope arena_scope;  // the yy_buffer_state struct is per-compile
    nb = yy_scan_buffer(base, size, yyscanner);
  }
  if (nb == NULL) {
    lpc_lex_fatal("lpc_lex_push_prepared_buffer: buffer missing sentinels");
    return;
  }
  /* yy_scan_buffer fills the buffer struct by hand and -- unlike
   * yy_init_buffer() -- leaves yy_bs_lineno/column UNINITIALIZED and
   * unconditionally sets yy_at_bol = 1. Only #include buffers begin at
   * BOL; splices, pushbacks, and #if expression buffers must NOT execute
   * anchored '#' directives mid-line. */
  nb->yy_at_bol = lpc_lex_buffer_traits(kind).starts_at_bol ? 1 : 0;
  yylineno = 1;
  yycolumn = 0;
  yyg->yy_did_buffer_switch_on_eof = 1;
  lpc_lex_note_buffer_push(kind);
}


int lpc_lex_ifexpr_next(union YYSTYPE *yylval_param, void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  int saved = YY_START;
  int saved_start_stack_ptr = yyg->yy_start_stack_ptr;
  // The nested yylex() repoints yyg's yylval_r/yylloc_r at OUR
  // parameters; restore the suspended outer frame's pointers afterward
  // (rule actions write through their own parameters, but flex-internal
  // code paths consult the yyg copies).
  YYSTYPE *saved_lval = yyget_lval(yyscanner);
  YYLTYPE *saved_lloc = yyget_lloc(yyscanner);
  YYLTYPE lloc;
  BEGIN(INITIAL);
  int tok = yylex(yylval_param, &lloc, yyscanner);
  yyg->yy_start_stack_ptr = saved_start_stack_ptr;
  BEGIN(saved);
  yyset_lval(saved_lval, yyscanner);
  yyset_lloc(saved_lloc, yyscanner);
  return tok;
}

// ---------------------------------------------------------------------------
// Raw buffer-introspection primitives: pure flex-state accessors, zero
// policy. The generated scanner's buffer types (yyguts_t, yy_buffer_state)
// are private to this translation unit, so these are the ONLY window other
// files get; all actual logic built on them (the current_line real-frame
// walk, the diagnostic snippet/caret assembly) lives in lexer_utils.cc.
// ---------------------------------------------------------------------------

// Number of buffers on the stack, including the base buffer; 0 when the
// scanner has no buffer yet.
int lpc_lex_buffer_count(void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  if (!YY_CURRENT_BUFFER) {
    return 0;
  }
  return (int)yyg->yy_buffer_stack_top + 1;
}

// Pointer to buffer i's native line counter (i = 0 is the base buffer),
// or NULL when absent.
int *lpc_lex_buffer_lineno(void *yyscanner, int i) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  if (!YY_CURRENT_BUFFER || i < 0 || i > (int)yyg->yy_buffer_stack_top ||
      !yyg->yy_buffer_stack[i]) {
    return NULL;
  }
  return &yyg->yy_buffer_stack[i]->yy_bs_lineno;
}

// Content extents of buffer i: [*base, *limit) are the resident bytes,
// *pos the scan position (the TOP buffer's live cursor; a lower buffer's
// frozen resume point), *held the held-out character replacing the NUL at
// the live cursor during a rule action (top buffer only, else 0).
// Returns 0 when the buffer is absent or its state is inconsistent.
int lpc_lex_buffer_extents(void *yyscanner, int i, const char **base, const char **limit,
                           const char **pos, char *held) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  if (!YY_CURRENT_BUFFER || i < 0 || i > (int)yyg->yy_buffer_stack_top) {
    return 0;
  }
  YY_BUFFER_STATE b = yyg->yy_buffer_stack[i];
  if (!b || !b->yy_ch_buf) {
    return 0;
  }
  int is_top = (i == (int)yyg->yy_buffer_stack_top);
  *base = b->yy_ch_buf;
  *limit = b->yy_ch_buf + (is_top ? yyg->yy_n_chars : b->yy_n_chars);
  *pos = is_top ? yyg->yy_c_buf_p : b->yy_buf_pos;
  // The held character stands in for the byte at *pos only while the NUL
  // sits there. On flex 2.6.16+ a raw read leaves the NUL behind at the
  // end of the token, so the byte at *pos is the real one.
  *held = (is_top && LPC_YY_HOLD_PTR(yyg) == yyg->yy_c_buf_p) ? yyg->yy_hold_char : 0;
  if (*pos == NULL || *pos < *base) {
    return 0;
  }
  if (*pos > *limit) {
    *pos = *limit;
  }
  return 1;
}



// Install a PREPARED buffer as THE base (stack slot 0): the main file's
// whole content scanned IN PLACE via yy_scan_buffer -- zero copy, zero
// flex text allocation. `base` must be writable arena memory (flex does
// its hold-char/NUL dance in it) whose final two bytes are '\0' '\0'
// sentinels; `size` INCLUDES those two bytes. Any previous base is
// deleted (a reused scanner replaces its base per compile; flex never
// frees the text -- yy_is_our_buffer is 0 for scan buffers).
void lpc_lex_set_source(char *base, size_t size, void *yyscanner) {
  struct yyguts_t *yyg = (struct yyguts_t *)yyscanner;
  yyensure_buffer_stack(yyscanner);
  if (yyg->yy_buffer_stack == NULL) {
    lpc_lex_fatal("lpc_lex_set_source: buffer stack allocation failed");
  }
  if (YY_CURRENT_BUFFER) {
    yy_delete_buffer(YY_CURRENT_BUFFER, yyscanner);
    YY_CURRENT_BUFFER_LVALUE = NULL;
  }
  YY_BUFFER_STATE b = nullptr;
  {
    FlexArenaAllocScope arena_scope;  // the yy_buffer_state struct is per-compile
    b = yy_scan_buffer(base, size, yyscanner);
  }
  if (b == NULL) {
    lpc_lex_fatal("lpc_lex_set_source: buffer missing sentinels");
    return;
  }
  /* yy_scan_buffer leaves yy_bs_lineno/column uninitialized -- same
   * fixup as lpc_lex_push_string_buffer. */
  yylineno = 1;
  yycolumn = 0;
  yyg->yy_did_buffer_switch_on_eof = 1;
  BEGIN(INITIAL);
}

void lpc_lex_reset(void *yyscanner) {
  struct yyguts_t * yyg = (struct yyguts_t*)yyscanner;
  // A compile that aborted mid-splice can leave pushed splice buffers
  // stacked; pop them so the next compile starts on the base buffer.
  while (lpc_lex_pushed_depth() > 0) {
    lpc_lex_pop_pushed_buffer(yyscanner);
  }
  if (YY_CURRENT_BUFFER) {
    YY_FLUSH_BUFFER;
    // Flushing deliberately preserves a buffer's line counter (see
    // yy_init_buffer's comment in the generated code); a fresh compile on
    // a reused scanner must start its base buffer back at line 1.
    yylineno = 1;
    yycolumn = 0;
  }
  yyg->yy_start_stack_ptr = 0;
  BEGIN(INITIAL);
  lpc_lex_reset_context(reinterpret_cast<compiler_context_t *>(yyget_extra(yyscanner)));
}


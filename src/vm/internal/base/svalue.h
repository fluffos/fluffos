#ifndef LPC_SVALUE_H
#define LPC_SVALUE_H

/* It is usually better to include "lpc_incl.h" instead of including this
 directly */
#include "vm/internal/base/number.h"
#include <nlohmann/json_fwd.hpp>
using json = nlohmann::json;

typedef struct {
  uint32_t ref;
} refed_t;

typedef const char* LPC_STRING;
union u {
  LPC_INT number;
  LPC_FLOAT real;
  LPC_STRING string;

  refed_t* refed; /* any of the block below */

  struct buffer_t* buf;
  struct object_t* ob;
  struct array_t* arr;
  struct mapping_t* map;
  struct funptr_t* fp;

  struct svalue_t* lvalue;
  struct ref_t* ref;
  unsigned char* lvalue_byte;
  void (*error_handler)(void);

  struct promise_t* prom;
  /* Heap boxes for index/range lvalues (issue #1358). Live on the stack
   * (or in ref_t::sv); T_LVALUE itself is only a pointer to a real slot. */
  struct codepoint_lvalue_t* cp_lv;
  struct range_lvalue_t* range_lv;
};

/*
 * The value stack element.
 * If it is a string, then the way that the string has been allocated
 * differently, which will affect how it should be freed.
 */
struct svalue_t {
  /* 32-bit: the 16 low type bits are fully allocated (see the T_* defines
   * below), so new value types must use bits at 0x10000 and above. Layout is
   * unchanged on 64-bit targets: 4 + 2 + 2 bytes padding + 8-byte union. */
  uint32_t type;
  unsigned short subtype;
  union u u;
};

struct ref_t {
  uint32_t ref;

  struct ref_t *next, *prev;
  struct control_stack_t* csp;
  svalue_t* lvalue;
  /* Keep-alive for the container (array / mapping / string / buffer) when
   * lvalue points inside it. Foreach mapping refs also lock the mapping
   * here. Foreach string/buffer refs store the per-iteration box here. */
  svalue_t sv;
  /* Transferred index lvalue from F_MAKE_REF (`ref s[i]`, `ref b[i]`).
   * Separate from sv so the container stay-alive copy is not overwritten
   * by the box. Unused refs leave this as T_NUMBER. `ref x[a..b]` is a
   * compile error (rule_expr_ref). */
  svalue_t index_sv;
  /* Keep-alive for the container whose SLOT a transferred string-char box
   * writes into (`ref a[i][j]`, `ref m[k][j]`, `ref c->s[j]`): sv holds only
   * the string, and the box's owner is a raw pointer to that array item /
   * mapping value / class member. Mappings are also locked here so the
   * node cannot be deleted. T_NUMBER when unused. */
  svalue_t parent_sv;
};

struct codepoint_lvalue_t;
struct range_lvalue_t;
void free_indexed_lvalue(svalue_t* v);

/* values for type field of svalue struct */
#define T_INVALID 0x0u
#define T_LVALUE 0x1u

#define T_NUMBER 0x2u
#define T_STRING 0x4u
#define T_REAL 0x80u

#define T_ARRAY 0x8u
#define T_OBJECT 0x10u
#define T_MAPPING 0x20u
#define T_FUNCTION 0x40u
#define T_BUFFER 0x100u
#define T_CLASS 0x200u

#define T_LVALUE_BYTE 0x400u /* byte-sized lvalue */
#define T_LVALUE_RANGE 0x800u
#define T_ERROR_HANDLER 0x1000u
#define T_FREED 0x2000u
#define T_REF 0x4000u
#define T_LVALUE_CODEPOINT 0x8000u /* UTF8 codepoint */

static inline int is_stack_lvalue(const svalue_t* v) {
  return v->type == T_LVALUE || v->type == T_LVALUE_BYTE || v->type == T_LVALUE_RANGE ||
         v->type == T_LVALUE_CODEPOINT;
}

/* Destinations that need the index-kind switch. A T_LVALUE unwraps to a
 * real slot and is a plain assign_svalue. */
static inline int is_indexed_lvalue(const svalue_t* v) {
  return v->type == T_LVALUE_BYTE || v->type == T_LVALUE_RANGE || v->type == T_LVALUE_CODEPOINT;
}

/* T_LVALUE wraps a real slot; typed index lvalues ARE the target. */
static inline svalue_t* lvalue_target(svalue_t* slot) {
  if (slot->type == T_LVALUE) {
    return slot->u.lvalue;
  }
  return slot;
}

/* The 16 low bits are fully allocated; new value types start at 0x10000
 * (svalue_t::type is 32-bit). */
#define T_PROMISE 0x10000u

/*
 * Compile-time type words. These are a separate namespace from the runtime
 * T_* tags above: a base type (TYPE_* in compiler.h) or a class index, plus
 * the TYPE_MOD_* bits here and the DECL_* / LOCAL_MOD_* bits in program.h.
 *
 * lpc_type_t is 32 bits wide -- the low 16 are fully allocated, and
 * promise<T> (issue #1319) encodes its payload type in the same word as the
 * declaration's own array modifier.
 */
typedef uint32_t lpc_type_t;

#define TYPE_MOD_ARRAY 0x8000u /* Pointer to a basic type */
/* Note, the following restricts class_num to < 0x80 or 128, since the class
 * index shares the low byte with TYPE_MOD_CLASS. */
#define TYPE_MOD_CLASS 0x0080u /* a class */
#define CLASS_NUM_MASK 0x007fu

/*
 * promise<T>: TYPE_MOD_PROMISE says the declared value is a promise, and the
 * rest of the word describes its PAYLOAD (base type or class index).
 * TYPE_MOD_ARRAY keeps its exact ordinary meaning -- "this declaration is an
 * array" -- so `promise<int> *` (an array of promises) is
 * TYPE_MOD_PROMISE | TYPE_MOD_ARRAY | TYPE_NUMBER. The payload's own
 * array-ness is TYPE_MOD_PROMISE_VALUE_ARRAY, so `promise<int *>` is
 * TYPE_MOD_PROMISE | TYPE_MOD_PROMISE_VALUE_ARRAY | TYPE_NUMBER and the two
 * compose. Bare `promise` means promise<mixed>.
 *
 * These two bits sit in the gap between the basic type (bits 0-15) and the
 * declaration modifiers the parser parks in bits 21-30 (see rule_type() and
 * BASIC_TYPE_MASK in compiler.h).
 */
#define TYPE_MOD_PROMISE 0x10000u
#define TYPE_MOD_PROMISE_VALUE_ARRAY 0x20000u

#define T_REFED \
  (T_ARRAY | T_OBJECT | T_MAPPING | T_FUNCTION | T_BUFFER | T_CLASS | T_REF | T_PROMISE)
#define T_ANY (T_REFED | T_STRING | T_NUMBER | T_REAL)

/* values for subtype field of svalue struct */
#define STRING_COUNTED 0x1u /* has a length an ref count */
#define STRING_HASHED 0x2u  /* is in the shared string table */

#define STRING_MALLOC STRING_COUNTED
#define STRING_SHARED (STRING_COUNTED | STRING_HASHED)
#define STRING_CONSTANT 0u

#define T_UNDEFINED 0x4u /* undefinedp() returns true */

/* Subtype tag for T_LVALUE slots owned by F_FOREACH (live loop variable
 * targets held on the stack for the duration of the loop body, not transient
 * assignment or indexed lvalues). */
#define LVALUE_FOREACH 0x1u

/* utility function for manipulating svalues */

void copy_some_svalues(svalue_t*, svalue_t*, int);
void assign_svalue(svalue_t*, svalue_t*);

/* NOTE: an inline T_NUMBER/T_REAL fast path here (`*to = *from` in the header,
 * delegating only refcounted sources out of line) is worth ~4% on an
 * interpreter-bound workload and is functionally correct -- but do NOT add one
 * without first fixing array_t/class layout. Those use the legacy
 * `svalue_t item[1]` flexible-array idiom, so once the whole-struct store is
 * inlined into a caller that can see the allocation, -fsanitize=object-size
 * reports every item[i>0] write as "store ... with insufficient space for an
 * object of type 'struct svalue_t'" (e.g. slice_array(), array.cc). The store
 * is legal -- int_allocate_empty_array() reserves the trailing slots -- but the
 * declared bound of 1 makes UBSan disagree, and the out-of-line call boundary
 * is the only reason the existing code does not trip it. That would fail the
 * RelWithDebInfo+sanitizer CI job. Real flexible array members would unblock
 * this. */
void assign_svalue_no_free(svalue_t*, svalue_t*);
/* deferred T_ARRAY/T_CLASS/T_MAPPING/T_PROMISE deallocation (svalue.cc) */
void free_compound(void* ptr, uint32_t type);

#ifdef DEBUG
void int_free_svalue(svalue_t*, const char*);
#define free_svalue(x, y) int_free_svalue(x, y)
#else
/* Also declared in machine.h, which includes this header before getting to it. */
void int_free_svalue(svalue_t*);

/* int_free_svalue() is called several million times on an interpreter-bound
 * workload -- roughly once per dispatched opcode that drops a stack slot -- and
 * it is not inlined across the call boundary. It only has real work to do for a
 * value that owns something: a string, a refcounted pointer, an error handler
 * (which it invokes), or a heap-boxed index lvalue (T_LVALUE_CODEPOINT /
 * T_LVALUE_RANGE, issue #1358). T_LVALUE_BYTE is a raw pointer, not a box.
 * For every other type -- T_NUMBER and T_REAL above all -- the entire body
 * reduces to marking the slot T_FREED, and outside DEBUG builds nothing ever
 * reads that bit back:
 * assign_svalue_no_free() clears it on overwrite, sprintf.cc masks it out with
 * (type & ~T_FREED), and the only remaining readers -- the "*freed*" type name
 * in interpret.cc and the double-free fatal in svalue.cc -- are both #ifdef
 * DEBUG. So skipping the call outright is unobservable here.
 *
 * DEBUG builds keep calling the out-of-line version unconditionally, so the
 * double-free detection that depends on the bit being set keeps working. */
inline void free_svalue_maybe_refed(svalue_t* v) {
  if (v->type & (T_STRING | T_REFED | T_ERROR_HANDLER | T_LVALUE_CODEPOINT | T_LVALUE_RANGE)) {
    int_free_svalue(v);
  }
}
#define free_svalue(x, y) free_svalue_maybe_refed(x)
#endif

// commonly used svalue.
extern svalue_t const0, const1, const0u;

/* Is this string svalue pure ASCII (and CR-free), i.e. byte offset == grapheme
 * cluster index? Kept as a macro rather than an inline function so it expands
 * where SVALUE_STRLEN/STRING_COUNTED are already visible. */
#define SVALUE_STR_ASCII(sv)                                            \
  u8_string_is_ascii_cached((sv)->u.string, SVALUE_STRLEN(sv), ((sv)->subtype & STRING_COUNTED) != 0)

/* Tag a freshly built concatenation. ascii(a + b) == ascii(a) && ascii(b) is
 * exact ONLY because the ASCII predicate excludes CR: with no CR on either
 * side, no CR-LF (one cluster, UAX #29 GB3) can form across the seam. If
 * either side is non-ASCII its bytes survive into the result, so NO likewise
 * propagates exactly -- neither case needs to rescan the joined string.
 *
 * Without this, `s += x` in a loop re-derives the tag from scratch for each
 * intermediate string, making an accompanying sizeof(s) O(n^2). */
#define MSTR_TAG_JOIN(res, ascii_both) \
  (MSTR_ASCII(res) = (ascii_both) ? MSTR_ASCII_YES : MSTR_ASCII_NO)

/* Tag a substring (range / extract_range). ASCII propagates ONE WAY only:
 * every byte of the result came from the source, so an ASCII-and-CR-free
 * source can only yield an ASCII-and-CR-free substring.
 *
 * The converse is FALSE and must not be propagated -- "\u4f60abc"[1..3] is
 * "abc", perfectly ASCII, from a non-ASCII source. So a non-ASCII source
 * leaves the result UNKNOWN (new_string()'s default), to be derived lazily
 * if anyone asks. That asymmetry is why this is not MSTR_TAG_JOIN. */
#define MSTR_TAG_SUBSTRING(res, src_ascii) \
  SAFE(if (src_ascii) { MSTR_ASCII(res) = MSTR_ASCII_YES; })

/* These are not used anywhere */

/* Beek - add some sanity to joining strings */
/* add to an svalue */
#define EXTEND_SVALUE_STRING(x, y, z)                                                             \
  SAFE({                                                                                          \
    const auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);                             \
    char* ess_res;                                                                                \
    int ess_len;                                                                                  \
    int ess_r;                                                                                    \
    ess_len = (ess_r = SVALUE_STRLEN(x)) + strlen(y);                                             \
    if (ess_len > max_string_length) error("Maximum string length exceeded in concatenation.\n"); \
    bool ess_ascii = SVALUE_STR_ASCII(x) && u8_string_is_ascii_cached((y), ess_len - ess_r, false);\
    if ((x)->subtype == STRING_MALLOC && MSTR_REF((x)->u.string) == 1) {                          \
      ess_res = (char*)extend_string((x)->u.string, ess_len);                                     \
      if (!ess_res) fatal("Out of memory!\n");                                                    \
      strcpy(ess_res + ess_r, (y));                                                               \
    } else {                                                                                      \
      ess_res = new_string(ess_len, z);                                                           \
      strcpy(ess_res, (x)->u.string);                                                             \
      strcpy(ess_res + ess_r, (y));                                                               \
      free_string_svalue(x);                                                                      \
      (x)->subtype = STRING_MALLOC;                                                               \
    }                                                                                             \
    (x)->u.string = ess_res;                                                                      \
    MSTR_TAG_JOIN(ess_res, ess_ascii);                                                             \
  })

/* <something that needs no free> + string svalue on the eval stack top.
 * Requires `sp` (include vm_stack.h); VM/ops only. */
#define SVALUE_STRING_ADD_LEFT(y, z)                                                              \
  SAFE({                                                                                          \
    const auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);                             \
    char* pss_res;                                                                                \
    int pss_r;                                                                                    \
    int pss_len;                                                                                  \
    pss_len = SVALUE_STRLEN(sp) + (pss_r = strlen(y));                                            \
    if (pss_len > max_string_length) error("Maximum string length exceeded in concatenation.\n"); \
    bool pss_ascii = SVALUE_STR_ASCII(sp) && u8_string_is_ascii_cached((y), pss_r, false);         \
    pss_res = new_string(pss_len, z);                                                             \
    strcpy(pss_res, y);                                                                           \
    strcpy(pss_res + pss_r, sp->u.string);                                                        \
    free_string_svalue(sp--);                                                                     \
    sp->type = T_STRING;                                                                          \
    sp->u.string = pss_res;                                                                       \
    sp->subtype = STRING_MALLOC;                                                                  \
    MSTR_TAG_JOIN(pss_res, pss_ascii);                                                            \
  })

/* basically, string + string; faster than using extend b/c of SVALUE_STRLEN */
#define SVALUE_STRING_JOIN(x, y, z)                                                               \
  SAFE({                                                                                          \
    const auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);                             \
    char* ssj_res;                                                                                \
    int ssj_r;                                                                                    \
    int ssj_len;                                                                                  \
    ssj_r = SVALUE_STRLEN(x);                                                                     \
    ssj_len = ssj_r + SVALUE_STRLEN(y);                                                           \
    if (ssj_len > max_string_length) error("Maximum string length exceeded in concatenation.\n"); \
    bool ssj_ascii = SVALUE_STR_ASCII(x) && SVALUE_STR_ASCII(y);                                   \
    if ((x)->subtype == STRING_MALLOC && MSTR_REF((x)->u.string) == 1) {                          \
      ssj_res = (char*)extend_string((x)->u.string, ssj_len);                                     \
      if (!ssj_res) fatal("Out of memory!\n");                                                    \
      (void)strcpy(ssj_res + ssj_r, (y)->u.string);                                               \
      free_string_svalue(y);                                                                      \
    } else {                                                                                      \
      ssj_res = (char*)new_string(ssj_len, z);                                                    \
      strcpy(ssj_res, (x)->u.string);                                                             \
      strcpy(ssj_res + ssj_r, (y)->u.string);                                                     \
      free_string_svalue(y);                                                                      \
      free_string_svalue(x);                                                                      \
      (x)->subtype = STRING_MALLOC;                                                               \
    }                                                                                             \
    (x)->u.string = ssj_res;                                                                      \
    MSTR_TAG_JOIN(ssj_res, ssj_ascii);                                                             \
  })

// Translate svalue into json summary, only suitable for
json svalue_to_json_summary(const svalue_t* obj, int depth = 0);

#endif /* LPC_SVALUE_H */

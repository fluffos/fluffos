#ifndef _STRALLOC_H_
#define _STRALLOC_H_

#include "base/internal/options_incl.h"

#include <cstdint>
#include <climits>  // for UINT_MAX
#include <cstring>  // for strlen
#include <sstream>  // for std::stringstream

#ifdef DEBUGMALLOC
char* int_string_copy(const char* const, const char*);
char* int_string_unlink(const char*, const char*);
char* int_new_string(unsigned int, const char*);
char* int_alloc_cstring(const char*, const char*);
#else
char* int_string_copy(const char* const);
char* int_string_unlink(const char*);
char* int_new_string(unsigned int);
char* int_alloc_cstring(const char*);
#endif

#ifdef DEBUGMALLOC
#define string_copy(x, y) int_string_copy(x, y)
#define string_unlink(x, y) int_string_unlink(x, y)
#define new_string(x, y) int_new_string(x, y)
#define alloc_cstring(x, y) int_alloc_cstring(x, y)
#else
#define string_copy(x, y) int_string_copy(x)
#define string_unlink(x, y) int_string_unlink(x)
#define new_string(x, y) int_new_string(x)
#define alloc_cstring(x, y) int_alloc_cstring(x)
#endif

class LPCStringBuilder;
using outbuffer_t = LPCStringBuilder;

/* ref-count debugging code */
#undef NOISY_DEBUG
#define NOISY_STRING "workroom"

/* implementation */
#ifdef NOISY_DEBUG
void bp(void);
#ifdef NOISY_STRING
#define NDBG(x) \
  if (strcmp(STRING(x), NOISY_STRING) == 0) debug_message("%s - %d\n", STRING(x), REFS(x)), bp()
#else
#define NDBG(x) debug_message("%s - %d\n", STRING(x), REFS(x)), bp()
#endif
#else
#define NDBG(x)
#endif

#define CHECK_STRING_STATS
#if defined(DEBUG) && defined(DEBUGMALLOC_EXTENSIONS)
/* Uncomment for very complete string ref checking, but be warned it runs
   _very_ slowly.  A conditional definition like:

   (current_prog && strcmp(current_prog->name, "foo") == 0 ?
   check_string_stats(0) : 0)

   is usually best.
 */
void check_string_stats(outbuffer_t*);
#undef CHECK_STRING_STATS
// #define CHECK_STRING_STATS check_string_stats(nullptr)  // enable when need to debug
#define CHECK_STRING_STATS
#endif

#define ADD_NEW_STRING(len, overhead)  \
  num_distinct_strings++;              \
  bytes_distinct_strings += (len + 1); \
  overhead_bytes += overhead
#define SUB_NEW_STRING(len, overhead)  \
  num_distinct_strings--;              \
  bytes_distinct_strings -= (len + 1); \
  overhead_bytes -= overhead
#define ADD_STRING(len)    \
  allocd_strings++;        \
  allocd_bytes += len + 1; \
  CHECK_STRING_STATS
#define ADD_STRING_SIZE(len)         \
  allocd_bytes = allocd_bytes + len; \
  bytes_distinct_strings = bytes_distinct_strings + len;
#define SUB_STRING(len)    \
  allocd_strings--;        \
  allocd_bytes -= len + 1; \
  CHECK_STRING_STATS

/* Cached answer to "is this string pure ASCII (and CR-free)?", so the
 * grapheme-cluster machinery can be skipped outright rather than re-derived
 * on every sizeof()/index. Tri-state, and the UNKNOWN default is
 * load-bearing: a string-creation path that forgets to set it degrades to
 * scanning (slow but correct) instead of asserting a wrong answer.
 *
 * Lives in the two bytes of padding that already sat between `ref` and the
 * string data, so sizeof(block_t) is unchanged in every build -- see the
 * static_assert below. */
#define MSTR_ASCII_UNKNOWN 0u
#define MSTR_ASCII_YES 1u
#define MSTR_ASCII_NO 2u

// The layout of malloc_block_s must be same as block_s
typedef struct malloc_block_s {
  void* _padding1;
  unsigned int _padding2;
#ifdef DEBUGMALLOC_EXTENSIONS
  unsigned int extra_ref;
#endif
  unsigned int size;
  unsigned short ref;
  unsigned char ascii;
} malloc_block_t;

#define MSTR_BLOCK(x) (((malloc_block_t*)(x)) - 1)
#define MSTR_EXTRA_REF(x) (MSTR_BLOCK(x)->extra_ref)
#define MSTR_REF(x) (MSTR_BLOCK(x)->ref)
#define MSTR_SIZE(x) (MSTR_BLOCK(x)->size)
/* Valid only for STRING_MALLOC / STRING_SHARED (i.e. STRING_COUNTED) strings;
 * a STRING_CONSTANT points at a literal with no block header. */
#define MSTR_ASCII(x) (MSTR_BLOCK(x)->ascii)
#define MSTR_UPDATE_SIZE(x, y) \
  SAFE(ADD_STRING_SIZE(y - MSTR_SIZE(x)); MSTR_BLOCK(x)->size = (y > UINT_MAX ? UINT_MAX : y);)

#define FREE_MSTR(x)                                                                      \
  SAFE(DEBUG_CHECK(MSTR_REF(x) != 1, "FREE_MSTR used on a multiply referenced string\n"); \
       svalue_strlen_size = MSTR_SIZE(x);                                                 \
       SUB_NEW_STRING(svalue_strlen_size, sizeof(malloc_block_t)); FREE(MSTR_BLOCK(x));   \
       SUB_STRING(svalue_strlen_size);)

/* This counts on some rather crucial alignment between malloc_block_t and
 * block_t.  COUNTED_STRLEN(x) is the same as strlen(sv->u.string) when
 * sv->subtype is STRING_MALLOC or STRING_SHARED, and runs significantly
 * faster.
 */
#define COUNTED_STRLEN(x)               \
  ((svalue_strlen_size = MSTR_SIZE(x)), \
   svalue_strlen_size != UINT_MAX ? svalue_strlen_size : strlen((x) + UINT_MAX) + UINT_MAX)
/* return the number of references to a STRING_MALLOC or STRING_SHARED
   string */
#define COUNTED_REF(x) MSTR_REF(x)

/* ref == 0 means the string has been referenced USHRT_MAX times and is
   immortal */
#define INC_COUNTED_REF(x) \
  if (MSTR_REF(x)) {       \
    MSTR_REF(x)++;         \
  }
/* This is a conditional expression that evaluates to zero if the block
   should be deallocated */
#define DEC_COUNTED_REF(x) (!(MSTR_REF(x) == 0 || --MSTR_REF(x) > 0))

typedef struct block_s {
  struct block_s* next; /* next block in the hash chain */
  unsigned int hash;
#if defined(DEBUGMALLOC_EXTENSIONS)  //|| (SIZEOF_CHAR_P == 8)
  unsigned int extra_ref;
#endif
  /* these three must be last, and must mirror malloc_block_s exactly:
   * MSTR_SIZE/MSTR_REF/MSTR_ASCII reach a STRING_SHARED string through
   * malloc_block_t, so the offsets have to agree */
  unsigned int size;   /* length of the string */
  unsigned short refs; /* reference count    */
  unsigned char ascii; /* MSTR_ASCII_* cache, see above */
} block_t;

static_assert(sizeof(malloc_block_t) == sizeof(block_t),
              "Block size mismatch, this will cause memory corruption!");
static_assert(offsetof(malloc_block_t, size) == offsetof(block_t, size) &&
                  offsetof(malloc_block_t, ref) == offsetof(block_t, refs) &&
                  offsetof(malloc_block_t, ascii) == offsetof(block_t, ascii),
              "malloc_block_t/block_t field offsets diverged");

#define NEXT(x) (x)->next
#define REFS(x) (x)->refs
#define EXTRA_REF(x) (x)->extra_ref
#define SIZE(x) (x)->size
#define HASH(x) (x)->hash
#define BLOCK(x) (((block_t*)(x)) - 1) /* pointer arithmetic */
#define STRING(x) ((char*)(x + 1))

#define SHARED_STRLEN(x) COUNTED_STRLEN(x)

#define SVALUE_STRLEN(x) \
  (((x)->subtype & STRING_COUNTED) ? COUNTED_STRLEN((x)->u.string) : strlen((x)->u.string))

/* For quick checks.  Avoid strlen(), etc.  This is  */
#define SVALUE_STRLEN_DIFFERS(x, y)                                     \
  ((((x)->subtype & STRING_COUNTED) && ((y)->subtype & STRING_COUNTED)) \
       ? MSTR_SIZE((x)->u.string) != MSTR_SIZE((y)->u.string)           \
       : 0)
/*
 * stralloc.c
 */
void init_strings(void);
const char* findstring(const char*);
const char* int_make_shared_string(const char*, const char*);
const char* int_ref_string(const char*, const char*);
#define ref_string(x) int_ref_string(x, __CURRENT_FILE_LINE__)
void int_free_string(const char*, const char*);
#define free_string(x) int_free_string(x, __CURRENT_FILE_LINE__)
void deallocate_string(char*);
uint64_t add_string_status(outbuffer_t*, int);

char* extend_string(const char*, int);

extern unsigned int svalue_strlen_size;

#define make_shared_string(s) int_make_shared_string(s, __CURRENT_FILE_LINE__)
void stralloc_print_entry(std::stringstream& ss, block_t* entry);
void dump_stralloc(outbuffer_t* out);
#endif

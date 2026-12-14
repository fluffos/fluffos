#include "base/std.h"

#include <cerrno>
#include <chrono>
#include <climits>  // for INT_MAX
#include <ctype.h>  // for isdigit
#include <cstdio>   // for std::remove
#include <math.h>   // for pow
#include <memory>   // for std::unique_ptr
#ifdef HAVE_SYS_STAT_H
#include <sys/stat.h>
#endif
#include <stdlib.h>
#include <sstream>
#include <unistd.h>
#include <vector>
#ifdef HAVE_ZLIB
#include <zlib.h>
#else
typedef void* gzFile;  // dead parameter slot; compressed-save paths compile out
#endif

#include "applies_table.autogen.h"
#include "base/internal/strutils.h"  // for startsWith, endsWith
#include "comm.h"                    // add_message FIXME: reverse API
#include "vm/internal/apply.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/base/vm_stack.h"
#include "vm/internal/eval_limit.h"
#include "vm/internal/hooks.h"
#include "vm/internal/otable.h"  // FIXME:
#include "vm/internal/master.h"
#include "vm/internal/simulate.h"
#include "packages/core/replace_program.h"
#include "ghc/filesystem.hpp"
namespace fs = ghc::filesystem;

namespace {
/* object_t::flags is a set of independent bits. Two flags once shared a bit
 * by accident (O_NOTIFY_DESTRUCT with O_HEART_BEAT): give a new flag its own
 * bit and list it here. The one deliberate overlap is O_LISTENER, which is
 * the same bit as O_ENABLE_COMMANDS (or O_CATCH_TELL), so only O_LISTENER is
 * listed. */
constexpr unsigned kObjectFlags[] = {
    O_HEART_BEAT,
#ifndef NO_WIZARDS
    O_IS_WIZARD,
#endif
    O_LISTENER,
    O_CLONE,
    O_DESTRUCTED,
    O_NOTIFY_DESTRUCT,
    O_ONCE_INTERACTIVE,
    O_RESET_STATE,
    O_WILL_CLEAN_UP,
    O_VIRTUAL,
#ifdef F_SET_HIDE
    O_HIDDEN,
#endif
#if defined(PACKAGE_SOCKETS) || defined(PACKAGE_EXTERNAL)
    O_EFUN_SOCKET,
#endif
    O_WILL_RESET,
#ifndef OLD_ED
    O_IN_EDIT,
#endif
    O_BEING_DESTRUCTED,
#ifndef NO_SNOOP
    O_SNOOP,
#endif
};

constexpr bool object_flags_disjoint() {
  unsigned seen = 0;
  for (unsigned flag : kObjectFlags) {
    if (seen & flag) {
      return false;
    }
    seen |= flag;
  }
  return seen <= 0xffffu; /* object_t::flags is an unsigned short */
}
static_assert(object_flags_disjoint(), "two object_t flags share a bit (see kObjectFlags)");
}  // namespace

#include "packages/core/add_action.h"  // for remove_living_name
#include "packages/core/call_out.h"    // for remove_all_call_out
// FIXME: required by reload_object()
#include "packages/core/heartbeat.h"  // for set_heart_beat.
#include "packages/core/file.h"       // for check_valid_path

#if defined(PACKAGE_SOCKETS) || defined(PACKAGE_EXTERNAL)
#include "packages/sockets/socket_efuns.h"  // for close_referencing_sockets
#endif

// Only point at has_cycle() when the contrib package actually provides it.
#ifdef PACKAGE_CONTRIB
#define TOO_DEEP_SAVE_HINT " -- possibly a reference loop; see has_cycle()"
#else
#define TOO_DEEP_SAVE_HINT " -- possibly a reference loop"
#endif
#define too_deep_save_error()                                                                 \
  error("Mappings and/or arrays nested too deep (%d) for save_object" TOO_DEEP_SAVE_HINT "\n", \
        MAX_SAVE_SVALUE_DEPTH);

object_t* previous_ob;

static int restore_array(char** str, svalue_t* /*ret*/);
static int restore_class(char** str, svalue_t* /*ret*/);

#ifdef F_SET_HIDE
int num_hidden = 0;

int valid_hide(object_t* obj) {
  svalue_t* ret;

  if (!obj) {
    return 0;
  }
  push_object(obj);
  ret = safe_apply_master_ob(APPLY_VALID_HIDE, 1);
  return master_approved(ret, "valid_hide");
}
#endif

int save_svalue_depth = 0, max_depth;
int* sizes = nullptr;

/* Reset the transient scratch state used while sizing a restore string.
 * restore_svalue() frees this on its normal return, but a nested restore that
 * longjmps out via error() (OOM / mapping-too-large) skips that cleanup, which
 * would leak `sizes` and leave save_svalue_depth dirty so that the *next*
 * restore reads a stale sizes[] entry. Call this before any such error(). */
static void reset_restore_scratch() {
  save_svalue_depth = max_depth = 0;
  if (sizes) {
    FREE((char*)sizes);
    sizes = nullptr;
  }
}

/* The scratch state (save_svalue_depth, max_depth, sizes[]) belongs to one
 * top-level restore of a compound value. Opened around it, this starts that
 * restore from clean state and releases it on every way out -- the normal
 * return and any error() inside the restore helpers alike -- so no error
 * site has to remember to (several did not, until each was found).
 *
 * It SAVES the state it found and puts it back, because a restore can start
 * while another is still live: error() runs the master's error handler
 * BEFORE it throws, i.e. before the failing restore's scope unwinds, and
 * that handler may restore_variable() / restore_object() itself. Without
 * the save it would start from the failing restore's depth and sizes[] and
 * skip its own sizing pass. */
namespace {
struct RestoreScratchScope {
  int saved_depth = save_svalue_depth;
  int saved_max_depth = max_depth;
  int* saved_sizes = sizes;

  RestoreScratchScope() {
    save_svalue_depth = max_depth = 0;
    sizes = nullptr;
  }
  RestoreScratchScope(const RestoreScratchScope&) = delete;
  RestoreScratchScope& operator=(const RestoreScratchScope&) = delete;
  ~RestoreScratchScope() {
    reset_restore_scratch();  // this restore's own sizes[]
    save_svalue_depth = saved_depth;
    max_depth = saved_max_depth;
    sizes = saved_sizes;
  }
};
}  // namespace

// restore_array()/restore_mapping()/restore_class() recurse in lockstep
// with the one-shot sizing pre-pass (restore_size()/restore_internal_size(),
// which populates sizes[0..N-1] as it walks the string) ONLY as long as
// both parsers agree on where each nested container starts. They are two
// independent hand-written parsers over the same untrusted bytes, and a
// malformed byte sequence can desync them -- e.g. parse_numeric() silently
// treats whatever byte follows a numeral as an already-consumed delimiter
// without validating it, so a numeral directly followed by a stray "({"
// makes the real parse believe it has entered a nested array the sizing
// pass never saw (it read that same span as one opaque scalar token via
// its coarser "scan to the next delimiter" fallback). When that happens,
// save_svalue_depth can exceed what the sizing pass ever populated --
// `sizes` may still be null, or the depth may exceed max_depth -- and
// indexing sizes[save_svalue_depth - 1] reads off the end of (or into a
// null) allocation. Treat that as the malformed input it is.
static bool get_restore_size(int* out) {
  if (!sizes || save_svalue_depth > max_depth) {
    return false;
  }
  *out = sizes[save_svalue_depth - 1];
  return true;
}

int svalue_save_size(svalue_t* v) {
  switch (v->type) {
    case T_STRING: {
      const char* cp = v->u.string;
      char c;
      int size = 0;

      while ((c = *cp++)) {
        if (c == '\\' || c == '"' || c == '\r') {
          size++;
        }
        size++;
      }
      return 3 + size;
    }

    case T_ARRAY: {
      svalue_t* sv = v->u.arr->item;
      int i = v->u.arr->size, size = 0;

      if (++save_svalue_depth > MAX_SAVE_SVALUE_DEPTH) {
        save_svalue_depth = 0;
        too_deep_save_error();
      }
      while (i--) {
        size += svalue_save_size(sv++);
      }
      save_svalue_depth--;
      return size + 5;
    }

    case T_CLASS: {
      svalue_t* sv = v->u.arr->item;
      int i = v->u.arr->size, size = 0;

      if (++save_svalue_depth > MAX_SAVE_SVALUE_DEPTH) {
        save_svalue_depth = 0;
        too_deep_save_error();
      }
      while (i--) {
        size += svalue_save_size(sv++);
      }
      save_svalue_depth--;
      return size + 5;
    }

    case T_MAPPING: {
      mapping_node_t **a = v->u.map->table, *elt;
      int j = v->u.map->table_size, size = 0;

      if (++save_svalue_depth > MAX_SAVE_SVALUE_DEPTH) {
        save_svalue_depth = 0;
        too_deep_save_error();
      }
      do {
        for (elt = a[j]; elt; elt = elt->next) {
          size += svalue_save_size(elt->values) + svalue_save_size(elt->values + 1);
        }
      } while (j--);
      save_svalue_depth--;
      return size + 5;
    }

    case T_NUMBER: {
      char buf[400];
      sprintf(buf, "%" LPC_INT_FMTSTR_P, v->u.number);
      return (strlen(buf) + 1);
    }
    case T_REAL: {
      char buf[400];
      sprintf(buf, "%" LPC_FLOAT_FMTSTR_P, v->u.real);
      return (strlen(buf) + 1);
    }
    default: {
      return 1;
    }
  }
}

void save_svalue(svalue_t* v, char** buf) {
  switch (v->type) {
    case T_STRING: {
      char* cp = *buf;
      const char* str = v->u.string;
      char c;

      *cp++ = '"';
      while ((c = *str++)) {
        if (c == '"' || c == '\\' || c == '\r') {
          *cp++ = '\\';
          *cp++ = c;
        } else {
          *cp++ = (c == '\n') ? '\r' : c;
        }
      }

      *cp++ = '"';
      *(*buf = cp) = '\0';
      return;
    }

    case T_ARRAY: {
      int i = v->u.arr->size;
      svalue_t* sv = v->u.arr->item;

      *(*buf)++ = '(';
      *(*buf)++ = '{';
      while (i--) {
        save_svalue(sv++, buf);
        *(*buf)++ = ',';
      }
      *(*buf)++ = '}';
      *(*buf)++ = ')';
      *(*buf) = '\0';
      return;
    }

    case T_CLASS: {
      int i = v->u.arr->size;
      svalue_t* sv = v->u.arr->item;

      *(*buf)++ = '(';
      *(*buf)++ = '/'; /* Why yes, this *is* a kludge! */
      while (i--) {
        save_svalue(sv++, buf);
        *(*buf)++ = ',';
      }
      *(*buf)++ = '/';
      *(*buf)++ = ')';
      *(*buf) = '\0';
      return;
    }

    case T_NUMBER: {
      sprintf(*buf, "%" LPC_INT_FMTSTR_P, v->u.number);
      (*buf) += strlen(*buf);
      return;
    }
    case T_REAL: {
      sprintf(*buf, "%" LPC_FLOAT_FMTSTR_P, v->u.real);
      (*buf) += strlen(*buf);
      return;
    }

    case T_MAPPING: {
      int j = v->u.map->table_size;
      mapping_node_t **a = v->u.map->table, *elt;

      *(*buf)++ = '(';
      *(*buf)++ = '[';
      do {
        for (elt = a[j]; elt; elt = elt->next) {
          save_svalue(elt->values, buf);
          *(*buf)++ = ':';
          save_svalue(elt->values + 1, buf);
          *(*buf)++ = ',';
        }
      } while (j--);

      *(*buf)++ = ']';
      *(*buf)++ = ')';
      *(*buf) = '\0';
      return;
    }
    case T_OBJECT:
    case T_FUNCTION:
    case T_PROMISE:
      // ignored
      break;
    default:
      debug_message("save_svalue: unknown type %d ignored.\n", v->type);
  }
}

// Grow the global `sizes` scratch array (see reset_restore_scratch()) so it
// can hold sizes[depth]. `depth` is a monotonic per-container counter over
// the WHOLE structure being sized (see restore_internal_size()'s `depth` vs
// `nest` comment) and, unlike `nest`, is not bounded by MAX_SAVE_SVALUE_DEPTH
// -- a pathologically wide (not deep) save-string can drive it arbitrarily
// high. Doubling `max_depth` without a bound would eventually overflow a
// signed int to <= 0 and loop forever; bail out and let the caller fail the
// size pre-pass cleanly instead.
static bool grow_restore_sizes(int depth) {
  if (!sizes) {
    max_depth = 128;
    while (max_depth <= depth) {
      if (max_depth > INT_MAX / 2) {
        return false;
      }
      max_depth <<= 1;
    }
    sizes = reinterpret_cast<int*>(
        DCALLOC(max_depth, sizeof(int), TAG_TEMPORARY, "restore_internal_size"));
  } else if (depth >= max_depth) {
    while (max_depth <= depth) {
      if (max_depth > INT_MAX / 2) {
        return false;
      }
      max_depth <<= 1;
    }
    sizes = RESIZE(sizes, max_depth, int, TAG_TEMPORARY, "restore_internal_size");
  }
  return true;
}

static int restore_internal_size(const char** str, int is_mapping, int depth, int nest) {
  const char* cp = *str;
  int size = 0;
  char c, delim, toggle = 0;

  // Bound *recursion* depth the same way the save path does (too_deep_save_error),
  // so a maliciously deep-nested save string (e.g. "({({({...") cannot recurse
  // until the C stack overflows. This must track true nesting depth (`nest`), NOT
  // `depth`: `depth` is save_svalue_depth, a monotonic index into sizes[] that
  // counts every container across the whole structure in DFS order and is only
  // reset at the outermost close. Bounding `depth` wrongly rejected valid
  // wide-but-shallow data (e.g. a mapping of a few hundred classes) as "too deep"
  // once the cumulative container count crossed the cap. Returning 0 fails the
  // size pre-pass so restore_size() reports an error before the restore recurses.
  if (nest > MAX_SAVE_SVALUE_DEPTH) {
    return 0;
  }

  delim = is_mapping ? ':' : ',';
  while ((c = *cp++)) {
    switch (c) {
      case '"': {
        while ((c = *cp++) != '"') {
          if ((c == '\0') || (c == '\\' && !*cp++)) {
            return 0;
          }
        }
        if (*cp++ != delim) {
          return 0;
        }
        size++;
        break;
      }

      case '(': {
        if (*cp == '{') {
          *str = ++cp;
          if (!restore_internal_size(str, 0, save_svalue_depth++, nest + 1)) {
            return 0;
          }
        } else if (*cp == '[') {
          *str = ++cp;
          if (!restore_internal_size(str, 1, save_svalue_depth++, nest + 1)) {
            return 0;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if (!restore_internal_size(str, 0, save_svalue_depth++, nest + 1)) {
            return 0;
          }
        } else {
          return 0;
        }

        if (*(cp = *str) != delim) {
          return 0;
        }
        cp++;
        size++;
        break;
      }

      case ']': {
        if (*cp++ == ')' && is_mapping) {
          *str = cp;
          if (!grow_restore_sizes(depth)) {
            return 0;
          }
          sizes[depth] = size;
          return 1;
        } else {
          return 0;
        }
      }

      case '/':
      case '}': {
        if (*cp++ == ')' && !is_mapping) {
          *str = cp;
          if (!grow_restore_sizes(depth)) {
            return 0;
          }
          sizes[depth] = size;
          return 1;
        } else {
          return 0;
        }
      }

      case ':':
      case ',': {
        if (c != delim) {
          return 0;
        }
        size++;
        break;
      }

      default: {
        if (!(cp = strchr(cp, delim))) {
          return 0;
        }
        cp++;
        size++;
      }
    }
    if (is_mapping) {
      delim = (toggle ^= 1) ? ',' : ':';
    }
  }
  return 0;
}

static int restore_size(const char** str, int is_mapping) {
  const char* cp = *str;
  int size = 0;
  char c, delim, toggle = 0;

  delim = is_mapping ? ':' : ',';

  while ((c = *cp++)) {
    switch (c) {
      case '"': {
        while ((c = *cp++) != '"') {
          if ((c == '\0') || (c == '\\' && !*cp++)) {
            return 0;
          }
        }

        if (*cp++ != delim) {
          return -1;
        }
        size++;
        break;
      }

      case '(': {
        if (*cp == '{') {
          *str = ++cp;
          if (!restore_internal_size(str, 0, save_svalue_depth++, 1)) {
            return -1;
          }
        } else if (*cp == '[') {
          *str = ++cp;
          if (!restore_internal_size(str, 1, save_svalue_depth++, 1)) {
            return -1;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if (!restore_internal_size(str, 0, save_svalue_depth++, 1)) {
            return -1;
          }
        } else {
          return -1;
        }

        if (*(cp = *str) != delim) {
          return -1;
        }
        cp++;
        size++;
        break;
      }

      case ']': {
        save_svalue_depth = 0;
        if (*cp++ == ')' && is_mapping) {
          *str = cp;
          return size;
        } else {
          return -1;
        }
      }

      case '/':
      case '}': {
        save_svalue_depth = 0;
        if (*cp++ == ')' && !is_mapping) {
          *str = cp;
          return size;
        } else {
          return -1;
        }
      }

      case ':':
      case ',': {
        if (c != delim) {
          return -1;
        }
        size++;
        break;
      }

      default: {
        if (!(cp = strchr(cp, delim))) {
          return -1;
        }
        cp++;
        size++;
      }
    }
    if (is_mapping) {
      delim = (toggle ^= 1) ? ',' : ':';
    }
  }
  return -1;
}

static int restore_interior_string(char** val, svalue_t* sv) {
  char* cp = *val;
  char *start = cp, *newstr;
  char c;
  int len;

  while ((c = *cp++) != '"') {
    switch (c) {
      case '\r': {
        *(cp - 1) = '\n';
        break;
      }

      case '\\': {
        char* news = cp - 1;

        if ((*news++ = *cp++)) {
          // The condition must stop on '\0' too, not just '"': an
          // unterminated escaped string (no closing quote before the end
          // of the buffer) otherwise falls into the plain-character branch
          // below, which copies the NUL byte and keeps looping -- an
          // unbounded read past the end of the allocation. The `if (c ==
          // '\0')` check after the loop only catches this correctly once
          // the loop itself can actually exit on NUL. (Sibling of the same
          // bug in restore_hash_string(), mapping.cc.)
          while ((c = *cp++) != '"' && c) {
            if (c == '\\') {
              if (!(*news++ = *cp++)) {
                return ROB_STRING_ERROR;
              }
            } else {
              if (c == '\r') {
                *news++ = '\n';
              } else {
                *news++ = c;
              }
            }
          }
          if (c == '\0') {
            return ROB_STRING_ERROR;
          }
          *news = '\0';
          *val = cp;
          newstr = new_string(len = (news - start), "restore_string");
          strcpy(newstr, start);
          if (!u8_validate(newstr)) {
            FREE_MSTR(newstr);
            return ROB_STRING_UTF8_ERROR;
          }
          sv->u.string = newstr;
          sv->type = T_STRING;
          sv->subtype = STRING_MALLOC;
          return 0;
        } else {
          return ROB_STRING_ERROR;
        }
      }

      case '\0': {
        return ROB_STRING_ERROR;
      }
    }
  }

  *val = cp;
  *--cp = '\0';
  len = cp - start;
  newstr = new_string(len, "restore_string");
  strcpy(newstr, start);
  if (!u8_validate(newstr)) {
    FREE_MSTR(newstr);
    return ROB_STRING_UTF8_ERROR;
  }
  sv->u.string = newstr;
  sv->type = T_STRING;
  sv->subtype = STRING_MALLOC;
  return 0;
}

static int parse_numeric(char** cpp, unsigned char c, svalue_t* dest) {
  char* cp = *cpp;
  LPC_INT res_int = 0;
  LPC_FLOAT res_float = 0;
  int neg = 0;

  if (c == '-') {
    neg = 1;
    res_int = 0;
    res_float = 0;
    c = *cp++;
    if (!isdigit(c)) {
      return 0;
    }
  } else {
    neg = 0;
  }
  res_int = c - '0';
  res_float = c - '0';

  while ((c = *cp++) && isdigit(c)) {
    res_int *= 10;
    res_int += c - '0';

    res_float *= 10;
    res_float += c - '0';
  }
  if (c == '.') {
    LPC_FLOAT f1 = 0.0, f2 = 10.0;

    c = *cp++;
    if (!c) {
      cp--;
      c = '0';
    }
    if (!isdigit(c)) {
      return 0;
    }

    do {
      f1 += (c - '0') / f2;
      f2 *= 10;
    } while ((c = *cp++) && isdigit(c));

    f1 += res_float;
    if (c == 'e') {
      int expo = 0;

      if ((c = *cp++) == '+') {
        while ((c = *cp++) && isdigit(c)) {
          expo *= 10;
          expo += (c - '0');
        }
        f1 *= pow(10.0, expo);
      } else if (c == '-') {
        while ((c = *cp++) && isdigit(c)) {
          expo *= 10;
          expo += (c - '0');
        }
        f1 *= pow(10.0, -expo);
      } else {
        return 0;
      }
    }

    dest->type = T_REAL;
    dest->u.real = (neg ? -f1 : f1);
    *cpp = cp;
    return 1;
  } else if (c == 'e') {
    int expo = 0;
    LPC_FLOAT f1;

    if ((c = *cp++) == '+') {
      while ((c = *cp++) && isdigit(c)) {
        expo *= 10;
        expo += (c - '0');
      }
      f1 = res_float * pow(10.0, expo);
    } else if (c == '-') {
      while ((c = *cp++) && isdigit(c)) {
        expo *= 10;
        expo += (c - '0');
      }
      f1 = res_float * pow(10.0, -expo);
    } else {
      return 0;
    }

    dest->type = T_REAL;
    dest->u.real = (neg ? -f1 : f1);
    *cpp = cp;
    return 1;
  } else {
    dest->type = T_NUMBER;
    dest->u.number = (neg ? -res_int : res_int);
    dest->subtype = 0;
    *cpp = cp;
    return 1;
  }
}

static void add_map_stats(mapping_t* m, int count) {
  total_mapping_nodes += count;
  total_mapping_size += count * sizeof(mapping_node_t);
#ifdef PACKAGE_MUDLIB_STATS
  add_array_size(&m->stats, count << 1);
#endif
  m->count = count;
}

static int restore_mapping(char** str, svalue_t* sv) {
  int size, i, mask, count = 0;
  unsigned long oi;
  char c;
  mapping_t* m;
  svalue_t key, value;
  mapping_node_t **a, *elt, *elt2;
  char* cp = *str;
  int err;

  if (save_svalue_depth) {
    if (!get_restore_size(&size)) {
      return ROB_MAPPING_ERROR;
    }
  } else if ((size = restore_size((const char**)str, 1)) < 0) {
    // A malformed / too-deeply-nested mapping must be reported as an error like
    // restore_array/restore_class do; returning 0 here signalled "success" yet
    // left the caller's svalue uninitialized.
    return ROB_MAPPING_ERROR;
  }

  if (!size) {
    *str += 2;
    sv->u.map = allocate_mapping(0);
    sv->type = T_MAPPING;
    return 0;
  }
  m = allocate_mapping(size >> 1); /* have to clean up after this or */
  a = m->table;                    /* we'll leak */
  mask = m->table_size;

  while (true) {
    switch (c = *cp++) {
      case '"': {
        *str = cp;
        if ((err = restore_hash_string(str, &key))) {
          goto key_error;
        }
        cp = *str;
        cp++;
        break;
      }

      case '(': {
        save_svalue_depth++;
        if (*cp == '[') {
          *str = ++cp;
          if ((err = restore_mapping(str, &key))) {
            goto key_error;
          }
        } else if (*cp == '{') {
          *str = ++cp;
          if ((err = restore_array(str, &key))) {
            goto key_error;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if ((err = restore_class(str, &key))) {
            goto key_error;
          }
        } else {
          goto generic_key_error;
        }
        cp = *str;
        cp++;
        break;
      }

      case ':': {
        key.u.number = 0;
        key.type = T_NUMBER;
        key.subtype = 0;
        break;
      }

      case ']':
        *str = ++cp;
        add_map_stats(m, count);
        sv->type = T_MAPPING;
        sv->u.map = m;
        return 0;

      case '-':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        if (!parse_numeric(&cp, c, &key)) {
          goto key_numeral_error;
        }
        break;

      default:
        goto generic_key_error;
    }

    /* At this point, key is a valid, referenced svalue and we're
       responsible for it */

    switch (c = *cp++) {
      case '"': {
        *str = cp;
        if ((err = restore_interior_string(str, &value))) {
          goto value_error;
        }
        cp = *str;
        cp++;
        break;
      }

      case '(': {
        save_svalue_depth++;
        if (*cp == '[') {
          *str = ++cp;
          if ((err = restore_mapping(str, &value))) {
            goto value_error;
          }
        } else if (*cp == '{') {
          *str = ++cp;
          if ((err = restore_array(str, &value))) {
            goto value_error;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if ((err = restore_class(str, &value))) {
            goto value_error;
          }
        } else {
          goto generic_value_error;
        }
        cp = *str;
        cp++;
        break;
      }

      case '-':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        if (!parse_numeric(&cp, c, &value)) {
          goto value_numeral_error;
        }
        break;

      case ',': {
        value.u.number = 0;
        value.type = T_NUMBER;
        value.subtype = 0;
        break;
      }

      default:
        goto generic_value_error;
    }

    /* both key and value are valid, referenced svalues */

    oi = MAP_SVAL_HASH(key);
    i = oi & mask;
    if ((elt2 = elt = a[i])) {
      do {
        /* This should never happen, but don't bail on it */
        if (msameval(&key, elt->values)) {
          free_svalue(&key, "restore_mapping: duplicate key");
          free_svalue(elt->values + 1, "restore_mapping: replaced value");
          *(elt->values + 1) = value;
          break;
        }
      } while ((elt = elt->next));
      if (elt) {
        continue;
      }
    } else if (!(--m->unfilled)) {
      if (growMap(m)) {
        a = m->table;
        if (oi & ++mask) {
          elt2 = a[i |= mask];
        }
        mask <<= 1;
        mask--;
      } else {
        add_map_stats(m, count);
        free_mapping(m);
        free_svalue(&key, "restore_mapping: out of memory");
        free_svalue(&value, "restore_mapping: out of memory");
        error("Out of memory\n");  // RestoreScratchScope resets the scratch state
      }
    }

    if (++count > MAX_MAPPING_SIZE) {
      add_map_stats(m, count - 1);
      free_mapping(m);
      free_svalue(&key, "restore_mapping: mapping too large");
      free_svalue(&value, "restore_mapping: mapping too large");
      mapping_too_large();  // error()s; RestoreScratchScope resets the scratch state
    }

    elt = new_map_node();
    *elt->values = key;
    *(elt->values + 1) = value;
    (a[i] = elt)->next = elt2;
  }

/* something went wrong */
value_numeral_error:
  free_svalue(&key, "restore_mapping: numeral value error");
key_numeral_error:
  add_map_stats(m, count);
  free_mapping(m);
  return ROB_NUMERAL_ERROR;
generic_value_error:
  free_svalue(&key, "restore_mapping: generic value error");
generic_key_error:
  add_map_stats(m, count);
  free_mapping(m);
  return ROB_MAPPING_ERROR;
value_error:
  free_svalue(&key, "restore_mapping: value error");
key_error:
  add_map_stats(m, count);
  free_mapping(m);
  return err;
}

static int restore_class(char** str, svalue_t* ret) {
  int size;
  char c;
  svalue_t* sv;
  char* cp = *str;
  int err;

  if (save_svalue_depth) {
    if (!get_restore_size(&size)) {
      return ROB_CLASS_ERROR;
    }
  } else if ((size = restore_size((const char**)str, 0)) < 0) {
    return ROB_CLASS_ERROR;
  }

  // allocate_class_by_size() validates `size` and error()s cleanly on an
  // out-of-range one; RestoreScratchScope resets the scratch state on the way.
  // Owned via RAII -- same reasoning as restore_array()'s v_owned above: a
  // nested restore call below can throw and skip the goto-based `error:`
  // cleanup, leaking this class.
  std::unique_ptr<array_t, void (*)(array_t*)> v_owned(allocate_class_by_size(size), free_class);
  array_t* v = v_owned.get(); /* after this point we have to clean up
                                         or we'll leak */
  sv = v->item;

  while (size--) {
    switch (c = *cp++) {
      case '"':
        *str = cp;
        if ((err = restore_interior_string(str, sv))) {
          goto generic_error;
        }
        cp = *str;
        cp++;
        sv++;
        break;

      case ',':
        sv++;
        break;

      case '(': {
        save_svalue_depth++;
        if (*cp == '[') {
          *str = ++cp;
          if ((err = restore_mapping(str, sv))) {
            goto error;
          }
        } else if (*cp == '{') {
          *str = ++cp;
          if ((err = restore_array(str, sv))) {
            goto error;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if ((err = restore_class(str, sv))) {
            goto error;
          }
        } else {
          goto generic_error;
        }
        sv++;
        cp = *str;
        cp++;
        break;
      }

      case '-':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        if (parse_numeric(&cp, c, sv)) {
          sv++;
        } else {
          goto numeral_error;
        }
        break;

      default:
        goto generic_error;
    }
  }

  cp += 2;
  *str = cp;
  ret->u.arr = v_owned.release();
  ret->type = T_CLASS;
  return 0;
/* something went wrong */
numeral_error:
  err = ROB_NUMERAL_ERROR;
  goto error;
generic_error:
  err = ROB_CLASS_ERROR;
error:
  return err;
}

static int restore_array(char** str, svalue_t* ret) {
  int size;
  char c;
  svalue_t* sv;
  char* cp = *str;
  int err;

  if (save_svalue_depth) {
    if (!get_restore_size(&size)) {
      return ROB_ARRAY_ERROR;
    }
  } else if ((size = restore_size((const char**)str, 0)) < 0) {
    return ROB_ARRAY_ERROR;
  }

  // allocate_array() error()s on an out-of-range `size` ("Illegal array
  // size"); RestoreScratchScope resets the scratch state on the way.
  // Owned via RAII: a nested restore_mapping()/restore_array()/
  // restore_class() call below can itself throw (a deeper oversized
  // element, OOM, mapping-too-large), which would skip the goto-based
  // `error:` cleanup entirely and leak this array. The destructor covers
  // every exit uniformly, so the explicit free_array() at `error:` below
  // is no longer needed either.
  std::unique_ptr<array_t, void (*)(array_t*)> v_owned(allocate_array(size), free_array);
  array_t* v = v_owned.get(); /* after this point we have to clean up
                                 or we'll leak */
  sv = v->item;

  while (size--) {
    switch (c = *cp++) {
      case '"':
        *str = cp;
        if ((err = restore_interior_string(str, sv))) {
          goto generic_error;
        }
        cp = *str;
        cp++;
        sv++;
        break;

      case ',':
        sv++;
        break;

      case '(': {
        save_svalue_depth++;
        if (*cp == '[') {
          *str = ++cp;
          if ((err = restore_mapping(str, sv))) {
            goto error;
          }
        } else if (*cp == '{') {
          *str = ++cp;
          if ((err = restore_array(str, sv))) {
            goto error;
          }
        } else if (*cp == '/') {
          *str = ++cp;
          if ((err = restore_class(str, sv))) {
            goto error;
          }
        } else {
          goto generic_error;
        }
        sv++;
        cp = *str;
        cp++;
        break;
      }

      case '-':
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7':
      case '8':
      case '9':
        if (parse_numeric(&cp, c, sv)) {
          sv++;
        } else {
          goto numeral_error;
        }
        break;

      default:
        goto generic_error;
    }
  }

  cp += 2;
  *str = cp;
  ret->u.arr = v_owned.release();
  ret->type = T_ARRAY;
  return 0;
/* something went wrong */
numeral_error:
  err = ROB_NUMERAL_ERROR;
  goto error;
generic_error:
  err = ROB_ARRAY_ERROR;
error:
  return err;
}

static int restore_string(char* val, svalue_t* sv) {
  char* cp = val;
  char *start = cp, *newstr;
  char c;
  int len;

  while ((c = *cp++) != '"') {
    switch (c) {
      case '\r': {
        *(cp - 1) = '\n';
        break;
      }

      case '\\': {
        char* news = cp - 1;
        if ((*news++ = *cp++)) {
          while ((c = *cp++) != '"' && c) {
            if (c == '\\') {
              if (!(*news++ = *cp++)) {
                return ROB_STRING_ERROR;
              }
            } else {
              if (c == '\r') {
                *news++ = '\n';
              } else {
                *news++ = c;
              }
            }
          }
          if ((c == '\0') || (*cp != '\0')) {
            return ROB_STRING_ERROR;
          }
          *news = '\0';
          newstr = new_string(news - start, "restore_string");
          strcpy(newstr, start);
          if (!u8_validate(newstr)) {
            FREE_MSTR(newstr);
            return ROB_STRING_UTF8_ERROR;
          }
          sv->u.string = newstr;
          sv->type = T_STRING;
          sv->subtype = STRING_MALLOC;
          return 0;
        }
      }
      // fall through
      case '\0': {
        return ROB_STRING_ERROR;
      }
    }
  }

  if (*cp--) {
    return ROB_STRING_ERROR;
  }
  *cp = '\0';
  len = cp - start;
  newstr = new_string(len, "restore_string");
  strcpy(newstr, start);
  if (!u8_validate(newstr)) {
    FREE_MSTR(newstr);
    return ROB_STRING_UTF8_ERROR;
  }
  sv->u.string = newstr;
  sv->type = T_STRING;
  sv->subtype = STRING_MALLOC;
  return 0;
}

/* for this case, the variable in question has been set to zero already,
   and we don't have to worry about preserving it */
int restore_svalue(char* cp, svalue_t* v) {
  int ret;
  char c;

  switch (c = *cp++) {
    case '"':
      return restore_string(cp, v);
    case '(': {
      RestoreScratchScope const scratch;
      if (*cp == '{') {
        cp++;
        ret = restore_array(&cp, v);
      } else if (*cp == '[') {
        cp++;
        ret = restore_mapping(&cp, v);
      } else if (*cp++ == '/') {
        ret = restore_class(&cp, v);
      } else {
        ret = ROB_GENERAL_ERROR;
      }
      return ret;
    }

    case '-':
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      if (!parse_numeric(&cp, c, v)) {
        return ROB_NUMERAL_ERROR;
      }
      break;

    default:
      v->type = T_NUMBER;
      v->u.number = 0;
  }

  return 0;
}

/* for this case, we're being careful and want to leave the value alone on
   an error */
static int safe_restore_svalue(char* cp, svalue_t* v) {
  int ret;
  svalue_t val = {};
  char c;

  val.type = T_NUMBER;
  switch (c = *cp++) {
    case '"':
      if ((ret = restore_string(cp, &val))) {
        return ret;
      }
      break;
    case '(': {
      {
        RestoreScratchScope const scratch;
        if (*cp == '{') {
          cp++;
          ret = restore_array(&cp, &val);
        } else if (*cp == '[') {
          cp++;
          ret = restore_mapping(&cp, &val);
        } else if (*cp++ == '/') {
          ret = restore_class(&cp, &val);
        } else {
          return ROB_GENERAL_ERROR;
        }
      }
      if (ret) {
        return ret;
      }
      break;
    }

    case '-':
    case '0':
    case '1':
    case '2':
    case '3':
    case '4':
    case '5':
    case '6':
    case '7':
    case '8':
    case '9':
      if (!parse_numeric(&cp, c, &val)) {
        return ROB_NUMERAL_ERROR;
      }
      break;

    default:
      val.type = T_NUMBER;
      val.u.number = 0;
  }
  free_svalue(v, "safe_restore_svalue");
  *v = val;
  return 0;
}

static int fgv_recurse(program_t* prog, int* idx, const char* name, lpc_type_t* type,
                       int check_nosave) {
  int i;
  for (i = 0; i < prog->num_inherited; i++) {
    if (fgv_recurse(prog->inherit[i].prog, idx, name, type, check_nosave)) {
      *type = DECL_MODIFY(prog->inherit[i].type_mod, *type);

      return 1;
    }
  }
  for (i = 0; i < prog->num_variables_defined; i++) {
    if (prog->variable_table[i] == name &&
        (!check_nosave || !(prog->variable_types[i] & DECL_NOSAVE))) {
      *idx += i;
      *type = prog->variable_types[i];
      return 1;
    }
  }
  *idx += prog->num_variables_defined;
  return 0;
}

int find_global_variable(program_t* prog, const char* const name, lpc_type_t* type,
                         int check_nosave) {
  int idx = 0;
  const char* str = findstring(name);

  if (str && fgv_recurse(prog, &idx, str, type, check_nosave)) {
    return idx;
  }

  return -1;
}

void restore_object_from_line(object_t* ob, char* line, int noclear) {
  char* space;
  svalue_t* v;
  char var[100];
  int idx;
  svalue_t* sv = ob->variables;
  int rc;
  lpc_type_t t;

  if (line[0] == '#') { /* ignore 'comments' in savefiles */
    return;
  }
  space = strchr(line, ' ');
  if (!space || ((space - line) >= sizeof(var))) {
    error("restore_object(): Illegal file format - 1 (%s).\n", line);
  }
  (void)strncpy(var, line, space - line);
  var[space - line] = '\0';
  idx = -1;
  if (ob->prog) {
    idx = find_global_variable(ob->prog, var, &t, 1);
  }
  if (idx == -1) {
    push_number(0);
    rc = restore_svalue(space + 1, sp);
  } else {
    v = &sv[idx];
    if (noclear) {
      rc = safe_restore_svalue(space + 1, v);
    } else {
      rc = restore_svalue(space + 1, v);
    }
  }
  if (rc & ROB_ERROR) {
    if (rc & ROB_GENERAL_ERROR) {
      error("restore_object(): Illegal general format while restoring %s.\n", var);
    } else if (rc & ROB_NUMERAL_ERROR) {
      error("restore_object(): Illegal numeric format while restoring %s.\n", var);
    } else if (rc & ROB_ARRAY_ERROR) {
      error("restore_object(): Illegal array format while restoring %s.\n", var);
    } else if (rc & ROB_MAPPING_ERROR) {
      error("restore_object(): Illegal mapping format while restoring %s.\n", var);
    } else if (rc & ROB_STRING_ERROR) {
      error("restore_object(): Illegal string format while restoring %s.\n", var);
    } else if (rc & ROB_STRING_UTF8_ERROR) {
      error("restore_object(): Invalid utf8 string while restoring %s.\n", var);
    } else if (rc & ROB_CLASS_ERROR) {
      error("restore_object(): Illegal class format while restoring %s.\n", var);
    }
  }
  if (idx == -1) {
    copy_and_push_string(var);
    apply("restore_lost_variable", ob, 2, ORIGIN_DRIVER);
  }
}

/*
 * Save an object to a file.
 * The routine checks with the function "valid_write()" in /obj/master.c
 * to assertain that the write is legal.
 * If 'save_zeros' is set, 0 valued variables will be saved
 */
static int save_object_recurse(program_t* prog, svalue_t** svp, int type, int save_zeros, FILE* f,
                               gzFile gzf) {
  int i;
  int textsize = 1;
  int tmp;
  int theSize;
  int oldSize;
  char *new_str, *p;

  for (i = 0; i < prog->num_inherited; i++) {
    if (!(tmp = save_object_recurse(prog->inherit[i].prog, svp, prog->inherit[i].type_mod | type,
                                    save_zeros, f, gzf))) {
      return 0;
    }
    textsize += tmp;
  }
  if (type & DECL_NOSAVE) {
    (*svp) += prog->num_variables_defined;
    return 1;
  }
  oldSize = -1;
  new_str = nullptr;
  for (i = 0; i < prog->num_variables_defined; i++) {
    if (prog->variable_types[i] & DECL_NOSAVE) {
      (*svp)++;
      continue;
    }
    save_svalue_depth = 0;
    theSize = svalue_save_size(*svp);

    // Try not to malloc/free too much.
    if (theSize > oldSize) {
      if (new_str) {
        FREE(new_str);
      }
      new_str = reinterpret_cast<char*>(DMALLOC(theSize, TAG_PERMANENT, "save_object: 2"));
      oldSize = theSize;
    }

    *new_str = '\0';
    p = new_str;
    save_svalue((*svp)++, &p);
    DEBUG_CHECK(p - new_str != theSize - 1, "Length miscalculated in save_object!");
    /* FIXME: shouldn't use fprintf() */
    if (save_zeros || new_str[0] != '0' || new_str[1] != 0) { /* Armidale */
      textsize += theSize;
      textsize += strlen(prog->variable_table[i]);
      textsize += 2;
      int result;
#ifdef HAVE_ZLIB
      if (gzf) {
        result = gzprintf(gzf, "%s %s\n", prog->variable_table[i], new_str);
      } else
#endif
      {
        result = fprintf(f, "%s %s\n", prog->variable_table[i], new_str);
      }
      if (result < 0) {
        debug_perror("save_object: printf", nullptr);
        FREE(new_str);
        return 0;
      }
    }
  }
  if (new_str) {
    FREE(new_str);
  }
  return textsize;
}

/*
 * Save an object to a file.
 * The routine checks with the function "valid_write()" in /obj/master.c
 * to assertain that the write is legal.
 * If 'save_zeros' is set, 0 valued variables will be saved
 */

static int save_object_recurse_str(program_t* prog, svalue_t** svp, int type, int save_zeros,
                                   char* buf, int bufsize) {
  int i;
  int textsize = 1;
  int tmp;
  int theSize;
  int oldSize;
  char *new_str, *p;

  for (i = 0; i < prog->num_inherited; i++) {
    if (!(tmp =
              save_object_recurse_str(prog->inherit[i].prog, svp, prog->inherit[i].type_mod | type,
                                      save_zeros, buf + textsize - 1, bufsize))) {
      return 0;
    }
    textsize += tmp - 1;
  }
  if (type & DECL_NOSAVE) {
    (*svp) += prog->num_variables_defined;
    return 1;
  }
  oldSize = -1;
  new_str = nullptr;
  for (i = 0; i < prog->num_variables_defined; i++) {
    if (prog->variable_types[i] & DECL_NOSAVE) {
      (*svp)++;
      continue;
    }
    save_svalue_depth = 0;
    theSize = svalue_save_size(*svp);
    if (textsize + theSize + 2 + strlen(prog->variable_table[i]) > bufsize) {
      return 0;
    }
    // Try not to malloc/free too much.

    if (theSize > oldSize) {
      if (new_str) {
        FREE(new_str);
      }
      new_str = reinterpret_cast<char*>(DMALLOC(theSize, TAG_PERMANENT, "save_object: 2"));
      oldSize = theSize;
    }

    *new_str = '\0';
    p = new_str;
    save_svalue((*svp)++, &p);
    DEBUG_CHECK(p - new_str != theSize - 1, "Length miscalculated in save_object!");
    if (save_zeros || new_str[0] != '0' || new_str[1] != 0) { /* Armidale */
      if (sprintf(buf + textsize - 1, "%s %s\n", prog->variable_table[i], new_str) < 0) {
        debug_perror("save_object: fprintf", nullptr);
        FREE(new_str);
        return 0;
      }
      textsize += theSize;
      textsize += strlen(prog->variable_table[i]);
      textsize++;
    }
  }
  if (new_str) {
    FREE(new_str);
  }
  return textsize;
}

namespace {
int sel = -1;
const int SAVE_EXTENSION_GZ_LENGTH = strlen(SAVE_GZ_EXTENSION);
}  // namespace

int save_object(object_t* ob, const char* file, int save_zeros) {
  char *name, *p;
  static char save_name[256], tmp_name[256];
  int len;
  FILE* f;
  int success;
  svalue_t* v;

  gzFile gzf;
  int save_compressed;

  if (save_zeros & 2) {
    save_compressed = 1;
    save_zeros &= ~2;
  } else {
    save_compressed = 0;
  }
#ifndef HAVE_ZLIB
  // No zlib on this build (wasm): degrade to a plain-text save so the
  // data is still written and restorable.
  save_compressed = 0;
#endif

  if (ob->flags & O_DESTRUCTED) {
    return 0;
  }

  len = strlen(file);
  if (len > 4 && strcmp(file + len - 4, ".lpc") == 0) {
    len -= 4;
  } else if (len > 2 && file[len - 2] == '.' && file[len - 1] == 'c') {
    len -= 2;
  }

  if (sel == -1) {
    sel = strlen(SAVE_EXTENSION);
  }
  if (len >= sel && strcmp(file + len - sel, SAVE_EXTENSION) == 0) {
    len -= sel;
  }

  // Copy only the KEPT prefix: `file` may still carry a stripped source
  // extension, and ".lpc" (4) is longer than the ".o" headroom (2) --
  // strcpy'ing the whole string overflowed the buffer (ASan-caught by
  // the save_object("/sf.lpc") testsuite case; the legacy ".c" strip
  // fit only by coincidence).
  if (save_compressed) {
    name = new_string(len + SAVE_EXTENSION_GZ_LENGTH, "save_object");
    memcpy(name, file, len);
    strcpy(name + len, SAVE_GZ_EXTENSION);
  } else {
    name = new_string(len + sel, "save_object");
    memcpy(name, file, len);
    strcpy(name + len, SAVE_EXTENSION);
  }

  push_malloced_string(name); /* errors */

  vm::Value filev = check_valid_path(name, ob, "save_object", 1);
  free_string_svalue(sp--);
  if (!filev.is(T_STRING)) {
    error("Denied write permission in save_object().\n");
  }
  file = filev->u.string;

  // Record the program's ACTUAL source file (carries the real .lpc/.c
  // extension) instead of guessing an extension onto the object name.
  strcpy(save_name, ob->prog->filename);
  if ((p = strrchr(save_name, '#')) != nullptr) {
    *p = '\0';
  }

  /*
   * Write the save-files to different directories, just in case
   * they are on different file systems.
   */
  sprintf(tmp_name, "%.250s.tmp", file);

  gzf = nullptr;
  f = nullptr;
#ifdef HAVE_ZLIB
  if (save_compressed) {
    gzf = gzopen(tmp_name, "wb");
    if (!gzf) {
      error("Could not open /%s for a save.\n", tmp_name);
    }
    if (!gzprintf(gzf, "#/%s\n", ob->prog->filename)) {
      // error() throws; close the handle first or it leaks for good.
      gzclose(gzf);
      error("Could not write to /%s for a save.\n", tmp_name);
    }
  } else
#endif
  {
    if (!(f = fopen(tmp_name, "wb"))) {
      error("Could not open /%s for a save.\n", tmp_name);
    }
    if (fprintf(f, "#/%s\n", save_name) < 0) {
      fclose(f);
      error("Could not write to /%s for a save.\n", tmp_name);
    }
  }
  v = ob->variables;

  success = save_object_recurse(ob->prog, &v, 0, save_zeros, f, gzf);

#ifdef HAVE_ZLIB
  if (gzf && gzclose(gzf)) {
    debug_perror("save_object", file);
    success = 0;
  }
#endif

  if (f && fclose(f) < 0) {
    debug_perror("save_object", file);
    success = 0;
  }

  if (!success) {
    debug_message("Failed to completely save file. Disk could be full.\n");
    if (std::remove(tmp_name) != 0 && errno != ENOENT) {
      debug_perror("save_object: remove", tmp_name);
    }
  } else {
    std::error_code error_code;
    auto base = fs::current_path(error_code);
    fs::rename(base / fs::path(tmp_name), base / fs::path(file), error_code);
    if (error_code) {
      debug_message("Failed to rename /%s to /%s: Error: %d (%s)\n", tmp_name, file,
                    error_code.value(), error_code.message().c_str());
      if (std::remove(tmp_name) != 0 && errno != ENOENT) {
        debug_perror("save_object: remove", tmp_name);
      }
      debug_message("Failed to save object!\n");
      // The save file was never created: report the failure to the caller
      // instead of returning the byte count as a success.
      success = 0;
    } else if (save_compressed) {
      char buf[1024];
      // When compressed, unlink the uncompressed name too.
      strcpy(buf, file);
      len = strlen(buf) - SAVE_EXTENSION_GZ_LENGTH;
      strcpy(buf + len, SAVE_EXTENSION);
      if (std::remove(buf) != 0 && errno != ENOENT) {
        debug_perror("save_object: remove", buf);
      }
    }
  }

  return success;
}

int save_object_str(object_t* ob, int save_zeros, char* saved, int size) {
  char* p;
  int success;
  svalue_t* v;
  char* now = saved;
  int left;
  if (ob->flags & O_DESTRUCTED) {
    return 0;
  }
  strcpy(now, "#/");
  now += 2;
  // Same as save_object: the program's real source name, no guessing.
  strcpy(now, ob->prog->filename);
  if ((p = strrchr(now, '#')) != nullptr) {
    *p = '\0';
  }
  now = now + strlen(now);
  *now++ = '\n';
  left = size - (now - saved);
  *now = 0;
  /*
   * Write the save-files to different directories, just in case
   * they are on different file systems.
   */
  v = ob->variables;
  success = save_object_recurse_str(ob->prog, &v, 0, save_zeros, now, left);

  if (!success) {
    debug_message("Failed to completely save file. string size too small?.\n");
  }
  return success;
}

static void cns_just_count(int* idx, program_t* prog) {
  int i;

  for (i = 0; i < prog->num_inherited; i++) {
    cns_just_count(idx, prog->inherit[i].prog);
  }
  *idx += prog->num_variables_defined;
}

static void cns_recurse(object_t* ob, int* idx, program_t* prog) {
  int i;

  for (i = 0; i < prog->num_inherited; i++) {
    if (prog->inherit[i].type_mod & DECL_NOSAVE) {
      cns_just_count(idx, prog->inherit[i].prog);
    } else {
      cns_recurse(ob, idx, prog->inherit[i].prog);
    }
  }
  for (i = 0; i < prog->num_variables_defined; i++) {
    if (!(prog->variable_types[i] & DECL_NOSAVE)) {
      free_svalue(&ob->variables[*idx + i], "cns_recurse");
      ob->variables[*idx + i] = const0u;
    }
  }
  *idx += prog->num_variables_defined;
}

void clear_non_statics(object_t* ob) {
  int idx = 0;
  cns_recurse(ob, &idx, ob->prog);
}

void restore_object_from_buff(object_t* ob, const char* buf, int noclear) {
  std::istringstream input(buf);
  std::string line;
  while (std::getline(input, line, '\n')) {
    if (ends_with(line, "\r")) {
      line = line.substr(0, line.length() - 1);
    }
    // FIXME: some restore function needs to modify string inplace.
    std::vector<char> tmp(line.length() + 1);
    std::copy(line.begin(), line.end(), tmp.begin());
    tmp[line.length()] = '\0';

    // May error().
    restore_object_from_line(ob, tmp.data(), noclear);
  }
}

int restore_object(object_t* ob, const char* file, int noclear) {
  object_t* save = current_object;

  if (ob->flags & O_DESTRUCTED) {
    return 0;
  }

  std::string filename(file);

  // First get rid of all extensions (both source spellings).
  if (ends_with(filename, ".lpc")) {
    filename = filename.substr(0, filename.length() - 4);
  } else if (ends_with(filename, ".c")) {
    filename = filename.substr(0, filename.length() - 2);
  } else if (ends_with(filename, SAVE_EXTENSION)) {
    filename = filename.substr(0, filename.length() - strlen(SAVE_EXTENSION));
  } else if (ends_with(filename, SAVE_GZ_EXTENSION)) {
    filename = filename.substr(0, filename.length() - SAVE_EXTENSION_GZ_LENGTH);
  }

#ifdef HAVE_ZLIB
  // Check if GZ file exists.
  struct stat st;
  std::string filename_gz = filename + SAVE_GZ_EXTENSION;
  // Eliminate leading '/' for checking with stat().
  while (filename_gz[0] == '/') {
    filename_gz = filename_gz.substr(1);
  }
  if (stat(filename_gz.c_str(), &st) != -1) {
    filename = "/" + filename_gz;
  } else {
    filename = filename + SAVE_EXTENSION;
  }
#else
  // No zlib on this build (wasm): compressed saves cannot be read, so
  // only the plain-text save file is considered.
  filename = filename + SAVE_EXTENSION;
#endif

  // valid read permission.
  vm::Value filev = check_valid_path(filename.c_str(), ob, "restore_object", 0);
  if (!filev.is(T_STRING)) {
    error("restore_object: read permission denied: %s.\n", filename.c_str());
  }
  file = filev->u.string;

  // With zlib these reads go through gzopen, which transparently handles
  // both gzip'd and plain save files; without it, plain stdio.
#ifdef HAVE_ZLIB
  gzFile gzf = gzopen(file, "rb");
#else
  FILE* gzf = fopen(file, "rb");
#endif
  if (gzf == nullptr) {
    // Compat: do not return error, if there are no save files.
    return 0;
  }

  // It is possible to have a gzip that decompress into infinite memory, we
  // obviously want to prevent that..
  const int max_memory = 1 << 30;  // 1GB

  int chunk = 65536;
  std::vector<char> buf(chunk);
  int total_bytes_read = 0;
  while (true) {
#ifdef HAVE_ZLIB
    int bytes_read = gzread(gzf, buf.data() + total_bytes_read, chunk);

    // Error reading gzip file.
    if (bytes_read < 0) {
      int err;
      std::string errstr(gzerror(gzf, &err));
      gzclose(gzf);
      error("restore_object: Error reading file: %s,  error: %s.\n", file, errstr.c_str());
    }
#else
    int bytes_read = fread(buf.data() + total_bytes_read, 1, chunk, gzf);

    if (bytes_read < chunk && ferror(gzf)) {
      fclose(gzf);
      error("restore_object: Error reading file: %s.\n", file);
    }
#endif
    // Read successfully
    total_bytes_read += bytes_read;

    // Avoid use up all memory.
    if (bytes_read == chunk) {
      if (buf.size() >= max_memory) {
        // error() throws; close the handle first or it leaks for good.
#ifdef HAVE_ZLIB
        gzclose(gzf);
#else
        fclose(gzf);
#endif
        error("restore_object: Maximum memory limit %d reached trying to read file: %s.\n",
              max_memory, file);
      }
      buf.resize(buf.size() + chunk);
      continue;
    }

    buf[total_bytes_read] = '\0';
    break;
  }
#ifdef HAVE_ZLIB
  gzclose(gzf);
#else
  fclose(gzf);
#endif

  // Compat: ignore empty file.
  if (total_bytes_read == 0) {
    return 0;
  }

  current_object = ob;

  /* This next bit added by Armidale@Cyberworld 1/1/93
   * If 'noclear' flag is not set, all non-static variables will be
   * initialized to 0 when restored.
   */
  if (!noclear) {
    clear_non_statics(ob);
  }

  restore_object_from_buff(ob, buf.data(), noclear);

  current_object = save;
  debug(d_flag, "Object /%s restored from /%s.\n", ob->obname, file);

  return 1;
}

void restore_variable(svalue_t* var, char* str) {
  int rc;
  rc = restore_svalue(str, var);

  if (rc & ROB_ERROR) {
    *var = const0; /* clean up */
    if (rc & ROB_GENERAL_ERROR) {
      error("restore_object(): Illegal general format.\n");
    } else if (rc & ROB_NUMERAL_ERROR) {
      error("restore_object(): Illegal numeric format.\n");
    } else if (rc & ROB_ARRAY_ERROR) {
      error("restore_object(): Illegal array format.\n");
    } else if (rc & ROB_MAPPING_ERROR) {
      error("restore_object(): Illegal mapping format.\n");
    } else if (rc & ROB_STRING_ERROR) {
      error("restore_object(): Illegal string format.\n");
    } else if (rc & ROB_STRING_UTF8_ERROR) {
      error("restore_object(): string is not valid utf8.\n");
    } else if (rc & ROB_CLASS_ERROR) {
      error("restore_object(): Illegal class format.\n");
    }
  }
}

void dealloc_object(object_t* ob, const char* from) {
#ifdef DEBUG
  object_t* prev_all = 0;
#endif

  debug(d_flag, "free_object: /%s.\n", ob->obname);

  if (!(ob->flags & O_DESTRUCTED)) {
    if (ob->next_all != ob) { /* This is fatal, and should never happen. */
      fatal("FATAL: Object %p /%s ref count 0, but not destructed (from %s).\n", ob, ob->obname,
            from);
    } else {
      destruct_object(ob);
      return;
    }
  }
  DEBUG_CHECK(ob->interactive, "Tried to free an interactive object.\n");
  /*
   * If the program is freed, then we can also free the variable
   * declarations.
   */
  if (ob->prog) {
    /* Release the variable block's CONTENTS while prog (the count) is
     * still around. On the normal teardown path destruct2() already
     * zeroed them, but an object whose ref count drops to 0 while still
     * on the destruct queue (before its remove_destructed_objects()
     * sweep) arrives here with the contents intact -- freeing just the
     * block leaked every reference the globals held. A variable
     * containing this very object is safe: its ref is already 0, so
     * int_free_svalue's underflow guard makes the nested free a no-op. */
    if (ob->variables) {
      for (int i = 0; i < ob->prog->num_variables_total; i++) {
        free_svalue(&ob->variables[i], "dealloc_object");
      }
    }
    tot_alloc_object_size -=
        (ob->prog->num_variables_total - 1) * sizeof(svalue_t) + sizeof(object_t);
    free_prog(&ob->prog);
    ob->prog = nullptr;
  }
  if (ob->variables) {
    FREE(ob->variables);
    ob->variables = nullptr;
  }
  if (ob->replaced_program) {
    FREE_MSTR(ob->replaced_program);
    ob->replaced_program = nullptr;
  }
#ifdef PRIVS
  if (ob->privs) {
    free_string(ob->privs);
  }
#endif
  cancel_pending_replace_program(ob);
  if (ob->obname) {
    debug(d_flag, "Free object /%s\n", ob->obname);

    DEBUG_CHECK1(ObjectTable::instance().find(ob->obname) == ob,
                 "Freeing object /%s but name still in name table", ob->obname);
    FREE((char*)ob->obname);
    SETOBNAME(ob, nullptr);
  }
  // Unlink from the destruct queue if this object is still awaiting its
  // remove_destructed_objects() sweep -- an early drop to ref 0 (e.g.
  // reclaim_objects() freeing a stray reference to a destructed object)
  // reaches here first, and leaving it queued would have the sweep call
  // destruct2() on freed memory (an ASan-confirmed heap-use-after-free).
  // The queue lives on its own next_destruct link, so this unlink can
  // never disturb next_all/prev_all (which DEBUG builds use below for the
  // obj_list_dangling leak-hunting list).
  if (obj_list_destruct == ob) {
    obj_list_destruct = ob->next_destruct;
  } else if (obj_list_destruct) {
    for (object_t* q = obj_list_destruct; q->next_destruct; q = q->next_destruct) {
      if (q->next_destruct == ob) {
        q->next_destruct = ob->next_destruct;
        break;
      }
    }
  }
  ob->next_destruct = nullptr;
#ifdef DEBUG
  prev_all = ob->prev_all;
  if (prev_all) {
    prev_all->next_all = ob->next_all;
    if (ob->next_all) {
      ob->next_all->prev_all = prev_all;
    }
  } else {
    obj_list_dangling = ob->next_all;
    if (obj_list_dangling) {
      obj_list_dangling->prev_all = 0;
    }
  }
  ob->next_all = 0;
  ob->prev_all = 0;
  tot_dangling_object--;
#endif
  tot_alloc_object--;
  FREE((char*)ob);
}

void free_object(object_t** ob, const char* const from) {
  // note that we get a pointer to a pointer unlike MudOS where it's a pointer
  // to the object
  // this is so we can clear the variable holding the reference as that
  // shouldn't be used anymore
  // after freeing it! don't set to NULL as that might still hide such bugs, and
  // I suspect it may
  // be related to some of the corrupted memory crashes (which dw stopped doing,
  // oh well, I'm sure it
  // will be back.) Better to find and fix than to hide!
  if (*ob == nullptr) {
    return;
  }
  (*ob)->ref--;

  if ((*ob)->ref > 0) {
    *ob = (object_t*)9;
    return;
  }
  dealloc_object(*ob, from);
  *ob = (object_t*)1;
}

/*
 * Allocate the variable block for an object: a separate allocation (so
 * recompile_object() can swap programs with a different variable count on the
 * live object), always at least one svalue so ob->variables is never
 * null, every slot nil.
 */
svalue_t* allocate_object_variables(int num_var) {
  int n = num_var ? num_var : 1;
  auto* vars =
      reinterpret_cast<svalue_t*>(DMALLOC(n * sizeof(svalue_t), TAG_OBJ_VARS, "object variables"));
  for (int i = 0; i < n; i++) {
    vars[i] = const0u;
  }
  return vars;
}

/*
 * Allocate an empty object, and set all variables to 0.
 */
object_t* get_empty_object(int num_var) {
  object_t* ob;
  int size = sizeof(object_t) + (num_var - !!num_var) * sizeof(svalue_t);

  tot_alloc_object++;
  tot_alloc_object_size += size;
  ob = reinterpret_cast<object_t*>(DMALLOC(sizeof(object_t), TAG_OBJECT, "get_empty_object"));
  memset(ob, 0, sizeof(object_t));
  ob->ref = 1;
  ob->variables = allocate_object_variables(num_var);
  return ob;
}

namespace {
void set_nextreset(object_t* ob) {
  auto time_to_reset_secs = CONFIG_INT(__TIME_TO_RESET__);
  if (CONFIG_INT(__RC_RANDOMIZED_RESETS__)) {
    time_to_reset_secs = time_to_reset_secs / 2 + random_number(time_to_reset_secs / 2);
  }
  ob->next_reset =
      g_current_gametick + time_to_next_gametick(std::chrono::seconds(time_to_reset_secs));
}
}  // namespace

void reset_object(object_t* ob) {
  set_nextreset(ob);
  save_command_giver(nullptr);
  set_eval(max_eval_cost);
  if (!safe_apply(APPLY_RESET, ob, 0, ORIGIN_DRIVER)) {
    /* no reset() in the object */
    ob->flags &= ~O_WILL_RESET; /* don't call it next time */
  }
  restore_command_giver();
  ob->flags |= O_RESET_STATE;
}

void call_create(object_t* ob, int num_arg) {
  /* Be sure to update time first ! */
  set_nextreset(ob);

  call___INIT(ob);

  if (ob->flags & O_DESTRUCTED) {
    pop_n_elems(num_arg);
    return; /* sigh */
  }

  apply(APPLY_CREATE, ob, num_arg, ORIGIN_DRIVER);

  if ((g_hook_mask & HOOK_MASK_OBJECT_CREATE) && !(ob->flags & O_DESTRUCTED)) {
    hook_dispatch_object_create(ob);
  }

  ob->flags |= O_RESET_STATE;
}

#ifdef F_SET_HIDE
int object_visible(object_t* ob) {
  if (ob->flags & O_HIDDEN) {
    if (current_object->flags & O_HIDDEN) {
      return 1;
    }

    return valid_hide(current_object);
  } else {
    return 1;
  }
}
#endif

void reload_object(object_t* obj) {
  int i;

  if (!obj->prog) {
    return;
  }
  for (i = 0; i < obj->prog->num_variables_total; i++) {
    free_svalue(&obj->variables[i], "reload_object");
    obj->variables[i] = const0u;
  }
#if defined(PACKAGE_SOCKETS) || defined(PACKAGE_EXTERNAL)
  if (obj->flags & O_EFUN_SOCKET) {
    close_referencing_sockets(obj);
  }
#endif

/*
 * If this is the first object being shadowed by another object, then
 * destruct the whole list of shadows.
 */
#ifndef NO_SHADOWS
  if (obj->shadowed && !obj->shadowing) {
    object_t* ob2;
    object_t* otmp;

    for (ob2 = obj->shadowed; ob2;) {
      otmp = ob2;
      ob2 = ob2->shadowed;
      otmp->shadowed = nullptr;
      otmp->shadowing = nullptr;
      destruct_object(otmp);
    }
  }
  /*
   * The chain of shadows is a double linked list. Take care to update it
   * correctly.
   */
  if (obj->shadowing) {
    obj->shadowing->shadowed = obj->shadowed;
  }
  if (obj->shadowed) {
    obj->shadowed->shadowing = obj->shadowing;
  }
  obj->shadowing = nullptr;
  obj->shadowed = nullptr;
#endif
  remove_living_name(obj);
  set_heart_beat(obj, 0);
  remove_all_call_out(obj);
  cancel_pending_replace_program(obj);
#ifndef NO_LIGHT
  add_light(obj, -(obj->total_light));
#endif
#ifdef PACKAGE_UIDS
#ifdef AUTO_SETEUID
  obj->euid = obj->uid;
#else
  obj->euid = NULL;
#endif
#endif
  call_create(obj, 0);
}

void get_objects(object_t*** list, int* size, get_objectsfn_t callback, void* data) {
  object_t* ob;
#ifdef F_SET_HIDE
  int display_hidden = 0;

  if (num_hidden > 0) {
    if (current_object->flags & O_HIDDEN) {
      display_hidden = 1;
    } else {
      display_hidden = valid_hide(current_object);
    }
  }
  *list = reinterpret_cast<object_t**>(
      new_string(((tot_alloc_object - (display_hidden ? 0 : num_hidden)) * sizeof(object_t*)) - 1,
                 "get_objects"));
#else
  *list = (object_t**)new_string((tot_alloc_object * sizeof(object_t*)) - 1, "get_objects");
#endif

  if (!*list) {
    fatal("Out of memory!\n");
  }
  push_malloced_string(reinterpret_cast<char*>(*list));

  for (*size = 0, ob = obj_list; ob; ob = ob->next_all) {
#ifdef F_SET_HIDE
    if (!display_hidden && (ob->flags & O_HIDDEN)) {
      continue;
    }
#endif
    if (!callback || callback(ob, data)) {
      (*list)[(*size)++] = ob;
    }
  }
}

static object_t* command_giver_stack[CFG_MAX_CALL_DEPTH + 1];
object_t** cgsp = command_giver_stack;

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_command_giver_stack(void) {
  object_t** ob;

  for (ob = &command_giver_stack[1]; ob <= cgsp; ob++) {
    if (*ob) {
      (*ob)->extra_ref++;
    }
  }
  if (command_giver) {
    command_giver->extra_ref++;
  }
}
#endif

/* set a new command giver, saving the old one */
void save_command_giver(object_t* ob) {
  DEBUG_CHECK(cgsp == &command_giver_stack[CFG_MAX_CALL_DEPTH], "command_giver stack overflow");
  *(++cgsp) = command_giver;

  command_giver = ob;
  if (command_giver) {
    add_ref(command_giver, "save_command_giver");
  }
}

/* restore the saved command giver */
void restore_command_giver(void) {
  if (command_giver) {
    free_object(&command_giver, "command_giver_error_handler");
  }
  DEBUG_CHECK(cgsp == command_giver_stack, "command_giver stack underflow");
  command_giver = *(cgsp--);
}

/* set a new command giver */
void set_command_giver(object_t* ob) {
  if (command_giver) {
    free_object(&command_giver, "set_command_giver");
  }

  command_giver = ob;
  if (command_giver != nullptr) {
    add_ref(command_giver, "set_command_giver");
  }
}

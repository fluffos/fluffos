#include "base/package_api.h"

#include "thirdparty/scope_guard/scope_guard.hpp"  // DEFER

#include <algorithm>
#include <string>
#include <string_view>
#include <map>
#include <vector>

#include <dirent.h>    // zone_names() walks the zoneinfo tree
#include <sys/stat.h>  // for struct stat

#include <memory>  // for std::unique_ptr (deep_copy_* error-unwind guards)

#include "packages/core/heartbeat.h"
#include "packages/core/add_action.h"
#include "packages/core/file.h"

enum { MAX_COLOUR_STRING = 200 };

/* should be done in configure */

#ifdef F_REAL_TIME
vm::Value f_real_time(vm::EfunArgs&) { return static_cast<LPC_INT>(time(nullptr)); }
#endif

#ifdef F_COMPRESSEDP
vm::Value f_compressedp(vm::EfunArgs&, object_t* ob) {
  int i;

  i = ob->interactive && (ob->interactive->iflags & USING_COMPRESS);
  return i != 0;
}
#endif

/*
 * This differs from the livings() efun in that this efun only returns
 * objects which have had set_living_name() called as well as
 * enable_commands().  The other major difference is that this is
 * substantially faster.
 */
#ifdef F_NAMED_LIVINGS
vm::Value f_named_livings(vm::EfunArgs&) {
  auto max_array_size = CONFIG_INT(__MAX_ARRAY_SIZE__);
  int const table_size = CONFIG_INT(__LIVING_HASH_TABLE_SIZE__);
  object_t* ob;

#ifdef F_SET_HIDE
  /* valid_hide() is a master apply -- arbitrary LPC that can destruct
   * objects or rename livings -- so ask it before the walk (only when a
   * hidden living exists, as before), never in the middle of one. */
  bool display_hidden = false;
  bool any_hidden = false;
  for (int i = 0; i < table_size && !any_hidden; i++) {
    for (ob = hashed_living[i]; ob; ob = ob->next_hashed_living) {
      if ((ob->flags & O_ENABLE_COMMANDS) && (ob->flags & O_HIDDEN)) {
        any_hidden = true;
        break;
      }
    }
  }
  if (any_hidden) {
    display_hidden = valid_hide(current_object) != 0;
  }
#endif

  std::vector<object_t*> found;
  for (int i = 0; i < table_size; i++) {
    for (ob = hashed_living[i]; ob; ob = ob->next_hashed_living) {
      if (!(ob->flags & O_ENABLE_COMMANDS)) {
        continue;
      }
#ifdef F_SET_HIDE
      if ((ob->flags & O_HIDDEN) && !display_hidden) {
        continue;
      }
#endif
      if (found.size() == static_cast<size_t>(max_array_size)) {
        break;
      }
      found.push_back(ob);
    }
  }

  array_t* vec = allocate_empty_array(found.size());
  for (size_t k = 0; k < found.size(); k++) {
    vec->item[k].type = T_OBJECT;
    vec->item[k].u.ob = found[k];
    add_ref(found[k], "livings");
  }
  return vm::Value::refed(vec);
}
#endif

/* I forgot who wrote this, please claim it :) */
#ifdef F_REMOVE_SHADOW
vm::Value f_remove_shadow(vm::EfunArgs&, object_t* ob) {
  if (ob == nullptr || (ob->shadowing == nullptr && ob->shadowed == nullptr)) {
    return 0;
  } else {
    if (ob->shadowed) {
      ob->shadowed->shadowing = ob->shadowing;
    }
    if (ob->shadowing) {
      ob->shadowing->shadowed = ob->shadowed;
    }
    ob->shadowing = ob->shadowed = nullptr;
    return 1;
  }
}
#endif

/* This was originally written my Malic for Demon.  I rewrote parts of it
   when I added it (added function support, etc) -Beek */
#ifdef F_QUERY_NOTIFY_FAIL
vm::Value f_query_notify_fail(vm::EfunArgs&) {
  const char* p;

  if (command_giver && command_giver->interactive) {
    if (command_giver->interactive->iflags & NOTIFY_FAIL_FUNC) {
      return vm::Value::addref(command_giver->interactive->default_err_message.f);
    }
    if ((p = command_giver->interactive->default_err_message.s)) {
      return vm::Value::str_shared(p);
    }
  }
  return 0;
}
#endif

/* Beek again */
#ifdef F_STORE_VARIABLE
void f_store_variable(vm::EfunArgs&, vm::StringArg var_name, vm::Arg value,
                      std::optional<object_t*> target) {
  int idx;
  lpc_type_t type;

  const char* name = var_name.c_str();
  object_t* ob = target.value_or(current_object);

  idx = find_global_variable(ob->prog, name, &type, 0);
  if (idx == -1 || (ob != current_object && (type & DECL_PRIVATE))) {
    error("Variable named '%s' does not exist or is not visible!\n", name);
  }
  assign_svalue(&ob->variables[idx], value.sv());
}
#endif

#ifdef F_FETCH_VARIABLE
vm::Value f_fetch_variable(vm::EfunArgs&, vm::StringArg var_name, std::optional<object_t*> target) {
  int idx;
  lpc_type_t type;

  const char* name = var_name.c_str();
  object_t* ob = target.value_or(current_object);

  idx = find_global_variable(ob->prog, name, &type, 0);

  if (idx == -1 || (ob != current_object && (type & DECL_PRIVATE))) {
    error("Variable named '%s' does not exist or is not visible!\n", name);
  }
  return vm::Value::copy(&ob->variables[idx]);
}
#endif

/* Gudu@VR wrote copy_array() and copy_mapping() which this is heavily
 * based on.  I made it into a general copy() efun which incorporates
 * both. -Beek
 */
#ifdef F_COPY
struct DeepCopyCtx {
  mapping_t* dest;
  int* depth;
};

static void deep_copy_svalue(svalue_t* /*from*/, svalue_t* /*to*/, int* /*depth*/);

// The deep_copy_* helpers must survive an error() unwind from a nested
// deep_copy_svalue() -- the MAX_SAVE_SVALUE_DEPTH cap fires on every
// self-referential (cyclic) structure, and mapping_too_large() can fire from
// doCopy(). Two rules keep that safe: allocate the destination ZEROED (the
// _empty_ allocators leave svalues uninitialized, which the Debug memory
// checker would then walk), and hold it in a unique_ptr so the half-built
// copy is freed instead of leaking with borrowed pointers inside. Depth is
// passed by pointer (not a file-scope static) so a nested error() cannot
// leave a dirty counter for the next call.
static array_t* deep_copy_array(array_t* arg, int* depth) {
  std::unique_ptr<array_t, void (*)(array_t*)> vec(allocate_array(arg->size), free_array);
  for (int i = 0; i < arg->size; i++) {
    deep_copy_svalue(&arg->item[i], &vec->item[i], depth);
  }

  return vec.release();
}

static array_t* deep_copy_class(array_t* arg, int* depth) {
  std::unique_ptr<array_t, void (*)(array_t*)> vec(allocate_class_by_size(arg->size), free_class);
  for (int i = 0; i < arg->size; i++) {
    deep_copy_svalue(&arg->item[i], &vec->item[i], depth);
  }

  return vec.release();
}

static int doCopy(mapping_t* /*map*/, mapping_node_t* elt, void* data) {
  auto* ctx = static_cast<DeepCopyCtx*>(data);
  svalue_t* sv = find_for_insert(ctx->dest, &elt->values[0], 1);
  if (!sv) {
    mapping_too_large();
    return 1;
  }

  deep_copy_svalue(&elt->values[1], sv, ctx->depth);
  return 0;
}

static mapping_t* deep_copy_mapping(mapping_t* arg, int* depth) {
  std::unique_ptr<mapping_t, void (*)(mapping_t*)> map(allocate_mapping(0), free_mapping);
  DeepCopyCtx ctx{map.get(), depth};
  mapTraverse(arg, doCopy, &ctx); /* Not horridly efficient either */
  return map.release();
}

// Copy the child FIRST, then write the destination slot in one go: `to`
// points into a container that outlives an error() unwind (freed by the
// guards above), so it must never hold `from`'s pointer without owning a
// reference while a nested copy can still throw.
static void deep_copy_svalue(svalue_t* from, svalue_t* to, int* depth) {
  switch (from->type) {
    case T_ARRAY:
    case T_CLASS:
    case T_MAPPING: {
      (*depth)++;
      if (*depth > MAX_SAVE_SVALUE_DEPTH) {
        error(
            "Mappings, arrays and/or classes nested too deep (%d) for copy() "
            "-- possibly a reference loop; see has_cycle()\n",
            MAX_SAVE_SVALUE_DEPTH);
      }
      svalue_t nv = *from;
      switch (from->type) {
        case T_ARRAY:
          nv.u.arr = deep_copy_array(from->u.arr, depth);
          break;
        case T_CLASS:
          nv.u.arr = deep_copy_class(from->u.arr, depth);
          break;
        case T_MAPPING:
          nv.u.map = deep_copy_mapping(from->u.map, depth);
          break;
      }
      *to = nv;
      (*depth)--;
      break;
    }
    case T_BUFFER:
      *to = *from;
      to->u.buf = allocate_buffer(from->u.buf->size);
      memcpy(to->u.buf->item, from->u.buf->item, from->u.buf->size);
      break;
    default:
      assign_svalue_no_free(to, from);
  }
}

vm::Value f_copy(vm::EfunArgs&, vm::Arg value) {
  svalue_t ret;
  int depth = 0;

  deep_copy_svalue(value.sv(), &ret, &depth);
  return vm::Value::owned(ret);
}
#endif

/* Gudu@VR */
/* flag and extra info by Beek */
#ifdef F_FUNCTIONS
vm::Value f_functions(vm::EfunArgs&, object_t* ob, LPC_INT flag_arg) {
  int i, j, num, ind;
  array_t *vec, *subvec;
  function_t* funp;
  program_t* prog;
  int const flag = flag_arg;
  lpc_type_t* types;
  char buf[256];
  char* end = EndOf(buf);
  program_t* progp = ob->prog;
  int const offset = (flag & 2) ? progp->last_inherited : 0;

  num = (flag & 2) ? progp->num_functions_defined
                   : progp->num_functions_defined + progp->last_inherited;

  if (progp->num_functions_defined &&
      progp->function_table[progp->num_functions_defined - 1].funcname[0] ==
          APPLY___INIT_SPECIAL_CHAR) {
    num--;
  }

  vec = allocate_empty_array(num);
  i = num;

  while (i--) {
    unsigned short low = 0, high = 0, mid = 0;

    prog = ob->prog;
    ind = i + offset;

    /* Walk up the inheritance tree to the real definition */
    if (prog->function_flags[ind] & FUNC_ALIAS) {
      ind = prog->function_flags[ind] & ~FUNC_ALIAS;
    }

    while (prog->function_flags[ind] & FUNC_INHERITED) {
      low = 0;
      high = prog->num_inherited - 1;

      while (high > low) {
        mid = (low + high + 1) >> 1;
        if (prog->inherit[mid].function_index_offset > ind) {
          high = mid - 1;
        } else {
          low = mid;
        }
      }
      ind -= prog->inherit[low].function_index_offset;
      prog = prog->inherit[low].prog;
    }

    ind -= prog->last_inherited;

    funp = prog->function_table + ind;

    if (flag & 1) {
      if (prog->type_start && prog->type_start[ind] != INDEX_START_NONE) {
        types = &prog->argument_types[prog->type_start[ind]];
      } else {
        types = nullptr;
      }

      vec->item[i].type = T_ARRAY;
      subvec = vec->item[i].u.arr = allocate_empty_array(3 + funp->num_arg);

      subvec->item[0].type = T_STRING;
      subvec->item[0].subtype = STRING_SHARED;
      subvec->item[0].u.string = make_shared_string(funp->funcname);

      subvec->item[1].type = T_NUMBER;
      subvec->item[1].subtype = 0;
      subvec->item[1].u.number = funp->num_arg;

      set_type_name_foreign(1);
      auto* p = get_type_name(buf, end, funp->type);
      set_type_name_foreign(0);
      *(p - 1) = '\0';  // get rid of last space
      subvec->item[2].type = T_STRING;
      subvec->item[2].subtype = STRING_SHARED;
      subvec->item[2].u.string = make_shared_string(buf);

      for (j = 0; j < funp->num_arg; j++) {
        if (types) {
          set_type_name_foreign(1);
          auto* p = get_type_name(buf, end, types[j]);
          set_type_name_foreign(0);
          *(p - 1) = '\0';  // get rid of last space
          subvec->item[3 + j].type = T_STRING;
          subvec->item[3 + j].subtype = STRING_SHARED;
          subvec->item[3 + j].u.string = make_shared_string(buf);
        } else {
          subvec->item[3 + j].type = T_NUMBER;
          subvec->item[3 + j].u.number = 0;
        }
      }
    } else {
      vec->item[i].type = T_STRING;
      vec->item[i].subtype = STRING_SHARED;
      vec->item[i].u.string = make_shared_string(funp->funcname);
    }
  }

  return vm::Value::refed(vec);
}
#endif

/* Beek */
#ifdef F_VARIABLES
static void fv_recurse(array_t* arr, int* idx, program_t* prog, int type, int flag) {
  int i;
  array_t* subarr;
  char buf[256];
  char* end = EndOf(buf);

  for (i = 0; i < prog->num_inherited; i++) {
    fv_recurse(arr, idx, prog->inherit[i].prog, type | prog->inherit[i].type_mod, flag);
  }
  for (i = 0; i < prog->num_variables_defined; i++) {
    if (flag) {
      arr->item[*idx + i].type = T_ARRAY;
      subarr = arr->item[*idx + i].u.arr = allocate_empty_array(2);
      subarr->item[0].type = T_STRING;
      subarr->item[0].subtype = STRING_SHARED;
      subarr->item[0].u.string = ref_string(prog->variable_table[i]);
      set_type_name_foreign(1);
      auto* p = get_type_name(buf, end, prog->variable_types[i]);
      set_type_name_foreign(0);
      *(p - 1) = '\0';  // get rid of last space
      subarr->item[1].type = T_STRING;
      subarr->item[1].subtype = STRING_SHARED;
      subarr->item[1].u.string = make_shared_string(buf);
    } else {
      arr->item[*idx + i].type = T_STRING;
      arr->item[*idx + i].subtype = STRING_SHARED;
      arr->item[*idx + i].u.string = ref_string(prog->variable_table[i]);
    }
  }
  *idx += prog->num_variables_defined;
}

vm::Value f_variables(vm::EfunArgs&, object_t* ob, LPC_INT flag_arg) {
  int idx = 0;
  array_t* arr;
  int const flag = flag_arg;
  program_t* prog = ob->prog;

  arr = allocate_empty_array(prog->num_variables_total);
  fv_recurse(arr, &idx, prog, 0, flag);

  return vm::Value::refed(arr);
}
#endif

/* also Beek */
#ifdef F_HEART_BEATS
vm::Value f_heart_beats(vm::EfunArgs&) { return vm::Value::refed(get_heart_beats()); }
#endif

/*Aleas@Nightmare */
#ifdef F_TERMINAL_COLOUR
/* A fast implementation of the Nightmare color support.

   [Ed note: These codes were actually used on Discworld
   before Nightmare]

   Rewritten several times, since Beek wants it to be
   perfect :)

   Takes a string and a mapping as args. The string is
   exploded using "%^" as delimiter, then all keys of
   the mapping found in the resulting array are replaced
   by their values. Afterwards a string imploded from
   the array is returned.

   No actual string copying is done except for the
   creation of the final string and a temporary copy of
   the input string to avoid destruction of shared
   input strings. An array of pointers to the segments
   of the string is compared against the mapping keys
   and replaced with a pointer to the value belonging to
   that key where matches are found.

   After the replacement pass the result string is created
   from the pointer array.

   Further speed is gained by the fact that no parsing is
   done if the input string does not contain any "%^"
   delimiter sequence.

   by Aleas@Nightmare, dec-94 */

/* number of input string segments, if more, it still works, but a
   _slow_ realloc is required */
#define NSTRSEGS 32
#define TC_FIRST_CHAR '%'
#define TC_SECOND_CHAR '^'

/* Fill-out (negative wrap) padding for a line that reached column `used`.
 * A tab can carry a line past wrap before it breaks, so never negative:
 * the composition pass memset()s this many bytes. */
static inline LPC_INT tc_fill_out(LPC_INT wrap, LPC_INT used) {
  return used < wrap ? wrap - used : 0;
}

static int at_end(int i, int imax, int z, const int* lens) {
  if (z + 1 != lens[i]) {
    return 0;
  }
  for (i++; i < imax; i++) {
    if (lens[i] > 0) {
      return 0;
    }
  }
  return 1;
}

/* Byte length of the UTF-8 sequence starting with lead byte c (1 for ASCII
 * and for invalid lead bytes). */
static inline int tc_u8_seqlen(unsigned char c) {
  if ((c & 0xE0) == 0xC0) return 2;
  if ((c & 0xF0) == 0xE0) return 3;
  if ((c & 0xF8) == 0xF0) return 4;
  return 1;
}

/* Per-byte column-width tracker for the terminal_colour wrap passes.
 * Byte counters stay byte-based; only `col` advances by display width,
 * and a codepoint's width lands when its LAST byte is consumed so lines
 * never break in the middle of a UTF-8 sequence (issue #1054). */
struct tc_colwidth_state {
  int pending = 0; /* continuation bytes left in the current sequence */
  int width = 0;   /* display width of the current sequence */
  int bytes = 1;   /* byte length of the current sequence */

  /* Returns the columns to add for consuming byte p[z]. */
  int advance(const char* p, int z, int len) {
    unsigned char const c = p[z];
    if ((c & 0xC0) == 0x80) {
      /* continuation byte: width lands on the sequence's last byte */
      return (pending > 0 && --pending == 0) ? width : 0;
    }
    if (c < 0x80) {
      pending = 0;
      width = 1;
      bytes = 1;
      return 1;
    }
    bytes = tc_u8_seqlen(c);
    if (bytes > len - z) {
      bytes = len - z; /* truncated sequence at segment end */
    }
    width = u8_width(p + z, bytes);
    pending = bytes - 1;
    return pending == 0 ? width : 0;
  }
};

vm::Value f_terminal_colour(vm::EfunArgs& f, vm::StringArg input, mapping_t* colour_map,
                            std::optional<LPC_INT> wrap_arg, std::optional<LPC_INT> indent_arg) {
  auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);

  const char *instr, *cp, **parts;
  char *savestr, *deststr, *ncp;
  char curcolour[MAX_COLOUR_STRING];
  char colouratstartword[MAX_COLOUR_STRING];
  int curcolourlen;
  int colourstartlen = 0;
  const char* resetstr = nullptr;
  const char* resetstrname;
  int resetstrlen = 0;
  int num, i, k, *lens, maybe_at_end;
  /* j (the result length) and the column/padding arithmetic stay 64-bit:
   * wrap and indent are LPC ints, and `int j` / `int endpad = wrap - col`
   * used to truncate them into an undersized result (heap overflow). */
  LPC_INT j, col, start, space;
  int space_garbage = 0;
  mapping_node_t *elt, **mtab;
  int buflen, max_buflen, space_buflen;
  LPC_INT wrap = 0;
  LPC_INT indent = 0;
  int fillout = 0;
  /* Set once the result is cut short at max_string_length: every later
   * fragment is then dropped, so nothing after the cut can be appended. */
  int truncated = 0;
  /* Indent the size pass charged for a line break that has col 0 and is
   * (so far) the last thing kept. The composition pass does not write that
   * indent if the result ends right there (at_end()), so a cut placed
   * directly after such a break has to give it back. */
  LPC_INT indent_owed = 0;
  char* rep;
  int repused;
  char** rep_allocs;

  if (wrap_arg) {
    if (indent_arg) {
      indent = *indent_arg;
    }
    wrap = *wrap_arg;
    {
      /* No line can get anywhere near this many columns (a kept byte adds
       * at most ~11, and at most max_string_length bytes are kept), so a
       * wider wrap never breaks a line, and fill-out padding to it can never
       * fit: clamping changes nothing, but keeps every sum below in range
       * (and -wrap defined). indent is bounded by wrap just below. */
      LPC_INT const wrap_limit = 16 * static_cast<LPC_INT>(max_string_length) + 16;
      if (wrap > wrap_limit) {
        wrap = wrap_limit;
      } else if (wrap < -wrap_limit) {
        wrap = -wrap_limit;
      }
    }
    if (wrap < 0) {
      wrap = -wrap;
      fillout = 1;
    }
    if (wrap < 2 && wrap != 0) {
      wrap = 2;
    }
    if (indent < 0 || indent >= wrap - 1) {
      indent = wrap - 2;
    }
  }

  cp = instr = input.c_str();
  do {
    cp = strchr(cp, TC_FIRST_CHAR);
    if (cp) {
      if (cp[1] == TC_SECOND_CHAR) {
        savestr = string_copy(instr, "f_terminal_colour");
        cp = savestr + (cp - instr);
        instr = savestr;
        break;
      }
      cp++;
    }
  } while (cp);
  if (cp == nullptr) {
    if (wrap) {
      num = 1;
      parts = reinterpret_cast<const char**>(
          DCALLOC(1, sizeof(char*), TAG_TEMPORARY, "f_terminal_colour: parts"));
      parts[0] = instr;
      savestr = nullptr;
    } else {
      return f.take(0); /* no delimiter in string, so return the original */
    }
  } else {
    /* here we have something to parse */
    char* newstr = const_cast<char*>(cp);  // must be result of the string_copy above
    parts = reinterpret_cast<const char**>(
        DCALLOC(NSTRSEGS, sizeof(char*), TAG_TEMPORARY, "f_terminal_colour: parts"));
    if (newstr - instr) { /* starting seg, if not delimiter */
      num = 1;
      parts[0] = instr;
      *newstr = 0;
    } else {
      num = 0;
    }
    // Search through for the %^...%^ combinations
    while (newstr) {
      newstr += 2;
      instr = newstr;
      do {
        newstr = strchr(newstr, TC_FIRST_CHAR);
        if (newstr) {
          if (newstr[1] == TC_SECOND_CHAR) {
            break;
          }
          newstr++;
        }
      } while (newstr);
      // Check and make sure we have an end marker.
      if (newstr) {
        *newstr = 0;
        // %^ at start of the text
        if (newstr > instr) {
          if (num && num % NSTRSEGS == 0) {
            // Increase the size of the parts array.
            parts = (const char**)RESIZE(parts, num + NSTRSEGS, char*, TAG_TEMPORARY,
                                         "f_terminal_colour: parts realloc");
          }
          // Put it in at the current location in the parts array.
          parts[num++] = instr;
        }
      }
    }
    if (*instr) { /* trailing seg, if not delimiter */
      if (num && num % NSTRSEGS == 0) {
        // Increase the size of the parts array.
        parts = (const char**)RESIZE(parts, num + NSTRSEGS, char*, TAG_TEMPORARY,
                                     "f_terminal_colour: parts realloc");
      }
      // Put it in at the current location in the parts array.
      parts[num++] = instr;
    }
  }

  if (num == 0) {
    /* string consists entirely of %^'s */
    FREE(parts);
    if (savestr) {
      FREE_MSTR(savestr);
    }
    return vm::Value::str_constant("");
  }

  /* Could keep track of the lens as we create parts, removing the need
     for a strlen() below */
  lens =
      reinterpret_cast<int*>(DCALLOC(num, sizeof(int), TAG_TEMPORARY, "f_terminal_colour: lens"));
  // Tracks the heap allocations backing `rep` below so they can all be
  // freed together once `parts[]` is done being read (parts[i] can alias
  // rep well past the iteration that created it -- see the composition
  // loop further down). DCALLOC zero-inits, so unused slots stay nullptr.
  rep_allocs = reinterpret_cast<char**>(
      DCALLOC(num, sizeof(char*), TAG_TEMPORARY, "f_terminal_colour: rep_allocs"));
  mtab = colour_map->table;

  // First setup some little things.
  curcolour[0] = 0;
  curcolourlen = 0;

  // Find the reset colour string.
  resetstrname = findstring("RESET");
  k = colour_map->table_size;
  if (resetstrname) {
    static svalue_t str = {T_STRING, STRING_SHARED};
    int tmp;
    str.u.string = resetstrname;
    tmp = MAP_SVAL_HASH(str);

    for (elt = mtab[tmp & k]; elt; elt = elt->next) {
      if (elt->values->type == T_STRING && (elt->values + 1)->type == T_STRING &&
          resetstrname == elt->values->u.string) {
        resetstr = (elt->values + 1)->u.string;
        resetstrlen = strlen((elt->values + 1)->u.string);
        break;
      }
    }
  }

  if (!resetstrlen) {
    // we really really need one, so just default to ansi reset
    resetstr = "\033[49;49m\033[0;10m";
    resetstrlen = 15;
    add_mapping_string(colour_map, "RESET", resetstr);
  }

  /* Do the the pointer replacement and calculate the lengths */
  col = 0;
  start = -1;
  space = 0;
  maybe_at_end = 0;
  buflen = max_buflen = space_buflen = 0;
  for (j = i = 0, k = colour_map->table_size; i < num; i++) {
    // Look it up in the mapping.
    repused = 0;
    // safe_apply: a raw apply that error()s here would unwind past the
    // FREE(parts)/FREE(lens)/FREE_MSTR(savestr) at the end of this efun,
    // leaking them. On error safe_apply returns no result -> treated as no
    // replacement, which is the desired robust behavior anyway.
    vm::CallResult reptmp =
        vm::Call(std::string_view(parts[i]))
            .safe_apply(APPLY_TERMINAL_COLOUR_REPLACE, current_object, ORIGIN_EFUN);
    if (reptmp.is(T_STRING)) {
      // Was alloca() -- called once per loop iteration, that memory isn't
      // reclaimed until the whole function returns (alloca doesn't free on
      // block/loop exit), so a string with many %^ segments and/or a
      // terminal_colour_replace() apply returning long strings could blow
      // the C stack. Heap-allocate instead and free via rep_allocs[] below.
      std::string_view rv = reptmp.string_view();
      rep = reinterpret_cast<char*>(
          DMALLOC(rv.size() + 1, TAG_TEMPORARY, "f_terminal_colour: rep"));
      memcpy(rep, rv.data(), rv.size());
      rep[rv.size()] = '\0';
      rep_allocs[i] = rep;
      repused = 1;
    }

    if ((repused && (cp = findstring(rep))) || (!repused && (cp = findstring(parts[i])))) {
      static svalue_t str = {T_STRING, STRING_SHARED};
      int tmp;
      str.u.string = cp;
      tmp = MAP_SVAL_HASH(str);
      for (elt = mtab[tmp & k]; elt; elt = elt->next) {
        if (elt->values->type == T_STRING && (elt->values + 1)->type == T_STRING &&
            cp == elt->values->u.string) {
          parts[i] = (elt->values + 1)->u.string;
          /* Negative indicates don't count for wrapping */
          lens[i] = SVALUE_STRLEN(elt->values + 1);
          if (wrap) {
            lens[i] = -lens[i];
          }
          // Do stuff for continueing colour codes.
          if (!strcmp(resetstr, parts[i])) {
            curcolour[0] = 0;
            curcolourlen = 0;
          } else {
            if (curcolourlen + strlen((elt->values + 1)->u.string) < MAX_COLOUR_STRING - 1) {
              strcat(curcolour, (elt->values + 1)->u.string);
              curcolourlen += strlen((elt->values + 1)->u.string);
            }
          }
          break;
        }
      }
      if (!elt) {  // end of for loop, so not found!
        if (repused) {
          parts[i] = rep;
          lens[i] = wrap ? -SVALUE_STRLEN(reptmp) : SVALUE_STRLEN(reptmp);
          if (curcolourlen + SVALUE_STRLEN(reptmp) < MAX_COLOUR_STRING - 1) {
            strcat(curcolour, rep);
            curcolourlen += SVALUE_STRLEN(reptmp);
          }
        } else {
          lens[i] = SHARED_STRLEN(cp);
        }
      }
    } else {
      if (repused) {
        parts[i] = rep;
        lens[i] = wrap ? -SVALUE_STRLEN(reptmp) : SVALUE_STRLEN(reptmp);
        if (curcolourlen + SVALUE_STRLEN(reptmp) < MAX_COLOUR_STRING - 1) {
          strcat(curcolour, rep);
          curcolourlen += SVALUE_STRLEN(reptmp);
        }
      } else {
        lens[i] = strlen(parts[i]);
      }
    }

    if (truncated) {
      lens[i] = 0;
      continue;
    }

    if (lens[i] <= 0) {
      if (j + -lens[i] > max_string_length) {
        lens[i] = -(-(lens[i]) - (j + -lens[i] - max_string_length));
      }
      j += -lens[i];
      buflen += -lens[i];
      continue;
    }

    if (maybe_at_end) {
      if (j + indent >= max_string_length) {
        /* this string no longer counts, so we are still in
           a maybe_at_end condition.  This means we will end
           up truncating the rest of the fragments too, since
           the indent will never fit.  (>=: the indent is only
           written in front of at least one byte of this string,
           so it must leave room for one.) */
        lens[i] = 0;
      } else {
        j += indent;
        col += indent;
        maybe_at_end = 0;
        indent_owed = indent;
      }
    }

    j += lens[i];
    if (j > max_string_length) {
      lens[i] -= j - max_string_length;
      j = max_string_length;
    }

    if (wrap) {
      int z;
      const char* p = parts[i];
      tc_colwidth_state cw;
      /* State at the start of the character (UTF-8 sequence) holding byte
       * z, to cut the result in front of it. The cut must not split the
       * sequence: the column advance of its leading bytes depends on where
       * the fragment ends, so the composition pass would see different
       * line breaks than were sized here. */
      int seq_z = 0;
      LPC_INT seq_j = j - lens[i]; /* j without the bytes from seq_z on */
      LPC_INT seq_owed = indent_owed;
      int seq_buflen = buflen;
      // This is where we figure out the size of the lines and
      // the final output string.  j is the size of the final output
      // string and max_buflen is the size of the line.
      for (z = 0; z < lens[i]; z++) {
        char const c = p[z];
        LPC_INT const col_at_z = col;
        if ((static_cast<unsigned char>(c) & 0xC0) != 0x80) {
          seq_z = z;
          seq_j = j - (lens[i] - z);
          seq_owed = indent_owed;
          seq_buflen = buflen;
        }
        indent_owed = 0;
        buflen++;
        if (c == '\n') {
          if (fillout) {
            j += tc_fill_out(wrap, col);
          }
          col = 0;
          space = space_buflen = 0;
          start = -1;
          j += resetstrlen + curcolourlen;
          buflen += resetstrlen + curcolourlen;
          max_buflen = (buflen > max_buflen ? buflen : max_buflen);
          buflen = 0;
        } else {
          if (col > start || (c != ' ' && c != '\t')) {
            col += cw.advance(p, z, lens[i]);
          } else {
            j--;
            buflen--;
          }

          if (col > start && c == '\t') {
            col += (8 - ((col - 1) % 8));
          }
          if (c == ' ' || c == '\t') {
            space = col;
            space_buflen = buflen;
            strncpy(colouratstartword, curcolour, MAX_COLOUR_STRING - 1);
            colourstartlen = curcolourlen;
          }
          if (col > wrap) {
            if (space) {
              if (fillout) {
                j += tc_fill_out(wrap, space);
              }
              col -= space;
              space = 0;
              j += resetstrlen + colourstartlen;
              buflen += resetstrlen + colourstartlen;
              max_buflen = (buflen > max_buflen ? buflen : max_buflen);
              buflen -= space_buflen;
              space_buflen = 0;
            } else {
              /* the composition pass pads this line from the column the
               * overflowing character started at */
              if (fillout) {
                j += tc_fill_out(wrap, col_at_z);
              }
              j++;
              col = cw.width;
              j += resetstrlen + curcolourlen;
              buflen += resetstrlen + curcolourlen;
              max_buflen = (buflen > max_buflen ? buflen : max_buflen);
              buflen = cw.bytes;
            }
            start = indent;
          } else {
            continue;
          }
        }

        /* If we get here, we ended a line by wrapping */
        if (z + 1 != lens[i] || col) {
          if (!col) {
            indent_owed = indent;
          }
          j += indent;
          col += indent;
        } else {
          maybe_at_end = 1;
        }

        if (j > max_string_length) {
          LPC_INT const over = j - max_string_length;
          truncated = 1;
          if (lens[i] - over > z) {
            /* dropping bytes after this line break is enough */
            lens[i] -= over;
            j = max_string_length;
            if (z + 1 == lens[i]) {
              j -= indent_owed; /* the break now ends the result */
            }
          } else {
            /* The line break itself (its fill-out padding, reset/colour
             * codes and indent) does not fit: end the result just before
             * the character holding byte z. Charging the break and then
             * cutting the bytes behind it, as this used to, left j
             * disagreeing with what the composition pass writes -- "Length
             * miscalculated", or a heap overflow when it wrote more. */
            j = seq_j - seq_owed;
            buflen = seq_buflen;
            lens[i] = seq_z;
            break;
          }
        }
      }
    }
  }

  if (wrap && buflen > max_buflen) {
    max_buflen = buflen;
  }

  /* now we have the final string in parts and length in j.
     let's compose it, wrapping if necessary */
  ncp = deststr = new_string(j, "f_terminal_colour: deststr");
  if (wrap) {
    char* tmp = new_string(max_buflen, "f_terminal_colour: wrap");
    char* pt = tmp;

    col = 0;
    start = -1;
    space = 0;
    buflen = space_buflen = 0;
    curcolour[0] = 0;
    curcolourlen = 0;
    for (i = 0; i < num; i++) {
      int kind;
      const char* p = parts[i];
      if (lens[i] < 0) {
        memcpy(pt, p, -lens[i]);
        pt += -lens[i];
        buflen += -lens[i];
        space_garbage += -lens[i]; /* Number of chars due to ignored junk
                                              since last space */
        // Do stuff for continueing colour codes.
        if (!strcmp(p, resetstr)) {
          curcolour[0] = 0;
          curcolourlen = 0;
        } else {
          if (curcolourlen + strlen(p) < MAX_COLOUR_STRING - 1) {
            strcat(curcolour, p);
            curcolourlen += strlen(p);
          }
        }
        continue;
      }
      tc_colwidth_state cw;
      for (k = 0; k < lens[i]; k++) {
        int n;
        LPC_INT endpad = tc_fill_out(wrap, col);
        char const c = p[k];
        *pt++ = c;
        buflen++;
        if (c == '\n') {
          endpad = tc_fill_out(wrap, col);
          col = 0;
          kind = 0;
          space = space_garbage = 0;
          start = -1;
          buflen = 0;
          strncpy(colouratstartword, curcolour, MAX_COLOUR_STRING - 1);
          colourstartlen = curcolourlen;
        } else {
          if (col > start || (c != ' ' && c != '\t')) {
            col += cw.advance(p, k, lens[i]);
          } else {
            pt--;
            buflen--;
          }

          if (col > start && c == '\t') {
            col += (8 - ((col - 1) % 8));
          }
          if (c == ' ' || c == '\t') {
            space = col;
            space_garbage = 0;
            space_buflen = buflen;
            strncpy(colouratstartword, curcolour, MAX_COLOUR_STRING - 1);
            colourstartlen = curcolourlen;
          }
          if (col > wrap) {
            if (space) {
              endpad = tc_fill_out(wrap, space);
              col -= space;
              space = 0;
              kind = 1;
              buflen -= space_buflen;
              space_buflen = 0;
            } else {
              col = cw.width;
              kind = 2;
              buflen = cw.bytes;
              strncpy(colouratstartword, curcolour, MAX_COLOUR_STRING - 1);
              colourstartlen = curcolourlen;
            }
            start = indent;
          } else {
            continue;
          }
        }
        /* If we get here, we ended a line */
        n = (pt - tmp) - buflen;
        memcpy(ncp, tmp, n);
        ncp += n;
        if (kind == 1 || kind == 0) {
          /* replace the space */
          // ncp[-1] = '\n';
          ncp--;
        }
        if (kind == 2) {
          /* need to insert a newline */
          //*ncp++ = '\n';
        }
        // Insert the follow on colour codes.
        memcpy(ncp, resetstr, resetstrlen);
        ncp += resetstrlen;
        if (fillout) {
          // Fill in the remaining bits with spaces.
          memset(ncp, ' ', endpad);
          ncp += endpad;
        }
        *ncp++ = '\n';
        memcpy(ncp, colouratstartword, colourstartlen);
        ncp += colourstartlen;
        // Back to the normal code again.
        memmove(tmp, tmp + n, buflen);
        pt = tmp + buflen;
        if (col || !at_end(i, num, k, lens)) {
          memset(ncp, ' ', indent);
          ncp += indent;
          col += indent;
        }
      }
    }
    memcpy(ncp, tmp, pt - tmp);
    ncp += pt - tmp;
    FREE_MSTR(tmp);
  } else {
    for (i = 0; i < num; i++) {
      memcpy(ncp, parts[i], lens[i]);
      ncp += lens[i];
    }
  }
  *ncp = 0;
  FREE(lens);
  FREE(parts);
  for (i = 0; i < num; i++) {
    if (rep_allocs[i]) {
      FREE(rep_allocs[i]);
    }
  }
  FREE(rep_allocs);
  if (savestr) {
    FREE_MSTR(savestr);
  }
  /* now we have what we want */
#ifndef DEBUG
  if (ncp - deststr != j) {
    fatal(
        "Length miscalculated in terminal_colour()\n    Expected: %" LPC_INT_FMTSTR_P " Was: %td\n "
        "   String: %s\n    Indent: %" LPC_INT_FMTSTR_P " Wrap: %" LPC_INT_FMTSTR_P "\n",
        j, ncp - deststr, input.c_str(), indent, wrap);
  }
#endif
  return vm::Value::str_malloced(deststr);
}
#endif

#ifdef F_PLURALIZE

#define PLURAL_SUFFIX 1
#define PLURAL_SAME 2
/* number to chop is added */
#define PLURAL_CHOP 2

/*
 * Exceptions to the suffix rules in pluralize(), matched against the last
 * word of the input (case-insensitively). Each entry says how many trailing
 * bytes to drop and what to append, so the caller's own prefix -- and its
 * capitalization -- survives: "Goose" -> "Geese". A chop of 0 with an empty
 * suffix leaves the word as it is ("deer").
 *
 * pluralize() consults ONE merged table: these built-ins, overlaid by
 * whatever update_pluralize() supplied from LPC (LPC entries win). The LPC
 * layer is kept separately so removing an override restores the built-in.
 */
namespace {

struct PluralRule {
  size_t chop;
  std::string suffix;
};

struct BuiltinPlural {
  const char* word;
  size_t chop;
  const char* suffix;
};

const BuiltinPlural kBuiltinPlurals[] = {
    {"are", 3, "is"},        {"bus", 0, "es"},        {"bonus", 0, "es"},
    {"child", 0, "ren"},     {"cliff", 0, "s"},       {"datum", 2, "a"},
    {"die", 1, "ce"},        {"deer", 0, ""},         {"do", 0, "es"},
    {"dynamo", 0, "s"},      {"foot", 3, "eet"},      {"fish", 0, ""},
    {"forum", 2, "a"},       {"fife", 0, "s"},        {"glasses", 0, ""},
    {"goose", 4, "eese"},    {"go", 0, "es"},         {"gum", 0, "s"},
    {"giraffe", 0, "s"},     {"human", 0, "s"},       {"have", 2, "s"},
    {"index", 2, "ices"},    {"louse", 4, "ice"},     {"lotus", 0, "es"},
    {"mackerel", 0, ""},     {"moose", 0, ""},        {"mouse", 4, "ice"},
    {"matrix", 1, "ces"},    {"mech", 0, "s"},        {"marquis", 0, "es"},
    {"ox", 0, "en"},         {"pants", 0, ""},        {"penis", 0, "es"},
    {"quaff", 0, "s"},       {"remains", 0, ""},      {"roof", 0, "s"},
    {"sniff", 0, "s"},       {"sheep", 0, ""},        {"sphinx", 1, "ges"},
    {"staff", 2, "ves"},     {"safe", 0, "s"},        {"shaman", 0, "s"},
    {"thief", 1, "ves"},     {"tooth", 4, "eeth"},    {"talisman", 0, "s"},
    {"vax", 0, "en"},        {"virus", 0, "es"},      {"was", 2, "ere"},
};

/* std::less<> makes find() take a string_view, so pluralize() can look up
 * a lowercased stack copy of the word without allocating. */
using PluralTable = std::map<std::string, PluralRule, std::less<>>;

PluralTable g_plural_overrides; /* the LPC layer, from update_pluralize() */
PluralTable g_plural_table;     /* built-ins overlaid by the LPC layer */
bool g_plural_table_built = false;

/* The longest word, and the longest plural, the table holds. pluralize()
 * skips the lookup for a longer word, which could not match. */
constexpr size_t kMaxPluralWord = 64;

/* How many bytes of an over-long string to quote in an error: 20, backed up
 * so the cut does not split a UTF-8 character. */
int plural_error_prefix(std::string_view s) {
  int cut = s.size() < 20 ? static_cast<int>(s.size()) : 20;
  while (cut > 0 && static_cast<size_t>(cut) < s.size() &&
         (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80) {
    cut--;
  }
  return cut;
}

std::string plural_lower(std::string_view s) {
  std::string out(s);
  for (auto& c : out) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return out;
}

const BuiltinPlural* find_builtin_plural(std::string_view key) {
  for (const auto& b : kBuiltinPlurals) {
    if (key == b.word) {
      return &b;
    }
  }
  return nullptr;
}

void rebuild_plural_table() {
  g_plural_table.clear();
  for (const auto& b : kBuiltinPlurals) {
    g_plural_table[b.word] = PluralRule{b.chop, b.suffix};
  }
  for (const auto& [word, rule] : g_plural_overrides) {
    g_plural_table[word] = rule;
  }
  g_plural_table_built = true;
}

const PluralTable& plural_table() {
  if (!g_plural_table_built) {
    rebuild_plural_table();
  }
  return g_plural_table;
}

/* The lowercased key for a word supplied from LPC; errors on a word that
 * could never match (pluralize() only ever looks up a single word). */
std::string plural_key(std::string_view word) {
  if (word.empty()) {
    error("update_pluralize: the word to pluralize cannot be empty.\n");
  }
  if (word.size() > kMaxPluralWord) {
    error("update_pluralize: the word '%.*s...' is longer than %zu bytes.\n",
          plural_error_prefix(word), word.data(), kMaxPluralWord);
  }
  for (char c : word) {
    /* pluralize() splits words on ' ' only; a NUL ends its C string */
    if (c == ' ' || c == '\0') {
      error("update_pluralize: '%.*s' is not a single word.\n", static_cast<int>(word.size()),
            word.data());
    }
  }
  return plural_lower(word);
}

/* Reduce word -> plural to the chop/suffix form the built-ins use. */
std::pair<std::string, PluralRule> make_plural_entry(std::string_view word,
                                                     std::string_view plural) {
  std::string key = plural_key(word);
  if (plural.empty()) {
    error("update_pluralize: the plural of '%.*s' cannot be empty.\n",
          static_cast<int>(word.size()), word.data());
  }
  if (plural.size() > kMaxPluralWord) {
    error("update_pluralize: the plural '%.*s...' is longer than %zu bytes.\n",
          plural_error_prefix(plural), plural.data(), kMaxPluralWord);
  }
  /* pluralize() builds its result with C string functions, which would stop
   * at the NUL and drop the rest of the plural */
  if (plural.find('\0') != std::string_view::npos) {
    error("update_pluralize: the plural of '%.*s' cannot contain a NUL byte.\n",
          static_cast<int>(word.size()), word.data());
  }
  std::string lower = plural_lower(plural);
  size_t common = 0;
  while (common < key.size() && common < lower.size() && key[common] == lower[common]) {
    common++;
  }
  PluralRule rule{key.size() - common, lower.substr(common)};
  return {std::move(key), std::move(rule)};
}

}  // namespace

static char* pluralize(const char* str) {
  char* pre;
  const char *p, *rel, *end;
  char* of_buf;
  int of_len = 0, plen, slen;
  int sz;

  /* default rule */
  int found = 0;
  const char* suffix = "s";

  sz = strlen(str);
  if (!sz) {
    return nullptr;
  }

  /* if it is of the form 'X of Y', pluralize the 'X' part */
  if ((p = strstr(str, " of "))) {
    of_buf = alloc_cstring(p, "pluralize: of");
    of_len = strlen(of_buf);
    sz = p - str;
  }

  /*
   * first, get rid of determiners.  pluralized forms never have them ;)
   * They can have 'the' so don't remove that
   */
  if (str[0] == 'a' || str[0] == 'A') {
    if (sz >= 2 && str[1] == ' ') {
      plen = sz - 2;
      pre = reinterpret_cast<char*>(DMALLOC(plen + 1, TAG_TEMPORARY, "pluralize: pre"));
      strncpy(pre, str + 2, plen);
    } else if (sz > 2 && str[1] == 'n' && str[2] == ' ') {
      plen = sz - 3;
      pre = reinterpret_cast<char*>(DMALLOC(plen + 1, TAG_TEMPORARY, "pluralize: pre"));
      strncpy(pre, str + 3, plen);
    } else {
      plen = sz;
      pre = reinterpret_cast<char*>(DMALLOC(plen + 1, TAG_TEMPORARY, "pluralize: pre"));
      strncpy(pre, str, plen);
    }
  } else {
    plen = sz;
    pre = reinterpret_cast<char*>(DMALLOC(plen + 1, TAG_TEMPORARY, "pluralize: pre"));
    strncpy(pre, str, plen);
  }
  pre[plen] = 0;

  /*
   * only pluralize the last word, ie: lose adjectives.
   */
  if ((p = strrchr(pre, ' '))) {
    rel = p + 1;
  } else {
    rel = pre;
  }

  end = rel + strlen(rel);

  /*
   * trap the exceptions to the rules below and special cases: the built-in
   * table merged with anything update_pluralize() added from LPC.
   */
  if (size_t rlen = end - rel; rlen && rlen <= kMaxPluralWord) {
    char key[kMaxPluralWord];
    for (size_t i = 0; i < rlen; i++) {
      char c = rel[i];
      key[i] = (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
    }
    const auto& table = plural_table();
    auto it = table.find(std::string_view(key, rlen));
    if (it != table.end()) {
      /* PLURAL_CHOP + 0 would collide with PLURAL_SAME, so a rule that only
       * appends goes through PLURAL_SUFFIX (an empty suffix appends nothing) */
      found = it->second.chop ? PLURAL_CHOP + static_cast<int>(it->second.chop) : PLURAL_SUFFIX;
      suffix = it->second.suffix.c_str();
    }
  }

  /*
   * A one-letter last word is a letter or a label ("rune f", "the letter y",
   * "type A"): it takes 's, in either case, like "mind your p's and q's".
   * This runs after the table so update_pluralize() can still override a
   * particular letter.
   */
  if (!found && end - rel == 1) {
    found = PLURAL_SUFFIX;
    suffix = "'s";
  }

  /*
   * now handle "rules" ... god I hate english!!
   */
  /*
   * *x -> *xes (fox -> foxes)
   * *s -> *ses (pass -> passes)
   * *ch -> *ches (church -> churches)
   * *sh -> *shes (brush -> brushes)
   */
  /*
   * *fe -> *ves (knife -> knives)
   */
  /*
   * *f -> *ves (half -> halves)
   * *ef -> *efs (chef -> chefs) (really a rule for a special case)
   */
  /*
   * *y -> *ies (gumby -> gumbies)
   */
  /*
   * *us -> *i (cactus -> cacti)
   */
  /*
   * *man -> *men (foreman -> foremen)
   */
  /*
   * *is -> *es (this is from gordons pluralize ... )
   */
  /*
   * *o -> *s (also from gordon)
   */

  /* don't have to set found to PLURAL_SUFFIX in these rules b/c
     found == 0 is interpreted as PLURAL_SUFFIX.  The length checks measure
     the last word (rel), so end[-2] never reads the space before it. */
  if (!found && (end != rel)) {
    switch (end[-1]) {
      case 'E':
      case 'e':
        if ((end - rel) > 1 && (end[-2] == 'f' || end[-2] == 'F')) {
          found = PLURAL_CHOP + 2;
          suffix = "ves";
        }
        break;
      case 'F':
      case 'f':
        if ((end - rel) > 1 && (end[-2] == 'e' || end[-2] == 'E')) {
          break;
        }
        if ((end - rel) > 1 && (end[-2] == 'f' || end[-2] == 'F')) {
          /* words ending in -ff normally just take -s (bluffs, cliffs);
           * staff -> staves lives in the exception table (issue #936) */
          break;
        }
        found = PLURAL_CHOP + 1;
        suffix = "ves";
        break;
      case 'H':
      case 'h':
        if ((end - rel) > 1 && (end[-2] == 'c' || end[-2] == 's')) {
          suffix = "es";
        }
        break;
#if 0
        /*
         * This rule is causing more problems than not.  As such, I'm removing
         * it in favour of adding exceptions for words above that should use
         * this rule.  I'm aware that this rule is proper for Latin derived
         * English words, however its use has fallen out of common speech and
         * writing for the majority of cases.  Currently known common exceptions
         * are forum (fora) and datum (data).
         * -- Marius, 23-Jun-2000
         */
      case 'M': case 'm':
        if ((end - rel) > 1 && end[-2] == 'u') {
          found = PLURAL_CHOP + 2;
          suffix = "a";
        }
        break;
#endif
      case 'N':
      case 'n':
        if ((end - rel) > 2 && end[-2] == 'a' && end[-3] == 'm') {
          found = PLURAL_CHOP + 3;
          suffix = "men";
        }
        break;
      case 'O':
      case 'o':
        if ((end - rel) > 1 && end[-2] != 'o') {
          suffix = "es";
        }
        break;
      case 'S':
      case 's':
        if ((end - rel) > 1 && end[-2] == 'i') {
          found = PLURAL_CHOP + 2;
          suffix = "es";
          break;
        }
        if ((end - rel) > 1 && end[-2] == 'u') {
          found = PLURAL_CHOP + 2;
          suffix = "i";
          break;
        }
        if ((end - rel) > 1 && (end[-2] == 'a' || end[-2] == 'e' || end[-2] == 'o')) {
          suffix = "ses";
        } else {
          suffix = "es";
        }
        break;
      case 'X':
      case 'x':
        suffix = "es";
        break;
      case 'Y':
      case 'y':
        if ((end - rel) > 1 && end[-2] != 'a' && end[-2] != 'e' && end[-2] != 'i' &&
            end[-2] != 'o' && end[-2] != 'u') {
          found = PLURAL_CHOP + 1;
          suffix = "ies";
        }
        break;
      case 'Z':
      case 'z':
        if ((end - rel) > 1 && (end[-2] == 'a' || end[-2] == 'e' || end[-2] == 'o' ||
                                end[-2] == 'i' || end[-2] == 'u')) {
          suffix = "zes";
        } else {
          suffix = "es";
        }
    }
  }

  switch (found) {
    case PLURAL_SAME:
      slen = 0;
      sz = plen + of_len;
      break;
    default:
      plen -= (found - PLURAL_CHOP);
    /* fallthrough */
    case 0:
    case PLURAL_SUFFIX:
      slen = strlen(suffix);
      sz = plen + slen + of_len;
      break;
  }

  char* news = new_string(sz, "pluralize");
  news[sz] = 0;

  strncpy(news, pre, plen);
  if (slen) {
    strncpy(news + plen, suffix, slen);
  }
  if (of_len) {
    strcpy(news + plen + slen, of_buf);
    FREE(of_buf);
  }

  FREE(pre);
  return news;
} /* end of pluralize() */

vm::Value f_pluralize(vm::EfunArgs&, vm::StringArg str) {
  char* s;

  s = pluralize(str.c_str());
  if (!s) {
    return 0;
  }
  return vm::Value::str_malloced(s);
}

#ifdef F_UPDATE_PLURALIZE
/*
 * update_pluralize(mapping) replaces the whole LPC layer of the exception
 * table; update_pluralize(word, plural) adds or overrides one entry;
 * update_pluralize(word) removes that entry (a built-in it overrode comes
 * back). Gated by master::valid_pluralize(caller, what, plural).
 */
void f_update_pluralize(vm::EfunArgs&, vm::Arg what, std::optional<vm::StringArg> plural) {
  if (what.is(T_MAPPING) && plural) {
    error("update_pluralize: a mapping takes no second argument.\n");
  }

  {
    vm::Call gate;
    gate.push(current_object);
    gate.push(what.copy());
    if (plural) {
      gate.push(plural->copy());
    } else {
      gate.push(vm::Value::undefined());
    }
    vm::CallResult r = gate.apply_master(APPLY_VALID_PLURALIZE);
    if (!master_approved(r, "valid_pluralize")) {
      error("Master object denied permission to update_pluralize().\n");
    }
  }

  /* Read the arguments only now: valid_pluralize() received the live mapping
   * and may have edited it, and what it left there is what gets stored. */
  if (what.is(T_MAPPING)) {
    mapping_t* m = what.mapping();
    PluralTable fresh; /* built aside, so an error leaves the old layer intact */
    for (int i = 0; i <= static_cast<int>(m->table_size); i++) {
      for (mapping_node_t* n = m->table[i]; n; n = n->next) {
        if (n->values[0].type != T_STRING || n->values[1].type != T_STRING) {
          error("update_pluralize: mapping keys and values must be strings.\n");
        }
        vm::StringArg word(&n->values[0]);
        vm::StringArg plural_of(&n->values[1]);
        auto [key, rule] = make_plural_entry(word.view(), plural_of.view());
        auto prior = fresh.find(key);
        if (prior != fresh.end() &&
            (prior->second.chop != rule.chop || prior->second.suffix != rule.suffix)) {
          error("update_pluralize: two keys in the mapping are both '%s' with different plurals.\n",
                key.c_str());
        }
        fresh[key] = std::move(rule);
      }
    }
    g_plural_overrides.swap(fresh);
    rebuild_plural_table();
    return;
  }

  /* One word: change that entry in both layers rather than rebuilding, so a
   * mudlib loading its list a word at a time stays linear. */
  plural_table(); /* make sure the merged table exists before editing it */
  if (plural) {
    auto [key, rule] = make_plural_entry(what.string().view(), plural->view());
    g_plural_overrides[key] = rule;
    g_plural_table[key] = std::move(rule);
    return;
  }

  std::string key = plural_key(what.string().view());
  if (g_plural_overrides.erase(key)) {
    if (const BuiltinPlural* b = find_builtin_plural(key)) {
      g_plural_table[key] = PluralRule{b->chop, b->suffix};
    } else {
      g_plural_table.erase(key);
    }
  }
}
#endif /* F_UPDATE_PLURALIZE */
#endif /* F_PLURALIZE */

#ifdef F_FILE_LENGTH
/*
 * file_length() efun, returns the number of lines in a file.
 * Returns -1 if no privs or file doesn't exist.
 */
static int file_length(const char* file) {
  struct stat st;
  FILE* f;
  int ret = 0;
  size_t num;
  static char buf[2049];
  char *p, *newp;

  vm::Value filev = check_valid_path(file, current_object, "file_size", 0);

  if (!filev.is(T_STRING)) {
    return -1;
  }
  file = filev->u.string;
  if (stat(file, &st) == -1) {
    return -1;
  }
  if (st.st_mode & S_IFDIR) {
    return -2;
  }
  if (!(f = fopen(file, "rb"))) {
    return -1;
  }

  do {
    num = fread(buf, 1, sizeof(buf) - 1, f);
    // A read error leaves feof() false and fread() returning 0 forever, so
    // without this the loop spins for good instead of reporting the failure.
    if (num == 0 && ferror(f)) {
      debug_perror("file_length", file);
      fclose(f);
      return -1;
    }
    p = buf;
    while ((newp = reinterpret_cast<char*>(memchr(p, '\n', num)))) {
      num -= (newp - (p - 1));
      p = newp + 1;
      ret++;
    }
  } while (!feof(f));

  fclose(f);
  return ret;
} /* end of file_length() */

vm::Value f_file_length(vm::EfunArgs&, vm::StringArg file) {
  int l;

  l = file_length(file.c_str());
  return l;
}
#endif

#ifdef F_UPPER_CASE
vm::Value f_upper_case(vm::EfunArgs& f, vm::StringArg arg) {
  /* Upper-case in place on a uniquely owned buffer (unlink copies only if
   * something else still references the string). */
  const char* str = arg.c_str();
  for (; *str; str++) {
    if (uislower(*str)) {
      int const l = str - arg.c_str();
      vm::Value s = f.take(0);
      char* newstr = s.unlink_string() + l;
      *newstr = toupper(static_cast<unsigned char>(*newstr));
      for (newstr++; *newstr; newstr++) {
        if (uislower((unsigned char)*newstr)) {
          *newstr = toupper(static_cast<unsigned char>(*newstr));
        }
      }
      return s;
    }
  }
  return f.take(0);
}
#endif

#ifdef F_REPLACEABLE
vm::Value f_replaceable(vm::EfunArgs&, object_t* obj, std::optional<array_t*> ignore_list) {
  program_t* prog;
  int i, j, num, numignore, replaceable;
  const char** ignore;

  prog = obj->prog;
  if (obj == simul_efun_ob || prog->func_ref) {
    replaceable = 0;
  } else {
    if (ignore_list) {
      array_t* ign = *ignore_list;
      numignore = ign->size;
      // Always allocate the 2 built-in slots (create/__INIT) plus one per
      // ignore entry -- an empty ignore array must not leave ignore == NULL
      // before the unconditional ignore[0]/ignore[1] writes below.
      ignore = reinterpret_cast<const char**>(
          DCALLOC(numignore + 2, sizeof(char*), TAG_TEMPORARY, "replaceable"));
      ignore[0] = findstring(APPLY_CREATE);
      ignore[1] = findstring(APPLY___INIT);
      for (i = 0; i < numignore; i++) {
        if (ign->item[i].type == T_STRING) {
          ignore[i + 2] = findstring(ign->item[i].u.string);
        } else {
          ignore[i + 2] = nullptr;
        }
      }
      numignore += 2;
    } else {
      numignore = 2;
      ignore =
          reinterpret_cast<const char**>(DCALLOC(2, sizeof(char*), TAG_TEMPORARY, "replaceable"));
      ignore[0] = findstring(APPLY_CREATE);
      ignore[1] = findstring(APPLY___INIT);
    }

    num = prog->num_functions_defined + prog->last_inherited;

    for (i = 0; i < num; i++) {
      if (prog->function_flags[i] & (FUNC_INHERITED | FUNC_NO_CODE)) {
        continue;
      }
      for (j = 0; j < numignore; j++) {
        if (ignore[j] == find_func_entry(prog, i)->funcname) {
          break;
        }
      }
      if (j == numignore) {
        break;
      }
    }

    replaceable = (i == num);
    FREE(ignore);
  }

  return replaceable;
}
#endif

#ifdef F_PROGRAM_INFO
struct ProgramInfoS {
  int h_c,    // how many headers?
      p_s,    // how big are the compiled programs?
      ff_c,   // how many functions flags?
      fd_c,   // how many function definitions?
      s_c,    // how many strings?
      v_c,    // how many variables?
      i_c,    // how many inherits?
      nc_c,   // how many classes (structs)?
      mc_c,   // how many class members?
      t_c,    // how mamy saved types (#pragma save_types)?
      total;  // how big all together?
};

inline void sum_program_info(const program_t* const p, ProgramInfoS& info) {
  int n;

  info.h_c++;
  info.p_s += p->program_size;

  /* function flags */
  info.ff_c += (p->last_inherited + p->num_functions_defined);

  /* definitions */
  info.fd_c += p->num_functions_defined;

  info.s_c += p->num_strings;
  info.v_c += p->num_variables_defined;
  info.i_c += p->num_inherited;
  if (p->num_classes) {
    info.nc_c += p->num_classes;
    info.mc_c += p->classes[p->num_classes - 1].index + p->classes[p->num_classes - 1].size;
  }
  info.t_c += p->num_functions_defined;
  n = 0;
  if (p->type_start) {
    unsigned short* ts = p->type_start;
    int const nfd = p->num_functions_defined;

    for (int i = 0; i < nfd; i++) {
      if (ts[i] == INDEX_START_NONE) {
        continue;
      }
      n += p->function_table[i].num_arg;
    }
  }
  info.t_c += n;
  info.total += p->total_size;
}

vm::Value f_program_info(vm::EfunArgs&, std::optional<object_t*> target) {
  ProgramInfoS info{0};  // initialize all elements to 0
  object_t* ob;
  mapping_t* m;

  if (target) {
    ob = *target;
    if (!(ob->flags & O_CLONE)) {
      sum_program_info(ob->prog, info);
    }
  } else {
    for (ob = obj_list; ob; ob = ob->next_all) {
      if (ob->flags & O_CLONE) {
        continue;
      }
      sum_program_info(ob->prog, info);
    }
  }

  m = allocate_mapping(0);
  add_mapping_pair(m, "header size", info.h_c * sizeof(program_t));
  add_mapping_pair(m, "code size", info.p_s);
  add_mapping_pair(m, "function size",
                   info.ff_c * sizeof(unsigned short) + info.fd_c * sizeof(function_t));
  add_mapping_pair(m, "string size", info.s_c * sizeof(char*));
  add_mapping_pair(m, "var size", info.v_c * (sizeof(char*) + sizeof(lpc_type_t)));
  add_mapping_pair(m, "class size",
                   info.nc_c * sizeof(class_def_t) + info.mc_c * sizeof(class_member_entry_t));
  add_mapping_pair(m, "inherit size", info.i_c * sizeof(inherit_t));
  add_mapping_pair(m, "saved type size", info.t_c * sizeof(lpc_type_t));

  add_mapping_pair(m, "total size", info.total);

  return vm::Value::refed(m);
}
#endif

/* Magician - 08May95
 * int remove_interactive(object ob)
 * If the object isn't destructed and is interactive, then remove it's
 * interactivity and disconnect it.  (useful for exec()ing to an already
 * interactive object, ie, Linkdead reconnection)
 */

#ifdef F_REMOVE_INTERACTIVE
vm::Value f_remove_interactive(vm::EfunArgs&, object_t* ob) {
  if ((ob->flags & O_DESTRUCTED) || !(ob->interactive)) {
    return 0;
  }
  /* It may have been dested: ob is not used afterwards, and releasing the
   * argument slot copes with destruct's stack sweep having zeroed it. */
  remove_interactive(ob, 0);
  return 1;
}
#endif

/* Zakk - August 23 1995
 * return the port number the interactive object used to connect to the
 * mud.
 */
#ifdef F_QUERY_IP_PORT
static int query_ip_port(object_t* ob) {
  if (!ob || ob->interactive == nullptr) {
    return 0;
  }
  return ob->interactive->local_port;
}

vm::Value f_query_ip_port(vm::EfunArgs&, std::optional<object_t*> ob) {
  int tmp;

  if (ob) {
    tmp = query_ip_port(*ob);
  } else {
    tmp = query_ip_port(command_giver);
  }
  return tmp;
}
#endif

/*
 ** John Viega (rust@lima.imaginary.com) Jan, 1996
 ** efuns for doing time zone conversions.  Much friendlier
 ** than doing all the lookup tables in LPC.
 ** most muds have traditionally just used an offset of the
 ** mud time or GMT, and this isn't always correct.
 */

#if defined F_ZONETIME || defined F_IS_DAYLIGHT_SAVINGS_TIME || defined F_ZONE_OFFSET

const char* set_timezone(const char* new_tz) {
  static char put_tz[80];
  // Copy the old TZ value out: getenv() returns a pointer INTO the
  // environment that the putenv() below can invalidate (dangling read in
  // reset_timezone otherwise). Returns nullptr when TZ was unset.
  static char saved_tz[80];
  const char* cur = getenv("TZ");
  const char* old_tz = nullptr;
  if (cur != nullptr) {
    snprintf(saved_tz, sizeof(saved_tz), "%s", cur);
    old_tz = saved_tz;
  }
  snprintf(put_tz, sizeof(put_tz) / sizeof(char), "TZ=%s", new_tz);
  putenv(put_tz);
  tzset();
  return old_tz;
}

void reset_timezone(const char* old_tz) {
  static char put_tz[80];
  if (old_tz) {
    snprintf(put_tz, sizeof(put_tz) / sizeof(char), "TZ=%s", old_tz);
    putenv(put_tz);
  } else {
#ifndef __MINGW32__
    unsetenv("TZ");
#else
    putenv("TZ=");
#endif
  }

  tzset();
}

#endif

#ifdef F_ZONETIME
vm::Value f_zonetime(vm::EfunArgs&, vm::StringArg tz, LPC_INT when) {
  const char *new_tz, *old_tz;
  char* retv;
  time_t time_val;
  int len;

  new_tz = tz.c_str();
  time_val = when;

  old_tz = set_timezone(new_tz);
  char buf[256] = {};
  retv = ctime_r(&time_val, buf);
  if (!retv) {
    reset_timezone(old_tz);
    error("bad argument to zonetime.");
  }
  len = strlen(retv);
  retv[len - 1] = '\0';
  reset_timezone(old_tz);
  return vm::Value::str_malloced(string_copy(retv, "zonetime"));
}
#endif

#ifdef F_IS_DAYLIGHT_SAVINGS_TIME
vm::Value f_is_daylight_savings_time(vm::EfunArgs&, vm::StringArg tz, LPC_INT when) {
  time_t time_to_check = when;
  const char* new_tz = tz.c_str();
  const char* old_tz = set_timezone(new_tz);

  if (time_to_check < 0) {
    time_to_check = 0;
  }
  struct tm res = {};
  struct tm* t = localtime_r(&time_to_check, &res);

  int result;
  if (t) {
    result = (t->tm_isdst) > 0;
  } else {
    result = -1;
  }
  reset_timezone(old_tz);
  return result;
}
#endif

#ifdef F_ZONE_OFFSET
// Seconds east of UTC that `tz` is at `when`. The zone's civil time is read
// back as if it were UTC and the difference taken, because struct tm has no
// tm_gmtoff on MinGW.
vm::Value f_zone_offset(vm::EfunArgs&, vm::StringArg tz, LPC_INT when) {
  time_t t = when;
  const char* old_tz = set_timezone(tz.c_str());
  struct tm res = {};
  struct tm* lt = localtime_r(&t, &res);
  reset_timezone(old_tz);
  if (!lt) {
    error("bad argument to zone_offset.");
  }
  res.tm_isdst = 0;
#ifdef _WIN32
  time_t as_utc = _mkgmtime(&res);
#else
  time_t as_utc = timegm(&res);
#endif
  return static_cast<LPC_INT>(as_utc) - static_cast<LPC_INT>(t);
}
#endif

#ifdef F_ZONE_NAMES
namespace {

// Area/Location/Sublocation is the deepest a real zone name goes.
enum { kMaxZoneDepth = 3 };

// A compiled zone begins with the magic "TZif" (RFC 8536); the tables and
// text files that share the directory (zone.tab, tzdata.zi, ...) do not.
bool is_tzif_file(const std::string& path) {
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) {
    return false;
  }
  char magic[4];
  bool ok = fread(magic, 1, sizeof(magic), f) == sizeof(magic) && memcmp(magic, "TZif", 4) == 0;
  fclose(f);
  return ok;
}

bool is_zone_name(std::string_view name) {
  for (unsigned char c : name) {
    if (!isalnum(c) && c != '/' && c != '_' && c != '-' && c != '+') {
      return false;
    }
  }
  return !name.empty();
}

// Adds the zones under `dir`, named `prefix` + file name. An entry that
// cannot be read is skipped on its own, so one broken link or unreadable
// directory does not cost the rest of the list. `seen` holds the directories
// from the root down to `dir`: a link back into one of them is not followed.
void collect_zone_names(const std::string& dir, const std::string& prefix, int depth,
                        struct stat* seen, std::vector<std::string>* names) {
  DIR* d = opendir(dir.c_str());
  if (!d) {
    return;
  }
  while (struct dirent* entry = readdir(d)) {
    std::string_view leaf = entry->d_name;
    if (leaf == "." || leaf == "..") {
      continue;
    }
    std::string path = dir + "/" + std::string(leaf);
    // stat() follows links: an alias such as Asia/Calcutta is a link to its
    // zone and is listed under its own name.
    struct stat st;
    if (stat(path.c_str(), &st) != 0) {
      continue;
    }
    if (S_ISDIR(st.st_mode)) {
      // posix/ and right/ repeat the whole tree.
      if (depth + 1 >= kMaxZoneDepth || (depth == 0 && (leaf == "posix" || leaf == "right"))) {
        continue;
      }
      bool loops = false;
      for (int i = 0; i <= depth && !loops; i++) {
        loops = st.st_ino != 0 && st.st_ino == seen[i].st_ino && st.st_dev == seen[i].st_dev;
      }
      if (!loops) {
        seen[depth + 1] = st;
        collect_zone_names(path, prefix + std::string(leaf) + "/", depth + 1, seen, names);
      }
    } else if (S_ISREG(st.st_mode)) {
      // Only regular files are opened: a FIFO would block the driver.
      if (depth == 0 && (leaf == "posixrules" || leaf == "localtime")) {
        continue;
      }
      std::string name = prefix + std::string(leaf);
      if (is_zone_name(name) && is_tzif_file(path)) {
        names->push_back(std::move(name));
      }
    }
  }
  closedir(d);
}

}  // namespace

// Every zone name in the system's zoneinfo tree, aliases (links) included.
vm::Value f_zone_names(vm::EfunArgs&) {
  const char* tzdir = getenv("TZDIR");
  std::string root(tzdir && *tzdir ? tzdir : "/usr/share/zoneinfo");

  std::vector<std::string> names;
  struct stat seen[kMaxZoneDepth] = {};
  if (stat(root.c_str(), &seen[0]) == 0) {
    collect_zone_names(root, "", 0, seen, &names);
  }
  std::sort(names.begin(), names.end());

  auto max_array_size = CONFIG_INT(__MAX_ARRAY_SIZE__);
  if (names.size() > static_cast<size_t>(max_array_size)) {
    names.resize(max_array_size);
  }
  array_t* vec = allocate_empty_array(names.size());
  for (size_t i = 0; i < names.size(); i++) {
    vec->item[i].type = T_STRING;
    vec->item[i].subtype = STRING_MALLOC;
    vec->item[i].u.string = string_copy(names[i].c_str(), "f_zone_names");
  }
  return vm::Value::refed(vec);
}
#endif

#ifdef F_DEBUG_MESSAGE
void f_debug_message(vm::EfunArgs&, vm::StringArg msg) { debug_message("%s\n", msg.c_str()); }
#endif

#ifdef F_FUNCTION_OWNER
vm::Value f_function_owner(vm::EfunArgs&, funptr_t* fp) {
  /* The owner reference is taken before the function pointer (which may
   * hold the last reference to a destructed owner) is released. */
  return vm::Value::object(fp->hdr.owner);
}
#endif

#ifdef F_REPEAT_STRING
vm::Value f_repeat_string(vm::EfunArgs& f, vm::StringArg s, LPC_INT times) {
  auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);

  const char* str;
  LPC_INT repeat; /* an int would wrap 0x100000002 to 2 */
  int len, newlen;
  char *ret, *p;
  int i;

  repeat = times;
  if (repeat > 0) {
    str = s.c_str();
    len = s.size();
    // Clamp repeat BEFORE multiplying: len * repeat in int can overflow and
    // wrap to a small/zero newlen, driving an undersized allocation and a
    // massive heap overflow in the copy loop. Also avoids div-by-zero on len==0.
    if (len == 0) {
      repeat = 0;
    } else if (repeat > max_string_length / len) {
      repeat = max_string_length / len;
    }
    newlen = len * repeat;
  }
  if (repeat <= 0) {
    return vm::Value::str_constant("");
  } else if (repeat != 1) {
    p = ret = new_string(newlen, "f_repeat_string");
    for (i = 0; i < repeat; i++) {
      memcpy(p, str, len);
      p += len;
    }
    *p = 0;
    return vm::Value::str_malloced(ret);
  }
  return f.take(0); /* once: the argument itself */
}
#endif

#ifdef F_MEMORY_SUMMARY
struct MemoryShareCtx {
  int* total;
  int* calldepth;
};

static int memory_share(svalue_t* /*sv*/, int* /*calldepth*/);

static int node_share(mapping_t* /*m*/, mapping_node_t* elt, void* tp) {
  auto* ctx = static_cast<MemoryShareCtx*>(tp);

  *ctx->total += sizeof(mapping_node_t) - 2 * sizeof(svalue_t);
  *ctx->total += memory_share(&elt->values[0], ctx->calldepth);
  *ctx->total += memory_share(&elt->values[1], ctx->calldepth);

  return 0;
}

static int memory_share(svalue_t* sv, int* calldepth) {
  int i, total = sizeof(svalue_t);
  int subtotal;

  switch (sv->type) {
    case T_STRING:
      switch (sv->subtype) {
        case STRING_MALLOC:
          return total + (1 + COUNTED_STRLEN(sv->u.string) + sizeof(malloc_block_t)) /
                             (COUNTED_REF(sv->u.string));
        case STRING_SHARED:
          return total +
                 (1 + COUNTED_STRLEN(sv->u.string) + sizeof(block_t)) / (COUNTED_REF(sv->u.string));
      }
      break;
    case T_ARRAY:
    case T_CLASS:
      if (1 + *calldepth > 100) {
        return 0;
      }
      (*calldepth)++;
      /* first svalue is stored inside the array struct, so sizeof(array_t)
       * includes one svalue.
       */
      subtotal = sizeof(array_t) - sizeof(svalue_t);
      for (i = 0; i < sv->u.arr->size; i++) {
        subtotal += memory_share(&sv->u.arr->item[i], calldepth);
      }
      (*calldepth)--;
      return total + subtotal / (sv->u.arr->ref ? sv->u.arr->ref : 1);
    case T_MAPPING: {
      if (1 + *calldepth > 100) {
        return 0;
      }
      (*calldepth)++;
      subtotal = sizeof(mapping_t);
      MemoryShareCtx ctx{&subtotal, calldepth};
      mapTraverse(sv->u.map, node_share, &ctx);
      (*calldepth)--;
      return total + subtotal / (sv->u.map->ref ? sv->u.map->ref : 1);
    }
    case T_FUNCTION: {
      svalue_t tmp;
      tmp.type = T_ARRAY;
      tmp.u.arr = sv->u.fp->hdr.args;

      if (1 + *calldepth > 100) {
        return 0;
      }
      (*calldepth)++;
      if (tmp.u.arr) {
        subtotal = sizeof(funptr_hdr_t) + memory_share(&tmp, calldepth) - sizeof(svalue_t);
      } else {
        subtotal = sizeof(funptr_hdr_t);
      }
      switch (sv->u.fp->hdr.type) {
        case FP_EFUN:
          subtotal += sizeof(efun_ptr_t);
          break;
        case FP_LOCAL | FP_NOT_BINDABLE:
          subtotal += sizeof(local_ptr_t);
          break;
        case FP_SIMUL:
          subtotal += sizeof(simul_ptr_t);
          break;
        case FP_FUNCTIONAL:
        case FP_FUNCTIONAL | FP_NOT_BINDABLE:
          subtotal += sizeof(functional_t);
          break;
      }
      (*calldepth)--;
      return total + subtotal / (sv->u.fp->hdr.ref ? sv->u.fp->hdr.ref : 1);
    }
    case T_BUFFER:
      /* first byte is stored inside the buffer struct */
      return total +
             (sizeof(buffer_t) + sv->u.buf->size - 1) / (sv->u.buf->ref ? sv->u.buf->ref : 1);
    case T_PROMISE:
      if (1 + *calldepth > 100) {
        return 0;
      }
      (*calldepth)++;
      subtotal = sizeof(promise_t) + memory_share(&sv->u.prom->result, calldepth) - sizeof(svalue_t);
      (*calldepth)--;
      return total + subtotal / (sv->u.prom->ref ? sv->u.prom->ref : 1);
  }
  return total;
}

/*
 * The returned mapping is:
 *
 * map["program name"]["variable name"] = memory usage
 */
static void fms_recurse(mapping_t* map, object_t* ob, int* idx, program_t* prog) {
  int i;
  svalue_t* entry;
  svalue_t sv;

  sv.type = T_STRING;
  sv.subtype = STRING_SHARED;

  for (i = 0; i < prog->num_inherited; i++) {
    fms_recurse(map, ob, idx, prog->inherit[i].prog);
  }

  for (i = 0; i < prog->num_variables_defined; i++) {
    int depth = 0;
    int const size = memory_share(ob->variables + *idx + i, &depth);

    sv.u.string = prog->variable_table[i];
    entry = find_for_insert(map, &sv, 0);
    entry->u.number += size;
  }
  *idx += prog->num_variables_defined;
}

vm::Value f_memory_summary(vm::EfunArgs&) {
  mapping_t* result = allocate_mapping(8);
  object_t* ob;
  int idx;
  svalue_t sv;

  sv.type = T_STRING;
  sv.subtype = STRING_SHARED;

  for (ob = obj_list; ob; ob = ob->next_all) {
    svalue_t* entry;

    sv.u.string = ob->prog->filename;
    entry = find_for_insert(result, &sv, 0);
    if (entry->type == T_NUMBER) {
      entry->type = T_MAPPING;
      entry->u.map = allocate_mapping(8);
    }
    idx = 0;
    fms_recurse(entry->u.map, ob, &idx, ob->prog);
  }
  return vm::Value::refed(result);
}

#endif

/* Marius */
#ifdef F_QUERY_REPLACED_PROGRAM
vm::Value f_query_replaced_program(vm::EfunArgs&, std::optional<object_t*> ob) {
  char* res = nullptr;

  if (ob) {
    if ((*ob)->replaced_program) {
      res = add_slash((*ob)->replaced_program);
    }
  } else {
    if (current_object->replaced_program) {
      res = add_slash(current_object->replaced_program);
    }
  }

  if (res) {
    return vm::Value::str_malloced(res);
  }
  return 0;
}
#endif

/* Skullslayer@Realms of the Dragon */
#ifdef F_NETWORK_STATS
vm::Value f_network_stats(vm::EfunArgs&) {
  mapping_t* m;
  int i, ports = 0;

  for (i = 0; i < 5; i++) {
    if (external_port[i].port) {
      ports += 4;
    }
  }

#ifndef PACKAGE_SOCKETS
  m = allocate_mapping(ports + 4);
#else
  m = allocate_mapping(ports + 8);
#endif

  add_mapping_pair(m, "incoming packets total", inet_in_packets);
  add_mapping_pair(m, "incoming volume total", inet_in_volume);
  add_mapping_pair(m, "outgoing packets total", inet_out_packets);
  add_mapping_pair(m, "outgoing volume total", inet_out_volume);

#ifdef PACKAGE_SOCKETS
  add_mapping_pair(m, "incoming packets sockets", inet_socket_in_packets);
  add_mapping_pair(m, "incoming volume sockets", inet_socket_in_volume);
  add_mapping_pair(m, "outgoing packets sockets", inet_socket_out_packets);
  add_mapping_pair(m, "outgoing volume sockets", inet_socket_out_volume);
#endif

  if (ports) {
    for (i = 0; i < 5; i++) {
      if (external_port[i].port) {
        char buf[40];

        sprintf(buf, "incoming packets port %d", external_port[i].port);
        add_mapping_pair(m, buf, external_port[i].in_packets);
        sprintf(buf, "incoming volume port %d", external_port[i].port);
        add_mapping_pair(m, buf, external_port[i].in_volume);
        sprintf(buf, "outgoing packets port %d", external_port[i].port);
        add_mapping_pair(m, buf, external_port[i].out_packets);
        sprintf(buf, "outgoing volume port %d", external_port[i].port);
        add_mapping_pair(m, buf, external_port[i].out_volume);
      }
    }
  }

  return vm::Value::refed(m);
}
#endif

#ifdef F_EVENT

/* EVENTS!
 * Okay. This is pretty simple.
 * Calls the function "event_"+event_name in the object specified.
 * If the object is an array, calls it in each.
 * If the object is a room, call it on its inventory.
 *  [Incorrect: actually calls it on all_inventory() of any object but
 *   only if addressed uniquely]
 * Passes all the parameters too.
 */

#define EVENT_PREFIX "event_"

void event(svalue_t* event_ob, const char* event_fun, int numparam, svalue_t* event_param) {
  object_t* ob;
  char* name;
  int i;

  /* Hold the origin across handlers. as_object() re-addrefs each push so a
   * mid-loop destruct yields undefined instead of a raw destructed pointer. */
  vm::Value origin_held = vm::Value::object(current_object);

  name = new_string(strlen(event_fun) + strlen(EVENT_PREFIX) + 1, "newmoon.c: au_event");
  DEFER { FREE_MSTR(name); }; /* an event handler may error() */

  strcpy(name, EVENT_PREFIX);
  strcat(name, event_fun);

  if (event_ob->type == T_ARRAY) {
    int ind;

    for (ind = 0; ind < event_ob->u.arr->size; ind++) {
      if (event_ob->u.arr->item[ind].type != T_OBJECT ||
          event_ob->u.arr->item[ind].u.ob->flags & O_DESTRUCTED) {
        continue;
      }

      vm::Call b;
      b.push(origin_held.as_object());
      for (i = 0; i < numparam; i++) {
        b.push(vm::Value::copy(event_param + i));
      }

      b.apply(name, event_ob->u.arr->item[ind].u.ob, ORIGIN_EFUN);
    }
  } else if (event_ob->type == T_OBJECT) {
    /* First we call the event on the object itself */

    {
      vm::Call b;
      b.push(origin_held.as_object());
      for (i = 0; i < numparam; i++) {
        b.push(vm::Value::copy(event_param + i));
      }

      b.apply(name, event_ob->u.ob, ORIGIN_EFUN);
    }

#ifndef NO_ENVIRONMENT
    /* And then call it on its inventory, if it's still around. Snapshot the
     * inventory first, with references on the stack: a handler can move or
     * destruct objects (which would derail a walk of the live list), and
     * destruct's stack sweep turns a destructed object's slot into 0. */
    vm::Call snapshot;
    object_t* origin_ob = origin_held.is(T_OBJECT) ? origin_held->u.ob : nullptr;
    if (event_ob->type == T_OBJECT && !(event_ob->u.ob->flags & O_DESTRUCTED)) {
      for (ob = event_ob->u.ob->contains; ob; ob = ob->next_inv) {
        if (ob != origin_ob && !(ob->flags & O_DESTRUCTED)) {
          snapshot.push(ob);
        }
      }
    }
    /* Last to first, as the original raw-stack version did. */
    for (int k = snapshot.argc() - 1; k >= 0; k--) {
      svalue_t* slot = snapshot.arg(k).sv();
      if (slot->type != T_OBJECT || (slot->u.ob->flags & O_DESTRUCTED)) {
        continue;
      }
      vm::Call b;
      b.push(origin_held.as_object());
      for (i = 0; i < numparam; i++) {
        b.push(vm::Value::copy(event_param + i));
      }
      b.apply(name, slot->u.ob, ORIGIN_EFUN);
    }
    snapshot.discard();
#endif
  }
}

void f_event(vm::EfunArgs& f, vm::Arg target, vm::StringArg event_name) {
  int num_arg = f.argc();

  event(target.sv(), event_name.c_str(), num_arg - 2, num_arg > 2 ? f[2].sv() : nullptr);
}
#endif

#ifdef F_QUERY_NUM
void number_as_string(char* buf, LPC_INT n) {
  const char* low[] = {"ten",     "eleven",  "twelve",    "thirteen", "fourteen",
                       "fifteen", "sixteen", "seventeen", "eighteen", "nineteen"};
  const char* hi[] = {"",      "",      "twenty",  "thirty", "forty",
                      "fifty", "sixty", "seventy", "eighty", "ninety"};
  const char* single[] = {"",     "one", "two",   "three", "four",
                          "five", "six", "seven", "eight", "nine"};
  if (!n) {
    strcat(buf, "zero");
    return;
  }

  if (n < 20 && n > 9) {
    strcat(buf, low[n - 10]);
    return;
  }

  strcat(buf, hi[n / 10]);

  if ((n > 20) && (n % 10)) {
    strcat(buf, "-");
  }
  n %= 10;

  strcat(buf, single[n]);
}

vm::Value f_query_num(vm::EfunArgs&, LPC_INT num, LPC_INT max) {
  char ret[100];
  int i;
  LPC_INT n, limit;
  int changed = 0;
  char* res;

  ret[0] = 0;
  limit = max;
  n = num;

  if ((limit && n > limit) || (n < 0) || (n > 99999)) {
    strcpy(ret, "many"); /* this is a little pointless ... */
    goto q_n_end;
  }

  if ((i = n / 1000)) {
    n = n % 1000;
    if (!n) {
      number_as_string(ret, i);
      strcat(ret, " thousand");
      goto q_n_end;
    }

    number_as_string(ret, i);
    strcat(ret, " thousand");
    changed = 1;
  }

  if ((i = n / 100)) {
    n = n % 100;
    if (changed) {
      if (!n) {
        strcat(ret, " and ");
        number_as_string(ret, i);
        strcat(ret, " hundred");
        goto q_n_end;
      }
      strcat(ret, ", ");
      number_as_string(ret, i);
      strcat(ret, " hundred");
    } else {
      if (!n) {
        number_as_string(ret, i);
        strcat(ret, " hundred");
        goto q_n_end;
      }
      number_as_string(ret, i);
      strcat(ret, " hundred");
      changed = 1;
    }
  }
  if (changed) {
    strcat(ret, " and ");
  }

  number_as_string(ret, n);
q_n_end:
  n = strlen(ret);
  res = new_string(n, "query_num");
  strcpy(res, ret);
  return vm::Value::str_malloced(res);
}

#endif

#ifdef F_BASE_NAME
vm::Value f_base_name(vm::EfunArgs&, vm::Arg target) {
  char *name, *tmp;
  int i;

  if (target.is(T_OBJECT)) {
    if (target.object()->flags & O_DESTRUCTED) {
      return 0;
    }
    name = add_slash(target.object()->obname);
  } else {
    name = string_copy(target.string().c_str(), "f_base_name: name");
  }

  if ((tmp = strchr(name, '#')) != nullptr) {
    char* ret;
    i = tmp - name;
    ret = new_string(i, "f_base_name: ret");
    strncpy(ret, name, i);
    ret[i] = 0;
    FREE_MSTR(name);

    return vm::Value::str_malloced(ret);
  }
  return vm::Value::str_malloced(name);

} /* f_base_name() */
#endif

#ifdef F_GET_GARBAGE
int garbage_check(object_t* ob, void* /*data*/) {
  return (ob->ref == 1) && (ob->flags & O_CLONE)
#if defined NO_ENVIRONMENT && !defined NO_SHADOWS
         && !ob->shadowing
#elif !defined NO_ENVIRONMENT && defined NO_SHADOWS
         && !ob->super
#elif !defined NO_ENVIRONMENT && !defined NO_SHADOWS
         && !(ob->super || ob->shadowing)
#endif
      ;
}

vm::Value f_get_garbage(vm::EfunArgs& f) {
  auto max_array_size = CONFIG_INT(__MAX_ARRAY_SIZE__);

  int count, i;
  object_t** obs;
  array_t* ret;
  get_objects(&obs, &count, garbage_check, nullptr);
  /* get_objects() pushed the list's storage (a malloced string) above the
   * window; hold it here so it is freed on return or an error() unwind. */
  vm::Value obs_storage = f.take_pushed();

  if (count > max_array_size) {
    count = max_array_size;
  }
  ret = allocate_empty_array(count);
  for (i = 0; i < count; i++) {
    ret->item[i].type = T_OBJECT;
    ret->item[i].u.ob = obs[i];
    add_ref(obs[i], "f_get_garbage");
  }

  return vm::Value::refed(ret);
}
#endif

#ifdef F_NUM_CLASSES

vm::Value f_num_classes(vm::EfunArgs&, object_t* ob) {
  int const i = ob->prog->num_classes;
  return i;
}

#endif

#ifdef F_ASSEMBLE_CLASS
vm::Value f_assemble_class(vm::EfunArgs&, array_t* src) {
  // Build through the CLASS allocator: retagging a copy_array() block as
  // T_CLASS skews num_arrays/num_classes and the DEBUGMALLOC tag when it
  // is later freed as a class (caught by the testsuite's per-file
  // check_memory gate via the assemble_class test).
  array_t* cl = allocate_class_by_size(src->size);
  for (int i = 0; i < src->size; i++) {
    assign_svalue_no_free(&cl->item[i], &src->item[i]);
  }
  return vm::Value::refed_class(cl);
}

#endif

#ifdef F_DISASSEMBLE_CLASS
vm::Value f_disassemble_class(vm::EfunArgs&, vm::Arg cls) {
  array_t* arr;
  if (!cls.is(T_CLASS)) {
    error("Argument to disassemble_class() not a class.\n");
  }
  arr = copy_array(cls.class_rep());
  return vm::Value::refed(arr);
}
#endif

#ifdef F_FETCH_CLASS_MEMBER

vm::Value f_fetch_class_member(vm::EfunArgs&, vm::Arg cls, LPC_INT pos) {
  /* pos is checked below as an LPC int, not wrapped */
  array_t* arr;

  if (!cls.is(T_CLASS)) {
    error("Argument to fetch_class_member() not a class.\n");
  }

  arr = cls.class_rep();

  if (pos < 0 || pos >= arr->size) {
    error("Class index out of bounds.\n");
  }

  return vm::Value::copy(&arr->item[pos]);
}
#endif

#ifdef F_STORE_CLASS_MEMBER

vm::Value f_store_class_member(vm::EfunArgs& f, vm::Arg cls, LPC_INT pos, vm::Arg value) {
  /* pos is checked below as an LPC int */
  array_t* arr;

  if (!cls.is(T_CLASS)) {
    error("Argument to store_class_member() not a class.\n");
  }

  arr = cls.class_rep();

  if (pos < 0 || pos >= arr->size) {
    error("Class index out of bounds.\n");
  }

  assign_svalue(&arr->item[pos], value.sv());

  /* The result is the class itself (mixed return). */
  return f.take(0);
}
#endif

#ifdef F_ELEMENT_OF
vm::Value f_element_of(vm::EfunArgs&, array_t* arr) {
  if (!arr->size) {
    error("Can't take element from empty array.\n");
  }
  return vm::Value::copy(&arr->item[random_number(arr->size)]);
}
#endif
#ifdef F_SHUFFLE

/* shuffle efun, based on LPC shuffle simul efun.
 * conversion by Taffyd.
 */

void shuffle(array_t* args) {
  int i, j;
  svalue_t temp;

  /* Hrm, if we have less than two elements, then the order isn't
   * going to change! Let's just leave the old array as it is.
   */
  if (args->size < 2) {
    return;
  }

  for (i = 1; i < args->size; i++) {
    j = random_number(i + 1);

    if (i == j) {
      continue;
    }

    temp = args->item[i];
    args->item[i] = args->item[j];
    args->item[j] = temp;
  }

  /* Well, that's it. The array was shuffled in place. */
}

vm::Value f_shuffle(vm::EfunArgs& f, array_t* arr) {
  shuffle(arr); /* in place: the result is the argument array */
  return f.take(0);
}
#endif

#ifdef F_MAX

vm::Value f_max(vm::EfunArgs&, array_t* arr, LPC_INT want_index) {
  int max_index = 0;
  int i;

  if (!arr->size) {
    error("Can't find max of an empty array.\n");
  }

  if (arr->item->type != T_NUMBER && arr->item->type != T_REAL && arr->item->type != T_STRING) {
    error("Array must consist of ints, floats or strings.\n");
  }

  for (i = 1; i < arr->size; i++) {
    // Check the type of this element.
    switch (arr->item[i].type) {
      case T_NUMBER:
        switch (arr->item[max_index].type) {
          case T_NUMBER:
            if (arr->item[i].u.number > arr->item[max_index].u.number) {
              max_index = i;
            }
            break;
          case T_REAL:
            if (arr->item[i].u.number > arr->item[max_index].u.real) {
              max_index = i;
            }
            break;
          default:
            error("Inhomogeneous array.\n");
        }
        break;
      case T_REAL:
        switch (arr->item[max_index].type) {
          case T_NUMBER:
            if (arr->item[i].u.real > arr->item[max_index].u.number) {
              max_index = i;
            }
            break;
          case T_REAL:
            if (arr->item[i].u.real > arr->item[max_index].u.real) {
              max_index = i;
            }
            break;
          default:
            error("Inhomogeneous array.\n");
        }
        break;
      case T_STRING:
        if (arr->item[max_index].type != T_STRING) {
          error("Inhomogeneous array.\n");
        }
        if (strcmp(arr->item[i].u.string, arr->item[max_index].u.string) > 0) {
          max_index = i;
        }
        break;
      default:
        error("Array must consist of ints, floats or strings.\n");
    }
  }

  if (want_index != 0) {
    return max_index;
  }

  return vm::Value::copy(&arr->item[max_index]);
}

#endif

#ifdef F_MIN

vm::Value f_min(vm::EfunArgs&, array_t* arr, LPC_INT want_index) {
  int min_index = 0;
  int i;

  if (!arr->size) {
    error("Can't find min of an empty array.\n");
  }

  if (arr->item->type != T_NUMBER && arr->item->type != T_REAL && arr->item->type != T_STRING) {
    error("Array must consist of ints, floats or strings.\n");
  }

  for (i = 1; i < arr->size; i++) {
    // Check the type of this element.
    switch (arr->item[i].type) {
      case T_NUMBER:
        switch (arr->item[min_index].type) {
          case T_NUMBER:
            if (arr->item[i].u.number < arr->item[min_index].u.number) {
              min_index = i;
            }
            break;
          case T_REAL:
            if (arr->item[i].u.number < arr->item[min_index].u.real) {
              min_index = i;
            }
            break;
          default:
            error("Inhomogeneous array.\n");
        }
        break;
      case T_REAL:
        switch (arr->item[min_index].type) {
          case T_NUMBER:
            if (arr->item[i].u.real < arr->item[min_index].u.number) {
              min_index = i;
            }
            break;
          case T_REAL:
            if (arr->item[i].u.real < arr->item[min_index].u.real) {
              min_index = i;
            }
            break;
          default:
            error("Inhomogeneous array.\n");
        }
        break;
      case T_STRING:
        if (arr->item[min_index].type != T_STRING) {
          error("Inhomogeneous array.\n");
        }
        if (strcmp(arr->item[i].u.string, arr->item[min_index].u.string) < 0) {
          min_index = i;
        }
        break;
      default:
        error("Array must consist of ints, floats or strings.\n");
    }
  }

  if (want_index != 0) {
    return min_index;
  }

  return vm::Value::copy(&arr->item[min_index]);
}
#endif

#ifdef F_ABS

vm::Value f_abs(vm::EfunArgs& f, vm::Arg n) {
  /* Edited in place, so anything else about the value (an int's subtype)
   * is kept as it was. */
  svalue_t* v = n.sv();
  if (v->type == T_REAL) {
    if (v->u.real < 0.0) {
      v->u.real = -v->u.real;
    } else if (v->u.real == -0.0) {
      v->u.real = 0.0;
    }
  } else if (v->type == T_NUMBER && v->u.number < 0) {
    v->u.number = -v->u.number;
  }
  return f.take(0);
}
#endif

#ifdef F_ROLL_MDN

vm::Value f_roll_MdN(vm::EfunArgs&, LPC_INT rolls, LPC_INT sides, LPC_INT bonus) {
  LPC_INT roll = 0;

  /* bonus defaults to 0 (spec `int default:0`). This is the only roll_MdN
   * spec: package dwlib used to declare a two-argument roll_MdN(int, int)
   * too, which took precedence when dwlib was enabled. */

  /* rolls used to be an int, so a count past 32 bits wrapped (0x100000001
   * rolled once). Keep the old int ceiling on the loop -- this loop is not
   * metered by the eval cost limit -- but refuse instead of wrapping. */
  if (rolls > std::numeric_limits<int>::max()) {
    error("roll_MdN: too many rolls.\n");
  }

  if (rolls > 0 && sides > 0) {
    while (rolls--) {
      roll += 1 + random_number(sides);
    }
    roll += bonus;
  }

  return roll;
}

#endif

#ifdef F_STRING_DIFFERENCE
int min3(int a, int b, int c) {
  if (a < b) {
    if (a < c) {
      return a;
    }
  } else if (b < c) {
    return b;
  }
  return c;
}

int levenshtein(char* a, int as, char* b, int bs) {
  int *table, skew, nskew, i, j;
  // Strip common pre- and suffix.  This doesn't change the result.
  while (as > 0 && a[0] == b[0]) {
    a++;
    b++;
    as--;
    bs--;
  }

  while (as > 0 && a[as - 1] == b[bs - 1]) {
    as--;
    bs--;
  }

  if (!as) {  // Empty string needs bs insertions.
    return bs;
  }

  table = reinterpret_cast<int*>(DCALLOC(bs + 1, sizeof(int), TAG_TEMPORARY, "levenshtein"));
  for (i = 1; i <= bs; i++) {
    table[i] = i;
  }

  for (i = 0; i < as; i++) {
    table[0] = i + 1;
    skew = i;
    for (j = 1; j <= bs; j++) {
      if (a[i] != b[j - 1]) {
        skew++;
      }

      nskew = table[j];
      table[j] = min3(table[j - 1] + 1, nskew + 1, skew);
      skew = nskew;
    }
  }

  i = table[bs];
  FREE(table);
  return i;
} /* levenshtein() */

vm::Value f_string_difference(vm::EfunArgs&, vm::StringArg first, vm::StringArg second) {
  int diff, as, bs;
  char *a, *b;

  b = const_cast<char*>(first.c_str());
  a = const_cast<char*>(second.c_str());

  if (!strcmp(a, b)) {
    diff = 0;
  } else {
    as = strlen(a);
    bs = strlen(b);

    // Algorithm is quicker if the shorter string is passed first.
    if (as < bs) {
      diff = levenshtein(a, as, b, bs);
    } else {
      diff = levenshtein(b, bs, a, as);
    }
  }

  return diff;
}
#endif

#ifdef F_QUERY_CHARMODE
static int query_charmode(object_t* ob) {
  int ret;
  if (!ob || ob->interactive == nullptr) {
    ret = -2;
  } else {
    ret = (ob->interactive->iflags & I_SINGLE_CHAR);
  }
  return ret;
}

vm::Value f_query_charmode(vm::EfunArgs&, object_t* ob) { return query_charmode(ob); }

#ifdef F_REMOVE_CHARMODE
static int remove_charmode(object_t* ob) {
  if (!ob || ob->interactive == nullptr) {
    return -2;
  }
  /* The transition (telling the client, keeping the type-ahead, cancelling
   * a pending '!' escape back to character mode) is comm's. */
  comm_remove_charmode(ob->interactive);
  return ob->interactive->iflags;
}

vm::Value f_remove_charmode(vm::EfunArgs&, object_t* ob) {
  int tmp;

  tmp = remove_charmode(ob);
  // if(tmp > 0 && !(tmp & I_SINGLE_CHAR)) tmp = 1;
  // else tmp = 0;
  return tmp;
}
#endif
#endif
#ifdef F_REMOVE_GET_CHAR
static int remove_get_char(object_t* ob) {
  if (!ob || ob->interactive == nullptr) {
    return -2;
  }

  if (ob->interactive->input_to) {
    free_sentence(ob->interactive->input_to);
    if (ob->interactive->num_carry > 0) {
      free_some_svalues(ob->interactive->carryover, ob->interactive->num_carry);
    }
    ob->interactive->carryover = nullptr;
    ob->interactive->num_carry = 0;
    ob->interactive->input_to = nullptr;
    return 1;
  }
  return -1;
}

vm::Value f_remove_get_char(vm::EfunArgs&, object_t* ob) { return remove_get_char(ob); }

#endif
#ifdef F_SEND_NULLBYTE
vm::Value f_send_nullbyte(vm::EfunArgs&, object_t* who) {
  int tmp;
  tmp = 0;

  if (!who || (who->flags & O_DESTRUCTED) || !who->interactive ||
      conn_closing(who->interactive)) {
    tmp = -2;
  } else {
    tmp = 1;
    //""is only the end-of-string zero byte.
    add_message(who, "\0", 1);
    flush_message(who->interactive);
  }
  return tmp;
}

#endif

#ifdef F_RESTORE_FROM_STRING
void f_restore_from_string(vm::EfunArgs& f, vm::StringArg, LPC_INT noclear) {
  if (!noclear) {
    clear_non_statics(current_object);
  }
  // restore_object_from_buff modifies the string in place: take + unlink
  // (copies only if something else still references it). The Value frees
  // it on an error() too.
  vm::Value text = f.take(0);
  restore_object_from_buff(current_object, text.unlink_string(), noclear);
}
#endif

#ifdef F_CLASSES
vm::Value f_classes(vm::EfunArgs&, object_t* ob, LPC_INT flag_arg) {
  int i, j, num, size, offset, flag;
  array_t *vec, *subvec, *subsubvec;
  char buf[256];
  char* end;
  program_t* prog;

  flag = flag_arg;
  end = EndOf(buf);

  prog = ob->prog;
  num = prog->num_classes;
  vec = allocate_empty_array(num);

  // Pull out data for each class.
  for (i = 0; i < num; i++) {
    // Do we want additional info on each class?
    if (flag) {
      size = prog->classes[i].size;

      vec->item[i].type = T_ARRAY;
      subvec = vec->item[i].u.arr = allocate_empty_array(1 + size);

      // First item of return array: the class's name.
      subvec->item[0].type = T_STRING;
      subvec->item[0].subtype = STRING_SHARED;
      subvec->item[0].u.string = make_shared_string(prog->strings[prog->classes[i].classname]);

      offset = prog->classes[i].index;

      // Find the name and type of each class member.
      for (j = 0; j < size; j++, offset++) {
        subvec->item[j + 1].type = T_ARRAY;
        subsubvec = subvec->item[j + 1].u.arr = allocate_empty_array(2);

        // Each subarray contains the member's name...
        subsubvec->item[0].type = T_STRING;
        subsubvec->item[0].subtype = STRING_SHARED;
        subsubvec->item[0].u.string =
            make_shared_string(prog->strings[prog->class_members[offset].membername]);

        // ...and type.
        set_type_name_foreign(1);
        auto* p = get_type_name(buf, end, prog->class_members[offset].type);
        set_type_name_foreign(0);
        *(p - 1) = '\0';  // get rid of last space
        subsubvec->item[1].type = T_STRING;
        subsubvec->item[1].subtype = STRING_SHARED;
        subsubvec->item[1].u.string = make_shared_string(buf);
      }
    } else {
      // No additional info. Just pull out the class name.
      vec->item[i].type = T_STRING;
      vec->item[i].subtype = STRING_SHARED;
      vec->item[i].u.string = make_shared_string(prog->strings[prog->classes[i].classname]);
    }
  }

  return vm::Value::refed(vec);
}

#endif

#ifdef F_TEST_LOAD
vm::Value f_test_load(vm::EfunArgs&, vm::StringArg path) {
  const char* tmp = path.c_str();
  object_t* testloadob = nullptr;
  const char* saved_extra_name = nullptr;
  object_t* new_ob;
  if ((testloadob = find_object2(path.c_str()))) {
    tmp = testloadob->obname;
    ObjectTable::instance().remove(testloadob->obname);
    SETOBNAME(testloadob, "");
  }
  saved_extra_name = tmp;
  /* Restores testloadob's name AND its object-table entry on every exit:
   * success, a failed load (restoring only the name left the object
   * unfindable), and an error() while loading or destructing the probe. */
  DEFER {
    if (testloadob) {
      SETOBNAME(testloadob, saved_extra_name);
      ObjectTable::instance().insert(testloadob->obname, testloadob);
    }
  };
  new_ob = load_object(tmp, 0);
  if (!new_ob) {
    return 0;
  }
  destruct_object(new_ob);
  return 1;
}
#endif

#if defined(F_GET_OS_ENV) || defined(F_SET_OS_ENV)
/* Exact-name membership test against a colon-separated allow-list from
 * the runtime config (issue #1045). */
static bool os_env_name_listed(const char* list, const char* name) {
  if (!list || !*list || !name || !*name) {
    return false;
  }
  size_t const namelen = strlen(name);
  const char* p = list;
  for (;;) {
    const char* sep = strchr(p, ':');
    size_t const len = sep ? static_cast<size_t>(sep - p) : strlen(p);
    if (len == namelen && strncmp(p, name, len) == 0) {
      return true;
    }
    if (!sep) {
      return false;
    }
    p = sep + 1;
  }
}
#endif

#ifdef F_GET_OS_ENV
vm::Value f_get_os_env(vm::EfunArgs&, vm::StringArg var_name) {
  const char* name = var_name.c_str();

  if (!os_env_name_listed(CONFIG_STR(__OS_ENV_READABLE__), name) &&
      !os_env_name_listed(CONFIG_STR(__OS_ENV_WRITABLE__), name)) {
    error("get_os_env: '%s' is not in the 'allowed os environment variables' list.\n", name);
  }

  const char* val = getenv(name);
  if (!val) {
    return vm::Value::undefined();
  }
  char* copy = string_copy(val, "f_get_os_env");
  return vm::Value::str_malloced(copy);
}
#endif

#ifdef F_SET_OS_ENV
vm::Value f_set_os_env(vm::EfunArgs&, vm::StringArg var_name, std::optional<vm::StringArg> value) {
  const char* name = var_name.c_str();

  if (!os_env_name_listed(CONFIG_STR(__OS_ENV_WRITABLE__), name)) {
    error("set_os_env: '%s' is not in the 'writable os environment variables' list.\n", name);
  }

  int ok;
  if (value) {
#ifdef _WIN32
    ok = _putenv_s(name, value->c_str()) == 0;
#else
    ok = setenv(name, value->c_str(), 1) == 0;
#endif
  } else {
#ifdef _WIN32
    ok = _putenv_s(name, "") == 0;
#else
    ok = unsetenv(name) == 0;
#endif
  }
  return ok;
}
#endif

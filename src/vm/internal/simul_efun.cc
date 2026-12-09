#include "base/std.h"

#include "vm/internal/simul_efun.h"

#include <cstdio>
#include <cstdlib>

#include "vm/internal/apply.h"
#include "vm/internal/base/machine.h"
#include "vm/internal/simulate.h"
#include "vm/internal/base/vm_stack.h"
#include "compiler/internal/lexer.h"  // for ident_hash_elem_t etc, fix me!
#include "debugger/debug_hook.h"

/*
 * This file rewritten by Beek because it was inefficient and slow.  We
 * now keep track of two mappings:
 *     name -> index       and     index -> function
 *
 * index->function is used at runtime since it's very fast.  name->index
 * is used at compile time.  It's sorted so we can search it in O(log n)
 * as opposed to a linear search on the function table.  Note that we
 * can't sort the function table b/c then indices wouldn't be preserved
 * across updates.
 *
 * note, the name list holds names for past and present simul_efuns and
 * is now sorted for finding entries faster etc.  The identifier hash
 * table is used at compile time.
 */

struct simul_entry {
  const char* name;
  short index;
};

simul_entry* simul_names = nullptr;
function_lookup_info_t* simuls = nullptr;
int num_simul_efun = 0;
object_t* simul_efun_ob;

static void find_or_add_simul_efun(function_t* /*funp*/, int /*runtime_index*/);
static void remove_simuls(void);

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_simuls() {
  int i;

  for (i = 0; i < num_simul_efun; i++) {
    EXTRA_REF(BLOCK(simul_names[i].name))++;
  }
}
#endif

/*
 * If there is a simul_efun file, then take care of it and extract all
 * information we need.
 */
void init_simul_efun(const char* file) {
  char buf[512];
  object_t* new_ob;

  if (!file || !file[0]) {
    debug_message("No simul_efun\n");
    return;
  }
  if (!filename_to_obname(file, buf, sizeof buf)) {
    error("Illegal simul_efun file name '%s'\n", file);
  }

  // Load with the config's raw spelling: an explicit ".c"/".lpc" stays
  // exact; extension-less names prefer ".lpc" and fall back to ".c".
  new_ob = load_object(file, 1);
  if (new_ob == nullptr) {
    debug_message("The simul_efun file %s was not loaded.\n", file);
    exit(-1);
  }
  set_simul_efun(new_ob);
}

static void remove_simuls() {
  int i;
  ident_hash_elem_t* ihe;
  /* inactivate all old simul_efuns */
  for (i = 0; i < num_simul_efun; i++) {
    simuls[i].index = 0;
    simuls[i].func = nullptr;
  }
  for (i = 0; i < num_simul_efun; i++) {
    if ((ihe = lookup_ident(simul_names[i].name))) {
      if (ihe->dn.simul_num != -1) {
        ihe->sem_value--;
      }
      ihe->dn.simul_num = -1;
      ihe->token &= ~IHE_SIMUL;
      ihe->token |= IHE_ORPHAN;
    }
  }
}

static void get_simul_efuns(program_t* prog) {
  int i;
  int num_new = prog->num_functions_defined + prog->last_inherited;

  if (num_simul_efun) {
    remove_simuls();
    /* Do NOT free the tables when the new program defines no simuls:
     * previously-compiled programs still carry F_SIMUL_EFUN opcodes and
     * FP_SIMUL funptrs with baked indices into these arrays (live across
     * a recompile of the simul_efun object). remove_simuls() has already
     * tombstoned every entry (func = nullptr), which yields the clean
     * "no longer a simul_efun" error; keeping the arrays preserves the
     * name->index mapping so any re-added simul reuses its slot. Only
     * grow the arrays when there are new candidate functions. */
    if (num_new) {
      /* will be resized later */
      simul_names =
          RESIZE(simul_names, num_simul_efun + num_new, simul_entry, TAG_SIMULS, "get_simul_efuns");
      simuls = RESIZE(simuls, num_simul_efun + num_new, function_lookup_info_t, TAG_SIMULS,
                      "get_simul_efuns: 2");
    }
  } else {
    if (num_new) {
      simul_names = reinterpret_cast<simul_entry*>(
          DCALLOC(num_new, sizeof(simul_entry), TAG_SIMULS, "get_simul_efuns"));
      simuls = reinterpret_cast<function_lookup_info_t*>(
          DCALLOC(num_new, sizeof(function_lookup_info_t), TAG_SIMULS, "get_simul_efuns: 2"));
    }
  }
  for (i = 0; i < num_new; i++) {
    if (prog->function_flags[i] & (FUNC_NO_CODE | DECL_PROTECTED | DECL_PRIVATE | DECL_HIDDEN)) {
      continue;
    }

    find_or_add_simul_efun(find_func_entry(prog, i), i);
  }

  if (num_simul_efun) {
    /* shrink to fit */
    simul_names = RESIZE(simul_names, num_simul_efun, simul_entry, TAG_SIMULS, "get_simul_efuns");
    simuls = RESIZE(simuls, num_simul_efun, function_lookup_info_t, TAG_SIMULS, "get_simul_efuns");
  }
}

/*
 * Define a new simul_efun
 */
static void find_or_add_simul_efun(function_t* funp, int runtime_index) {
  ident_hash_elem_t* ihe;
  int first = 0;
  int last = num_simul_efun - 1;
  int i, j;

  while (first <= last) {
    j = ((first + last) >> 1);
    if (funp->funcname < simul_names[j].name) {
      last = j - 1;
    } else if (funp->funcname > simul_names[j].name) {
      first = j + 1;
    } else {
      ihe = find_or_add_perm_ident(simul_names[j].name);
      ihe->token |= IHE_SIMUL;
      ihe->token &= ~IHE_ORPHAN;
      ihe->sem_value++;
      ihe->dn.simul_num = simul_names[j].index;
      simuls[simul_names[j].index].index = runtime_index;
      simuls[simul_names[j].index].func = funp;
      return;
    }
  }
  for (i = num_simul_efun - 1; i > last; i--) {
    simul_names[i + 1] = simul_names[i];
  }
  simuls[num_simul_efun].index = runtime_index;
  simuls[num_simul_efun].func = funp;
  simul_names[first].name = funp->funcname;
  simul_names[first].index = num_simul_efun;
  ihe = find_or_add_perm_ident(funp->funcname);
  ihe->token |= IHE_SIMUL;
  ihe->token &= ~IHE_ORPHAN;
  ihe->sem_value++;
  ihe->dn.simul_num = num_simul_efun++;
  ref_string(funp->funcname);
}

void set_simul_efun(object_t* ob) {
  get_simul_efuns(ob->prog);

  if (simul_efun_ob != ob) {
    simul_efun_ob = ob;
    add_ref(simul_efun_ob, "set_simul_efun");
  }
  lpc_debugger_on_program_loaded(ob->prog);
}

/*
 * Rebuild the simul_efun dispatch table after recompile_object()
 * swapped a fresh program into the live simul_efun object. Must run
 * before any LPC executes against the new program (its __INIT
 * included): call_simul_efun() dispatches by runtime index through
 * this table, and the old entries point into the old program's
 * function table. Indices are preserved by NAME across the rebuild
 * (see get_simul_efuns), so calls compiled into other programs keep
 * working; a simul_efun removed by the new source fails with the
 * usual "no longer a simul_efun" error.
 */
void rebuild_simul_efuns() {
  if (simul_efun_ob) {
    get_simul_efuns(simul_efun_ob->prog);
  }
}

void call_simul_efun(unsigned short index, int num_arg) {
  extern object_t* simul_efun_ob;

  if (current_object->flags & O_DESTRUCTED) { /* No external calls allowed */
    pop_n_elems(num_arg);
    push_undefined();
    return;
  }

  if (simuls[index].func) {
    /* Don't need to use apply() since we have the pointer directly;
     * this saves function lookup.
     */
    call_direct(simul_efun_ob, simuls[index].index, ORIGIN_SIMUL_EFUN, num_arg);
  } else {
    error("Function is no longer a simul_efun.\n");
  }
}

/* interpret.h */

/* It is usually better to include "lpc_incl.h" instead of including this
   directly */

#ifndef INTERPRET_H
#define INTERPRET_H

#include "vm/internal/base/program.h"
#include "vm/internal/base/svalue.h"
#include "vm/internal/eval_limit.h"

/*
 * Control stack element.
 * 'prog' is usually same as 'ob->prog' (current_object), except when
 * when the current function is defined by inheritance.
 * The pointer, csp, will point to the values that will be used at return.
 */
#define FRAME_FUNCTION 0
#define FRAME_FUNP 1
#define FRAME_CATCH 2
#define FRAME_FAKE 3
#define FRAME_MASK 3
/* The frame's kind. The low two bits are an enum, not flags: FRAME_FAKE (3)
 * contains FRAME_CATCH's bit, so `framekind & FRAME_CATCH` is also true for
 * a fake frame. Compare frame_kind(f) == FRAME_CATCH instead. */
inline int frame_kind(int framekind) { return framekind & FRAME_MASK; }

#define FRAME_OB_CHANGE 4
#define FRAME_EXTERNAL 8

#define FRAME_RETURNED_FROM_CATCH 16
/* async/await (issue #1319): on a FRAME_FUNCTION frame, marks the entry
 * frame of an async coroutine body (pushed under run_async_function()); on a
 * FRAME_CATCH frame, marks an acatch() region marker (no C++ recursion,
 * unlike do_catch()). */
#define FRAME_ASYNC 32
/* Set when function AFTER hooks should fire at F_RETURN. */
#define FRAME_HOOKED 64
struct defer_list {
  struct defer_list* next;
  svalue_t func;
  svalue_t tp;
};
struct control_stack_t {
#ifdef PROFILE_FUNCTIONS
  unsigned long entry_secs, entry_usecs;
#endif
  union {
    long table_index;
    funptr_t* funp;
  } fr;
  object_t* ob;      /* Current object */
  object_t* prev_ob; /* Save previous object */
  /* Named target for function AFTER filters (pre-shadow). nullptr => use
   * current_object at F_RETURN. Not ref-counted; the call keeps it alive. */
  object_t* hook_target;
  program_t* prog;   /* Current program */
  char* pc;          /* TODO: change this to unsigned char* */

  svalue_t* fp;
  /* acatch() markers only (FRAME_CATCH | FRAME_ASYNC): the value-stack top
   * and command-giver-stack top at region entry, so an unwind can cut both
   * back to it the way restore_context() would. */
  svalue_t* save_sp;
  object_t** save_cgsp;
#ifdef DEBUG
  /* stack_in_use_as_temporary as it stood when this frame was pushed. An
   * unwind cuts the value stack back to the frame, taking any foreach
   * temporaries above it along, so the counter has to come back with them.
   * Nothing else restores it -- error_context_t carries sp/csp/cgsp and not
   * this -- and a NONZERO count silently disables break_point()'s stack
   * check for all later LPC, so a leak here is permanent and quiet. */
  int save_temporaries;
#endif
  struct defer_list* defers;
  int num_local_variables;   /* Local + arguments */
  int function_index_offset; /* Used when executing functions in inherited
                              * programs */
  int variable_index_offset; /* Same */
  short caller_type;         /* was this a locally called function? */
  short framekind;

  std::shared_ptr<std::string> trace_id;
};

struct function_to_call_t {
  object_t* ob;
  union {
    funptr_t* fp;
    const char* str;
  } f;
  int narg;
  svalue_t* args;
};

struct error_context_t {
  struct control_stack_t* save_csp;
  struct svalue_t* save_sp;
  struct object_t** save_cgsp;
  struct error_context_t* save_context;
};

struct function_lookup_info_t {
  function_t* func;
  int index;
};

#define IS_ZERO(x) (!(x) || (((x)->type == T_NUMBER) && ((x)->u.number == 0)))

/* Did an LPC function the DRIVER called answer yes to a yes/no question?
 *
 * Not simply !IS_ZERO(): an async function hands back a T_PROMISE the instant
 * its body parks, before it has decided anything, and a bare truthiness test
 * reads that as "yes". A function that has not answered has not said yes --
 * the same rule check_valid_path(), master_approved() and the command parser
 * apply (AGENTS.md section 13.24). Use this wherever the driver asks an
 * object a question and acts on the answer (id(), is_living(),
 * inventory_accessible(), ...), NOT for an ordinary LPC callback whose result
 * is used as a truth value -- there a promise is true, exactly as it is to
 * the equivalent hand-written `if (cb(x))`. */
#define APPLY_SAYS_YES(x) (!IS_ZERO(x) && (x)->type != T_PROMISE)
#define IS_UNDEFINED(x) \
  (!(x) || (((x)->type == T_NUMBER) && ((x)->subtype == T_UNDEFINED) && ((x)->u.number == 0)))

#define CHECK_TYPES(val, t, arg, inst) \
  if (!((val)->type & (t))) bad_argument(val, t, arg, inst);

/* macro calls */
#define call_program(prog, offset) eval_instruction(prog->program + offset)

/* Evaluation stack *top* (`sp`), the push_*()/pop_*() helpers, put_/STACK
 * macros and PoppedLvalue live in vm_stack.h -- VM internals and
 * packages/ops only. Package efuns use vm::EfunArgs/vm::Call (included below).
 * Other registers remain visible for control-frame bookkeeping. */
extern program_t* current_prog;
extern short caller_type;
extern char* pc;
extern svalue_t* fp;
extern svalue_t* start_of_stack;
extern svalue_t* end_of_stack;
extern svalue_t catch_value;
extern control_stack_t* control_stack;
extern control_stack_t* control_stack_last;
extern control_stack_t* csp;
extern int too_deep_error;
extern int max_eval_error;

/*
 * What an error leaves in the eval flags, and who may clear it:
 *
 * - too_deep_error: "Too deep recursion" / stack overflow. Catchable: once
 *   the unwind has cut the stacks back, the depth is no longer exceeded, so
 *   every site that catches an error clears it -- eval_note_caught_error().
 * - max_eval_error + outoftime: an exhausted eval budget. NOT catchable from
 *   LPC (do_catch() re-raises it; error_handler() forces outoftime back on so
 *   a catch cannot swallow it). Only the owner of the exhausted budget clears
 *   it: eval_budget_reset() raw-clears max_eval_error and outoftime and is
 *   only used at boundaries where no caller's timer stays live across it (the
 *   promise drain for a turn's deliveries in promise.cc, and isolated
 *   debugger evaluations in src/debugger/inspect.cc wrapped in
 *   eval_limit_save()/eval_limit_restore()). An outermost hook_call() clears
 *   only max_eval_error directly and relies on raw_timer_set()
 *   (posix_eval_timer_set()) to atomically drain/clear outoftime when
 *   re-arming the caller's timer (never raw-clearing outoftime under unmasked
 *   SIGVTALRM). (error_handler() clears max_eval_error once no error is in
 *   flight but leaves outoftime set, so the exhaustion still stops the next
 *   opcode of whoever ran out.) Clearing outoftime anywhere else hands code
 *   that has run out of budget a fresh one (hook_call() did, for nested
 *   handlers).
 */
inline void eval_note_caught_error() { too_deep_error = 0; }
inline void eval_budget_reset() {
  max_eval_error = 0;
  outoftime = 0;
}
extern int function_index_offset;
extern int variable_index_offset;
extern int simul_efun_is_loading;
extern program_t fake_prog;
extern int num_varargs;

extern ref_t* global_ref_list;
extern int lv_owner_type;
extern refed_t* lv_owner;
extern const char* lv_owner_str;
/* The container that held the string a string-char lvalue was armed on
 * (0 when the string sat in a local, a global or behind a ref). */
extern int lv_parent_type;
extern refed_t* lv_parent;
/* Drop the temporary container a member lvalue parked (see interpret.cc);
 * only safe when no store is in flight, e.g. from check_memory(). */
void release_parked_lvalue_owner();

/* Saved VM transient state around debugger expression evaluation (so stopping
 * between opcodes -- e.g. F_EXPAND_VARARGS or F_MEMBER_LVALUE -- and running
 * an eval doesn't corrupt the paused frame's registers). */
struct DebugEvalVmState {
  int num_varargs;
  int lv_owner_type;
  refed_t* lv_owner;
  const char* lv_owner_str;
  int lv_parent_type;
  refed_t* lv_parent;
  svalue_t parked_owner;
};
void debug_eval_save_vm_state(DebugEvalVmState* out);
void debug_eval_restore_vm_state(DebugEvalVmState* in);

void kill_ref(ref_t*);
ref_t* make_ref(void);

/* += / -= on a T_LVALUE_CODEPOINT slot; returns the resulting codepoint. */
LPC_INT codepoint_lvalue_add(svalue_t* lval, LPC_INT delta);

/* The evaluation-stack API for efuns and driver call sites, in namespace vm:
 * efun_args.h's EfunArgs, Call and CallResult, and value.h's Value,
 * StringArg and Arg. */
#include "vm/internal/base/efun_args.h"

/* Convert a string (raw UTF-8 bytes) or array of ints 0..255 into a fresh
 * buffer; errors on anything else. Caller owns the result. */
buffer_t* svalue_to_buffer_bytes(svalue_t* from);

void call_direct(object_t*, int, int, int);
// Resolves findex in prog to its defining program and that program's own
// function index. If fio/vio are given, the inherit offsets walked on the way
// are ADDED to them: start them at the offsets prog itself runs at (0 for an
// object's own program) to get the offsets the definition must run at.
std::pair<program_t*, int> get_function_at_index(program_t* prog, int findex,
                                                 int* fio = nullptr, int* vio = nullptr);
// Pad varargs callees + evaluate default-argument helper closures (caller
// context) before a direct call; returns the new argument count. See
// interpret.cc for the paths that share it.
int fill_default_args(program_t* progp, function_t* funcp, int funflags, int num_arg);
void eval_instruction(char* p);

function_t* setup_inherited_frame(int);
const char* function_name(program_t*, int);
void remove_object_from_stack(object_t*);
void setup_fake_frame(funptr_t*);
void remove_fake_frame(void);
void push_indexed_lvalue(int);
void setup_variables(int, int, int);

/* An efun left the stack `off` slots away from where its spec says it
 * should (both dispatchers check after every call): a driver bug. */
[[noreturn]] void efun_stack_mismatch(const char* efun, int num_arg, ptrdiff_t off);
/* argc is the efun's arity (efuns call EfunArgs::process_callback()). */
void process_efun_callback(int narg, function_to_call_t* ftc, int f, int argc);
svalue_t* call_efun_callback(function_to_call_t*, int);
svalue_t* safe_call_efun_callback(function_to_call_t*, int);
const char* type_name(int c);
[[noreturn]] void bad_arg(int, int);
[[noreturn]] void bad_argument(svalue_t*, int, int, int);
void check_for_destr(array_t*);
int is_static(const char*, object_t*);
svalue_t* call_function_pointer(funptr_t*, int);
svalue_t* safe_call_function_pointer(funptr_t*, int);
void call___INIT(object_t*);
array_t* call_all_other(array_t*, const char*, int);
const char* function_exists(const char*, object_t*, int);
void mark_apply_low_cache(void);
void translate_absolute_line(int, lpc_file_info_t*, int*, int*, lpc_file_info_t* end = nullptr);
char* add_slash(const char* const);
int strpref(const char*, const char*);
void do_trace(const char*, const char*, const char*);
void opcdump(const char*);
int inter_sscanf(svalue_t*, svalue_t*, svalue_t*, int);
char* get_line_number_if_any(void);
char* get_line_number(char*, const program_t*);
void get_line_number_info(const char**, int*);
void reset_machine(int);
void unlink_string_svalue(svalue_t*);
void copy_lvalue_range(svalue_t* lval, svalue_t* from);
void assign_lvalue_range(svalue_t* lval, svalue_t* from);
void debug_perror(const char*, const char*);

#ifndef NO_SHADOWS
int validate_shadowing(object_t*);
#endif

void try_reset(object_t*);

void pop_context(error_context_t*);
void restore_context(error_context_t*);
void save_context(error_context_t*);

void pop_control_stack(void);
function_t* setup_new_frame(int);
void push_control_stack(int);

void break_point(void);

#ifdef DEBUGMALLOC_EXTENSIONS
void mark_svalue(svalue_t*);
void mark_stack(void);
#endif

// TODO: move these to correct places
void setup_varargs_variables(int, int, int);

inline const char* access_to_name(int mode) {
  switch (mode) {
    case DECL_HIDDEN:
      return "hidden";
    case DECL_PRIVATE:
      return "private";
    case DECL_PROTECTED:
      return "protected";
    case DECL_PUBLIC:
      return "public";
#ifndef SENSIBLE_MODIFIERS
    case DECL_VISIBLE:
      return "visible";
#endif
    default:
      return "unknown";
  }
}

void get_explicit_line_number_info(char*, const program_t*, const char**, int*);
int last_instructions();

void push_undefineds(int num);

#endif /* _INTERPRET_H */

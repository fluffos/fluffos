// Public hook API for the LPC source-level debugger (see DESIGN.md).
//
// This header is the ONLY debugger header included from core driver code
// (interpret.cc, simulate.cc, program.cc, mainlib.cc) and from the
// packages/debugger efuns. It is deliberately self-contained: no VM or
// transport headers, so it can be included anywhere.
//
// The native implementation lives in src/debugger/*.cc; the WASM target links
// src/debugger/debugger_stub.cc instead (per-target link-time selection, same
// pattern as the event loop / crash handler singletons).

#ifndef DEBUGGER_DEBUG_HOOK_H
#define DEBUGGER_DEBUG_HOOK_H

#include <cstdint>

struct object_t;
struct program_t;
struct svalue_t;

// Bitmask of pending debugger work.  0 whenever no client is attached, so the
// per-instruction cost in eval_instruction() is a single load+test+branch
// (same class as the existing DBG_LPC / TRACE_CODE checks).
extern uint32_t g_lpc_debug_flags;
extern int g_lpc_debug_poll_countdown;

enum : uint32_t {
  LPC_DEBUG_ATTACHED = 1u << 0,     // a client is attached: service transport periodically
  LPC_DEBUG_BREAKPOINTS = 1u << 1,  // resolved breakpoint addresses exist
  LPC_DEBUG_STEPPING = 1u << 2,     // a step (in/over/out) is in flight
  LPC_DEBUG_PAUSE_ARMED = 1u << 3,  // stop at the next executed instruction
};

// Boot / shutdown (no-ops unless "debugger port" is configured).
void lpc_debugger_init();
void lpc_debugger_shutdown();

// Called at the top of the eval_instruction() dispatch loop when
// g_lpc_debug_flags != 0.  pc points at the opcode about to be fetched.
// Only the debugger-capable instantiation of the interpreter loop calls it;
// eval_instruction() picks that one per entry while a client is attached, so
// the ordinary loop pays nothing (interpret.cc, DESIGN.md section 18.2).
void lpc_debugger_instruction_hook();

// Called from the top of error_handler() while the control stack is still
// intact.  `caught` is nonzero when a FRAME_CATCH protects this throw.
void lpc_debugger_on_error(const char* err, int caught);

// Program lifecycle notifications, for pending-breakpoint resolution and
// breakpoint-address invalidation.
void lpc_debugger_on_program_loaded(program_t* prog);
void lpc_debugger_on_program_freed(program_t* prog);
void lpc_debugger_on_program_replaced(program_t* old_prog);
void lpc_debugger_on_eval_exit();

// Values the debugger holds references to outside the object graph (the
// compound values setVariable displaced and eval-result pins), for the
// Debug-build ref-count checker's mark phase (packages/develop/checkmemory.cc).
void lpc_debugger_mark_values(void (*mark)(struct svalue_t*));
// Mark any program_t* held by the debugger (e.g. eval_cache) for check_memory().
void lpc_debugger_mark_programs(void (*mark)(program_t*));
// Notify debugger when an object is destructed so stale eval_cache entries can be evicted.
void lpc_debugger_on_object_destructed(struct object_t* ob);

// async/await (DESIGN.md section 18.2, M2). `await` parks the running async
// body off the control stack and resumes it later, so a step over an await
// must stop where THAT body resumes, not in whatever LPC runs meanwhile.
// Called only while a client is attached (g_lpc_debug_flags != 0).
//   parked:  coroutine `id` just left the stack; its async frame sat at
//            control-stack depth `async_depth` (csp - control_stack).
//   resumed: `id` is back on the stack, pc at its resume point.
//   freed:   `id` will never resume (cancelled, owner destructed/recompiled).
void lpc_debugger_on_coroutine_parked(uint64_t id, intptr_t async_depth);
void lpc_debugger_on_coroutine_resumed(uint64_t id);
void lpc_debugger_on_coroutine_freed(uint64_t id);

// Efun backing (packages/debugger).
int lpc_debugger_attached();
void lpc_debugger_break();

// True when the compiler should emit a local/argument name table for the
// debugger's variable inspector (DESIGN.md §9): "debugger port" is set.
// Checked once per compiled function (rule_func(),
// compiler/internal/grammar_rules.cc) -- deliberately keyed on the config
// value, not on a client currently being attached, since names are baked
// into the program at compile time and a client may attach to an
// already-running mud later.
int lpc_debugger_wants_local_names();

// One function's captured names: names[slot] for slot in [0, count) names
// that frame slot (arguments first, then locals) as a SHARED string holding
// its own reference, or is nullptr when that slot's name wasn't captured. The
// names live here, not in the program's string table, so a program compiles
// to exactly the same bytecode and string table whether or not a debugger is
// configured. One DMALLOC block, tagged TAG_LOCAL_NAMES.
struct lpc_local_names_t {
  int count;
  const char* names[1];
  const char* at(int i) const { return (i >= 0 && i < count) ? names[i] : nullptr; }
};
// Releases the names' references and the block (nullptr is a no-op).
void lpc_local_names_free(lpc_local_names_t* names);

// The tables are owned by the debugger, keyed by program, rather than stored
// in program_t or function_t: the interpreter's hot structures stay exactly as
// they are without a debugger (DESIGN.md section 18.2 -- even an unused field
// there measurably slowed the VM). epilog() hands over a captured table (one
// entry per function_table slot, nullptr where nothing was captured; the
// array itself is also TAG_LOCAL_NAMES); it is freed with the program
// (lpc_debugger_on_program_freed()).
void lpc_debugger_adopt_local_names(program_t* prog, lpc_local_names_t** table);
// The table for `prog`, or nullptr when none was captured.
lpc_local_names_t** lpc_debugger_local_names(const program_t* prog);

#endif  // DEBUGGER_DEBUG_HOOK_H

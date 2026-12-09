// WASM / no-debugger stub: satisfies the hook API (debug_hook.h) for targets
// that don't link the real debugger (the browser build has no listening
// sockets; a jsbridge-based transport is future work -- see DESIGN.md §13.11).
// g_lpc_debug_flags stays 0 forever, so the eval-loop hook never fires.

#include "base/std.h"

#include "debugger/debug_hook.h"

uint32_t g_lpc_debug_flags = 0;
int g_lpc_debug_poll_countdown = 0;

void lpc_debugger_init() {}
void lpc_debugger_shutdown() {}
void lpc_debugger_instruction_hook() {}
void lpc_debugger_on_error(const char* /*err*/, int /*caught*/) {}
void lpc_debugger_on_program_loaded(program_t* /*prog*/) {}
void lpc_debugger_on_program_freed(program_t* /*prog*/) {}
void lpc_debugger_on_program_replaced(program_t* /*old_prog*/) {}
void lpc_debugger_on_eval_exit() {}
void lpc_debugger_on_object_destructed(object_t* /*ob*/) {}
int lpc_debugger_attached() { return 0; }
void lpc_debugger_on_coroutine_parked(uint64_t /*id*/, intptr_t /*async_depth*/) {}
void lpc_debugger_on_coroutine_resumed(uint64_t /*id*/) {}
void lpc_debugger_on_coroutine_freed(uint64_t /*id*/) {}
void lpc_debugger_mark_values(void (*/*mark*/)(svalue_t*)) {}
void lpc_debugger_mark_programs(void (*/*mark*/)(program_t*)) {}
void lpc_debugger_break() {}
int lpc_debugger_wants_local_names() { return 0; }
// Never called: nothing captures names when wants_local_names() is 0.
void lpc_debugger_adopt_local_names(program_t* /*prog*/, lpc_local_names_t** /*table*/) {}
lpc_local_names_t** lpc_debugger_local_names(const program_t* /*prog*/) { return nullptr; }
void lpc_local_names_free(lpc_local_names_t* names) {
  if (names) {
    for (int i = 0; i < names->count; i++) {
      if (names->names[i]) {
        free_string(names->names[i]);
      }
    }
    FREE(names);
  }
}

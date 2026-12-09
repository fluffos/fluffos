#include "base/package_api.h"

#include "debugger/debug_hook.h"

#ifdef F_DEBUGGER_ATTACHED
vm::Value f_debugger_attached(vm::EfunArgs&) {
  return static_cast<LPC_INT>(lpc_debugger_attached());
}
#endif

#ifdef F_DEBUG_BREAK
void f_debug_break(vm::EfunArgs&) { lpc_debugger_break(); }
#endif

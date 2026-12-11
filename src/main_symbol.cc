#include "base/std.h"

#include <cstdlib>
#include <cstdio>
#include <event2/event.h>
#include <exception>
#include <iostream>
#include <unistd.h>

#include "mainlib.h"

#include "compiler/internal/lexer_utils.h"

#include "vm/vm.h"
#include "symbol.h"

int main(int argc, char** argv) {
  if (argc != 3) {
    std::cerr << "Usage: symbol <config> lpc_file" << std::endl;
    return 1;
  }

  try {
    symbol_enable(1);

    // Initialize libevent, This should be done before executing LPC.
    auto config = get_argument(0, argc, argv);
    auto* base = init_main(config);

    // Tell the mudlib it is being booted by a driver tool rather than a live
    // driver. The comment above the __LPCSHELL__ predefine in
    // main_lpcshell.cc explains why this has to be a predefine registered
    // before vm_start().
    add_predefine("__DRIVER_TOOL__", -1, "1");

    vm_start();

    current_object = master_ob;
    auto file = get_argument(1, argc, argv);
    struct object_t* obj = nullptr;

    error_context_t econ{};
    save_context(&econ);
    try {
      obj = find_object(file.c_str());
    } catch (...) {
      restore_context(&econ);
    }
    pop_context(&econ);

    if (obj == nullptr || obj->prog == nullptr) {
      fprintf(stderr, "Fail to load object %s. \n", file.c_str());
      return 1;
    }

    clear_state();

    return 0;
  } catch (const std::exception& e) {
    std::cerr << "symbol: fatal: " << e.what() << std::endl;
    return 1;
  } catch (...) {
    std::cerr << "symbol: fatal error" << std::endl;
    return 1;
  }
}

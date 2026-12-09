#include "base/package_api.h"

int get_config_item(svalue_t* res, svalue_t* arg) {
  /* an LPC int: as an int, 0x100000000 would read config item 0 */
  LPC_INT const num = arg->u.number;

  if (num < 0 || num > RC_LAST_CONFIG_INT) {
    return 0;
  }
  if (num == __RC_DEBUGGER_PASSWORD__) {
    return 0;
  }
  if (num >= RC_BASE_CONFIG_INT) {
    res->type = T_NUMBER;
    res->u.number = config_int[num - RC_BASE_CONFIG_INT];
  } else {
    if (!config_str[num]) {  // obsolete value, less muds break if we don't
                             // renumber!
      return 0;
    }
    res->type = T_STRING;
    res->subtype = STRING_CONSTANT;
    res->u.string = config_str[num];
  }
  return 1;
}

#ifdef F_GET_CONFIG
vm::Value f_get_config(vm::EfunArgs& f, LPC_INT item) {
  /* get_config_item() reads the item number from its slot and overwrites
   * the slot with the result */
  if (!get_config_item(f[0].sv(), f[0].sv())) {
    error("Bad argument to get_config()\n");
  }
  return f.take(0);
}
#endif

#ifdef F_SET_CONFIG
void f_set_config(vm::EfunArgs&, LPC_INT num, vm::Arg value) {
  if (num < 0 || num > RC_LAST_CONFIG_INT) {
    error("Bad 1st argument to set_config()\n");
  }
  if (num == __RC_DEBUGGER_PORT__ || num == __RC_DEBUGGER_EVAL__) {
    error("Cannot modify debugger configuration via set_config().\n");
  }
  if (num < RC_BASE_CONFIG_INT) {
    error("Can not set string config through set_config() yet.\n");
  }

  if (!value.is(T_NUMBER)) {
    error("Bad 2nd argument to set_config()\n");
  }

  CONFIG_INT(num) = value.number();
}
#endif

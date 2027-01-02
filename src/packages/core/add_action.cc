#include "base/package_api.h"

#include <string>

#include "packages/core/add_action.h"

#ifndef NO_ADD_ACTION

#define MAX_VERB_BUFF 100

object_t** hashed_living = nullptr;

static int num_living_names;
static int num_searches = 1;
static int search_length = 1;

namespace {

struct ActiveCommandFrame {
  ActiveCommandFrame* prev = nullptr;
  object_t* cmd_giver = nullptr;
  const char* verb = nullptr;
  bool in_action = false;
  int illegal_action = 0;
  std::string illegal_obname;
};

ActiveCommandFrame* g_active_cmd_top = nullptr;

struct ActiveCommandFrameScope {
  ActiveCommandFrame frame;
  explicit ActiveCommandFrameScope(object_t* cg) {
    frame.prev = g_active_cmd_top;
    frame.cmd_giver = cg;
    g_active_cmd_top = &frame;
  }
  ~ActiveCommandFrameScope() noexcept { g_active_cmd_top = frame.prev; }
  ActiveCommandFrameScope(const ActiveCommandFrameScope&) = delete;
  ActiveCommandFrameScope& operator=(const ActiveCommandFrameScope&) = delete;
};

}  // namespace

void init_living() {
  // make sure size is power of 2.
  {
    auto new_size = 1;
    for (; new_size < CONFIG_INT(__LIVING_HASH_TABLE_SIZE__); new_size <<= 1) {
    }
    CONFIG_INT(__LIVING_HASH_TABLE_SIZE__) = new_size;
  }

  hashed_living = reinterpret_cast<object_t**>(DCALLOC(CONFIG_INT(__LIVING_HASH_TABLE_SIZE__),
                                                       sizeof(object_t*), TAG_PERMANENT,
                                                       __CURRENT_FILE_LINE__));
}

static void notify_no_command() {
  if (!command_giver || !command_giver->interactive) {
    return;
  }
  interactive_t* const ip = command_giver->interactive;
  if (ip->iflags & NOTIFY_FAIL_FUNC) {
    // Detach BEFORE invoking LPC so nested notify_fail(), clear_notify(),
    // or disconnect/destruct cannot double-free p.f or clobber a replacement.
    vm::Value fn = vm::Value::refed(ip->default_err_message.f);
    ip->iflags &= ~NOTIFY_FAIL_FUNC;
    ip->default_err_message.s = nullptr;

    save_command_giver(command_giver);
    vm::CallResult v = fn.is(T_FUNCTION) ? vm::Call().call(fn->u.fp)
                                         : vm::CallResult(vm::CallResult::kNotFound);
    restore_command_giver();

    if (v.is(T_STRING) && command_giver && !(command_giver->flags & O_DESTRUCTED) &&
        command_giver->interactive) {
      tell_object(command_giver, v->u.string, SVALUE_STRLEN(v.get()));
    }
    return;
  }

  if (ip->default_err_message.s) {
    const char* raw = ip->default_err_message.s;
    ip->default_err_message.s = nullptr;
    vm::Value msg = vm::Value::str_shared(raw);
    free_string(raw);
    if (command_giver && !(command_giver->flags & O_DESTRUCTED)) {
      tell_object(command_giver, msg->u.string, SHARED_STRLEN(msg->u.string));
    }
    return;
  }

  auto* dfm = CONFIG_STR(__DEFAULT_FAIL_MESSAGE__);
  tell_object(command_giver, dfm, strlen(dfm));
}

void clear_notify(object_t* ob) {
  interactive_t* ip = ob->interactive;

  if (ip->iflags & NOTIFY_FAIL_FUNC) {
    funptr_t* fp = ip->default_err_message.f;
    ip->iflags &= ~NOTIFY_FAIL_FUNC;
    ip->default_err_message.s = nullptr;
    if (fp) {
      free_funp(fp);
    }
  } else if (ip->default_err_message.s) {
    const char* s = ip->default_err_message.s;
    ip->default_err_message.s = nullptr;
    free_string(s);
  }
}

static int hash_living_name(const char* str) {
  return std::hash<std::string_view>{}(std::string_view(str)) &
         (CONFIG_INT(__LIVING_HASH_TABLE_SIZE__) - 1);
}

object_t* find_living_object(const char* str, int user) {
  object_t **obp, *tmp;
  object_t** hl;

  if (!str) {
    return nullptr;
  }
  num_searches++;
  hl = &hashed_living[hash_living_name(str)];
  for (obp = hl; *obp; obp = &(*obp)->next_hashed_living) {
    search_length++;
#ifdef F_SET_HIDE
    if ((*obp)->flags & O_HIDDEN) {
      if (!valid_hide(current_object)) {
        continue;
      }
    }
#endif
    if (user && !((*obp)->flags & O_ONCE_INTERACTIVE)) {
      continue;
    }
    if (!((*obp)->flags & O_ENABLE_COMMANDS)) {
      continue;
    }
    if (strcmp((*obp)->living_name, str) == 0) {
      break;
    }
  }
  if (*obp == nullptr) {
    return nullptr;
  }
  /* Move the found ob first. */
  if (obp == hl) {
    return *obp;
  }
  tmp = *obp;
  *obp = tmp->next_hashed_living;
  tmp->next_hashed_living = *hl;
  *hl = tmp;
  return tmp;
}

void remove_living_name(object_t* ob) {
  object_t** hl;

  ob->flags &= ~O_ENABLE_COMMANDS;
  if (!ob->living_name) {
    return;
  }

  num_living_names--;
  DEBUG_CHECK(!ob->living_name, "remove_living_name: no living name set.\n");
  hl = &hashed_living[hash_living_name(ob->living_name)];
  while (*hl) {
    if (*hl == ob) {
      break;
    }
    hl = &(*hl)->next_hashed_living;
  }
  DEBUG_CHECK1(*hl == nullptr, "remove_living_name: Object named %s no in hash list.\n",
               ob->living_name);
  *hl = ob->next_hashed_living;
  free_string(ob->living_name);
  ob->next_hashed_living = nullptr;
  ob->living_name = nullptr;
}

static void set_living_name(object_t* ob, const char* str) {
  int const flags = ob->flags & O_ENABLE_COMMANDS;
  object_t** hl;

  if (ob->flags & O_DESTRUCTED) {
    return;
  }
  remove_living_name(ob);
  num_living_names++;
  hl = &hashed_living[hash_living_name(str)];
  ob->next_hashed_living = *hl;
  *hl = ob;
  ob->living_name = make_shared_string(str);
  ob->flags |= flags;
}

void stat_living_objects(outbuffer_t* out) {
  outbuf_add(out, "Hash table of living objects:\n");
  outbuf_add(out, "-----------------------------\n");
  outbuf_addv(out, "%d living named objects, average search length: %4.2f\n\n", num_living_names,
              static_cast<double>(search_length) / num_searches);
}

void setup_new_commands(object_t* dest, object_t* item) {
  object_t *next_ob, *ob;

  /*
   * Setup the new commands. The order is very important, as commands in
   * the room should override commands defined by the room. Beware that
   * init() in the room may have moved 'item' !
   *
   * The call of init() should really be done by the object itself (except in
   * the -o mode). It might be too slow, though :-(
   */
  /* After any APPLY_INIT, abort if `item` is no longer in `dest` (init may
   * move_object it). Named to make the subject object obvious to readers and
   * to Coverity's COPY_PASTE check (which mistook item->super for ob->super). */
  auto item_still_in_dest = [&]() -> bool { return item->super == dest; };

  if (item->flags & O_ENABLE_COMMANDS) {
    save_command_giver(item);
    vm::Call().apply(APPLY_INIT, dest, ORIGIN_DRIVER);
    restore_command_giver();
    if (!item_still_in_dest()) {
      return;
    }
  }
  /*
   * Run init of the item once for every present user, and for the
   * environment (which can be a user).
   */
  for (ob = dest->contains; ob; ob = next_ob) {
    next_ob = ob->next_inv;
    if (ob == item) {
      continue;
    }
    if (ob->flags & O_DESTRUCTED) {
      error("An object was destructed at call of " APPLY_INIT "()\n");
    }
    if (dest != ob->super) {
      error("An object was moved at call of " APPLY_INIT "()\n");
    }
    if (ob->flags & O_ENABLE_COMMANDS) {
      save_command_giver(ob);
      vm::Call().apply(APPLY_INIT, item, ORIGIN_DRIVER);
      restore_command_giver();
      if (!item_still_in_dest()) {
        return;
      }
    }
    if (item->flags & O_DESTRUCTED) { /* marion */
      error("The object to be moved was destructed at call of " APPLY_INIT "()\n");
    }
    if (ob->flags & O_DESTRUCTED) { /* Alaron */
      error("An object was destructed at call of " APPLY_INIT "()\n");
    }
    if (item->flags & O_ENABLE_COMMANDS) {
      save_command_giver(item);
      vm::Call().apply(APPLY_INIT, ob, ORIGIN_DRIVER);
      restore_command_giver();
      if (!item_still_in_dest()) {
        return;
      }
    }
  }
  if (dest->flags & O_DESTRUCTED) { /* marion */
    error("The destination to move to was destructed at call of " APPLY_INIT "()\n");
  }
  if (item->flags & O_DESTRUCTED) { /* Alaron */
    error("The object to be moved was destructed at call of " APPLY_INIT "()\n");
  }
  if (dest->flags & O_ENABLE_COMMANDS) {
    save_command_giver(dest);
    vm::Call().apply(APPLY_INIT, item, ORIGIN_DRIVER);
    restore_command_giver();
  }
}

/*
 * If enable == 1, this enables current object to use commands normally only
 * accessible by interactive users. if toggle_action == 1, it will also setup
 * actions by calling init() on this_object's environment, sibling then
 *inventory.
 *
 * Otherwise if enable == 0, it will disable commands, clear all actions,
 * make living() return false.
 */
static void enable_commands(int enable, int toggle_action) {
#ifndef NO_ENVIRONMENT

#endif

  if (current_object->flags & O_DESTRUCTED) {
    return;
  }

  if (enable) {
    debug(add_action, "Enable commands: %s (ref %d)\n", current_object->obname,
          current_object->ref);

    current_object->flags |= O_ENABLE_COMMANDS;
    set_command_giver(current_object);
    if (toggle_action || CONFIG_INT(__RC_ENABLE_COMMANDS_CALL_INIT__) != 0) {
      // NOTE: gotcha for re-enabling commands after disabling commands.
      //
      // Imagine in room A, player B, has a item C.
      // If B moved into A, then get item C. The order should have been [A, C]
      // If B get C first, then moved into A, the order would have been [C, A].
      // So, we don't know the "exact" order of init we should call.
      // here we just simply stick to one order, room first, item second.
      if (current_object->super) {
        setup_new_commands(current_object->super, current_object);
      }
      for (object_t* pp = current_object->contains; pp; pp = pp->next_inv) {
        setup_new_commands(current_object, pp);
      }
    }
  } else {
    debug(add_action, "Disable commands: %s (ref %d)\n", current_object->obname,
          current_object->ref);
#ifndef NO_ENVIRONMENT
    debug(add_action, "Clearing all actions: %s\n", current_object->obname);
    /* Remove all sentences defined for the object */
    if (current_object->super) {
      remove_sent(current_object->super, current_object);
      for (object_t* pp = current_object->super->contains; pp; pp = pp->next_inv) {
        remove_sent(pp, current_object);
      }
    }
    for (object_t* pp = current_object->contains; pp; pp = pp->next_inv) {
      remove_sent(pp, current_object);
    }
#endif
    current_object->flags &= ~O_ENABLE_COMMANDS;
    if (current_object == command_giver) {
      set_command_giver(nullptr);
    }
  }
}

/*
 * Find the sentence for a command from the user.
 * Return success status.
 */

static int user_parser(char* buff) {
  char verb_buff[MAX_VERB_BUFF];
  sentence_t* s;
  char* p;
  int length;
  const char* user_verb = nullptr;
  int where;

  debug(add_action, "cmd [/%s]: '%s'\n", command_giver->obname, buff);

  /* strip trailing spaces. */
  for (p = buff + strlen(buff) - 1; p >= buff; p--) {
    if (*p != ' ') {
      break;
    }
    *p = '\0';
  }
  if (buff[0] == '\0') {
    return 0;
  }
  length = p - buff + 1;
  p = strchr(buff, ' ');
  if (p == nullptr) {
    user_verb = findstring(buff);
  } else {
    *p = '\0';
    user_verb = findstring(buff);
    *p = ' ';
    length = p - buff;
  }
  if (!user_verb) {
    /* either an xverb or a verb without a specific add_action */
    user_verb = buff;
  }
  /*
   * copy user_verb into a stack buffer to be pointed to by the active frame.
   */
  u8_strncpy(reinterpret_cast<uint8_t*>(verb_buff), reinterpret_cast<const uint8_t*>(user_verb),
             sizeof(verb_buff) - 1);
  verb_buff[sizeof(verb_buff) - 1] = '\0';

  if (p) {
    int pos;

    pos = p - buff;
    if (pos < MAX_VERB_BUFF) {
      verb_buff[pos] = '\0';
    }
  }

  vm::Value verb_guard;
  ActiveCommandFrameScope cmd_scope(command_giver);
  for (s = command_giver->sent; s; s = s->next) {
    /* Verbs are shared strings, so their length is counted: no scan, and no
     * cap (add_action() accepts a verb of any length; MAX_VERB_BUFF only
     * bounds the copy of the user's verb). */
    int const verb_len = static_cast<int>(SHARED_STRLEN(s->verb));
    if (s->flags & (V_NOSPACE | V_SHORT)) {
      if (strncmp(buff, s->verb, static_cast<size_t>(verb_len)) != 0) {
        continue;
      }
    } else {
      /* note: if was add_action(blah, "") then accept it */
      if (s->verb[0] && (user_verb != s->verb)) {
        continue;
      }
    }
    /*
     * Now we have found a special sentence !
     */

    if (!(s->flags & V_FUNCTION))
      debug(add_action, "Local command %s on /%s\n", s->function.s, s->ob->obname);

    if (s->flags & V_NOSPACE) {
      int const l2 = static_cast<int>(strnlen(verb_buff, sizeof(verb_buff)));

      if (verb_len < l2) {
        cmd_scope.frame.verb = verb_buff + verb_len;
      } else {
        cmd_scope.frame.verb = "";
      }
    } else {
      if (!s->verb[0] || (s->flags & V_SHORT)) {
        cmd_scope.frame.verb = verb_buff;
      } else {
        cmd_scope.frame.verb = s->verb;
      }
    }
    /*
     * If the function is static and not defined by current object, then
     * it will fail. If this is called directly from user input, then
     * the origin is the driver and it will be allowed.
     */
    where = (current_object ? ORIGIN_EFUN : ORIGIN_DRIVER);

    /*
     * Remember the action object before invoking LPC: `s` (and `s->ob`) may
     * be freed/destructed before the callback returns.
     */
    object_t* const action_ob = s->ob;
    vm::Value action_ob_guard = vm::Value::addref(action_ob);
    verb_guard = (s->verb && s->verb[0]) ? vm::Value::str_shared(s->verb) : vm::Value();

    if (!(s->flags & V_FUNCTION) && s->function.s[0] == APPLY___INIT_SPECIAL_CHAR) {
      error("Illegal function name.\n");
    }

    cmd_scope.frame.illegal_action = 0;
    cmd_scope.frame.illegal_obname.clear();
    cmd_scope.frame.in_action = true;

    save_command_giver(command_giver);
    vm::Call call;
    if (s->flags & V_NOSPACE) {
      call.push(vm::Value::str_copy(&buff[verb_len]));
    } else if (buff[length] == ' ') {
      call.push(vm::Value::str_copy(&buff[length + 1]));
    } else {
      call.push(vm::Value::undefined());
    }
    vm::CallResult ret(vm::CallResult::kNotFound);
    if (s->flags & V_FUNCTION) {
      ret = call.call(s->function.f);
    } else if (action_ob) {
      ret = call.apply(s->function.s, action_ob, where);
    }
    /* s may be dangling at this point */

    cmd_scope.frame.in_action = false;
    cmd_scope.frame.verb = nullptr;
    restore_command_giver();

    /* was this the right verb? */
    if (!ret) {
      /* is it still around?  Otherwise, ignore this ...
         it moved somewhere or dested itself */
      if (!cmd_scope.frame.illegal_action && command_giver && s == command_giver->sent) {
        char buf[256];
        // s->verb is an arbitrary-length shared string; bound the format so a
        // long verb cannot overflow buf (the result is only shown via error).
        if (s->flags & V_FUNCTION) {
          snprintf(buf, sizeof(buf), "Verb '%s' bound to uncallable function pointer.\n", s->verb);
          error("%s", buf);
        } else {
          snprintf(buf, sizeof(buf), "Function for verb '%s' not found.\n", s->verb);
          error("%s", buf);
        }
      }
    }

    /* An async verb function hands back a promise the instant its body parks,
     * before it has decided whether it wants this command. The test below
     * treats any non-zero, non-number return as "handled", so a promise used
     * to consume the command: the verb's real answer was discarded, the
     * remaining sentences on the verb were never tried, and
     * notify_no_command() never fired.
     *
     * A verb that has not answered has not claimed the command, so this is
     * NOT handled -- the same rule check_valid_path() applies to an async
     * valid_read(). The compile-time refusal of `async` on applies cannot
     * reach here: verb names are arbitrary runtime strings, and
     * add_action((: f :), "verb") has no name at all. */
    if (ret.is(T_PROMISE)) {
      /* verb_buff, not s->verb: the sentence may be dangling here (the
       * comment above the not-found check says so), and this branch has no
       * `s == command_giver->sent` guard to lean on. */
      debug_message(
          "Verb '%s' returned a promise: a verb function cannot be async -- the driver needs "
          "its answer now. Treating the command as unhandled.\n",
          verb_buff);
      ret = vm::CallResult(vm::CallResult::kNotFound);
    }
    if (ret && (ret->type != T_NUMBER || ret->u.number != 0)) {
#ifdef PACKAGE_MUDLIB_STATS
      if (command_giver && command_giver->interactive && action_ob &&
          !(action_ob->flags & O_DESTRUCTED)
#ifndef NO_WIZARDS
          && !(command_giver->flags & O_IS_WIZARD)
#endif
      ) {
        add_moves(&action_ob->stats, 1);
      }
#endif
      return 1;
    }
    if (cmd_scope.frame.illegal_action) {
      switch (cmd_scope.frame.illegal_action) {
        case 1:
          error(
              "Illegal to call remove_action() [caller was /%s] from a verb "
              "returning zero.\n",
              cmd_scope.frame.illegal_obname.c_str());
          break;
        case 2:
          error(
              "Illegal to move or destruct an object (/%s) defining actions "
              "from a verb function(%s) in object(/%s) which returns zero.\n",
              cmd_scope.frame.illegal_obname.c_str(), verb_buff,
              (action_ob && action_ob->obname) ? action_ob->obname : "<none>");
          break;
      }
    }
    if (!command_giver || (command_giver->flags & O_DESTRUCTED)) {
      break;
    }
  }
  notify_no_command();

  return 0;
}

void safe_parse_command(char* str, object_t* ob) {
  error_context_t econ;
  save_context(&econ);

  try {
    parse_command(str, ob);
  } catch (const char*) {
    restore_context(&econ);
  }
  pop_context(&econ);
}

/*
 * Take a user command and parse it.
 * The command can also come from a NPC.
 * Beware that 'str' can be modified and extended !
 */
int parse_command(char* str, object_t* ob) {
  int res;

  /* disallow users to issue commands containing ansi escape codes */
  if (CONFIG_INT(__RC_NO_ANSI__) && !CONFIG_INT(__RC_STRIP_BEFORE_PROCESS_INPUT__)) {
    char* c;

    for (c = str; *c; c++) {
      if (*c == 27) {
        *c = ' '; /* replace ESC with ' ' */
      }
    }
  }

  save_command_giver(ob);
  res = user_parser(str);
  restore_command_giver();

  return res;
}

/*
 * Associate a command with function in this object.
 *
 * The optinal third argument is a flag that will state that the verb should
 * only match against leading characters.
 *
 * The object must be near the command giver, so that we ensure that the
 * sentence is removed when the command giver leaves.
 *
 * If the call is from a shadow, make it look like it is really from
 * the shadowed object.
 */
static void add_action(svalue_t* str, const char* cmd, int flag) {
  sentence_t* p;
  object_t* ob;

  if (current_object->flags & O_DESTRUCTED) {
    return;
  }
  ob = current_object;
#ifndef NO_SHADOWS
  while (ob->shadowing) {
    ob = ob->shadowing;
  }
  /* don't allow add_actions of a static function from a shadowing object */
  if ((ob != current_object) && str->type == T_STRING && is_static(str->u.string, ob)) {
    return;
  }
#endif
  if (command_giver == nullptr || (command_giver->flags & O_DESTRUCTED)) {
    return;
  }
  if (ob != command_giver
#ifndef NO_ENVIRONMENT
      && ob->super != command_giver && ob->super != command_giver->super &&
      ob != command_giver->super
#endif
  ) {
    return;
  } /* No need for an error, they know what they
     * did wrong. */
  p = alloc_sentence();
  if (str->type == T_STRING) {
    debug(add_action, "--Add action '%s' (ob: %s func: '%s')\n", cmd, ob->obname, str->u.string);
    p->function.s = make_shared_string(str->u.string);
    p->flags = flag;
  } else {
    debug(add_action, "--Add action '%s' (ob: %s func: <function>)\n", cmd, ob->obname);

    p->function.f = str->u.fp;
    str->u.fp->hdr.ref++;
    p->flags = flag | V_FUNCTION;
  }
  p->ob = ob;
  p->verb = make_shared_string(cmd);
  /* This is ok; adding to the top of the list doesn't harm anything */
  p->next = command_giver->sent;
  command_giver->sent = p;
}

/*
 * Remove sentence with specified verb and action.  Return 1
 * if success.  If command_giver, remove his action, otherwise
 * remove current_object's action.
 */
static int remove_action(svalue_t* act, const char* verb) {
  object_t* ob;
  sentence_t** s;

  if (command_giver) {
    ob = command_giver;
  } else {
    ob = current_object;
  }

  if (ob) {
    for (s = &ob->sent; *s; s = &((*s)->next)) {
      sentence_t* tmp = *s;
      int match;

      if (tmp->ob != current_object || strcmp(tmp->verb, verb)) {
        continue;
      }
      if (act->type == T_STRING) {
        match = !(tmp->flags & V_FUNCTION) && !strcmp(tmp->function.s, act->u.string);
      } else {
        /* actions added as function pointers match by identity (issue #992) */
        match = (tmp->flags & V_FUNCTION) && tmp->function.f == act->u.fp;
      }
      if (match) {
        *s = tmp->next;
        free_sentence(tmp);
        for (ActiveCommandFrame* f = g_active_cmd_top; f; f = f->prev) {
          if (f->cmd_giver == ob && f->in_action) {
            f->illegal_action = 1;
            f->illegal_obname = current_object ? current_object->obname : "<none>";
          }
        }
        return 1;
      }
    }
  }
  return 0;
}

/*
 * Remove all commands (sentences) defined by object 'ob' in object
 * 'user'
 */
#ifndef NO_ENVIRONMENT
void remove_sent(object_t* ob, object_t* user) {
  sentence_t** s;

  /* Gate on the list, not on O_ENABLE_COMMANDS: sentences can outlive the
   * flag (disable_commands does not clear user->sent, and command() makes
   * any object a command giver), and skipping them here left sentences
   * whose s->ob dangled after the defining object was destructed. */
  if (!user->sent) {
    return;
  }

  for (s = &user->sent; *s;) {
    sentence_t* tmp;

    if ((*s)->ob == ob) {
#ifdef DEBUG
      if (!((*s)->flags & V_FUNCTION)) {
        debug(add_action, "--Unlinking sentence %s (user: %s ob: %s)\n", (*s)->function.s,
              user->obname, ob->obname);
      }
#endif

      tmp = *s;
      *s = tmp->next;
      free_sentence(tmp);
      for (ActiveCommandFrame* f = g_active_cmd_top; f; f = f->prev) {
        if (f->cmd_giver == user && f->in_action) {
          f->illegal_action = 2;
          f->illegal_obname = ob ? ob->obname : "<none>";
        }
      }
    } else {
      s = &((*s)->next);
    }
  }
}
#endif

#ifdef F_ADD_ACTION
void f_add_action(vm::EfunArgs&, vm::Arg fun, vm::Arg verb, std::optional<LPC_INT> flag_arg) {
  LPC_INT const flag = flag_arg.value_or(0);

  if (verb.is(T_ARRAY)) {
    array_t* verbs = verb.array();
    int i, n = verbs->size;
    svalue_t* sv = verbs->item;

    for (i = 0; i < n; i++) {
      if (sv[i].type == T_STRING) {
        add_action(fun.sv(), sv[i].u.string, flag & 3);
      }
    }
  } else {
    add_action(fun.sv(), verb.string().c_str(), flag & 3);
  }
}
#endif

#ifdef F_COMMAND
/*
 * Execute a command for an object. Copy the command into a
 * new buffer, because 'parse_command()' can modify the command.
 * If the object is not current object, static functions will not
 * be executed. This will prevent forcing users to do illegal things.
 *
 * Return cost of the command executed if success (> 0).
 * When failure, return 0.
 */
vm::Value f_command(vm::EfunArgs&, vm::StringArg cmd) {
  LPC_INT rc = 0;

  if (current_object && !(current_object->flags & O_DESTRUCTED)) {
    char buff[1000];
    LPC_INT const save_eval_cost = get_eval();

    if (cmd.size() > sizeof(buff) - 1) {
      error("Too long command.\n");
    }

    memcpy(buff, cmd.c_str(), cmd.size());
    buff[cmd.size()] = '\0';

    if (parse_command(buff, current_object)) {
      rc = save_eval_cost - get_eval();
      // return at least 1 eval cost on success.
      if (rc <= 0) {
        rc = 1;
      }
    }
  }

  return rc;
}
#endif

#ifdef F_COMMANDS
vm::Value f_commands(vm::EfunArgs&) { return vm::Value::refed(commands(current_object)); }
#endif

#ifdef F_DISABLE_COMMANDS
void f_disable_commands(vm::EfunArgs&) { enable_commands(0, 0); }
#endif

#ifdef F_ENABLE_COMMANDS
void f_enable_commands(vm::EfunArgs&, LPC_INT setup_actions) { enable_commands(1, setup_actions); }
#endif

#ifdef F_FIND_LIVING
vm::Value f_find_living(vm::EfunArgs&, vm::StringArg name) {
  object_t* ob = find_living_object(name.c_str(), 0);
  /* safe b/c destructed objects have had their living names removed */
  if (ob) {
    return vm::Value::object(ob);
  }
  return 0;
}
#endif

#ifdef F_FIND_PLAYER
vm::Value f_find_player(vm::EfunArgs&, vm::StringArg name) {
  object_t* ob = find_living_object(name.c_str(), 1);
  /* safe b/c destructed objects have had their living names removed */
  if (ob) {
    return vm::Value::object(ob);
  }
  return 0;
}
#endif

#ifdef F_LIVING
vm::Value f_living(vm::EfunArgs&, object_t* ob) { return (ob->flags & O_ENABLE_COMMANDS) ? 1 : 0; }
#endif

#ifdef F_LIVINGS
vm::Value f_livings(vm::EfunArgs&) { return vm::Value::refed(livings()); }
#endif

#ifdef F_NOTIFY_FAIL
void f_notify_fail(vm::EfunArgs&, vm::Arg message) {
  if (command_giver && command_giver->interactive) {
    clear_notify(command_giver);
    if (message.is(T_STRING)) {
      command_giver->interactive->default_err_message.s =
          make_shared_string(message.string().c_str());
    } else {
      funptr_t* fp = message.funptr();
      command_giver->interactive->iflags |= NOTIFY_FAIL_FUNC;
      command_giver->interactive->default_err_message.f = fp;
      fp->hdr.ref++;
    }
  }
}
#endif

#ifdef F_QUERY_VERB
vm::Value f_query_verb(vm::EfunArgs&) {
  if (!g_active_cmd_top || !g_active_cmd_top->verb) {
    return 0;
  }
  /* verb need not be a shared string: share a copy */
  return vm::Value::str_make_shared(g_active_cmd_top->verb);
}
#endif

#ifdef F_REMOVE_ACTION
vm::Value f_remove_action(vm::EfunArgs&, vm::Arg action, vm::StringArg verb) {
  return remove_action(action.sv(), verb.c_str());
}
#endif

#ifdef F_SET_LIVING_NAME
void f_set_living_name(vm::EfunArgs&, vm::StringArg name) {
  set_living_name(current_object, name.c_str());
}
#endif

#endif /* ! NO_ADD_ACTION */

#include "base/package_api.h"

#include "packages/core/call_out.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <functional>
#include <unordered_map>
#include <vector>

#include "packages/core/sprintf.h"

#define DBG_CALLOUT(...) debug(call_out, __VA_ARGS__)

/*
 * This file implements delayed calls of functions.
 */

// main callout map, for fastest reference
using CalloutHandleMapType = std::unordered_map<LPC_INT, pending_call_t*>;
static CalloutHandleMapType g_callout_handle_map;

// Key is the pointer to the object, this provides an fast way for
// remove_call_out() with object only, this map may contains invalidated
// references and only get pruned during reclaim_callouts();
using CalloutObjectMapType = std::unordered_multimap<object_t*, LPC_INT>;
static CalloutObjectMapType g_callout_object_handle_map;

// Callouts currently executing their LPC callback: erased from
// g_callout_handle_map on fire, tracked here for check_memory() until freed.
static std::vector<pending_call_t*> g_running_call_outs;

int g_callout_test_fail_after_maps = 0;

int call_out_test_object_map_entries(object_t* ob) {
  return static_cast<int>(g_callout_object_handle_map.count(ob));
}

static object_t* callout_owner(const pending_call_t* cop) {
  switch (cop->kind) {
    case CallOutKind::Funptr:
      return cop->function.f ? cop->function.f->hdr.owner : nullptr;
    case CallOutKind::StringApply:
    case CallOutKind::TimerPromise:
      return cop->ob;
  }
  return nullptr;
}

// TODO: It maybe possible to change to a per-object counter.

// this counter starts with 1 because common wrong usage by passing a 0
// (Uninitialized string) to remove_call_out, this allows us to quickly filter
// that wrong call.
static uint64_t unique = 1;

static void free_call(pending_call_t* /*cop*/);
static void free_called_call(pending_call_t* /*cop*/);
void remove_all_call_out(object_t* /*obj*/);

namespace {
// NOTE: For call_out(0) prevention.
// This is the last gametick when a new call_out(0) is scheduled.
int new_call_out_zero_last_gametick = 0;
// Total number of call_out(0) that was scheduled on this gametick.
int new_call_out_zero_scheduled_on_this_gametick = 0;
}  // namespace

/*
 * Free a call out structure.
 */
/* Settle an awaited call_out's promise, if anything is waiting on it. A
 * still-pending promise at teardown means the call_out never ran (removed,
 * object destructed, shutdown): reject it so awaiters don't hang forever. */
static void settle_call_out_promise(pending_call_t* cop, svalue_t* value, int rejected) {
  if (!cop->promise) {
    return;
  }
  promise_t* p = cop->promise;
  cop->promise = nullptr;
  /* An outside claim: refused if the mudlib already resolved p (with a
   * promise it is now adopting, say) -- see promise_fate_committed(). */
  if (!promise_fate_committed(p)) {
    if (value) {
      if (rejected) {
        promise_claim_settle(p, value, 1);
      } else {
        /* NOT raw promise_settle(): go through the resolve path so a
         * promise value flattens and self-resolution is refused,
         * preserving "a fulfilled result is never T_PROMISE". With
         * await_callout() gone this is defensive -- the only entries that
         * carry a promise today are timer-only ones, whose value is always
         * the number 0 -- but any future form that fulfils with a
         * callback's return value (which may be a promise, possibly this
         * very one: that was an unreclaimable cycle) needs exactly this. */
        promise_claim_resolve(p, value);
      }
    } else {
      svalue_t err;
      err.type = T_STRING;
      err.subtype = STRING_CONSTANT;
      err.u.string = "*call_out was removed before it ran";
      promise_claim_settle(p, &err, 1);
    }
  }
  free_promise(p);
}

static void free_called_call(pending_call_t* cop) {
  DEBUG_CHECK(cop->state == CallOutState::Freed,
              "free_called_call: double free of call_out\n");
  settle_call_out_promise(cop, nullptr, 1);
  switch (cop->kind) {
    case CallOutKind::StringApply:
      if (cop->function.s) {
        free_string(cop->function.s);
        cop->function.s = nullptr;
      }
      if (cop->ob) {
        free_object(&cop->ob, "free_call");
      }
      break;
    case CallOutKind::TimerPromise:
      cop->function.s = nullptr;
      if (cop->ob) {
        free_object(&cop->ob, "free_call");
      }
      break;
    case CallOutKind::Funptr:
      if (cop->function.f) {
        free_funp(cop->function.f);
        cop->function.f = nullptr;
      }
      cop->ob = nullptr;
      break;
  }
  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    if (cop->command_giver) {
      free_object(&cop->command_giver, "free_call");
      cop->command_giver = nullptr;
    }
  }
  if (cop->tick_event != nullptr) {
    cop->tick_event->valid = false;  // Will be freed by tick loop itself.
    cop->tick_event = nullptr;
  }
  cop->state = CallOutState::Freed;
  FREE(cop);
}

static void free_call(pending_call_t* cop) {
  if (cop->vs) {
    free_array(cop->vs);
  }
  free_called_call(cop);
}

/*
 * Setup a new call out.
 */
LPC_INT new_call_out(object_t* ob, svalue_t* fun, std::chrono::milliseconds delay_msecs,
                     int num_args, svalue_t* arg, bool walltime) {
  DBG_CALLOUT("new_call_out: /%s delay msecs %" PRId64 "\n", ob->obname, delay_msecs.count());

  // call_out(0) loop prevention. This is based on the fact that new call_out(0)
  // will be executed on the same gametick, and when the total exceed the limit
  // new_call_out will error(), thus breaking the loop.
  if (delay_msecs.count() == 0) {
    if (g_current_gametick != new_call_out_zero_last_gametick) {
      // First time call_out(0) on this tick.
      new_call_out_zero_last_gametick = g_current_gametick;
      new_call_out_zero_scheduled_on_this_gametick = 1;
    } else {
      new_call_out_zero_scheduled_on_this_gametick++;
      if (new_call_out_zero_scheduled_on_this_gametick >
          CONFIG_INT(__RC_CALL_OUT_ZERO_NEST_LEVEL__)) {
        error("Nesting call_out(0) level limit exceeded: %d. \n",
              CONFIG_INT(__RC_CALL_OUT_ZERO_NEST_LEVEL__));
      }
    }
  }

  /* Allocate argument storage BEFORE touching `cop` or claiming `arg` so an
   * over-cap max_array_size throws cleanly without leaving EfunArgs or maps
   * out of sync. Keep `args_arr` zeroed until all throwing steps succeed. */
  array_t* args_arr = (num_args > 0) ? allocate_empty_array(num_args) : nullptr;
  DEFER {
    if (args_arr) {
      free_array(args_arr);
    }
  };

  auto* cop = reinterpret_cast<pending_call_t*>(
      DCALLOC(1, sizeof(pending_call_t), TAG_CALL_OUT, "new_call_out"));
  cop->state = CallOutState::Allocating;
  bool committed = false;
  bool in_handle_map = false;
  bool in_object_map = false;
  object_t* object_map_key = nullptr;
  DEFER {
    if (!committed) {
      if (in_handle_map) {
        g_callout_handle_map.erase(cop->handle);
      }
      /* Must erase the object map too: handles wrap and reuse, and a stale
       * (owner, handle) pair would let remove_all_call_out / promise reject
       * on a later object walk the wrong pending_call_t. */
      if (in_object_map) {
        auto range = g_callout_object_handle_map.equal_range(object_map_key);
        for (auto it = range.first; it != range.second; ++it) {
          if (it->second == cop->handle) {
            g_callout_object_handle_map.erase(it);
            break;
          }
        }
      }
      free_call(cop);
    }
  };

  cop->is_walltime = walltime;
  auto delay_ticks = delay_msecs.count() == 0 ? 0 : time_to_next_gametick(delay_msecs);

  if (cop->is_walltime) {
    cop->target_time =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            (std::chrono::high_resolution_clock::now() + delay_msecs).time_since_epoch())
            .count();
  } else {
    cop->target_time = g_current_gametick + delay_ticks;
  }
  DBG_CALLOUT("  current: %" PRIu64 "\n", g_current_gametick);
  DBG_CALLOUT("  is_walltime: %d\n", cop->is_walltime ? 1 : 0);
  DBG_CALLOUT("  target_time: %" PRIu64 "\n", cop->target_time);

  if (fun->type == T_STRING) {
    DBG_CALLOUT("  function: %s\n", fun->u.string);
    cop->kind = CallOutKind::StringApply;
    cop->function.s = make_shared_string(fun->u.string);
    cop->ob = ob;
    add_ref(ob, "call_out");
  } else if (fun->type == T_FUNCTION) {
    DBG_CALLOUT("  function: <function>\n");
    cop->kind = CallOutKind::Funptr;
    cop->function.f = fun->u.fp;
    fun->u.fp->hdr.ref++;
    cop->ob = nullptr;
  } else {
    /* Timer-only (call_out(delay) with no callback, issue #1319): nothing
     * to call at fire time -- the entry exists to settle its promise. */
    DBG_CALLOUT("  function: <timer>\n");
    cop->kind = CallOutKind::TimerPromise;
    cop->function.s = nullptr;
    cop->ob = ob;
    add_ref(ob, "call_out");
  }

  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    cop->command_giver = command_giver; /* save current user context */
    if (command_giver) {
      add_ref(command_giver, "new_call_out"); /* Bump its ref */
    }
  }
  cop->vs = args_arr;
  args_arr = nullptr;

  do {
    cop->handle = g_current_gametick + (++unique);
    if (unique > 0xffffffff) {
      unique = 1;  // force wrapping around.
    }
  } while (cop->handle == 0 || g_callout_handle_map.count(cop->handle) > 0);
  DBG_CALLOUT("  handle: %" LPC_INT_FMTSTR_P "\n", cop->handle);

  g_callout_handle_map.insert(std::make_pair(cop->handle, cop));
  in_handle_map = true;
  object_map_key = callout_owner(cop);
  g_callout_object_handle_map.insert(std::make_pair(object_map_key, cop->handle));
  in_object_map = true;

  if (g_callout_test_fail_after_maps) {
    g_callout_test_fail_after_maps = 0;
    error("call_out: injected schedule failure\n");
  }

  auto callback = [=] { return call_out(cop); };
  if (walltime) {
    cop->tick_event = add_walltime_event(delay_msecs, TickEvent::callback_type(callback));
  } else {
    cop->tick_event = add_gametick_event(delay_ticks, TickEvent::callback_type(callback));
  }
  if (num_args > 0) {
    memcpy(cop->vs->item, arg, sizeof(svalue_t) * num_args);
  }
  cop->state = CallOutState::Scheduled;
  committed = true;
  return cop->handle;
}

/*
 * See if there are any call outs to be called. Set the 'command_giver'
 * if it is a living object. Check for shadowing objects, which may also
 * be living objects.
 */
void call_out(pending_call_t* cop) {
  DEBUG_CHECK(cop->state != CallOutState::Scheduled,
              "call_out: expected Scheduled state\n");
  current_interactive = nullptr;

  object_t *ob, *new_command_giver;
  ob = callout_owner(cop);

  DBG_CALLOUT("Executing callout: %s\n", ob ? ob->obname : "(null)");

  DBG_CALLOUT("  handle: %" LPC_INT_FMTSTR_P "\n", cop->handle);
  DBG_CALLOUT("  is_walltime: %i\n", cop->is_walltime ? 1 : 0);

  DBG_CALLOUT("  target_time: %" PRIu64 " vs current: %" PRIu64 "\n", cop->target_time,
              cop->is_walltime ? std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::high_resolution_clock::now().time_since_epoch())
                                     .count()
                               : g_current_gametick);

  // Remove self from callout map and track in g_running_call_outs for GC.
  {
    int const found = g_callout_handle_map.erase(cop->handle);
    DEBUG_CHECK(!found, "BUG: Rogue callout, not found in map.\n");
  }
  cop->state = CallOutState::Running;
  g_running_call_outs.push_back(cop);
  DEFER {
    auto it = std::find(g_running_call_outs.begin(), g_running_call_outs.end(), cop);
    if (it != g_running_call_outs.end()) {
      g_running_call_outs.erase(it);
    }
    free_call(cop);
  };

  if (!ob || (ob->flags & O_DESTRUCTED)) {
    DBG_CALLOUT("  ob destructed, ignored.\n");
    return;
  }

  // FIXME: Figure out why this is useful. Maybe a security thing.
  if (cop->kind == CallOutKind::StringApply && cop->function.s &&
      cop->function.s[0] == APPLY___INIT_SPECIAL_CHAR) {
    DBG_CALLOUT("  Trying to call illegal function, ignored.\n");
    return;
  }

#ifndef NO_SHADOWS
  if (ob) {
    while (ob->shadowing) {
      ob = ob->shadowing;
    }
  }
#endif
  new_command_giver = nullptr;
  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    if (cop->command_giver && !(cop->command_giver->flags & O_DESTRUCTED)) {
      new_command_giver = cop->command_giver;
    } else if (ob && (ob->flags & O_LISTENER)) {
      new_command_giver = ob;
    }
    if (new_command_giver) {
      DBG_CALLOUT("  command_giver: /%s\n", new_command_giver->obname);
    }
  }
  /* The callback's arguments: moved out of cop->vs (which owns them until
   * then; `held` keeps the array alive if a push fails mid-loop). After the
   * loop every slot is zeroed, so free_empty_array() — not ~Value's
   * free_array() second O(N) pass over the zeros. */
  vm::Call call;
  if (cop->vs) {
    array_t* vec = cop->vs;
    vm::Value held = vm::Value::refed(vec);
    cop->vs = nullptr;
    for (int i = 0; i < vec->size; i++) {
      svalue_t* svp = &vec->item[i];
      if (svp->type == T_OBJECT && (svp->u.ob->flags & O_DESTRUCTED)) {
        free_object(&svp->u.ob, "call_out");
        *svp = const0u;
      }
      svalue_t arg = *svp;
      *svp = const0;
      call.push(vm::Value::owned(arg));
    }
    (void)held.release();
    free_empty_array(vec);
  }

  // Executing LPC callback
  set_eval(max_eval_cost);

  save_command_giver(new_command_giver);
  /* current object no longer set */
  /* timer-only: nothing to call; the delay elapsing IS the result */
  vm::CallResult ret{vm::Value(0)};
  switch (cop->kind) {
    case CallOutKind::TimerPromise:
      DBG_CALLOUT("  func: <timer>\n");
      break;
    case CallOutKind::StringApply:
      if (cop->function.s) {
        DBG_CALLOUT("  func: %s\n", cop->function.s);
        ret = call.safe_apply(cop->function.s, cop->ob, ORIGIN_INTERNAL);
      }
      break;
    case CallOutKind::Funptr:
      DBG_CALLOUT("  func: <function>\n");
      ret = call.safe_call(cop->function.f);
      break;
  }
  restore_command_giver();

  /* Promise delivery: fulfil with the callback's value, or reject if it
   * errored or was not found. Must run before DEFER's free_call(cop), whose
   * own settle call is the "never ran" rejection path. */
  if (cop->promise) {
    if (ret) {
      settle_call_out_promise(cop, ret.get(), 0);
    } else {
      svalue_t err;
      err.type = T_STRING;
      err.subtype = STRING_CONSTANT;
      err.u.string = "*call_out callback failed";
      settle_call_out_promise(cop, &err, 1);
    }
  }
}

static int time_left(pending_call_t* cop) {
  if (cop->is_walltime) {
    return (cop->target_time - std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::high_resolution_clock::now().time_since_epoch())
                                   .count()) /
           1000;
  }
  return std::chrono::duration_cast<std::chrono::seconds>(
             gametick_to_time(cop->target_time - g_current_gametick))
      .count();
}

/*
 * Throw away a call out.
 * The time left until execution is returned.
 * -1 is returned if no callout with this function is pending.
 */
int remove_call_out(object_t* ob, const char* fun) {
  if (!ob) {
    return -1;
  }

  DBG_CALLOUT("remove_call_out: /%s \"%s\"\n", ob->obname, fun);

  auto range = g_callout_object_handle_map.equal_range(ob);
  auto iter = range.first;
  while (iter != range.second) {
    auto iter_handle = g_callout_handle_map.find(iter->second);
    if (iter_handle == g_callout_handle_map.end()) {
      iter = g_callout_object_handle_map.erase(iter);
      continue;
    }
    auto* cop = iter_handle->second;

    if (cop->kind == CallOutKind::StringApply && cop->ob == ob && cop->function.s &&
        strcmp(cop->function.s, fun) == 0) {
      auto remaining_time = time_left(cop);
      g_callout_handle_map.erase(iter_handle);
      g_callout_object_handle_map.erase(iter);
      free_call(cop);

      DBG_CALLOUT("  found: remaining time %d.\n", remaining_time);
      return remaining_time;
    }
    iter++;
  }
  DBG_CALLOUT("  not found.\n");
  return -1;
}

int remove_call_out_by_handle(object_t* ob, LPC_INT handle) {
  if (!ob) {
    return -1;
  }

  DBG_CALLOUT("remove_call_out_by_handle: ob: %s, handle: %" LPC_INT_FMTSTR_P ".\n", ob->obname,
              handle);

  // 0 is the common mistake of passing an uninitialized variable (real
  // handles start at 1); anything else is settled by the map lookup below.
  // Comparing against the allocation counter here is wrong: it grows past
  // older-but-still-pending handles as new call_outs are created.
  if (handle == 0) {
    DBG_CALLOUT("  invalid handle, ignored.\n");
    return -1;
  }

  auto iter = g_callout_handle_map.find(handle);
  if (iter != g_callout_handle_map.end()) {
    auto* cop = iter->second;
    if (callout_owner(cop) != ob) {
      DBG_CALLOUT("  wrong owner, ignored.\n");
      return -1;
    }
    auto remaining_time = time_left(cop);
    g_callout_handle_map.erase(iter);
    free_call(cop);

    DBG_CALLOUT("  found: remaining time %d.\n", remaining_time);
    return remaining_time;
  }
  DBG_CALLOUT("  not found.\n");
  return -1;
}

promise_t* promise_for_call_out(LPC_INT handle) {
  if (handle == 0) {
    return nullptr;
  }
  auto iter = g_callout_handle_map.find(handle);
  if (iter == g_callout_handle_map.end()) {
    return nullptr;
  }
  auto* cop = iter->second;
  if (!cop->promise) {
    cop->promise = promise_alloc(PromiseKind::kCallOut);
  }
  cop->promise->ref++; /* the caller's reference */
  return cop->promise;
}

int find_call_out_by_handle(object_t* ob, LPC_INT handle) {
  DBG_CALLOUT("find_call_out_by_handle: ob: %s, handle: %" LPC_INT_FMTSTR_P "\n", ob->obname,
              handle);

  // See remove_call_out_by_handle for why only 0 is pre-filtered.
  if (handle == 0) {
    DBG_CALLOUT("  invalid handle, ignored.\n");
    return -1;
  }

  auto iter = g_callout_handle_map.find(handle);
  if (iter != g_callout_handle_map.end()) {
    auto* cop = iter->second;
    if (callout_owner(cop) == ob) {
      auto remaining_time = time_left(cop);
      DBG_CALLOUT("  found: remaining time %d.\n", remaining_time);
      return remaining_time;
    }
  }
  DBG_CALLOUT("  not found.\n");
  return -1;
}

int find_call_out(object_t* ob, const char* fun) {
  if (!ob) {
    return -1;
  }

  DBG_CALLOUT("find_call_out: ob:%s \"%s\"\n", ob->obname, fun);

  auto range = g_callout_object_handle_map.equal_range(ob);
  auto iter = range.first;
  while (iter != range.second) {
    auto iter_handle = g_callout_handle_map.find(iter->second);
    if (iter_handle == g_callout_handle_map.end()) {
      iter = g_callout_object_handle_map.erase(iter);
      continue;
    }
    auto* cop = iter_handle->second;
    if (cop->kind == CallOutKind::StringApply && cop->ob == ob && cop->function.s &&
        strcmp(cop->function.s, fun) == 0) {
      auto remaining_time = time_left(cop);
      DBG_CALLOUT("  found: remaining time %d.\n", remaining_time);
      return remaining_time;
    }
    iter++;
  }
  DBG_CALLOUT("  not found.\n");
  return -1;
}

int print_call_out_usage(outbuffer_t* ob, int verbose) {
  if (verbose == 1) {
    outbuf_add(ob, "Call out information:\n");
    outbuf_add(ob, "---------------------\n");
    outbuf_addv(ob, "Number of allocated call outs: %8" PRIu64 ", %8" PRIu64 " bytes.\n",
                g_callout_handle_map.size(), g_callout_handle_map.size() * sizeof(pending_call_t));
    outbuf_addv(ob, "Current handle map bucket: %" PRIu64 "\n",
                g_callout_handle_map.bucket_count());
    outbuf_addv(ob, "Current handle map load_factor: %f\n", g_callout_handle_map.load_factor());
    outbuf_addv(ob, "Current object map bucket: %" PRIu64 "\n",
                g_callout_object_handle_map.bucket_count());
    outbuf_addv(ob, "Current object map load_factor: %f\n",
                g_callout_object_handle_map.load_factor());
    outbuf_addv(ob, "Number of garbage entry in object map: %" PRIu64 "\n",
                g_callout_object_handle_map.size() - g_callout_handle_map.size());
  } else {
    if (verbose != -1) {
      outbuf_addv(ob, "%-20s %8" PRIu64 " %8" PRIu64 " (buckets %zu)\n", "call out",
                  g_callout_handle_map.size(), g_callout_handle_map.size() * sizeof(pending_call_t),
                  g_callout_handle_map.bucket_count());
    }
  }
  return g_callout_handle_map.size() *
             (sizeof(LPC_INT) + sizeof(pending_call_t*) + sizeof(pending_call_t)) +
         g_callout_handle_map.size() * (sizeof(object_t*) + sizeof(LPC_INT));
}

// only used in checkmemory
int total_callout_size() {
  return (g_callout_handle_map.size() + g_running_call_outs.size()) * sizeof(pending_call_t);
}

#ifdef DEBUGMALLOC_EXTENSIONS
static void mark_one_call_out(pending_call_t* cop) {
  if (cop->vs) {
    cop->vs->extra_ref++;
  }
  switch (cop->kind) {
    case CallOutKind::StringApply:
      if (cop->ob) {
        cop->ob->extra_ref++;
      }
      if (cop->function.s) {
        EXTRA_REF(BLOCK(cop->function.s))++;
      }
      break;
    case CallOutKind::TimerPromise:
      if (cop->ob) {
        cop->ob->extra_ref++;
      }
      break;
    case CallOutKind::Funptr:
      if (cop->function.f) {
        cop->function.f->hdr.extra_ref++;
      }
      break;
  }
  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    if (cop->command_giver) {
      cop->command_giver->extra_ref++;
    }
  }
  if (cop->promise) {
    cop->promise->extra_ref++;
  }
}

void mark_call_outs() {
  for (auto& iter : g_callout_handle_map) {
    mark_one_call_out(iter.second);
  }
  for (auto* cop : g_running_call_outs) {
    mark_one_call_out(cop);
  }
}
#endif
/*
 * Construct an array of all pending call_outs. Every item in the array
 * consists of 3 items (but only if the object not is destructed):
 * 0: The object.
 * 1: The function (string).
 * 2: The delay.
 */
array_t* get_all_call_outs() {
  int i = 0;
  for (auto& iter : g_callout_handle_map) {
    auto* cop = iter.second;
    object_t* ob = callout_owner(cop);
    if (ob && !(ob->flags & O_DESTRUCTED)) {
      i++;
    }
  }

  array_t* v = allocate_empty_array(i);

  i = 0;
  for (auto& iter : g_callout_handle_map) {
    auto* cop = iter.second;
    array_t* vv;
    object_t* ob = callout_owner(cop);
    if (!ob || (ob->flags & O_DESTRUCTED)) {
      continue;
    }
    vv = allocate_empty_array(3);
    switch (cop->kind) {
      case CallOutKind::StringApply:
      case CallOutKind::TimerPromise:
        vv->item[0].type = T_OBJECT;
        vv->item[0].u.ob = cop->ob;
        add_ref(cop->ob, "get_all_call_outs");
        vv->item[1].type = T_STRING;
        vv->item[1].subtype = STRING_SHARED;
        /* "<timer>" is cosmetic only: find/remove-by-name compare against
         * function.s itself (null here), so the placeholder cannot match */
        vv->item[1].u.string = make_shared_string(cop->function.s ? cop->function.s : "<timer>");
        break;
      case CallOutKind::Funptr: {
        outbuffer_t tmpbuf;
        svalue_t tmpval;

        tmpval.type = T_FUNCTION;
        tmpval.u.fp = cop->function.f;

        svalue_to_string(&tmpval, &tmpbuf, 0, 0, 0);

        vv->item[0].type = T_OBJECT;
        vv->item[0].u.ob = cop->function.f->hdr.owner;
        add_ref(cop->function.f->hdr.owner, "get_all_call_outs");
        vv->item[1].type = T_STRING;
        vv->item[1].subtype = STRING_SHARED;
        vv->item[1].u.string = make_shared_string(tmpbuf.c_str());
        break;
      }
    }
    vv->item[2].type = T_NUMBER;
    vv->item[2].u.number = time_left(cop);

    v->item[i].type = T_ARRAY;
    v->item[i].u.arr = vv; /* Ref count is already 1 */
    i++;
  }
  return v;
}

void remove_all_call_out(object_t* obj) {
  int i = 0;

  auto range = g_callout_object_handle_map.equal_range(obj);
  auto iter = range.first;

  while (iter != range.second) {
    auto iter_handle = g_callout_handle_map.find(iter->second);
    if (iter_handle == g_callout_handle_map.end()) {
      iter = g_callout_object_handle_map.erase(iter);
      continue;
    }
    auto* cop = iter_handle->second;
    object_t* owner = callout_owner(cop);
    if (owner == obj || !owner || (owner->flags & O_DESTRUCTED)) {
      g_callout_handle_map.erase(iter_handle);
      iter = g_callout_object_handle_map.erase(iter);
      free_call(cop);
      i++;
    } else {
      iter++;
    }
  }
  DBG_CALLOUT("remove_all_call_out: removed %d callouts.\n", i);
}

/* destruct_object(): a destructed object's call_outs are reclaimed LAZILY
 * (the fire path skips them, reclaim_call_outs() sweeps them) -- a
 * long-standing design this function deliberately does not change. But a
 * PROMISE awaiting one must reject NOW: nothing will ever fulfil it, and a
 * parked awaiter would otherwise hang until the delay elapses (observed: a
 * destructed-while-parked await call_out(600) kept its awaiter suspended
 * for the full 600 seconds). The cop itself stays for the lazy sweep. */
void reject_call_out_promises(object_t* obj) {
  auto range = g_callout_object_handle_map.equal_range(obj);
  for (auto iter = range.first; iter != range.second; ++iter) {
    auto iter_handle = g_callout_handle_map.find(iter->second);
    if (iter_handle == g_callout_handle_map.end()) {
      continue; /* stale entry; the lazy sweeps clean these */
    }
    auto* cop = iter_handle->second;
    if (cop->promise && callout_owner(cop) == obj) {
      svalue_t err;
      err.type = T_STRING;
      err.subtype = STRING_CONSTANT;
      err.u.string = "*call_out's object was destructed before it ran";
      settle_call_out_promise(cop, &err, 1);
    }
  }
}

void clear_call_outs() {
  int i = 0;
  auto iter = g_callout_handle_map.begin();
  while (iter != g_callout_handle_map.end()) {
    auto* cop = iter->second;
    iter = g_callout_handle_map.erase(iter);
    free_call(cop);
    i++;
  }
  g_callout_object_handle_map.clear();
  debug_message("clear_call_outs: %d leftover callouts cleared.\n", i);
}

void reclaim_call_outs() {
  DBG_CALLOUT("!!! reclaiming callouts.\n");

  // removes call_outs to destructed objects
  int i = 0;
  {
    auto iter = g_callout_handle_map.begin();
    while (iter != g_callout_handle_map.end()) {
      auto* cop = iter->second;
      object_t* owner = callout_owner(cop);
      if (!owner || (owner->flags & O_DESTRUCTED)) {
        iter = g_callout_handle_map.erase(iter);
        free_call(cop);
        i++;
      } else {
        iter++;
      }
    }
  }
  DBG_CALLOUT("reclaim_call_outs: %d callouts with destructed object.\n", i);

  // GC all invalid object->handle entries
  i = 0;
  {
    auto iter = g_callout_object_handle_map.begin();
    while (iter != g_callout_object_handle_map.end()) {
      if (g_callout_handle_map.find(iter->second) == g_callout_handle_map.end()) {
        iter = g_callout_object_handle_map.erase(iter);
        i++;
      } else {
        iter++;
      }
    }
  }
  DBG_CALLOUT("reclaim_call_outs: %d garbage in object handle map.\n", i);

  if (CONFIG_INT(__RC_THIS_PLAYER_IN_CALL_OUT__)) {
    i = 0;
    for (auto& iter : g_callout_handle_map) {
      auto* cop = iter.second;
      if (cop->command_giver && (cop->command_giver->flags & O_DESTRUCTED)) {
        free_object(&cop->command_giver, "reclaim_call_outs");
        cop->command_giver = nullptr;
        i++;
      }
    }
    DBG_CALLOUT("reclaim_call_outs: %d callouts with command_giver gone.\n", i);
  }
}

namespace {
vm::Value int_call_out(bool walltime, vm::EfunArgs& f, vm::Arg fun) {
  int num_arg = f.argc();
  /* call_out(delay) with no callback is the PROMISE form (issue #1319): it
   * registers a timer-only call_out and returns a promise fulfilled (with 0)
   * when the delay elapses, rejected if the call_out is removed or its
   * object destructed first -- `await call_out(2)` is the pause idiom. The
   * classic function-first form is untouched and still returns the handle. */
  bool const timer_form = fun.is(T_NUMBER) || fun.is(T_REAL);
  /* name the efun the author actually called: this helper serves both, and
   * loosening the spec to min_arg 1 moved these from compile time (where the
   * spec named them correctly) to here */
  const char* const efun_name = walltime ? "call_out_walltime" : "call_out";
  if (timer_form && num_arg > 1) {
    error("%s: a delay-only %s takes no arguments (nothing will be called).\n", efun_name,
          efun_name);
  }
  /* The spec can no longer pin argument 2's type (the delay is argument 1 in
   * the promise form), so the classic form checks it here. */
  if (!timer_form && (num_arg < 2 || (!f[1].is(T_NUMBER) && !f[1].is(T_REAL)))) {
    error("%s: argument 2 (the delay) must be int or float.\n", efun_name);
  }
  vm::Arg delay_arg = timer_form ? fun : f[1];
  int const num = timer_form ? 0 : num_arg - 2;
  LPC_INT ret;

  LPC_INT delay_msecs = 0;
  switch (delay_arg.type()) {
    case T_NUMBER: {
      // seconds * 1000 can overflow int64 (UB / UBSan abort); saturate.
      LPC_INT secs = delay_arg.number();
      if (secs > INT64_MAX / 1000) {
        delay_msecs = INT64_MAX;
      } else {
        delay_msecs = secs * 1000;
      }
      break;
    }
    case T_REAL: {
      double ms = floor(delay_arg.real() * 1000.0);
      if (ms >= (double)INT64_MAX) {
        delay_msecs = INT64_MAX;
      } else if (ms <= 0.0) {
        delay_msecs = 0;
      } else {
        delay_msecs = (LPC_INT)ms;
      }
      break;
    }
  }
  if (delay_msecs < 0) {
    delay_msecs = 0;
  }

  if (timer_form) {
    promise_t* p;

    if (!(current_object->flags & O_DESTRUCTED)) {
      /* the delay doubles as the "function" svalue: new_call_out reads only
       * its type, and T_NUMBER/T_REAL select the timer-only entry */
      ret = new_call_out(current_object, fun.sv(), std::chrono::milliseconds(delay_msecs), 0,
                         nullptr, walltime);
      p = promise_for_call_out(ret);
      DEBUG_CHECK(!p, "BUG: no promise for a call_out registered this instant.\n");
    } else {
      /* the classic form returns handle 0 without registering here; the
       * promise-shaped equivalent of "nothing was scheduled" */
      p = promise_alloc(PromiseKind::kCallOut);
      svalue_t err;
      err.type = T_STRING;
      err.subtype = STRING_CONSTANT;
      err.u.string = "*call_out was removed before it ran";
      promise_settle(p, &err, 1);
    }
    return vm::Value::refed(p);
  }

  if (!(current_object->flags & O_DESTRUCTED)) {
    ret = new_call_out(current_object, fun.sv(), std::chrono::milliseconds(delay_msecs), num,
                       num ? f[2].sv() : nullptr, walltime);
    /* new_call_out() moved the callback's arguments into the call_out */
    for (int i = 2; i < num_arg; i++) {
      f.forget(i);
    }
  } else {
    ret = 0;
  }
  return ret;
}
}  // namespace

#ifdef F_CALL_OUT
vm::Value f_call_out(vm::EfunArgs& f, vm::Arg fun) { return int_call_out(false, f, fun); }
#endif

#ifdef F_CALL_OUT_WALLTIME
vm::Value f_call_out_walltime(vm::EfunArgs& f, vm::Arg fun) { return int_call_out(true, f, fun); }
#endif

#ifdef F_CALL_OUT_INFO
vm::Value f_call_out_info(vm::EfunArgs&) { return vm::Value::refed(get_all_call_outs()); }
#endif

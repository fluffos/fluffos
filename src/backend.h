#ifndef BACKEND_H
#define BACKEND_H

#include <chrono>
#include <functional>
#include <utility>

/*
 * backend.c
 */

// Global event base
extern struct event_base* g_event_base;

// Initialization of main game loop.
struct event_base* init_backend();

// This is the main game loop. Natively (backend_libevent.cc) it blocks in
// event_base_loop(); on WASM (wasm/backend_wasm.cc) it registers the
// recurring events and returns, and the JS host advances time through
// wasm_backend_advance().
void backend(struct event_base*);

// API for registering game tick event.
// Game ticks provides guaranteed spacing intervals between each invocation.
struct TickEvent {
  bool valid{true};

  using callback_type = std::function<void()>;
  callback_type callback;

  explicit TickEvent(callback_type callback) : callback(std::move(callback)) {}
};

// Register a event to run on game ticks.
TickEvent* add_gametick_event(int delay_ticks, TickEvent::callback_type callback);
/* True while the current gametick's events are being dispatched. A delay-0
 * gametick event runs in the same pass only when armed from inside it;
 * elsewhere it waits for the next gametick. */
bool backend_in_tick_events();
// Realtime event will be executed as close to designated walltime as possible.
TickEvent* add_walltime_event(std::chrono::milliseconds delay_msecs,
                              TickEvent::callback_type callback);
/* Run as soon as the loop has next polled for I/O -- "yield to I/O, then me".
 *
 * This is NOT add_walltime_event(0): a zero timeout means "activate now" to
 * libevent, which puts the callback straight on the active queue and can
 * re-dispatch it from the same event_process_active() pass, so a callback
 * that re-posts itself never lets the loop poll. It is also not
 * add_walltime_event(1ms), which does yield but bounds throughput at one
 * turn per millisecond. Use this for work that must be split across loop
 * turns without paying a timer for each one. */
TickEvent* add_loop_yield_event(TickEvent::callback_type callback);

// Used in shutdownMudos()
void clear_tick_events();

// --- shared core <-> loop implementation interface (backend.cc vs
// backend_libevent.cc / wasm/backend_wasm.cc) ---

// Register the recurring maintenance events; called from backend().
void backend_register_tick_events();
// Run the current gametick's events and advance the counter; called by the
// loop implementation once per elapsed gametick period.
void backend_run_one_gametick();
// Run a due event's callback (if still valid) and dispose of the event;
// the single place TickEvent execution semantics live.
void backend_dispose_tick_event(TickEvent*);
// Drop pending wall-time events (loop-implementation specific); returns
// how many were cleared. Called from clear_tick_events().
int clear_walltime_events();

// WASM loop implementation only: the JS host calls this (exported as
// fluffos_tick) instead of a blocking backend() loop. Runs due wall-time
// events and game ticks; returns the suggested delay in ms until the next
// call.
double wasm_backend_advance(double now_ms);

// Util to help translate gameticks with time.
int time_to_next_gametick(std::chrono::milliseconds msec);
std::chrono::milliseconds gametick_to_time(int ticks);

void update_load_av();
void update_compile_av(int);
char* query_load_av();

#endif

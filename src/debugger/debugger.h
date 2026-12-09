// Internal shared declarations for the LPC debugger implementation.
// Only src/debugger/*.cc may include this header; core driver code uses
// debug_hook.h.  See DESIGN.md for the architecture.

#ifndef DEBUGGER_DEBUGGER_H
#define DEBUGGER_DEBUGGER_H

#include <climits>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <nlohmann/json.hpp>

#include "vm/internal/base/svalue.h"

struct program_t;
struct object_t;
struct lpc_local_names_t;
struct lws;
struct lws_context;
struct event_base;
struct event;

namespace dbg {

using djson = nlohmann::json;

// Safely coerce ONE client-supplied JSON value to an int, clamped to
// [INT_MIN, INT_MAX].
//
// nlohmann's value<int>()/get<int>() reaches from_json's `static_cast<int>(
// json_float)` for a JSON *number* whose stored type is float -- which is
// undefined behavior (and an immediate UBSan/-fsanitize=undefined abort() that
// NO try/catch can intercept) whenever the value is outside int's range. A
// hostile-or-buggy client hits this with an outright float ({"line":1e18}) OR,
// crucially, with an integer literal too large for int64 ({"start":
// 99999999999999999999}) -- nlohmann parses THAT as a float too. The round-2/3
// dispatch try/catch only covers type_error THROWS (string-where-int-expected);
// a float coercion never throws, it aborts. So every client-controlled integer
// argument must be read through this instead of .value<int>()/.get<int>().
// Integers are range-clamped (a well-defined integer conversion, never UB);
// in-range floats truncate toward zero; NaN / non-numbers yield the default.
inline int json_to_int(const nlohmann::json& v, int dflt) {
  if (v.is_number_integer()) {  // true for signed AND unsigned JSON integers
    long long x = v.get<long long>();
    if (x < INT_MIN) return INT_MIN;
    if (x > INT_MAX) return INT_MAX;
    return static_cast<int>(x);
  }
  if (v.is_number_float()) {
    double d = v.get<double>();
    if (!(d == d)) return dflt;  // NaN
    if (d <= static_cast<double>(INT_MIN)) return INT_MIN;
    if (d >= static_cast<double>(INT_MAX)) return INT_MAX;
    return static_cast<int>(d);  // in range: the truncating cast is defined
  }
  return dflt;
}

// Same, keyed into an object argument bag (missing key / non-object -> default).
inline int json_arg_int(const nlohmann::json& j, const char* key, int dflt) {
  if (!j.is_object()) return dflt;
  auto it = j.find(key);
  return it == j.end() ? dflt : json_to_int(*it, dflt);
}

enum class StepMode { kNone, kIn, kOver, kOut };

// One requested source breakpoint (per setBreakpoints entry).
struct SrcBp {
  int id = 0;
  int req_line = 0;     // line the client asked for
  int actual_line = 0;  // line we bound to (snap-to-next-code-line)
  bool verified = false;

  // DAP hitCondition (empty = unconditional, the common case): an optional
  // comparator (> >= < <= == = !=) or `%` followed by an integer; a bare
  // integer means >=N. Parsed once in set_breakpoints_request(); a
  // syntactically bad condition marks the breakpoint permanently
  // unverified (never registers an address) rather than silently ignoring
  // the condition. hit_count accumulates for the lifetime of this SrcBp
  // (i.e. resets whenever the client re-sends setBreakpoints for this
  // file, same as any other breakpoint state).
  std::string hit_condition;
  bool hit_condition_valid = true;
  int hit_count = 0;

  // DAP `condition` (an LPC expression: stop only when it is true) and
  // `logMessage` (a logpoint: log, never stop; `{expr}` interpolates), both
  // evaluated in the hitting frame (DESIGN.md 18.5). A hit counts toward
  // hitCondition only when the condition holds.
  std::string condition;
  std::string log_message;
};

// What a breakpoint hit should do (breakpoint_hit()).
enum class BpAction {
  kSkip,       // condition false, hit count not reached, or a logpoint
  kStop,       // stop normally
  kStopError,  // the condition (or log message) failed to compile or errored
};

// One DAP function breakpoint (setFunctionBreakpoints): `fn`, or `path::fn`
// to limit it to one file (extension-blind, like source breakpoints). Bound
// to the entry address of every live program that DEFINES the function, so
// an inherited function is broken once, in its defining program. `bp` carries
// the id, verification and hitCondition state shared with source breakpoints.
struct FuncBp {
  std::string name;  // as the client gave it
  std::string path;  // canonical, or empty for any file
  std::string fn;
  SrcBp bp;
};

// A variablesReference handle.  Valid only while stopped; pointers are
// borrowed from the frozen world and the table is cleared on resume, so the
// debugger holds no LPC references across resume (keeps the Debug-build
// ref-count checker oblivious to us by construction).
struct VarHandle {
  enum Kind {
    kScopeArgs,
    kScopeLocals,
    kScopeGlobals,
    kArray,   // ptr = array_t*
    kClass,   // ptr = array_t*
    kMapping, // ptr = mapping_t*
    kBuffer,  // ptr = buffer_t*
    kObject,  // ptr = object_t*
  } kind;
  int frame = 0;
  void* ptr = nullptr;
  bool pinned = false;
};

constexpr int kHandleBase = 1000;
// Frame ids of coroutine threads: kCoroFrameBase + thread id (live frames are
// 0..depth-1, far below).
constexpr int kCoroFrameBase = 1 << 24;
constexpr int kPollEvery = 65536;     // instructions between transport polls
constexpr int kAuthTimeoutSecs = 10;  // ws connect -> successful attach
// A client that stops reading its responses must not grow the driver without
// bound; one variables page or source file is far below this.
constexpr size_t kMaxOutqBytes = 64u << 20;
// Before attach a client may only initialize and attach; a handful covers any
// real client, and caps what an unauthenticated connection can make us do.
constexpr int kMaxPreAuthMsgs = 16;
constexpr int kMaxBadMsgLogs = 3;  // per connection

struct Session {
  // ---- transport ----
  struct event_base* base = nullptr;  // private event base (never the main one)
  struct lws_context* ctx = nullptr;
  struct event* pump_ev = nullptr;  // recurring pump on the MAIN base
  struct event* tick_ev = nullptr;  // recurring wakeup on the private base
  struct lws* client = nullptr;     // the single attached client, if any
  bool client_raw = false;          // client came in on 'debugger tcp port' (Content-Length framing)
  std::string client_addr;          // peer IP (lws_get_peer_simple), for valid_debugger()
  bool authed = false;
  int64_t connect_time = 0;
  std::string inbuf;                // ws fragment reassembly / raw-TCP framing buffer
  std::deque<std::string> outq;     // complete outbound DAP messages
  size_t outq_bytes = 0;            // bytes queued in outq (capped: kMaxOutqBytes)
  int pre_auth_msgs = 0;            // messages received before a successful attach
  int bad_msgs_logged = 0;          // unparseable-message log lines this connection
  int64_t last_bad_token = 0;       // time of the last failed token: throttles retries
  bool pending_close = false;       // close once outq drains (see transport_kill_client)
  bool in_lws_callback = false;     // true while inside an lws protocol callback

  // ---- session ----
  bool enabled = false;  // "debugger port" configured and listener up
  bool attached = false;
  int64_t out_seq = 1;

  // ---- run control ----
  bool pause_pending = false;
  const char* pause_reason = nullptr;  // DAP `stopped` reason for the armed pause
  const char* pause_desc = nullptr;    // optional description (e.g. "debug_break()")
  bool stopped = false;                // sitting in the stop loop
  bool resume = false;                 // stop loop exit signal
  bool in_hook = false;
  bool in_error_hook = false;
  bool in_eval = false;
  int poll_countdown = kPollEvery;

  StepMode step_mode = StepMode::kNone;
  // A step whose async body parked at an `await`: the coroutine id to stop in
  // when it resumes (0 = none). While set, step_mode is kNone, so nothing
  // stops in the LPC that runs in the meantime.
  uint64_t step_await_coro = 0;
  StepMode step_await_mode = StepMode::kNone;  // the step to continue on resume
  intptr_t step_depth = 0;
  std::string step_file;
  int step_line = 0;
  bool step_instruction = false;  // granularity "instruction": stop on the next opcode

  bool break_uncaught = false;
  bool break_all = false;
  std::string last_error;   // for exceptionInfo
  bool last_error_caught = false;

  // ---- breakpoints ----
  int next_bp_id = 1;
  // canonical path ("std/room", extension-blind, no leading '/') -> bps
  std::map<std::string, std::vector<SrcBp>> bps;
  std::vector<FuncBp> fbps;                 // function breakpoints

  // ---- disassembly (DESIGN.md 18.6) ----
  // A memory reference is (program id << 32) | bytecode offset. Ids are
  // handed out on first use and dropped when the program is freed, so a
  // stale reference finds nothing rather than a reused program_t address.
  std::unordered_map<const program_t*, uint32_t> prog_ids;
  std::unordered_map<uint32_t, program_t*> id_progs;
  uint32_t next_prog_id = 1;
  std::unordered_map<char*, int> bp_addrs;  // live code address -> bp id
  std::unordered_map<program_t*, std::vector<char*>> bp_by_prog;
  // bp id -> the owning SrcBp, for the instruction hook's hit-count check.
  // Points into bps' vector storage; rebuilt in rebind_all() every time
  // that storage could have changed (set_breakpoints_request always
  // replaces a whole canonical path's vector, so pointers from a PRIOR
  // rebind must never be trusted across one -- this map is the only
  // consumer, and it's always refreshed synchronously before use).
  std::unordered_map<int, SrcBp*> bp_by_id;

  // ---- coroutine threads (DESIGN.md 18.4) ----
  std::map<uint64_t, int> coro_tids;  // parked coroutine id -> DAP thread id
  std::map<int, uint64_t> tid_coros;  // and back
  int next_tid = 2;                   // thread 1 is the VM

  // ---- stopped-state handles ----
  std::vector<VarHandle> handles;

  // Compound values setVariable displaced, each holding one reference. A
  // pause can stop between two instructions while the eval stack holds an
  // lvalue pointing INTO a container (e.g. &a->item[0] during
  // `a[0][1] = k`); freeing that container on the write would let the resumed
  // instruction store into freed memory. So nothing setVariable displaces is
  // freed while the session lasts: an in-flight store lands in the orphaned
  // old container, safely. Released by release_displaced() once detached and
  // idle (never from inside the stop loop); marked for the Debug ref-count
  // checker via lpc_debugger_held_values().
  std::vector<svalue_t> displaced;

  // Compiled expression programs (DESIGN.md 18.5), keyed by the object's
  // program, the frame's function and the generated source. Each holds a
  // program reference; freed at detach and when the cache fills.
  std::map<std::string, program_t*> eval_cache;
  // Programs currently executing inside evaluate(), pinned against an
  // eval_cache_clear() triggered mid-eval and marked for check_memory().
  std::vector<program_t*> active_eval_progs;

  uint64_t saved_eval = 0;
};

extern Session g_session;
// program -> local-name table (lpc_debugger_adopt_local_names(), debug_hook.h)
extern std::unordered_map<const program_t*, lpc_local_names_t**>& g_local_names;

// ---- transport_lws.cc ----
// ws_port / tcp_port: 0 = that listener is off (at least one is > 0).
// tls_cert/tls_key: absolute paths, both empty for a plain-ws listener.
struct TransportConfig {
  int ws_port = 0;
  int tcp_port = 0;
  const char* address = "127.0.0.1";
  std::string tls_cert;
  std::string tls_key;
};
bool transport_init(const TransportConfig& cfg);
// Content-Length framing for the raw-TCP transport. Appends `data` to `buf`
// and hands every complete message to `deliver`; returns false (close the
// connection) on anything that is not well-formed DAP framing -- including
// an HTTP request a web page might send to the port (see transport_lws.cc).
bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver);
void transport_shutdown();
void transport_pump();  // non-blocking service pass over the private base
void transport_wait();  // one blocking pass (stop loop; bounded by tick_ev)
void transport_send(const djson& msg);
void transport_kill_client(bool flush);

// ---- debug_server.cc ----
void dispatch_message(const std::string& text);
void on_client_established(struct lws* wsi, bool raw);
void on_client_closed(struct lws* wsi);
void debugger_tick();  // housekeeping: auth timeout
void update_flags();
void send_event(const char* event, djson body);
void enter_stopped(const char* reason, int hit_bp_id, const char* desc, const char* text);
void detach_client(bool close_socket);
void release_displaced();  // idle main loop / shutdown only

// ---- breakpoints.cc ----
std::string canonical_lpc_path(const char* path);
djson set_breakpoints_request(const djson& args);
void breakpoints_on_program_loaded(program_t* prog);
void breakpoints_on_program_freed(program_t* prog);
void breakpoints_clear_all();
// Increments bp_id's hit_count and evaluates its hitCondition (true if
// unconditional). Called from the instruction hook on every address match;
// false means "matched the address, but the condition says don't stop yet."
bool breakpoint_hit_should_stop(int bp_id);
// The full decision for a hit at bp_id's address, in the hitting frame:
// condition, then hit count, then logpoint. On kStopError `err` says why.
BpAction breakpoint_hit(int bp_id, std::string& err);
djson set_function_breakpoints_request(const djson& args);
// True when bp_id is a function breakpoint (stop reason "function breakpoint").
bool is_function_breakpoint(int bp_id);

// ---- inspect.cc ----
int frame_count();
djson build_stack_trace(int start, int levels);
djson build_threads();
djson build_coroutine_stack(int tid);
djson build_scopes(int frame_id);
djson build_variables(int ref, int start, int count);
// Returns a null djson (and sets `err`) on failure; caller (debug_server.cc)
// turns that into a DAP error response instead of a success body.
djson set_variable_request(const djson& args, std::string& err);
djson build_loaded_sources();
// Expression evaluation (DESIGN.md 18.5). evaluate_in_frame() runs `expr` in
// frame `frame_id`: on success *out holds the value (the caller owns it) and
// *wrote_back says whether a frame local changed; on failure `err` says why.
bool evaluate_in_frame(int frame_id, const std::string& expr, svalue_t* out, std::string& err,
                       bool* wrote_back = nullptr);
bool lpc_value_is_true(const svalue_t* v);
djson evaluate_request(const djson& args, std::string& err);  // DAP evaluate
djson evaluate_object_request(const djson& args, std::string& err);  // idle/object eval
void eval_cache_clear();
// "0x..." memory reference for a bytecode address in `prog`.
std::string instruction_reference(program_t* prog, const char* addr);
void program_ids_forget(const program_t* prog);
djson disassemble_request(const djson& args, std::string& err);
djson build_objects_list(const std::string& filter, int start, int count);
djson build_object_info(const std::string& name);
djson build_file_list(const std::string& path);
bool read_mudlib_file(const std::string& path, std::string& out, std::string& err);

}  // namespace dbg

#endif  // DEBUGGER_DEBUGGER_H

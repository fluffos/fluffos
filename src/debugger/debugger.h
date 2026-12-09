// Internal shared declarations for the LPC debugger implementation.
// Only src/debugger/*.cc may include this header; core driver code uses
// debug_hook.h.  See DESIGN.md for the architecture.

#ifndef DEBUGGER_DEBUGGER_H
#define DEBUGGER_DEBUGGER_H

#include <chrono>
#include <climits>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <nlohmann/json.hpp>

#include "compiler/internal/disassembler.h"
#include "vm/internal/base/svalue.h"

struct program_t;
struct object_t;
struct control_stack_t;
struct lpc_local_names_t;
struct evconnlistener;
struct bufferevent;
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
// 99999999999999999999}) -- nlohmann parses THAT as a float too.
inline int json_to_int(const nlohmann::json& v, int dflt) {
  if (v.is_number_unsigned()) {
    uint64_t const u = v.get<uint64_t>();
    return u > static_cast<uint64_t>(INT_MAX) ? INT_MAX : static_cast<int>(u);
  }
  if (v.is_number_integer()) {
    long long const x = v.get<long long>();
    if (x < INT_MIN) return INT_MIN;
    if (x > INT_MAX) return INT_MAX;
    return static_cast<int>(x);
  }
  if (v.is_number_float()) {
    double const d = v.get<double>();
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

// Type-tolerant string field reader: never throws on non-object or wrong type.
inline std::string json_str(const djson& j, const char* key, const char* dflt = "") {
  if (j.is_object()) {
    auto it = j.find(key);
    if (it != j.end() && it->is_string()) {
      return it->get<std::string>();
    }
  }
  return dflt;
}

enum class StepMode { kNone, kIn, kOver, kOut };

enum class HitOp : uint8_t { kUnparsed, kNone, kGe, kGt, kLe, kLt, kEq, kNe, kMod };

struct ProgBpEntry {
  const char* lo = nullptr;
  const char* hi = nullptr;
  uint64_t pc_mask = 0;
  std::vector<char*> addrs;
};

struct BpCacheSlot {
  const program_t* prog = nullptr;
  const char* lo = nullptr;
  const char* hi = nullptr;
  uint64_t pc_mask = 0;
};

struct EvalCacheEntry {
  program_t* prog = nullptr;
  int runtime_index = -1;
};

// One requested source breakpoint (per setBreakpoints entry).
struct SrcBp {
  int id = 0;
  int req_line = 0;     // line the client asked for
  int actual_line = 0;  // line we bound to (snap-to-next-code-line)
  bool verified = false;
  bool is_function = false;
  int bound_count = 0;
  std::string canon;  // canonical source path for source breakpoints; empty for function bps

  // DAP hitCondition (empty = unconditional, the common case): an optional
  // comparator (> >= < <= == = !=) or `%` followed by an integer; a bare
  // integer means >=N. Parsed once in set_breakpoints_request() (or on first
  // use if constructed directly in a unit test).
  std::string hit_condition;
  bool hit_condition_valid = true;
  HitOp hit_op = HitOp::kUnparsed;
  int64_t hit_n = 0;
  int64_t hit_count = 0;

  // DAP `condition` (an LPC expression: stop only when it is true) and
  // `logMessage` (a logpoint: log, never stop; `{expr}` interpolates), both
  // evaluated in the hitting frame (DESIGN.md 18.5). `compiled_log_expr` is
  // pre-translated from `log_message`.
  std::string condition;
  std::string log_message;
  std::string compiled_log_expr;
};

// What a breakpoint hit should do (breakpoint_hit()).
enum class BpAction {
  kSkip,       // condition false, hit count not reached, or a logpoint
  kStop,       // stop normally
  kStopError,  // the condition (or log message) failed to compile or errored
};

// One DAP function breakpoint (setFunctionBreakpoints): `fn`, or `path::fn`
// to limit it to one file (extension-blind, like source breakpoints).
struct FuncBp {
  std::string name;  // as the client gave it
  std::string path;  // canonical, or empty for any file
  std::string fn;
  SrcBp bp;
};

// A variablesReference handle. Valid only while stopped; pointers are
// borrowed from the frozen world and the table is cleared on resume.
struct VarHandle {
  enum Kind {
    kScopeArgs,
    kScopeLocals,
    kScopeGlobals,
    kArray,    // ptr = array_t*
    kClass,    // ptr = array_t*
    kMapping,  // ptr = mapping_t*
    kBuffer,   // ptr = buffer_t*
    kObject,   // ptr = object_t*
  } kind;
  int frame = 0;
  void* ptr = nullptr;
  bool pinned = false;
};

struct HandleKey {
  VarHandle::Kind kind;
  int frame;
  void* ptr;

  bool operator==(const HandleKey& o) const {
    return kind == o.kind && frame == o.frame && ptr == o.ptr;
  }
};

struct HandleKeyHash {
  size_t operator()(const HandleKey& k) const {
    size_t h = static_cast<size_t>(k.kind);
    h = h * 1315423911u + static_cast<size_t>(k.frame);
    h = h * 1315423911u + reinterpret_cast<uintptr_t>(k.ptr);
    return h;
  }
};

struct EvalCacheKey {
  const program_t* ob_prog = nullptr;
  const program_t* ctx_prog = nullptr;
  int ctx_idx = -1;
  bool inherited = false;
  std::vector<std::string> names;
  std::string expr;

  bool operator<(const EvalCacheKey& o) const {
    if (ob_prog != o.ob_prog) return ob_prog < o.ob_prog;
    if (ctx_prog != o.ctx_prog) return ctx_prog < o.ctx_prog;
    if (ctx_idx != o.ctx_idx) return ctx_idx < o.ctx_idx;
    if (inherited != o.inherited) return inherited < o.inherited;
    if (names != o.names) return names < o.names;
    return expr < o.expr;
  }
};

constexpr int kHandleBase = 1000;
constexpr size_t kMaxHandles = 16384;
constexpr size_t kMaxSourceRefs = 16384;
constexpr size_t kMaxDisplaced = 16384;
constexpr size_t kDisasmCacheMaxProgs = 16;
constexpr size_t kMaxBreakpointsPerFile = 1024;
constexpr size_t kMaxTotalBreakpoints = 4096;
constexpr size_t kMaxBreakpointsPerRequest = 2 * kMaxTotalBreakpoints;
constexpr size_t kMaxBpExprBytes = 8192;
constexpr size_t kMaxHitConditionBytes = 64;
constexpr size_t kMaxFuncBpNameBytes = 512;
constexpr size_t kMaxSourcePathBytes = 4096;
constexpr size_t kMaxEvalExprBytes = 65000;  // strictly below lexer YYLMAX (65536)
constexpr size_t kMaxBpsPerAddr = 64;
constexpr size_t kMaxTotalBpBindings = 131072;
constexpr int64_t kPendingCloseTimeoutMs = 2000;
constexpr size_t kBpCacheSize = 64;
constexpr uint64_t kMaxNonStoppingBpEvalUs = 500000;  // 0.5s total non-stopping BP eval cap per hit
constexpr int64_t kMaxNonStoppingBpEvalNs =
    static_cast<int64_t>(kMaxNonStoppingBpEvalUs) * 1000LL;

inline int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

inline size_t bp_cache_index(const program_t* prog) {
  uintptr_t const u = reinterpret_cast<uintptr_t>(prog);
  return ((u >> 6) ^ (u >> 12) ^ (u >> 18)) & (kBpCacheSize - 1);
}
// Frame ids of coroutine threads: kCoroFrameBase + thread id (live frames are
// 0..depth-1, far below).
constexpr int kCoroFrameBase = 1 << 24;
constexpr int kPollEvery = 65536;     // instructions between transport polls
constexpr int kAuthTimeoutSecs = 10;  // connect -> successful attach
constexpr size_t kMaxInboundMsg = 4u << 20;      // 4 MiB: authenticated message cap
constexpr size_t kMaxPreAuthMsgBytes = 16384;    // 16 KiB: unauthenticated message cap
constexpr size_t kMaxOutqBytes = 64u << 20;
constexpr int kMaxPreAuthMsgs = 16;
constexpr int kMaxBadMsgLogs = 3;  // per connection
constexpr int kMaxPage = 5000;
constexpr uint64_t kDisasmOffsetBias = 0x40000000ull;

struct RawFrameState {
  bool have_hdr = false;
  size_t body_off = 0;
  size_t body_len = 0;
  size_t hdr_scan = 0;
  size_t hdr_line_pos = 0;
};

struct BpAddrMeta {
  program_t* prog = nullptr;
  size_t prog_idx = 0;
};

struct Session {
  // ---- transport ----
  struct event_base* base = nullptr;  // private event base (never the main one)
  std::vector<struct evconnlistener*> listeners;
  struct event* pump_ev = nullptr;       // recurring pump on the MAIN base
  struct event* tick_ev = nullptr;       // bounded-wait wakeup on the private base
  struct bufferevent* client = nullptr;  // the single connected client, if any
  std::string client_addr;               // peer IP string, for valid_debugger()
  bool authed = false;
  int64_t connect_time_ms = 0;
  std::string inbuf;                      // TCP Content-Length framing buffer
  RawFrameState frame_state;              // cached header scan state for inbuf
  std::deque<std::string> outq;           // unit-test capture when client == nullptr
  int pre_auth_msgs = 0;                  // messages received before a successful attach
  int bad_msgs_logged = 0;                // unparseable-message log lines this connection
  std::unordered_map<std::string, int64_t> bad_token_by_ip;
  bool pending_close = false;          // close once buffered output drains
  bool force_close = false;            // close immediately even if output buffer has bytes
  int64_t pending_close_since_ms = 0;  // deadline anchor for pending_close drain
  bool in_transport_callback = false;  // true while inside a bufferevent callback

  // ---- session ----
  bool enabled = false;  // "debugger port" configured and listener up
  bool attached = false;
  bool client_supports_invalidated = false;
  std::string local_root;  // optional client-supplied local mudlib root
  int64_t out_seq = 1;

  // ---- run control ----
  bool pause_pending = false;
  const char* pause_reason = nullptr;  // DAP `stopped` reason for the armed pause
  const char* pause_desc = nullptr;    // optional description (e.g. "debug_break()")
  bool stopped = false;  // sitting in the stop loop
  bool stopped_post_fetch = false;
  bool resume = false;  // stop loop exit signal
  bool in_hook = false;
  bool in_error_hook = false;
  bool in_eval = false;
  int64_t bp_hit_deadline_ns = 0;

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

  // Stepping line-run cache (valid while executing inside a single line_info run).
  const program_t* step_run_prog = nullptr;
  const char* step_run_lo = nullptr;
  const char* step_run_hi = nullptr;
  const char* step_run_file = nullptr;
  int step_run_line = 0;
  bool step_run_same_baseline = false;

  // Stepping logical-depth cache across adjacent instruction hooks.
  const control_stack_t* step_depth_csp = nullptr;
  intptr_t step_depth_cached = -1;
  bool step_depth_top_is_real = false;

  // Direct-mapped per-program breakpoint fast filter.
  BpCacheSlot bp_cache[kBpCacheSize]{};

  bool break_uncaught = false;
  bool break_all = false;
  std::string last_error;  // for exceptionInfo
  bool last_error_caught = false;

  // ---- breakpoints ----
  int next_bp_id = 1;
  // canonical path ("std/room", extension-blind, no leading '/') -> bps
  std::map<std::string, std::vector<SrcBp>> bps;
  std::vector<FuncBp> fbps;  // function breakpoints
  // function name -> indices in `fbps` (transparent lookup via string_view)
  std::map<std::string, std::vector<size_t>, std::less<>> fbps_by_fn;

  // ---- disassembly (DESIGN.md 18.6) ----
  // A memory reference is (program id << 32) | (kDisasmOffsetBias + bytecode offset).
  std::unordered_map<const program_t*, uint32_t> prog_ids;
  std::unordered_map<uint32_t, program_t*> id_progs;
  std::unordered_map<const program_t*, std::vector<DisasmRow>> disasm_cache;
  uint32_t next_prog_id = 1;
  std::unordered_map<char*, std::vector<int>> bp_addrs;  // live code address -> bp ids
  size_t total_bp_bindings = 0;
  std::unordered_map<char*, BpAddrMeta> bp_addr_meta;
  std::unordered_map<char*, std::unordered_map<int, size_t>> bp_addr_pos;
  std::unordered_map<int, std::vector<char*>> bp_bound_addrs;
  std::unordered_map<program_t*, ProgBpEntry> bp_by_prog;
  std::unordered_map<int, SrcBp*> bp_by_id;

  // ---- source references (for editors without local files) ----
  std::unordered_map<std::string, int> source_refs;
  std::unordered_map<int, std::string> ref_sources;
  int next_source_ref = 1;

  // ---- coroutine threads (DESIGN.md 18.4) ----
  std::map<uint64_t, int> coro_tids;  // parked coroutine id -> DAP thread id
  std::map<int, uint64_t> tid_coros;  // and back
  int next_tid = 2;                   // thread 1 is the VM

  // ---- stopped-state handles ----
  std::vector<VarHandle> handles;
  std::unordered_map<HandleKey, int, HandleKeyHash> handle_dedup;
  // Values pinned only for the duration of the current stop (compound eval
  // results and expanded handles across mutating evals); freed on resume.
  std::vector<svalue_t> stop_pinned;
  std::unordered_set<void*> stop_pinned_ptrs;

  // Compound values setVariable / eval-writeback displaced, each holding one
  // reference for any in-flight VM lvalue on the stack. Released by
  // release_displaced() as soon as the VM is idle (!stopped && !in_hook &&
  // csp < control_stack).
  std::vector<svalue_t> displaced;
  // Transient VM values saved across nested debugger expression evaluations.
  std::vector<svalue_t> saved_vm_values;

  // Compiled expression programs (DESIGN.md 18.5). Each holds a program
  // reference; evicted on object destruct / program free / detach / cap.
  std::map<EvalCacheKey, EvalCacheEntry> eval_cache;
  // Programs currently executing inside evaluate(), pinned against an
  // eviction triggered mid-eval and marked for check_memory().
  std::vector<program_t*> active_eval_progs;
};

extern Session g_session;
// program -> local-name table (lpc_debugger_adopt_local_names(), debug_hook.h)
extern std::unordered_map<const program_t*, lpc_local_names_t**>& g_local_names;

// ---- transport_tcp.cc ----
struct TransportConfig {
  int port = 0;
  const char* address = "127.0.0.1";
  bool require_loopback = false;
};
int64_t monotonic_ms();
void record_bad_token_ip(const std::string& ip);
bool transport_init(const TransportConfig& cfg);
bool raw_frame_feed(std::string& buf, RawFrameState& state, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver,
                    const std::function<size_t()>& max_msg_bytes_fn);
bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver,
                    const std::function<size_t()>& max_msg_bytes_fn);
bool raw_frame_feed(std::string& buf, const char* data, size_t len,
                    const std::function<bool(std::string&&)>& deliver,
                    size_t max_msg_bytes = kMaxInboundMsg);
void transport_shutdown();
void transport_pump();  // non-blocking service pass over the private base
bool transport_wait();  // one blocking pass (stop loop; bounded by tick_ev)
void transport_send(const djson& msg);
void transport_kill_client(bool flush);

// ---- debug_server.cc ----
void dispatch_message(const std::string& text);
void on_client_established(struct bufferevent* bev, const std::string& peer_addr);
void on_client_closed(struct bufferevent* bev);
void debugger_tick();  // housekeeping: auth timeout
void update_flags();
void invalidate_bp_cache();
void invalidate_step_run_cache();
void invalidate_step_depth_cache();
void send_event(const char* event, djson body);
#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
void enter_stopped(const char* reason, const std::vector<int>* hit_bp_ids, const char* desc,
                   const char* text);
void detach_client(bool close_socket);
void release_stop_pinned();
void release_displaced(bool force = false);  // idle main loop / shutdown / detach

// ---- breakpoints.cc ----
std::string canonical_lpc_path(const char* path);
djson set_breakpoints_request(const djson& args, std::string* err = nullptr);
void breakpoints_on_program_loaded(program_t* prog);
void breakpoints_on_program_freed(program_t* prog);
void breakpoints_clear_all();
bool breakpoint_hit_should_stop(int bp_id);
BpAction breakpoint_hit(int bp_id, std::string& err);
djson set_function_breakpoints_request(const djson& args, std::string* err = nullptr);
bool is_function_breakpoint(int bp_id);
bool breakpoint_needs_eval(int bp_id);

// ---- inspect.cc ----
std::string strip_client_root_prefix(const std::string& path);
int frame_count();
djson build_stack_trace(int start, int levels);
djson build_threads();
djson build_coroutine_stack(int tid, int start = 0, int levels = 0);
djson build_scopes(int frame_id);
djson build_variables(int ref, int start, int count);
djson set_variable_request(const djson& args, std::string& err, bool* invalidated = nullptr);
djson build_loaded_sources();
bool evaluate_in_frame(int frame_id, const std::string& expr, svalue_t* out, std::string& err,
                       bool* wrote_back = nullptr, bool* timed_out = nullptr);
bool lpc_value_is_true(const svalue_t* v);
djson evaluate_request(const djson& args, std::string& err, bool* invalidated = nullptr);
djson evaluate_object_request(const djson& args, std::string& err, bool* invalidated = nullptr);
void eval_cache_clear();
void eval_cache_evict_program(const program_t* prog);
void eval_cache_on_program_loaded(const program_t* prog);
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

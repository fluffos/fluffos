// Pure C++, side-effect-free LPC expression evaluator and logpoint formatter
// for the DAP debugger. Only src/debugger/*.cc and debugger unit tests may
// include this header.

#ifndef DEBUGGER_EVAL_H
#define DEBUGGER_EVAL_H

#include <climits>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "vm/internal/base/interpret.h"
#include "debugger/debugger.h"

struct array_t;
struct buffer_t;
struct mapping_t;
struct object_t;

namespace dbg {

constexpr size_t kMaxExprBytes = 4096;
constexpr size_t kMaxLogParts = 64;
constexpr size_t kMaxAstNodes = 512;
constexpr size_t kMaxParseDepth = 32;
constexpr size_t kMaxEvalSteps = 2048;
constexpr size_t kMaxResultStringBytes = 65536;
constexpr size_t kMaxResultArraySize = 1024;
constexpr size_t kMaxResultMappingSize = 1024;
constexpr size_t kMaxResultBufferBytes = 65536;
constexpr size_t kMaxEvalAllocBytes = 512 * 1024;
constexpr size_t kMaxCallArgs = 16;

// A frame to inspect: a live control-stack frame, or the single saved frame
// of a parked async function (a coroutine thread, DESIGN.md 18.4).
struct FrameRegs {
  control_stack_t* entry = nullptr;
  program_t* prog = nullptr;
  object_t* ob = nullptr;
  char* pc_ = nullptr;
  svalue_t* fp_ = nullptr;
  bool top = false;
  bool pre_fetch = false;
  int var_offset = 0;
  int nslots = INT_MAX;
  object_t* prev_ob = nullptr;
  bool is_coro = false;
  control_stack_t synth{};
  FrameRegs() = default;
  FrameRegs(const FrameRegs&) = delete;
  FrameRegs& operator=(const FrameRegs&) = delete;
};

// Move-only RAII wrapper owning one LPC svalue_t without touching the VM stack
// or invoking VM error() unwinds.
class EvalValue {
 public:
  EvalValue() = default;
  ~EvalValue() { reset(); }

  EvalValue(const EvalValue&) = delete;
  EvalValue& operator=(const EvalValue&) = delete;

  EvalValue(EvalValue&& o) noexcept : sv_(o.sv_) { o.sv_ = {T_NUMBER, 0, {0}}; }
  EvalValue& operator=(EvalValue&& o) noexcept {
    if (this != &o) {
      reset();
      sv_ = o.sv_;
      o.sv_ = {T_NUMBER, 0, {0}};
    }
    return *this;
  }

  void reset() noexcept;
  svalue_t release() noexcept {
    svalue_t out = sv_;
    sv_ = {T_NUMBER, 0, {0}};
    return out;
  }

  const svalue_t& sv() const { return sv_; }
  svalue_t& mut_sv() { return sv_; }

  static EvalValue number(LPC_INT n);
  static EvalValue undefined();
  static EvalValue real(LPC_FLOAT d);
  static EvalValue copy_from(const svalue_t* src);
  static EvalValue from_string(std::string_view s);
  static EvalValue take_malloced_string(char* buf);
  static EvalValue from_object(object_t* ob);
  static EvalValue take_array(array_t* a);
  static EvalValue take_mapping(mapping_t* m);
  static EvalValue take_buffer(buffer_t* b);

 private:
  svalue_t sv_ = {T_NUMBER, 0, {0}};
};

bool parse_expr(std::string_view src, std::shared_ptr<const ExprNode>& out, std::string& err);
bool eval_expr_ast(const ExprNode& ast, const FrameRegs* frame, EvalValue& out, std::string& err);
bool eval_expr_text(std::string_view src, const FrameRegs* frame, EvalValue& out, std::string& err);

bool eval_is_truthy(const svalue_t& sv);
bool eval_is_undefined(const svalue_t& sv);

bool parse_log_message(std::string_view tmpl, std::vector<LogPart>& out, std::string& err);
std::string format_log_message(const std::vector<LogPart>& parts, const FrameRegs* frame);

}  // namespace dbg

#endif  // DEBUGGER_EVAL_H

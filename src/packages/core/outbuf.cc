#include "base/package_api.h"

#include "packages/core/outbuf.h"

vm::Value outbuf_value(outbuffer_t* outbuf) {
  char* const s = outbuf ? outbuf->release() : nullptr;
  if (s) {
    return vm::Value::str_malloced(s);
  }
  return vm::Value::str_constant("");
}

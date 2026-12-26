#include "base/internal/outbuf.h"

#include <cstdarg>  // for va_*
#include <cstdio>   // for vsnprintf
#include <cstring>  // for memcpy
#include <utility>  // for std::exchange

#include "base/internal/rc.h"        // for CONFIG_*
#include "base/internal/log.h"       // for DEBUG_*
#include "base/internal/debugmalloc.h"  // for FREE (inside FREE_MSTR)
#include "base/internal/stats.h"        // for the string counters FREE_MSTR updates
#include "base/internal/stralloc.h"     // for new_string, extend_string, MSTR_*

LPCStringBuilder::~LPCStringBuilder() { clear(); }

LPCStringBuilder::LPCStringBuilder(LPCStringBuilder&& other) noexcept
    : size_(std::exchange(other.size_, 0)), buffer_(std::exchange(other.buffer_, nullptr)) {}

LPCStringBuilder& LPCStringBuilder::operator=(LPCStringBuilder&& other) noexcept {
  if (this != &other) {
    clear();
    size_ = std::exchange(other.size_, 0);
    buffer_ = std::exchange(other.buffer_, nullptr);
  }
  return *this;
}

void LPCStringBuilder::clear() {
  if (buffer_) {
    FREE_MSTR(buffer_);
  }
  buffer_ = nullptr;
  size_ = 0;
}

bool LPCStringBuilder::full() const {
  return size_ >= CONFIG_INT(__MAX_STRING_LENGTH__);
}

// Makes room for up to `want` more chars and returns how many fit: `want`,
// or fewer at the maximum string length (0 once it is reached).
int LPCStringBuilder::extend(int want) {
  const auto max_string_length = CONFIG_INT(__MAX_STRING_LENGTH__);

  DEBUG_CHECK(want < 0, "Negative length passed to LPCStringBuilder::extend.\n");

  int l = (want > max_string_length ? max_string_length : want);

  if (buffer_) {
    int limit = MSTR_SIZE(buffer_);
    if (l > limit - size_) {
      if (size_ == max_string_length) {
        return 0; /* TRUNCATED */
      }
      /* assume it's going to grow some more */
      int const remaining = max_string_length - size_;
      if (l >= remaining || size_ + l > max_string_length / 2) {
        limit = max_string_length;
        buffer_ = extend_string(buffer_, limit);
        return l < remaining ? l : remaining;
      }
      limit = (size_ + l) * 2;
      buffer_ = extend_string(buffer_, limit);
    }
  } else {
    buffer_ = new_string(l, "LPCStringBuilder");
    buffer_[0] = '\0';
    size_ = 0;
  }
  return l;
}

void LPCStringBuilder::append(std::string_view s) {
  int const want = s.size() > static_cast<size_t>(CONFIG_INT(__MAX_STRING_LENGTH__))
                       ? CONFIG_INT(__MAX_STRING_LENGTH__)
                       : static_cast<int>(s.size());
  int const room = extend(want);
  if (room > 0) {
    int const n = want < room ? want : room;
    memcpy(buffer_ + size_, s.data(), n);
    size_ += n;
    buffer_[size_] = '\0';
  }
}

void LPCStringBuilder::append(char c) {
  if (extend(1) > 0) {
    buffer_[size_++] = c;
    buffer_[size_] = '\0';
  }
}

static void appendv(LPCStringBuilder* sb, const char* format, va_list args) {
  char buf[LARGEST_PRINTABLE_STRING + 1];

  vsnprintf(buf, sizeof(buf), format, args);
  sb->append(std::string_view(buf));
}

void LPCStringBuilder::appendf(const char* format, ...) {
  va_list args;
  va_start(args, format);
  appendv(this, format, args);
  va_end(args);
}

void outbuf_addv(outbuffer_t* outbuf, const char* format, ...) {
  if (!outbuf) {
    return;
  }
  va_list args;
  va_start(args, format);
  appendv(outbuf, format, args);
  va_end(args);
}

char* LPCStringBuilder::reserve_tail(int want, int* got) {
  *got = extend(want);
  return buffer_ ? buffer_ + size_ : nullptr;
}

void LPCStringBuilder::commit(int n) {
  DEBUG_CHECK(n < 0 || (n > 0 && !buffer_) || (buffer_ && size_ + n > MSTR_SIZE(buffer_)),
              "LPCStringBuilder::commit past the reserved space.\n");
  size_ += n;
  if (buffer_) {
    buffer_[size_] = '\0';
  }
}

char* LPCStringBuilder::release() {
  if (!buffer_) {
    return nullptr;
  }
  char* const s = extend_string(buffer_, size_);
  buffer_ = nullptr;
  size_ = 0;
  return s;
}

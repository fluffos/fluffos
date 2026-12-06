#ifndef _OUTBUF_H_
#define _OUTBUF_H_

#include <string_view>

/*
 * LPCStringBuilder: builds text directly into a malloced LPC string.
 *
 * The storage IS the final string: a STRING_MALLOC block, with the block
 * header in front of the chars. release() hands that block over without a
 * copy, ready for an svalue (subtype STRING_MALLOC) or any other owner that
 * frees it with FREE_MSTR. Appends stop at the "maximum string length"
 * config value; text past it is dropped (sprintf checks full() to raise its
 * overflow error instead).
 *
 * One owner at a time: it is move-only, and whatever it still owns when it
 * is destroyed is freed -- including during an error() unwind, which is a
 * real C++ throw (AGENTS.md section 4). Nothing outside this class touches
 * the block, so it can never be released with a plain FREE() of the char
 * pointer (#1517).
 */
class LPCStringBuilder {
 public:
  LPCStringBuilder() = default;
  ~LPCStringBuilder();
  LPCStringBuilder(LPCStringBuilder&& other) noexcept;
  LPCStringBuilder& operator=(LPCStringBuilder&& other) noexcept;
  LPCStringBuilder(const LPCStringBuilder&) = delete;
  LPCStringBuilder& operator=(const LPCStringBuilder&) = delete;

  void append(std::string_view s);
  void append(char c);
  void appendf(const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
      __attribute__((format(printf, 2, 3)))
#endif
      ;

  // The text so far. view() and c_str() are "" when nothing was written;
  // data() is nullptr then. All three are borrowed: valid until the next
  // append or release.
  int size() const { return size_; }
  bool empty() const { return size_ == 0; }
  std::string_view view() const { return buffer_ ? std::string_view(buffer_, size_) : ""; }
  const char* c_str() const { return buffer_ ? buffer_ : ""; }
  const char* data() const { return buffer_; }
  // True once the text has reached the maximum string length.
  bool full() const;

  // In-place writing, for formatters that produce text straight into the
  // buffer: reserve_tail() makes room for up to `want` more chars (fewer at
  // the maximum string length; *got says how many) and returns where they
  // go; commit(n) then adds the n chars written there.
  char* reserve_tail(int want, int* got);
  void commit(int n);

  // Hands over the text as a malloced LPC string sized exactly, or returns
  // nullptr if nothing was written. The builder is empty afterwards. Free
  // the result with FREE_MSTR, or store it as a STRING_MALLOC svalue.
  char* release();

  // Drops the text.
  void clear();

 private:
  int extend(int want);

  int size_ = 0;
  char* buffer_ = nullptr;
};

// The historical name, and the C-style helpers most of the driver uses.
using outbuffer_t = LPCStringBuilder;

inline void outbuf_add(outbuffer_t* outbuf, const char* str) {
  if (outbuf) {
    outbuf->append(std::string_view(str));
  }
}
inline void outbuf_addchar(outbuffer_t* outbuf, char c) {
  if (outbuf) {
    outbuf->append(c);
  }
}
void outbuf_addv(outbuffer_t* outbuf, const char* format, ...)
#if defined(__GNUC__) || defined(__clang__)
    __attribute__((format(printf, 2, 3)))
#endif
    ;

#endif

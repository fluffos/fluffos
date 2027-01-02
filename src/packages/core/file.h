#ifndef FILE_H
#define FILE_H
/*
 * file.c
 */

#include <string>
#include <vector>

#include "vm/internal/base/value.h"

/* Validates path via master valid_read/valid_write. Returns an owned string
 * Value (leading '/' stripped; empty becomes ".") on allow, or a non-string
 * Value on deny. The returned Value keeps the path alive for its lifetime --
 * callers that need the C string across another apply hold the Value, not a
 * pointer into a shared slot. */
vm::Value check_valid_path(const char*, object_t*, const char* const, int);
void dump_file_descriptors(outbuffer_t*);

char* read_file(const char*, LPC_INT, LPC_INT, size_t* out_len = nullptr);
/* read_file()'s file work without any LPC state, for async_read_file(): see
 * file.cc. */
const char* read_file_text(const char* real_file, LPC_INT start, LPC_INT lines, int max_size,
                           char* buff, size_t* out_len, const char** why);
/* The string read_file()/read_bytes() hand to LPC: takes over malloced `str`
 * (text ends at the first NUL within `cap`) and makes it valid UTF-8. */
vm::Value file_text_value(char* str, size_t cap);
char* read_bytes(const char*, LPC_INT, LPC_INT, int*);
int write_file(const char*, const char*, int);
int write_bytes(const char*, LPC_INT, const char*, int);
array_t* get_dir(const char*, int);

/* One get_dir() result entry: size is -2 for a directory. */
struct DirEntry {
  std::string name;
  LPC_INT size;
  LPC_INT mtime;
};
/* get_dir()'s two halves, shared with async_get_dir() so both return the
 * same thing. scan_dir() lists `path` (already through check_valid_path())
 * as get_dir() would -- trailing '/' lists the directory, a bare name is one
 * entry, '*' and '?' match -- and returns false where get_dir() returns 0.
 * It touches no LPC state, so a worker thread may run it.
 * dir_entries_to_array() builds the LPC result (main thread only): names, or
 * ({ name, size, mtime }) arrays when flags is -1. */
bool scan_dir(const char* path, int flags, int max_entries, std::vector<DirEntry>* out);
array_t* dir_entries_to_array(const std::vector<DirEntry>& entries, int flags);
int tail(char*);
int file_size(const char*);
int copy_file(const char*, const char*);
int do_rename(const char*, const char*, int);
int remove_file(const char*);

#endif

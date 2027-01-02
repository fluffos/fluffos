/*
 * file: file.c
 * description: handle all file based efuns
 */
#include "base/package_api.h"

#include "base/internal/tracing.h"
#include "include/file.h"  // LPC-visible write flags
#include "packages/core/file.h"

#include <algorithm>
#include <climits>
#include <iostream>
#include <string>
#include <cerrno>
#if HAVE_DIRENT_H
#include <dirent.h>
#define NAMLEN(dirent) strlen((dirent)->d_name)
#else
#define dirent direct
#define NAMLEN(dirent) (dirent)->d_namlen
#if HAVE_SYS_NDIR_H
#include <sys/ndir.h>
#endif
#if HAVE_SYS_DIR_H
#include <sys/dir.h>
#endif
#if HAVE_NDIR_H
#include <ndir.h>
#endif
#endif
#ifdef HAVE_SYS_STAT_H
#include <sys/stat.h>
#endif
#ifdef HAVE_SYS_FILIO_H
#include <sys/filio.h>
#endif
#ifdef HAVE_SYS_SOCKIO_H
#include <sys/sockio.h>
#endif
#ifdef HAVE_SYS_MKDEV_H
#include <sys/mkdev.h>
#endif
#include <fcntl.h>
#include <sstream>
#include <unistd.h>
#ifdef HAVE_ZLIB
#include <zlib.h>
#endif

#include "base/internal/strutils.h"
#include "ghc/filesystem.hpp"
namespace fs = ghc::filesystem;

/*
 * Credits for some of the code below goes to Free Software Foundation
 * Copyright (C) 1990 Free Software Foundation, Inc.
 * See the GNU General Public License for more details.
 */
#ifndef S_ISDIR
#define S_ISDIR(m) (((m) & S_IFMT) == S_IFDIR)
#endif

#ifndef S_ISREG
#define S_ISREG(m) (((m) & S_IFMT) == S_IFREG)
#endif

#ifndef S_ISCHR
#define S_ISCHR(m) (((m) & S_IFMT) == S_IFCHR)
#endif

#ifndef S_ISBLK
#define S_ISBLK(m) (((m) & S_IFMT) == S_IFBLK)
#endif

/* Windows open() translates CRLF unless asked not to; POSIX has no such flag. */
#ifndef O_BINARY
#define O_BINARY 0
#endif

#ifdef _WIN32
#define lstat(x, y) stat(x, y)
#define link(x, y) ((-1))
#define OS_mkdir(x, y) mkdir(x)
#else
#define OS_mkdir(x, y) mkdir(x, y)
#endif

static int match_string(char* /*match*/, char* /*str*/);
static int do_move(const char* from, const char* to, int flag);

enum { MAX_LINES = 50 };

static LPC_INT dir_entry_size(const struct stat* st) {
  return (st->st_mode & S_IFDIR) ? -2 : st->st_size;
}

/*
 * List files in directory. This function do same as standard list_files did,
 * but instead writing files right away to user this returns an array
 * containing those files. Actually most of code is copied from list_files()
 * function.
 * Differences with list_files:
 *
 *   - file_list("/w"); returns ({ "w" })
 *
 *   - file_list("/w/"); and file_list("/w/."); return contents of directory
 *     "/w"
 *
 *   - file_list("/");, file_list("."); and file_list("/."); return contents
 *     of directory "/"
 *
 * With second argument equal to non-zero, instead of returning an array
 * of strings, the function will return an array of arrays about files.
 * The information in each array is supplied in the order:
 *    name of file,
 *    size of file,
 *    last update of file.
 *
 * The listing is split in two so async_get_dir() returns exactly what
 * get_dir() does: scan_dir() does the filesystem work and touches no LPC
 * state (it runs on an async worker thread), dir_entries_to_array() builds
 * the LPC value on the main thread.
 */
/* WIN32 should be fixed to do this correctly (i.e. no ifdefs for it) */
enum { MAX_FNAME_SIZE = 255, MAX_PATH_LEN = 1024 };
bool scan_dir(const char* path, int flags, int max_entries, std::vector<DirEntry>* out) {
  int count = 0;
  DIR* dirp;
  int namelen, do_match = 0;

  struct dirent* de;
  struct stat st;
  char* endtemp;
  char temppath[MAX_FNAME_SIZE + MAX_PATH_LEN + 2];
  char regexppath[MAX_FNAME_SIZE + MAX_PATH_LEN + 2];
  char* p;

  out->clear();
  memset(&st, 0, sizeof(st));

  if (strlen(path) < 2) {
    temppath[0] = path[0] ? path[0] : '.';
    temppath[1] = '\000';
    p = temppath;
  } else {
    strncpy(temppath, path, MAX_FNAME_SIZE + MAX_PATH_LEN + 1);
    temppath[MAX_FNAME_SIZE + MAX_PATH_LEN + 1] = '\0';

    /*
     * If path ends with '/' or "/." remove it
     */
    if ((p = strrchr(temppath, '/')) == nullptr) {
      p = temppath;
    }
    if (p[0] == '/' && ((p[1] == '.' && p[2] == '\0') || p[1] == '\0')) {
      *p = '\0';
    }
  }

#ifndef _WIN32
  /* Open first and inspect via dirfd()/fstatat() to avoid a stat()->opendir()
   * TOCTOU window on temppath. */
  dirp = opendir(temppath);
  if (dirp != nullptr) {
    if (*p != '\0' && strcmp(temppath, ".") != 0) {
      int const dfd = dirfd(dirp);
      if (dfd < 0 || fstat(dfd, &st) < 0) {
        closedir(dirp);
        return false;
      }
      closedir(dirp);
      if (*p == '/' && *(p + 1) != '\0') {
        p++;
      }
      out->push_back({p, dir_entry_size(&st), static_cast<LPC_INT>(st.st_mtime)});
      return true;
    }
  } else {
    int const open_err = errno;
    if (*p == '\0') {
      return false;
    }
    if (p != temppath) {
      strcpy(regexppath, p + 1);
      *p = '\0';
    } else {
      strcpy(regexppath, p);
      strcpy(temppath, ".");
    }
    if ((dirp = opendir(temppath)) == nullptr) {
      return false;
    }
    if (open_err == ENOTDIR) {
      int const dfd = dirfd(dirp);
      if (dfd < 0 || fstatat(dfd, regexppath, &st, 0) < 0) {
        closedir(dirp);
        return false;
      }
      closedir(dirp);
      out->push_back({regexppath, dir_entry_size(&st), static_cast<LPC_INT>(st.st_mtime)});
      return true;
    }
    do_match = 1;
  }
#else
  if (stat(temppath, &st) < 0) {
    if (*p == '\0') {
      return false;
    }
    if (p != temppath) {
      strcpy(regexppath, p + 1);
      *p = '\0';
    } else {
      strcpy(regexppath, p);
      strcpy(temppath, ".");
    }
    do_match = 1;
  } else if (*p != '\0' && strcmp(temppath, ".") != 0) {
    if (*p == '/' && *(p + 1) != '\0') {
      p++;
    }
    out->push_back({p, dir_entry_size(&st), static_cast<LPC_INT>(st.st_mtime)});
    return true;
  }
  if ((dirp = opendir(temppath)) == nullptr) {
    return false;
  }
#endif
  endtemp = temppath + strlen(temppath);

  // Append '/' only if it fits (leaving room for the terminator); the
  // directory path can be up to MAX_FNAME_SIZE+MAX_PATH_LEN long.
  if ((size_t)(endtemp - temppath) + 2 <= sizeof(temppath)) {
    *endtemp++ = '/';
    *endtemp = '\0';
  }

  for (de = readdir(dirp); de && count < max_entries; de = readdir(dirp)) {
    namelen = strlen(de->d_name);
    if (!do_match && (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)) {
      continue;
    }
    if (do_match && !match_string(regexppath, de->d_name)) {
      continue;
    }
    if (flags == -1) {
      /*
       * We'll have to .... sigh.... stat() the file to get some add'tl
       * info.
       */
#ifndef _WIN32
      int const dfd = dirfd(dirp);
      if (dfd < 0 || fstatat(dfd, de->d_name, &st, 0) != 0) {
        memset(&st, 0, sizeof(st));
      }
#else
      size_t const avail = sizeof(temppath) - (size_t)(endtemp - temppath);
      if (namelen < avail) {
        memcpy(endtemp, de->d_name, namelen + 1);
        if (stat(temppath, &st) != 0) {
          memset(&st, 0, sizeof(st));
        }
      } else {
        // Combined path too long to form; can't stat it, report zeroed info.
        memset(&st, 0, sizeof(st));
      }
#endif
    }
    out->push_back({std::string(de->d_name, namelen), dir_entry_size(&st),
                    static_cast<LPC_INT>(st.st_mtime)});
    count++;
  }
  closedir(dirp);
  /* Sort the names. */
  std::sort(out->begin(), out->end(),
            [](const DirEntry& x, const DirEntry& y) { return strcmp(x.name.c_str(), y.name.c_str()) < 0; });
  return true;
}

array_t* dir_entries_to_array(const std::vector<DirEntry>& entries, int flags) {
  if (flags == -1 && !entries.empty() && CONFIG_INT(__MAX_ARRAY_SIZE__) < 3) {
    error("Illegal array size.\n");
  }
  array_t* v = allocate_empty_array(entries.size());

  for (size_t i = 0; i < entries.size(); i++) {
    const DirEntry& e = entries[i];
    svalue_t* vp = &v->item[i];
    char* name = new_string(e.name.size(), "encode_stat");
    memcpy(name, e.name.c_str(), e.name.size() + 1);

    if (flags == -1) {
      array_t* info = allocate_empty_array(3);

      info->item[0].type = T_STRING;
      info->item[0].subtype = STRING_MALLOC;
      info->item[0].u.string = name;
      info->item[1].type = T_NUMBER;
      info->item[1].subtype = 0;
      info->item[1].u.number = e.size;
      info->item[2].type = T_NUMBER;
      info->item[2].subtype = 0;
      info->item[2].u.number = e.mtime;
      vp->type = T_ARRAY;
      vp->u.arr = info;
    } else {
      vp->type = T_STRING;
      vp->subtype = STRING_MALLOC;
      vp->u.string = name;
    }
  }
  return v;
}

array_t* get_dir(const char* path, int flags) {
  if (!path) {
    return nullptr;
  }

  vm::Value pathv = check_valid_path(path, current_object, "stat", 0);

  if (!pathv.is(T_STRING)) {
    return nullptr;
  }

  std::vector<DirEntry> entries;
  if (!scan_dir(pathv->u.string, flags, CONFIG_INT(__MAX_ARRAY_SIZE__), &entries)) {
    return nullptr;
  }
  return dir_entries_to_array(entries, flags);
}

int remove_file(const char* path) {
  vm::Value pathv = check_valid_path(path, current_object, "remove_file", 1);

  if (!pathv.is(T_STRING)) {
    return 0;
  }
  path = pathv->u.string;
  if (unlink(path) == -1) {
    return 0;
  }
  return 1;
}

/*
 * Append string to file. Return 0 for failure, otherwise 1.
 */
int write_file(const char* file, const char* str, int flags) {
  FILE* f;
#ifdef HAVE_ZLIB
  gzFile gf;
#else
  if (flags & WRITE_GZIP) {
    error("write_file: compressed writes are not available on this driver build.\n");
  }
#endif

  vm::Value filev = check_valid_path(file, current_object, "write_file", 1);
  if (!filev.is(T_STRING)) {
    return 0;
  }
  file = filev->u.string;
#ifdef HAVE_ZLIB
  if (flags & WRITE_GZIP) {
    gf = gzopen(file, (flags & WRITE_OVERWRITE) ? "wb" : "ab");
    if (!gf) {
      error("Wrong permissions for opening file /%s for %s.\n\"%s\"\n", file,
            (flags & WRITE_OVERWRITE) ? "overwrite" : "append", strerror(errno));
    }
    auto const len = strlen(str);
    int const written = len > 0 ? gzwrite(gf, str, len) : 0;
    // gzwrite() returns 0 on error, gzclose() flushes the deflate stream and
    // can fail on its own (a full disk shows up here, not in gzwrite).
    bool ok = (written == static_cast<int>(len));
    if (gzclose(gf) != Z_OK) {
      ok = false;
    }
    if (!ok) {
      debug_perror("write_file", file);
      return 0;
    }
    return 1;
  }
#endif
  f = fopen(file, (flags & WRITE_OVERWRITE) ? "wb" : "ab");
  if (f == nullptr) {
    error("Wrong permissions for opening file /%s for %s.\n\"%s\"\n", file,
          (flags & WRITE_OVERWRITE) ? "overwrite" : "append", strerror(errno));
  }
  auto const len = strlen(str);
  // A short fwrite() or a failing fclose() (the buffered data is flushed
  // there) both mean the file on disk does not hold what we were handed.
  bool ok = (len == 0 || fwrite(str, len, 1, f) == 1);
  if (fclose(f) != 0) {
    ok = false;
  }
  if (!ok) {
    debug_perror("write_file", file);
    return 0;
  }
  return 1;
}

/* Reads file, starting from line of "start", with maximum lines of "lines".
 * Returns a malloced_string.
 *
 * start/lines (and the offsets/lengths of read_bytes/write_bytes below) are
 * LPC ints: narrowing them to int would wrap 0x100000002 back to line 2.
 */
char* read_file(const char* file, LPC_INT start, LPC_INT lines, size_t* out_len) {
  const auto read_file_max_size = static_cast<int>(
      std::clamp<LPC_INT>(CONFIG_INT(__MAX_READ_FILE_SIZE__), 0, INT_MAX / 2));

  if (lines < 0) {
    debug(file, "read_file: trying to read negative lines: %" LPC_INT_FMTSTR_P, lines);
    return nullptr;
  }

  vm::Value real_filev = check_valid_path(file, current_object, "read_file", 0);
  if (!real_filev.is(T_STRING)) {
    return nullptr;
  }

  /* Sized for the limit in force; the limit can be raised at run time
     (set_config()), and read_file_text() reads up to twice the limit it is
     given, so the buffer has to grow with it. */
  static char* the_buff = nullptr;
  static LPC_INT the_buff_limit = 0;
  if (!the_buff || read_file_max_size > the_buff_limit) {
    if (the_buff) {
      FREE(the_buff);
      the_buff = nullptr;
    }
    the_buff = reinterpret_cast<char*>(
        DMALLOC(2 * static_cast<size_t>(read_file_max_size) + 1, TAG_PERMANENT, "read_file: theBuff"));
    the_buff_limit = read_file_max_size;
  }

  const char* why = nullptr;
  const char* text =
      read_file_text(real_filev->u.string, start, lines, read_file_max_size, the_buff, &why);
  if (!text) {
    debug(file, "read_file: %s: %s.\n", why, file);
    return nullptr;
  }
  size_t const len = strnlen(text, static_cast<size_t>(read_file_max_size));
  char* res = new_string(len, "read_file: result");
  memcpy(res, text, len);
  res[len] = '\0';
  if (out_len) {
    *out_len = len;
  }
  return res;
}

/*
 * read_file()'s file work, shared with async_read_file() so both return the
 * same text. `real_file` has been through check_valid_path(); `buff` holds
 * 2 * max_size + 1 bytes. Returns the NUL-terminated text, which lies inside
 * `buff`, or nullptr with *why saying what went wrong. Touches no LPC state,
 * so a worker thread may run it on a buffer of its own.
 */
const char* read_file_text(const char* real_file, LPC_INT start, LPC_INT lines, int max_size,
                           char* buff, const char** why) {
  if (max_size < 0) {
    *why = "invalid max size";
    return nullptr;
  }
  const int read_file_max_size = std::min(max_size, INT_MAX / 2);
  char* const the_buff = buff;

  if (lines < 0) {
    *why = "trying to read negative lines";
    return nullptr;
  }

  try {
    auto fs_real_file = fs::u8path(real_file);

    /*
     * file doesn't exist, or is really a directory
     */
    if (!fs::exists(fs_real_file) || fs::is_directory(fs_real_file)) {
      *why = "no such file";
      return nullptr;
    }

    if (fs::is_empty(fs_real_file)) {
      /* zero length file */
      the_buff[0] = '\0';
      return the_buff;
    }

  } catch (fs::filesystem_error& err) {
    *why = "filesystem error";
    return nullptr;
  }

  if (read_file_max_size == 0) {
    *why = "read error";
    return nullptr;
  }

  // With zlib, reads go through gzopen, which transparently decompresses
  // .gz content and passes plain files through; without it, plain stdio.
#ifdef HAVE_ZLIB
  gzFile f = gzopen(real_file, "rb");
#else
  FILE* f = fopen(real_file, "rb");
#endif

  if (f == nullptr) {
    *why = "fail to open";
    return nullptr;
  }

#ifdef HAVE_ZLIB
  int const total_bytes_read = gzread(f, (void*)the_buff, 2 * read_file_max_size);
  gzclose(f);
#else
  int const total_bytes_read = fread(the_buff, 1, 2 * read_file_max_size, f);
  fclose(f);
#endif

  if (total_bytes_read <= 0) {
    *why = "read error";
    return nullptr;
  }
  the_buff[total_bytes_read] = '\0';
  const char* ptr_start = the_buff;

  if (start > 1) {
    // skip forward until the "start"-th line
    while (start > 1 && ptr_start < the_buff + total_bytes_read) {
      if (*ptr_start == '\0') {
        *why = "file contains '\\0'";
        return nullptr;
      }
      if (*ptr_start == '\n') {
        start--;
      }
      ptr_start++;
    }

    // not found
    if (start > 1) {
      *why = "reached EOF searching for start";
      return nullptr;
    }
  } else if (start < 0) {
    // move backwards from end by "start"-th lines
    ptr_start += total_bytes_read - 1;

    // account for non-POSIX line endings at end of file, if not POSIX then
    // move pointer forward so decrementing doesn't clip the last character
    if (*ptr_start != '\n') ptr_start++;

    while (start < 0 && ptr_start > the_buff) {
      ptr_start--;
      if (*ptr_start == '\0') {
        *why = "file contains '\\0'";
        return nullptr;
      }
      if (*ptr_start == '\n') {
        start++;
      }
      // move pointer past '\n' if we have enough lines
      if (!start) {
        ptr_start++;
      }
    }

    if (start < 0) {
      ptr_start = the_buff;
    }
  }

  char* ptr_end = (char*)the_buff + total_bytes_read;

  if (lines > 0) {
    // continue searching forward for "lines" of '\n'
    ptr_end = (char*)ptr_start;
    while (lines > 0 && ptr_end <= the_buff + total_bytes_read) {
      if (*ptr_end++ == '\n') {
        lines--;
      }
    }
  }

  // Truncate result to read_file_max_size
  if (ptr_end > ptr_start + read_file_max_size) {
    ptr_end = (char*)ptr_start + read_file_max_size;
  }

  // The forward line search can post-increment ptr_end one past the last byte
  // read (to the_buff + total_bytes_read + 1) when it runs off the end without
  // finding enough newlines. Clamp to the terminator slot so the '\0' below
  // stays inside the 2*max+1 byte buffer instead of writing one past it.
  if (ptr_end > the_buff + total_bytes_read) {
    ptr_end = the_buff + total_bytes_read;  // the_buff is already char*
  }

  *ptr_end = '\0';

  if (strchr(ptr_start, '\r') != nullptr) {
    // Deal with CRLF: drop the '\r' of each "\r\n", in place.
    char* out = const_cast<char*>(ptr_start);
    for (const char* in = ptr_start; *in; in++) {
      if (in[0] == '\r' && in[1] == '\n') {
        continue;
      }
      *out++ = *in;
    }
    *out = '\0';
  }
  return ptr_start;
}

char* read_bytes(const char* file, LPC_INT start, LPC_INT len, int* rlen) {
  const auto max_byte_transfer = CONFIG_INT(__MAX_BYTE_TRANSFER__);

  struct stat st;
  FILE* fptr;
  char* str;
  LPC_INT size;

  if (len < 0) {
    return nullptr;
  }
  vm::Value filev = check_valid_path(file, current_object, "read_bytes", 0);
  if (!filev.is(T_STRING)) {
    return nullptr;
  }
  file = filev->u.string;
  fptr = fopen(file, "rb");
  if (fptr == nullptr) {
    return nullptr;
  }
  if (fstat(fileno(fptr), &st) == -1) {
    fatal("Could not stat an open file.\n");
  }
  size = st.st_size;
  if (start < 0) {
    start = size + start;
  }

  if (len == 0) {
    len = size;
  }
  if (len > max_byte_transfer) {
    fclose(fptr);
    error("Transfer exceeded maximum allowed number of bytes.\n");
    return nullptr;
  }
  /* a start still negative after counting back from the end used to fail
   * in fseek(); refuse it here, before fseek()'s long can narrow it */
  if (start >= size || start < 0) {
    fclose(fptr);
    return nullptr;
  }
  if (len > size - start) {
    len = (size - start);
  }

  if (fseek(fptr, start, 0) < 0) {
    fclose(fptr);
    return nullptr;
  }

  str = new_string(len, "read_bytes: str");

  size = fread(str, 1, len, fptr);

  fclose(fptr);

  if (size <= 0) {
    FREE_MSTR(str);
    return nullptr;
  }
  /*
   * The string has to end to '\0'!!!
   */
  str[size] = '\0';

  *rlen = size;
  return str;
}

int write_bytes(const char* file, LPC_INT start, const char* str, int theLength) {
  const auto max_byte_transfer = CONFIG_INT(__MAX_BYTE_TRANSFER__);

  struct stat st;
  LPC_INT size;
  FILE* fptr;

  vm::Value filev = check_valid_path(file, current_object, "write_bytes", 1);

  if (!filev.is(T_STRING)) {
    return 0;
  }
  file = filev->u.string;
  if (theLength > max_byte_transfer) {
    return 0;
  }
  /* Append mode can't change existing data, fopen()'s "r+" won't create a
   * missing file and "w"/"w+" truncate an existing one. Picking between the
   * last two with a stat() first races with the file appearing or vanishing
   * in between, so create-without-truncate in one open() instead. */
  int const fd = open(file, O_RDWR | O_CREAT | O_BINARY, 0666);
  if (fd == -1) {
    return 0;
  }
  fptr = fdopen(fd, "r+b");
  if (fptr == nullptr) {
    close(fd);
    return 0;
  }
  if (fstat(fileno(fptr), &st) == -1) {
    fatal("Could not stat an open file.\n");
  }
  size = st.st_size;
  if (start < 0) {
    start = size + start;
  }
  if (start < 0 || start > size) {
    fclose(fptr);
    return 0;
  }
  if (fseek(fptr, start, 0) < 0) {
    fclose(fptr);
    return 0;
  }
  size = fwrite(str, 1, theLength, fptr);

  // fclose() flushes; a write error can surface only here.
  if (fclose(fptr) != 0) {
    debug_perror("write_bytes", file);
    return 0;
  }

  if (size <= 0) {
    return 0;
  }
  return 1;
}

int file_size(const char* file) {
  struct stat st;
  long ret;

  vm::Value filev = check_valid_path(file, current_object, "file_size", 0);
  if (!filev.is(T_STRING)) {
    return -1;
  }
  file = filev->u.string;

  if (stat(file, &st) == -1) {
    ret = -1;
  } else if (S_IFDIR & st.st_mode) {
    ret = -2;
  } else {
    ret = st.st_size;
  }

  return ret;
}

/*
 * Check that a path to a file is valid for read or write.
 * This is done by functions in the master object.
 * The path is always treated as an absolute path, and is returned without
 * a leading '/'.
 * If the path was '/', then '.' is returned.
 * The returned Value owns the path string for its lifetime; deny is a
 * non-string Value. Callers that need the C string across another apply
 * keep the Value in scope (no shared apply_ret_value / from_sv slot).
 */
static vm::Value normalized_path_value(const char* path) {
  if (path[0] == '/') {
    path++;
  }
  if (path[0] == '\0') {
    path = ".";
  }
  if (!legal_path(path)) {
    return vm::Value::undefined();
  }
  return vm::Value::str_copy(path);
}

vm::Value check_valid_path(const char* path, object_t* call_object, const char* const call_fun,
                           int writeflg) {
  if (!master_ob && !call_object) {
    // early startup, ignore security
    return normalized_path_value(path);
  }

  if (call_object == nullptr || call_object->flags & O_DESTRUCTED) {
    return vm::Value::undefined();
  }

  /* No master, no such apply, or an error in it: v is not ok() and reads as
   * null below, which allows the path unchanged (as it always has). */
  vm::CallResult r = vm::Call(vm::Value::str_copy(path), vm::Value::object(call_object),
                              vm::Value::str_constant(call_fun))
                         .safe_apply_master(writeflg ? APPLY_VALID_WRITE : APPLY_VALID_READ);
  svalue_t* v = r.get();

  if (v && v->type == T_NUMBER && v->u.number == 0) {
    return vm::Value::undefined();
  }
  /* An async valid_read()/valid_write() hands back a promise the instant its
   * body parks -- before it has decided anything. Everything below treats a
   * non-string, non-zero return as "allow", so without this a promise is a
   * silent grant. Deny instead: the driver is the caller here and has nowhere
   * to await, so there is no answer yet, and no answer must not mean yes.
   *
   * define_new_function() refuses `async` on these names outright, but that
   * check keys on the DECLARATION and so cannot see an ordinary valid_read()
   * that returns the result of an async call. This is the backstop that
   * actually closes the hole. */
  if (v && v->type == T_PROMISE) {
    debug_message(
        "%s: %s returned a promise -- an apply cannot be async, and a pending answer is not a "
        "grant. Denying.\n",
        call_fun, writeflg ? "valid_write" : "valid_read");
    return vm::Value::undefined();
  }
  if (v && v->type == T_STRING) {
    return normalized_path_value(v->u.string);
  }
  return normalized_path_value(path);
}

static int match_string(char* match, char* str) {
  int i;

again:
  if (*str == '\0' && *match == '\0') {
    return 1;
  }
  switch (*match) {
    case '?':
      if (*str == '\0') {
        return 0;
      }
      str++;
      match++;
      goto again;
    case '*':
      match++;
      if (*match == '\0') {
        return 1;
      }
      for (i = 0; str[i] != '\0'; i++) {
        if (match_string(match, str + i)) {
          return 1;
        }
      }
      return 0;
    case '\0':
      return 0;
    case '\\':
      match++;
      if (*match == '\0') {
        return 0;
      }
    /* Fall through ! */
    default:
      if (*match == *str) {
        match++;
        str++;
        goto again;
      }
      return 0;
  }
}

static struct stat to_stats, from_stats;

/* Move FROM onto TO.  Handles cross-filesystem moves.
   If TO is a directory, FROM must be also.
   Return 0 if successful, 1 if an error occurred.  */

#ifdef F_RENAME
static int do_move(const char* from, const char* to, int flag) {
  if (lstat(from, &from_stats) != 0) {
    error("/%s: lstat failed\n", from);
    return 1;
  }
  if (lstat(to, &to_stats) == 0) {
#ifdef __WIN32
    if (strcmp(from, to) == 0) {
#else
    if (from_stats.st_dev == to_stats.st_dev && from_stats.st_ino == to_stats.st_ino) {
#endif
      error("`/%s' and `/%s' are the same file", from, to);
      return 1;
    }
    if (S_ISDIR(to_stats.st_mode)) {
      error("/%s: cannot overwrite directory", to);
      return 1;
    }
  } else if (errno != ENOENT) {
    error("/%s: unknown error\n", to);
    return 1;
  }
  if (flag == F_RENAME) {
    std::error_code error_code;
    fs::rename(from, to, error_code);
    if (!error_code) {
      return 0;
    }
  }
#ifdef F_LINK
  else if (flag == F_LINK) {
    if (link(from, to) == 0) {
      return 0;
    }
  }
#endif

  if (errno != EXDEV) {
    if (flag == F_RENAME) {
      error("cannot move `/%s' to `/%s'\n", from, to);
    } else {
      error("cannot link `/%s' to `/%s'\n", from, to);
    }
    return 1;
  }
  /* rename failed on cross-filesystem link.  Copy the file instead. */
  if (flag == F_RENAME) {
    // copy_file() returns 1 on success and a negative value on failure (see
    // docs/efun/filesystem/cp.md); `if (copy_file(...))` was truthy on
    // *both* outcomes, so a cross-filesystem rename() always reported
    // failure here -- even after a successful copy -- and skipped the
    // unlink() below, leaving the source file behind as a duplicate.
    //
    // Snapshot before copy_file(): it runs its own valid_read/valid_write
    // applies. The caller's path Values keep the strings alive across that,
    // but unlink still needs a stable C string after copy_file returns.
    //
    // A std::string, not a fixed buffer: LPC paths are not length-bounded here,
    // and a truncated copy would make unlink() remove a different file from the
    // one that was just copied (and that valid_write() approved).
    std::string const from_copy(from);

    if (copy_file(from, to) < 0) {
      return 1;
    }
    if (unlink(from_copy.c_str())) {
      error("cannot remove `/%s'", from_copy.c_str());
      return 1;
    }
  }
#ifdef F_LINK
  else if (flag == F_LINK) {
    if (symlink(from, to) == 0) { /* symbolic link */
      return 0;
    }
    error("cannot link `/%s' to `/%s'\n", from, to);
    return 1;
  }
#endif
  return 0;
}
#endif

void debug_perror(const char* what, const char* file) {
  if (file) {
    debug_message("System Error: %s:%s:%s\n", what, file, strerror(errno));
  } else {
    debug_message("System Error: %s:%s\n", what, strerror(errno));
  }
}

/*
 * do_rename is used by the efun rename. It is basically a combination
 * of the unix system call rename and the unix command mv.
 */

#ifdef F_RENAME
int do_rename(const char* fr, const char* t, int flag) {
  const char* from;
  const char* to;
  char newfrom[MAX_FNAME_SIZE + MAX_PATH_LEN + 2];
  int flen;

  /*
   * important that the same write access checks are done for link() as are
   * done for rename().  Otherwise all kinds of security problems would
   * arise (e.g. creating links to files in protected directories and then
   * modifying the protected file by modifying the linked file). The idea
   * is prevent linking to a file unless the person doing the linking has
   * permission to move the file.
   */
  vm::Value from_v = check_valid_path(fr, current_object, "rename", 1);
  if (!from_v.is(T_STRING)) {
    return 1;
  }
  from = from_v->u.string;

  vm::Value to_v = check_valid_path(t, current_object, "rename", 1);
  if (!to_v.is(T_STRING)) {
    return 1;
  }
  to = to_v->u.string;
  if (!strlen(to) && !strcmp(t, "/")) {
    to = "./";
  }

  /* Strip trailing slashes */
  flen = strlen(from);
  if (flen > 1 && from[flen - 1] == '/') {
    const char* p = from + flen - 2;
    int n;

    while (*p == '/' && (p > from)) {
      p--;
    }
    n = p - from + 1;
    memcpy(newfrom, from, n);
    newfrom[n] = 0;
    from = newfrom;
  }

  if (file_size(to) == -2) {
    /* Target is a directory; build full target filename. */
    const char* cp;
    char newto[MAX_FNAME_SIZE + MAX_PATH_LEN + 2];

    cp = strrchr(from, '/');
    if (cp) {
      cp++;
    } else {
      cp = from;
    }

    sprintf(newto, "%s/%s", to, cp);
    return do_move(from, newto, flag);
  }
  return do_move(from, to, flag);
}
#endif /* F_RENAME */

int copy_file(const char* from, const char* to) {
  vm::Value from_v = check_valid_path(from, current_object, "move_file", 0);
  if (!from_v.is(T_STRING)) {
    return -1;
  }
  from = from_v->u.string;

  vm::Value to_v = check_valid_path(to, current_object, "move_file", 1);
  if (!to_v.is(T_STRING)) {
    return -2;
  }
  to = to_v->u.string;

  if (lstat(from, &from_stats) != 0) {
    error("/%s: lstat failed\n", from);
    return 1;
  }
  if (lstat(to, &to_stats) == 0) {
#ifdef __WIN32
    if (!strcmp(from, to)) {
#else
    if (from_stats.st_dev == to_stats.st_dev && from_stats.st_ino == to_stats.st_ino) {
#endif
      error("`/%s' and `/%s' are the same file", from, to);
      return 1;
    }
  } else if (errno != ENOENT) {
    error("/%s: unknown error\n", to);
    return 1;
  }

  if (file_size(to) == -2) {
    /* Target is a directory; build full target filename. */
    const char* cp;
    char newto[MAX_FNAME_SIZE + MAX_PATH_LEN + 2];

    cp = strrchr(from, '/');
    if (cp) {
      cp++;
    } else {
      cp = from;
    }
    sprintf(newto, "%s/%s", to, cp);
    return copy_file(from, newto);
  }

  std::error_code error_code;
  auto base = fs::current_path();
  fs::copy_file(base / from, base / to, fs::copy_options::overwrite_existing, error_code);

  if (error_code) {
    debug_message("Error copying file from /%s to /%s, Error: %s", from, to,
                  error_code.message().c_str());
    return -1;
  }

  return 1;
}

#ifdef F_CP
vm::Value f_cp(vm::EfunArgs&, vm::StringArg from, vm::StringArg to) {
  int i = copy_file(from.c_str(), to.c_str());
  return i;
}
#endif

#ifdef F_FILE_SIZE
vm::Value f_file_size(vm::EfunArgs&, vm::StringArg file) {
  LPC_INT i = file_size(file.c_str());

  // cross platform fix
#ifdef _WIN32
  auto const len = file.size();
  if (i == -1 && len > 0 && file.c_str()[len - 1] == '/') {
    std::string const trimmed(file.c_str(), len - 1);
    if (file_size(trimmed.c_str()) == -2) {
      i = -2;
    }
  }
#endif

  return i;
}
#endif

#ifdef F_GET_DIR
vm::Value f_get_dir(vm::EfunArgs&, vm::StringArg path, LPC_INT flags) {
  array_t* vec = get_dir(path.c_str(), flags);
  if (vec) {
    return vm::Value::refed(vec);
  }
  return 0;
}
#endif

#ifdef F_LINK
vm::Value f_link(vm::EfunArgs&, vm::StringArg from, vm::StringArg to) {
  int i;

  vm::CallResult ret = vm::Call(from.copy(), to.copy()).apply_master(APPLY_VALID_LINK);
  if (master_approved(ret, "valid_link")) {
    i = do_rename(from.c_str(), to.c_str(), F_LINK);
  } else {
    i = 0;
  }
  return i;
}
#endif /* F_LINK */

#ifdef F_MKDIR
vm::Value f_mkdir(vm::EfunArgs&, vm::StringArg dir) {
  vm::Value pathv = check_valid_path(dir.c_str(), current_object, "mkdir", 1);
  if (!pathv.is(T_STRING) || OS_mkdir(pathv->u.string, 0770) == -1) {
    return 0;
  }
  return 1;
}
#endif

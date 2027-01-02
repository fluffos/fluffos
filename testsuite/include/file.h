// Mudlib copy of src/include/file.h. Keep the two files in sync.
// Flags for write_file() and async_write(). Combine them with |.
// Shared with mudlibs: copy this header into the mudlib include dir.
#ifndef SRC_INCLUDE_FILE_H_
#define SRC_INCLUDE_FILE_H_

#define WRITE_APPEND 0     // add to the end of the file
#define WRITE_OVERWRITE 1  // replace the file's contents
#define WRITE_GZIP 2       // write the data gzip-compressed

#endif  // SRC_INCLUDE_FILE_H_

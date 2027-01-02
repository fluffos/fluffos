/* buffer.h by John Garnett, 1993/11/07 */

/* It is usually better to include "lpc_incl.h" instead of including this
   directly */

#ifndef _BUFFER_H_
#define _BUFFER_H_

#include "vm/internal/base/number.h"

struct buffer_t {
  /* first two elements of struct must be 'ref' followed by 'size' */
  uint32_t ref;
  unsigned int size;
#ifdef DEBUGMALLOC_EXTENSIONS
  unsigned short extra_ref;
#endif
  unsigned char item[1];
};

/*
 * buffer.c
 */
extern buffer_t null_buf;

buffer_t* null_buffer(void);
void free_buffer(buffer_t*);
buffer_t* allocate_buffer(LPC_INT);
buffer_t* try_allocate_buffer(LPC_INT);
int write_buffer(buffer_t*, LPC_INT, const char*, int);
char* read_buffer(buffer_t*, LPC_INT, LPC_INT, int*);

#endif

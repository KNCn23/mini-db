#ifndef MEM_FILE_H
#define MEM_FILE_H

#include "../src/minidb.h"

void mem_format(void);      /* removes both files */
void mem_power_cut(void);   /* forgets everything that was not synced */
bool mem_synced(const char *path, int64_t off, int64_t n); /* would this range survive? */

#endif

#ifndef JB_FILE_INTERNAL_H
#define JB_FILE_INTERNAL_H

#include "jb/file.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Release the owner after a cleanup error when the caller cannot retry. */
void jb_temp_dir_forget(jb_temp_dir_t **directory);

#ifdef __cplusplus
}
#endif
#endif

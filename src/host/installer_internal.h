#ifndef JB_INSTALLER_INTERNAL_H
#define JB_INSTALLER_INTERNAL_H

#include "jb/file.h"

/* Call under the exclusive lock for this destination or archive cache key.
 * Prune before opening a new stage. Each open creates a fresh private path.
 */
hal_status_t jb_install_prune_stage(const char *workspace);
hal_status_t jb_install_open_stage(const char *workspace, jb_temp_dir_t **scratch);
hal_status_t jb_install_close_stage(const char *workspace, jb_temp_dir_t **scratch);

#endif

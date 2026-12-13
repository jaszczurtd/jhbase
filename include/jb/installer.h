#ifndef JB_INSTALLER_H
#define JB_INSTALLER_H

/** @file installer.h
 * Verify and publish a directory tree in the host filesystem.
 */
#include "jb/cancel.h"
#include "jb/status.h"
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Prepare or inspect a tree on the calling thread. The directory is an
 * absolute UTF-8 path borrowed for the call. Return HAL_OK on success or an
 * error status and close any open files before returning. Context may be NULL.
 */
typedef hal_status_t (*jb_install_tree_fn)(const char *directory, void *context);

typedef struct {
  const char *destination;    /**< Absolute UTF-8 path with a final directory name. */
  const char *stamp;          /**< Single UTF-8 line of 1 to 8192 bytes, without CR or LF. */
  bool check_only;            /**< Inspect the installed tree without creating files or locks. */
  uint32_t lock_timeout_ms;   /**< 0 tries once. UINT32_MAX waits indefinitely. */
  jb_cancel_fn canceled;      /**< Optional cancellation during lock wait and before publication. */
  jb_install_tree_fn prepare; /**< Populate an empty private tree. Required for writes. */
  jb_install_tree_fn verify;  /**< Optional read-only check of the installed or prepared tree. */
  void *context;              /**< Passed to all callbacks. */
} jb_install_options_t;

/** Check the stamp and optional verifier, or install a verified replacement.
 * An installed tree is current when `.jhbase-component` matches the stamp
 * after removing trailing LF bytes and verify succeeds. HAL_ENOENT,
 * HAL_ECONFIG and HAL_ETYPE from verify indicate an incomplete installed
 * tree. Other verifier errors and any error verifying a staged tree propagate.
 * prepare must create a relocatable tree. Callbacks own their resources and
 * can poll cancellation during their own work.
 *
 * Writers share a persistent `.jb-install-lock` sibling suffix and use a
 * `.jb-install-backup` sibling for recovery. The `.jb-install-stage` sibling
 * contains private staging directories. Keep these names for the installer
 * and coordinate other changes to the destination and its parents.
 * The installer normalizes the path lexically and follows links in its
 * parent path. Final directory and stamp links are rejected. Each rename
 * publishes a complete tree. During replacement,
 * independent readers may briefly see the destination missing. A later write
 * restores the previous tree if a process stopped between the renames. The
 * next writer removes abandoned staging for the same destination under the
 * lock, including when the installed tree is current.
 *
 * @param options Required. prepare may be NULL when check_only is true.
 * @param changed Required output. A successful check reports whether an
 * installation is needed. A write reports whether it published or restored a
 * tree. It can report true if cleanup fails after a tree became visible.
 * @return HAL_OK, HAL_EINVAL for invalid arguments, HAL_ETYPE for a nonregular
 * stamp or non-directory target, HAL_ECONFIG for unrecognized recovery data,
 * or a callback, lock or filesystem error.
 */
hal_status_t jb_install_tree(const jb_install_options_t *options, bool *changed);

#ifdef __cplusplus
}
#endif
#endif

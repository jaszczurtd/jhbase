#ifndef JB_INSTALLER_SOURCE_H
#define JB_INSTALLER_SOURCE_H

/** @file installer_source.h
 * Read pins as data and cache verified HTTPS archives for installers.
 */
#include "jb/download.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Visit one entry. Key and value are borrowed until the callback returns. */
typedef hal_status_t (*jb_install_pin_fn)(void *context, const char *key, const char *value);

/** Read a UTF-8 KEY=VALUE pin file of up to 64 KiB, with LF or CRLF lines.
 * Blank lines and lines beginning with # are skipped. Keys start with an
 * uppercase ASCII letter, followed by uppercase letters, digits or _. Values
 * are nonempty literal text and may contain spaces and =. Control characters
 * and duplicate keys are rejected. The callback may receive earlier entries
 * before a later line fails. Use pins only after a successful return.
 * @return HAL_OK, HAL_EINVAL for missing arguments, HAL_EPROTO for invalid
 * syntax or UTF-8, the callback's status, or a file or allocation error.
 */
hal_status_t jb_install_read_pin(const char *file, jb_install_pin_fn entry, void *context);

/** Archive type derived from a pinned URL. */
typedef uint32_t jb_install_archive_kind_t;
/** Archive types recognized by the installer. */
enum { JB_INSTALL_ZIP = 1, JB_INSTALL_TAR_GZIP = 2, JB_INSTALL_TAR_XZ = 3 };

/** Classify the final path component of an HTTPS URL, ignoring query and
 * fragment. Supports .zip, .nupkg, .tar.gz, .tgz and .tar.xz, in either case.
 * @return HAL_OK, HAL_EINVAL for missing arguments or path, HAL_EPERM for
 * a non-HTTPS URL, or HAL_EUNSUPPORTED for an unknown extension.
 */
hal_status_t jb_install_archive_kind(const char *url, jb_install_archive_kind_t *kind);

/** Use the verified archive while its cache entry is locked. The path is
 * borrowed until this callback returns. */
typedef hal_status_t (*jb_install_archive_fn)(const char *archive, void *context);

/** Verify and use the cache entry named by the final component of url.
 * cache_dir must be an absolute directory. Its callers must share this API's
 * per-entry lock and keep external writers out. sha256 is a 64-digit pin in
 * either case. A matching existing file is used without a network request.
 * A fresh download goes to private staging, is verified, then replaces the
 * cached regular file. Failed transfers and mismatched downloads preserve
 * the previous cache file. The next fetch removes incomplete downloads for
 * the same cache entry under its lock. options bounds transfer, hash reads
 * and lock wait.
 * result is cleared first and identifies download or verification failures.
 * Its replaced flag is set only when the cache entry got the new archive.
 * Hold a successful jb_download_global_init for calls that can fetch.
 * @return HAL_OK, bad arguments, file/lock/download errors, HAL_EPROTO for
 * a SHA-256 mismatch, or the archive callback's status.
 */
hal_status_t jb_install_fetch(const char *url, const char *sha256, const char *cache_dir,
                              const jb_download_options_t *options, jb_install_archive_fn use,
                              void *context, jb_download_result_t *result);

/** Fetch with a download policy and an independent cache lock timeout.
 * The archive callback still runs with the cache entry locked.
 * @param url HTTPS URL whose final path component names the cache entry.
 * @param sha256 Expected 64-digit hexadecimal SHA-256.
 * @param cache_dir Absolute UTF-8 cache directory.
 * @param options Download and hash limits.
 * @param policy Optional settings for jb_download_file_with_policy.
 * @param lock_timeout_ms Cache lock wait. Zero tries once, UINT32_MAX waits indefinitely.
 * @param use Called with the verified cache entry.
 * @param context Borrowed by use.
 * @param result Required diagnostics, cleared before any other check.
 * @return The same statuses as jb_install_fetch.
 */
hal_status_t jb_install_fetch_with_policy(const char *url, const char *sha256,
                                          const char *cache_dir,
                                          const jb_download_options_t *options,
                                          const jb_download_policy_t *policy,
                                          uint32_t lock_timeout_ms, jb_install_archive_fn use,
                                          void *context, jb_download_result_t *result);

#ifdef __cplusplus
}
#endif
#endif

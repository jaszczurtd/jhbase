#ifndef JB_HTTP_FILES_H
#define JB_HTTP_FILES_H

/** @file http_files.h
 * Files over jb/http_server.h: downloads with ETag and uploads as a raw PUT
 * or a multipart form. Callbacks reach the storage, so it may be a flash file
 * system, a host directory or memory. A file has to fit in the response body
 * and an upload in the request of the server. A text such as "Not Found" or
 * a header for caches that does not fit in the answer is left out.
 *
 * The callbacks run inside jb_http_server_poll() and must not call functions
 * of the service that calls them.
 */
#include "jb/http_server.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Buffer size for every ETag made by jb_http_files_make_etag(). */
#define JB_HTTP_FILES_ETAG_BYTES 30u

/** What a stat callback knows about a path. */
typedef struct {
  bool exists;              /**< The path exists. */
  bool is_dir;              /**< The path is a directory, which is not served. */
  size_t size;              /**< File size in bytes. */
  uint32_t mtime;           /**< Changes together with the contents; part of the ETag. */
  const char *content_type; /**< Type to send, or NULL to choose it by the extension. */
  const char *etag;         /**< ETag to send, or NULL to make one. */
} jb_http_file_info_t;

/** Describe a path. The strings of out_info must stay valid until the answer
 * is sent.
 * @param path Path below the root of the mount.
 * @param out_info Receives the description; it is zero on entry.
 * @param user Pointer given with the mount.
 * @return HAL_OK; any other status is answered with 404.
 */
typedef hal_status_t (*jb_http_file_stat_t)(const char *path, jb_http_file_info_t *out_info,
                                            void *user);

/** Read a part of a file.
 * @param path Path below the root of the mount.
 * @param offset First byte to read.
 * @param buffer Destination of at least capacity bytes.
 * @param capacity Greatest number of bytes to read, never zero.
 * @param out_length Receives the number of bytes; it is zero on entry and zero ends the file.
 * @param user Pointer given with the mount.
 * @return HAL_OK; any other status is answered with 500.
 */
typedef hal_status_t (*jb_http_file_read_t)(const char *path, size_t offset, void *buffer,
                                            size_t capacity, size_t *out_length, void *user);

/** Store an uploaded file. One call carries the whole file, so offset is zero
 * and final is true.
 * @param path Path below the root of the mount.
 * @param offset Position of data in the file.
 * @param data Bytes to store.
 * @param length Number of bytes, possibly zero.
 * @param final Whether the file ends with these bytes.
 * @param user Pointer given with the mount.
 * @return HAL_OK; any other status is answered with 500.
 */
typedef hal_status_t (*jb_http_file_write_t)(const char *path, size_t offset, const void *data,
                                             size_t length, bool final, void *user);

/** Form of an upload. */
typedef enum {
  JB_HTTP_FILE_UPLOAD_RAW = 0,  /**< PUT whose body is the file. */
  JB_HTTP_FILE_UPLOAD_MULTIPART /**< POST of a multipart/form-data form. */
} jb_http_file_upload_t;

/** Decide about an upload after the whole request has arrived and before any
 * part of its body is examined or stored.
 * @param request Request with its headers and client address.
 * @param upload Form of the upload.
 * @param user Pointer given with the mount.
 * @return HAL_OK to accept; any other status is answered with 403.
 */
typedef hal_status_t (*jb_http_file_authorize_t)(const jb_http_request_t *request,
                                                 jb_http_file_upload_t upload, void *user);

/** One served directory. The strings are copied. */
typedef struct {
  const char *url_prefix;     /**< Path starting with '/' under which the files appear. */
  const char *fs_root;        /**< Directory put before every path; NULL means "/". */
  const char *index_name;     /**< File served for a directory; NULL means "index.html". */
  const char *upload_path;    /**< Path of multipart uploads; NULL means "/upload". A mount takes
                                   over a path that is in use, so give each its own. */
  bool enable_upload;         /**< Accept PUT below url_prefix and POST to upload_path. */
  jb_http_file_stat_t stat;   /**< Required. */
  jb_http_file_read_t read;   /**< Required. */
  jb_http_file_write_t write; /**< Required with enable_upload. */
  jb_http_file_authorize_t authorize_upload; /**< Required with enable_upload. */
  void *user;                                /**< Passed to the callbacks; may be NULL. */
} jb_http_mount_config_t;

/** Limits of the file service. The service keeps the pointer, so the structure
 * must outlive it.
 */
typedef struct {
  jb_http_server_t *server; /**< Started server that outlives the service. ETag and Cache-Control
                                 need two of its max_response_headers. */
  size_t max_mounts;        /**< Directories served at once, at least 1. */
  size_t max_path;          /**< Longest path, prefix and index name, at least 1. */
  size_t max_read;          /**< Greatest capacity passed to a read callback, at least 1. */
} jb_http_files_config_t;

/** File service instance. */
typedef struct jb_http_files jb_http_files_t;

/** Mounted directory. The fields are private; the type sizes the memory block. */
typedef struct {
  const jb_http_files_t *files;
  jb_http_file_stat_t stat;
  jb_http_file_read_t read;
  jb_http_file_write_t write;
  jb_http_file_authorize_t authorize_upload;
  void *user;
} jb_http_mount_t;

/** File service instance. The fields are private. */
struct jb_http_files {
  const jb_http_files_config_t *config;
  jb_http_mount_t *mounts;
  char *texts;
  char *path;
};

JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_file_info_t) == JB_ALIGNOF(void *) &&
                     offsetof(jb_http_file_info_t, size) == sizeof(void *) &&
                     offsetof(jb_http_file_info_t, content_type) ==
                         2u * sizeof(void *) + JB_ALIGNOF(void *) &&
                     sizeof(jb_http_file_info_t) == 5u * sizeof(void *),
                 "jb requires natural jb_http_file_info_t layout");
JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_mount_config_t) == JB_ALIGNOF(void *) &&
                     offsetof(jb_http_mount_config_t, stat) == 5u * sizeof(void *) &&
                     sizeof(jb_http_mount_config_t) == 10u * sizeof(void *),
                 "jb requires natural jb_http_mount_config_t layout");
JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_mount_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_http_files_config_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_http_files_t) == JB_ALIGNOF(void *),
                 "jb requires natural HTTP files layouts");

/** Bytes that jb_http_files_init() needs, as a constant expression for a
 * static buffer. The arguments are fields of jb_http_files_config_t. The macro
 * does not check for overflow; use jb_http_files_memory_size() for limits
 * known only at run time.
 */
#define JB_HTTP_FILES_MEMORY_SIZE(max_mounts, max_path)                                            \
  ((size_t)(max_mounts) * (sizeof(jb_http_mount_t) + 3u * ((size_t)(max_path) + 1u)) +             \
   (size_t)(max_path) + 1u)

/** Check a configuration and compute the memory it needs.
 * @param config Configuration to check.
 * @param out_size Receives the size in bytes; zero on failure.
 * @return HAL_OK, HAL_EINVAL for a missing argument or a zero limit,
 *         HAL_EOVERFLOW when the size does not fit.
 */
hal_status_t jb_http_files_memory_size(const jb_http_files_config_t *config, size_t *out_size);

/** Start a file service without mounts.
 * @param files Service to fill; any previous contents are replaced, so clear
 *        a used service first.
 * @param config Configuration that outlives the service.
 * @param memory Block that outlives the service, aligned like a pointer.
 * @param size Size of memory in bytes.
 * @return HAL_OK, a status of jb_http_files_memory_size(), HAL_EINVAL for
 *         missing or misaligned memory, HAL_ENOMEM when it is too small.
 */
hal_status_t jb_http_files_init(jb_http_files_t *files, const jb_http_files_config_t *config,
                                void *memory, size_t size);

/** Serve a directory. Registers prefix routes for GET and HEAD and, with
 * uploads, a prefix route for PUT and a route for POST. They replace routes
 * with the same paths, also when the call then fails with HAL_ENOMEM.
 * @param files Started service.
 * @param config Directory to serve; it is needed only during the call.
 * @return HAL_OK, HAL_EINVAL for a missing field, a path without the leading
 *         '/' or longer than max_path, HAL_EOVERFLOW when fs_root or
 *         index_name is longer than max_path, HAL_ENOMEM when max_mounts
 *         directories are mounted, or a status of jb_http_server_route().
 */
hal_status_t jb_http_files_mount(jb_http_files_t *files, const jb_http_mount_config_t *config);

/** Forget all mounts and remove their routes. Call it before the memory of the
 * service goes away while the server still runs, but not from a callback of the
 * service.
 * @param files Started service; NULL is ignored.
 */
void jb_http_files_clear(jb_http_files_t *files);

/** Choose a content type by the file extension, ignoring ASCII case.
 * @param path File name or path; NULL has no extension.
 * @return Content type; application/octet-stream for an unknown extension.
 */
const char *jb_http_files_content_type_for_path(const char *path);

/** Make a weak ETag from the path, size and modification time.
 * @param path Path of the file.
 * @param info Description of the file; only size and mtime count.
 * @param out Receives the ETag with its quotes and a NUL.
 * @param out_size Size of out; JB_HTTP_FILES_ETAG_BYTES is always enough.
 * @return HAL_OK, HAL_EINVAL, or HAL_EOVERFLOW when out is too small; out is
 *         then unchanged.
 */
hal_status_t jb_http_files_make_etag(const char *path, const jb_http_file_info_t *info, char *out,
                                     size_t out_size);

#ifdef __cplusplus
}
#endif

#endif

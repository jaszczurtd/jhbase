#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "jb/installer_source.h"

#include "filesystem_internal.h"
#include "installer_internal.h"
#include "jb/file.h"
#include "jb/filesystem.h"
#include "jb/map.h"
#include "jb/sha256.h"
#include "jb/string.h"
#include "jb/utf8.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>
#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

static bool upper(char c) { return c >= 'A' && c <= 'Z'; }
static bool digit(char c) { return c >= '0' && c <= '9'; }
static char lower(char c) { return upper(c) ? (char)(c + ('a' - 'A')) : c; }

static bool insensitive(const char *left, const char *right, size_t count) {
  for (size_t i = 0; i < count; ++i)
    if (lower(left[i]) != lower(right[i]))
      return false;
  return true;
}

static int compare_keys(const void *left, const void *right, void *context) {
  (void)context;
  return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static hal_status_t pin_line(jb_map_t *keys, char *line, jb_install_pin_fn entry, void *context) {
  if (*line == '\0' || *line == '#')
    return HAL_OK;
  if (!upper(*line))
    return HAL_EPROTO;
  char *separator = line + 1;
  while (upper(*separator) || digit(*separator) || *separator == '_')
    ++separator;
  if (*separator != '=' || separator[1] == '\0')
    return HAL_EPROTO;
  *separator = '\0';
  const char *value = separator + 1;
  for (const char *p = value; *p; ++p) {
    const unsigned char byte = (unsigned char)*p;
    if (byte < 0x20u || byte == 0x7fu)
      return HAL_EPROTO;
  }
  const char *key = line;
  const char present = 1;
  const hal_status_t status = jb_map_insert(keys, &key, &present);
  if (status != HAL_OK)
    return status == HAL_EEXIST ? HAL_EPROTO : status;
  return entry(context, key, value);
}

hal_status_t jb_install_read_pin(const char *file, jb_install_pin_fn entry, void *context) {
  if (file == NULL || entry == NULL)
    return HAL_EINVAL;
  jb_file_data_t input = {0};
  jb_string_t text = {0};
  jb_map_t keys = {0};
  const jb_allocator_t *heap = jb_heap_allocator();
  hal_status_t status = jb_file_read(file, 64u * 1024u, &input);
  if (status == HAL_OK && input.length != 0) {
    size_t invalid;
    if (memchr(input.data, '\0', input.length) != NULL ||
        jb_utf8_validate((const char *)input.data, input.length, &invalid) != HAL_OK)
      status = HAL_EPROTO;
  }
  if (status == HAL_OK)
    status = jb_string_init(&text, heap);
  if (status == HAL_OK)
    status = jb_string_assign(&text, (const char *)input.data, input.length);
  jb_file_release(&input);
  if (status == HAL_OK)
    status = jb_map_init(&keys, sizeof(const char *), sizeof(char), compare_keys, NULL, heap);
  for (char *line = jb_string_mutable_data(&text); status == HAL_OK && line && *line;) {
    char *newline = strchr(line, '\n');
    if (newline != NULL) {
      *newline = '\0';
      if (newline > line && newline[-1] == '\r')
        newline[-1] = '\0';
    }
    status = pin_line(&keys, line, entry, context);
    line = newline != NULL ? newline + 1 : NULL;
  }
  jb_map_destroy(&keys);
  jb_string_destroy(&text);
  return status;
}

static hal_status_t asset_name(const char *url, const char **name, size_t *length) {
  static const char scheme[] = "https://";
  const size_t path_end = strcspn(url, "?#");
  const size_t scheme_length = sizeof scheme - 1u;
  if (path_end < scheme_length || !insensitive(url, scheme, scheme_length))
    return HAL_EPERM;
  const char *host = url + scheme_length;
  const char *end = url + path_end;
  const char *first_slash = memchr(host, '/', (size_t)(end - host));
  if (first_slash == NULL || first_slash == host || end[-1] == '/')
    return HAL_EINVAL;
  const char *begin = end;
  while (begin[-1] != '/')
    --begin;
  *name = begin;
  *length = (size_t)(end - begin);
  return HAL_OK;
}

static bool ends_with(const char *name, size_t length, const char *extension) {
  const size_t size = strlen(extension);
  return length > size && insensitive(name + length - size, extension, size);
}

hal_status_t jb_install_archive_kind(const char *url, jb_install_archive_kind_t *kind) {
  if (url == NULL || kind == NULL)
    return HAL_EINVAL;
  const char *name;
  size_t length;
  const hal_status_t status = asset_name(url, &name, &length);
  if (status != HAL_OK)
    return status;
  if (ends_with(name, length, ".zip") || ends_with(name, length, ".nupkg"))
    *kind = JB_INSTALL_ZIP;
  else if (ends_with(name, length, ".tar.gz") || ends_with(name, length, ".tgz"))
    *kind = JB_INSTALL_TAR_GZIP;
  else if (ends_with(name, length, ".tar.xz"))
    *kind = JB_INSTALL_TAR_XZ;
  else
    return HAL_EUNSUPPORTED;
  return HAL_OK;
}

#ifndef JB_INSTALL_CHECK_ONLY
static const char cache_lock_suffix[] = ".jhbase-download-lock";
static const char cache_stage_suffix[] = ".jhbase-download-stage";

static bool cache_name_valid(const char *name, size_t length) {
  if (length == 0 || name[0] == '.' || name[length - 1] == '.')
    return false;
  if (ends_with(name, length, cache_lock_suffix) || ends_with(name, length, cache_stage_suffix))
    return false;
  for (size_t i = 0; i < length; ++i) {
    const char c = lower(name[i]);
    if (!(c >= 'a' && c <= 'z') && !digit(c) && c != '.' && c != '-' && c != '_' && c != '+')
      return false;
  }
  const char *dot = memchr(name, '.', length);
  const size_t stem = dot != NULL ? (size_t)(dot - name) : length;
  if (stem == 3 && (insensitive(name, "con", 3) || insensitive(name, "prn", 3) ||
                    insensitive(name, "aux", 3) || insensitive(name, "nul", 3)))
    return false;
  return !(stem == 4 && (insensitive(name, "com", 3) || insensitive(name, "lpt", 3)) &&
           digit(name[3]));
}

static int hex_digit(char c) {
  if (digit(c))
    return c - '0';
  c = lower(c);
  return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

static bool decode_sha256(const char *text, uint8_t expected[JB_SHA256_DIGEST_BYTES]) {
  if (strlen(text) != 2u * JB_SHA256_DIGEST_BYTES)
    return false;
  for (size_t i = 0; i < JB_SHA256_DIGEST_BYTES; ++i) {
    const int high = hex_digit(text[2u * i]);
    const int low = hex_digit(text[2u * i + 1u]);
    if (high < 0 || low < 0)
      return false;
    expected[i] = (uint8_t)(16 * high + low);
  }
  return true;
}

static hal_status_t joined(jb_string_t *out, const char *parent, const char *name) {
  size_t required = 0;
  hal_status_t status = jb_fs_path_join(parent, name, NULL, 0, &required);
  if (status != HAL_OK)
    return status;
  status = jb_string_resize(out, required - 1u, '\0');
  if (status == HAL_OK)
    status = jb_fs_path_join(parent, name, jb_string_mutable_data(out), required, &required);
  return status;
}

static hal_status_t open_regular(const char *path, FILE **out) {
  jb_fs_info_t info;
  const hal_status_t inspected = jb_fs_status(path, false, &info);
  if (inspected != HAL_OK)
    return inspected;
  if (info.kind != JB_FS_REGULAR)
    return HAL_ETYPE;
#ifdef _WIN32
  wchar_t *wide = NULL;
  hal_status_t status = jb_fs_native_path(path, &wide);
  if (status == HAL_OK) {
    const errno_t opened = _wfopen_s(out, wide, L"rb");
    if (opened != 0)
      status = opened == ENOENT ? HAL_ENOENT : opened == EACCES ? HAL_EPERM : HAL_EIO;
    const jb_allocator_t *heap = jb_heap_allocator();
    heap->release(heap->context, wide);
  }
  return status;
#else
  const int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (fd < 0)
    return jb_fs_native_status((uint32_t)errno);
  struct stat opened_info;
  const int inspected_fd = fstat(fd, &opened_info);
  if (inspected_fd != 0 || !S_ISREG(opened_info.st_mode)) {
    const hal_status_t status =
        inspected_fd != 0 ? jb_fs_native_status((uint32_t)errno) : HAL_ETYPE;
    (void)close(fd);
    return status;
  }
  FILE *file = fdopen(fd, "rb");
  if (file == NULL) {
    const hal_status_t status = jb_fs_native_status((uint32_t)errno);
    (void)close(fd);
    return status;
  }
  *out = file;
  return HAL_OK;
#endif
}

static hal_status_t check_digest(const char *path, const uint8_t *expected,
                                 const jb_download_options_t *options, bool *matches) {
  *matches = false;
  FILE *file = NULL;
  hal_status_t status = open_regular(path, &file);
  if (status != HAL_OK)
    return status;
  jb_sha256_context_t hash;
  jb_sha256_init(&hash);
  uint64_t room = options->max_bytes;
  uint8_t block[8192];
  for (;;) {
    if (options->canceled && options->canceled(options->context)) {
      status = HAL_ECANCELED;
      break;
    }
    const size_t size = fread(block, 1, sizeof block, file);
    if (size > room) {
      status = HAL_EOVERFLOW;
      break;
    }
    jb_sha256_update(&hash, block, size);
    room -= size;
    if (size < sizeof block) {
      if (ferror(file))
        status = HAL_EIO;
      break;
    }
  }
  if (fclose(file) != 0 && status == HAL_OK)
    status = HAL_EIO;
  uint8_t digest[JB_SHA256_DIGEST_BYTES];
  jb_sha256_final(&hash, digest);
  *matches = status == HAL_OK && memcmp(digest, expected, sizeof digest) == 0;
  return status;
}

static hal_status_t download_verified(const char *url, const char *cached, const char *workspace,
                                      const uint8_t *expected, const jb_download_options_t *options,
                                      const jb_download_policy_t *policy,
                                      jb_download_result_t *result) {
  jb_temp_dir_t *scratch = NULL;
  jb_string_t file = {0};
  hal_status_t status = jb_install_open_stage(workspace, &scratch);
  if (status == HAL_OK)
    status = jb_string_init(&file, jb_heap_allocator());
  if (status == HAL_OK)
    status = joined(&file, jb_temp_dir_path(scratch), "archive");
  if (status == HAL_OK)
    status = jb_download_file_with_policy(url, jb_string_data(&file), options, policy, result);
  if (status == HAL_OK) {
    bool matches;
    status = check_digest(jb_string_data(&file), expected, options, &matches);
    if (status == HAL_OK && !matches) {
      (void)snprintf(result->message, sizeof result->message, "Archive SHA-256 does not match pin");
      status = HAL_EPROTO;
    }
  }
  if (status == HAL_OK && options->canceled && options->canceled(options->context))
    status = HAL_ECANCELED;
  if (status == HAL_OK)
    status = jb_fs_rename(jb_string_data(&file), cached);
  const hal_status_t removed = jb_install_close_stage(workspace, &scratch);
  jb_string_destroy(&file);
  return status == HAL_OK ? removed : status;
}

hal_status_t jb_install_fetch_with_policy(const char *url, const char *sha256,
                                          const char *cache_dir,
                                          const jb_download_options_t *options,
                                          const jb_download_policy_t *policy,
                                          uint32_t lock_timeout_ms, jb_install_archive_fn use,
                                          void *context, jb_download_result_t *result) {
  if (result != NULL)
    memset(result, 0, sizeof *result);
  if (url == NULL || sha256 == NULL || cache_dir == NULL || options == NULL ||
      (options->timeout_ms == 0u && (policy == NULL || policy->idle_timeout_ms == 0u)) ||
      use == NULL || result == NULL)
    return HAL_EINVAL;
  uint8_t expected[JB_SHA256_DIGEST_BYTES];
  bool absolute = false;
  if (!decode_sha256(sha256, expected) || jb_fs_path_is_absolute(cache_dir, &absolute) != HAL_OK ||
      !absolute)
    return HAL_EINVAL;
  const char *name;
  size_t length;
  hal_status_t status = asset_name(url, &name, &length);
  if (status != HAL_OK)
    return status;
  if (!cache_name_valid(name, length))
    return HAL_EINVAL;
  const jb_allocator_t *heap = jb_heap_allocator();
  jb_string_t leaf = {0}, path = {0}, lock_name = {0}, workspace = {0};
  (void)jb_string_init(&leaf, heap);
  (void)jb_string_init(&path, heap);
  (void)jb_string_init(&lock_name, heap);
  (void)jb_string_init(&workspace, heap);
  status = jb_string_assign(&leaf, name, length);
  if (status == HAL_OK)
    status = joined(&path, cache_dir, jb_string_data(&leaf));
  const char *cached = jb_string_data(&path);
  if (status == HAL_OK)
    status = jb_string_assign(&lock_name, cached, jb_string_size(&path));
  if (status == HAL_OK)
    status = jb_string_append(&lock_name, cache_lock_suffix, sizeof cache_lock_suffix - 1u);
  if (status == HAL_OK)
    status = jb_string_assign(&workspace, cached, jb_string_size(&path));
  if (status == HAL_OK)
    status = jb_string_append(&workspace, cache_stage_suffix, sizeof cache_stage_suffix - 1u);
  if (status == HAL_OK)
    status = jb_fs_mkdir(cache_dir, true);
  jb_file_lock_t *lock = NULL;
  if (status == HAL_OK)
    status = jb_file_lock_acquire(jb_string_data(&lock_name), lock_timeout_ms, options->canceled,
                                  options->context, &lock);
  if (status == HAL_OK)
    status = jb_install_prune_stage(jb_string_data(&workspace));
  if (status == HAL_OK) {
    bool matches;
    status = check_digest(cached, expected, options, &matches);
    if (status == HAL_ENOENT || (status == HAL_OK && !matches))
      status = download_verified(url, cached, jb_string_data(&workspace), expected, options, policy,
                                 result);
    if (status == HAL_OK && options->canceled && options->canceled(options->context))
      status = HAL_ECANCELED;
    if (status == HAL_OK)
      status = use(cached, context);
  }
  const hal_status_t released = jb_file_lock_release(&lock);
  jb_string_destroy(&workspace);
  jb_string_destroy(&lock_name);
  jb_string_destroy(&path);
  jb_string_destroy(&leaf);
  return status == HAL_OK ? released : status;
}

hal_status_t jb_install_fetch(const char *url, const char *sha256, const char *cache_dir,
                              const jb_download_options_t *options, jb_install_archive_fn use,
                              void *context, jb_download_result_t *result) {
  const uint32_t lock_timeout_ms = options != NULL ? options->timeout_ms : 0u;
  return jb_install_fetch_with_policy(url, sha256, cache_dir, options, NULL, lock_timeout_ms, use,
                                      context, result);
}
#endif

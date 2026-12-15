#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "jb_tool_recipes.h"
#include <jb/file.h>
#include <jb/filesystem.h>
#include <jb/sha256.h>
#include <jb/string.h>
#include <jb/vector.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <bcrypt.h>
#else
#include <unistd.h>
#ifdef JB_TOOL_OPENSSL
#include <openssl/evp.h>
#endif
#endif

static const char manifest_name[] = ".jh-archive.sha256";

typedef struct {
#ifdef _WIN32
  const char *root;
#endif
  jb_vector_t records;
  jb_cancel_fn canceled;
} integrity_t;

typedef struct {
  integrity_t *state;
  const char *directory, *relative;
  size_t depth;
} walk_t;

static hal_status_t hash_regular(const char *path, uint8_t hash[JB_SHA256_DIGEST_BYTES]) {
  jb_file_data_t contents = {0};
  hal_status_t status = jb_file_read(path, (size_t)1 << 30, &contents);
  if (status == HAL_OK) {
#ifdef _WIN32
    uint8_t empty = 0;
    uint8_t *input = contents.length == 0 ? &empty : contents.data;
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, NULL, 0, input, (ULONG)contents.length, hash,
                   JB_SHA256_DIGEST_BYTES) != 0)
      status = HAL_EIO;
#elif defined(JB_TOOL_OPENSSL)
    unsigned int length = 0;
    if (EVP_Digest(contents.data, contents.length, hash, &length, EVP_sha256(), NULL) != 1 ||
        length != JB_SHA256_DIGEST_BYTES)
      status = HAL_EIO;
#else
    jb_sha256_context_t digest;
    jb_sha256_init(&digest);
    jb_sha256_update(&digest, contents.data, contents.length);
    jb_sha256_final(&digest, hash);
#endif
  }
  jb_file_release(&contents);
  return status;
}

static hal_status_t hash_link(const integrity_t *state, const char *path,
                              uint8_t hash[JB_SHA256_DIGEST_BYTES]) {
  const char *target;
  size_t length;
#ifdef _WIN32
  size_t capacity = 0;
  hal_status_t status = jb_fs_realpath(path, NULL, 0, &capacity);
  if (status != HAL_OK)
    return status;
  char *canonical = malloc(capacity);
  if (canonical == NULL)
    return HAL_ENOMEM;
  status = jb_fs_realpath(path, canonical, capacity, &capacity);
  if (status != HAL_OK) {
    free(canonical);
    return status;
  }
  const size_t root = strlen(state->root);
  if (strncmp(canonical, state->root, root) != 0 ||
      (canonical[root] != '\\' && canonical[root] != '/')) {
    free(canonical);
    return HAL_ECONFIG;
  }
  target = canonical + root + 1;
  length = strlen(target);
#else
  (void)state;
  char name[4096];
  const ssize_t size = readlink(path, name, sizeof(name));
  if (size < 0 || (size_t)size >= sizeof(name))
    return HAL_ECONFIG;
  target = name;
  length = (size_t)size;
#endif
  jb_sha256_context_t digest;
  jb_sha256_init(&digest);
  jb_sha256_update(&digest, (const uint8_t *)target, length);
  jb_sha256_final(&digest, hash);
#ifdef _WIN32
  free(canonical);
#endif
  return HAL_OK;
}

static hal_status_t record(walk_t *walk, jb_fs_kind_t kind, const char *path,
                           const char *relative) {
  uint8_t hash[JB_SHA256_DIGEST_BYTES] = {0};
  hal_status_t status = HAL_OK;
  if (kind == JB_FS_REGULAR)
    status = hash_regular(path, hash);
  else if (kind == JB_FS_LINK)
    status = hash_link(walk->state, path, hash);
  else if (kind != JB_FS_DIRECTORY)
    status = HAL_ECONFIG;
  if (status != HAL_OK)
    return status;
  char prefix[2 + 2 * JB_SHA256_DIGEST_BYTES];
  static const char digits[] = "0123456789abcdef";
  prefix[0] = kind == JB_FS_LINK ? 'l' : kind == JB_FS_DIRECTORY ? 'd' : 'f';
  prefix[1] = ' ';
  for (size_t i = 0; i < sizeof(hash); ++i) {
    prefix[2 + 2 * i] = digits[hash[i] >> 4];
    prefix[3 + 2 * i] = digits[hash[i] & 15u];
  }
  jb_string_t line = {0};
  status = jb_string_init(&line, jb_heap_allocator());
  if (status == HAL_OK)
    status = jb_string_append(&line, prefix, sizeof(prefix));
  if (status == HAL_OK)
    status = jb_string_append(&line, "  ", 2);
  if (status == HAL_OK)
    status = jb_string_append(&line, relative, strlen(relative));
#ifdef _WIN32
  if (status == HAL_OK) {
    char *bytes = jb_string_mutable_data(&line);
    for (size_t i = sizeof(prefix) + 2; i < jb_string_size(&line); ++i)
      if (bytes[i] == '\\')
        bytes[i] = '/';
  }
#else
  if (status == HAL_OK && strchr(relative, '\\') != NULL)
    status = HAL_ECONFIG;
#endif
  if (status == HAL_OK)
    status = jb_string_append(&line, "\n", 1);
  if (status == HAL_OK && jb_vector_size(&walk->state->records) >= 200000u)
    status = HAL_EOVERFLOW;
  if (status == HAL_OK)
    status = jb_vector_append(&walk->state->records, &line, 1);
  if (status != HAL_OK)
    jb_string_destroy(&line);
  return status;
}

static hal_status_t visit(void *context, const char *name, const jb_fs_info_t *info) {
  walk_t *walk = context;
  if (walk->state->canceled != NULL && walk->state->canceled(NULL))
    return HAL_ECANCELED;
  if (walk->depth == 0 &&
      (strcmp(name, manifest_name) == 0 || strcmp(name, ".jhbase-component") == 0))
    return info->kind == JB_FS_REGULAR ? HAL_OK : HAL_ECONFIG;
  if (strpbrk(name, "\r\n") != NULL || walk->depth == 64)
    return HAL_ECONFIG;
  char *path = jb_tool_path(walk->directory, name);
  char *relative = jb_tool_path(walk->relative, name);
  hal_status_t status = path && relative ? record(walk, info->kind, path, relative) : HAL_ENOMEM;
  if (status == HAL_OK && info->kind == JB_FS_DIRECTORY) {
    walk_t child = {walk->state, path, relative, walk->depth + 1};
    status = jb_fs_list(path, visit, &child);
  }
  free(relative);
  free(path);
  return status;
}

static int by_record(const void *left, const void *right) {
  return strcmp(jb_string_data(left), jb_string_data(right));
}

hal_status_t jb_tool_archive_contents(const char *directory, bool check, jb_cancel_fn canceled) {
  size_t capacity = 0;
  hal_status_t status = jb_fs_realpath(directory, NULL, 0, &capacity);
  char *root = status == HAL_OK ? malloc(capacity) : NULL;
  if (!root)
    return status == HAL_OK ? HAL_ENOMEM : status;
  status = jb_fs_realpath(directory, root, capacity, &capacity);
  char *manifest = status == HAL_OK ? jb_tool_path(root, manifest_name) : NULL;
  if (status == HAL_OK && !manifest)
    status = HAL_ENOMEM;
  if (status == HAL_OK && check) {
    jb_fs_info_t info = {0};
    status = jb_fs_status(manifest, false, &info);
    if (status == HAL_OK && info.kind != JB_FS_REGULAR)
      status = HAL_ETYPE;
  }
  integrity_t state = {
#ifdef _WIN32
      .root = root,
#endif
      .canceled = canceled};
  jb_string_t text = {0};
  if (status == HAL_OK)
    status = jb_vector_init(&state.records, sizeof(jb_string_t), jb_heap_allocator());
  walk_t walk = {&state, root, ".", 0};
  if (status == HAL_OK) {
    status = jb_fs_list(root, visit, &walk);
    if (status == HAL_EPROTO)
      status = HAL_ECONFIG;
  }
  const size_t count = jb_vector_size(&state.records);
  if (status == HAL_OK && count > 1)
    qsort(jb_vector_data(&state.records), count, sizeof(jb_string_t), by_record);
  if (status == HAL_OK)
    status = jb_string_init(&text, jb_heap_allocator());
  for (size_t i = 0; i < count; ++i) {
    jb_string_t *line = jb_vector_at(&state.records, i);
    if (status == HAL_OK)
      status = jb_string_append(&text, jb_string_data(line), jb_string_size(line));
    jb_string_destroy(line);
  }
  bool changed = false;
  if (status == HAL_OK)
    status = jb_file_write_atomic(manifest, jb_string_data(&text), jb_string_size(&text), check,
                                  &changed);
  free(manifest);
  jb_string_destroy(&text);
  jb_vector_destroy(&state.records);
  free(root);
  return status == HAL_OK && check && changed ? HAL_ECONFIG : status;
}

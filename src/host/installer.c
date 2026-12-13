#include "jb/installer.h"
#include "file_internal.h"
#include "installer_internal.h"
#include "jb/array.h"
#include "jb/filesystem.h"
#include "jb/string.h"
#include "jb/utf8.h"
#include <string.h>

enum { STAMP_LIMIT = 8192 };

static const char component_stamp[] = ".jhbase-component";
static const char lock_suffix[] = ".jb-install-lock";
static const char backup_suffix[] = ".jb-install-backup";
static const char stage_suffix[] = ".jb-install-stage";
static const char stage_version[] = "v1";
static const char backup_stamp[] = "target-stamp";
static const char backup_version[] = "jb-install-tree-v1\n";
static const char tree_name[] = "tree";

typedef struct {
  jb_string_t target, parent, lock, backup, previous, workspace;
} install_paths_t;

typedef hal_status_t (*path_fn)(const char *, char *, size_t, size_t *);

static hal_status_t path_text(jb_string_t *out, path_fn make, const char *path) {
  size_t size = 0;
  hal_status_t status = make(path, NULL, 0, &size);
  if (status == HAL_OK)
    status = jb_string_resize(out, size - 1, '\0');
  if (status == HAL_OK && size > 1)
    status = make(path, jb_string_mutable_data(out), size, &size);
  return status;
}

static hal_status_t child_path(jb_string_t *out, const char *base, const char *name) {
  size_t size = 0;
  hal_status_t status = jb_fs_path_join(base, name, NULL, 0, &size);
  if (status == HAL_OK)
    status = jb_string_resize(out, size - 1, '\0');
  if (status == HAL_OK)
    status = jb_fs_path_join(base, name, jb_string_mutable_data(out), size, &size);
  return status;
}

static hal_status_t sibling_path(jb_string_t *out, const char *target, const char *suffix) {
  const hal_status_t status = jb_string_assign(out, target, strlen(target));
  return status == HAL_OK ? jb_string_append(out, suffix, strlen(suffix)) : status;
}

static bool uses_suffix(const char *name, const char *suffix) {
  const size_t length = strlen(name), suffix_length = strlen(suffix);
  if (length < suffix_length)
    return false;
  const char *end = name + length - suffix_length;
#ifdef _WIN32
  for (size_t i = 0; i < suffix_length; ++i) {
    const char ch = end[i];
    if ((ch >= 'A' && ch <= 'Z' ? ch + ('a' - 'A') : ch) != suffix[i])
      return false;
  }
  return true;
#else
  return strcmp(end, suffix) == 0;
#endif
}

static bool valid_filename(const char *name) {
  if (*name == '\0' || strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
      uses_suffix(name, lock_suffix) || uses_suffix(name, backup_suffix) ||
      uses_suffix(name, stage_suffix))
    return false;
#ifdef _WIN32
  const char last = name[strlen(name) - 1];
  if (last == ' ' || last == '.' || strpbrk(name, "<>:\"|?*") != NULL)
    return false;
  for (const char *ch = name; *ch; ++ch)
    if ((unsigned char)*ch < 32)
      return false;
#endif
  return true;
}

static hal_status_t install_paths(install_paths_t *paths, const char *target, bool check_only) {
  bool absolute = false;
  hal_status_t status = jb_fs_path_is_absolute(target, &absolute);
  if (status != HAL_OK || !absolute)
    return status == HAL_OK ? HAL_EINVAL : status;
  jb_string_t name = {0};
  (void)jb_string_init(&name, jb_heap_allocator());
  status = path_text(&name, jb_fs_path_filename, target);
  if (status == HAL_OK && !valid_filename(jb_string_data(&name)))
    status = HAL_EINVAL;
  jb_string_destroy(&name);
  if (status == HAL_OK)
    status = path_text(&paths->target, jb_fs_path_normalize, target);
  if (status != HAL_OK || check_only)
    return status;
  const char *normalized = jb_string_data(&paths->target);
  status = path_text(&paths->parent, jb_fs_path_parent, normalized);
  if (status == HAL_OK)
    status = sibling_path(&paths->lock, normalized, lock_suffix);
  if (status == HAL_OK)
    status = sibling_path(&paths->backup, normalized, backup_suffix);
  if (status == HAL_OK)
    status = child_path(&paths->previous, jb_string_data(&paths->backup), tree_name);
  if (status == HAL_OK)
    status = sibling_path(&paths->workspace, normalized, stage_suffix);
  return status;
}

static bool valid_stamp(const char *text, size_t length) {
  return length > 0 && length <= STAMP_LIMIT && memchr(text, '\0', length) == NULL &&
         memchr(text, '\r', length) == NULL && memchr(text, '\n', length) == NULL &&
         jb_utf8_validate(text, length, NULL) == HAL_OK;
}

static hal_status_t directory_exists(const char *path, bool *exists) {
  jb_fs_info_t info = {0};
  const hal_status_t status = jb_fs_status(path, false, &info);
  if (status == HAL_ENOENT) {
    *exists = false;
    return HAL_OK;
  }
  if (status != HAL_OK)
    return status;
  if (info.kind != JB_FS_DIRECTORY)
    return HAL_ETYPE;
  *exists = true;
  return HAL_OK;
}

static hal_status_t stage_version_entry(void *context, const char *name, const jb_fs_info_t *info) {
  (void)context;
  return strcmp(name, stage_version) == 0 && info->kind == JB_FS_DIRECTORY ? HAL_OK : HAL_ECONFIG;
}

/* Only accept directory names produced by jb_temp_dir_create. */
static hal_status_t stage_entry(void *context, const char *name, const jb_fs_info_t *info) {
  (void)context;
  static const char prefix[] = ".jb-dir-";
#ifdef _WIN32
  const size_t suffix_size = 32;
  const char alphabet[] = "0123456789abcdef";
#else
  const size_t suffix_size = 6;
  const char alphabet[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
#endif
  const size_t prefix_size = sizeof prefix - 1;
  if (info->kind != JB_FS_DIRECTORY || strlen(name) != prefix_size + suffix_size ||
      memcmp(name, prefix, prefix_size) != 0 || strspn(name + prefix_size, alphabet) != suffix_size)
    return HAL_ECONFIG;
  return HAL_OK;
}

hal_status_t jb_install_prune_stage(const char *workspace) {
  bool exists = false;
  hal_status_t status = directory_exists(workspace, &exists);
  if (status != HAL_OK || !exists)
    return status;
  jb_string_t version = {0};
  (void)jb_string_init(&version, jb_heap_allocator());
  status = jb_fs_list(workspace, stage_version_entry, NULL);
  if (status == HAL_OK)
    status = child_path(&version, workspace, stage_version);
  if (status == HAL_OK)
    status = directory_exists(jb_string_data(&version), &exists);
  if (status == HAL_OK && exists) {
    const char *owned = jb_string_data(&version);
    status = jb_fs_list(owned, stage_entry, NULL);
    if (status == HAL_OK)
      status = jb_fs_remove(owned, true);
    if (status == HAL_OK)
      status = jb_fs_remove(workspace, false);
  }
  jb_string_destroy(&version);
  return status;
}

hal_status_t jb_install_open_stage(const char *workspace, jb_temp_dir_t **scratch) {
  jb_string_t version = {0};
  (void)jb_string_init(&version, jb_heap_allocator());
  hal_status_t status = child_path(&version, workspace, stage_version);
  if (status == HAL_OK)
    status = jb_fs_mkdir(jb_string_data(&version), true);
  if (status == HAL_OK)
    status = jb_temp_dir_create(jb_string_data(&version), scratch);
  jb_string_destroy(&version);
  return status;
}

hal_status_t jb_install_close_stage(const char *workspace, jb_temp_dir_t **scratch) {
  const hal_status_t status = jb_temp_dir_remove(scratch);
  if (status != HAL_OK) {
    jb_temp_dir_forget(scratch);
    return status;
  }
  return jb_install_prune_stage(workspace);
}

static hal_status_t read_stamp(const char *directory, const char *name, size_t limit,
                               jb_file_data_t *out) {
  jb_string_t file = {0};
  (void)jb_string_init(&file, jb_heap_allocator());
  hal_status_t status = child_path(&file, directory, name);
  jb_fs_info_t info = {0};
  if (status == HAL_OK)
    status = jb_fs_status(jb_string_data(&file), false, &info);
  if (status == HAL_OK)
    status =
        info.kind == JB_FS_REGULAR ? jb_file_read(jb_string_data(&file), limit, out) : HAL_ETYPE;
  jb_string_destroy(&file);
  return status;
}

static hal_status_t stamp_matches(const char *directory, const char *expected, size_t length,
                                  bool *matches) {
  jb_file_data_t stamp = {0};
  const hal_status_t status = read_stamp(directory, component_stamp, STAMP_LIMIT + 1, &stamp);
  size_t count = stamp.length;
  while (count != 0 && stamp.data[count - 1] == '\n')
    --count;
  *matches = status == HAL_OK && count == length && memcmp(stamp.data, expected, length) == 0;
  jb_file_release(&stamp);
  return status == HAL_ENOENT ? HAL_OK : status;
}

static hal_status_t write_stamp(const char *directory, const char *name, const char *prefix,
                                const char *stamp, size_t length) {
  jb_string_t file = {0}, text = {0};
  (void)jb_string_init(&file, jb_heap_allocator());
  (void)jb_string_init(&text, jb_heap_allocator());
  hal_status_t status = child_path(&file, directory, name);
  if (status == HAL_OK)
    status = jb_string_assign(&text, prefix, strlen(prefix));
  if (status == HAL_OK)
    status = jb_string_append(&text, stamp, length);
  if (status == HAL_OK)
    status = jb_string_append(&text, "\n", 1);
  bool changed = false;
  if (status == HAL_OK)
    status = jb_file_write_atomic(jb_string_data(&file), jb_string_data(&text),
                                  jb_string_size(&text), false, &changed);
  jb_string_destroy(&text);
  jb_string_destroy(&file);
  return status;
}

static hal_status_t installed(const jb_install_options_t *options, const char *path, size_t length,
                              bool *exists, bool *current) {
  *current = false;
  hal_status_t status = directory_exists(path, exists);
  if (status == HAL_OK && *exists)
    status = stamp_matches(path, options->stamp, length, current);
  if (status == HAL_OK && *current && options->verify != NULL) {
    status = options->verify(path, options->context);
    if (status == HAL_ENOENT || status == HAL_ECONFIG || status == HAL_ETYPE) {
      *current = false;
      status = HAL_OK;
    }
  }
  return status;
}

static hal_status_t backup_entry(void *context, const char *name, const jb_fs_info_t *info) {
  (void)context;
  if (strcmp(name, backup_stamp) == 0 && info->kind == JB_FS_REGULAR)
    return HAL_OK;
  if (strcmp(name, tree_name) == 0 && info->kind == JB_FS_DIRECTORY)
    return HAL_OK;
  return HAL_ECONFIG;
}

static hal_status_t ensure_scratch(const install_paths_t *paths, jb_temp_dir_t **scratch) {
  return *scratch == NULL ? jb_install_open_stage(jb_string_data(&paths->workspace), scratch)
                          : HAL_OK;
}

static hal_status_t recover(const install_paths_t *paths, jb_temp_dir_t **scratch, bool *changed) {
  const char *backup = jb_string_data(&paths->backup);
  const char *previous = jb_string_data(&paths->previous);
  const char *target = jb_string_data(&paths->target);
  bool exists = false, have_previous = false, have_target = false;
  hal_status_t status = directory_exists(backup, &exists);
  if (status != HAL_OK || !exists)
    return status;

  status = jb_fs_list(backup, backup_entry, NULL);
  if (status == HAL_OK)
    status = directory_exists(previous, &have_previous);
  if (status == HAL_OK)
    status = directory_exists(target, &have_target);
  jb_file_data_t record = {0};
  const size_t prefix = sizeof backup_version - 1;
  if (status == HAL_OK) {
    status = read_stamp(backup, backup_stamp, prefix + STAMP_LIMIT + 1, &record);
    if (status == HAL_ENOENT)
      status = HAL_ECONFIG;
  }
  if (status == HAL_OK &&
      (record.length <= prefix + 1 || record.data[record.length - 1] != '\n' ||
       memcmp(record.data, backup_version, prefix) != 0 ||
       !valid_stamp((const char *)record.data + prefix, record.length - prefix - 1)))
    status = HAL_ECONFIG;
  if (status == HAL_OK && have_previous && have_target) {
    bool matches = false;
    status = stamp_matches(target, (const char *)record.data + prefix, record.length - prefix - 1,
                           &matches);
    if (status == HAL_OK && !matches)
      status = HAL_ECONFIG;
  }
  jb_file_release(&record);

  jb_string_t retired = {0};
  (void)jb_string_init(&retired, jb_heap_allocator());
  if (status == HAL_OK)
    status = ensure_scratch(paths, scratch);
  if (status == HAL_OK)
    status = child_path(&retired, jb_temp_dir_path(*scratch), "recovered-backup");
  if (status == HAL_OK && have_previous && !have_target) {
    status = jb_fs_rename(previous, target);
    if (status == HAL_OK)
      *changed = true;
  }
  if (status == HAL_OK)
    status = jb_fs_rename(backup, jb_string_data(&retired));
  jb_string_destroy(&retired);
  return status;
}

static bool canceled(const jb_install_options_t *options) {
  return options->canceled != NULL && options->canceled(options->context);
}

static hal_status_t prepare_tree(const jb_install_options_t *options, const char *stage,
                                 size_t length) {
  hal_status_t status = jb_fs_mkdir(stage, false);
  if (status == HAL_OK)
    status = options->prepare(stage, options->context);
  if (status == HAL_OK && canceled(options))
    status = HAL_ECANCELED;
  bool exists = false;
  if (status == HAL_OK)
    status = directory_exists(stage, &exists);
  if (status == HAL_OK && !exists)
    status = HAL_ENOENT;
  if (status == HAL_OK && options->verify != NULL)
    status = options->verify(stage, options->context);
  if (status == HAL_OK)
    status = write_stamp(stage, component_stamp, "", options->stamp, length);
  return status;
}

static hal_status_t publish(const install_paths_t *paths, const char *stage, const char *scratch,
                            const char *stamp, size_t length, bool upgrade, bool *changed) {
  const char *target = jb_string_data(&paths->target);
  if (!upgrade) {
    const hal_status_t status = jb_fs_rename(stage, target);
    if (status == HAL_OK)
      *changed = true;
    return status;
  }

  const char *backup = jb_string_data(&paths->backup);
  const char *previous = jb_string_data(&paths->previous);
  jb_string_t pending = {0}, retired = {0};
  (void)jb_string_init(&pending, jb_heap_allocator());
  (void)jb_string_init(&retired, jb_heap_allocator());
  hal_status_t status = child_path(&pending, scratch, "pending-backup");
  if (status == HAL_OK)
    status = child_path(&retired, scratch, "committed-backup");
  if (status == HAL_OK)
    status = jb_fs_mkdir(jb_string_data(&pending), false);
  if (status == HAL_OK)
    status = write_stamp(jb_string_data(&pending), backup_stamp, backup_version, stamp, length);
  if (status == HAL_OK)
    status = jb_fs_rename(jb_string_data(&pending), backup);
  if (status == HAL_OK) {
    status = jb_fs_rename(target, previous);
    if (status == HAL_OK) {
      status = jb_fs_rename(stage, target);
      if (status == HAL_OK)
        *changed = true;
      else if (jb_fs_rename(previous, target) != HAL_OK)
        goto done;
    }
    /* Once the target exists again, retire the entire record at once. */
    const hal_status_t retired_status = jb_fs_rename(backup, jb_string_data(&retired));
    if (status == HAL_OK)
      status = retired_status;
  }
done:
  jb_string_destroy(&retired);
  jb_string_destroy(&pending);
  return status;
}

static hal_status_t install_locked(const jb_install_options_t *options,
                                   const install_paths_t *paths, size_t length, bool *changed) {
  const char *workspace = jb_string_data(&paths->workspace);
  hal_status_t status = jb_install_prune_stage(workspace);
  if (status != HAL_OK)
    return status;
  jb_temp_dir_t *scratch = NULL;
  jb_string_t stage = {0};
  (void)jb_string_init(&stage, jb_heap_allocator());
  status = recover(paths, &scratch, changed);
  bool exists = false, current = false;
  if (status == HAL_OK)
    status = installed(options, jb_string_data(&paths->target), length, &exists, &current);
  if (status != HAL_OK || current)
    goto done;
  if (canceled(options)) {
    status = HAL_ECANCELED;
    goto done;
  }
  status = ensure_scratch(paths, &scratch);
  if (status == HAL_OK)
    status = child_path(&stage, jb_temp_dir_path(scratch), tree_name);
  if (status == HAL_OK)
    status = prepare_tree(options, jb_string_data(&stage), length);
  if (status == HAL_OK && canceled(options))
    status = HAL_ECANCELED;
  if (status == HAL_OK)
    status = publish(paths, jb_string_data(&stage), jb_temp_dir_path(scratch), options->stamp,
                     length, exists, changed);
done:
  jb_string_destroy(&stage);
  const hal_status_t cleanup = jb_install_close_stage(workspace, &scratch);
  return status == HAL_OK ? cleanup : status;
}

hal_status_t jb_install_tree(const jb_install_options_t *options, bool *changed) {
  if (options == NULL || changed == NULL || options->destination == NULL ||
      options->stamp == NULL || (!options->check_only && options->prepare == NULL))
    return HAL_EINVAL;
  const size_t length = strlen(options->stamp);
  if (!valid_stamp(options->stamp, length))
    return HAL_EINVAL;
  if (canceled(options))
    return HAL_ECANCELED;

  install_paths_t paths = {0};
  jb_string_t *const strings[] = {&paths.target, &paths.parent,   &paths.lock,
                                  &paths.backup, &paths.previous, &paths.workspace};
  for (size_t i = 0; i < COUNTOF(strings); ++i)
    (void)jb_string_init(strings[i], jb_heap_allocator());
  bool did_change = false;
  hal_status_t status = install_paths(&paths, options->destination, options->check_only);
  if (status == HAL_OK && options->check_only) {
    bool exists = false, current = false;
    status = installed(options, jb_string_data(&paths.target), length, &exists, &current);
    if (status == HAL_OK)
      did_change = !current;
  } else if (status == HAL_OK) {
    status = jb_fs_mkdir(jb_string_data(&paths.parent), true);
    jb_file_lock_t *lock = NULL;
    if (status == HAL_OK)
      status = jb_file_lock_acquire(jb_string_data(&paths.lock), options->lock_timeout_ms,
                                    options->canceled, options->context, &lock);
    if (status == HAL_OK)
      status = install_locked(options, &paths, length, &did_change);
    const hal_status_t released = jb_file_lock_release(&lock);
    if (status == HAL_OK)
      status = released;
  }
  for (size_t i = 0; i < COUNTOF(strings); ++i)
    jb_string_destroy(strings[i]);
  *changed = did_change;
  return status;
}

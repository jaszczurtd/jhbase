#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "jb/array.h"
#include "jb/file.h"
#include "jb/filesystem.h"
#include "jb/installer.h"
#include "jb/process.h"
#include "unity.h"
#include <stdlib.h>
#include <string.h>
#ifndef _WIN32
#include <signal.h>
#include <unistd.h>
#endif

static const char *test_parent;
static jb_temp_dir_t *test_root;
static char paths[8][8192];
static char test_executable[8192];

typedef struct {
  const char *payload;
  unsigned prepares, verifies;
  hal_status_t prepare_status, verify_status;
  bool cancel_after_prepare;
} fixture_t;

static const char *test_path(size_t slot, const char *relative) {
  size_t size = 0;
  TEST_ASSERT_LESS_THAN(COUNTOF(paths), slot);
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_path_join(jb_temp_dir_path(test_root), relative, paths[slot],
                                            sizeof(paths[slot]), &size));
  return paths[slot];
}

static void put(const char *path, const char *text) {
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_write_atomic(path, text, strlen(text), false, &changed));
}

static void content(const char *path, const char *text) {
  jb_file_data_t file = {0};
  const hal_status_t status = jb_file_read(path, 8192, &file);
  const bool matches =
      status == HAL_OK && file.length == strlen(text) && memcmp(file.data, text, file.length) == 0;
  jb_file_release(&file);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, path);
  TEST_ASSERT_TRUE_MESSAGE(matches, path);
}

static void missing(const char *path) {
  jb_fs_info_t info = {0};
  TEST_ASSERT_EQUAL_MESSAGE(HAL_ENOENT, jb_fs_status(path, false, &info), path);
}

static hal_status_t count_stage(void *context, const char *name, const jb_fs_info_t *info) {
  (void)info;
  if (strncmp(name, ".jb-dir-", sizeof ".jb-dir-" - 1) == 0)
    ++*(unsigned *)context;
  return HAL_OK;
}

static void no_staging(void) {
  unsigned stages = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_list(jb_temp_dir_path(test_root), count_stage, &stages));
  TEST_ASSERT_EQUAL_UINT(0, stages);
  missing(test_path(7, "tool with spaces.jb-install-stage"));
}

static hal_status_t prepare(const char *directory, void *context) {
  fixture_t *fixture = context;
  ++fixture->prepares;
  char payload_path[8192];
  size_t size = 0;
  hal_status_t status =
      jb_fs_path_join(directory, "payload", payload_path, sizeof payload_path, &size);
  bool changed = false;
  if (status == HAL_OK)
    status = jb_file_write_atomic(payload_path, fixture->payload, strlen(fixture->payload), false,
                                  &changed);
  return status == HAL_OK ? fixture->prepare_status : status;
}

static hal_status_t prepare_and_terminate(const char *directory, void *context) {
  const hal_status_t status = prepare(directory, context);
  if (status != HAL_OK)
    return status;
#ifndef _WIN32
  (void)raise(SIGKILL);
#endif
  _Exit(79);
}

static hal_status_t verify(const char *directory, void *context) {
  fixture_t *fixture = context;
  ++fixture->verifies;
  if (fixture->verify_status != HAL_OK)
    return fixture->verify_status;
  char payload_path[8192];
  size_t size = 0;
  hal_status_t status =
      jb_fs_path_join(directory, "payload", payload_path, sizeof payload_path, &size);
  jb_file_data_t data = {0};
  if (status == HAL_OK)
    status = jb_file_read(payload_path, 8192, &data);
  if (status == HAL_OK && (data.length != strlen(fixture->payload) ||
                           memcmp(data.data, fixture->payload, data.length) != 0))
    status = HAL_ECONFIG;
  jb_file_release(&data);
  return status;
}

static bool cancel(void *context) {
  const fixture_t *fixture = context;
  return fixture->cancel_after_prepare && fixture->prepares != 0;
}

static jb_install_options_t options(fixture_t *fixture) {
  return (jb_install_options_t){.destination = test_path(0, "tool with spaces"),
                                .stamp = "tool|old pin",
                                .canceled = cancel,
                                .prepare = prepare,
                                .verify = verify,
                                .context = fixture};
}

static void check_then_install_and_recheck(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  install.destination = test_path(0, "missing parent/tool");
  install.check_only = true;
  install.prepare = NULL;
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  missing(test_path(1, "missing parent"));
  TEST_ASSERT_EQUAL_UINT(0, fixture.prepares);
  TEST_ASSERT_EQUAL_UINT(0, fixture.verifies);

  install.check_only = false;
  install.prepare = prepare;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  content(test_path(1, "missing parent/tool/payload"), "old files");
  const char *stamp = test_path(2, "missing parent/tool/.jhbase-component");
  content(stamp, "tool|old pin\n");
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(1, fixture.prepares);
  TEST_ASSERT_EQUAL_UINT(2, fixture.verifies);

  put(stamp, "tool|old pin\n\n");
  install.check_only = true;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  content(stamp, "tool|old pin\n\n");
  put(stamp, "tool|old pin");
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  content(stamp, "tool|old pin");
}

static void repaired_when_verifier_reports_missing_output(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  const char *payload = test_path(1, "tool with spaces/payload");
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(payload, false));
  install.check_only = true;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  missing(payload);
  install.check_only = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  content(payload, "old files");
  TEST_ASSERT_EQUAL_UINT(2, fixture.prepares);
  no_staging();
}

static void failed_preparation_verification_and_cancellation_keep_installed_tree(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  install.stamp = "tool|new pin";
  fixture.payload = "new files";
  const char *payload = test_path(1, "tool with spaces/payload");
  const char *stamp = test_path(2, "tool with spaces/.jhbase-component");
  fixture.prepare_status = HAL_EIO;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  content(payload, "old files");
  content(stamp, "tool|old pin\n");
  fixture.prepare_status = HAL_OK;
  fixture.verify_status = HAL_ECONFIG;
  TEST_ASSERT_EQUAL(HAL_ECONFIG, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  content(payload, "old files");
  content(stamp, "tool|old pin\n");
  fixture.verify_status = HAL_OK;
  fixture.prepares = 0;
  fixture.cancel_after_prepare = true;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(1, fixture.prepares);
  content(payload, "old files");
  content(stamp, "tool|old pin\n");
  missing(test_path(3, "tool with spaces.jb-install-backup"));
  no_staging();

  fixture.cancel_after_prepare = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  content(payload, "new files");
  content(stamp, "tool|new pin\n");
  missing(test_path(3, "tool with spaces.jb-install-backup"));
  no_staging();
}

static void lock_contention_leaves_installed_tree_untouched(void) {
  fixture_t fixture = {.payload = "data", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  jb_file_lock_t *lock = NULL;
  const char *lock_file = test_path(1, "tool with spaces.jb-install-lock");
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_lock_acquire(lock_file, 0, NULL, NULL, &lock));
  bool changed = false;
  install.check_only = true;
  const hal_status_t checked = jb_install_tree(&install, &changed);
  const bool check_changed = changed;
  install.check_only = false;
  const hal_status_t written = jb_install_tree(&install, &changed);
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_lock_release(&lock));
  TEST_ASSERT_EQUAL(HAL_OK, checked);
  TEST_ASSERT_TRUE(check_changed);
  TEST_ASSERT_EQUAL(HAL_EBUSY, written);
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(0, fixture.prepares);
  missing(install.destination);
  no_staging();
}

static void recovery_preserves_earlier_version_or_keeps_committed_tree(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  const char *backup = test_path(1, "tool with spaces.jb-install-backup");
  const char *previous = test_path(2, "tool with spaces.jb-install-backup/tree");
  const char *record = test_path(3, "tool with spaces.jb-install-backup/target-stamp");
  put(record, "jb-install-tree-v1\ntool|new pin\n");
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_rename(install.destination, previous));
  install.check_only = true;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  missing(install.destination);
  content(record, "jb-install-tree-v1\ntool|new pin\n");
  install.check_only = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  TEST_ASSERT_EQUAL_UINT(1, fixture.prepares);
  missing(backup);

  put(record, "jb-install-tree-v1\ntool|new pin\n");
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_rename(install.destination, previous));
  const char *payload = test_path(4, "tool with spaces/payload");
  const char *stamp = test_path(5, "tool with spaces/.jhbase-component");
  put(payload, "new files");
  put(stamp, "tool|new pin\n");
  install.stamp = "tool|new pin";
  fixture.payload = "new files";
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(1, fixture.prepares);
  content(payload, "new files");
  missing(backup);
  no_staging();
}

static void unknown_backup_entries_are_preserved(void) {
  fixture_t fixture = {.payload = "data", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  const char *extra = test_path(1, "tool with spaces.jb-install-backup/notes");
  const char *record = test_path(2, "tool with spaces.jb-install-backup/target-stamp");
  put(extra, "important data");
  put(record, "jb-install-tree-v1\ntool|old pin\n");
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_ECONFIG, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(0, fixture.prepares);
  content(extra, "important data");
  missing(install.destination);
}

static void next_write_reclaims_only_owned_interrupted_staging(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  const char *arguments[] = {"--terminate-after-prepare", install.destination, NULL};
  const jb_process_options_t child = {.executable = test_executable,
                                      .arguments = arguments,
                                      .working_directory = jb_temp_dir_path(test_root),
                                      .timeout_ms = 10000};
  jb_process_result_t result;
  TEST_ASSERT_EQUAL(HAL_OK, jb_process_run(&child, &result));
  TEST_ASSERT_TRUE(result.exited);
#ifdef _WIN32
  TEST_ASSERT_EQUAL_UINT32(79, result.exit_code);
#else
  TEST_ASSERT_EQUAL_INT32(SIGKILL, result.term_signal);
#endif
  const char *workspace = test_path(1, "tool with spaces.jb-install-stage");
  const char *version = test_path(2, "tool with spaces.jb-install-stage/v1");
  const char *payload = test_path(3, "tool with spaces/payload");
  const char *unrelated = test_path(4, ".jb-dir-unrelated/notes");
  const char *foreign = test_path(5, "tool with spaces.jb-install-stage/v1/notes");
  put(unrelated, "retain me");
  content(payload, "old files");

  install.check_only = true;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  unsigned stages = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_list(version, count_stage, &stages));
  TEST_ASSERT_EQUAL_UINT(1, stages);

  install.check_only = false;
  put(foreign, "foreign data");
  TEST_ASSERT_EQUAL(HAL_ECONFIG, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  content(foreign, "foreign data");
  stages = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_list(version, count_stage, &stages));
  TEST_ASSERT_EQUAL_UINT(1, stages);
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(foreign, false));

  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_FALSE(changed);
  TEST_ASSERT_EQUAL_UINT(1, fixture.prepares);
  content(payload, "old files");
  content(unrelated, "retain me");
  missing(workspace);
}

static void invalid_destination_is_rejected(void) {
  fixture_t fixture = {.payload = "data", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  install.destination = "relative";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_install_tree(&install, &changed));
  install.destination = test_path(1, "reserved.jb-install-lock");
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_install_tree(&install, &changed));
  install.destination = test_path(2, "regular-file");
  put(install.destination, "keep this");
  TEST_ASSERT_EQUAL(HAL_ETYPE, jb_install_tree(&install, &changed));
  content(install.destination, "keep this");
  TEST_ASSERT_EQUAL_UINT(0, fixture.prepares);
  no_staging();
}

#ifndef _WIN32
static void final_links_are_rejected(void) {
  fixture_t fixture = {.payload = "data", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  const char *real = test_path(1, "other directory");
  const char *other = test_path(2, "other directory/.jhbase-component");
  put(other, "tool|old pin\n");
  TEST_ASSERT_EQUAL_INT(0, symlink(real, install.destination));
  TEST_ASSERT_EQUAL(HAL_ETYPE, jb_install_tree(&install, &changed));
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(install.destination, false));
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_mkdir(install.destination, false));
  const char *stamp = test_path(3, "tool with spaces/.jhbase-component");
  TEST_ASSERT_EQUAL_INT(0, symlink(other, stamp));
  TEST_ASSERT_EQUAL(HAL_ETYPE, jb_install_tree(&install, &changed));
  content(other, "tool|old pin\n");
  TEST_ASSERT_EQUAL_UINT(0, fixture.prepares);
}
#endif

#ifdef __linux__
static const char *fault_target;
static unsigned rename_failures;
hal_status_t __real_jb_fs_rename(const char *from, const char *to);
hal_status_t __wrap_jb_fs_rename(const char *from, const char *to);
hal_status_t __wrap_jb_fs_rename(const char *from, const char *to) {
  if (rename_failures != 0 && strcmp(to, fault_target) == 0) {
    --rename_failures;
    return HAL_EIO;
  }
  return __real_jb_fs_rename(from, to);
}

static void failed_publication_restores_previous_or_leaves_recoverable_backup(void) {
  fixture_t fixture = {.payload = "old files", .prepare_status = HAL_OK, .verify_status = HAL_OK};
  jb_install_options_t install = options(&fixture);
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  install.stamp = "tool|new pin";
  fixture.payload = "new files";
  fault_target = install.destination;
  rename_failures = 1;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_install_tree(&install, &changed));
  TEST_ASSERT_EQUAL_UINT(0, rename_failures);
  TEST_ASSERT_FALSE(changed);
  content(test_path(1, "tool with spaces/payload"), "old files");
  missing(test_path(2, "tool with spaces.jb-install-backup"));
  no_staging();

  rename_failures = 2;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_install_tree(&install, &changed));
  TEST_ASSERT_EQUAL_UINT(0, rename_failures);
  TEST_ASSERT_FALSE(changed);
  missing(install.destination);
  content(test_path(2, "tool with spaces.jb-install-backup/tree/payload"), "old files");
  no_staging();
  install.stamp = "tool|old pin";
  fixture.payload = "old files";
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_tree(&install, &changed));
  TEST_ASSERT_TRUE(changed);
  content(test_path(1, "tool with spaces/payload"), "old files");
  missing(test_path(2, "tool with spaces.jb-install-backup"));
}
#endif

void setUp(void) { TEST_ASSERT_EQUAL(HAL_OK, jb_temp_dir_create(test_parent, &test_root)); }

void tearDown(void) {
#ifdef __linux__
  rename_failures = 0;
#endif
  TEST_ASSERT_EQUAL(HAL_OK, jb_temp_dir_remove(&test_root));
}

int main(int argc, char **argv) {
  if (argc == 3 && strcmp(argv[1], "--terminate-after-prepare") == 0) {
    fixture_t fixture = {.payload = "partial files", .prepare_status = HAL_OK};
    const jb_install_options_t install = {.destination = argv[2],
                                          .stamp = "tool|new pin",
                                          .prepare = prepare_and_terminate,
                                          .context = &fixture};
    bool changed = false;
    return jb_install_tree(&install, &changed) == HAL_OK ? 0 : 2;
  }
  if (argc != 2)
    return 2;
  size_t size = 0;
  if (jb_fs_realpath(argv[0], test_executable, sizeof test_executable, &size) != HAL_OK)
    return 2;
  test_parent = argv[1];
  UNITY_BEGIN();
  RUN_TEST(check_then_install_and_recheck);
  RUN_TEST(repaired_when_verifier_reports_missing_output);
  RUN_TEST(failed_preparation_verification_and_cancellation_keep_installed_tree);
  RUN_TEST(lock_contention_leaves_installed_tree_untouched);
  RUN_TEST(recovery_preserves_earlier_version_or_keeps_committed_tree);
  RUN_TEST(unknown_backup_entries_are_preserved);
  RUN_TEST(next_write_reclaims_only_owned_interrupted_staging);
  RUN_TEST(invalid_destination_is_rejected);
#ifndef _WIN32
  RUN_TEST(final_links_are_rejected);
#endif
#ifdef __linux__
  RUN_TEST(failed_publication_restores_previous_or_leaves_recoverable_backup);
#endif
  return UNITY_END();
}

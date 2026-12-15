#include "jb/file.h"
#include "jb/filesystem.h"
#include "jb/installer_source.h"
#include "unity.h"
#include <stdio.h>
#include <string.h>

static jb_temp_dir_t *scratch;

void setUp(void) {}
void tearDown(void) {}

static const char *path(const char *name, char *out, size_t capacity) {
  size_t required;
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_fs_path_join(jb_temp_dir_path(scratch), name, out, capacity, &required));
  return out;
}

static void write_bytes(const char *file, const void *data, size_t size) {
  bool changed;
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_write_atomic(file, data, size, false, &changed));
}

static hal_status_t collect_pin(void *context, const char *key, const char *value) {
  unsigned *count = context;
  if (*count == 0) {
    TEST_ASSERT_EQUAL_STRING("GIT_REPO", key);
    TEST_ASSERT_EQUAL_STRING("https://example.test/a?b=c", value);
  } else {
    TEST_ASSERT_EQUAL_STRING("ASSET_1", key);
    TEST_ASSERT_EQUAL_STRING("archive name.zip", value);
  }
  ++*count;
  return HAL_OK;
}

static void test_pin_text(void) {
  static const char pin[] = "# One source of truth\r\n\r\nGIT_REPO=https://example.test/a?b=c\r\n"
                            "ASSET_1=archive name.zip";
  char file[4096];
  write_bytes(path("pin.conf", file, sizeof file), pin, sizeof pin - 1u);
  unsigned count = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_read_pin(file, collect_pin, &count));
  TEST_ASSERT_EQUAL_UINT(2, count);
}

static hal_status_t count_pin(void *context, const char *key, const char *value) {
  (void)key;
  (void)value;
  ++*(unsigned *)context;
  return HAL_OK;
}

static void test_invalid_pins(void) {
  char file[4096];
  path("bad-pin.conf", file, sizeof file);
  static const char repeated[] = "PIN=one\nPIN=two\n";
  write_bytes(file, repeated, sizeof repeated - 1u);
  unsigned count = 0;
  TEST_ASSERT_EQUAL(HAL_EPROTO, jb_install_read_pin(file, count_pin, &count));
  TEST_ASSERT_EQUAL_UINT(1, count);
  static const char nul[] = "PIN=one\0two\n";
  write_bytes(file, nul, sizeof nul - 1u);
  count = 0;
  TEST_ASSERT_EQUAL(HAL_EPROTO, jb_install_read_pin(file, count_pin, &count));
  TEST_ASSERT_EQUAL_UINT(0, count);
}

static void test_archive_kind_uses_url_path(void) {
  jb_install_archive_kind_t kind;
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_install_archive_kind("https://example.test/a.TAR.XZ?b=z.zip", &kind));
  TEST_ASSERT_EQUAL(JB_INSTALL_TAR_XZ, kind);
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_archive_kind("https://example.test/a.zip#b.tar.gz", &kind));
  TEST_ASSERT_EQUAL(JB_INSTALL_ZIP, kind);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_install_archive_kind("https://example.test/a.nupkg?b=z.tar.gz", &kind));
  TEST_ASSERT_EQUAL(JB_INSTALL_ZIP, kind);
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_archive_kind("https://example.test/a.tar.gz", &kind));
  TEST_ASSERT_EQUAL(JB_INSTALL_TAR_GZIP, kind);
  TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED,
                    jb_install_archive_kind("https://example.test/download?name=a.zip", &kind));
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_install_archive_kind("http://example.test/a.zip", &kind));
}

static hal_status_t archive_used(const char *file, void *context) {
  jb_file_data_t contents = {0};
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_read(file, 3, &contents));
  TEST_ASSERT_EQUAL_UINT(3, contents.length);
  TEST_ASSERT_EQUAL_MEMORY("abc", contents.data, 3);
  jb_file_release(&contents);
  ++*(unsigned *)context;
  return HAL_OK;
}

static void test_archive_cache_checks_limit_and_sha(void) {
  static const char sha256[] = "BA7816BF8F01CFEA414140DE5DAE2223B00361A396177A9CB410FF61F20015AD";
  static const char url[] = "https://example.test/checked.zip?download=1";
  char file[4096];
  write_bytes(path("checked.zip", file, sizeof file), "abc", 3);
  jb_download_options_t options = {.max_bytes = 3, .timeout_ms = 100};
  jb_download_result_t result;
  unsigned calls = 0;
  const char *directory = jb_temp_dir_path(scratch);
  TEST_ASSERT_EQUAL(
      HAL_OK, jb_install_fetch(url, sha256, directory, &options, archive_used, &calls, &result));
  TEST_ASSERT_EQUAL_UINT(1, calls);
  TEST_ASSERT_EQUAL_UINT(0, result.attempts);
  --options.max_bytes;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_install_fetch(url, sha256, directory, &options, archive_used,
                                                    &calls, &result));
  TEST_ASSERT_EQUAL_UINT(1, calls);
  TEST_ASSERT_EQUAL_UINT(0, result.attempts);
}

static void test_cache_reclaims_only_owned_interrupted_staging(void) {
  static const char sha256[] = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  static const char url[] = "https://example.test/interrupted.zip";
  static const char workspace[] = "interrupted.zip.jhbase-download-stage";
#ifdef _WIN32
  const char temporary[] = ".jb-dir-0123456789abcdef0123456789abcdef";
#else
  const char temporary[] = ".jb-dir-Ab1cD2";
#endif
  char file[4096], foreign[4096], partial[4096], relative[160];
  write_bytes(path("interrupted.zip", file, sizeof file), "abc", 3);
  const int length = snprintf(relative, sizeof relative, "%s/v1/%s/archive", workspace, temporary);
  TEST_ASSERT_TRUE(length > 0 && (size_t)length < sizeof relative);
  write_bytes(path(relative, partial, sizeof partial), "incomplete", 10);
  write_bytes(path("interrupted.zip.jhbase-download-stage/v1/notes", foreign, sizeof foreign),
              "foreign", 7);

  jb_download_options_t options = {.max_bytes = 3, .timeout_ms = 100};
  jb_download_result_t result;
  unsigned calls = 0;
  const char *directory = jb_temp_dir_path(scratch);
  TEST_ASSERT_EQUAL(HAL_ECONFIG, jb_install_fetch(url, sha256, directory, &options, archive_used,
                                                  &calls, &result));
  TEST_ASSERT_EQUAL_UINT(0, calls);
  jb_fs_info_t info = {0};
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_status(partial, false, &info));
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_status(foreign, false, &info));
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(foreign, false));
  TEST_ASSERT_EQUAL(
      HAL_OK, jb_install_fetch(url, sha256, directory, &options, archive_used, &calls, &result));
  TEST_ASSERT_EQUAL_UINT(1, calls);
  TEST_ASSERT_EQUAL_UINT(0, result.attempts);
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_fs_status(path(workspace, file, sizeof file), false, &info));
}

int main(int argc, char **argv) {
  if (argc != 2 || jb_temp_dir_create(argv[1], &scratch) != HAL_OK)
    return 2;
  UNITY_BEGIN();
  RUN_TEST(test_pin_text);
  RUN_TEST(test_invalid_pins);
  RUN_TEST(test_archive_kind_uses_url_path);
  RUN_TEST(test_archive_cache_checks_limit_and_sha);
  RUN_TEST(test_cache_reclaims_only_owned_interrupted_staging);
  const int result = UNITY_END();
  return jb_temp_dir_remove(&scratch) == HAL_OK ? result : 2;
}

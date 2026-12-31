#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "https_fixture.h"
#include "jb/array.h"
#include "jb/download.h"
#include "jb/file.h"
#include "jb/filesystem.h"
#ifdef JB_TEST_INSTALLER
#include "jb/installer_source.h"
#endif
#include "jb/thread.h"
#include "unity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#endif

/* Body sizes: one small resource and one large enough to span many reads. */
enum { LARGE_BYTES = 8u << 20, NO_LENGTH_BYTES = 1u << 20, HOLD_BYTES = 256u << 10 };

static const char ok_body[] = "jhbase download test\n";
static const char second_body[] = "second attempt\n";
static char *large_body;
static const char *openssl_tool;
static char test_root[4096], pki_dir[4096], www_good[4096], www_alt[4096], out_dir[4096];
static char ca_file[4096], other_ca_file[4096], diagnostics[4096];
static hf_server_t *crl_server, *crl_staller, *router, *proxy;
static hf_tls_t *good, *alt, *wrong, *untrusted, *revoked, *stalled1, *stalled2;

#ifdef __linux__
/* Faults for writes to regular files, which only the download writer makes
 * while a test arms them; they run on the transfer's worker thread. */
static pthread_mutex_t write_lock = PTHREAD_MUTEX_INITIALIZER;
static int fail_file_write_errno;    /* nonzero: writes fail with this errno */
static size_t partial_file_write;    /* the first failing write still stores this many bytes */
static unsigned block_file_write_ms; /* the next write sleeps this long first */
static bool raise_on_file_write;     /* the next write raises SIGPIPE on its thread */
static bool hold_file_write;         /* the next write waits until this is cleared */
static bool file_write_held;
static int raised_on_write;

static void set_write_faults(int error, size_t partial, unsigned block_ms, bool raise_signal) {
  (void)pthread_mutex_lock(&write_lock);
  fail_file_write_errno = error;
  partial_file_write = partial;
  block_file_write_ms = block_ms;
  raise_on_file_write = raise_signal;
  (void)pthread_mutex_unlock(&write_lock);
}

ssize_t __real_write(int descriptor, const void *data, size_t size);
ssize_t __wrap_write(int descriptor, const void *data, size_t size);
ssize_t __wrap_write(int descriptor, const void *data, size_t size) {
  struct stat info;
  if (fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode))
    return __real_write(descriptor, data, size);
  (void)pthread_mutex_lock(&write_lock);
  const int error = fail_file_write_errno;
  const size_t partial = partial_file_write;
  const unsigned block_ms = block_file_write_ms;
  const bool raise_signal = raise_on_file_write;
  file_write_held = hold_file_write;
  for (int waits = 0; waits < 5000 && hold_file_write; ++waits) {
    (void)pthread_mutex_unlock(&write_lock);
    hf_sleep_ms(1u);
    (void)pthread_mutex_lock(&write_lock);
  }
  file_write_held = false;
  partial_file_write = 0;
  block_file_write_ms = 0;
  raise_on_file_write = false;
  raised_on_write += raise_signal ? 1 : 0;
  (void)pthread_mutex_unlock(&write_lock);
  if (block_ms != 0u)
    hf_sleep_ms(block_ms);
  if (raise_signal)
    (void)raise(SIGPIPE);
  if (error != 0 && partial != 0u)
    return __real_write(descriptor, data, size < partial ? size : partial);
  if (error != 0) {
    errno = error;
    return -1;
  }
  return __real_write(descriptor, data, size);
}

/* Lookups of slow.invalid sleep in the resolver thread; the count tells when
 * a detached libcurl resolver thread has left the wrapper. */
static pthread_mutex_t slow_lock = PTHREAD_MUTEX_INITIALIZER;
static int slow_lookups;
int __real_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result) {
  if (node == NULL || strcmp(node, "slow.invalid") != 0)
    return __real_getaddrinfo(node, service, hints, result);
  (void)pthread_mutex_lock(&slow_lock);
  ++slow_lookups;
  (void)pthread_mutex_unlock(&slow_lock);
  struct timespec duration = {3, 0};
  while (nanosleep(&duration, &duration) != 0) {
  }
  (void)pthread_mutex_lock(&slow_lock);
  --slow_lookups;
  (void)pthread_mutex_unlock(&slow_lock);
  return EAI_NONAME;
}

#ifdef JB_TEST_WRAPS_THREAD_START
static pthread_mutex_t start_lock = PTHREAD_MUTEX_INITIALIZER;
/* Not HAL_NONE: jb_thread_start fails with this status. */
static hal_status_t fail_thread_start = HAL_NONE;
/* jb_thread_start of this number, from 1, returns that long after the thread runs. */
static unsigned late_thread_start, late_thread_start_ms;

static void set_start_faults(hal_status_t failure, unsigned late_number, unsigned late_ms) {
  (void)pthread_mutex_lock(&start_lock);
  fail_thread_start = failure;
  late_thread_start = late_number;
  late_thread_start_ms = late_ms;
  (void)pthread_mutex_unlock(&start_lock);
}

hal_status_t __real_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context);
hal_status_t __wrap_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context);
hal_status_t __wrap_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context) {
  (void)pthread_mutex_lock(&start_lock);
  const hal_status_t failure = fail_thread_start;
  const bool late = late_thread_start == 1u;
  const unsigned late_ms = late_thread_start_ms;
  late_thread_start -= late_thread_start != 0u ? 1u : 0u;
  (void)pthread_mutex_unlock(&start_lock);
  if (failure != HAL_NONE)
    return failure;
  const hal_status_t status = __real_jb_thread_start(thread, entry, context);
  if (late)
    hf_sleep_ms(late_ms);
  return status;
}
#endif

/* While armed, fsync fails, or takes this long first: of a regular file for the
 * flush of a complete download, of a directory for its publication. */
int __real_fsync(int descriptor);
/* A regular file, since a test has cleared them. */
static bool file_flush_begun, file_flushed;
static bool faulty_directory_fsync;
static int fail_fsync_errno;
static unsigned delay_fsync_ms;
int __wrap_fsync(int descriptor);
int __wrap_fsync(int descriptor) {
  struct stat info;
  const bool known = fstat(descriptor, &info) == 0, regular = known && S_ISREG(info.st_mode);
  (void)pthread_mutex_lock(&write_lock);
  const bool directory = faulty_directory_fsync;
  const int error = fail_fsync_errno;
  const unsigned delay_ms = delay_fsync_ms;
  file_flush_begun = file_flush_begun || regular;
  (void)pthread_mutex_unlock(&write_lock);
  if ((error != 0 || delay_ms != 0u) && (directory ? known && S_ISDIR(info.st_mode) : regular)) {
    hf_sleep_ms(delay_ms);
    if (error != 0) {
      errno = error;
      return -1;
    }
  }
  const int result = __real_fsync(descriptor);
  (void)pthread_mutex_lock(&write_lock);
  file_flushed = file_flushed || regular;
  (void)pthread_mutex_unlock(&write_lock);
  return result;
}
static void set_fsync_faults(bool of_directories, int error, unsigned delay_ms) {
  (void)pthread_mutex_lock(&write_lock);
  faulty_directory_fsync = of_directories;
  fail_fsync_errno = error;
  delay_fsync_ms = delay_ms;
  (void)pthread_mutex_unlock(&write_lock);
}

/* While armed, a temporary file takes this long to create, which can also fail,
 * to close and to remove. */
static unsigned delay_creation_ms, delay_close_ms, delay_removal_ms;
static int fail_creation_errno;
static unsigned removed_files;

static void set_file_faults(unsigned creation_ms, int creation_error, unsigned close_ms,
                            unsigned removal_ms) {
  (void)pthread_mutex_lock(&write_lock);
  delay_creation_ms = creation_ms;
  fail_creation_errno = creation_error;
  delay_close_ms = close_ms;
  delay_removal_ms = removal_ms;
  (void)pthread_mutex_unlock(&write_lock);
}

static unsigned read_locked(const unsigned *value) {
  (void)pthread_mutex_lock(&write_lock);
  const unsigned result = *value;
  (void)pthread_mutex_unlock(&write_lock);
  return result;
}

int __real_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...);
int __wrap_open(const char *path, int flags, ...) {
  va_list arguments;
  va_start(arguments, flags);
  const mode_t mode = (flags & O_CREAT) != 0 ? (mode_t)va_arg(arguments, int) : 0;
  va_end(arguments);
  if ((flags & O_CREAT) != 0 && strstr(path, ".tmp-") != NULL) {
    (void)pthread_mutex_lock(&write_lock);
    const unsigned delay_ms = delay_creation_ms;
    const int error = fail_creation_errno;
    (void)pthread_mutex_unlock(&write_lock);
    hf_sleep_ms(delay_ms);
    if (error != 0) {
      errno = error;
      return -1;
    }
  }
  return __real_open(path, flags, mode);
}

int __real_close(int descriptor);
int __wrap_close(int descriptor);
int __wrap_close(int descriptor) {
  struct stat info;
  const unsigned delay_ms = read_locked(&delay_close_ms);
  if (delay_ms != 0u && fstat(descriptor, &info) == 0 && S_ISREG(info.st_mode))
    hf_sleep_ms(delay_ms);
  return __real_close(descriptor);
}

/* In place of the one in the C library: the C++ library calls it, where --wrap
 * does not reach. */
int remove(const char *path) {
  const bool temporary = strstr(path, ".tmp-") != NULL;
  if (temporary)
    hf_sleep_ms(read_locked(&delay_removal_ms));
  if (unlink(path) != 0)
    return errno == EISDIR || errno == EPERM ? rmdir(path) : -1;
  (void)pthread_mutex_lock(&write_lock);
  removed_files += temporary ? 1u : 0u;
  (void)pthread_mutex_unlock(&write_lock);
  return 0;
}

static volatile sig_atomic_t sigpipe_count;
static void count_sigpipe(int signal_number) {
  (void)signal_number;
  sigpipe_count = sigpipe_count + 1;
}
#endif

void setUp(void) {}

/* A failed test leaves its faults armed. */
void tearDown(void) {
#ifdef __linux__
  set_write_faults(0, 0u, 0u, false);
  set_fsync_faults(false, 0, 0u);
  set_file_faults(0u, 0, 0u, 0u);
#endif
#ifdef JB_TEST_WRAPS_THREAD_START
  set_start_faults(HAL_NONE, 0u, 0u);
#endif
}

static const char *join(char *out, size_t capacity, const char *base, const char *relative) {
  size_t required = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_path_join(base, relative, out, capacity, &required));
  return out;
}

static void write_bytes(const char *path, const void *data, size_t length) {
  bool changed = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_write_atomic(path, data, length, false, &changed));
}

/* A complete HTTP response with LF line ends: s_server on Windows reads it in
 * text mode, which keeps LF-only bytes unchanged. declared < 0 omits the
 * Content-Length header (the body ends with the connection). */
static void write_response(const char *directory, const char *name, const char *status,
                           const char *headers, const char *body, size_t length, long declared) {
  char head[1024], path[4096];
  int written;
  if (declared < 0)
    written = snprintf(head, sizeof(head), "HTTP/1.1 %s\n%sConnection: close\n\n", status, headers);
  else
    written =
        snprintf(head, sizeof(head), "HTTP/1.1 %s\n%sContent-Length: %ld\nConnection: close\n\n",
                 status, headers, declared);
  TEST_ASSERT_TRUE(written > 0 && (size_t)written < sizeof(head));
  char *response = malloc((size_t)written + length + 1u);
  TEST_ASSERT_NOT_NULL(response);
  memcpy(response, head, (size_t)written);
  if (length > 0u)
    memcpy(response + written, body, length);
  write_bytes(join(path, sizeof(path), directory, name), response, (size_t)written + length);
  free(response);
}

static void url(char *out, size_t capacity, uint16_t port, const char *path) {
  const int written = snprintf(out, capacity, "https://localhost:%u/%s", (unsigned)port, path);
  TEST_ASSERT_TRUE(written > 0 && (size_t)written < capacity);
}

static jb_download_options_t defaults(void) {
  jb_download_options_t options;
  memset(&options, 0, sizeof(options));
  options.max_bytes = 64u << 20;
  options.ca_file = ca_file;
  options.connect_timeout_ms = 10000u;
  options.timeout_ms = 60000u;
  options.retry_delay_ms = 10u;
  options.max_attempts = 1u;
  options.max_redirects = 5u;
  return options;
}

#ifdef JB_TEST_INSTALLER
static hal_status_t read_cached_archive(const char *file, void *context) {
  jb_file_data_t bytes = {0};
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_read(file, sizeof ok_body, &bytes));
  TEST_ASSERT_EQUAL_UINT(sizeof ok_body - 1u, bytes.length);
  TEST_ASSERT_EQUAL_MEMORY(ok_body, bytes.data, bytes.length);
  jb_file_release(&bytes);
  ++*(unsigned *)context;
  return HAL_OK;
}

static void test_installer_verifies_cold_and_warm_cache(void) {
  static const char expected[] = "981ece35998aeea28c4f11cb16e8cb73b9fa5750adff4c673b859ceb501f1d23";
  static const char wrong_sha[] =
      "001ece35998aeea28c4f11cb16e8cb73b9fa5750adff4c673b859ceb501f1d23";
  char cache[4096], remote[128];
  join(cache, sizeof cache, out_dir, "installer-cache");
  url(remote, sizeof remote, hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  unsigned callbacks = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_fetch(remote, expected, cache, &options, read_cached_archive,
                                             &callbacks, &result));
  TEST_ASSERT_EQUAL_UINT(1, result.attempts);
  TEST_ASSERT_EQUAL_UINT(1, callbacks);
  TEST_ASSERT_TRUE(result.replaced);
  /* The archive with the wrong pin never replaces the cache entry. */
  TEST_ASSERT_EQUAL(HAL_EPROTO, jb_install_fetch(remote, wrong_sha, cache, &options,
                                                 read_cached_archive, &callbacks, &result));
  TEST_ASSERT_EQUAL_UINT(1, result.attempts);
  TEST_ASSERT_EQUAL_UINT(1, callbacks);
  TEST_ASSERT_NOT_NULL(strstr(result.message, "SHA-256"));
  TEST_ASSERT_FALSE(result.replaced);
  TEST_ASSERT_EQUAL(HAL_OK, jb_install_fetch(remote, expected, cache, &options, read_cached_archive,
                                             &callbacks, &result));
  TEST_ASSERT_EQUAL_UINT(0, result.attempts);
  TEST_ASSERT_EQUAL_UINT(2, callbacks);
  TEST_ASSERT_FALSE(result.replaced);
  join(cache, sizeof cache, out_dir, "installer-cache-no-total");
  options.timeout_ms = 0u;
  const jb_download_policy_t policy = {.idle_timeout_ms = 3500u};
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_install_fetch_with_policy(remote, expected, cache, &options, &policy, 1000u,
                                                 read_cached_archive, &callbacks, &result));
  TEST_ASSERT_EQUAL_UINT(1, result.attempts);
  TEST_ASSERT_EQUAL_UINT(3, callbacks);
}

#ifdef __linux__
/* The download replaces a private copy, whose directory cannot be flushed. The
 * cache entry stays, and the message says nothing else. */
static void test_installer_keeps_the_cache_when_the_copy_is_unconfirmed(void) {
  static const char expected[] = "981ece35998aeea28c4f11cb16e8cb73b9fa5750adff4c673b859ceb501f1d23";
  char cache[4096], entry[4096], remote[128];
  join(cache, sizeof cache, out_dir, "installer-cache-unconfirmed");
  write_bytes(join(entry, sizeof entry, cache, "ok"), "previous", 8u);
  url(remote, sizeof remote, hf_tls_port(good), "ok");
  const jb_download_options_t options = defaults();
  jb_download_result_t result;
  unsigned callbacks = 0;
  set_fsync_faults(true, EIO, 0u);
  TEST_ASSERT_EQUAL(HAL_EIO, jb_install_fetch(remote, expected, cache, &options,
                                              read_cached_archive, &callbacks, &result));
  TEST_ASSERT_EQUAL_UINT(1, result.attempts);
  TEST_ASSERT_EQUAL_UINT(0, callbacks);
  TEST_ASSERT_FALSE(result.replaced);
  TEST_ASSERT_EQUAL_STRING("cannot flush the downloaded archive to the disk", result.message);
  jb_file_data_t bytes = {0};
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_read(entry, 64u, &bytes));
  TEST_ASSERT_EQUAL_UINT(8u, bytes.length);
  TEST_ASSERT_EQUAL_MEMORY("previous", bytes.data, bytes.length);
  jb_file_release(&bytes);
}
#endif
#endif

/* A fresh destination directory per test, with a space and non-ASCII name. */
static void destination(char *directory, size_t directory_capacity, char *file,
                        size_t file_capacity, const char *test) {
  char name[256];
  (void)snprintf(name, sizeof(name), "%s pobrane \xc5\xbc\xc3\xb3\xc5\x82w", test);
  join(directory, directory_capacity, out_dir, name);
  (void)jb_fs_remove(directory, true);
  join(file, file_capacity, directory, "plik \xc4\x85.bin");
}

static hal_status_t count_entry(void *context, const char *name, const jb_fs_info_t *info) {
  (void)name;
  (void)info;
  ++*(size_t *)context;
  return HAL_OK;
}

/* No temporary sibling survives: the directory holds only the expected file. */
static void assert_entries(const char *directory, size_t expected) {
  size_t count = 0;
  const hal_status_t status = jb_fs_list(directory, count_entry, &count);
  if (status == HAL_ENOENT && expected == 0u)
    return;
  TEST_ASSERT_EQUAL(HAL_OK, status);
  TEST_ASSERT_EQUAL_size_t(expected, count);
}

static size_t entries_of(const char *directory) {
  size_t count = 0;
  return jb_fs_list(directory, count_entry, &count) == HAL_OK ? count : SIZE_MAX;
}

/* Wait until an abandoned attempt has deleted its temporary file. */
static void wait_for_entries(const char *directory, size_t expected) {
  for (uint32_t waited = 0; entries_of(directory) != expected && waited < 60000u; waited += 50u)
    hf_sleep_ms(50u);
  TEST_ASSERT_EQUAL_size_t(expected, entries_of(directory));
}

static void assert_content(const char *path, const void *data, size_t length) {
  jb_file_data_t file = {0};
  TEST_ASSERT_EQUAL(HAL_OK, jb_file_read(path, (size_t)LARGE_BYTES * 2u, &file));
  TEST_ASSERT_EQUAL_size_t(length, file.length);
  if (length > 0u)
    TEST_ASSERT_EQUAL_MEMORY(data, file.data, length);
  jb_file_release(&file);
}

static void assert_absent(const char *path) {
  jb_fs_info_t info;
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_fs_status(path, false, &info));
}

typedef struct {
  uint32_t calls;
  uint32_t attempt;
  uint64_t received;
  uint64_t expected;
  uint64_t cancel_at_bytes; /* cancel once this many bytes arrived; 0: never */
  uint64_t cancel_at_ms;    /* cancel once this much time passed; 0: never */
  uint64_t started_ms;
  uint64_t busy_until_ms; /* the progress callback returns only then; 0: at once */
  const char *replaced;   /* file that the callback then overwrites; NULL: none */
  bool cancel;
} probe_t;

static void probe_progress(void *context, uint32_t attempt, uint64_t received, uint64_t expected) {
  probe_t *probe = context;
  ++probe->calls;
  probe->attempt = attempt;
  probe->received = received;
  probe->expected = expected;
  if (probe->cancel_at_bytes > 0u && received >= probe->cancel_at_bytes)
    probe->cancel = true;
  while (hf_now_ms() < probe->busy_until_ms)
    hf_sleep_ms(10u);
  if (probe->replaced != NULL)
    write_bytes(probe->replaced, "edited", 6u);
}

static bool probe_canceled(void *context) {
  probe_t *probe = context;
  if (probe->cancel_at_ms > 0u && hf_now_ms() - probe->started_ms >= probe->cancel_at_ms)
    probe->cancel = true;
  return probe->cancel;
}

static void plan(const hf_action_t *actions, size_t count, hf_action_kind_t fallback) {
  const hf_action_t rest = {fallback, 0u, 0u};
  hf_router_plan(router, actions, count, rest);
}

static void test_info_reports_the_linked_library(void) {
  jb_download_info_t info;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_info(NULL));
  TEST_ASSERT_EQUAL(HAL_OK, jb_download_info(&info));
  /* The pin names the release; the text from its git tag may carry -DEV. */
  char *end = NULL;
  const unsigned long major = strtoul(JB_EXPECTED_CURL_VERSION, &end, 10);
  const unsigned long minor = strtoul(end + 1, &end, 10);
  const unsigned long patch = strtoul(end + 1, &end, 10);
  TEST_ASSERT_EQUAL_HEX32((uint32_t)(major << 16 | minor << 8 | patch), info.version_number);
  TEST_ASSERT_EQUAL_INT(
      0, strncmp(info.version, JB_EXPECTED_CURL_VERSION, strlen(JB_EXPECTED_CURL_VERSION)));
#ifdef _WIN32
  TEST_ASSERT_EQUAL_STRING("Schannel", info.tls_backend);
#else
  TEST_ASSERT_EQUAL_INT(0, strncmp(info.tls_backend, "OpenSSL/", 8u));
#endif
  TEST_ASSERT_TRUE(info.https);
  TEST_ASSERT_TRUE(info.async_dns);
  TEST_ASSERT_TRUE(info.threadsafe);
}

static void test_arguments_and_urls_are_checked_first(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "arguments");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, &options, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(NULL, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, NULL, &options, &result));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, NULL, &result));
  jb_download_options_t broken = options;
  broken.max_attempts = 0u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, &broken, &result));
  broken = options;
  broken.timeout_ms = 0u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, &broken, &result));
  broken = options;
  broken.connect_timeout_ms = 0u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, &broken, &result));
  /* Policy checks happen before any connection or file access. */
  const hf_action_t forward = {HF_FORWARD, hf_tls_port(good), 0u};
  plan(&forward, 1u, HF_FORWARD);
  const uint32_t before = hf_server_connections(router);
  char plain[512];
  (void)snprintf(plain, sizeof(plain), "http://localhost:%u/ok", (unsigned)hf_server_port(router));
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_download_file(plain, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  TEST_ASSERT_TRUE(result.message[0] != '\0');
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_download_file("ftp://localhost/ok", file, &options, &result));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file("https://", file, &options, &result));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file("not a url", file, &options, &result));
  /* A proxy libcurl could not use is refused before the first attempt. */
  jb_download_options_t proxied = options;
  char routed_ok[512];
  url(routed_ok, sizeof(routed_ok), hf_server_port(router), "ok");
  proxied.proxy = "ftp://127.0.0.1:1";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(routed_ok, file, &proxied, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  proxied.proxy = "";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(routed_ok, file, &proxied, &result));
  TEST_ASSERT_EQUAL_UINT32(before, hf_server_connections(router));
  assert_absent(directory);
  /* A destination that cannot be created stops before the first transfer. */
  char blocker[4096], below[4096];
  join(blocker, sizeof(blocker), out_dir, "a file, not a directory");
  write_bytes(blocker, "x", 1u);
  join(below, sizeof(below), blocker, "child.bin");
  char routed[512];
  url(routed, sizeof(routed), hf_server_port(router), "ok");
  TEST_ASSERT_NOT_EQUAL(HAL_OK, jb_download_file(routed, below, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(before, hf_server_connections(router));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, "relative.bin", &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
}

static void test_trusted_download_publishes_exact_bytes(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  options.progress = probe_progress;
  options.canceled = probe_canceled;
  options.context = &probe;
  destination(directory, sizeof(directory), file, sizeof(file), "trusted");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(200u, result.http_status);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
  TEST_ASSERT_EQUAL_STRING("", result.message);
  TEST_ASSERT_TRUE(probe.calls > 0u);
  TEST_ASSERT_EQUAL_UINT32(1u, probe.attempt);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, probe.received);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, probe.expected);
  /* The same bytes again, then an empty body. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_download_file(address, file, &options, &result));
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  url(address, sizeof(address), hf_tls_port(good), "empty");
  options.max_bytes = 0u;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, NULL, 0u);
  assert_entries(directory, 1u);
}

static void test_failure_keeps_the_previous_destination(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "previous");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "notfound");
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_download_file(address, file, &options, &result));
  url(address, sizeof(address), hf_tls_port(untrusted), "ok");
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  /* A cancellation requested with the last fragment wins over publishing. */
  probe_t probe = {0};
  probe.cancel_at_bytes = sizeof(ok_body) - 1u;
  options.progress = probe_progress;
  options.canceled = probe_canceled;
  options.context = &probe;
  url(address, sizeof(address), hf_tls_port(good), "ok");
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, probe.received);
  assert_content(file, "previous", 8u);
  assert_entries(directory, 1u);
}

static void test_redirects_follow_https_only(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "redirects");
  url(address, sizeof(address), hf_tls_port(good), "redirect-https");
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  TEST_ASSERT_EQUAL_UINT32(200u, result.http_status);
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(file, false));
  options.max_redirects = 0u;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  /* The limit comes before the scheme of the target. */
  url(address, sizeof(address), hf_tls_port(good), "redirect-http");
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  options.max_redirects = 3u;
  options.max_attempts = 3u;
  url(address, sizeof(address), hf_tls_port(good), "loop");
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* A redirect to plain HTTP never reaches the plain server. */
  const uint32_t before = hf_server_connections(crl_server);
  url(address, sizeof(address), hf_tls_port(good), "redirect-http");
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(before, hf_server_connections(crl_server));
  /* The same goes for a scheme that libcurl lacks, does not know at all or
   * cannot parse the rest of. */
  static const struct {
    const char *name;
    hal_status_t status;
  } targets[] = {{"redirect-ftp", HAL_EPERM},
                 {"redirect-mailto", HAL_EPERM},
                 {"redirect-unknown", HAL_EPERM},
                 {"redirect-half", HAL_EPERM},
                 /* An allowed redirect does not explain an answer that is not HTTP. */
                 {"redirect-nohttp", HAL_EPROTO},
                 {"redirect-https-nohttp", HAL_EPROTO}};
  for (size_t index = 0; index < COUNTOF(targets); ++index) {
    url(address, sizeof(address), hf_tls_port(good), targets[index].name);
    TEST_ASSERT_EQUAL_MESSAGE(targets[index].status,
                              jb_download_file(address, file, &options, &result),
                              targets[index].name);
    TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  }
  assert_entries(directory, 0u);
}

static void test_verification_failures_are_final(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "verification");
  url(address, sizeof(address), hf_tls_port(untrusted), "ok");
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_NOT_EQUAL(0, result.transfer_error);
  TEST_ASSERT_TRUE(result.message[0] != '\0');
  url(address, sizeof(address), hf_tls_port(wrong), "ok");
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* The bundle replaces the trust store: another CA does not vouch for good. */
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.ca_file = other_ca_file;
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  /* The system store does not contain the test CA. */
  options.ca_file = NULL;
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  char missing[4096];
  options.ca_file = join(missing, sizeof(missing), out_dir, "missing ca.pem");
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_download_file(address, file, &options, &result));
  assert_entries(directory, 0u);
}

#ifdef _WIN32
/* Schannel checks revocation of the whole chain through the CRL points. */
static void test_schannel_checks_revocation(void) {
  char directory[4096], file[4096], address[512], request[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "revocation");
  url(address, sizeof(address), hf_tls_port(revoked), "ok");
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  /* The good server of the same CA passes, so the CRL itself is valid. */
  TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result.message, "revoked"), result.message);
  TEST_ASSERT_TRUE(hf_server_connections(crl_server) > 0u);
  hf_server_last_request(crl_server, request, sizeof(request));
  TEST_ASSERT_EQUAL_INT(0, strncmp(request, "GET /root.crl ", 14u));
  assert_entries(directory, 0u);
}

/* Schannel fetches CRLs in a blocking call that no libcurl option limits; a
 * CRL server that never answers must not hold the call past cancellation or
 * the connection limit. Each case uses its own CRL address, so no cached
 * failure of the other one decides it. */
static void test_blocking_revocation_check_is_bounded(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "stalled crl");
  options.canceled = probe_canceled;
  options.context = &probe;
  probe.started_ms = hf_now_ms();
  probe.cancel_at_ms = 300u;
  url(address, sizeof(address), hf_tls_port(stalled1), "ok");
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - probe.started_ms < 1500u);
  options.canceled = NULL;
  options.connect_timeout_ms = 500u;
  url(address, sizeof(address), hf_tls_port(stalled2), "ok");
  const uint64_t started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - started < 2000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_TRUE(hf_server_connections(crl_staller) > 0u);
  /* The abandoned attempts delete their files once Schannel gives up. */
  wait_for_entries(directory, 0u);
}
#endif

static void test_http_errors_are_not_retried(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "http errors");
  url(address, sizeof(address), hf_tls_port(good), "notfound");
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(404u, result.http_status);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT64(0u, result.bytes);
  url(address, sizeof(address), hf_tls_port(good), "forbidden");
  TEST_ASSERT_EQUAL(HAL_EAUTH, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(403u, result.http_status);
  /* A final status outside 2xx without a redirect is not a success. */
  url(address, sizeof(address), hf_tls_port(good), "notmodified");
  TEST_ASSERT_EQUAL(HAL_EPROTO, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(304u, result.http_status);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* Nor is an answer that is not HTTP; the URL itself was allowed. */
  url(address, sizeof(address), hf_tls_port(good), "nohttp");
  TEST_ASSERT_EQUAL(HAL_EPROTO, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.http_status);
  assert_entries(directory, 0u);
}

static void test_transient_failures_are_retried(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "retries");
  /* 503 from the first backend, success from the second. */
  const hf_action_t busy_then_good[] = {{HF_FORWARD, hf_tls_port(alt), 0u},
                                        {HF_FORWARD, hf_tls_port(good), 0u}};
  plan(busy_then_good, COUNTOF(busy_then_good), HF_CLOSE);
  const uint32_t before = hf_server_connections(router);
  url(address, sizeof(address), hf_server_port(router), "retry");
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, second_body, sizeof(second_body) - 1u);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(before + 2u, hf_server_connections(router));
  /* A truncated body (Content-Length larger than the data), then success. */
  plan(busy_then_good, COUNTOF(busy_then_good), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "flaky");
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  /* The TLS stream breaks in the middle of the body, then success. */
  const hf_action_t cut_then_good[] = {{HF_CUT, hf_tls_port(good), HOLD_BYTES},
                                       {HF_FORWARD, hf_tls_port(good), 0u}};
  plan(cut_then_good, COUNTOF(cut_then_good), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "large");
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, large_body, LARGE_BYTES);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(file, false));
  /* Exhausted attempts report the last failure and publish nothing. */
  url(address, sizeof(address), hf_tls_port(good), "unavailable");
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(3u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(503u, result.http_status);
  url(address, sizeof(address), hf_tls_port(good), "truncated");
  options.max_attempts = 2u;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  TEST_ASSERT_EQUAL_UINT64(10u, result.bytes);
  assert_entries(directory, 0u);
}

static void test_retry_after_is_honored_within_the_budget(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 2u;
  options.retry_delay_ms = 0u;
  destination(directory, sizeof(directory), file, sizeof(file), "retry after");
  const hf_action_t busy_then_alt[] = {{HF_FORWARD, hf_tls_port(good), 0u},
                                       {HF_FORWARD, hf_tls_port(alt), 0u}};
  plan(busy_then_alt, COUNTOF(busy_then_alt), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "busy");
  uint64_t started = hf_now_ms();
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_TRUE(hf_now_ms() - started >= 1000u);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  assert_content(file, second_body, sizeof(second_body) - 1u);
  /* A Retry-After past the budget ends the call without waiting for it. */
  plan(busy_then_alt, COUNTOF(busy_then_alt), HF_CLOSE);
  TEST_ASSERT_EQUAL(HAL_OK, jb_fs_remove(file, false));
  options.timeout_ms = 900u;
  started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - started < 900u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  assert_entries(directory, 0u);
}

static void test_timeouts_bound_the_whole_call(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "timeouts");
  plan(NULL, 0u, HF_STALL);
  url(address, sizeof(address), hf_server_port(router), "ok");
  /* Short connection limits retry until the shared budget ends. */
  options.max_attempts = 100u;
  options.retry_delay_ms = 0u;
  options.connect_timeout_ms = 300u;
  options.timeout_ms = 1500u;
  uint64_t started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  uint64_t elapsed = hf_now_ms() - started;
  TEST_ASSERT_TRUE(elapsed >= 1400u && elapsed < 4000u);
  TEST_ASSERT_TRUE(result.attempts >= 2u);
  /* The budget also bounds a later attempt that stalls in the body: 503,
   * a delay, then a transfer that stops after part of the body. */
  const hf_action_t busy_then_held[] = {{HF_FORWARD, hf_tls_port(alt), 0u},
                                        {HF_HOLD, hf_tls_port(good), HOLD_BYTES}};
  plan(busy_then_held, COUNTOF(busy_then_held), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "slow");
  options.connect_timeout_ms = 10000u;
  options.timeout_ms = 3000u;
  options.retry_delay_ms = 1000u;
  options.max_attempts = 2u;
  started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  elapsed = hf_now_ms() - started;
  TEST_ASSERT_TRUE(elapsed >= 2900u && elapsed < 3700u);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  TEST_ASSERT_TRUE(result.bytes > 0u);
  plan(NULL, 0u, HF_STALL);
  url(address, sizeof(address), hf_server_port(router), "ok");
  /* One connection limit longer than the budget: a single attempt, even
   * without a retry delay. */
  options.connect_timeout_ms = 10000u;
  options.retry_delay_ms = 0u;
  options.timeout_ms = 800u;
  started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  elapsed = hf_now_ms() - started;
  TEST_ASSERT_TRUE(elapsed >= 700u && elapsed < 3000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  assert_entries(directory, 0u);
}

static void test_idle_policy_allows_slow_progress_and_times_out_stalls(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  const jb_download_policy_t policy = {.idle_timeout_ms = 1500u};
  probe_t probe = {.cancel_at_ms = 20000u};
  options.timeout_ms = 0u;
  options.canceled = probe_canceled;
  options.context = &probe;
  /* A busy disk can hold up one attempt longer than the limit, but not each. */
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "idle policy");
  const hf_action_t pace = {HF_PACE, hf_tls_port(good), 40u};
  const hf_action_t paced[] = {pace, pace, pace};
  plan(paced, COUNTOF(paced), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "nolength");
  probe.started_ms = hf_now_ms();
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK,
                            jb_download_file_with_policy(address, file, &options, &policy, &result),
                            result.message);
  TEST_ASSERT_TRUE(hf_now_ms() - probe.started_ms > policy.idle_timeout_ms);
  assert_content(file, large_body, NO_LENGTH_BYTES);
  const hf_action_t held = {HF_HOLD, hf_tls_port(good), HOLD_BYTES};
  plan(&held, 1u, HF_CLOSE);
  options.max_attempts = 1u;
  url(address, sizeof(address), hf_server_port(router), "large");
  probe.started_ms = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT,
                    jb_download_file_with_policy(address, file, &options, &policy, &result));
  TEST_ASSERT_TRUE(result.bytes > 0u && result.bytes < LARGE_BYTES);
  assert_content(file, large_body, NO_LENGTH_BYTES);
  /* The silence of one connection leaves time for another attempt. */
  const hf_action_t forward = {HF_FORWARD, hf_tls_port(good), 0u};
  const hf_action_t held_then_good[] = {held, forward, forward};
  plan(held_then_good, COUNTOF(held_then_good), HF_CLOSE);
  options.max_attempts = 3u;
  probe.cancel_at_ms = 0u;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK,
                            jb_download_file_with_policy(address, file, &options, &policy, &result),
                            result.message);
  TEST_ASSERT_TRUE(result.attempts >= 2u);
  assert_content(file, large_body, LARGE_BYTES);
  wait_for_entries(directory, 1u);
}

/* The callback runs on the calling thread, so it can use up the time of the call. */
static void test_a_slow_progress_callback_publishes_nothing_after_the_limit(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "slow callback");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.progress = probe_progress;
  options.context = &probe;
  options.timeout_ms = 2000u;
  probe.busy_until_ms = hf_now_ms() + 2500u;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  assert_content(file, "previous", 8u);
  assert_entries(directory, 1u);
}

/* The callback can also outlast the comparison with the destination. */
static void test_a_destination_edited_after_the_comparison_is_replaced(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "edited destination");
  write_bytes(file, ok_body, sizeof(ok_body) - 1u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.progress = probe_progress;
  options.context = &probe;
  probe.busy_until_ms = hf_now_ms() + 1500u;
  probe.replaced = file;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_EQUAL_UINT32(1u, probe.calls);
  TEST_ASSERT_TRUE(result.replaced);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
}

static void test_cancellation_removes_the_partial_file(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  options.progress = probe_progress;
  options.canceled = probe_canceled;
  options.context = &probe;
  destination(directory, sizeof(directory), file, sizeof(file), "cancel");
  /* The router holds the transfer after part of the body has arrived. */
  const hf_action_t hold = {HF_HOLD, hf_tls_port(good), HOLD_BYTES};
  plan(&hold, 1u, HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "large");
  probe.cancel_at_bytes = 1u;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(result.bytes > 0u && result.bytes < LARGE_BYTES);
  assert_entries(directory, 0u);
  /* A request canceled before the call starts no attempt. */
  memset(&probe, 0, sizeof(probe));
  probe.cancel = true;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  /* Cancellation reaches a connection that stalls in the TLS handshake, before
   * libcurl would call the progress callback. */
  memset(&probe, 0, sizeof(probe));
  plan(NULL, 0u, HF_STALL);
  url(address, sizeof(address), hf_server_port(router), "ok");
  probe.started_ms = hf_now_ms();
  probe.cancel_at_ms = 300u;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - probe.started_ms < 2000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(0u, probe.calls);
  /* Cancellation also ends a retry delay. */
  memset(&probe, 0, sizeof(probe));
  probe.started_ms = hf_now_ms();
  probe.cancel_at_ms = 2000u;
  options.max_attempts = 3u;
  options.retry_delay_ms = 30000u;
  url(address, sizeof(address), hf_tls_port(good), "unavailable");
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - probe.started_ms < 10000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(503u, result.http_status);
  TEST_ASSERT_EQUAL_STRING("canceled before another attempt", result.message);
  assert_entries(directory, 0u);
}

static void test_size_limits(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "limits");
  options.max_bytes = 1000u;
  options.max_attempts = 3u;
  /* An announced size over the limit fails before the body. */
  url(address, sizeof(address), hf_tls_port(good), "large");
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_INT32(23, result.transfer_error); /* CURLE_WRITE_ERROR from the header check */
  TEST_ASSERT_EQUAL_STRING("the announced body is larger than max_bytes", result.message);
  TEST_ASSERT_EQUAL_UINT64(0u, result.bytes);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* A zero limit refuses an announced byte too, even when the body never
   * arrives: no retry of the interrupted transfer. */
  options.max_bytes = 0u;
  url(address, sizeof(address), hf_tls_port(good), "short-declared");
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_INT32(23, result.transfer_error);
  options.max_bytes = 1000u;
  /* Without Content-Length the file writer enforces it while streaming. */
  url(address, sizeof(address), hf_tls_port(good), "nolength");
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(result.bytes <= 1000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* With max_bytes 0 libcurl has no size limit; the file writer refuses the
   * first byte and its status reaches the caller. */
  options.max_bytes = 0u;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_INT32(23, result.transfer_error); /* CURLE_WRITE_ERROR */
  TEST_ASSERT_EQUAL_UINT64(0u, result.bytes);
  options.max_bytes = NO_LENGTH_BYTES;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_EQUAL_UINT64(NO_LENGTH_BYTES, result.bytes);
  assert_content(file, large_body, NO_LENGTH_BYTES);
  assert_entries(directory, 1u);
}

#ifdef __linux__
#ifdef JB_TEST_WRAPS_THREAD_START
/* The transfer thread cannot start: the status of jb_thread_start is the
 * status of the download, and nothing is left behind. */
static void test_a_refused_transfer_thread_is_reported(void) {
  static const hal_status_t refusals[] = {HAL_ENOMEM, HAL_EAGAIN};
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "thread refused");
  url(address, sizeof(address), hf_tls_port(good), "large");
  for (size_t index = 0; index < COUNTOF(refusals); ++index) {
    set_start_faults(refusals[index], 0u, 0u);
    const hal_status_t status = jb_download_file(address, file, &options, &result);
    set_start_faults(HAL_NONE, 0u, 0u);
    TEST_ASSERT_EQUAL(refusals[index], status);
    TEST_ASSERT_EQUAL_STRING("cannot start a transfer thread", result.message);
    TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
    assert_entries(directory, 0u);
  }
}
#endif

static void test_write_failure_is_final_and_cleaned_up(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "write failure");
  url(address, sizeof(address), hf_tls_port(good), "large");
  set_write_faults(EIO, 0u, 0u, false);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  set_write_faults(0, 0u, 0u, false);
  TEST_ASSERT_EQUAL(HAL_EIO, status);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_STRING("cannot write the destination file", result.message);
  /* The status of the file API reaches the caller unchanged. */
  set_write_faults(EPERM, 0u, 0u, false);
  const hal_status_t denied = jb_download_file(address, file, &options, &result);
  set_write_faults(0, 0u, 0u, false);
  TEST_ASSERT_EQUAL(HAL_EPERM, denied);
  /* Bytes a failed write stored before its error count as stored. */
  set_write_faults(ENOSPC, 7u, 0u, false);
  const hal_status_t full = jb_download_file(address, file, &options, &result);
  set_write_faults(0, 0u, 0u, false);
  TEST_ASSERT_EQUAL(HAL_EIO, full);
  TEST_ASSERT_EQUAL_UINT64(7u, result.bytes);
  assert_entries(directory, 0u);
}

/* Cancels once, while a write is held. That write goes on, and the worker can
 * end before this returns. */
static bool cancel_during_a_write(void *context) {
  (void)context;
  (void)pthread_mutex_lock(&write_lock);
  const bool held = file_write_held;
  if (held)
    hold_file_write = false;
  (void)pthread_mutex_unlock(&write_lock);
  if (held)
    hf_sleep_ms(300u);
  return held;
}

/* The worker stores its last bytes between the request to stop and its end. */
static void test_bytes_stored_while_stopping_are_counted(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "stopped write");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.canceled = cancel_during_a_write;
  (void)pthread_mutex_lock(&write_lock);
  hold_file_write = true;
  (void)pthread_mutex_unlock(&write_lock);
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  assert_entries(directory, 0u);
}

/* A write held by the system does not hold the call: it returns at the
 * cancellation or the deadline, and the worker deletes its file later. */
static void test_blocked_attempt_returns_at_its_limits(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "blocked write");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.canceled = probe_canceled;
  options.context = &probe;
  probe.started_ms = hf_now_ms();
  probe.cancel_at_ms = 300u;
  set_write_faults(0, 0u, 2000u, false);
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - probe.started_ms < 1000u);
  assert_content(file, "previous", 8u);
  wait_for_entries(directory, 1u);
  options.canceled = NULL;
  options.timeout_ms = 800u;
  set_write_faults(0, 0u, 2000u, false);
  const uint64_t started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - started < 1500u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  wait_for_entries(directory, 1u);
  assert_content(file, "previous", 8u);
  /* The refusal of an earlier attempt does not describe the held one. */
  const hf_action_t busy_then_good[] = {{HF_FORWARD, hf_tls_port(alt), 0u},
                                        {HF_FORWARD, hf_tls_port(good), 0u}};
  plan(busy_then_good, COUNTOF(busy_then_good), HF_CLOSE);
  url(address, sizeof(address), hf_server_port(router), "retry");
  options.max_attempts = 2u;
  options.retry_delay_ms = 0u;
  options.timeout_ms = 1500u;
  set_write_faults(0, 0u, 4000u, false);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(0u, result.http_status);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
  TEST_ASSERT_EQUAL_UINT64(0u, result.bytes);
  wait_for_entries(directory, 1u);
  assert_content(file, "previous", 8u);
}

/* A SIGPIPE raised on the transfer's thread never reaches the handler, and
 * the caller keeps its own mask and no pending signal. */
static void test_sigpipe_during_a_transfer_is_consumed(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "sigpipe");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  const sig_atomic_t before = sigpipe_count;
  (void)pthread_mutex_lock(&write_lock);
  const int raised_before = raised_on_write;
  (void)pthread_mutex_unlock(&write_lock);
  set_write_faults(0, 0u, 0u, true);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  set_write_faults(0, 0u, 0u, false);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, result.message);
  (void)pthread_mutex_lock(&write_lock);
  const int raised = raised_on_write - raised_before;
  (void)pthread_mutex_unlock(&write_lock);
  TEST_ASSERT_EQUAL_INT(1, raised);
  TEST_ASSERT_EQUAL_INT((int)before, (int)sigpipe_count);
  sigset_t pending, mask;
  TEST_ASSERT_EQUAL_INT(0, sigpending(&pending));
  TEST_ASSERT_EQUAL_INT(0, sigismember(&pending, SIGPIPE));
  TEST_ASSERT_EQUAL_INT(0, pthread_sigmask(SIG_BLOCK, NULL, &mask));
  TEST_ASSERT_EQUAL_INT(0, sigismember(&mask, SIGPIPE));
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
}

/* A failed publish step is the result, and the previous file stays. */
static void test_publish_failure_keeps_the_previous_destination(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "publish failure");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  set_fsync_faults(false, EIO, 0u);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  set_fsync_faults(false, 0, 0u);
  TEST_ASSERT_EQUAL(HAL_EIO, status);
  TEST_ASSERT_EQUAL_STRING("cannot publish the destination file", result.message);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  TEST_ASSERT_FALSE(result.replaced);
  assert_content(file, "previous", 8u);
  assert_entries(directory, 1u);
}

/* The directory is flushed only after the rename, which is not undone. */
static void test_an_unconfirmed_publication_is_told_apart(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  destination(directory, sizeof(directory), file, sizeof(file), "unconfirmed");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  set_fsync_faults(true, EIO, 0u);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  set_fsync_faults(false, 0, 0u);
  TEST_ASSERT_EQUAL(HAL_EIO, status);
  TEST_ASSERT_TRUE(result.replaced);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_STRING(
      "the destination is replaced, but its directory cannot be flushed to the disk",
      result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
  /* The next call finds the identical file and leaves it alone. */
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_FALSE(result.replaced);
}

static int slow_lookups_running(void) {
  (void)pthread_mutex_lock(&slow_lock);
  const int running = slow_lookups;
  (void)pthread_mutex_unlock(&slow_lock);
  return running;
}

/* A body that is complete in time, on a disk that then takes long to store it. */
static void test_a_slow_flush_counts_against_the_limit(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "slow flush");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.max_attempts = 3u;
  options.timeout_ms = 1000u;
  set_fsync_faults(false, 0, 2500u);
  uint64_t started = hf_now_ms();
  hal_status_t status = jb_download_file(address, file, &options, &result);
  uint64_t elapsed = hf_now_ms() - started;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_ETIMEOUT, status, result.message);
  TEST_ASSERT_TRUE(elapsed >= 1000u && elapsed < 2000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  wait_for_entries(directory, 1u);
  assert_content(file, "previous", 8u);
  /* The flush is a part of the call that can still be canceled. */
  options = defaults();
  options.canceled = probe_canceled;
  options.context = &probe;
  probe.started_ms = started = hf_now_ms();
  probe.cancel_at_ms = 1000u;
  status = jb_download_file(address, file, &options, &result);
  elapsed = hf_now_ms() - started;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_ECANCELED, status, result.message);
  TEST_ASSERT_TRUE(elapsed >= 1000u && elapsed < 2000u);
  wait_for_entries(directory, 1u);
  assert_content(file, "previous", 8u);
  /* It is no silence of the server, and the connection is already over. */
  set_fsync_faults(false, 0, 1500u);
  options = defaults();
  options.connect_timeout_ms = 1000u;
  options.timeout_ms = 0u;
  options.max_attempts = 3u;
  const jb_download_policy_t policy = {.idle_timeout_ms = 1000u};
  status = jb_download_file_with_policy(address, file, &options, &policy, &result);
  set_fsync_faults(false, 0, 0u);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  wait_for_entries(directory, 1u);
}

/* Notes the longest time between two polls of the cancellation. */
typedef struct {
  uint64_t polled_ms;
  uint64_t longest_ms;
  uint64_t cancel_at_ms; /* 0: never */
} poll_watch_t;

static bool watch_polls(void *context) {
  poll_watch_t *watch = context;
  const uint64_t now = hf_now_ms();
  if (now - watch->polled_ms > watch->longest_ms)
    watch->longest_ms = now - watch->polled_ms;
  watch->polled_ms = now;
  return watch->cancel_at_ms != 0u && now >= watch->cancel_at_ms;
}

typedef struct {
  uint64_t elapsed_ms;
  uint64_t longest_ms; /* between two polls, also until the call returned */
  jb_download_result_t result;
} timed_t;

static hal_status_t download_timed(const char *address, const char *file,
                                   jb_download_options_t options, uint64_t cancel_after_ms,
                                   timed_t *timed) {
  const uint64_t started = hf_now_ms();
  poll_watch_t watch = {started, 0u, cancel_after_ms != 0u ? started + cancel_after_ms : 0u};
  options.canceled = watch_polls;
  options.context = &watch;
  const hal_status_t status = jb_download_file(address, file, &options, &timed->result);
  (void)watch_polls(&watch);
  timed->elapsed_ms = hf_now_ms() - started;
  timed->longest_ms = watch.longest_ms;
  return status;
}

/* Workers left behind delete their files after the call. */
static void wait_for_removals(unsigned expected) {
  for (uint32_t waited = 0u; read_locked(&removed_files) < expected && waited < 60000u;
       waited += 10u)
    hf_sleep_ms(10u);
  TEST_ASSERT_EQUAL_UINT(expected, read_locked(&removed_files));
}

/* A file system that takes long to create the file holds the worker, not the
 * call: cancellation is polled on, and the call returns at its limit. A file
 * created right after the limit starts no transfer. */
static void test_a_slow_creation_of_the_file_counts_against_the_limit(void) {
  static const struct {
    unsigned creation_ms;
    int error;
    uint32_t timeout_ms;
    uint64_t cancel_after_ms;
    hal_status_t status;
  } cases[] = {{2000u, 0, 300u, 0u, HAL_ETIMEOUT},
               {2000u, EIO, 300u, 0u, HAL_ETIMEOUT},
               {2000u, 0, 60000u, 300u, HAL_ECANCELED},
               {340u, 0, 300u, 0u, HAL_ETIMEOUT}};
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "slow creation");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  options.max_attempts = 3u;
  const unsigned removed = read_locked(&removed_files);
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    timed_t timed;
    options.timeout_ms = cases[i].timeout_ms;
    set_file_faults(cases[i].creation_ms, cases[i].error, 0u, 0u);
    const hal_status_t status =
        download_timed(address, file, options, cases[i].cancel_after_ms, &timed);
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].status, status, timed.result.message);
    TEST_ASSERT_TRUE(timed.elapsed_ms >= 300u && timed.elapsed_ms < 1300u);
    TEST_ASSERT_TRUE(timed.longest_ms < 1000u);
    TEST_ASSERT_EQUAL_UINT32(0u, timed.result.attempts);
    TEST_ASSERT_EQUAL_INT32(0, timed.result.transfer_error);
  }
  wait_for_removals(removed + 3u);
  assert_entries(directory, 1u);
  assert_content(file, "previous", 8u);
}

/* The limits of a connection do not run yet while the file is created. */
static void test_a_connection_gets_its_whole_limit(void) {
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "creation before connection");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.connect_timeout_ms = 1000u;
  set_file_faults(1500u, 0, 0u, 0u);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, result.message);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
}

/* No server is asked for a file that cannot be stored, and nothing is retried. */
static void test_a_failed_creation_of_the_file_is_final(void) {
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "failed creation");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.max_attempts = 3u;
  set_file_faults(0u, EACCES, 0u, 0u);
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  TEST_ASSERT_EQUAL(HAL_EPERM, status);
  TEST_ASSERT_EQUAL_STRING("cannot create the destination file", result.message);
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
  assert_entries(directory, 0u);
}

/* The last step of an attempt that failed, on a file system that takes long
 * for it. */
static void test_a_slow_cleanup_counts_against_the_limit(void) {
  static const struct {
    unsigned close_ms;
    unsigned removal_ms;
    uint32_t timeout_ms;
    uint64_t cancel_after_ms;
    hal_status_t status;
  } cases[] = {{3000u, 0u, 1000u, 0u, HAL_ETIMEOUT},
               {0u, 3000u, 1000u, 0u, HAL_ETIMEOUT},
               {0u, 3000u, 60000u, 1000u, HAL_ECANCELED}};
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "slow cleanup");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "notfound");
  jb_download_options_t options = defaults();
  options.max_attempts = 3u;
  const unsigned removed = read_locked(&removed_files);
  timed_t timed;
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    options.timeout_ms = cases[i].timeout_ms;
    set_file_faults(0u, 0, cases[i].close_ms, cases[i].removal_ms);
    const hal_status_t status =
        download_timed(address, file, options, cases[i].cancel_after_ms, &timed);
    TEST_ASSERT_EQUAL_MESSAGE(cases[i].status, status, timed.result.message);
    TEST_ASSERT_TRUE(timed.elapsed_ms >= 1000u && timed.elapsed_ms < 2000u);
    TEST_ASSERT_TRUE(timed.longest_ms < 1000u);
    TEST_ASSERT_EQUAL_UINT32(1u, timed.result.attempts);
  }
  wait_for_removals(removed + COUNTOF(cases));
  /* A cleanup within the limit leaves the reason of the failure. */
  options.timeout_ms = 60000u;
  set_file_faults(0u, 0, 0u, 500u);
  TEST_ASSERT_EQUAL(HAL_ENOENT, download_timed(address, file, options, 0u, &timed));
  TEST_ASSERT_TRUE(timed.elapsed_ms >= 500u);
  TEST_ASSERT_EQUAL_UINT32(404u, timed.result.http_status);
  assert_entries(directory, 1u);
  assert_content(file, "previous", 8u);
}

static bool is_set(const bool *flag) {
  (void)pthread_mutex_lock(&write_lock);
  const bool result = *flag;
  (void)pthread_mutex_unlock(&write_lock);
  return result;
}

/* The answer from during the flush reaches the caller after it. */
static bool cancel_after_the_flush(void *context) {
  (void)context;
  const bool answer = is_set(&file_flushed);
  if (!answer && is_set(&file_flush_begun)) {
    while (!is_set(&file_flushed))
      hf_sleep_ms(1u);
    hf_sleep_ms(200u);
  }
  return answer;
}

/* The last look at the limits comes when the file is complete and flushed. Its
 * removal does not hold the call either. */
static void test_a_late_cancellation_does_not_wait_for_the_removal(void) {
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "late cancellation");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.canceled = cancel_after_the_flush;
  const unsigned removed = read_locked(&removed_files);
  set_file_faults(0u, 0, 0u, 3000u);
  set_fsync_faults(false, 0, 200u);
  file_flush_begun = file_flushed = false;
  const uint64_t started = hf_now_ms();
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  const uint64_t elapsed = hf_now_ms() - started;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_ECANCELED, status, result.message);
  TEST_ASSERT_TRUE(elapsed < 2500u);
  TEST_ASSERT_EQUAL_UINT64(sizeof(ok_body) - 1u, result.bytes);
  TEST_ASSERT_FALSE(result.replaced);
  wait_for_removals(removed + 1u);
  assert_entries(directory, 1u);
  assert_content(file, "previous", 8u);
}

/* Once the replacement has begun, the call waits for its end, also past the
 * limit, and tells what happened. */
static void test_a_replacement_is_not_interrupted(void) {
  char directory[4096], file[4096], address[512];
  destination(directory, sizeof(directory), file, sizeof(file), "slow replacement");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  options.timeout_ms = 1500u;
  set_fsync_faults(true, 0, 2000u);
  const uint64_t started = hf_now_ms();
  const hal_status_t status = jb_download_file(address, file, &options, &result);
  const uint64_t elapsed = hf_now_ms() - started;
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, result.message);
  TEST_ASSERT_TRUE(elapsed >= 2000u);
  TEST_ASSERT_TRUE(result.replaced);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
}

#ifdef JB_TEST_WRAPS_THREAD_START
/* The caller can learn late that its worker runs; the limit counts on. */
static void test_a_late_start_publishes_nothing_after_the_limit(void) {
  char directory[4096], file[4096], address[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "late start");
  write_bytes(file, "previous", 8u);
  url(address, sizeof(address), hf_tls_port(good), "ok");
  options.timeout_ms = 300u;
  set_start_faults(HAL_NONE, 1u, 800u);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(address, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.attempts);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
  assert_content(file, "previous", 8u);
  assert_entries(directory, 1u);
  /* The result stays that of the last attempt that began. */
  const hf_action_t truncated = {HF_FORWARD, hf_tls_port(alt), 0u};
  char retried[512];
  plan(&truncated, 1u, HF_CLOSE);
  url(retried, sizeof(retried), hf_server_port(router), "flaky");
  options.timeout_ms = 3000u;
  options.max_attempts = 2u;
  set_start_faults(HAL_NONE, 2u, 3100u);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_download_file(retried, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  TEST_ASSERT_EQUAL_UINT32(200u, result.http_status);
  TEST_ASSERT_EQUAL_INT32(18, result.transfer_error); /* CURLE_PARTIAL_FILE */
  TEST_ASSERT_EQUAL_UINT64(10u, result.bytes);
  assert_content(file, "previous", 8u);
  options.timeout_ms = 20000u;
  set_start_faults(HAL_NONE, 1u, 800u);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
}
#endif

/* A DNS server slower than the limits does not hold the call: libcurl
 * detaches the resolver thread, which ends when the lookup returns. */
static void test_slow_name_resolution_is_bounded(void) {
  char directory[4096], file[4096];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  probe_t probe = {0};
  destination(directory, sizeof(directory), file, sizeof(file), "slow dns");
  options.connect_timeout_ms = 500u;
  options.timeout_ms = 1500u;
  uint64_t started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT,
                    jb_download_file("https://slow.invalid:1/ok", file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - started < 2000u);
  TEST_ASSERT_EQUAL_UINT32(1u, result.attempts);
  /* libcurl itself ended the attempt (CURLE_OPERATION_TIMEDOUT): the worker
   * did not wait for the resolver, so nothing had to be abandoned. */
  TEST_ASSERT_EQUAL_INT32(28, result.transfer_error);
  options.connect_timeout_ms = 10000u;
  options.timeout_ms = 10000u;
  options.canceled = probe_canceled;
  options.context = &probe;
  probe.started_ms = hf_now_ms();
  probe.cancel_at_ms = 300u;
  started = hf_now_ms();
  TEST_ASSERT_EQUAL(HAL_ECANCELED,
                    jb_download_file("https://slow.invalid:1/ok", file, &options, &result));
  TEST_ASSERT_TRUE(hf_now_ms() - started < 2000u);
  /* The stopped worker ended within its grace (CURLE_ABORTED_BY_CALLBACK). */
  TEST_ASSERT_EQUAL_INT32(42, result.transfer_error);
  TEST_ASSERT_TRUE(slow_lookups_running() > 0);
  /* Nor does the cleanup wait for the lookup. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_download_global_init());
  started = hf_now_ms();
  jb_download_global_cleanup();
  TEST_ASSERT_TRUE(hf_now_ms() - started < 1000u);
  TEST_ASSERT_TRUE(slow_lookups_running() > 0);
  for (uint32_t waited = 0; slow_lookups_running() > 0 && waited < 10000u; waited += 50u)
    hf_sleep_ms(50u);
  TEST_ASSERT_EQUAL_INT(0, slow_lookups_running());
  /* The detached threads finish after leaving the wrapper. */
  hf_sleep_ms(200u);
  assert_entries(directory, 0u);
}
#endif

static void set_environment(const char *name, const char *value) {
  TEST_ASSERT_TRUE(hf_set_environment(name, value));
}

static void test_proxy_is_explicit(void) {
  static const char *const variables[] = {"https_proxy", "HTTPS_PROXY", "ALL_PROXY", "all_proxy"};
  char directory[4096], file[4096], address[512], proxy_url[128], expected[128], request[512];
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "proxy");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  (void)snprintf(proxy_url, sizeof(proxy_url), "http://127.0.0.1:%u",
                 (unsigned)hf_server_port(proxy));
  (void)snprintf(expected, sizeof(expected), "CONNECT localhost:%u HTTP/1.1",
                 (unsigned)hf_tls_port(good));
  options.proxy = proxy_url;
  uint32_t before = hf_server_connections(proxy);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_EQUAL_UINT32(before + 1u, hf_server_connections(proxy));
  hf_server_last_request(proxy, request, sizeof(request));
  TEST_ASSERT_EQUAL_STRING(expected, request);
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  /* Proxy variables of the environment are ignored without an explicit proxy,
   * and no_proxy does not bypass an explicit one. */
  for (size_t index = 0; index < COUNTOF(variables); ++index)
    set_environment(variables[index], proxy_url);
  options.proxy = NULL;
  before = hf_server_connections(proxy);
  const hal_status_t direct = jb_download_file(address, file, &options, &result);
  const uint32_t after_direct = hf_server_connections(proxy);
  set_environment("NO_PROXY", "localhost");
  set_environment("no_proxy", "localhost");
  options.proxy = proxy_url;
  const hal_status_t proxied = jb_download_file(address, file, &options, &result);
  const uint32_t after_proxied = hf_server_connections(proxy);
  for (size_t index = 0; index < COUNTOF(variables); ++index)
    set_environment(variables[index], NULL);
  set_environment("NO_PROXY", NULL);
  set_environment("no_proxy", NULL);
  TEST_ASSERT_EQUAL(HAL_OK, direct);
  TEST_ASSERT_EQUAL_UINT32(before, after_direct);
  TEST_ASSERT_EQUAL(HAL_OK, proxied);
  TEST_ASSERT_EQUAL_UINT32(before + 1u, after_proxied);
  /* 407 from the proxy is final and reported as the proxy status. */
  char with_credentials[160];
  (void)snprintf(with_credentials, sizeof(with_credentials), "http://user:pass@127.0.0.1:%u",
                 (unsigned)hf_server_port(proxy));
  hf_proxy_require(proxy, "Basic realm=\"jhbase\"", "Basic dXNlcjpwYXNz");
  options.max_attempts = 3u;
  const hal_status_t refused = jb_download_file(address, file, &options, &result);
  const uint32_t refused_status = result.proxy_status, refused_attempts = result.attempts;
  options.proxy = with_credentials;
  const hal_status_t basic = jb_download_file(address, file, &options, &result);
  /* Only Basic is built in, so a proxy offering only Digest refuses, alike on
   * every platform. */
  hf_proxy_require(proxy, "Digest realm=\"jhbase\", nonce=\"0123456789abcdef\", qop=\"auth\"",
                   "Digest username=\"user\"");
  options.max_attempts = 1u;
  const hal_status_t digest = jb_download_file(address, file, &options, &result);
  const uint32_t digest_status = result.proxy_status;
  hf_proxy_require(proxy, NULL, NULL);
  TEST_ASSERT_EQUAL(HAL_EAUTH, refused);
  TEST_ASSERT_EQUAL_UINT32(407u, refused_status);
  TEST_ASSERT_EQUAL_UINT32(1u, refused_attempts);
  TEST_ASSERT_EQUAL(HAL_OK, basic);
  TEST_ASSERT_EQUAL(HAL_EAUTH, digest);
  TEST_ASSERT_EQUAL_UINT32(407u, digest_status);
  /* A proxy that cannot reach the server answers 502, a transient failure. */
  char closed[512];
  url(closed, sizeof(closed), hf_unused_port(), "ok");
  options.proxy = proxy_url;
  options.max_attempts = 2u;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_download_file(closed, file, &options, &result));
  TEST_ASSERT_EQUAL_UINT32(502u, result.proxy_status);
  TEST_ASSERT_EQUAL_UINT32(2u, result.attempts);
  /* Without a scheme the proxy is HTTP, whatever its host name says. */
  char bare[128];
  (void)snprintf(bare, sizeof(bare), "ftp.localhost:%u", (unsigned)hf_server_port(proxy));
  options.proxy = bare;
  before = hf_server_connections(proxy);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, jb_download_file(address, file, &options, &result),
                            result.message);
  TEST_ASSERT_EQUAL_UINT32(before + 1u, hf_server_connections(proxy));
  assert_entries(directory, 1u);
}

static void test_proxy_environment_respects_bypass_and_redirect(void) {
  char directory[4096], file[4096], address[512], proxy_url[128];
  jb_download_options_t options = defaults();
  const jb_download_policy_t policy = {.use_proxy_environment = true};
  jb_download_result_t result;
  destination(directory, sizeof(directory), file, sizeof(file), "proxy environment");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  (void)snprintf(proxy_url, sizeof(proxy_url), "http://127.0.0.1:%u",
                 (unsigned)hf_server_port(proxy));

  const uint32_t before = hf_server_connections(proxy);
  set_environment("https_proxy", proxy_url);
  const hal_status_t lower =
      jb_download_file_with_policy(address, file, &options, &policy, &result);
  set_environment("https_proxy", NULL);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, lower, result.message);
  TEST_ASSERT_EQUAL_UINT32(before + 1u, hf_server_connections(proxy));

  set_environment("HTTPS_PROXY", proxy_url);
  set_environment("NO_PROXY", "localhost");
  const hal_status_t direct =
      jb_download_file_with_policy(address, file, &options, &policy, &result);
  const uint32_t after_direct = hf_server_connections(proxy);
  set_environment("NO_PROXY", NULL);
  set_environment("no_proxy", "127.0.0.1");
  (void)snprintf(address, sizeof(address), "https://127.0.0.1:%u/redirect-https",
                 (unsigned)hf_tls_port(good));
  const hal_status_t redirected =
      jb_download_file_with_policy(address, file, &options, &policy, &result);
  set_environment("HTTPS_PROXY", NULL);
  set_environment("no_proxy", NULL);
  TEST_ASSERT_EQUAL(HAL_OK, direct);
  TEST_ASSERT_EQUAL_UINT32(before + 1u, after_direct);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, redirected, result.message);
  TEST_ASSERT_EQUAL_UINT32(before + 2u, hf_server_connections(proxy));

  set_environment("https_proxy", "http://test:proxy-test-secret@127.0.0.1:bad");
  url(address, sizeof(address), hf_tls_port(good), "ok");
  const hal_status_t failed =
      jb_download_file_with_policy(address, file, &options, &policy, &result);
  set_environment("https_proxy", NULL);
  TEST_ASSERT_NOT_EQUAL(HAL_OK, failed);
  TEST_ASSERT_NULL(strstr(result.message, "proxy-test-secret"));
  assert_content(file, ok_body, sizeof(ok_body) - 1u);
  assert_entries(directory, 1u);
}

typedef struct {
  char address[512];
  char file[4096];
  hal_status_t status;
} parallel_t;

static void parallel_download(void *context) {
  parallel_t *work = context;
  jb_download_options_t options = defaults();
  jb_download_result_t result;
  work->status = jb_download_file(work->address, work->file, &options, &result);
}

static void test_independent_calls_run_concurrently(void) {
  char directory[4096], unused[4096];
  parallel_t work[2];
  hf_thread_handle_t *threads[COUNTOF(work)];
  destination(directory, sizeof(directory), unused, sizeof(unused), "parallel");
  for (size_t index = 0; index < COUNTOF(work); ++index) {
    char name[32];
    (void)snprintf(name, sizeof(name), "copy %u.bin", (unsigned)index);
    url(work[index].address, sizeof(work[index].address),
        index == 0u ? hf_tls_port(good) : hf_tls_port(alt), "large");
    join(work[index].file, sizeof(work[index].file), directory, name);
    work[index].status = HAL_NONE;
    threads[index] = hf_thread_start(parallel_download, &work[index]);
    TEST_ASSERT_NOT_NULL(threads[index]);
  }
  for (size_t index = 0; index < COUNTOF(work); ++index)
    hf_thread_join(threads[index]);
  for (size_t index = 0; index < COUNTOF(work); ++index) {
    TEST_ASSERT_EQUAL(HAL_OK, work[index].status);
    assert_content(work[index].file, large_body, LARGE_BYTES);
  }
  assert_entries(directory, COUNTOF(work));
}

static void prepare_responses(void) {
  char location[256], plain[4096];
  write_bytes(join(plain, sizeof(plain), www_good, "nohttp"), "no status line\n", 15u);
  write_response(www_good, "ok", "200 OK", "", ok_body, sizeof(ok_body) - 1u,
                 (long)sizeof(ok_body) - 1);
  write_response(www_good, "empty", "200 OK", "", NULL, 0u, 0);
  write_response(www_good, "notfound", "404 Not Found", "", "missing\n", 8u, 8);
  write_response(www_good, "forbidden", "403 Forbidden", "", "denied\n", 7u, 7);
  write_response(www_good, "notmodified", "304 Not Modified", "", NULL, 0u, -1);
  write_response(www_good, "unavailable", "503 Service Unavailable", "", "busy\n", 5u, 5);
  write_response(www_good, "truncated", "200 OK", "", "0123456789", 10u, 1000);
  write_response(www_good, "short-declared", "200 OK", "", NULL, 0u, 1);
  write_response(www_good, "large", "200 OK", "", large_body, LARGE_BYTES, (long)LARGE_BYTES);
  write_response(www_good, "nolength", "200 OK", "", large_body, NO_LENGTH_BYTES, -1);
  (void)snprintf(location, sizeof(location), "Location: https://localhost:%u/ok\n",
                 (unsigned)hf_tls_port(good));
  write_response(www_good, "redirect-https", "302 Found", location, NULL, 0u, 0);
  (void)snprintf(location, sizeof(location), "Location: http://localhost:%u/ok\n",
                 (unsigned)hf_server_port(crl_server));
  write_response(www_good, "redirect-http", "302 Found", location, NULL, 0u, 0);
  write_response(www_good, "loop", "302 Found", "Location: /loop\n", NULL, 0u, 0);
  write_response(www_good, "redirect-nohttp", "302 Found", "Location: /nohttp\n", NULL, 0u, 0);
  (void)snprintf(location, sizeof(location), "Location: \tHTTPS://localhost:%u/nohttp\n",
                 (unsigned)hf_tls_port(good));
  write_response(www_good, "redirect-https-nohttp", "302 Found", location, NULL, 0u, 0);
  write_response(www_good, "redirect-ftp", "302 Found", "Location: ftp://localhost/ok\n", NULL, 0u,
                 0);
  write_response(www_good, "redirect-mailto", "302 Found", "location:mailto:nobody@localhost\n",
                 NULL, 0u, 0);
  write_response(www_good, "redirect-unknown", "302 Found", "Location: other+x://localhost/ok\n",
                 NULL, 0u, 0);
  write_response(www_good, "redirect-half", "302 Found", "Location: http:ok\n", NULL, 0u, 0);
  /* Same names, different behavior: the router chooses the backend. */
  write_response(www_good, "retry", "200 OK", "", second_body, sizeof(second_body) - 1u,
                 (long)sizeof(second_body) - 1);
  write_response(www_alt, "retry", "503 Service Unavailable", "", "busy\n", 5u, 5);
  write_response(www_good, "flaky", "200 OK", "", ok_body, sizeof(ok_body) - 1u,
                 (long)sizeof(ok_body) - 1);
  write_response(www_alt, "flaky", "200 OK", "", "0123456789", 10u, 1000);
  write_response(www_good, "busy", "503 Service Unavailable", "Retry-After: 1\n", "busy\n", 5u, 5);
  write_response(www_alt, "busy", "200 OK", "", second_body, sizeof(second_body) - 1u,
                 (long)sizeof(second_body) - 1);
  write_response(www_alt, "large", "200 OK", "", large_body, LARGE_BYTES, (long)LARGE_BYTES);
  write_response(www_alt, "slow", "503 Service Unavailable", "", "busy\n", 5u, 5);
  write_response(www_good, "slow", "200 OK", "", large_body, LARGE_BYTES, (long)LARGE_BYTES);
}

static bool serve_crl(const char *name) {
  char path[4096], route[64];
  jb_file_data_t data = {0};
  size_t required = 0;
  if (jb_fs_path_join(pki_dir, name, path, sizeof(path), &required) != HAL_OK ||
      jb_file_read(path, 1u << 20, &data) != HAL_OK)
    return false;
  (void)snprintf(route, sizeof(route), "/%s", name);
  const bool served = hf_http_set(crl_server, route, data.data, data.length);
  jb_file_release(&data);
  return served;
}

static hf_tls_t *start_tls(const char *www, const char *certificate, const char *chain) {
  hf_tls_t *tls = hf_tls_start(openssl_tool, www, certificate, "../pki/leaf.key", chain,
                               diagnostics, sizeof(diagnostics));
  if (tls == NULL)
    fprintf(stderr, "openssl s_server with %s did not start:\n%s\n", certificate, diagnostics);
  return tls;
}

/* Copy a PKI file to a path with spaces and non-ASCII characters. */
static bool copy_ca(const char *name, const char *target_name, char *target, size_t capacity) {
  char source[4096], folder[4096];
  jb_file_data_t data = {0};
  size_t required = 0;
  bool changed = false;
  const bool copied =
      jb_fs_path_join(pki_dir, name, source, sizeof(source), &required) == HAL_OK &&
      jb_file_read(source, 1u << 20, &data) == HAL_OK &&
      jb_fs_path_join(test_root, "zaufane CA \xc4\x85\xc4\x99", folder, sizeof(folder),
                      &required) == HAL_OK &&
      jb_fs_path_join(folder, target_name, target, capacity, &required) == HAL_OK &&
      jb_file_write_atomic(target, data.data, data.length, false, &changed) == HAL_OK;
  jb_file_release(&data);
  return copied;
}

static bool start_fixture(void) {
  size_t required = 0;
  if (jb_fs_path_join(test_root, "pki", pki_dir, sizeof(pki_dir), &required) != HAL_OK ||
      jb_fs_path_join(test_root, "www-good", www_good, sizeof(www_good), &required) != HAL_OK ||
      jb_fs_path_join(test_root, "www-alt", www_alt, sizeof(www_alt), &required) != HAL_OK ||
      jb_fs_path_join(test_root, "out", out_dir, sizeof(out_dir), &required) != HAL_OK ||
      jb_fs_mkdir(pki_dir, true) != HAL_OK || jb_fs_mkdir(www_good, true) != HAL_OK ||
      jb_fs_mkdir(www_alt, true) != HAL_OK || jb_fs_mkdir(out_dir, true) != HAL_OK)
    return false;
  crl_server = hf_http_start();
  crl_staller = hf_router_start();
  router = hf_router_start();
  proxy = hf_proxy_start();
  if (crl_server == NULL || crl_staller == NULL || router == NULL || proxy == NULL)
    return false;
  const hf_action_t stall = {HF_STALL, 0u, 0u};
  hf_router_plan(crl_staller, NULL, 0u, stall);
  if (hf_pki_create(openssl_tool, pki_dir, hf_server_port(crl_server), hf_server_port(crl_staller),
                    diagnostics, sizeof(diagnostics)) != HAL_OK) {
    fprintf(stderr, "Cannot create the test PKI with %s:\n%s\n", openssl_tool, diagnostics);
    return false;
  }
  if (!serve_crl("root.crl") || !serve_crl("other.crl") ||
      !copy_ca("root.pem", "g\xc5\x82\xc3\xb3wny CA.pem", ca_file, sizeof(ca_file)) ||
      !copy_ca("other.pem", "obcy CA.pem", other_ca_file, sizeof(other_ca_file)))
    return false;
  good = start_tls(www_good, "../pki/leaf.pem", NULL);
  alt = start_tls(www_alt, "../pki/leaf.pem", NULL);
  wrong = start_tls(www_good, "../pki/wrong.pem", NULL);
  untrusted = start_tls(www_good, "../pki/untrusted.pem", NULL);
  revoked = start_tls(www_good, "../pki/revoked.pem", NULL);
  stalled1 = start_tls(www_good, "../pki/stall1.pem", "../pki/stallca.pem");
  stalled2 = start_tls(www_good, "../pki/stall2.pem", "../pki/stallca.pem");
  return good != NULL && alt != NULL && wrong != NULL && untrusted != NULL && revoked != NULL &&
         stalled1 != NULL && stalled2 != NULL;
}

static void stop_fixture(void) {
  hf_tls_stop(&good);
  hf_tls_stop(&alt);
  hf_tls_stop(&wrong);
  hf_tls_stop(&untrusted);
  hf_tls_stop(&revoked);
  hf_tls_stop(&stalled1);
  hf_tls_stop(&stalled2);
  hf_server_stop(&crl_staller);
  hf_server_stop(&router);
  hf_server_stop(&proxy);
  hf_server_stop(&crl_server);
}

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "Usage: test_download WORK_PREFIX OPENSSL\n");
    return 2;
  }
  openssl_tool = argv[2];
  char cwd[4096], name[4096];
  size_t required = 0;
#ifdef _WIN32
  const unsigned long process = GetCurrentProcessId();
#else
  const unsigned long process = (unsigned long)getpid();
  struct sigaction action;
  memset(&action, 0, sizeof(action));
  action.sa_handler = count_sigpipe;
  (void)sigemptyset(&action.sa_mask);
  (void)sigaction(SIGPIPE, &action, NULL);
#endif
  const int count = snprintf(name, sizeof(name), "%s-%lu", argv[1], process);
  large_body = malloc(LARGE_BYTES);
  if (large_body == NULL || count < 0 || (size_t)count >= sizeof(name) ||
      jb_fs_cwd(cwd, sizeof(cwd), &required) != HAL_OK ||
      jb_fs_path_join(cwd, name, test_root, sizeof(test_root), &required) != HAL_OK ||
      jb_fs_mkdir(test_root, true) != HAL_OK || !hf_init()) {
    fprintf(stderr, "Cannot prepare the download fixture\n");
    return 2;
  }
  /* Printable bytes without CR or ^Z, with a line every 64 characters. */
  for (size_t index = 0; index < LARGE_BYTES; ++index)
    large_body[index] =
        index % 64u == 63u ? '\n' : (char)('a' + (index * 7u + index / 4096u) % 26u);
  const hal_status_t initialized = jb_download_global_init();
  if (initialized != HAL_OK || !start_fixture()) {
    fprintf(stderr, "Cannot start the download fixture (%d)\n", (int)initialized);
    stop_fixture();
    if (initialized == HAL_OK)
      jb_download_global_cleanup();
    return 2;
  }
  prepare_responses();
  UNITY_BEGIN();
  RUN_TEST(test_info_reports_the_linked_library);
  RUN_TEST(test_arguments_and_urls_are_checked_first);
  RUN_TEST(test_trusted_download_publishes_exact_bytes);
#ifdef JB_TEST_INSTALLER
  RUN_TEST(test_installer_verifies_cold_and_warm_cache);
#ifdef __linux__
  RUN_TEST(test_installer_keeps_the_cache_when_the_copy_is_unconfirmed);
#endif
#endif
  RUN_TEST(test_failure_keeps_the_previous_destination);
  RUN_TEST(test_redirects_follow_https_only);
  RUN_TEST(test_verification_failures_are_final);
#ifdef _WIN32
  RUN_TEST(test_schannel_checks_revocation);
  RUN_TEST(test_blocking_revocation_check_is_bounded);
#endif
  RUN_TEST(test_http_errors_are_not_retried);
  RUN_TEST(test_transient_failures_are_retried);
  RUN_TEST(test_retry_after_is_honored_within_the_budget);
  RUN_TEST(test_timeouts_bound_the_whole_call);
  RUN_TEST(test_idle_policy_allows_slow_progress_and_times_out_stalls);
  RUN_TEST(test_a_slow_progress_callback_publishes_nothing_after_the_limit);
  RUN_TEST(test_a_destination_edited_after_the_comparison_is_replaced);
  RUN_TEST(test_cancellation_removes_the_partial_file);
  RUN_TEST(test_size_limits);
#ifdef __linux__
#ifdef JB_TEST_WRAPS_THREAD_START
  RUN_TEST(test_a_refused_transfer_thread_is_reported);
#endif
  RUN_TEST(test_write_failure_is_final_and_cleaned_up);
  RUN_TEST(test_sigpipe_during_a_transfer_is_consumed);
  RUN_TEST(test_publish_failure_keeps_the_previous_destination);
  RUN_TEST(test_an_unconfirmed_publication_is_told_apart);
  RUN_TEST(test_a_slow_flush_counts_against_the_limit);
  RUN_TEST(test_a_slow_creation_of_the_file_counts_against_the_limit);
  RUN_TEST(test_a_connection_gets_its_whole_limit);
  RUN_TEST(test_a_failed_creation_of_the_file_is_final);
  RUN_TEST(test_a_slow_cleanup_counts_against_the_limit);
  RUN_TEST(test_a_late_cancellation_does_not_wait_for_the_removal);
  RUN_TEST(test_a_replacement_is_not_interrupted);
#ifdef JB_TEST_WRAPS_THREAD_START
  RUN_TEST(test_a_late_start_publishes_nothing_after_the_limit);
#endif
  RUN_TEST(test_bytes_stored_while_stopping_are_counted);
  RUN_TEST(test_blocked_attempt_returns_at_its_limits);
  RUN_TEST(test_slow_name_resolution_is_bounded);
#endif
  RUN_TEST(test_proxy_is_explicit);
  RUN_TEST(test_proxy_environment_respects_bypass_and_redirect);
  RUN_TEST(test_independent_calls_run_concurrently);
  int failures = UNITY_END();
  stop_fixture();
  jb_download_global_cleanup();
  hf_shutdown();
  free(large_body);
#ifdef __linux__
  if (sigpipe_count != 0) {
    fprintf(stderr, "SIGPIPE reached the process %d times\n", (int)sigpipe_count);
    ++failures;
  }
#endif
  if (failures == 0 && jb_fs_remove(test_root, true) != HAL_OK)
    return 3;
  return failures == 0 ? 0 : 1;
}

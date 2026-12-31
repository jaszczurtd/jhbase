#include "jb/http_files.h"
#include "memory_transport.h"
#include "unity.h"
#include <jb/array.h>
#include <stdio.h>
#include <string.h>

#define RESPONSE_BODY 200u
#define MOUNTS 2u
#define LONGEST_PATH 40u
#define MAX_READ 16u
#define HTML "<h1>hello</h1>"

typedef struct {
  char path[LONGEST_PATH + 1u];
  char data[RESPONSE_BODY + 1u];
  size_t length;
  uint32_t mtime;
} stored_file_t;

static memory_network_t network;
static jb_http_server_t server;
static const jb_http_server_config_t server_config = {.transport = &memory_transport,
                                                      .transport_context = &network,
                                                      .max_routes = 9u,
                                                      .max_route_path = LONGEST_PATH,
                                                      .max_clients = 1u,
                                                      .max_request = 1000u,
                                                      .max_request_headers = 8u,
                                                      .max_response_headers = 4u,
                                                      .max_response_head = 300u,
                                                      .max_response_body = RESPONSE_BODY};
static _Alignas(void *) unsigned char server_memory[JB_HTTP_SERVER_MEMORY_SIZE(
    9u, LONGEST_PATH, 1u, 1000u, 8u, 300u, RESPONSE_BODY)];
static jb_http_files_t files;
static const jb_http_files_config_t config = {&server, MOUNTS, LONGEST_PATH, MAX_READ};
static _Alignas(void *) unsigned char memory[JB_HTTP_FILES_MEMORY_SIZE(MOUNTS, LONGEST_PATH)];

static stored_file_t storage[4];
static size_t stored_files;
static jb_http_file_info_t extra_info;
static size_t read_excess;
static hal_status_t read_status, write_status, authorize_status;
static size_t reads_before_failure;
static unsigned authorize_calls;
static jb_http_file_upload_t last_upload;
static int callback_user;

static stored_file_t *find_file(const char *path) {
  for (size_t i = 0u; i < stored_files; ++i) {
    if (strcmp(storage[i].path, path) == 0)
      return &storage[i];
  }
  return NULL;
}

static stored_file_t *add_file(const char *path, const char *data, size_t length) {
  stored_file_t *file = find_file(path);
  if (file == NULL) {
    TEST_ASSERT_LESS_THAN(COUNTOF(storage), stored_files);
    file = &storage[stored_files++];
  }
  TEST_ASSERT_LESS_THAN(sizeof(file->path), strlen(path));
  TEST_ASSERT_LESS_OR_EQUAL(sizeof(file->data), length);
  memcpy(file->path, path, strlen(path) + 1u);
  if (length != 0u)
    memcpy(file->data, data, length);
  file->length = length;
  file->mtime = 1234u;
  return file;
}

static hal_status_t describe(const char *path, jb_http_file_info_t *out_info, void *user) {
  TEST_ASSERT_EQUAL_PTR(&callback_user, user);
  TEST_ASSERT_FALSE(out_info->exists);
  const stored_file_t *file = find_file(path);
  *out_info = extra_info;
  if (file == NULL)
    return strstr(path, "error") != NULL ? HAL_EIO : HAL_OK;
  out_info->exists = true;
  out_info->mtime = file->mtime;
  if (out_info->size == 0u)
    out_info->size = file->length;
  return HAL_OK;
}

static hal_status_t read_part(const char *path, size_t offset, void *buffer, size_t capacity,
                              size_t *out_length, void *user) {
  TEST_ASSERT_EQUAL_PTR(&callback_user, user);
  TEST_ASSERT_LESS_OR_EQUAL(MAX_READ, capacity);
  TEST_ASSERT_GREATER_THAN(0u, capacity);
  TEST_ASSERT_EQUAL_size_t(0u, *out_length);
  const stored_file_t *file = find_file(path);
  TEST_ASSERT_NOT_NULL(file);
  if (read_status != HAL_OK && reads_before_failure-- == 0u)
    return read_status;
  TEST_ASSERT_LESS_OR_EQUAL(file->length, offset);
  size_t length = file->length - offset;
  if (length > capacity)
    length = capacity;
  memcpy(buffer, file->data + offset, length);
  *out_length = length + read_excess;
  return HAL_OK;
}

static hal_status_t store(const char *path, size_t offset, const void *data, size_t length,
                          bool final, void *user) {
  TEST_ASSERT_EQUAL_PTR(&callback_user, user);
  TEST_ASSERT_EQUAL_size_t(0u, offset);
  TEST_ASSERT_TRUE(final);
  TEST_ASSERT_NOT_NULL(data);
  if (write_status == HAL_OK)
    add_file(path, (const char *)data, length);
  return write_status;
}

static hal_status_t authorize(const jb_http_request_t *request, jb_http_file_upload_t upload,
                              void *user) {
  TEST_ASSERT_EQUAL_PTR(&callback_user, user);
  TEST_ASSERT_NOT_NULL(request);
  ++authorize_calls;
  last_upload = upload;
  return authorize_status;
}

static jb_http_mount_config_t mount_config(void) {
  const jb_http_mount_config_t mount = {.url_prefix = "/fs/",
                                        .fs_root = "/www",
                                        .enable_upload = true,
                                        .stat = describe,
                                        .read = read_part,
                                        .write = store,
                                        .authorize_upload = authorize,
                                        .user = &callback_user};
  return mount;
}

static void mount_directory(void) {
  const jb_http_mount_config_t mount = mount_config();
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
}

static void start_service(const jb_http_server_config_t *limits) {
  memory_network_reset(&network);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_init(&server, limits, server_memory, sizeof(server_memory)));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_init(&files, &config, memory, sizeof(memory)));
}

void setUp(void) {
  start_service(&server_config);
  memset(storage, 0, sizeof(storage));
  memset(&extra_info, 0, sizeof(extra_info));
  stored_files = 0u;
  read_excess = 0u;
  read_status = write_status = authorize_status = HAL_OK;
  authorize_calls = 0u;
  add_file("/www/index.html", HTML, sizeof(HTML) - 1u);
}

void tearDown(void) { jb_http_server_close_clients(&server); }

static const char *exchange_bytes(const char *request, size_t length) {
  memory_network_reset(&network);
  const memory_connection_t *client = memory_connect(&network, request, length);
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  return client->sent;
}

static const char *exchange(const char *request) {
  return exchange_bytes(request, strlen(request));
}

static void expect_error(const char *answer, const char *status, const char *text) {
  static const char type[] = "\r\nContent-Type: text/plain\r\n";
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 ", answer, 9u);
  TEST_ASSERT_EQUAL_STRING_LEN(status, answer + 9, strlen(status));
  TEST_ASSERT_EQUAL_STRING_LEN(type, answer + 9 + strlen(status), sizeof(type) - 1u);
  const char *body = strstr(answer, "\r\n\r\n");
  TEST_ASSERT_NOT_NULL(body);
  TEST_ASSERT_EQUAL_STRING(text, body + 4);
}

static const char *get(const char *path) {
  char request[128];
  TEST_ASSERT_LESS_THAN(sizeof(request) - 20u, strlen(path));
  (void)snprintf(request, sizeof(request), "GET %s HTTP/1.1\r\n\r\n", path);
  return exchange(request);
}

static void expect_body(const char *answer, const char *body) {
  const char *found = strstr(answer, "\r\n\r\n");
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 200 OK\r\n", answer, 17u);
  TEST_ASSERT_NOT_NULL(found);
  TEST_ASSERT_EQUAL_STRING(body, found + 4);
}

static void test_get_serves_the_file(void) {
  mount_directory();
  static const char answer[] = "HTTP/1.1 200 OK\r\nContent-Type: text/html; charset=utf-8\r\n"
                               "Content-Length: 14\r\nETag: W/\"e801ef1b-0000000e\"\r\n"
                               "Cache-Control: no-cache\r\nConnection: close\r\n\r\n" HTML;
  static const char *const paths[] = {
      "/fs/index.html", "/fs", "/fs/", "/fs//", "/fs/%69ndex.html", "/fs/%2Findex.html", "/fs/%2f"};
  for (size_t i = 0u; i < COUNTOF(paths); ++i)
    TEST_ASSERT_EQUAL_STRING(answer, get(paths[i]));
  const char *head = exchange("HEAD /fs/ HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_size_t(sizeof(answer) - sizeof(HTML), strlen(head));
  TEST_ASSERT_EQUAL_MEMORY(answer, head, strlen(head));
}

static void test_matching_etag_gets_304(void) {
  mount_directory();
  const jb_http_file_info_t info = {.exists = true, .size = sizeof(HTML) - 1u, .mtime = 1234u};
  char etag[JB_HTTP_FILES_ETAG_BYTES];
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_make_etag("/www/index.html", &info, etag, sizeof(etag)));
  TEST_ASSERT_EQUAL_STRING("W/\"e801ef1b-0000000e\"", etag);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 304 Not Modified\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 0\r\nETag: W/\"e801ef1b-0000000e\"\r\n"
                           "Connection: close\r\n\r\n",
                           exchange("GET /fs/ HTTP/1.1\r\nIf-None-Match: "
                                    "W/\"e801ef1b-0000000e\"\r\n\r\n"));
  expect_body(exchange("GET /fs/ HTTP/1.1\r\nIf-None-Match: other\r\n\r\n"), HTML);
}

static void test_etag_describes_path_size_and_time(void) {
  jb_http_file_info_t info = {0};
  char etag[JB_HTTP_FILES_ETAG_BYTES + 2u];
  memset(etag, 'x', sizeof(etag));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_files_make_etag("", &info, etag, 21u));
  TEST_ASSERT_EACH_EQUAL_CHAR('x', etag, sizeof(etag));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_make_etag("", &info, etag, 22u));
  TEST_ASSERT_EQUAL_STRING("W/\"050c5d1f-00000000\"", etag);
  info.size = SIZE_MAX;
  info.mtime = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_make_etag("/a", &info, etag, JB_HTTP_FILES_ETAG_BYTES));
  TEST_ASSERT_EQUAL_size_t(13u + 2u * sizeof(size_t), strlen(etag));
  TEST_ASSERT_EQUAL_STRING("ffffffff\"", etag + strlen(etag) - 9u);
  TEST_ASSERT_EQUAL_CHAR('x', etag[JB_HTTP_FILES_ETAG_BYTES]);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_make_etag(NULL, &info, etag, sizeof(etag)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_make_etag("/a", NULL, etag, sizeof(etag)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_make_etag("/a", &info, NULL, sizeof(etag)));
}

static void test_callback_may_choose_type_and_etag(void) {
  mount_directory();
  extra_info.content_type = "text/x-unit";
  extra_info.etag = "\"mine\"";
  TEST_ASSERT_EQUAL_STRING(
      "HTTP/1.1 200 OK\r\nContent-Type: text/x-unit\r\nContent-Length: 14\r\n"
      "ETag: \"mine\"\r\nCache-Control: no-cache\r\nConnection: close\r\n\r\n" HTML,
      get("/fs/"));
  extra_info.etag = "a\r\nX-Injected: 1";
  TEST_ASSERT_NULL(strstr(get("/fs/"), "X-Injected"));
  extra_info.content_type = "a\r\nX-Injected: 1";
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 500 ", get("/fs/"), 13u);
}

static void test_missing_files_and_directories_get_404(void) {
  static const char missing[] = "404 Not Found";
  mount_directory();
  expect_error(get("/fs/none"), missing, "Not Found\n");
  expect_error(get("/fs/error"), missing, "Not Found\n");
  expect_error(get("/fsx/index.html"), missing, "Not Found\n");
  extra_info.is_dir = true;
  expect_error(get("/fs/index.html"), missing, "Not Found\n");
}

static void test_bad_and_unsafe_paths_are_refused(void) {
  mount_directory();
  add_file("/www/a b.txt", "x", 1u);
  static const char *const refused[] = {
      "/fs/../secret", "/fs/%2e%2E/secret", "/fs/a/./b", "/fs/a/..", "/fs/%2F..", "/fs/a%5Cb",
      "/fs/a\\b", "/fs/a%00b", "/fs/%4", "/fs/%", "/fs/%4g", "/fs/%g4", "/fs/%4/",
      /* 41 decoded characters exceed the path limit before the root is added. */
      "/fs/aaaaaaaaaabbbbbbbbbbccccccccccddddddddddx",
      /* The index name does not fit behind the directory. */
      "/fs/aaaaaaaaaabbbbbbbbbbccccccccccd/"};
  for (size_t i = 0u; i < COUNTOF(refused); ++i)
    expect_error(get(refused[i]), "400 Bad Request", "Bad Request\n");
  /* These paths fit only without the root "/www/". */
  static const char *const too_deep[] = {"/fs/aaaaaaaaaabbbbbbbbbbccccccccccdddddd",
                                         "/fs/aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd",
                                         "/fs/aaaaaaaaaabbbbbbbbbbccccccccc/"};
  for (size_t i = 0u; i < COUNTOF(too_deep); ++i)
    expect_error(get(too_deep[i]), "403 Forbidden", "Forbidden\n");
  expect_error(get("/fs/aaaaaaaaaabbbbbbbbbbccccccccccddddd"), "404 Not Found", "Not Found\n");
  expect_body(get("/fs/a+b.txt"), "x");
  expect_body(get("/fs/a%20b.txt"), "x");
  add_file("/www/j\tb", "tab", 3u);
  expect_body(get("/fs/%6a%09b"), "tab");
}

static void test_dots_inside_names_are_allowed(void) {
  mount_directory();
  add_file("/www/..a/.b/c..", "x", 1u);
  expect_body(get("/fs/..a/.b/c.."), "x");
}

static void expect_mapping(const char *root, const char *index, const char *url, const char *path) {
  start_service(&server_config);
  stored_files = 0u;
  add_file(path, "mapped", 6u);
  jb_http_mount_config_t mount = mount_config();
  mount.fs_root = root;
  mount.index_name = index;
  mount.url_prefix = "/";
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  expect_body(get(url), "mapped");
}

static void test_root_and_index_name(void) {
  expect_mapping(NULL, NULL, "/", "/index.html");
  expect_mapping("", NULL, "/a", "/a");
  expect_mapping("/", "main.txt", "/d/", "/d/main.txt");
  expect_mapping("data", NULL, "/a", "data/a");
  expect_mapping("/data/", NULL, "/a", "/data/a");
  start_service(&server_config);
  jb_http_mount_config_t mount = mount_config();
  mount.index_name = "../secret";
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  expect_error(get("/fs/"), "403 Forbidden", "Forbidden\n");
}

static void test_file_size_limit_is_exact(void) {
  static char data[RESPONSE_BODY + 1u];
  memset(data, 'd', sizeof(data));
  mount_directory();
  stored_file_t *file = add_file("/www/big", data, RESPONSE_BODY);
  const char *answer = get("/fs/big");
  TEST_ASSERT_NOT_NULL(strstr(answer, "\r\nContent-Length: 200\r\n"));
  TEST_ASSERT_EQUAL_MEMORY(data, strstr(answer, "\r\n\r\n") + 4, RESPONSE_BODY);
  /* The file grew after stat: one byte more than the response holds. */
  static const char large[] = "413 Payload Too Large";
  file->length = RESPONSE_BODY + 1u;
  extra_info.size = RESPONSE_BODY;
  expect_error(get("/fs/big"), large, "Payload Too Large\n");
  extra_info.size = 0u;
  expect_error(get("/fs/big"), large, "Payload Too Large\n");
  add_file("/www/empty", NULL, 0u);
  expect_body(get("/fs/empty"), "");
}

static void test_failed_read_gets_500_without_file_bytes(void) {
  static const char failed[] = "500 Internal Server Error";
  static char data[MAX_READ + 4u];
  memset(data, 'd', sizeof(data));
  mount_directory();
  add_file("/www/f", data, sizeof(data));
  read_status = HAL_EIO;
  reads_before_failure = 1u;
  expect_error(get("/fs/f"), failed, "Read failed\n");
  read_status = HAL_OK;
  read_excess = MAX_READ;
  expect_error(get("/fs/f"), failed, "Read failed\n");
}

static void test_raw_upload_stores_the_body(void) {
  mount_directory();
  static const char request[] = "PUT /fs/raw.bin HTTP/1.1\r\nContent-Length: 5\r\n\r\na\0\r\nb";
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 201 Created\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 9\r\nConnection: close\r\n\r\nUploaded\n",
                           exchange_bytes(request, sizeof(request) - 1u));
  const stored_file_t *file = find_file("/www/raw.bin");
  TEST_ASSERT_NOT_NULL(file);
  TEST_ASSERT_EQUAL_size_t(5u, file->length);
  TEST_ASSERT_EQUAL_MEMORY("a\0\r\nb", file->data, 5u);
  TEST_ASSERT_EQUAL_UINT(1u, authorize_calls);
  TEST_ASSERT_EQUAL(JB_HTTP_FILE_UPLOAD_RAW, last_upload);
  expect_error(exchange("PUT /fs/../x HTTP/1.1\r\n\r\n"), "400 Bad Request", "Bad Request\n");
  write_status = HAL_EIO;
  expect_error(exchange("PUT /fs/x HTTP/1.1\r\n\r\n"), "500 Internal Server Error",
               "Upload write failed\n");
}

static const char *post_form(const char *content_type, const char *body, size_t length) {
  static char request[1001];
  const size_t head =
      (size_t)snprintf(request, sizeof(request),
                       "POST /upload HTTP/1.1\r\nContent-Type: %s\r\nContent-Length: %03u\r\n\r\n",
                       content_type, (unsigned)length);
  TEST_ASSERT_LESS_OR_EQUAL(sizeof(request), head + length);
  memcpy(request + head, body, length);
  return exchange_bytes(request, head + length);
}

#define FORM_TYPE "multipart/form-data; boundary=AaB03x"
#define BOUNDARY "--AaB03x"
#define NAMED_PART(value)                                                                          \
  BOUNDARY "\r\nContent-Disposition: form-data; name=\"file\"; filename=" value "\r\n\r\n"
#define FILE_PART(name) NAMED_PART("\"" name "\"")
#define PATH_PART(path)                                                                            \
  BOUNDARY "\r\nContent-Disposition: form-data; name=\"path\"\r\n\r\n" path "\r\n"
#define POST(body) post_form(FORM_TYPE, body, sizeof(body) - 1u)

static void expect_stored(const char *answer, const char *path, const char *data, size_t length) {
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 201 Created\r\n", answer, 22u);
  const stored_file_t *file = find_file(path);
  TEST_ASSERT_NOT_NULL_MESSAGE(file, path);
  TEST_ASSERT_EQUAL_size_t(length, file->length);
  if (length != 0u)
    TEST_ASSERT_EQUAL_MEMORY(data, file->data, length);
}

#define LONG_ETAG "\"0123456789012345678901234567890123456789\""

/* The statuses that a service with these limits gives to the same requests. */
static void expect_statuses(const jb_http_server_config_t *limits) {
  static const struct {
    const char *request;
    const char *status;
  } cases[] = {
      {"PUT /fs/new HTTP/1.1\r\nContent-Length: 3\r\n\r\nabc", "201 Created"},
      {"GET /fs/none HTTP/1.1\r\n\r\n", "404 Not Found"},
      {"HEAD /fs/none HTTP/1.1\r\n\r\n", "404 Not Found"},
      {"GET /fs/a%00b HTTP/1.1\r\n\r\n", "400 Bad Request"},
      {"GET /fs/aaaaaaaaaabbbbbbbbbbccccccccccdddddd HTTP/1.1\r\n\r\n", "403 Forbidden"},
      {"GET /fs/large.html HTTP/1.1\r\n\r\n", "413 Payload Too Large"},
      {"GET /fs/new.html HTTP/1.1\r\nIf-None-Match: " LONG_ETAG "\r\n\r\n", "304 Not Modified"},
      {"GET /fs/large.html HTTP/1.1\r\nIf-None-Match: " LONG_ETAG "\r\n\r\n", "304 Not Modified"},
      {"GET /fs/new.html HTTP/1.1\r\n\r\n", "200 OK"}};
  start_service(limits);
  mount_directory();
  stored_files = 0u;
  add_file("/www/new.html", "abc", 3u);
  add_file("/www/large.html", "12345678901234567890", 20u);
  extra_info.etag = LONG_ETAG;
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    const char *answer = exchange(cases[i].request);
    TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 ", answer, 9u);
    TEST_ASSERT_EQUAL_STRING_LEN(cases[i].status, answer + 9, strlen(cases[i].status));
    TEST_ASSERT_LESS_OR_EQUAL(limits->max_response_head + limits->max_response_body,
                              strlen(answer));
  }
  TEST_ASSERT_EQUAL_STRING_LEN("abc", find_file("/www/new")->data, 3u);
  /* The file has grown after stat, when the headers are already set. */
  extra_info.size = 1u;
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 413 ", get("/fs/large.html"), 13u);
  extra_info.size = 0u;
}

/* A text or an optional header without room costs only itself. */
static void test_small_limits_do_not_change_the_status(void) {
  static jb_http_server_config_t limits;
  limits = server_config;
  for (size_t body = 3u; body < 20u; ++body) {
    limits.max_response_body = body;
    expect_statuses(&limits);
  }
  limits.max_response_body = 8u;
  for (size_t head = JB_HTTP_SERVER_MIN_RESPONSE_HEAD; head <= server_config.max_response_head;
       ++head) {
    limits.max_response_head = head;
    expect_statuses(&limits);
  }
  /* A type without room is needed only for a file that is sent. */
  static char type[300];
  memset(type, 't', sizeof(type) - 1u);
  extra_info.content_type = type;
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 413 ", get("/fs/large.html"), 13u);
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 500 ", get("/fs/new.html"), 13u);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 201 Created\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 0\r\nConnection: close\r\n\r\n",
                           exchange("PUT /fs/new HTTP/1.1\r\nContent-Length: 1\r\n\r\na"));
}

static void test_form_upload_stores_files_below_the_path_field(void) {
  mount_directory();
  const char *answer =
      POST(PATH_PART("logs") FILE_PART("new.txt") "hello upload\r\n" BOUNDARY "--\r\n");
  expect_stored(answer, "/www/logs/new.txt", "hello upload", 12u);
  TEST_ASSERT_EQUAL_UINT(1u, authorize_calls);
  TEST_ASSERT_EQUAL(JB_HTTP_FILE_UPLOAD_MULTIPART, last_upload);
  answer = POST(FILE_PART("C:\\dir/a.txt") "1\r\n" PATH_PART("/d%2fe/")
                    FILE_PART("b.txt") "\r\n" BOUNDARY "--");
  expect_stored(answer, "/www/d/e/b.txt", "", 0u);
  expect_stored(answer, "/www/a.txt", "1", 1u);
}

/* Lines that only look like a boundary belong to the file. */
static void test_form_data_may_contain_dashes(void) {
  mount_directory();
  static const char data[] = "-- \r\n--\r\n--AaB03\r\n\r\n-\r\n";
  expect_stored(POST("a preamble\r\n" FILE_PART("a") "-- \r\n--\r\n--AaB03\r\n\r\n-\r\n"
                                                     "\r\n" BOUNDARY "--ignored"),
                "/www/a", data, sizeof(data) - 1u);
}

static void test_form_header_variants(void) {
  mount_directory();
  static const char body[] = "--q b\r\ncontent-type: x\r\nCONTENT-DISPOSITION : form-data;"
                             "x=\"filename=no;\" ;FileName=v name=file\r\n"
                             "Content-Disposition: form-data; filename=no\r\n\r\n1\r\n--q b--";
  expect_stored(post_form("multipart/form-data; charset=\"a;b\"; boundary=\"q b\"; x=1", body,
                          sizeof(body) - 1u),
                "/www/v", "1", 1u);
}

static void test_broken_forms_are_refused(void) {
  mount_directory();
  static const char bad[] = "400 Bad Request";
  static const char body[] = FILE_PART("a") "1\r\n" BOUNDARY "--";
  static const char *const types[] = {
      "multipart/form-data", "multipart/form-data; boundary=", "multipart/form-data; boundary=\"\"",
      "multipart/form-data; boundary=\"AaB03x", "multipart/form-data; x=\"a; boundary=AaB03x"};
  for (size_t i = 0u; i < COUNTOF(types); ++i)
    expect_error(post_form(types[i], body, sizeof(body) - 1u), bad, "Missing multipart boundary\n");
  expect_error(exchange("POST /upload HTTP/1.1\r\n\r\n"), bad, "Missing multipart boundary\n");
  static const char no_file[] = "No file part\n";
  expect_error(POST(""), bad, no_file);
  expect_error(POST("--AaB03"), bad, no_file);
  expect_error(POST("--AaB03y\r\nX: y\r\n\r\n1\r\n--AaB03y--"), bad, no_file);
  expect_error(POST("++AaB03x\r\nX: y\r\n\r\n1\r\n"), bad, no_file);
  expect_error(POST(BOUNDARY "\r\nno colon\r\n\r\n1\r\n" BOUNDARY "--"), bad, no_file);
  expect_error(POST(BOUNDARY "--"), bad, no_file);
  expect_error(POST(FILE_PART("") "1\r\n" BOUNDARY "--"), bad, no_file);
  expect_error(POST(NAMED_PART("a\"b\"") "1\r\n" BOUNDARY "--"), bad, no_file);
  expect_error(POST(NAMED_PART("\"a") "1\r\n" BOUNDARY "--"), bad, no_file);
  expect_error(POST(BOUNDARY "\r\nX: y\r\n\r\n1\r\n" BOUNDARY "--"), bad, no_file);
  expect_error(POST(BOUNDARY), bad, "Malformed multipart body\n");
  expect_error(POST(BOUNDARY "x\r\n"), bad, "Malformed multipart body\n");
  expect_error(POST(BOUNDARY "\r\nX: y\r\n"), bad, "Malformed multipart headers\n");
  expect_error(POST(FILE_PART("a") "1\r\n--AaB03"), bad, "Missing multipart terminator\n");
  /* Headers without an empty line do not go on in the next part, and an empty
   * line does not belong to a boundary as well. */
  static const char unfinished[] = "Malformed multipart headers\n";
  expect_error(POST(BOUNDARY "\r\nX: y\r\n" FILE_PART("a") "1\r\n" BOUNDARY "--"), bad, unfinished);
  expect_error(POST(BOUNDARY "\r\n" FILE_PART("a") "1\r\n" BOUNDARY "--"), bad, unfinished);
  expect_error(POST(BOUNDARY "\r\nX: y\r\n\r\n" FILE_PART("a") "1\r\n" BOUNDARY "--"), bad,
               unfinished);
  expect_error(POST(BOUNDARY "\r\n\r\nX: y\r\n\r\n1\r\n" BOUNDARY "--"), bad, no_file);
  TEST_ASSERT_EQUAL_size_t(1u, stored_files);
  /* The boundary completes the file, but the form does not end. */
  expect_error(POST(FILE_PART("a") "1\r\n" BOUNDARY), bad, "Malformed multipart body\n");
  TEST_ASSERT_NOT_NULL(find_file("/www/a"));
}

static void test_form_paths_stay_below_the_root(void) {
  mount_directory();
  static const char *const names[] = {"..", ".", "dir/", "dir\\",
                                      "aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd"};
  static const char status[] = "500 Internal Server Error";
  static const char failed[] = "Upload write failed\n";
  for (size_t i = 0u; i < COUNTOF(names); ++i) {
    char body[256];
    (void)snprintf(body, sizeof(body), NAMED_PART("\"%s\"") "1\r\n" BOUNDARY "--", names[i]);
    expect_error(post_form(FORM_TYPE, body, strlen(body)), status, failed);
  }
  expect_error(POST(FILE_PART("a\0b") "1\r\n" BOUNDARY "--"), status, failed);
  expect_error(POST(PATH_PART("a/%2e%2e/..") FILE_PART("x") "1\r\n" BOUNDARY "--"), status, failed);
  expect_error(POST(PATH_PART("a%") FILE_PART("x") "1\r\n" BOUNDARY "--"), status, failed);
  expect_error(POST(PATH_PART("aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd")
                        FILE_PART("x") "1\r\n" BOUNDARY "--"),
               status, failed);
  expect_error(POST(PATH_PART("aaaaaaaaaabbbbbbbbbbccccccccccddddddddddx") BOUNDARY "--"),
               "413 Payload Too Large", "Upload path too long\n");
  write_status = HAL_EIO;
  expect_error(POST(FILE_PART("a") "1\r\n" BOUNDARY "--"), status, failed);
  TEST_ASSERT_EQUAL_size_t(1u, stored_files);
}

static void test_denied_upload_is_not_parsed(void) {
  mount_directory();
  authorize_status = HAL_EAUTH;
  expect_error(exchange("PUT /fs/x HTTP/1.1\r\n\r\n"), "403 Forbidden", "Forbidden\n");
  expect_error(POST("malformed"), "403 Forbidden", "Forbidden\n");
  TEST_ASSERT_EQUAL_UINT(2u, authorize_calls);
  TEST_ASSERT_EQUAL_size_t(1u, stored_files);
}

static void test_mounts_are_separate_and_limited(void) {
  mount_directory();
  jb_http_mount_config_t mount = mount_config();
  mount.url_prefix = "/ro";
  mount.fs_root = "/rom";
  mount.enable_upload = false;
  mount.authorize_upload = NULL;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  add_file("/rom/a.css", "rom", 3u);
  expect_body(get("/ro/a.css"), "rom");
  expect_body(get("/fs/"), HTML);
  expect_error(exchange("PUT /ro/x HTTP/1.1\r\n\r\n"), "404 Not Found", "Not Found\n");
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_http_files_mount(&files, &mount));
}

/* The prefix of the next mount starts the old paths, and its uploads have their
 * own path. */
static void test_clear_removes_the_routes(void) {
  static const char missing[] = "404 Not Found";
  static const char text[] = "Not Found\n";
  jb_http_mount_config_t mount = mount_config();
  mount.url_prefix = "/f";
  mount.upload_path = "/new";
  /* The table has room for the routes of two mounts, so clear frees them. */
  for (int round = 0; round < 3; ++round) {
    mount_directory();
    expect_body(get("/fs/"), HTML);
    jb_http_files_clear(&files);
    expect_error(get("/fs/"), missing, text);
    TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
    expect_body(get("/f/"), HTML);
    expect_error(get("/fs/"), missing, text);
    expect_error(exchange("PUT /fs/x HTTP/1.1\r\n\r\n"), missing, text);
    expect_error(POST(FILE_PART("a") "1\r\n" BOUNDARY "--"), missing, text);
    mount_directory();
    expect_body(get("/fs/"), HTML);
    jb_http_files_clear(&files);
    expect_error(get("/f/"), missing, text);
    expect_error(get("/fs/"), missing, text);
  }
  TEST_ASSERT_EQUAL_size_t(1u, stored_files);
  /* The server no longer uses the memory of the service. */
  memset(memory, 0xa5, sizeof(memory));
  expect_error(get("/fs/"), missing, text);
  expect_error(get("/f/"), missing, text);
  jb_http_files_clear(NULL);
}

static void test_mount_without_uploads(void) {
  jb_http_mount_config_t mount = mount_config();
  mount.enable_upload = false;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  expect_error(POST(FILE_PART("a") "1\r\n" BOUNDARY "--"), "404 Not Found", "Not Found\n");
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 200 OK\r\n", exchange("HEAD /fs/ HTTP/1.1\r\n\r\n"), 17u);
  /* Shorter texts in the slot of the previous mount. */
  jb_http_files_clear(&files);
  mount.url_prefix = "/f";
  mount.fs_root = "/w";
  mount.index_name = "i";
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  add_file("/w/i", "short", 5u);
  expect_body(get("/f/"), "short");
}

static hal_status_t ignore(const jb_http_request_t *request, jb_http_response_t *response,
                           void *user) {
  (void)request;
  (void)response;
  (void)user;
  return HAL_OK;
}

static void test_failed_mount_frees_its_slot(void) {
  char path[] = "/0";
  for (; path[1] < '7'; ++path[1])
    TEST_ASSERT_EQUAL(HAL_OK,
                      jb_http_server_route(&server, JB_HTTP_METHOD_DELETE, path, ignore, NULL));
  /* Two of the four routes fit, and the failure takes them back. */
  const jb_http_mount_config_t mount = mount_config();
  for (size_t i = 0u; i <= MOUNTS; ++i)
    TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_http_files_mount(&files, &mount));
  expect_error(get("/fs/"), "404 Not Found", "Not Found\n");
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/8", ignore, NULL));
  jb_http_server_clear_routes(&server);
  mount_directory();
  expect_body(get("/fs/"), HTML);
}

static void test_mount_configuration_is_checked(void) {
  static const char long_path[] = "/aaaaaaaaaabbbbbbbbbbccccccccccdddddddddd";
  TEST_ASSERT_EQUAL_size_t(LONGEST_PATH + 1u, sizeof(long_path) - 1u);
  jb_http_mount_config_t mounts[9];
  for (size_t i = 0u; i < COUNTOF(mounts); ++i)
    mounts[i] = mount_config();
  mounts[0].url_prefix = NULL;
  mounts[1].url_prefix = "fs";
  mounts[2].url_prefix = long_path;
  mounts[3].stat = NULL;
  mounts[4].read = NULL;
  mounts[5].write = NULL;
  mounts[6].authorize_upload = NULL;
  mounts[7].upload_path = "upload";
  mounts[8].upload_path = long_path;
  for (size_t i = 0u; i < COUNTOF(mounts); ++i)
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_mount(&files, &mounts[i]));
  jb_http_mount_config_t mount = mount_config();
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_mount(&files, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_mount(NULL, &mount));
  mount.fs_root = long_path;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_files_mount(&files, &mount));
  mount = mount_config();
  mount.index_name = long_path;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_files_mount(&files, &mount));
  mount.index_name = long_path + 1;
  mount.fs_root = long_path + 1;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  mount = mount_config();
  static const char longest_prefix[] = "/aaaaaaaaaabbbbbbbbbbccccccccccddddddddd";
  TEST_ASSERT_EQUAL_size_t(LONGEST_PATH, sizeof(longest_prefix) - 1u);
  mount.url_prefix = longest_prefix;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_mount(&files, &mount));
  expect_body(get(longest_prefix), HTML);
}

static void test_service_configuration_is_checked(void) {
  size_t needed = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_files_memory_size(&config, &needed));
  TEST_ASSERT_EQUAL_size_t(sizeof(memory), needed);
  /* The last buffer ends with the block. */
  TEST_ASSERT_EQUAL_PTR(memory + sizeof(memory), files.path + LONGEST_PATH + 1u);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_memory_size(&config, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_memory_size(NULL, &needed));
  TEST_ASSERT_EQUAL_size_t(0u, needed);
  jb_http_files_config_t invalid[4] = {config, config, config, config};
  invalid[0].server = NULL;
  invalid[1].max_mounts = 0u;
  invalid[2].max_path = 0u;
  invalid[3].max_read = 0u;
  for (size_t i = 0u; i < COUNTOF(invalid); ++i)
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_memory_size(&invalid[i], &needed));
  jb_http_files_config_t huge[4] = {config, config, config, config};
  huge[0].max_mounts = SIZE_MAX / 8u;
  huge[1].max_path = SIZE_MAX;
  huge[2].max_path = SIZE_MAX / 2u;
  huge[3].max_mounts = 1u;
  huge[3].max_path = SIZE_MAX / 4u;
  for (size_t i = 0u; i < COUNTOF(huge); ++i)
    TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_files_memory_size(&huge[i], &needed));
  jb_http_files_t unused;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_init(NULL, &config, memory, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_init(&unused, &config, NULL, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_init(&unused, &config, memory + 1, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_http_files_init(&unused, &config, memory, sizeof(memory) - 1u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_files_init(&unused, &invalid[0], memory, sizeof(memory)));
}

static void test_content_types(void) {
  static const char other[] = "application/octet-stream";
  static const char *const cases[][2] = {{"x.html", "text/html; charset=utf-8"},
                                         {"x.HTM", "text/html; charset=utf-8"},
                                         {"x.css", "text/css; charset=utf-8"},
                                         {"x.js", "application/javascript"},
                                         {"x.json", "application/json"},
                                         {"x.txt", "text/plain; charset=utf-8"},
                                         {"x.log", "text/plain; charset=utf-8"},
                                         {"x.png", "image/png"},
                                         {"x.jpg", "image/jpeg"},
                                         {"x.jpeg", "image/jpeg"},
                                         {"x.svg", "image/svg+xml"},
                                         {"x.ico", "image/x-icon"},
                                         {"x.wasm", "application/wasm"},
                                         {"/a.b/x.tar.js", "application/javascript"}};
  static const char *const unknown[] = {"/a.js/x", "x.jso", "x.jsonx", "x.", "js", "", NULL};
  for (size_t i = 0u; i < COUNTOF(cases); ++i)
    TEST_ASSERT_EQUAL_STRING(cases[i][1], jb_http_files_content_type_for_path(cases[i][0]));
  for (size_t i = 0u; i < COUNTOF(unknown); ++i)
    TEST_ASSERT_EQUAL_STRING(other, jb_http_files_content_type_for_path(unknown[i]));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_get_serves_the_file);
  RUN_TEST(test_matching_etag_gets_304);
  RUN_TEST(test_etag_describes_path_size_and_time);
  RUN_TEST(test_callback_may_choose_type_and_etag);
  RUN_TEST(test_missing_files_and_directories_get_404);
  RUN_TEST(test_bad_and_unsafe_paths_are_refused);
  RUN_TEST(test_dots_inside_names_are_allowed);
  RUN_TEST(test_root_and_index_name);
  RUN_TEST(test_file_size_limit_is_exact);
  RUN_TEST(test_failed_read_gets_500_without_file_bytes);
  RUN_TEST(test_raw_upload_stores_the_body);
  RUN_TEST(test_small_limits_do_not_change_the_status);
  RUN_TEST(test_form_upload_stores_files_below_the_path_field);
  RUN_TEST(test_form_data_may_contain_dashes);
  RUN_TEST(test_form_header_variants);
  RUN_TEST(test_broken_forms_are_refused);
  RUN_TEST(test_form_paths_stay_below_the_root);
  RUN_TEST(test_denied_upload_is_not_parsed);
  RUN_TEST(test_mounts_are_separate_and_limited);
  RUN_TEST(test_clear_removes_the_routes);
  RUN_TEST(test_mount_without_uploads);
  RUN_TEST(test_failed_mount_frees_its_slot);
  RUN_TEST(test_mount_configuration_is_checked);
  RUN_TEST(test_service_configuration_is_checked);
  RUN_TEST(test_content_types);
  return UNITY_END();
}

#include "fuzz_http.h"
#include "jb/http_files.h"
#include <stdio.h>

#define ROUTES 4u
#define LONGEST_PATH 40u
#define REQUEST 4400u
#define HEADERS 8u
#define HEAD 300u
#define BODY 200u
#define READ 32u
#define DELIMITER "\r\n--AaB03x"

static memory_network_t network;
static jb_http_server_t server;
static jb_http_files_t files;
static bool authorized;
static size_t raw_length, stored, refused;

static void check_path(const char *path) {
  require(strncmp(path, "/www/", 5u) == 0 && strlen(path) <= LONGEST_PATH);
  require(strchr(path, '\\') == NULL);
  for (const char *slash = strchr(path, '/'); slash != NULL; slash = strchr(slash + 1, '/')) {
    const size_t length = strcspn(slash + 1, "/");
    require(length != 1u || slash[1] != '.');
    require(length != 2u || slash[1] != '.' || slash[2] != '.');
  }
}

static size_t file_size(const char *path) { return strlen(path) * 7u % (BODY + 8u); }

static hal_status_t describe(const char *path, jb_http_file_info_t *out_info, void *user) {
  (void)user;
  check_path(path);
  out_info->exists = strchr(path, '!') == NULL;
  out_info->size = file_size(path);
  return HAL_OK;
}

static hal_status_t read_part(const char *path, size_t offset, void *buffer, size_t capacity,
                              size_t *out_length, void *user) {
  (void)user;
  check_path(path);
  require(offset <= file_size(path) && capacity != 0u && capacity <= READ);
  const size_t rest = file_size(path) - offset;
  *out_length = rest < capacity ? rest : capacity;
  memset(buffer, '\r', *out_length);
  return strchr(path, '#') == NULL ? HAL_OK : HAL_EIO;
}

static hal_status_t authorize(const jb_http_request_t *request, jb_http_file_upload_t upload,
                              void *user) {
  (void)user;
  authorized = true;
  raw_length = upload == JB_HTTP_FILE_UPLOAD_RAW ? request->body_len : SIZE_MAX;
  return HAL_OK;
}

static hal_status_t store(const char *path, size_t offset, const void *data, size_t length,
                          bool final, void *user) {
  (void)user;
  check_path(path);
  require(authorized && offset == 0u && final);
  const size_t delimiter_length = sizeof(DELIMITER) - 1u;
  const char *bytes = (const char *)data;
  if (raw_length != SIZE_MAX) {
    require(length == raw_length);
  } else {
    /* A form file lies between the empty line and the next delimiter. */
    require(memcmp(bytes - 4, "\r\n\r\n", 4u) == 0);
    for (size_t i = 0u; i <= length; ++i)
      require((memcmp(bytes + i, DELIMITER, delimiter_length) == 0) == (i == length));
  }
  if (strchr(path, '#') != NULL) {
    ++refused;
    return HAL_EIO;
  }
  ++stored;
  return HAL_OK;
}

static void start_service(void) {
  static const jb_http_server_config_t server_config = {.transport = &memory_transport,
                                                        .transport_context = &network,
                                                        .max_routes = ROUTES,
                                                        .max_route_path = LONGEST_PATH,
                                                        .max_clients = 1u,
                                                        .max_request = REQUEST,
                                                        .max_request_headers = HEADERS,
                                                        .max_response_headers = HEADERS,
                                                        .max_response_head = HEAD,
                                                        .max_response_body = BODY,
                                                        .request_timeout_ms = FUZZ_HTTP_TIMEOUT_MS};
  static _Alignas(void *) unsigned char server_memory[JB_HTTP_SERVER_MEMORY_SIZE(
      ROUTES, LONGEST_PATH, 1u, REQUEST, HEADERS, HEAD, BODY)];
  static const jb_http_files_config_t config = {&server, 1u, LONGEST_PATH, READ};
  static _Alignas(void *) unsigned char memory[JB_HTTP_FILES_MEMORY_SIZE(1u, LONGEST_PATH)];
  static const jb_http_mount_config_t mount = {.url_prefix = "/f",
                                               .fs_root = "/www",
                                               .enable_upload = true,
                                               .stat = describe,
                                               .read = read_part,
                                               .write = store,
                                               .authorize_upload = authorize};
  require(jb_http_server_init(&server, &server_config, server_memory, sizeof(server_memory)) ==
          HAL_OK);
  require(jb_http_files_init(&files, &config, memory, sizeof(memory)) == HAL_OK);
  require(jb_http_files_mount(&files, &mount) == HAL_OK);
}

/* Input starting with a dash is the body of a form, any other input a request. */
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static uint8_t request[REQUEST + 1u];
  if (size != 0u && data[0] == '-') {
    const int head = snprintf((char *)request, sizeof(request),
                              "POST /upload HTTP/1.1\r\nContent-Length: %zu\r\n"
                              "Content-Type: multipart/form-data; boundary=AaB03x\r\n\r\n",
                              size);
    require(head > 0 && (size_t)head < sizeof(request));
    if (size > REQUEST - (size_t)head)
      return 0;
    memcpy(request + head, data, size);
    data = request;
    size += (size_t)head;
  }
  start_service();
  authorized = false;
  stored = refused = 0u;
  (void)fuzz_http_request(&server, &network, data, size);
  const char *answer = network.connections[0].sent;
  if (strncmp(answer, "HTTP/1.1 201 ", 13u) == 0)
    require(stored != 0u && refused == 0u);
  if (refused != 0u)
    require(strncmp(answer, "HTTP/1.1 500 ", 13u) == 0);
  return 0;
}

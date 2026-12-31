#include "fuzz_http.h"
#include <jb/array.h>

#define ROUTES 6u
#define ROUTE_PATH 8u
#define REQUEST 1000u
#define HEADERS 8u
#define HEAD 300u
#define BODY 400u

static memory_network_t network;
static jb_http_server_t server;
static bool answered;
static size_t added_headers;

/* Send back as much of the request as the answer takes. */
static hal_status_t echo(const jb_http_request_t *request, jb_http_response_t *response,
                         void *user) {
  (void)user;
  require(request->method != JB_HTTP_METHOD_UNKNOWN && request->path[0] == '/');
  require(strchr(request->path, '?') == NULL && request->body[request->body_len] == '\0');
  require(request->header_count <= HEADERS);
  jb_http_header_t accepted[HEADERS];
  jb_http_request_t sent = {.headers = accepted};
  for (size_t i = 0u; i < request->header_count; ++i) {
    const jb_http_header_t *header = &request->headers[i];
    require(jb_http_request_get_header(request, header->name) != NULL);
    if (jb_http_response_set_header(response, header->name, header->value) == HAL_OK &&
        jb_http_request_get_header(&sent, header->name) == NULL)
      accepted[sent.header_count++] = *header;
  }
  added_headers = sent.header_count;
  static char type[REQUEST + 1u];
  strcpy(type, request->query);
  (void)jb_http_response_set_content_type(response, type);
  (void)jb_http_response_write_str(response, request->path);
  const hal_status_t status = jb_http_response_write(response, request->body, request->body_len);
  answered = status == HAL_OK;
  return status;
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const jb_http_server_config_t config = {.transport = &memory_transport,
                                                 .transport_context = &network,
                                                 .max_routes = ROUTES,
                                                 .max_route_path = ROUTE_PATH,
                                                 .max_clients = 1u,
                                                 .max_request = REQUEST,
                                                 .max_request_headers = HEADERS,
                                                 .max_response_headers = HEADERS,
                                                 .max_response_head = HEAD,
                                                 .max_response_body = BODY,
                                                 .first_byte_timeout_ms = FUZZ_HTTP_TIMEOUT_MS,
                                                 .request_timeout_ms = FUZZ_HTTP_TIMEOUT_MS,
                                                 .idle_timeout_ms = FUZZ_HTTP_TIMEOUT_MS,
                                                 .response_timeout_ms = FUZZ_HTTP_TIMEOUT_MS};
  static _Alignas(void *) unsigned char
      memory[JB_HTTP_SERVER_MEMORY_SIZE(ROUTES, ROUTE_PATH, 1u, REQUEST, HEADERS, HEAD, BODY)];
  static const struct {
    jb_http_method_t method;
    const char *path;
  } routes[ROUTES] = {{JB_HTTP_METHOD_GET, "/"},    {JB_HTTP_METHOD_HEAD, "/"},
                      {JB_HTTP_METHOD_POST, "/a"},  {JB_HTTP_METHOD_PUT, "/a/b/"},
                      {JB_HTTP_METHOD_DELETE, "/"}, {JB_HTTP_METHOD_OPTIONS, "/"}};
  require(jb_http_server_init(&server, &config, memory, sizeof(memory)) == HAL_OK);
  for (size_t i = 0u; i < COUNTOF(routes); ++i)
    require(jb_http_server_route_prefix(&server, routes[i].method, routes[i].path, echo, NULL) ==
            HAL_OK);
  answered = false;
  const size_t lines = fuzz_http_request(&server, &network, data, size);
  /* Status, Content-Type, Content-Length and Connection come from the server. */
  require(!answered || lines == added_headers + 4u);
  return 0;
}

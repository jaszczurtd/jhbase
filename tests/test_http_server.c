#include "jb/http_server.h"
#include "memory_transport.h"
#include "unity.h"
#include <jb/array.h>
#include <stdio.h>
#include <string.h>

#define ROUTES 8u
#define ROUTE_PATH 127u
#define CLIENTS 2u
#define REQUEST 510u
#define REQUEST_HEADERS 12u
#define RESPONSE_HEADERS 3u
#define RESPONSE_HEAD 511u
#define RESPONSE_BODY 1023u
#define FIRST_BYTE_MS 4000u
#define REQUEST_MS 15000u
#define IDLE_MS 5000u
#define RESPONSE_MS 16000u

#define GET_HELLO "GET /hello HTTP/1.1\r\nHost: unit\r\n\r\n"
#define HELLO_ANSWER                                                                               \
  "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 6\r\n"                           \
  "Connection: close\r\n\r\nhello\n"

static memory_network_t network;
static jb_http_server_t server;
static const jb_http_server_config_t config = {.transport = &memory_transport,
                                               .transport_context = &network,
                                               .max_routes = ROUTES,
                                               .max_route_path = ROUTE_PATH,
                                               .max_clients = CLIENTS,
                                               .max_request = REQUEST,
                                               .max_request_headers = REQUEST_HEADERS,
                                               .max_response_headers = RESPONSE_HEADERS,
                                               .max_response_head = RESPONSE_HEAD,
                                               .max_response_body = RESPONSE_BODY,
                                               .first_byte_timeout_ms = FIRST_BYTE_MS,
                                               .request_timeout_ms = REQUEST_MS,
                                               .idle_timeout_ms = IDLE_MS,
                                               .response_timeout_ms = RESPONSE_MS};
static _Alignas(void *) unsigned char memory[JB_HTTP_SERVER_MEMORY_SIZE(
    ROUTES, ROUTE_PATH, CLIENTS, REQUEST, REQUEST_HEADERS, RESPONSE_HEAD, RESPONSE_BODY)];

static unsigned handler_calls;
static jb_http_request_t seen;
static char seen_path[ROUTE_PATH + 1u], seen_query[64], seen_body[REQUEST + 1u];
static char seen_headers[2u * REQUEST];

void setUp(void) {
  memory_network_reset(&network);
  memset(&server, 0xff, sizeof(server));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_init(&server, &config, memory, sizeof(memory)));
  handler_calls = 0u;
}

void tearDown(void) {
  jb_http_server_close_clients(&server);
  for (size_t i = 0u; i < network.used; ++i)
    TEST_ASSERT_FALSE(network.connections[i].open);
}

static hal_status_t hello(const jb_http_request_t *request, jb_http_response_t *response,
                          void *user) {
  (void)request;
  (void)user;
  ++handler_calls;
  return jb_http_response_write_str(response, "hello\n");
}

static void append(char *out, size_t capacity, const char *text) {
  const size_t used = strlen(out);
  TEST_ASSERT_LESS_THAN(capacity, used + strlen(text));
  memcpy(out + used, text, strlen(text) + 1u);
}

static hal_status_t record(const jb_http_request_t *request, jb_http_response_t *response,
                           void *user) {
  (void)response;
  (void)user;
  ++handler_calls;
  seen = *request;
  seen_path[0] = seen_query[0] = seen_headers[0] = '\0';
  append(seen_path, sizeof(seen_path), request->path);
  append(seen_query, sizeof(seen_query), request->query);
  TEST_ASSERT_LESS_THAN(sizeof(seen_body), request->body_len);
  memcpy(seen_body, request->body, request->body_len + 1u);
  TEST_ASSERT_EQUAL_CHAR('\0', seen_body[request->body_len]);
  for (size_t i = 0u; i < request->header_count; ++i) {
    append(seen_headers, sizeof(seen_headers), request->headers[i].name);
    append(seen_headers, sizeof(seen_headers), "=");
    append(seen_headers, sizeof(seen_headers), request->headers[i].value);
    append(seen_headers, sizeof(seen_headers), ";");
  }
  return HAL_OK;
}

static void route(jb_http_method_t method, const char *path, jb_http_handler_t handler) {
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, method, path, handler, NULL));
}

static memory_connection_t *connect_client(const char *text) {
  return memory_connect(&network, text, strlen(text));
}

static memory_connection_t *exchange(const char *request) {
  memory_connection_t *client = connect_client(request);
  jb_http_server_poll(&server);
  return client;
}

static void expect_answer(const char *request, const char *start) {
  const memory_connection_t *client = exchange(request);
  TEST_ASSERT_EQUAL_STRING_LEN(start, client->sent, strlen(start));
  TEST_ASSERT_FALSE(client->open);
}

static void test_get_route_sends_the_exact_answer(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  const memory_connection_t *client = exchange(GET_HELLO);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, client->sent);
  TEST_ASSERT_FALSE(client->open);
}

static hal_status_t accept_post(const jb_http_request_t *request, jb_http_response_t *response,
                                void *user) {
  TEST_ASSERT_EQUAL_STRING("application/json", jb_http_request_get_header(request, "content-type"));
  TEST_ASSERT_EQUAL_STRING("yes", jb_http_request_get_header(request, "X-UNIT"));
  TEST_ASSERT_NULL(jb_http_request_get_header(request, "X-Uni"));
  TEST_ASSERT_NULL(jb_http_request_get_header(request, "X-Unit2"));
  TEST_ASSERT_EQUAL_PTR(&handler_calls, user);
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_status(response, 201u, "Created"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_content_type(response, "application/json"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "X-Reply", "accepted"));
  TEST_ASSERT_EQUAL(HAL_OK, record(request, response, NULL));
  return jb_http_response_write_str(response, "{\"ok\":true}");
}

static void test_post_route_exposes_the_request(void) {
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_POST, "/api", accept_post,
                                                 &handler_calls));
  const memory_connection_t *client =
      exchange("POST /api?mode=test HTTP/1.1\r\nHost: unit\r\nContent-Type: application/json\r\n"
               "X-Unit: yes\r\nx-unit: no\r\nContent-Length: 7\r\n\r\npayload");
  TEST_ASSERT_EQUAL(JB_HTTP_METHOD_POST, seen.method);
  TEST_ASSERT_EQUAL_STRING("/api", seen_path);
  TEST_ASSERT_EQUAL_STRING("mode=test", seen_query);
  TEST_ASSERT_EQUAL_STRING("payload", seen_body);
  TEST_ASSERT_EQUAL_size_t(7u, seen.body_len);
  TEST_ASSERT_EQUAL_MEMORY(&client->remote, &seen.remote, sizeof(seen.remote));
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 201 Created\r\nContent-Type: application/json\r\n"
                           "Content-Length: 11\r\nX-Reply: accepted\r\nConnection: close\r\n\r\n"
                           "{\"ok\":true}",
                           client->sent);
}

static void test_body_is_binary_and_may_arrive_in_pieces(void) {
  static const char request[] = "PUT /b HTTP/1.1\r\nContent-Length: 5\r\n\r\na\0\r\nbEXTRA";
  route(JB_HTTP_METHOD_PUT, "/b", record);
  memory_connection_t *client = connect_client("");
  for (size_t i = 0u; i < sizeof(request) - 1u - strlen("EXTRA"); ++i) {
    jb_http_server_poll(&server);
    TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
    memory_client_sends(client, request + i, 1u);
  }
  memory_client_sends(client, "EXTRA", 5u);
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
  TEST_ASSERT_EQUAL_size_t(5u, seen.body_len);
  TEST_ASSERT_EQUAL_MEMORY("a\0\r\nb", seen_body, 6u);
}

static void test_request_headers_are_trimmed_and_limited(void) {
  route(JB_HTTP_METHOD_GET, "/h", record);
  exchange("GET /h HTTP/1.1\r\nA: \t one two\t \r\nEmpty:\r\nLast:1:2\r\n\r\n");
  TEST_ASSERT_EQUAL_STRING("A=one two;Empty=;Last=1:2;", seen_headers);
  exchange("GET /h HTTP/1.1\r\n1:a\r\n2:b\r\n3:c\r\n4:d\r\n5:e\r\n6:f\r\n7:g\r\n8:h\r\n9:i\r\n"
           "10:j\r\n11:k\r\n12:l\r\n13:m\r\n\r\n");
  TEST_ASSERT_EQUAL_STRING("1=a;2=b;3=c;4=d;5=e;6=f;7=g;8=h;9=i;10=j;11=k;12=l;", seen_headers);
  exchange("GET /h HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_UINT(3u, handler_calls);
  TEST_ASSERT_EQUAL_size_t(0u, seen.header_count);
}

static void test_body_may_have_any_line_breaks(void) {
  route(JB_HTTP_METHOD_POST, "/h", record);
  exchange("POST /h HTTP/1.1\r\nContent-Length: 2\r\n\r\n\n\r");
  TEST_ASSERT_EQUAL_STRING("\n\r", seen_body);
  TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
}

static void test_methods_without_a_body_in_the_answer(void) {
  route(JB_HTTP_METHOD_HEAD, "/hello", hello);
  const memory_connection_t *client = exchange("HEAD /hello HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 6\r\n"
                           "Connection: close\r\n\r\n",
                           client->sent);
  client = exchange("HEAD /missing HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 10\r\nConnection: close\r\n\r\n",
                           client->sent);
}

/* An answer of the server itself, with or without its text. */
static void expect_error(const memory_connection_t *client, const char *status, const char *text,
                         bool with_body) {
  char expected[160];
  (void)snprintf(expected, sizeof(expected),
                 "HTTP/1.1 %s\r\nContent-Type: text/plain\r\nContent-Length: %u\r\n"
                 "Connection: close\r\n\r\n%s",
                 status, (unsigned)strlen(text), with_body ? text : "");
  TEST_ASSERT_EQUAL_STRING(expected, client->sent);
  TEST_ASSERT_FALSE(client->open);
}

/* Errors found before the request is parsed, too. */
static void test_errors_for_head_have_no_body(void) {
  static const char bad[] = "400 Bad Request", large[] = "413 Payload Too Large";
  static const struct {
    const char *request;
    const char *status;
    const char *text;
    bool with_body;
  } cases[] = {
      {"HEAD * HTTP/1.1\r\n\r\n", bad, "Bad Request\n", false},
      {"HEAD\r\n\r\n", bad, "Bad Request\n", false},
      {"HEAD / HTTP/1.1\r\nno colon\r\n\r\n", bad, "Bad Request\n", false},
      {"HEAD\r\nno colon\r\n\r\n", bad, "Bad Request\n", false},
      {"HEADER / HTTP/1.1\r\n\r\n", bad, "Bad Request\n", true},
      {"HEA / HTTP/1.1\r\n\r\n", bad, "Bad Request\n", true},
      {"HEAD / HTTP/1.1\r\nContent-Length: 999\r\n\r\n", large, "Payload Too Large\n", false},
      {"GET /HEAD HTTP/1.1\r\nContent-Length: 999\r\n\r\n", large, "Payload Too Large\n", true}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    memory_network_reset(&network);
    expect_error(exchange(cases[i].request), cases[i].status, cases[i].text, cases[i].with_body);
  }

  memory_network_reset(&network);
  static char request[REQUEST + 1u] = "HEAD /";
  memset(request + 6, 'x', REQUEST - 6u);
  expect_error(exchange(request), large, "Payload Too Large\n", false);
  static const char *const unfinished[] = {"HEAD", "HEAD /hello", "HEA"};
  for (size_t i = 0u; i < COUNTOF(unfinished); ++i) {
    const memory_connection_t *client = exchange(unfinished[i]);
    network.now_ms += IDLE_MS;
    jb_http_server_poll(&server);
    expect_error(client, "408 Request Timeout", "Request Timeout\n", i == 2u);
  }
}

static void test_unknown_route_gets_404(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  static const char answer[] = "HTTP/1.1 404 Not Found\r\nContent-Type: text/plain\r\n"
                               "Content-Length: 10\r\nConnection: close\r\n\r\nNot Found\n";
  static const char *const requests[] = {
      "GET /missing HTTP/1.1\r\n\r\n", "POST /hello HTTP/1.1\r\n\r\n",
      "GET /hello/ HTTP/1.1\r\n\r\n", "GET /hell HTTP/1.1\r\n\r\n", "GET /Hello HTTP/1.1\r\n\r\n"};
  for (size_t i = 0u; i < COUNTOF(requests); ++i)
    TEST_ASSERT_EQUAL_STRING(answer, exchange(requests[i])->sent);
  TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
}

static void test_every_method_has_a_name_and_a_route(void) {
  static const char *const names[] = {"GET", "HEAD", "POST", "PUT", "DELETE", "OPTIONS"};
  for (size_t i = 0u; i < COUNTOF(names); ++i) {
    const jb_http_method_t method = (jb_http_method_t)(i + 1u);
    char request[64] = "";
    append(request, sizeof(request), names[i]);
    append(request, sizeof(request), " /m HTTP/1.0\r\n\r\n");
    TEST_ASSERT_EQUAL_STRING(names[i], jb_http_method_to_string(method));
    route(method, "/m", record);
    exchange(request);
    TEST_ASSERT_EQUAL_UINT(i + 1u, handler_calls);
    TEST_ASSERT_EQUAL(method, seen.method);
  }
  TEST_ASSERT_EQUAL_STRING("UNKNOWN", jb_http_method_to_string(JB_HTTP_METHOD_UNKNOWN));
  TEST_ASSERT_EQUAL_STRING("UNKNOWN", jb_http_method_to_string((jb_http_method_t)7));
}

static void test_malformed_requests_get_400(void) {
  static const char *const requests[] = {
      "\r\n\r\n",
      "GET\r\n\r\n",
      "GET /\r\n\r\n",
      "GET / FTP/1.1\r\n\r\n",
      "GET /\r\nHost: HTTP/1.1\r\n\r\n",
      "GET  HTTP/1.1\r\n\r\n",
      "GET * HTTP/1.1\r\n\r\n",
      "BREW / HTTP/1.1\r\n\r\n",
      "get / HTTP/1.1\r\n\r\n",
      "GET / HTTP/1.1\r\nno colon\r\n\r\n",
      "GET / HTTP/1.1\r\nA: b\nc\r\n\r\n",
      "GET / HTTP/1.1\r\nA: b\rc\r\n\r\n",
      "GET / HTTP/1.1\r\nA: b\r\r\n\r\n",
      "GET / HTTP/1.1\nA: b\r\n\r\n",
      "POST / HTTP/1.1\r\nA: b\nContent-Length: 1\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length: 1\n\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length\n: 1\r\n\r\nx",
      "GET / HTTP/1.1\r\nA : b\r\n\r\n",
      "GET / HTTP/1.1\r\nA: b\r\n Folded: c\r\n\r\n",
      "GET / HTTP/1.1\r\n:none\r\n\r\n",
      "GET / HTTP/1.1\r\nB\xc3: c\r\n\r\n",
      "GET / HTTP/1.1\r\nA b: c\r\n\r\n",
      "POST / HTTP/1.1\r\nContent-Length : 1\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length: 1\r\n\tx: y\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length: 1x\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length:\r\n\r\nx",
      "POST / HTTP/1.1\r\nContent-Length: 1\r\ncontent-length : 1\r\n\r\nx",
      "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n0\r\n\r\n",
      "POST / HTTP/1.1\r\nContent-Length: 1\r\ntransfer-encoding : chunked\r\n\r\n0"};
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_route_prefix(&server, JB_HTTP_METHOD_GET, "/", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_route_prefix(&server, JB_HTTP_METHOD_POST, "/", hello, NULL));
  for (size_t i = 0u; i < COUNTOF(requests); ++i) {
    memory_network_reset(&network);
    TEST_ASSERT_EQUAL_STRING("HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\n"
                             "Content-Length: 12\r\nConnection: close\r\n\r\nBad Request\n",
                             exchange(requests[i])->sent);
  }
  TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
}

static void test_nul_in_the_head_gets_400(void) {
  static const char *const requests[] = {"GET /hello HTTP/1.1#\r\n\r\n",
                                         "GET /hello HTTP/1.1\r\nA: #\r\n\r\n"};
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  for (size_t i = 0u; i < COUNTOF(requests); ++i) {
    char request[64];
    const size_t length = strlen(requests[i]);
    memcpy(request, requests[i], length);
    request[strcspn(requests[i], "#")] = '\0';
    const memory_connection_t *client = memory_connect(&network, request, length);
    jb_http_server_poll(&server);
    TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 400 Bad Request\r\n", client->sent, 26u);
    TEST_ASSERT_FALSE(client->open);
  }
  TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
}

/* Pad a PUT request with a header to this total length. */
static void padded_request(char *out, size_t total, size_t body) {
  const size_t used = (size_t)snprintf(
      out, total, "PUT /limit HTTP/1.1\r\nContent-Length: %03u\r\nX: ", (unsigned)body);
  memset(out + used, 'x', total - used - body - 4u);
  memcpy(out + total - body - 4u, "\r\n\r\n", 4u);
  memset(out + total - body, 'b', body);
  out[total] = '\0';
}

static void test_request_limit_is_exact(void) {
  static char request[REQUEST + 8u];
  route(JB_HTTP_METHOD_PUT, "/limit", record);
  static const char refused[] = "HTTP/1.1 413 Payload Too Large\r\n";
  static const size_t bodies[] = {0u, 1u, 200u};
  for (size_t i = 0u; i < COUNTOF(bodies); ++i) {
    padded_request(request, REQUEST, bodies[i]);
    expect_answer(request, "HTTP/1.1 200 OK\r\n");
    TEST_ASSERT_EQUAL_size_t(bodies[i], seen.body_len);
    padded_request(request, REQUEST + 1u, bodies[i]);
    expect_answer(request, refused);
  }
  TEST_ASSERT_EQUAL_UINT(COUNTOF(bodies), handler_calls);
  memory_network_reset(&network);
  memset(request, 'x', REQUEST + 1u);
  request[REQUEST + 1u] = '\0';
  expect_answer(request, refused);
}

static void test_bytes_behind_a_request_are_ignored(void) {
  static char request[REQUEST + 8u];
  route(JB_HTTP_METHOD_PUT, "/limit", record);
  padded_request(request, REQUEST - 10u, 3u);
  memset(request + REQUEST - 10u, 'y', 17u);
  request[REQUEST + 7u] = '\0';
  memory_connection_t *client = connect_client("PUT ");
  jb_http_server_poll(&server);
  memory_client_sends(client, request + 4, REQUEST + 3u);
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 200 OK\r\n", client->sent, 17u);
  TEST_ASSERT_EQUAL_STRING("bbb", seen_body);
  TEST_ASSERT_EQUAL_size_t(REQUEST, client->received_read);
}

static void test_longest_request_stays_in_its_buffer(void) {
  static char request[REQUEST + 1u];
  route(JB_HTTP_METHOD_PUT, "/limit", record);
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  padded_request(request, REQUEST, 0u);
  memory_connection_t *longest = connect_client("");
  memory_client_sends(longest, request, REQUEST - 1u);
  memory_connection_t *next = exchange("GET /hel");
  memory_client_sends(longest, "\n", 1u);
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(longest->open);
  memory_client_sends(next, "lo HTTP/1.1\r\n\r\n", 15u);
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, next->sent);
}

/* The refused request stays in the buffer that the next client gets. */
static void test_client_does_not_inherit_an_older_request(void) {
  expect_answer("POST /b HTTP/1.1\r\nContent-Length: x\r\n\r\n", "HTTP/1.1 400 Bad Request\r\n");
  memory_connection_t *client = exchange("");
  TEST_ASSERT_TRUE(client->open);
  memory_client_sends(client, "P", 1u);
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(client->open);
  TEST_ASSERT_EQUAL_size_t(0u, client->sent_length);
}

static void test_body_that_cannot_fit_is_refused_at_once(void) {
  static const char refused[] = "HTTP/1.1 413 Payload Too Large\r\nContent-Type: text/plain\r\n"
                                "Content-Length: 18\r\nConnection: close\r\n\r\n"
                                "Payload Too Large\n";
  route(JB_HTTP_METHOD_PUT, "/b", record);
  expect_answer("PUT /b HTTP/1.1\r\nContent-Length: 471\r\n\r\n", refused);
  expect_answer("PUT /b HTTP/1.1\r\nContent-Length: 184467440737095516160\r\n\r\n", refused);
  expect_answer("PUT /b HTTP/1.1\r\nContent-Length: 18446744073709551615\r\n\r\n", refused);
  /* 41 bytes of head leave 469 for the body. */
  const memory_connection_t *client = exchange("PUT /b HTTP/1.1\r\nContent-Length: 469\r\n\r\n");
  TEST_ASSERT_TRUE(client->open);
  TEST_ASSERT_EQUAL_size_t(0u, client->sent_length);
  TEST_ASSERT_EQUAL_UINT(0u, handler_calls);
}

static hal_status_t name_route(const jb_http_request_t *request, jb_http_response_t *response,
                               void *user) {
  (void)request;
  return jb_http_response_write_str(response, (const char *)user);
}

static void prefix_route(const char *path, const char *name) {
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route_prefix(&server, JB_HTTP_METHOD_GET, path,
                                                        name_route, (void *)(uintptr_t)name));
}

static void expect_route(const char *path, const char *name) {
  char request[64] = "GET ";
  append(request, sizeof(request), path);
  append(request, sizeof(request), " HTTP/1.1\r\n\r\n");
  memory_network_reset(&network);
  const char *body = strstr(exchange(request)->sent, "\r\n\r\n");
  TEST_ASSERT_NOT_NULL(body);
  TEST_ASSERT_EQUAL_STRING(name, body + 4);
}

static void test_route_priority(void) {
  prefix_route("/a", "a");
  prefix_route("/a/b/", "b");
  prefix_route("/", "root");
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/a/b/exact",
                                                 name_route, (void *)(uintptr_t) "exact"));
  static const char *const cases[][2] = {
      {"/a", "a"},   {"/a/", "a"},          {"/a/x.js", "a"},        {"/ab", "root"},
      {"/a/b", "a"}, {"/a/b/", "b"},        {"/a/b/c", "b"},         {"/a/b/exact", "exact"},
      {"/", "root"}, {"/a/b/exact/x", "b"}, {"/a?x=/a/b/exact", "a"}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i)
    expect_route(cases[i][0], cases[i][1]);
  prefix_route("/a", "replaced");
  expect_route("/a/x", "replaced");
  jb_http_server_clear_routes(&server);
  expect_route("/a", "Not Found\n");
}

static void test_route_table_owns_paths_and_has_a_limit(void) {
  char path[ROUTE_PATH + 2u] = "/owned";
  route(JB_HTTP_METHOD_GET, path, hello);
  path[1] = 'x';
  expect_answer("GET /owned HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK\r\n");
  memset(path, 'a', sizeof(path));
  path[0] = '/';
  path[ROUTE_PATH + 1u] = '\0';
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, path, hello, NULL));
  path[ROUTE_PATH] = '\0';
  route(JB_HTTP_METHOD_GET, path, hello);
  for (size_t i = 2u; i < ROUTES; ++i) {
    path[ROUTE_PATH - i] = '\0';
    route(JB_HTTP_METHOD_GET, path, hello);
  }
  memset(path, 'a', ROUTE_PATH);
  path[0] = '/';
  char request[ROUTE_PATH + 32u] = "GET ";
  append(request, sizeof(request), path);
  append(request, sizeof(request), " HTTP/1.1\r\n\r\n");
  expect_answer(request, "HTTP/1.1 200 OK\r\n");
  TEST_ASSERT_EQUAL(HAL_ENOMEM,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/one-more", hello, NULL));
  route(JB_HTTP_METHOD_GET, "/owned", record);
  TEST_ASSERT_EQUAL(HAL_ENOMEM,
                    jb_http_server_route(&server, JB_HTTP_METHOD_POST, "/owned", hello, NULL));
  TEST_ASSERT_EQUAL(
      HAL_ENOMEM, jb_http_server_route_prefix(&server, JB_HTTP_METHOD_GET, "/owned", hello, NULL));
  jb_http_server_clear_routes(&server);
  route(JB_HTTP_METHOD_GET, "/o", hello);
  expect_answer("GET /o HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK\r\n");
}

static void test_routes_are_removed_by_handler_and_pointer(void) {
  route(JB_HTTP_METHOD_GET, "/a", hello);
  route(JB_HTTP_METHOD_GET, "/b", record);
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/c", hello, &seen));
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_route_prefix(&server, JB_HTTP_METHOD_PUT, "/d", hello, &seen));
  jb_http_server_remove_routes(&server, hello, &seen);
  expect_answer("GET /a HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK\r\n");
  expect_answer("GET /b HTTP/1.1\r\n\r\n", "HTTP/1.1 200 OK\r\n");
  expect_answer("GET /c HTTP/1.1\r\n\r\n", "HTTP/1.1 404 Not Found\r\n");
  expect_answer("PUT /d HTTP/1.1\r\n\r\n", "HTTP/1.1 404 Not Found\r\n");
  jb_http_server_remove_routes(NULL, hello, &seen);
}

static void test_invalid_arguments(void) {
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_http_server_route(&server, JB_HTTP_METHOD_UNKNOWN, "/x", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, "bad", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, NULL, hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/x", NULL, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_route(NULL, JB_HTTP_METHOD_GET, "/x", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_http_server_route_prefix(&server, JB_HTTP_METHOD_GET, "", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_write_str(NULL, "x"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_header(NULL, "X", "y"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_status(NULL, 200u, "OK"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_content_type(NULL, "x"));
  const jb_http_request_t empty = {0};
  TEST_ASSERT_NULL(jb_http_request_get_header(NULL, "Host"));
  TEST_ASSERT_NULL(jb_http_request_get_header(&empty, NULL));
  TEST_ASSERT_NULL(jb_http_request_get_header(&empty, "Host"));
  jb_http_server_poll(NULL);
  jb_http_server_close_clients(NULL);
  jb_http_server_clear_routes(NULL);
}

static hal_status_t fail_after_writing(const jb_http_request_t *request,
                                       jb_http_response_t *response, void *user) {
  (void)request;
  (void)user;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_content_type(response, "text/html"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "X-Kept", "1"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_write_str(response, "partial"));
  return HAL_EIO;
}

/* The head is full, so 500 fits only without the headers of the handler. */
static hal_status_t fail_with_a_full_head(const jb_http_request_t *request,
                                          jb_http_response_t *response, void *user) {
  static char value[RESPONSE_HEAD];
  (void)request;
  (void)user;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_content_type(response, "text/html"));
  size_t length = RESPONSE_HEAD - 1u;
  memset(value, 'v', length);
  while (jb_http_response_set_header(response, "X", value) != HAL_OK)
    value[--length] = '\0';
  return HAL_EIO;
}

static void test_failing_handler_gets_500(void) {
  route(JB_HTTP_METHOD_GET, "/fail", fail_after_writing);
  route(JB_HTTP_METHOD_GET, "/full", fail_with_a_full_head);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/html\r\n"
                           "Content-Length: 22\r\nX-Kept: 1\r\nConnection: close\r\n\r\n"
                           "Internal Server Error\n",
                           exchange("GET /fail HTTP/1.1\r\n\r\n")->sent);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 500 Internal Server Error\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 22\r\nConnection: close\r\n\r\n"
                           "Internal Server Error\n",
                           exchange("GET /full HTTP/1.1\r\n\r\n")->sent);
}

static hal_status_t edit_headers(const jb_http_request_t *request, jb_http_response_t *response,
                                 void *user) {
  (void)request;
  (void)user;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "One", "1"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "Two", ""));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "Three~", "One: 3"));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_http_response_set_header(response, "Four", "4"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "TWO", "much longer"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "one", ""));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "Three~", "3"));
  static const char *const bad_names[] = {
      "",         "a b",        "a:",           "a\r\n",          "a\x7f",
      "\xc4\x85", "Connection", "content-type", "Content-Length", "TRANSFER-ENCODING"};
  for (size_t i = 0u; i < COUNTOF(bad_names); ++i)
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_header(response, bad_names[i], "x"));
  static const char *const broken[] = {"a\r\nSet-Cookie: x", "a\n", "\r"};
  for (size_t i = 0u; i < COUNTOF(broken); ++i) {
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_header(response, "One", broken[i]));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_status(response, 200u, broken[i]));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_content_type(response, broken[i]));
  }
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_header(response, NULL, "x"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_header(response, "One", NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_status(response, 99u, "x"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_status(response, 600u, "x"));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_status(response, 200u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_set_content_type(response, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_write_str(response, NULL));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_status(response, 100u, ""));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_status(response, 599u, ""));
  return HAL_OK;
}

#define LONG_VALUE                                                                                 \
  "vvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvvv"
#define LONGER_VALUE LONG_VALUE LONG_VALUE "v"

/* The body lies close behind the header lines, which grow and shrink. */
static hal_status_t replace_after_writing(const jb_http_request_t *request,
                                          jb_http_response_t *response, void *user) {
  (void)request;
  (void)user;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "One", LONG_VALUE));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "Two", LONGER_VALUE));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_write_str(response, "body"));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "One", LONGER_VALUE));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "Two", LONG_VALUE));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "One", LONG_VALUE));
  return jb_http_response_write_str(response, " and more");
}

static void test_headers_may_change_after_the_body(void) {
  route(JB_HTTP_METHOD_GET, "/r", replace_after_writing);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 13\r\n"
                           "One: " LONG_VALUE "\r\nTwo: " LONG_VALUE
                           "\r\nConnection: close\r\n\r\nbody and more",
                           exchange("GET /r HTTP/1.1\r\n\r\n")->sent);
}

static void test_response_headers_replace_and_reject(void) {
  route(JB_HTTP_METHOD_GET, "/e", edit_headers);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 599 \r\nContent-Type: text/plain\r\nContent-Length: 0\r\n"
                           "one: \r\nTWO: much longer\r\nThree~: 3\r\nConnection: close\r\n\r\n",
                           exchange("GET /e HTTP/1.1\r\n\r\n")->sent);
}

/* Fixed parts of the head of fill_response() with the longest Content-Length. */
#define FILLED_HEAD                                                                                \
  (sizeof("HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 1023\r\nX: \r\n"         \
          "Connection: close\r\n\r\n") -                                                           \
   1u)

static hal_status_t fill_response(const jb_http_request_t *request, jb_http_response_t *response,
                                  void *user) {
  static char text[RESPONSE_BODY + 1u];
  (void)request;
  (void)user;
  const size_t longest = RESPONSE_HEAD - FILLED_HEAD;
  memset(text, 'h', sizeof(text));
  text[longest + 1u] = '\0';
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_set_header(response, "X", text));
  text[longest] = '\0';
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_set_header(response, "X", text));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_set_header(response, "Y", ""));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_set_status(response, 200u, "OK!"));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_set_content_type(response, "text/plain;"));
  memset(text, 'b', sizeof(text));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_write(response, text, SIZE_MAX));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_write_str(response, "x"));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_write(response, text, SIZE_MAX));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_write(response, NULL, 0u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_response_write(response, NULL, 1u));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_response_write(response, text, RESPONSE_BODY - 1u));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_response_write(response, text, 1u));
  return jb_http_response_write(response, NULL, 0u);
}

static void test_response_limits_are_exact(void) {
  route(JB_HTTP_METHOD_GET, "/fill", fill_response);
  const memory_connection_t *client = exchange("GET /fill HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_size_t(RESPONSE_HEAD + RESPONSE_BODY, client->sent_length);
  TEST_ASSERT_NOT_NULL(strstr(client->sent, "\r\nContent-Length: 1023\r\nX: hhh"));
  const char *body = strstr(client->sent, "h\r\nConnection: close\r\n\r\nx");
  TEST_ASSERT_NOT_NULL(body);
  body = strchr(body, 'x');
  TEST_ASSERT_EQUAL_size_t(RESPONSE_BODY, strlen(body));
  TEST_ASSERT_EACH_EQUAL_CHAR('b', body + 1, RESPONSE_BODY - 1u);
}

static memory_connection_t *blocked_answer(const char *request) {
  memory_connection_t *client = connect_client(request);
  client->send_capacity = 0u;
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(client->open);
  TEST_ASSERT_EQUAL_size_t(0u, client->sent_length);
  return client;
}

static void finish_answer(memory_connection_t *client, size_t step, const char *answer) {
  while (client->open) {
    client->send_capacity = step;
    jb_http_server_poll(&server);
    TEST_ASSERT_LESS_OR_EQUAL(strlen(answer), client->sent_length);
  }
  TEST_ASSERT_EQUAL_STRING(answer, client->sent);
}

static void test_partial_sends_continue_the_same_answer(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *client = blocked_answer(GET_HELLO);
  jb_http_server_poll(&server);
  jb_http_server_poll(&server);
  finish_answer(client, 3u, HELLO_ANSWER);
  TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
  client = blocked_answer("POST /hello HTTP/1.1\r\nContent-Length: invalid\r\n\r\n");
  finish_answer(client, 11u,
                "HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\nContent-Length: 12\r\n"
                "Connection: close\r\n\r\nBad Request\n");
}

/* A client that has ended its side after the request still gets the whole answer. */
static void test_half_closed_client_gets_its_answer(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *client = blocked_answer(GET_HELLO);
  client->connected = false;
  finish_answer(client, 7u, HELLO_ANSWER);
}

static void test_blocked_client_does_not_delay_another(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *blocked = blocked_answer(GET_HELLO);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  TEST_ASSERT_TRUE(blocked->open);
  finish_answer(blocked, SIZE_MAX, HELLO_ANSWER);
  TEST_ASSERT_EQUAL_UINT(2u, handler_calls);
}

static void test_busy_server_refuses_one_connection_per_poll(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *clients[CLIENTS + 2u];
  for (size_t i = 0u; i < COUNTOF(clients); ++i) {
    clients[i] = connect_client(GET_HELLO);
    clients[i]->send_capacity = 0u;
  }
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(clients[0]->open);
  TEST_ASSERT_TRUE(clients[1]->open);
  TEST_ASSERT_FALSE(clients[2]->open);
  TEST_ASSERT_FALSE(clients[2]->pending);
  TEST_ASSERT_TRUE(clients[3]->pending);
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(clients[3]->pending);
  TEST_ASSERT_FALSE(clients[3]->open);
  TEST_ASSERT_EQUAL_UINT(CLIENTS, handler_calls);
  finish_answer(clients[1], SIZE_MAX, HELLO_ANSWER);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  TEST_ASSERT_TRUE(clients[0]->open);
}

static memory_connection_t *connect_ended_client(void) {
  memory_connection_t *client = connect_client("");
  client->connected = false;
  return client;
}

static void test_ended_connections_take_no_place(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  const memory_connection_t *ended[CLIENTS];
  for (size_t i = 0u; i < COUNTOF(ended); ++i)
    ended[i] = connect_ended_client();
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  for (size_t i = 0u; i < COUNTOF(ended); ++i) {
    TEST_ASSERT_FALSE(ended[i]->pending);
    TEST_ASSERT_FALSE(ended[i]->open);
    TEST_ASSERT_EQUAL(0u, ended[i]->sent_length);
  }
}

static void test_client_that_just_left_makes_room_for_the_next(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *answered = blocked_answer(GET_HELLO);
  memory_connection_t *left = exchange("GET /");
  TEST_ASSERT_TRUE(left->open);
  left->connected = false;
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  TEST_ASSERT_FALSE(left->open);
  left = exchange("GET /");
  TEST_ASSERT_TRUE(left->open);
  answered->send_capacity = SIZE_MAX;
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  TEST_ASSERT_TRUE(left->open);
  TEST_ASSERT_EQUAL_UINT(3u, handler_calls);
}

static void test_client_that_ended_behind_its_bytes_makes_room(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *left[CLIENTS];
  for (size_t i = 0u; i < COUNTOF(left); ++i)
    left[i] = exchange("GET /");
  for (size_t i = 0u; i < COUNTOF(left); ++i) {
    memory_client_sends(left[i], "hello", 5u);
    left[i]->connected = false;
  }
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  for (size_t i = 0u; i < COUNTOF(left); ++i) {
    TEST_ASSERT_FALSE(left[i]->open);
    TEST_ASSERT_EQUAL_size_t(0u, left[i]->sent_length);
  }
  TEST_ASSERT_EQUAL_UINT(1u, handler_calls);
}

static void test_poll_takes_a_limited_number_of_connections(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  const memory_connection_t *last = NULL;
  for (size_t i = 0u; i < CLIENTS + 2u; ++i)
    last = connect_ended_client();
  const memory_connection_t *client = exchange(GET_HELLO);
  TEST_ASSERT_TRUE(last->pending);
  TEST_ASSERT_TRUE(client->pending);
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(last->open);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, client->sent);
}

static void test_transport_failures_release_the_client(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *client = blocked_answer(GET_HELLO);
  client->send_status = HAL_EIO;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  client = connect_client(GET_HELLO);
  client->send_excess = sizeof(HELLO_ANSWER);
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  client = connect_client(GET_HELLO);
  client->receive_status = HAL_EIO;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  client = connect_client(GET_HELLO);
  client->receive_excess = REQUEST;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  client = exchange("GET /");
  TEST_ASSERT_TRUE(client->open);
  client->connected = false;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
  TEST_ASSERT_EQUAL_UINT(2u, handler_calls);
  network.accept_status = HAL_EIO;
  client = exchange(GET_HELLO);
  TEST_ASSERT_TRUE(client->pending);
  network.accept_status = HAL_OK;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, client->sent);
}

static void test_close_clients_drops_answers_and_keeps_routes(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *client = blocked_answer(GET_HELLO);
  jb_http_server_close_clients(&server);
  TEST_ASSERT_FALSE(client->open);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
}

static hal_status_t nested(const jb_http_request_t *request, jb_http_response_t *response,
                           void *user) {
  ++handler_calls;
  jb_http_server_poll(&server);
  if (user != NULL) {
    jb_http_server_close_clients(&server);
    const memory_connection_t *late = connect_client("");
    jb_http_server_poll(&server);
    TEST_ASSERT_TRUE(late->pending);
  }
  TEST_ASSERT_EQUAL_STRING("/nested", request->path);
  return jb_http_response_write_str(response, "nested");
}

static void test_handler_may_poll_and_close_clients(void) {
  route(JB_HTTP_METHOD_GET, "/nested", nested);
  memory_connection_t *waiting = connect_client("GET /nes");
  const memory_connection_t *client = exchange("GET /nested HTTP/1.1\r\n\r\n");
  TEST_ASSERT_NOT_NULL(strstr(client->sent, "\r\n\r\nnested"));
  TEST_ASSERT_TRUE(waiting->open);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/nested", nested, &network));
  client = exchange("GET /nested HTTP/1.1\r\n\r\n");
  TEST_ASSERT_EQUAL_size_t(0u, client->sent_length);
  TEST_ASSERT_FALSE(client->open);
  TEST_ASSERT_FALSE(waiting->open);
  TEST_ASSERT_TRUE(network.connections[network.used - 1u].pending);
  TEST_ASSERT_EQUAL_UINT(2u, handler_calls);
}

static void expect_timeout(memory_connection_t *client, uint32_t wait) {
  network.now_ms += wait - 1u;
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(client->open);
  TEST_ASSERT_EQUAL_size_t(0u, client->sent_length);
  ++network.now_ms;
  jb_http_server_poll(&server);
  expect_error(client, "408 Request Timeout", "Request Timeout\n", true);
}

static void test_deadline_includes_check_after_accept(void) {
  network.now_ms = UINT32_MAX - 100u;
  memory_connection_t *client = memory_connect(&network, GET_HELLO, sizeof(GET_HELLO) - 1u);
  client->first_check_delay_ms = FIRST_BYTE_MS;
  jb_http_server_poll(&server);
  expect_error(client, "408 Request Timeout", "Request Timeout\n", true);
}

static void test_silent_and_slow_clients_time_out(void) {
  network.now_ms = UINT32_MAX - 100u;
  expect_timeout(exchange(""), FIRST_BYTE_MS);
  memory_connection_t *empty = exchange("");
  empty->receives_nothing = true;
  expect_timeout(empty, FIRST_BYTE_MS);
  expect_timeout(exchange("G"), IDLE_MS);
  empty = exchange("G");
  empty->receives_nothing = true;
  expect_timeout(empty, IDLE_MS);
  memory_connection_t *slow = exchange("G");
  uint32_t elapsed = 0u;
  for (; elapsed + IDLE_MS - 1u < REQUEST_MS; elapsed += IDLE_MS - 1u) {
    network.now_ms += IDLE_MS - 1u;
    memory_client_sends(slow, "E", 1u);
    jb_http_server_poll(&server);
    TEST_ASSERT_TRUE(slow->open);
  }
  expect_timeout(slow, REQUEST_MS - elapsed);
}

/* Send the first bytes of a request one by one, wait after each of them, and
 * give the rest at the end of another wait. */
static memory_connection_t *finish_request_after(size_t pieces, uint32_t step, uint32_t wait) {
  const char *rest = GET_HELLO;
  memory_connection_t *client = exchange("");
  for (size_t i = 0u; i < pieces; ++i) {
    memory_client_sends(client, rest++, 1u);
    jb_http_server_poll(&server);
    TEST_ASSERT_TRUE(client->open);
    network.now_ms += step;
  }
  network.now_ms += wait;
  memory_client_sends(client, rest, strlen(rest));
  jb_http_server_poll(&server);
  /* A close with unread bytes would reset the answer. */
  TEST_ASSERT_EQUAL_size_t(client->received_length, client->received_read);
  return client;
}

/* The bytes that complete a request too late do not run its handler. */
static void test_request_completed_after_a_limit_gets_408(void) {
  static const struct {
    size_t pieces;
    uint32_t step;
    uint32_t limit;
  } cases[] = {{0u, 0u, FIRST_BYTE_MS}, {1u, 0u, IDLE_MS}, {4u, 3700u, REQUEST_MS - 4u * 3700u}};
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  network.now_ms = UINT32_MAX - 100u;
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    const memory_connection_t *client =
        finish_request_after(cases[i].pieces, cases[i].step, cases[i].limit - 1u);
    TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, client->sent);
    client = finish_request_after(cases[i].pieces, cases[i].step, cases[i].limit);
    expect_error(client, "408 Request Timeout", "Request Timeout\n", true);
  }
  TEST_ASSERT_EQUAL_UINT(COUNTOF(cases), handler_calls);
}

/* Another byte does not extend a limit that has passed. */
static void test_late_byte_does_not_extend_the_limit(void) {
  memory_connection_t *client = exchange("G");
  network.now_ms += IDLE_MS;
  memory_client_sends(client, "E", 1u);
  jb_http_server_poll(&server);
  expect_error(client, "408 Request Timeout", "Request Timeout\n", true);
}

static void test_answer_times_out_without_progress_or_as_a_whole(void) {
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  network.now_ms = UINT32_MAX - 100u;
  memory_connection_t *client = blocked_answer(GET_HELLO);
  network.now_ms += IDLE_MS - 1u;
  client->send_capacity = 1u;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_size_t(1u, client->sent_length);
  network.now_ms += IDLE_MS - 1u;
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(client->open);
  ++network.now_ms;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);

  client = blocked_answer(GET_HELLO);
  uint32_t elapsed = 0u;
  for (; elapsed + IDLE_MS - 1u < RESPONSE_MS; elapsed += IDLE_MS - 1u) {
    network.now_ms += IDLE_MS - 1u;
    client->send_capacity = 1u;
    jb_http_server_poll(&server);
    TEST_ASSERT_TRUE(client->open);
  }
  network.now_ms += RESPONSE_MS - elapsed - 1u;
  jb_http_server_poll(&server);
  TEST_ASSERT_TRUE(client->open);
  ++network.now_ms;
  jb_http_server_poll(&server);
  TEST_ASSERT_FALSE(client->open);
}

/* Zero switches off the limits of the first byte, of a pause, of the whole
 * request and of the answer. */
static void test_limits_of_zero_never_end(void) {
  static const char *const pieces[] = {"", "GET /hello", " HTTP/1.1\r\n\r\n", ""};
  static jb_http_server_config_t unlimited;
  unlimited = config;
  unlimited.first_byte_timeout_ms = 0u;
  unlimited.request_timeout_ms = 0u;
  unlimited.idle_timeout_ms = 0u;
  unlimited.response_timeout_ms = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_init(&server, &unlimited, memory, sizeof(memory)));
  route(JB_HTTP_METHOD_GET, "/hello", hello);
  memory_connection_t *client = connect_client("");
  client->send_capacity = 0u;
  for (size_t i = 0u; i < COUNTOF(pieces); ++i) {
    memory_client_sends(client, pieces[i], strlen(pieces[i]));
    jb_http_server_poll(&server);
    network.now_ms += UINT32_MAX / 2u;
    jb_http_server_poll(&server);
    TEST_ASSERT_TRUE(client->open);
  }
  client->send_capacity = sizeof(HELLO_ANSWER);
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, client->sent);
}

/* A second server with its own limits next to the one of the other tests. */
static void test_servers_have_their_own_limits(void) {
  static memory_network_t other_network;
  static const jb_http_server_config_t other_config = {.transport = &memory_transport,
                                                       .transport_context = &other_network,
                                                       .max_routes = 1u,
                                                       .max_route_path = 6u,
                                                       .max_clients = 3u,
                                                       .max_request = 40u,
                                                       .max_response_head =
                                                           JB_HTTP_SERVER_MIN_RESPONSE_HEAD,
                                                       .max_response_body = 5u};
  static _Alignas(void *) unsigned char other_memory[JB_HTTP_SERVER_MEMORY_SIZE(
      1u, 6u, 3u, 40u, 0u, JB_HTTP_SERVER_MIN_RESPONSE_HEAD, 5u)];
  static jb_http_server_t other;
  size_t needed;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_memory_size(&other_config, &needed));
  TEST_ASSERT_EQUAL_size_t(sizeof(other_memory), needed);
  memory_network_reset(&other_network);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_init(&other, &other_config, other_memory, sizeof(other_memory)));
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_http_server_route(&other, JB_HTTP_METHOD_GET, "/hello", record, NULL));
  TEST_ASSERT_EQUAL(HAL_ENOMEM,
                    jb_http_server_route(&other, JB_HTTP_METHOD_GET, "/two", hello, NULL));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_http_server_route(&other, JB_HTTP_METHOD_GET, "/hello2", hello, NULL));
  route(JB_HTTP_METHOD_GET, "/hello", hello);

  static const char request[] = "GET /hello HTTP/1.1\r\nHost: unit.....\r\n\r\n";
  TEST_ASSERT_EQUAL_size_t(40u, sizeof(request) - 1u);
  memory_connection_t *clients[4];
  for (size_t i = 0u; i < COUNTOF(clients); ++i) {
    clients[i] = memory_connect(&other_network, request, sizeof(request) - 1u);
    clients[i]->send_capacity = 0u;
  }
  jb_http_server_poll(&other);
  TEST_ASSERT_EQUAL_UINT(3u, handler_calls);
  TEST_ASSERT_EQUAL_size_t(0u, seen.header_count);
  TEST_ASSERT_TRUE(clients[2]->open);
  TEST_ASSERT_FALSE(clients[3]->open);
  other_network.now_ms = UINT32_MAX;
  jb_http_server_poll(&other);
  TEST_ASSERT_TRUE(clients[0]->open);
  TEST_ASSERT_EQUAL_STRING(HELLO_ANSWER, exchange(GET_HELLO)->sent);
  jb_http_server_close_clients(&other);

  memory_network_reset(&other_network);
  const memory_connection_t *silent = memory_connect(&other_network, "", 0u);
  jb_http_server_poll(&other);
  other_network.now_ms = UINT32_MAX;
  jb_http_server_poll(&other);
  TEST_ASSERT_TRUE(silent->open);
  jb_http_server_close_clients(&other);
  /* Error texts longer than the body limit are left out. */
  const memory_connection_t *refused = memory_connect(&other_network, "BAD\r\n\r\n", 7u);
  jb_http_server_poll(&other);
  TEST_ASSERT_EQUAL_STRING("HTTP/1.1 400 Bad Request\r\nContent-Type: text/plain\r\n"
                           "Content-Length: 0\r\nConnection: close\r\n\r\n",
                           refused->sent);
}

static void test_configuration_is_checked(void) {
  size_t needed = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_memory_size(&config, &needed));
  TEST_ASSERT_EQUAL_size_t(sizeof(memory), needed);
  /* The last buffer ends with the block. */
  TEST_ASSERT_EQUAL_PTR(memory + sizeof(memory),
                        server.responses + CLIENTS * (RESPONSE_HEAD + RESPONSE_BODY));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_memory_size(&config, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_memory_size(NULL, &needed));
  TEST_ASSERT_EQUAL_size_t(0u, needed);

  jb_transport_t incomplete[6];
  jb_http_server_config_t changed[7];
  for (size_t i = 0u; i < COUNTOF(incomplete); ++i)
    incomplete[i] = memory_transport;
  incomplete[0].accept = NULL;
  incomplete[1].receive = NULL;
  incomplete[2].send = NULL;
  incomplete[3].is_connected = NULL;
  incomplete[4].close = NULL;
  incomplete[5].now_ms = NULL;
  changed[0] = config;
  for (size_t i = 0u; i < COUNTOF(incomplete); ++i) {
    changed[0].transport = &incomplete[i];
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_memory_size(&changed[0], &needed));
  }
  for (size_t i = 0u; i < COUNTOF(changed); ++i)
    changed[i] = config;
  changed[0].transport = NULL;
  changed[1].max_routes = 0u;
  changed[2].max_route_path = 0u;
  changed[3].max_clients = 0u;
  changed[4].max_request = 0u;
  changed[5].max_response_head = JB_HTTP_SERVER_MIN_RESPONSE_HEAD - 1u;
  changed[6].max_response_head = 0u;
  for (size_t i = 0u; i < COUNTOF(changed); ++i)
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_memory_size(&changed[i], &needed));

  for (size_t i = 0u; i < COUNTOF(changed); ++i)
    changed[i] = config;
  changed[0].max_routes = SIZE_MAX / 2u;
  changed[1].max_route_path = SIZE_MAX;
  changed[2].max_clients = SIZE_MAX / 1024u;
  changed[3].max_request = SIZE_MAX;
  changed[4].max_request_headers = SIZE_MAX / sizeof(jb_http_header_t);
  changed[5].max_response_head = SIZE_MAX - REQUEST;
  changed[6].max_response_body = SIZE_MAX / 2u;
  for (size_t i = 0u; i < COUNTOF(changed); ++i) {
    needed = 1u;
    TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_http_server_memory_size(&changed[i], &needed));
    TEST_ASSERT_EQUAL_size_t(0u, needed);
  }

  jb_http_server_t unused;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_init(NULL, &config, memory, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_init(&unused, &config, NULL, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_init(&unused, &config, memory + 1, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_http_server_init(&unused, &config, memory, sizeof(memory) - 1u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_http_server_init(&unused, NULL, memory, sizeof(memory)));
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_get_route_sends_the_exact_answer);
  RUN_TEST(test_post_route_exposes_the_request);
  RUN_TEST(test_body_is_binary_and_may_arrive_in_pieces);
  RUN_TEST(test_request_headers_are_trimmed_and_limited);
  RUN_TEST(test_body_may_have_any_line_breaks);
  RUN_TEST(test_methods_without_a_body_in_the_answer);
  RUN_TEST(test_errors_for_head_have_no_body);
  RUN_TEST(test_unknown_route_gets_404);
  RUN_TEST(test_every_method_has_a_name_and_a_route);
  RUN_TEST(test_malformed_requests_get_400);
  RUN_TEST(test_nul_in_the_head_gets_400);
  RUN_TEST(test_request_limit_is_exact);
  RUN_TEST(test_bytes_behind_a_request_are_ignored);
  RUN_TEST(test_longest_request_stays_in_its_buffer);
  RUN_TEST(test_client_does_not_inherit_an_older_request);
  RUN_TEST(test_body_that_cannot_fit_is_refused_at_once);
  RUN_TEST(test_route_priority);
  RUN_TEST(test_route_table_owns_paths_and_has_a_limit);
  RUN_TEST(test_routes_are_removed_by_handler_and_pointer);
  RUN_TEST(test_invalid_arguments);
  RUN_TEST(test_failing_handler_gets_500);
  RUN_TEST(test_response_headers_replace_and_reject);
  RUN_TEST(test_headers_may_change_after_the_body);
  RUN_TEST(test_response_limits_are_exact);
  RUN_TEST(test_partial_sends_continue_the_same_answer);
  RUN_TEST(test_half_closed_client_gets_its_answer);
  RUN_TEST(test_blocked_client_does_not_delay_another);
  RUN_TEST(test_busy_server_refuses_one_connection_per_poll);
  RUN_TEST(test_ended_connections_take_no_place);
  RUN_TEST(test_client_that_just_left_makes_room_for_the_next);
  RUN_TEST(test_client_that_ended_behind_its_bytes_makes_room);
  RUN_TEST(test_poll_takes_a_limited_number_of_connections);
  RUN_TEST(test_transport_failures_release_the_client);
  RUN_TEST(test_close_clients_drops_answers_and_keeps_routes);
  RUN_TEST(test_handler_may_poll_and_close_clients);
  RUN_TEST(test_deadline_includes_check_after_accept);
  RUN_TEST(test_silent_and_slow_clients_time_out);
  RUN_TEST(test_request_completed_after_a_limit_gets_408);
  RUN_TEST(test_late_byte_does_not_extend_the_limit);
  RUN_TEST(test_answer_times_out_without_progress_or_as_a_whole);
  RUN_TEST(test_limits_of_zero_never_end);
  RUN_TEST(test_servers_have_their_own_limits);
  RUN_TEST(test_configuration_is_checked);
  return UNITY_END();
}

/* The HTTP server on real sockets of the loopback interface. The clock of the
 * server can be moved forward, so no test waits for a timeout. */
#include "jb/http_server.h"
#include "jb/socket_transport.h"
#include "socket_fixture.h"
#include <stdio.h>

#ifdef _WIN32
#include <winsock2.h>
#else
#include <sys/socket.h>
#endif

enum {
  ROUTES = 4,
  ROUTE_PATH = 31,
  CLIENTS = 5,
  REQUEST = 511,
  REQUEST_HEADERS = 8,
  RESPONSE_HEAD = 255,
  FIRST_BYTE_MS = 100000,
  IDLE_MS = 200000,
  REQUEST_MS = 500000,
  RESPONSE_MS = 700000
};

/* More than the send and receive buffers of a loopback connection hold. */
#define LARGE_BODY (12u * 1024u * 1024u)
/* The server of most tests: far over the 1 KiB that firmware sends. */
#define SMALL_BODY 65536u

#define GET_ADDRESS "GET /address HTTP/1.1\r\nHost: loopback\r\n\r\n"
#define GET_FULL "GET /full HTTP/1.1\r\nHost: loopback\r\n\r\n"

static uint32_t clock_offset;
static jb_socket_transport_t transport;
static jb_http_server_t server;
static uint16_t server_port;
static unsigned handler_calls;

static _Alignas(void *) unsigned char memory[JB_HTTP_SERVER_MEMORY_SIZE(
    ROUTES, ROUTE_PATH, CLIENTS, REQUEST, REQUEST_HEADERS, RESPONSE_HEAD, SMALL_BODY)];
static _Alignas(void *) unsigned char large_memory[JB_HTTP_SERVER_MEMORY_SIZE(
    ROUTES, ROUTE_PATH, 1, REQUEST, REQUEST_HEADERS, RESPONSE_HEAD, LARGE_BODY)];
static char answer[LARGE_BODY + RESPONSE_HEAD + 1u];

static void test_lock(void *context) { jb_socket_host_hooks.lock(context); }

static void test_unlock(void *context) { jb_socket_host_hooks.unlock(context); }

static uint32_t test_now_ms(void *context) {
  return jb_socket_host_hooks.now_ms(context) + clock_offset;
}

static hal_status_t test_ready(void *context) { return jb_socket_host_hooks.ready(context); }

static const jb_socket_hooks_t test_hooks = {test_lock, test_unlock, test_now_ms, test_ready};

static const jb_http_server_config_t config = {.transport = &jb_socket_transport,
                                               .transport_context = &transport,
                                               .max_routes = ROUTES,
                                               .max_route_path = ROUTE_PATH,
                                               .max_clients = CLIENTS,
                                               .max_request = REQUEST,
                                               .max_request_headers = REQUEST_HEADERS,
                                               .max_response_headers = 2u,
                                               .max_response_head = RESPONSE_HEAD,
                                               .max_response_body = SMALL_BODY,
                                               .first_byte_timeout_ms = FIRST_BYTE_MS,
                                               .request_timeout_ms = REQUEST_MS,
                                               .idle_timeout_ms = IDLE_MS,
                                               .response_timeout_ms = RESPONSE_MS};

static char pattern(size_t index) { return (char)('a' + index % 23u); }

/* Answer with the address of the client and the request body. */
static hal_status_t handle_address(const jb_http_request_t *request, jb_http_response_t *response,
                                   void *user) {
  char text[64];
  (void)user;
  ++handler_calls;
  const jb_net_endpoint_t *remote = &request->remote;
  (void)snprintf(text, sizeof(text), "%u.%u.%u.%u:%u ", remote->addr[0], remote->addr[1],
                 remote->addr[2], remote->addr[3], remote->port);
  const hal_status_t status = jb_http_response_write_str(response, text);
  return status == HAL_OK ? jb_http_response_write(response, request->body, request->body_len)
                          : status;
}

static hal_status_t handle_full(const jb_http_request_t *request, jb_http_response_t *response,
                                void *user) {
  const jb_http_server_config_t *limits = (const jb_http_server_config_t *)user;
  char chunk[4096];
  (void)request;
  ++handler_calls;
  for (size_t at = 0u; at < limits->max_response_body; at += sizeof(chunk)) {
    for (size_t i = 0u; i < sizeof(chunk); ++i)
      chunk[i] = pattern(at + i);
    const hal_status_t status = jb_http_response_write(response, chunk, sizeof(chunk));
    if (status != HAL_OK)
      return status;
  }
  return HAL_OK;
}

static void start_server(const jb_http_server_config_t *limits, void *block, size_t size) {
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_init(&server, limits, block, size));
  TEST_ASSERT_EQUAL(
      HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/address", handle_address, NULL));
  TEST_ASSERT_EQUAL(
      HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_POST, "/address", handle_address, NULL));
  TEST_ASSERT_EQUAL(HAL_OK, jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/full", handle_full,
                                                 (void *)(uintptr_t)limits));
}

static size_t parts_allowed;

/* Windows takes an answer of any size in one call. Parts fill the buffers of
 * the connection on every system. */
static hal_status_t send_part(void *context, void *connection, const void *data, size_t length,
                              size_t *out_sent) {
  enum { PART = 65536 };
  if (parts_allowed == 0u)
    return HAL_EAGAIN;
  --parts_allowed;
  return jb_socket_transport.send(context, connection, data, length < PART ? length : PART,
                                  out_sent);
}

/* One client whose answer does not fit the buffers of the connection. */
static void start_large_server(void) {
  static jb_transport_t parts;
  static jb_http_server_config_t large;
  parts = jb_socket_transport;
  parts.send = send_part;
  large = config;
  large.transport = &parts;
  large.max_clients = 1u;
  large.max_response_body = LARGE_BODY;
  start_server(&large, large_memory, sizeof(large_memory));
}

void setUp(void) {
  const jb_net_endpoint_t local = loopback(0u);
  clock_offset = 0u;
  handler_calls = 0u;
  parts_allowed = SIZE_MAX;
  open_fixture_pool(&test_hooks);
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_transport_open(&transport, &fixture_pool, &local, 8u));
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(transport.listener, &server_port));
  start_server(&config, memory, sizeof(memory));
}

void tearDown(void) {
  jb_http_server_close_clients(&server);
  jb_socket_transport_close(&transport);
  assert_sockets_closed();
}

static size_t clients_served(void) {
  size_t count = 0u;
  for (size_t i = 0u; i < server.config->max_clients; ++i)
    count += server.clients[i].connection != NULL ? 1u : 0u;
  return count;
}

static void poll_until_served(size_t count) {
  const uint64_t started = jb_monotonic_ms();
  jb_http_server_poll(&server);
  while (clients_served() != count && time_left(started)) {
    jb_sleep_ms(1u);
    jb_http_server_poll(&server);
  }
  TEST_ASSERT_EQUAL(count, clients_served());
}

/* Poll until the only client has this many bytes of its request stored. */
static void poll_until_received(size_t length) {
  const uint64_t started = jb_monotonic_ms();
  while (server.clients[0].request_length != length && time_left(started))
    jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(length, server.clients[0].request_length);
}

/* Poll until the answer of the only client waits for a slow reader. */
static void poll_until_blocked(void) {
  size_t sent = 0u;
  const uint64_t started = jb_monotonic_ms();
  for (unsigned unchanged = 0u; unchanged < 20u && time_left(started);) {
    if (unchanged != 0u)
      jb_sleep_ms(1u);
    jb_http_server_poll(&server);
    unchanged = sent > 0u && sent == server.clients[0].response_sent ? unchanged + 1u : 0u;
    sent = server.clients[0].response_sent;
  }
  TEST_ASSERT_GREATER_THAN(0u, sent);
  TEST_ASSERT_LESS_THAN(server.clients[0].response_length, sent);
}

/* Poll and read until the server ends the connection; NUL-terminates answer. */
static hal_status_t read_answer(jb_socket_t *client, size_t step, size_t *out_length) {
  size_t length = 0u;
  hal_status_t status = HAL_EAGAIN;
  uint64_t started = jb_monotonic_ms();
  for (;;) {
    size_t received = 0u;
    jb_http_server_poll(&server);
    const size_t space = sizeof(answer) - 1u - length;
    status = jb_tcp_receive(client, answer + length, step < space ? step : space, 1u, &received);
    if (status == HAL_OK && received > 0u) {
      length += received;
      started = jb_monotonic_ms();
      continue;
    }
    if (status != HAL_EAGAIN && status != HAL_ETIMEOUT)
      break;
    TEST_ASSERT_TRUE_MESSAGE(time_left(started), "the server does not end the connection");
  }
  answer[length] = '\0';
  *out_length = length;
  return status;
}

static void expect_answer(jb_socket_t *client, const char *status_line, const char *body) {
  size_t length;
  TEST_ASSERT_EQUAL(HAL_OK, read_answer(client, 4096u, &length));
  TEST_ASSERT_EQUAL_STRING_LEN(status_line, answer, strlen(status_line));
  const char *split = strstr(answer, "\r\n\r\n");
  TEST_ASSERT_NOT_NULL(split);
  TEST_ASSERT_EQUAL_STRING(body, split + 4);
}

/* The body that handle_address() writes for this client. */
static void expect_address(jb_socket_t *client, const char *request_body) {
  char expected[96];
  uint16_t port;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(client, &port));
  (void)snprintf(expected, sizeof(expected), "127.0.0.1:%u %s", port, request_body);
  expect_answer(client, "HTTP/1.1 200 OK\r\n", expected);
}

static void expect_full_body(size_t length, size_t body) {
  char length_line[48];
  (void)snprintf(length_line, sizeof(length_line), "\r\nContent-Length: %lu\r\n",
                 (unsigned long)body);
  const char *split = strstr(answer, "\r\n\r\n");
  TEST_ASSERT_NOT_NULL(split);
  TEST_ASSERT_NOT_NULL(strstr(answer, length_line));
  const size_t head = (size_t)(split + 4 - answer);
  TEST_ASSERT_EQUAL(head + body, length);
  for (size_t i = 0u; i < body; ++i) {
    if (split[4u + i] != pattern(i))
      TEST_FAIL_MESSAGE("the body differs");
  }
}

static void test_request_and_answer(void) {
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_ADDRESS);
  expect_address(client, "");
  TEST_ASSERT_EQUAL(1u, handler_calls);
  TEST_ASSERT_EQUAL(0u, clients_served());
  jb_tcp_close(client);
}

static void test_slow_request(void) {
  static const char request[] = "POST /address HTTP/1.1\r\nContent-Length: 5\r\n\r\nhello";
  jb_socket_t *client = connect_client(server_port);
  for (size_t i = 0u; i < sizeof(request) - 1u; ++i) {
    const char byte[2] = {request[i], '\0'};
    TEST_ASSERT_EQUAL(0u, handler_calls);
    send_text(client, byte);
    if (i + 2u < sizeof(request))
      poll_until_received(i + 1u);
  }
  expect_address(client, "hello");
  TEST_ASSERT_EQUAL(1u, handler_calls);
  jb_tcp_close(client);
}

static void test_answer_over_the_firmware_limit(void) {
  size_t length;
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_FULL);
  TEST_ASSERT_EQUAL(HAL_OK, read_answer(client, 4096u, &length));
  expect_full_body(length, SMALL_BODY);
  jb_tcp_close(client);
}

static void test_slow_reader(void) {
  size_t length;
  start_large_server();
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_FULL);
  poll_until_blocked();
  TEST_ASSERT_EQUAL(HAL_OK, read_answer(client, 65536u, &length));
  expect_full_body(length, LARGE_BODY);
  TEST_ASSERT_EQUAL(1u, handler_calls);
  jb_tcp_close(client);
}

/* The requests overlap: every client has sent a part before one is answered. */
static void test_several_clients_at_once(void) {
  jb_socket_t *clients[CLIENTS];
  for (size_t i = 0u; i < COUNTOF(clients); ++i) {
    clients[i] = connect_client(server_port);
    send_text(clients[i], "POST /address HTTP/1.1\r\nContent-Length: 1\r\n");
    poll_until_served(i + 1u);
  }
  for (size_t i = COUNTOF(clients); i-- > 0u;) {
    const char body[2] = {(char)('0' + (int)i), '\0'};
    send_text(clients[i], "\r\n");
    send_text(clients[i], body);
    expect_address(clients[i], body);
    TEST_ASSERT_EQUAL(i, clients_served());
    jb_tcp_close(clients[i]);
  }
  TEST_ASSERT_EQUAL((unsigned)CLIENTS, handler_calls);
}

static void test_client_over_the_limit(void) {
  jb_socket_t *clients[CLIENTS];
  size_t length;
  for (size_t i = 0u; i < COUNTOF(clients); ++i) {
    clients[i] = connect_client(server_port);
    poll_until_served(i + 1u);
  }
  jb_socket_t *refused = connect_client(server_port);
  TEST_ASSERT_EQUAL(HAL_OK, read_answer(refused, 64u, &length));
  TEST_ASSERT_EQUAL(0u, length);
  TEST_ASSERT_EQUAL((unsigned)CLIENTS, clients_served());
  jb_tcp_close(refused);

  jb_tcp_close(clients[2]);
  poll_until_served(CLIENTS - 1u);
  clients[2] = connect_client(server_port);
  for (size_t i = 0u; i < COUNTOF(clients); ++i) {
    send_text(clients[i], GET_ADDRESS);
    expect_address(clients[i], "");
    jb_tcp_close(clients[i]);
  }
}

/* The client has sent everything and goes on reading. */
static int end_of_sending(const jb_socket_t *client) {
#ifdef _WIN32
  return shutdown((SOCKET)client->descriptor, SD_SEND);
#else
  return shutdown((int)client->descriptor, SHUT_WR);
#endif
}

/* As many connections as the server has places, all ended before it accepts
 * the first one. */
static void test_client_behind_ended_connections(void) {
  for (size_t i = 0u; i < CLIENTS; ++i)
    jb_tcp_close(connect_client(server_port));
  test_request_and_answer();
}

/* The request arrived, so the end of the client's side does not matter. */
static void test_request_sent_before_the_end(void) {
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_ADDRESS);
  TEST_ASSERT_EQUAL(0, end_of_sending(client));
  expect_address(client, "");
  jb_tcp_close(client);
}

static void test_client_leaves_during_the_request(void) {
  jb_socket_t *client = connect_client(server_port);
  send_text(client, "GET /address HTTP/1.1\r\nHo");
  poll_until_served(1u);
  jb_tcp_close(client);
  poll_until_served(0u);
  TEST_ASSERT_EQUAL(0u, handler_calls);
  test_request_and_answer();
}

/* The unread part of the answer makes this close reset the connection. */
static void test_client_leaves_during_the_answer(void) {
  start_large_server();
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_FULL);
  poll_until_blocked();
  jb_tcp_close(client);
  poll_until_served(0u);
  handler_calls = 0u;
  test_request_and_answer();
}

/* Neither the end of the client's side nor input behind the request cuts an
 * answer that takes many sends. */
static void test_client_gets_the_whole_answer(void) {
  for (int ends_its_side = 0; ends_its_side < 2; ++ends_its_side) {
    size_t length;
    start_large_server();
    jb_socket_t *client = connect_client(server_port);
    send_text(client, GET_FULL);
    poll_until_blocked();
    send_text(client, "\r\n");
    if (ends_its_side != 0)
      TEST_ASSERT_EQUAL(0, end_of_sending(client));
    TEST_ASSERT_EQUAL(HAL_OK, read_answer(client, 65536u, &length));
    expect_full_body(length, LARGE_BODY);
    jb_tcp_close(client);
  }
}

static void test_client_that_never_sends(void) {
  jb_socket_t *client = connect_client(server_port);
  poll_until_served(1u);
  clock_offset += FIRST_BYTE_MS / 2;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(1u, clients_served());
  clock_offset += FIRST_BYTE_MS / 2;
  expect_answer(client, "HTTP/1.1 408 Request Timeout\r\n", "Request Timeout\n");
  jb_tcp_close(client);
}

static void test_client_that_stops_sending(void) {
  jb_socket_t *client = connect_client(server_port);
  send_text(client, "GET /");
  poll_until_received(5u);
  clock_offset += IDLE_MS / 2;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(1u, clients_served());
  clock_offset += IDLE_MS / 2;
  expect_answer(client, "HTTP/1.1 408 Request Timeout\r\n", "Request Timeout\n");
  jb_tcp_close(client);
}

/* Bytes keep arriving, so only the limit for the whole request applies. */
static void test_request_that_takes_too_long(void) {
  enum { PAUSE_MS = IDLE_MS * 3 / 4, PAUSES = REQUEST_MS / PAUSE_MS };
  jb_socket_t *client = connect_client(server_port);
  send_text(client, "G");
  poll_until_received(1u);
  for (size_t i = 0u; i < PAUSES; ++i) {
    clock_offset += PAUSE_MS;
    send_text(client, "E");
    poll_until_received(i + 2u);
  }
  clock_offset += PAUSE_MS;
  expect_answer(client, "HTTP/1.1 408 Request Timeout\r\n", "Request Timeout\n");
  TEST_ASSERT_EQUAL(0u, handler_calls);
  jb_tcp_close(client);
}

/* Read what is left of an answer that the server gave up. */
static void expect_cut_answer(jb_socket_t *client) {
  size_t length;
  poll_until_served(0u);
  (void)read_answer(client, 65536u, &length);
  TEST_ASSERT_GREATER_THAN(0u, length);
  TEST_ASSERT_LESS_THAN(LARGE_BODY, length);
  jb_tcp_close(client);
}

static void test_client_that_stops_reading(void) {
  start_large_server();
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_FULL);
  poll_until_blocked();
  clock_offset += IDLE_MS / 2;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(1u, clients_served());
  clock_offset += IDLE_MS / 2;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(0u, clients_served());
  expect_cut_answer(client);
}

/* Read until the server has sent one more part. */
static void read_next_part(jb_socket_t *client) {
  parts_allowed = 1u;
  const size_t before = server.clients[0].response_sent;
  const uint64_t started = jb_monotonic_ms();
  while (server.clients[0].response_sent == before && time_left(started)) {
    size_t received;
    const hal_status_t status = jb_tcp_receive(client, answer, 65536u, 1u, &received);
    TEST_ASSERT_TRUE(status == HAL_OK || status == HAL_ETIMEOUT);
    jb_http_server_poll(&server);
  }
  TEST_ASSERT_GREATER_THAN(before, server.clients[0].response_sent);
}

/* The client keeps reading, so only the limit for the whole answer applies. */
static void test_answer_that_takes_too_long(void) {
  enum { PAUSE_MS = IDLE_MS * 3 / 4, PAUSES = RESPONSE_MS / PAUSE_MS };
  start_large_server();
  jb_socket_t *client = connect_client(server_port);
  send_text(client, GET_FULL);
  read_next_part(client);
  for (size_t i = 0u; i < PAUSES; ++i) {
    clock_offset += PAUSE_MS;
    read_next_part(client);
  }
  clock_offset += PAUSE_MS;
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(0u, clients_served());
  expect_cut_answer(client);
}

static void test_port_in_use(void) {
  jb_socket_transport_t second;
  const jb_net_endpoint_t local = loopback(server_port);
  memset(&second, 0xff, sizeof(second));
  TEST_ASSERT_EQUAL(HAL_EBUSY, jb_socket_transport_open(&second, &fixture_pool, &local, 1u));
  TEST_ASSERT_NULL(second.listener);
  jb_socket_transport_close(&second);
  test_request_and_answer();
}

static void test_restart_on_the_same_port(void) {
  const jb_net_endpoint_t local = loopback(server_port);
  test_request_and_answer();
  jb_socket_transport_close(&transport);
  jb_socket_transport_close(&transport);
  jb_http_server_poll(&server);
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_transport_open(&transport, &fixture_pool, &local, 1u));
  handler_calls = 0u;
  test_request_and_answer();
}

static void test_transport_open_failures(void) {
  jb_socket_transport_t second;
  jb_socket_t *others[FIXTURE_SOCKETS - 1];
  const jb_net_endpoint_t local = loopback(0u);
  jb_net_endpoint_t bad = local;
  bad.addr_len = 3u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_transport_open(NULL, &fixture_pool, &local, 1u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_transport_open(&second, NULL, &local, 1u));
  TEST_ASSERT_NULL(second.listener);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_transport_open(&second, &fixture_pool, NULL, 1u));
  TEST_ASSERT_NULL(second.listener);
  TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_socket_transport_open(&second, &fixture_pool, &bad, 1u));
  TEST_ASSERT_NULL(second.listener);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_transport_open(&second, &fixture_pool, &local, 0u));
  TEST_ASSERT_NULL(second.listener);
  jb_socket_transport_close(NULL);

  for (size_t i = 0u; i < COUNTOF(others); ++i)
    TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &others[i]));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_socket_transport_open(&second, &fixture_pool, &local, 1u));
  TEST_ASSERT_NULL(second.listener);
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    jb_udp_close(others[i]);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_request_and_answer);
  RUN_TEST(test_slow_request);
  RUN_TEST(test_answer_over_the_firmware_limit);
  RUN_TEST(test_slow_reader);
  RUN_TEST(test_several_clients_at_once);
  RUN_TEST(test_client_over_the_limit);
  RUN_TEST(test_client_behind_ended_connections);
  RUN_TEST(test_request_sent_before_the_end);
  RUN_TEST(test_client_leaves_during_the_request);
  RUN_TEST(test_client_leaves_during_the_answer);
  RUN_TEST(test_client_gets_the_whole_answer);
  RUN_TEST(test_client_that_never_sends);
  RUN_TEST(test_client_that_stops_sending);
  RUN_TEST(test_request_that_takes_too_long);
  RUN_TEST(test_client_that_stops_reading);
  RUN_TEST(test_answer_that_takes_too_long);
  RUN_TEST(test_port_in_use);
  RUN_TEST(test_restart_on_the_same_port);
  RUN_TEST(test_transport_open_failures);
  return UNITY_END();
}

#include "jb/endian.h"
#include "jb/websocket.h"
#include "memory_transport.h"
#include "unity.h"
#include <jb/array.h>
#include <stdio.h>
#include <string.h>

#define CLIENTS 3u
#define PAYLOAD 4u
#define REQUEST 300u
#define LARGE 65536u
#define STORAGE(n, p) JB_WEBSOCKET_MEMORY_SIZE(n, REQUEST, p, (p) + 8u)
#define TEXT JB_WEBSOCKET_MESSAGE_TEXT
#define BINARY JB_WEBSOCKET_MESSAGE_BINARY

static const char upgrade[] =
    "GET /ws HTTP/1.1\r\nHost: unit\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
    "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
static const uint8_t masked[] = {0x82, 0x84, 1, 2, 3, 4, 'a' ^ 1, 2, 'b' ^ 3, 'c' ^ 4};
static const uint8_t longer[] = {0x82, 0x85, 1, 2, 3, 4, 'a' ^ 1, 2, 'b' ^ 3, 'c' ^ 4, 'd' ^ 1};
static const uint8_t message[] = {'a', 0, 'b', 'c'};
static const uint8_t answer[] = {0x82, 4, 'a', 0, 'b', 'c'};
static const uint8_t large_payload[LARGE] = {0};

typedef struct {
  memory_network_t network;
  jb_websocket_config_t config;
  jb_websocket_t server;
  memory_connection_t *opening;
  unsigned connects, messages, disconnects;
  jb_websocket_client_t client;
  uint16_t code;
} fixture_t;

static fixture_t first, second;
static _Alignas(void *) unsigned char memory[STORAGE(CLIENTS, PAYLOAD)];
static _Alignas(void *) unsigned char large_memory[STORAGE(1u, LARGE)];
static jb_transport_t transport;

/* A single byte per call makes every possible prefix a failure point. */
static struct {
  size_t step, calls;
  bool full_after_byte;
  hal_status_t status;
} fault;

static hal_status_t write_step(void *context, void *connection, const void *data, size_t length,
                               size_t *sent) {
  if (fault.full_after_byte) {
    TEST_ASSERT_GREATER_THAN_size_t(0u, length);
    TEST_ASSERT_EQUAL(HAL_OK, memory_transport.send(context, connection, data, 1u, sent));
    return HAL_EAGAIN;
  }
  if (fault.step != 0u) {
    TEST_ASSERT_GREATER_THAN_size_t(0u, length);
    TEST_ASSERT_EQUAL_size_t(0u, *sent);
    if (++fault.calls == fault.step)
      return fault.status;
    length = 1u;
  }
  return memory_transport.send(context, connection, data, length, sent);
}

static void connected(jb_websocket_client_t id, void *user) {
  fixture_t *f = user;
  TEST_ASSERT_TRUE(jb_websocket_is_connected(&f->server, id));
  if (f->opening != NULL) {
    const memory_connection_t *c = f->opening;
    TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 101", c->sent, 12u);
    TEST_ASSERT_GREATER_OR_EQUAL_size_t(4u, c->sent_length);
    TEST_ASSERT_EQUAL_STRING("\r\n\r\n", c->sent + c->sent_length - 4u);
  }
  ++f->connects;
  f->client = id;
}

static void received(jb_websocket_client_t id, jb_websocket_message_type_t type,
                     const uint8_t *data, size_t length, void *user) {
  fixture_t *f = user;
  TEST_ASSERT_EQUAL_UINT8(f->client, id);
  TEST_ASSERT_EQUAL(BINARY, type);
  TEST_ASSERT_EQUAL_size_t(
      f->config.max_payload == PAYLOAD ? sizeof(message) : sizeof(message) + 1u, length);
  TEST_ASSERT_EQUAL_MEMORY("a\0bcd", data, length);
  ++f->messages;
}

static void disconnected(jb_websocket_client_t id, uint16_t code, void *user) {
  fixture_t *f = user;
  ++f->disconnects;
  f->client = id;
  f->code = code;
}

static void count_message(jb_websocket_client_t id, jb_websocket_message_type_t type,
                          const uint8_t *data, size_t length, void *user) {
  (void)id;
  (void)type;
  (void)data;
  (void)length;
  ++((fixture_t *)user)->messages;
}

static const jb_websocket_callbacks_t callbacks = {connected, received, disconnected, NULL};

static void start_with_frame(fixture_t *f, size_t clients, size_t payload, size_t frame,
                             void *storage, size_t bytes) {
  memory_network_reset(&f->network);
  f->config = (jb_websocket_config_t){.transport = &transport,
                                      .transport_context = &f->network,
                                      .path = "/ws",
                                      .max_clients = clients,
                                      .max_request = REQUEST,
                                      .max_payload = payload,
                                      .frame_capacity = frame,
                                      .finish_partial_frames = frame != payload + 8u,
                                      .first_byte_timeout_ms = 5u,
                                      .idle_timeout_ms = 7u,
                                      .handshake_timeout_ms = 12u};
  size_t needed;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_memory_size(&f->config, &needed));
  TEST_ASSERT_EQUAL_size_t(bytes, needed);
  memset(storage, 0xa5, bytes);
  memset(&f->server, 0xa5, sizeof(f->server));
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_init(&f->server, &f->config, storage, bytes));
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&f->server));
  f->connects = f->messages = f->disconnects = 0u;
  f->opening = NULL;
  static jb_websocket_callbacks_t copy;
  copy = callbacks;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&f->server, &copy, f));
  copy = (jb_websocket_callbacks_t){0};
}

static void start(fixture_t *f, size_t clients, size_t payload, void *storage, size_t bytes) {
  start_with_frame(f, clients, payload, payload + 8u, storage, bytes);
}

static void stop(fixture_t *f) {
  jb_websocket_close_clients(&f->server);
  for (size_t i = 0u; i < f->network.used; ++i)
    TEST_ASSERT_FALSE(f->network.connections[i].open);
}

void setUp(void) {
  transport = memory_transport;
  transport.send = write_step;
  fault.step = 0u;
  fault.full_after_byte = false;
  start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
}

void tearDown(void) { stop(&first); }

static memory_connection_t *queue_client(fixture_t *f) {
  return memory_connect(&f->network, upgrade, sizeof(upgrade) - 1u);
}

static memory_connection_t *open_client(fixture_t *f) {
  const unsigned before = f->connects;
  memory_connection_t *c = queue_client(f);
  f->opening = c;
  jb_websocket_poll(&f->server);
  f->opening = NULL;
  TEST_ASSERT_EQUAL_UINT(before + 1u, f->connects);
  TEST_ASSERT_TRUE(c->open);
  c->sent_length = 0u;
  c->sent[0] = '\0';
  return c;
}

static void expect_sent(const memory_connection_t *c, const void *bytes, size_t length) {
  TEST_ASSERT_EQUAL_size_t(length, c->sent_length);
  if (length != 0u)
    TEST_ASSERT_EQUAL_MEMORY(bytes, c->sent, length);
}

#define REJECTION(status) "HTTP/1.1 " status "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"

static void expect_response(const memory_connection_t *c, const char *response) {
  expect_sent(c, response, strlen(response));
}

static hal_status_t send_message(fixture_t *f) {
  return jb_websocket_send(&f->server, f->client, BINARY, message, sizeof(message));
}

static void test_instances_keep_separate_limits_messages_and_clients(void) {
  memory_connection_t *a = open_client(&first);
  memory_client_sends(a, masked, 3u);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_UINT(0u, first.messages);
  start(&second, 1u, LARGE, large_memory, sizeof(large_memory));
  memory_connection_t *b = open_client(&second);
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_websocket_send(&first.server, first.client, BINARY,
                                                     large_payload, PAYLOAD + 1u));
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_websocket_send(&second.server, second.client, BINARY, large_payload, LARGE));
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_send(&second.server, second.client, BINARY, large_payload,
                                              PAYLOAD + 1u));
  static const uint8_t expected[] = {0x82, 5, 0, 0, 0, 0, 0};
  expect_sent(b, expected, sizeof(expected));
  expect_sent(a, NULL, 0u);
  memory_client_sends(b, longer, sizeof(longer));
  jb_websocket_poll(&second.server);
  TEST_ASSERT_EQUAL_UINT(1u, second.messages);
  TEST_ASSERT_EQUAL_UINT(0u, first.messages);
  memory_client_sends(a, masked + 3u, sizeof(masked) - 3u);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_UINT(1u, first.messages);
  TEST_ASSERT_EQUAL(HAL_OK, send_message(&first));
  expect_sent(a, answer, sizeof(answer));
  memory_client_sends(a, longer, sizeof(longer));
  jb_websocket_poll(&first.server);
  TEST_ASSERT_FALSE(a->open);
  TEST_ASSERT_EQUAL_UINT(1u, first.messages);
  TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
  TEST_ASSERT_EQUAL_UINT16(1009u, first.code);
  TEST_ASSERT_TRUE(b->open);
  TEST_ASSERT_EQUAL_UINT(0u, second.disconnects);
  stop(&second);
  TEST_ASSERT_EQUAL_UINT(1u, second.disconnects);
}

static void test_accept_retries_skips_ended_and_has_a_budget(void) {
  memory_connection_t *ended[CLIENTS + 2u];
  for (size_t i = 0u; i < COUNTOF(ended); ++i) {
    ended[i] = memory_connect(&first.network, NULL, 0u);
    ended[i]->connected = false;
  }
  memory_connection_t *waiting = queue_client(&first);
  first.network.accept_status = HAL_EIO;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_TRUE(ended[0]->pending);
  first.network.accept_status = HAL_OK;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_TRUE(ended[CLIENTS + 1u]->pending);
  TEST_ASSERT_TRUE(waiting->pending);
  jb_websocket_poll(&first.server);
  for (size_t i = 0u; i < COUNTOF(ended); ++i) {
    TEST_ASSERT_FALSE(ended[i]->pending);
    TEST_ASSERT_FALSE(ended[i]->open);
    expect_sent(ended[i], NULL, 0u);
  }
  TEST_ASSERT_EQUAL_UINT(1u, first.connects);
  TEST_ASSERT_TRUE(waiting->open);
}

static void test_pending_clients_use_slots_until_closed(void) {
  open_client(&first);
  memory_connection_t *pending = memory_connect(&first.network, "G", 1u);
  memory_connect(&first.network, NULL, 0u);
  memory_connection_t *busy = queue_client(&first);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_TRUE(pending->open);
  expect_response(busy, REJECTION("503 Service Unavailable"));
  TEST_ASSERT_FALSE(busy->open);
  TEST_ASSERT_EQUAL_size_t(1u, jb_websocket_client_count(&first.server));
  stop(&first);
  stop(&first);
  TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
  TEST_ASSERT_EQUAL_UINT16(1000u, first.code);
  open_client(&first);
}

/* Every client sends its last bytes and ends, then a new one asks for its place. */
static void test_client_that_ended_behind_its_bytes_makes_room(void) {
  const jb_websocket_callbacks_t counting = {connected, count_message, disconnected, NULL};
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &counting, &first));
  memory_connection_t *leaving[CLIENTS];
  for (size_t i = 0u; i < CLIENTS; ++i)
    leaving[i] = i == 0u ? memory_connect(&first.network, upgrade, 1u) : open_client(&first);
  memory_client_sends(leaving[0], upgrade + 1u, 1u);
  for (size_t i = 1u; i < CLIENTS; ++i)
    memory_client_sends(leaving[i], masked, sizeof(masked) - (i - 1u));
  for (size_t i = 0u; i < CLIENTS; ++i)
    leaving[i]->connected = false;
  const unsigned before = first.connects;
  memory_connection_t *next[CLIENTS];
  for (size_t i = 0u; i < CLIENTS; ++i)
    next[i] = queue_client(&first);
  jb_websocket_poll(&first.server);
  for (size_t i = 0u; i < CLIENTS; ++i) {
    TEST_ASSERT_FALSE(leaving[i]->open);
    TEST_ASSERT_TRUE(next[i]->open);
  }
  TEST_ASSERT_EQUAL_UINT(1u, first.messages);
  TEST_ASSERT_EQUAL_UINT(CLIENTS - 1u, first.disconnects);
  TEST_ASSERT_EQUAL_UINT16(1000u, first.code);
  TEST_ASSERT_EQUAL_UINT(before + CLIENTS, first.connects);
}

static void test_receive_retries_each_byte_of_a_frame(void) {
  memory_connection_t *c = open_client(&first);
  for (size_t i = 0; i < COUNTOF(masked); ++i) {
    memory_client_sends(c, masked + i, 1u);
    c->receive_status = HAL_EAGAIN;
    jb_websocket_poll(&first.server);
    TEST_ASSERT_EQUAL_UINT(0u, first.messages);
    TEST_ASSERT_TRUE(c->open);
    c->receive_status = HAL_OK;
    jb_websocket_poll(&first.server);
  }
  TEST_ASSERT_EQUAL_UINT(1u, first.messages);
  TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
}

static void test_receive_errors_before_and_after_upgrade(void) {
  memory_connection_t *c = queue_client(&first);
  c->receive_status = HAL_EAGAIN;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_TRUE(c->open);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&first.server));
  c->receive_status = HAL_EIO;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_FALSE(c->open);
  expect_sent(c, NULL, 0u);
  TEST_ASSERT_EQUAL_UINT(0u, first.connects);
  TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
  for (unsigned i = 0u; i < 2u; ++i) {
    c = open_client(&first);
    if (i == 0u) {
      c->receive_status = HAL_EIO;
    } else {
      c->connected = false;
      TEST_ASSERT_FALSE(jb_websocket_is_connected(&first.server, first.client));
      TEST_ASSERT_EQUAL(HAL_ESTATE, send_message(&first));
    }
    jb_websocket_poll(&first.server);
    TEST_ASSERT_FALSE(c->open);
    TEST_ASSERT_EQUAL_UINT(i + 1u, first.disconnects);
    TEST_ASSERT_EQUAL_UINT16(1000u, first.code);
    TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&first.server));
    TEST_ASSERT_EQUAL(HAL_ENOENT, send_message(&first));
  }
  open_client(&first);
}

static void break_writes(bool handshake, hal_status_t error) {
  for (size_t step = 1u;; ++step) {
    stop(&first);
    start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
    memory_connection_t *c = handshake ? queue_client(&first) : open_client(&first);
    fault.step = step;
    fault.calls = 0u;
    fault.status = error;
    hal_status_t result = HAL_OK;
    if (handshake) {
      first.opening = c;
      jb_websocket_poll(&first.server);
      first.opening = NULL;
    } else {
      result = send_message(&first);
    }
    fault.step = 0u;
    TEST_ASSERT_EQUAL_size_t(step - 1u, c->sent_length);
    if (fault.calls < step) {
      TEST_ASSERT_GREATER_THAN_size_t(handshake ? 12u : sizeof(answer), step);
      TEST_ASSERT_EQUAL(HAL_OK, result);
      TEST_ASSERT_EQUAL_UINT(1u, first.connects);
      TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
      TEST_ASSERT_TRUE(c->open);
      if (!handshake)
        expect_sent(c, answer, sizeof(answer));
      break;
    }
    TEST_ASSERT_EQUAL_size_t(step, fault.calls);
    if (!handshake)
      expect_sent(c, answer, step - 1u);
    if (!handshake && step == 1u && (error == HAL_EAGAIN || error == HAL_OK)) {
      TEST_ASSERT_EQUAL(HAL_EAGAIN, result);
      TEST_ASSERT_TRUE(c->open);
      TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
    } else {
      TEST_ASSERT_FALSE(c->open);
      TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&first.server));
      TEST_ASSERT_EQUAL_UINT(handshake ? 0u : 1u, first.connects);
      TEST_ASSERT_EQUAL_UINT(handshake ? 0u : 1u, first.disconnects);
      if (!handshake) {
        TEST_ASSERT_EQUAL(HAL_EIO, result);
        TEST_ASSERT_EQUAL_UINT16(1006u, first.code);
      }
      c = open_client(&first);
    }
    TEST_ASSERT_EQUAL(HAL_OK, send_message(&first));
    expect_sent(c, answer, sizeof(answer));
  }
}

static void test_upgrade_needs_the_entire_response(void) {
  break_writes(true, HAL_EIO);
  break_writes(true, HAL_EAGAIN);
  break_writes(true, HAL_OK); /* No progress. */
}

static void test_partial_frames_and_retries(void) {
  break_writes(false, HAL_EIO);
  break_writes(false, HAL_EAGAIN);
  break_writes(false, HAL_ENOMEM);
  break_writes(false, HAL_OK);
}

static void test_broadcast_attempts_every_slot_and_keeps_first_error(void) {
  memory_connection_t *slot[CLIENTS] = {0};
  for (size_t i = 0u; i < COUNTOF(slot); ++i) {
    memory_connection_t *c = open_client(&first);
    TEST_ASSERT_LESS_THAN_size_t(COUNTOF(slot), first.client);
    TEST_ASSERT_NULL(slot[first.client]);
    slot[first.client] = c;
  }
  slot[0]->send_capacity = 0u;
  slot[1]->send_status = HAL_EIO;
  size_t count = 99u;
  TEST_ASSERT_EQUAL(
      HAL_EAGAIN, jb_websocket_broadcast(&first.server, BINARY, message, sizeof(message), &count));
  TEST_ASSERT_EQUAL_size_t(1u, count);
  TEST_ASSERT_TRUE(slot[0]->open);
  TEST_ASSERT_FALSE(slot[1]->open);
  TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
  TEST_ASSERT_EQUAL_UINT8(1u, first.client);
  TEST_ASSERT_EQUAL_UINT16(1006u, first.code);
  expect_sent(slot[0], NULL, 0u);
  expect_sent(slot[1], NULL, 0u);
  expect_sent(slot[2], answer, sizeof(answer));
  slot[0]->send_capacity = SIZE_MAX;
  slot[2]->sent_length = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_broadcast(&first.server, TEXT, NULL, 0u, NULL));
  expect_sent(slot[0], "\x81\0", 2u);
  expect_sent(slot[2], "\x81\0", 2u);
}

static void test_deadline_includes_check_after_accept(void) {
  first.network.now_ms = UINT32_MAX - 2u;
  memory_connection_t *client = queue_client(&first);
  client->first_check_delay_ms = first.config.first_byte_timeout_ms;
  jb_websocket_poll(&first.server);
  expect_response(client, REJECTION("408 Request Timeout"));
  TEST_ASSERT_FALSE(client->open);
  TEST_ASSERT_EQUAL_UINT(0u, first.connects);
}

static void test_deadlines_before_read_across_wrap(void) {
  static const struct {
    uint32_t first_at, next_at, deadline;
    size_t pieces;
  } cases[] = {{0u, 0u, 5u, 0u}, {2u, 0u, 9u, 1u}, {4u, 9u, 12u, 2u}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    for (uint32_t delta = 0u; delta < 3u; ++delta) {
      stop(&first);
      start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
      const uint32_t start_ms = UINT32_MAX - 3u;
      first.network.now_ms = start_ms;
      memory_connection_t *c = memory_connect(&first.network, NULL, 0u);
      jb_websocket_poll(&first.server);
      for (size_t j = 0u; j < cases[i].pieces; ++j) {
        first.network.now_ms = start_ms + (j == 0u ? cases[i].first_at : cases[i].next_at);
        memory_client_sends(c, upgrade + j, 1u);
        jb_websocket_poll(&first.server);
        TEST_ASSERT_TRUE(c->open);
      }
      first.network.now_ms = start_ms + cases[i].deadline - 1u;
      c->receives_nothing = true;
      jb_websocket_poll(&first.server);
      TEST_ASSERT_TRUE(c->open);
      memory_client_sends(c, upgrade + cases[i].pieces, sizeof(upgrade) - 1u - cases[i].pieces);
      first.network.now_ms += delta;
      jb_websocket_poll(&first.server);
      TEST_ASSERT_EQUAL_UINT(delta == 0u ? 1u : 0u, first.connects);
      TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
      if (delta == 0u) {
        TEST_ASSERT_TRUE(c->open);
        first.network.now_ms += 1000u;
        jb_websocket_poll(&first.server);
        TEST_ASSERT_TRUE(c->open);
      } else {
        TEST_ASSERT_FALSE(c->open);
        expect_response(c, REJECTION("408 Request Timeout"));
        open_client(&first);
      }
    }
  }
}

static void test_zero_disables_timeouts(void) {
  static jb_websocket_config_t config;
  config = first.config;
  config.first_byte_timeout_ms = config.handshake_timeout_ms = config.idle_timeout_ms = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_init(&first.server, &config, memory, sizeof(memory)));
  memory_connection_t *c = memory_connect(&first.network, NULL, 0u);
  jb_websocket_poll(&first.server);
  first.network.now_ms += UINT32_MAX / 2u;
  memory_client_sends(c, upgrade, 1u);
  jb_websocket_poll(&first.server);
  first.network.now_ms += UINT32_MAX / 2u;
  memory_client_sends(c, upgrade + 1u, sizeof(upgrade) - 2u);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_size_t(1u, jb_websocket_client_count(&first.server));
  TEST_ASSERT_EQUAL_UINT(0u, first.connects);
}

static memory_connection_t *closing, *pending;
static jb_websocket_client_t other;

static void send_from_connect(jb_websocket_client_t id, void *user) {
  connected(id, user);
  TEST_ASSERT_EQUAL(HAL_OK, send_message(&first));
  pending = memory_connect(&first.network, "G", 1u);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_TRUE(pending->pending);
}

static void close_from_message(jb_websocket_client_t id, jb_websocket_message_type_t type,
                               const uint8_t *data, size_t length, void *user) {
  received(id, type, data, length, user);
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_close(&first.server, id, 4001u));
  TEST_ASSERT_EQUAL_MEMORY(message, data, length);
}

static void close_from_disconnect(jb_websocket_client_t id, uint16_t code, void *user) {
  disconnected(id, code, user);
  if (id == other) {
    TEST_ASSERT_EQUAL_UINT16(1000u, code);
    return;
  }
  TEST_ASSERT_FALSE(closing->open);
  TEST_ASSERT_FALSE(jb_websocket_is_connected(&first.server, id));
  TEST_ASSERT_EQUAL_UINT16(4001u, code);
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_websocket_close(&first.server, id, code));
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_send(&first.server, other, TEXT, NULL, 0u));
  jb_websocket_close_clients(&first.server);
}

static void test_callbacks_can_send_and_close_without_recursive_poll(void) {
  memory_connection_t *a = open_client(&first);
  other = first.client;
  const jb_websocket_callbacks_t nested = {.on_connect = send_from_connect,
                                           .on_message = close_from_message,
                                           .on_disconnect = close_from_disconnect};
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &nested, &first));
  closing = queue_client(&first);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_UINT(2u, first.connects);
  TEST_ASSERT_GREATER_OR_EQUAL_size_t(sizeof(answer), closing->sent_length);
  TEST_ASSERT_EQUAL_MEMORY(answer, closing->sent + closing->sent_length - sizeof(answer),
                           sizeof(answer));
  closing->send_capacity = 1u;
  closing->sent_length = 0u;
  memory_client_sends(closing, masked, sizeof(masked));
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_UINT(1u, first.messages);
  TEST_ASSERT_EQUAL_UINT(2u, first.disconnects);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&first.server));
  TEST_ASSERT_FALSE(a->open);
  TEST_ASSERT_GREATER_OR_EQUAL_size_t(2u, a->sent_length);
  TEST_ASSERT_EQUAL_MEMORY("\x81\0", a->sent, 2u);
  expect_sent(closing, "\x88", 1u);
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, NULL, NULL));
  queue_client(&first);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_size_t(1u, jb_websocket_client_count(&first.server));
  stop(&first);
  TEST_ASSERT_EQUAL_UINT(2u, first.connects);
  TEST_ASSERT_EQUAL_UINT(2u, first.disconnects);
}

static void test_invalid_arguments_and_empty_broadcast(void) {
  jb_websocket_poll(NULL);
  jb_websocket_close_clients(NULL);
  TEST_ASSERT_FALSE(jb_websocket_is_connected(NULL, 0u));
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_set_callbacks(NULL, NULL, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_close(NULL, 0u, 1000u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_send(NULL, 0u, TEXT, NULL, 0u));
  static const jb_websocket_client_t beyond[] = {CLIENTS, UINT8_MAX};
  for (size_t i = 0u; i < COUNTOF(beyond); ++i) {
    TEST_ASSERT_FALSE(jb_websocket_is_connected(&first.server, beyond[i]));
    TEST_ASSERT_EQUAL(HAL_ENOENT, jb_websocket_close(&first.server, beyond[i], 1000u));
    TEST_ASSERT_EQUAL(HAL_ENOENT, jb_websocket_send(&first.server, beyond[i], TEXT, NULL, 0u));
  }
  size_t count = 77u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_broadcast(NULL, TEXT, NULL, 0u, &count));
  TEST_ASSERT_EQUAL_size_t(0u, count);
  count = 77u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_broadcast(&first.server, TEXT, NULL, 0u, &count));
  TEST_ASSERT_EQUAL_size_t(0u, count);
  static const struct {
    jb_websocket_message_type_t type;
    const char *data;
    size_t length;
    hal_status_t result;
  } cases[] = {{(jb_websocket_message_type_t)9, "", 0u, HAL_EINVAL},
               {TEXT, NULL, 1u, HAL_EINVAL},
               {BINARY, "abcde", PAYLOAD + 1u, HAL_EOVERFLOW}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    count = 77u;
    TEST_ASSERT_EQUAL(cases[i].result,
                      jb_websocket_broadcast(&first.server, cases[i].type, cases[i].data,
                                             cases[i].length, &count));
    TEST_ASSERT_EQUAL_size_t(0u, count);
  }
  memory_connection_t *c = open_client(&first);
  for (size_t i = 0u; i < COUNTOF(cases); ++i)
    TEST_ASSERT_EQUAL(cases[i].result, jb_websocket_send(&first.server, first.client, cases[i].type,
                                                         cases[i].data, cases[i].length));
  expect_sent(c, NULL, 0u);
  TEST_ASSERT_EQUAL(HAL_OK, send_message(&first));
}

static void expect_init_failure(const jb_websocket_config_t *config, hal_status_t error,
                                size_t offset, size_t bytes) {
  jb_websocket_t unused;
  unsigned char before[sizeof(unused)];
  _Alignas(void *) unsigned char storage[sizeof(memory) + 1u];
  memset(&unused, 0xa5, sizeof(unused));
  memcpy(before, &unused, sizeof(unused));
  memset(storage, 0x5a, sizeof(storage));
  TEST_ASSERT_EQUAL(error, jb_websocket_init(&unused, config, storage + offset, bytes));
  TEST_ASSERT_EQUAL_MEMORY(before, &unused, sizeof(unused));
  TEST_ASSERT_EACH_EQUAL_UINT8(0x5a, storage, sizeof(storage));
}

static void invalid_config(const jb_websocket_config_t *config, hal_status_t error) {
  size_t needed = 1u;
  TEST_ASSERT_EQUAL(error, jb_websocket_memory_size(config, &needed));
  TEST_ASSERT_EQUAL_size_t(0u, needed);
  expect_init_failure(config, error, 0u, sizeof(memory));
}

static void test_configuration_and_storage(void) {
  jb_websocket_t unused;
  const jb_websocket_config_t *valid = &first.config;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_init(NULL, valid, memory, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_init(&unused, valid, NULL, sizeof(memory)));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_websocket_memory_size(valid, NULL));
  invalid_config(NULL, HAL_EINVAL);
  expect_init_failure(valid, HAL_EINVAL, 1u, sizeof(memory));
  expect_init_failure(valid, HAL_ENOMEM, 0u, sizeof(memory) - 1u);
  jb_transport_t incomplete[6];
  for (size_t i = 0u; i < COUNTOF(incomplete); ++i)
    incomplete[i] = transport;
  incomplete[0].accept = NULL;
  incomplete[1].receive = NULL;
  incomplete[2].send = NULL;
  incomplete[3].is_connected = NULL;
  incomplete[4].close = NULL;
  incomplete[5].now_ms = NULL;
  jb_websocket_config_t changed = *valid;
  for (size_t i = 0u; i < COUNTOF(incomplete); ++i) {
    changed.transport = &incomplete[i];
    invalid_config(&changed, HAL_EINVAL);
  }
  jb_websocket_config_t bad[12];
  for (size_t i = 0u; i < COUNTOF(bad); ++i)
    bad[i] = *valid;
  bad[0].transport = NULL;
  bad[1].path = NULL;
  bad[2].path = "ws";
  bad[3].path = "/ws?a=b";
  bad[4].path = "";
  bad[5].max_clients = 0u;
  bad[6].max_clients = 256u;
  bad[7].max_request = 0u;
  bad[8].max_payload = 0u;
  bad[9].frame_capacity--;
  bad[10].finish_partial_frames = true;
  bad[11].finish_partial_frames = true;
  bad[11].frame_capacity = 2u * valid->max_payload + 11u;
  for (size_t i = 0u; i < COUNTOF(bad); ++i)
    invalid_config(&bad[i], HAL_EINVAL);
  changed = *valid;
  changed.max_request = SIZE_MAX;
  invalid_config(&changed, HAL_EOVERFLOW);
  changed.max_request = SIZE_MAX / 2u;
  invalid_config(&changed, HAL_EOVERFLOW);
  changed = *valid;
  changed.frame_capacity = SIZE_MAX;
  invalid_config(&changed, HAL_EOVERFLOW);
  changed.max_payload = SIZE_MAX - 7u;
  invalid_config(&changed, HAL_EOVERFLOW);
  changed = *valid;
  changed.max_payload = SIZE_MAX;
  invalid_config(&changed, HAL_EOVERFLOW);
  changed = *valid;
  changed.max_clients = 255u;
  changed.max_request = changed.max_payload = 1u;
  changed.frame_capacity = 9u;
  changed.transport_context = NULL;
  size_t needed;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_memory_size(&changed, &needed));
  TEST_ASSERT_EQUAL_size_t(JB_WEBSOCKET_MEMORY_SIZE(255u, 1u, 1u, 9u), needed);
  changed.finish_partial_frames = true;
  changed.frame_capacity = 14u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_memory_size(&changed, &needed));
}

static void test_upgrade_request_and_response(void) {
  static const char request[] =
      "GET /ws?id=5 HTTP/1.1\r\nuPgRaDe: WebSocket\r\nConnection: Keep-Alive, Upgrade\r\n"
      "Sec-WebSocket-Key:\tdGhlIHNhbXBsZSBub25jZQ== \r\nSec-WebSocket-Version: 13\r\n\r\n";
  static const char response[] =
      "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Accept: s3pPLMBiTxaQ9kYGzzhZRbK+xOo=\r\n\r\n";
  memory_connection_t *good = memory_connect(&first.network, request, sizeof(request) - 1u);
  memory_connection_t *bad = memory_connect(&first.network, "GET /ws HTTP/1.1\r\n\r\n", 20u);
  static const char missing[] = "GET /absent HTTP/1.1\r\n\r\n";
  memory_connection_t *absent = memory_connect(&first.network, missing, sizeof(missing) - 1u);
  jb_websocket_poll(&first.server);
  expect_sent(good, response, sizeof(response) - 1u);
  expect_response(bad, REJECTION("400 Bad Request\r\nSec-WebSocket-Version: 13"));
  expect_response(absent, REJECTION("404 Not Found"));
  TEST_ASSERT_EQUAL_UINT(1u, first.connects);
  TEST_ASSERT_EQUAL_UINT(0u, first.disconnects);
  TEST_ASSERT_FALSE(bad->open);
  TEST_ASSERT_FALSE(absent->open);
}

#define KEY_16 "0123456789abcdef"
#define HEADERS(upgrade_value, connection, key, version)                                           \
  "Upgrade: " upgrade_value "\r\nConnection: " connection "\r\nSec-WebSocket-Key: " key            \
  "\r\nSec-WebSocket-Version: " version "\r\n\r\n"
#define WRONG_VERSION "400 Bad Request\r\nSec-WebSocket-Version: 13"

static void expect_upgrade(const char *line, const char *headers, const char *refusal) {
  char request[REQUEST + 1u];
  const int length = snprintf(request, sizeof(request), "%s\r\n%s", line, headers);
  TEST_ASSERT_GREATER_THAN(0, length);
  TEST_ASSERT_LESS_THAN(sizeof(request), (size_t)length);
  stop(&first);
  start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
  const memory_connection_t *c = memory_connect(&first.network, request, (size_t)length);
  jb_websocket_poll(&first.server);
  char expected[96] = "HTTP/1.1 101 Switching Protocols\r\n";
  if (refusal != NULL)
    (void)snprintf(expected, sizeof(expected), REJECTION("%s"), refusal);
  TEST_ASSERT_EQUAL_STRING_LEN_MESSAGE(expected, c->sent, strlen(expected), request);
  TEST_ASSERT_EQUAL_MESSAGE(refusal == NULL, c->open, request);
  TEST_ASSERT_EQUAL_UINT(refusal == NULL ? 1u : 0u, first.connects);
}

static void test_upgrade_requirements(void) {
  static const char line[] = "GET /ws HTTP/1.1";
  const char *good = strstr(upgrade, "Upgrade:");
  static const struct {
    const char *line, *refusal;
  } lines[] = {{"GET /ws?a=b HTTP/1.1", NULL},
               {"get /ws HTTP/1.1", "404 Not Found"},
               {"GETS /ws HTTP/1.1", "404 Not Found"},
               {"POST /ws HTTP/1.1", "404 Not Found"},
               {"GET /w HTTP/1.1", "404 Not Found"},
               {"GET /ws/ HTTP/1.1", "404 Not Found"},
               {"GET /ws FTP/1.1", "400 Bad Request"},
               {"GET /ws HTTP", "400 Bad Request"},
               {"GET /ws HTTP/1.0", "400 Bad Request"},
               {"GET /ws HTTP/1.9", NULL},
               {"GET /ws HTTP/1.", "400 Bad Request"},
               {"GET /ws HTTP/1.1 ", "400 Bad Request"},
               {"GET /ws HTTP/1.:", "400 Bad Request"},
               {"GET /ws HTTP/2.1", "400 Bad Request"},
               {"GET /ws", "400 Bad Request"},
               {"GET /other", "400 Bad Request"},
               {"GET /other\rx HTTP/1.1", "400 Bad Request"},
               {"GET", "400 Bad Request"}};
  static const struct {
    const char *headers, *refusal;
  } headers[] = {
      {HEADERS("WebSocket", "upgrade", KEY_16, "13"), NULL},
      {HEADERS("h2c , websocket", "keep-alive,Upgrade\t, x", KEY_16, "13"), NULL},
      {HEADERS("h2c\r\nUpgrade: websocket", "a\r\nX: y\r\nConnection: Upgrade", KEY_16, "13"),
       NULL},
      {HEADERS("websocket", KEY_16 KEY_16 KEY_16 KEY_16 ", Upgrade", KEY_16, "13"), NULL},
      {": x\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"junk\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"X : y\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"X: y\r\n folded: z\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"X y: z\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"X: y\n" HEADERS("websocket", "Upgrade", KEY_16, "8"), "400 Bad Request"},
      {"X: y\r\r\n" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "Upgrade", KEY_16 KEY_16 KEY_16 "0123456789abcde", "13"), NULL},
      {HEADERS("websocket", "Upgrade", KEY_16 KEY_16 KEY_16 KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "Upgrade", " ", "13"), "400 Bad Request"},
      {"Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " KEY_16 "\r\n\r\n",
       WRONG_VERSION},
      {"Upgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Version: 13\r\n\r\n",
       "400 Bad Request"},
      {HEADERS("websocket2", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("h2c", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {"X-" HEADERS("websocket", "Upgrade", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "notupgraded", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "keep-alive, close", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "close\r\nConnection : Upgrade", KEY_16, "13"), "400 Bad Request"},
      {HEADERS("websocket", "Upgrade", KEY_16, "8"), WRONG_VERSION},
      {HEADERS("websocket", "Upgrade", KEY_16, "13, 8"), WRONG_VERSION},
      {HEADERS("websocket", "Upgrade", "", "8"), WRONG_VERSION},
      {HEADERS("h2c", "close", KEY_16, "14"), WRONG_VERSION},
      {"Sec-WebSocket-Key1: 1\r\nSec-WebSocket-Key2: 2\r\n\r\n", WRONG_VERSION},
      {"\r\n", WRONG_VERSION}};
  for (size_t i = 0u; i < COUNTOF(lines); ++i)
    expect_upgrade(lines[i].line, good, lines[i].refusal);
  for (size_t i = 0u; i < COUNTOF(headers); ++i)
    expect_upgrade(line, headers[i].headers, headers[i].refusal);
}

static void test_nul_in_the_request_gets_400(void) {
  char request[sizeof(upgrade)];
  memcpy(request, upgrade, sizeof(upgrade));
  *strstr(request, "unit") = '\0';
  const memory_connection_t *c = memory_connect(&first.network, request, sizeof(request) - 1u);
  jb_websocket_poll(&first.server);
  expect_response(c, REJECTION("400 Bad Request"));
  TEST_ASSERT_FALSE(c->open);
}

static void test_transport_lengths_beyond_the_request_close_the_client(void) {
  memory_connection_t *c = queue_client(&first);
  c->receive_excess = REQUEST;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT(0u, first.connects);
  c = open_client(&first);
  c->send_excess = 1u;
  TEST_ASSERT_EQUAL(HAL_EIO, send_message(&first));
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT16(1006u, first.code);
  c = open_client(&first);
  c->receive_excess = PAYLOAD + 8u;
  memory_client_sends(c, masked, 1u);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT16(1000u, first.code);
}

/* The client queues a masked frame with an all-zero mask. */
static void client_frame(memory_connection_t *c, uint8_t opcode, const void *data, size_t length) {
  const uint8_t head[6] = {(uint8_t)(0x80u | opcode), (uint8_t)(0x80u | length)};
  memory_client_sends(c, head, sizeof(head));
  memory_client_sends(c, data, length);
}

static void expect_close(const memory_connection_t *c, uint16_t reported, uint16_t sent) {
  const uint8_t frame[] = {0x88, sent != 0u ? 2u : 0u, jb_u16_msb(sent), jb_u16_lsb(sent)};
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT16(reported, first.code);
  expect_sent(c, frame, sent != 0u ? 4u : 2u);
}

static void test_only_permitted_codes_go_on_the_wire(void) {
  static const struct {
    uint16_t from, to;
    bool permitted;
  } ranges[] = {{0u, 999u, false},     {1000u, 1003u, true},  {1004u, 1006u, false},
                {1007u, 1014u, true},  {1015u, 2999u, false}, {3000u, 4999u, true},
                {5000u, 65535u, false}};
  for (size_t i = 0u; i < 2u * COUNTOF(ranges); ++i) {
    const uint16_t code = (i & 1u) != 0u ? ranges[i / 2u].to : ranges[i / 2u].from;
    const bool permitted = ranges[i / 2u].permitted;
    const uint8_t data[] = {jb_u16_msb(code), jb_u16_lsb(code)};
    start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
    memory_connection_t *c = open_client(&first);
    TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_close(&first.server, first.client, code));
    expect_close(c, code, permitted ? code : 0u);
    c = open_client(&first);
    client_frame(c, 8u, data, sizeof(data));
    jb_websocket_poll(&first.server);
    expect_close(c, permitted ? code : 1002u, permitted ? code : 1002u);
  }
}

static void test_invalid_utf8_closes_with_1007(void) {
  static const struct {
    uint8_t opcode;
    const char *data;
    size_t length;
    bool valid;
  } cases[] = {{1u, "\xc5\xbc\xc4\x87", 4u, true}, {1u, "a\0b", 3u, true},
               {1u, "a\xff", 2u, false},           {1u, "\xc0\x80", 2u, false},
               {1u, "\xed\xa0\x80", 3u, false},    {1u, "b\xc5", 2u, false},
               {2u, "\xff\xfe", 2u, true},         {8u, "\x03\xe8\xc5\xbc", 4u, true},
               {8u, "\x03\xe8\xff", 3u, false}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    static jb_websocket_callbacks_t counting;
    counting = (jb_websocket_callbacks_t){connected, count_message, disconnected, NULL};
    start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
    TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &counting, &first));
    memory_connection_t *c = open_client(&first);
    client_frame(c, cases[i].opcode, cases[i].data, cases[i].length);
    jb_websocket_poll(&first.server);
    const bool close = cases[i].opcode == 8u;
    TEST_ASSERT_EQUAL_UINT(cases[i].valid && !close ? 1u : 0u, first.messages);
    if (!cases[i].valid || close)
      expect_close(c, cases[i].valid ? 1000u : 1007u, cases[i].valid ? 1000u : 1007u);
    else
      TEST_ASSERT_TRUE(c->open);
    stop(&first);
  }
}

static void test_control_frames_and_back_pressure(void) {
  static const uint8_t ping[] = {0x89, 0x82, 1, 2, 3, 4, 'o' ^ 1, 'k' ^ 2};
  static const uint8_t pong[] = {0x8a, 2, 'o', 'k'};
  for (size_t cut = 0u; cut <= sizeof(pong); ++cut) {
    memory_connection_t *c = open_client(&first);
    c->send_capacity = cut;
    memory_client_sends(c, ping, sizeof(ping));
    jb_websocket_poll(&first.server);
    expect_sent(c, pong, cut);
    if (cut == 0u) {
      c->send_capacity = sizeof(pong);
      jb_websocket_poll(&first.server);
      expect_sent(c, NULL, 0u);
      memory_client_sends(c, ping, sizeof(ping));
      jb_websocket_poll(&first.server);
      expect_sent(c, pong, sizeof(pong));
    }
    if (cut > 0u && cut < sizeof(pong)) {
      TEST_ASSERT_FALSE(c->open);
      TEST_ASSERT_EQUAL_UINT16(1006u, first.code);
    } else {
      TEST_ASSERT_TRUE(c->open);
      jb_websocket_close_clients(&first.server);
    }
  }
}

static void test_close_code_exceeds_one_byte_payload(void) {
  start(&first, 1u, 1u, memory, STORAGE(1u, 1u));
  static const uint16_t codes[] = {4001u, 1006u};
  for (size_t i = 0u; i < COUNTOF(codes); ++i) {
    const memory_connection_t *local = open_client(&first);
    TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_close(&first.server, first.client, codes[i]));
    TEST_ASSERT_FALSE(local->open);
    expect_sent(local, NULL, 0u);
    TEST_ASSERT_EQUAL_UINT(i + 1u, first.disconnects);
    TEST_ASSERT_EQUAL_UINT16(codes[i], first.code);
  }

  static const uint8_t close_frame[] = {0x88, 0x82, 0, 0, 0, 0, 0x03, 0xe8};
  memory_connection_t *remote = open_client(&first);
  memory_client_sends(remote, close_frame, sizeof(close_frame));
  jb_websocket_poll(&first.server);
  TEST_ASSERT_FALSE(remote->open);
  expect_sent(remote, NULL, 0u);
  TEST_ASSERT_EQUAL_UINT(3u, first.disconnects);
  TEST_ASSERT_EQUAL_UINT16(1009u, first.code);
}

static void test_wire_close_codes(void) {
  static const struct {
    uint8_t frame[10];
    uint16_t code;
  } cases[] = {{{0x88, 0x82, 0, 0, 0, 0, 0x0f, 0xa1}, 4001u},
               {{0x88, 0x80}, 1000u},
               {{0x88, 0x81, 0, 0, 0, 0, 0x03, 0xe8}, 1002u},
               {{0x81, 0x00}, 1002u},
               {{0x82, 0xff}, 1009u},
               {{0x83, 0x80}, 1003u},
               {{0x01, 0x80}, 1002u},
               {{0x80, 0x80}, 1002u},
               {{0xc1, 0x80}, 1002u}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    start(&first, CLIENTS, PAYLOAD, memory, sizeof(memory));
    memory_connection_t *c = open_client(&first);
    memory_client_sends(c, cases[i].frame, sizeof(cases[i].frame));
    jb_websocket_poll(&first.server);
    TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
    expect_close(c, cases[i].code, cases[i].code);
  }
}

static void echo_text(jb_websocket_client_t id, jb_websocket_message_type_t type,
                      const uint8_t *data, size_t length, void *user) {
  fixture_t *f = user;
  ++f->messages;
  TEST_ASSERT_EQUAL(TEXT, type);
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_send(&f->server, id, type, data, length));
}

static void test_multiple_frames_and_extended_lengths(void) {
  static const uint8_t frames[] = {0x81, 0x81, 1, 2, 3, 4,       'a' ^ 1, 0x81,
                                   0x82, 1,    2, 3, 4, 'b' ^ 1, 'c' ^ 2};
  static const uint8_t expected[] = {0x81, 1, 'a', 0x81, 2, 'b', 'c'};
  const jb_websocket_callbacks_t echo = {connected, echo_text, disconnected, NULL};
  static _Alignas(void *) unsigned char space[STORAGE(1u, 256u)];
  start(&second, 1u, 256u, space, sizeof(space));
  jb_websocket_set_callbacks(&second.server, &echo, &second);
  memory_connection_t *c = open_client(&second);
  memory_client_sends(c, frames, sizeof(frames) - 1u);
  jb_websocket_poll(&second.server);
  TEST_ASSERT_EQUAL_UINT(1u, second.messages);
  memory_client_sends(c, frames + sizeof(frames) - 1u, 1u);
  jb_websocket_poll(&second.server);
  expect_sent(c, expected, sizeof(expected));
  c->sent_length = 0u;
  uint8_t frame[264] = {0x81, 0xfe, 0u, 0u, 1u, 2u, 3u, 4u};
  uint8_t answer_bytes[260] = {0x81, 126};
  for (size_t i = 0u; i < 256u; ++i) {
    answer_bytes[4u + i] = (uint8_t)(i & 127u);
    frame[8u + i] = answer_bytes[4u + i] ^ frame[4u + (i & 3u)];
  }
  static const uint16_t lengths[] = {126u, 127u, 256u};
  for (size_t i = 0u; i < COUNTOF(lengths); ++i) {
    c->sent_length = 0u;
    jb_store_be16(frame + 2, lengths[i]);
    jb_store_be16(answer_bytes + 2, lengths[i]);
    memory_client_sends(c, frame, 3u);
    jb_websocket_poll(&second.server);
    TEST_ASSERT_TRUE(c->open);
    TEST_ASSERT_EQUAL_size_t(0u, c->sent_length);
    memory_client_sends(c, frame + 3u, 5u + lengths[i]);
    jb_websocket_poll(&second.server);
    expect_sent(c, answer_bytes, 4u + lengths[i]);
    TEST_ASSERT_EQUAL_UINT(3u + i, second.messages);
  }
  /* A long control frame, a 64-bit length, whose mark is 127, and a length that
   * fits in seven bits. */
  static const char *const refused[] = {"\x89\xfe\x00\x7e", "\x81\xff\x00\x00", "\x81\xfe\x00\x7d"};
  for (size_t i = 0u; i < COUNTOF(refused); ++i) {
    memory_client_sends(c, refused[i], 4u);
    memory_client_sends(c, frame + 4, 129u);
    jb_websocket_poll(&second.server);
    TEST_ASSERT_FALSE(c->open);
    TEST_ASSERT_EQUAL_UINT16(i < 2u ? 1009u : 1002u, second.code);
    c = open_client(&second);
  }
  /* The mark of a 64-bit length is enough to refuse it. */
  memory_client_sends(c, refused[1], 2u);
  jb_websocket_poll(&second.server);
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT16(1009u, second.code);
  stop(&second);
}

static void close_all_again(jb_websocket_client_t id, uint16_t code, void *user) {
  fixture_t *f = user;
  disconnected(id, code, f);
  TEST_ASSERT_EQUAL_UINT16(1000u, code);
  TEST_ASSERT_FALSE(jb_websocket_is_connected(&f->server, id));
  jb_websocket_close_clients(&f->server);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&f->server));
  TEST_ASSERT_EQUAL_UINT(2u, f->disconnects);
  TEST_ASSERT_EQUAL(HAL_ENOENT, jb_websocket_send(&f->server, 1u, TEXT, "x", 1u));
}

static void test_nested_close_all_finishes_before_returning(void) {
  memory_connection_t *a = open_client(&first);
  memory_connection_t *b = open_client(&first);
  memory_connection_t *handshaking = memory_connect(&first.network, NULL, 0u);
  jb_websocket_poll(&first.server);
  const jb_websocket_callbacks_t nested = {.on_disconnect = close_all_again};
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &nested, &first));
  jb_websocket_close_clients(&first.server);
  TEST_ASSERT_FALSE(a->open);
  TEST_ASSERT_FALSE(b->open);
  TEST_ASSERT_FALSE(handshaking->open);
  TEST_ASSERT_EQUAL_UINT(2u, first.disconnects);
}

static void test_wire_limit_applies_when_a_broadcast_has_recipients(void) {
  start(&second, 1u, LARGE, large_memory, sizeof(large_memory));
  size_t count = 99u;
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_websocket_broadcast(&second.server, TEXT, large_payload, LARGE, &count));
  TEST_ASSERT_EQUAL_size_t(0u, count);
  memory_connection_t *client = open_client(&second);
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_websocket_broadcast(&second.server, TEXT, large_payload, LARGE, &count));
  TEST_ASSERT_EQUAL_size_t(0u, count);
  expect_sent(client, NULL, 0u);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_websocket_send(&second.server, second.client, BINARY, large_payload, 125u));
  TEST_ASSERT_EQUAL_size_t(127u, client->sent_length);
  TEST_ASSERT_EQUAL_UINT8(125u, client->sent[1]);
  client->sent_length = 0u;
  client->send_capacity = 4u;
  TEST_ASSERT_EQUAL(
      HAL_EIO, jb_websocket_send(&second.server, second.client, BINARY, large_payload, UINT16_MAX));
  expect_sent(client, "\x82\x7e\xff\xff", 4u);
  stop(&second);
}

static void test_upgrade_request_size_and_path_are_exact(void) {
  char request[REQUEST + 1u];
  const size_t prefix = sizeof(upgrade) - 5u;
  memcpy(request, upgrade, prefix);
  memset(request + prefix, ' ', sizeof(request) - prefix);
  memcpy(request + REQUEST - 4u, "\r\n\r\n", 4u);
  memory_connection_t *fits = memory_connect(&first.network, request, REQUEST);
  memory_connection_t *over = memory_connect(&first.network, request, sizeof(request));
  memcpy(request + 5u, "WS", 2u);
  memory_connection_t *other_path = memory_connect(&first.network, request, REQUEST);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_STRING_LEN("HTTP/1.1 101", fits->sent, 12u);
  expect_response(over, REJECTION("413 Payload Too Large"));
  expect_response(other_path, REJECTION("404 Not Found"));
  TEST_ASSERT_TRUE(fits->open);
  TEST_ASSERT_FALSE(over->open);
  TEST_ASSERT_FALSE(other_path->open);
  TEST_ASSERT_EQUAL_UINT(1u, first.connects);
}

static void test_ping_and_pong_stay_on_their_connection(void) {
  static const uint8_t frames[] = {0x8a, 0x80, 1, 2, 3, 4, 0x89, 0x81, 1, 2, 3, 4, 'x' ^ 1};
  memory_connection_t *a = open_client(&first);
  memory_connection_t *b = open_client(&first);
  memory_client_sends(b, frames, sizeof(frames));
  jb_websocket_poll(&first.server);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_size_t(2u, jb_websocket_client_count(&first.server));
  expect_sent(a, NULL, 0u);
  expect_sent(b, "\x8a\x01x", 3u);
}

static void poll_from_disconnect(jb_websocket_client_t id, uint16_t code, void *user) {
  fixture_t *f = user;
  disconnected(id, code, f);
  jb_websocket_poll(&f->server);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&f->server));
}

static void test_close_outside_poll_blocks_poll_from_disconnect(void) {
  const jb_websocket_callbacks_t nested = {connected, NULL, poll_from_disconnect, NULL};
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &nested, &first));
  open_client(&first);
  memory_connection_t *next = queue_client(&first);
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_close(&first.server, first.client, 4101u));
  TEST_ASSERT_TRUE(next->pending);
  TEST_ASSERT_EQUAL_UINT16(4101u, first.code);
  TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_UINT(2u, first.connects);
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, NULL, NULL));
}

static void test_back_pressure_with_accepted_bytes_closes_client(void) {
  memory_connection_t *client = open_client(&first);
  fault.full_after_byte = true;
  TEST_ASSERT_EQUAL(HAL_EIO, send_message(&first));
  expect_sent(client, answer, 1u);
  TEST_ASSERT_FALSE(client->open);
  TEST_ASSERT_EQUAL_UINT16(1006u, first.code);
  TEST_ASSERT_EQUAL_UINT(1u, first.disconnects);
}

static size_t receive_calls;

static hal_status_t count_receive(void *context, void *connection, void *buffer, size_t capacity,
                                  size_t *length) {
  ++receive_calls;
  return memory_transport.receive(context, connection, buffer, capacity, length);
}

static void test_poll_reads_each_client_once(void) {
  const jb_websocket_callbacks_t only_connect = {.on_connect = connected};
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_set_callbacks(&first.server, &only_connect, &first));
  memory_connection_t *c = open_client(&first);
  for (size_t i = 0u; i < 3u; ++i)
    memory_client_sends(c, masked, sizeof(masked));
  memory_connection_t *slow = memory_connect(&first.network, upgrade, 1u);
  transport.receive = count_receive;
  receive_calls = 0u;
  jb_websocket_poll(&first.server);
  TEST_ASSERT_EQUAL_size_t(2u, receive_calls);
  TEST_ASSERT_LESS_THAN_size_t(c->received_length, c->received_read);
  TEST_ASSERT_TRUE(c->open);
  TEST_ASSERT_TRUE(slow->open);
}

/* The transport refuses only the first call, so a frame that did not wait would go out. */
static void test_next_frame_waits_for_the_rest(void) {
  enum { FRAME = 2 * PAYLOAD + 12 };
  static _Alignas(
      void *) unsigned char space[JB_WEBSOCKET_MEMORY_SIZE(1u, REQUEST, PAYLOAD, FRAME)];
  static const hal_status_t refusals[] = {HAL_EAGAIN, HAL_EIO};
  for (size_t i = 0u; i < COUNTOF(refusals); ++i) {
    start_with_frame(&second, 1u, PAYLOAD, FRAME, space, sizeof(space));
    memory_connection_t *c = open_client(&second);
    c->send_capacity = 1u;
    TEST_ASSERT_EQUAL(HAL_OK, send_message(&second));
    c->send_capacity = SIZE_MAX;
    fault.step = 1u;
    fault.calls = 0u;
    fault.status = refusals[i];
    TEST_ASSERT_EQUAL(refusals[i], send_message(&second));
    expect_sent(c, answer, 1u);
    TEST_ASSERT_EQUAL(refusals[i] == HAL_EAGAIN, c->open);
    fault.step = 0u;
    stop(&second);
  }
}

/* The rest of the sent frame waits in the buffer that receives client frames. */
static void test_received_frames_leave_the_waiting_rest_intact(void) {
  enum { LENGTH = 300, FRAME = 2 * LENGTH + 12 };
  static _Alignas(void *) unsigned char space[JB_WEBSOCKET_MEMORY_SIZE(1u, REQUEST, LENGTH, FRAME)];
  const jb_websocket_callbacks_t counting = {connected, count_message, disconnected, NULL};
  uint8_t sent[LENGTH + 4] = {0x82, 126, 1u, 44u}, got[LENGTH + 8] = {0x82, 0xfe, 1u, 44u};
  memset(sent + 4, 's', LENGTH);
  memset(got + 8, 'r', LENGTH);
  start_with_frame(&second, 1u, LENGTH, FRAME, space, sizeof(space));
  jb_websocket_set_callbacks(&second.server, &counting, &second);
  memory_connection_t *c = open_client(&second);
  c->send_capacity = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_websocket_send(&second.server, 0u, BINARY, sent + 4, LENGTH));
  for (size_t i = 0u; i < 3u; ++i)
    memory_client_sends(c, got, sizeof(got));
  for (size_t i = 0u; i < 3u; ++i)
    jb_websocket_poll(&second.server);
  TEST_ASSERT_EQUAL_UINT(3u, second.messages);
  expect_sent(c, sent, 1u);
  c->send_capacity = SIZE_MAX;
  jb_websocket_poll(&second.server);
  expect_sent(c, sent, sizeof(sent));

  c->send_excess = 1u;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_websocket_send(&second.server, 0u, BINARY, sent + 4, LENGTH));
  TEST_ASSERT_FALSE(c->open);
  TEST_ASSERT_EQUAL_UINT16(1006u, second.code);
  stop(&second);
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_upgrade_request_and_response);
  RUN_TEST(test_upgrade_request_size_and_path_are_exact);
  RUN_TEST(test_ping_and_pong_stay_on_their_connection);
  RUN_TEST(test_close_outside_poll_blocks_poll_from_disconnect);
  RUN_TEST(test_back_pressure_with_accepted_bytes_closes_client);
  RUN_TEST(test_upgrade_requirements);
  RUN_TEST(test_nul_in_the_request_gets_400);
  RUN_TEST(test_transport_lengths_beyond_the_request_close_the_client);
  RUN_TEST(test_only_permitted_codes_go_on_the_wire);
  RUN_TEST(test_invalid_utf8_closes_with_1007);
  RUN_TEST(test_control_frames_and_back_pressure);
  RUN_TEST(test_wire_close_codes);
  RUN_TEST(test_close_code_exceeds_one_byte_payload);
  RUN_TEST(test_multiple_frames_and_extended_lengths);
  RUN_TEST(test_configuration_and_storage);
  RUN_TEST(test_invalid_arguments_and_empty_broadcast);
  RUN_TEST(test_instances_keep_separate_limits_messages_and_clients);
  RUN_TEST(test_accept_retries_skips_ended_and_has_a_budget);
  RUN_TEST(test_pending_clients_use_slots_until_closed);
  RUN_TEST(test_client_that_ended_behind_its_bytes_makes_room);
  RUN_TEST(test_receive_retries_each_byte_of_a_frame);
  RUN_TEST(test_receive_errors_before_and_after_upgrade);
  RUN_TEST(test_upgrade_needs_the_entire_response);
  RUN_TEST(test_partial_frames_and_retries);
  RUN_TEST(test_received_frames_leave_the_waiting_rest_intact);
  RUN_TEST(test_next_frame_waits_for_the_rest);
  RUN_TEST(test_poll_reads_each_client_once);
  RUN_TEST(test_broadcast_attempts_every_slot_and_keeps_first_error);
  RUN_TEST(test_deadline_includes_check_after_accept);
  RUN_TEST(test_deadlines_before_read_across_wrap);
  RUN_TEST(test_zero_disables_timeouts);
  RUN_TEST(test_callbacks_can_send_and_close_without_recursive_poll);
  RUN_TEST(test_nested_close_all_finishes_before_returning);
  RUN_TEST(test_wire_limit_applies_when_a_broadcast_has_recipients);
  return UNITY_END();
}

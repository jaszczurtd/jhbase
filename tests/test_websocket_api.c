#include "jb/array.h"
#include "jb/endian.h"
#include "jb/websocket.h"
#include "memory_transport.h"
#include "unity.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

enum { OP_TEXT = 1, OP_BINARY = 2, OP_CLOSE = 8, OP_PING = 9, OP_PONG = 10 };

#define CLIENTS 3u
#define REQUEST 512u
#define PAYLOAD 130u /* Above 125, so the longest frame has a 16-bit length. */
#define FRAME_KEEPS (2u * PAYLOAD + 12u)
#define IDLE 1000u
#define HALF (IDLE / 2u)
#define NO_CLIENT UINT8_MAX
#define GUARD 0xA5u
#define KEY "dGhlIHNhbXBsZSBub25jZQ=="
#define LONGEST_KEY "abcdefghijklmnopqrstuabcdefghijklmnopqrstuabcdefghijklmnopqrstu"
#define VERSION "Sec-WebSocket-Version: 13"
#define ACCEPT "s3pPLMBiTxaQ9kYGzzhZRbK+xOo="
#define HEADERS                                                                                    \
  "Host: unit\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " KEY             \
  "\r\n" VERSION "\r\n"
#define REFUSED(status) "HTTP/1.1 " status "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n"

typedef void (*action_t)(jb_websocket_client_t client);

typedef struct {
  char text[512];
  size_t length;
} text_t;

static const char request[] = "GET /ws HTTP/1.1\r\n" HEADERS "\r\n";
static union {
  void *alignment;
  uint8_t bytes[JB_WEBSOCKET_MEMORY_SIZE(CLIENTS, REQUEST, PAYLOAD, FRAME_KEEPS) + 16u];
} memory;
static size_t memory_size;
static uint8_t message[PAYLOAD + 1u]; /* Every message in both directions is its prefix. */
static memory_network_t network, baseline;
static jb_websocket_config_t config, active; /* A test edits config, the server borrows active. */
static jb_websocket_t server;
static uint32_t start_ms;
static size_t case_number, case_part;

/* "?" upgrade, "+" connect, "t5" or "b5" message with its length, "-1000" disconnect. */
static text_t events, baseline_events;
static bool connected[256], closing_all;
static unsigned known_pings[MEMORY_CONNECTIONS];
static const jb_websocket_request_t *current_request;
static hal_status_t upgrade_status;

static struct {
  action_t action;
  unsigned step, calls; /* The callback with this number runs the action. */
} hook;

static struct {
  unsigned step, calls; /* The transport call with this number breaks. */
  hal_status_t status;  /* Any error other than HAL_EAGAIN also loses the connection. */
  size_t room;          /* Bytes the connection still takes before the next poll. */
  uint32_t delay_ms;
  size_t chunk;       /* Most bytes taken by one send call. */
  bool full_is_again; /* A send that fills the buffer returns HAL_EAGAIN with its bytes. */
  bool listener_closed;
} fault;

static void append(text_t *text, const char *format, ...) {
  const size_t left = sizeof(text->text) - text->length;
  va_list arguments;
  va_start(arguments, format);
  const int written = vsnprintf(text->text + text->length, left, format, arguments);
  va_end(arguments);
  TEST_ASSERT_TRUE(written >= 0 && (size_t)written < left);
  text->length += (size_t)written;
}

static const char *numbered(const char *format, size_t value) {
  static text_t text;
  text.length = 0u;
  append(&text, format, value);
  return text.text;
}

static void expect_events(const char *expected) {
  TEST_ASSERT_EQUAL_STRING(expected, events.text);
  memset(&events, 0, sizeof(events));
}

/* Count a transport call and break the chosen one. */
static void step(void *connection) {
  memory_connection_t *client = (memory_connection_t *)connection;
  if (++fault.calls != fault.step)
    return;
  network.now_ms += fault.delay_ms;
  if (client == NULL) {
    network.accept_status = fault.status;
    return;
  }
  client->receive_status = client->send_status = fault.status;
  client->send_capacity = fault.room;
  client->connected = fault.status == HAL_OK || fault.status == HAL_EAGAIN;
  if (!client->connected)
    client->received_read = client->received_length;
}

static hal_status_t step_accept(void *context, void **connection, jb_net_endpoint_t *remote) {
  TEST_ASSERT_FALSE(fault.listener_closed);
  step(NULL);
  return memory_transport.accept(context, connection, remote);
}

static hal_status_t step_receive(void *context, void *connection, void *buffer, size_t capacity,
                                 size_t *length) {
  step(connection);
  return memory_transport.receive(context, connection, buffer, capacity, length);
}

static hal_status_t step_send(void *context, void *connection, const void *data, size_t length,
                              size_t *sent) {
  const memory_connection_t *client = (const memory_connection_t *)connection;
  step(connection);
  const hal_status_t status = memory_transport.send(
      context, connection, data, length < fault.chunk ? length : fault.chunk, sent);
  const bool again = fault.full_is_again && client->send_capacity == 0u;
  return again && status == HAL_OK ? HAL_EAGAIN : status;
}

static bool step_is_connected(void *context, void *connection) {
  step(connection);
  return memory_transport.is_connected(context, connection);
}

static void step_close(void *context, void *connection) {
  step(connection);
  memory_transport.close(context, connection);
}

static uint32_t step_now_ms(void *context) {
  step(NULL);
  return memory_transport.now_ms(context);
}

static const jb_transport_t transport = {step_accept,       step_receive, step_send,
                                         step_is_connected, step_close,   step_now_ms};

static void run_hook(jb_websocket_client_t client, const void *user) {
  TEST_ASSERT_EQUAL_PTR(&server, user);
  if (++hook.calls == hook.step)
    hook.action(client);
}

static void on_connect(jb_websocket_client_t client, void *user) {
  TEST_ASSERT_TRUE(client < active.max_clients && !connected[client]);
  connected[client] = true;
  append(&events, "+ ");
  run_hook(client, user);
}

static void on_message(jb_websocket_client_t client, jb_websocket_message_type_t type,
                       const uint8_t *data, size_t length, void *user) {
  TEST_ASSERT_TRUE(connected[client]);
  append(&events, type == JB_WEBSOCKET_MESSAGE_TEXT ? "t%zu " : "b%zu ", length);
  run_hook(client, user);
  if (length != 0u) /* After the hook, because data stays valid until this function returns. */
    TEST_ASSERT_EQUAL_MEMORY(message, data, length);
}

static void on_disconnect(jb_websocket_client_t client, uint16_t code, void *user) {
  TEST_ASSERT_TRUE(connected[client] && (!closing_all || code == 1000u));
  connected[client] = false;
  append(&events, "-%u ", (unsigned)code);
  run_hook(client, user);
}

static hal_status_t on_upgrade(const jb_websocket_request_t *upgrade, void *user) {
  append(&events, "?");
  current_request = upgrade;
  run_hook(NO_CLIENT, user);
  return upgrade_status;
}

static bool wire_code(size_t code) {
  return (code >= 1000u && code <= 1003u) || (code >= 1007u && code <= 1014u) ||
         (code >= 3000u && code <= 4999u);
}

static bool is_upgraded(const memory_connection_t *client) {
  return strncmp(client->sent, "HTTP/1.1 101", 12u) == 0 && strstr(client->sent, "\r\n\r\n");
}

/* Check the frames sent to a client and describe them, for example "t5 ping close1000 cut ".
 * The transport clears the bytes after the last one, so the header of a cut frame can be read. */
static const char *frames(const memory_connection_t *client) {
  static const char *const names[16] = {NULL, "t%zu ", "b%zu ",     NULL,    NULL,      NULL,
                                        NULL, NULL,    "close%zu ", "ping ", "pong%zu "};
  static text_t text;
  const uint8_t *frame = (const uint8_t *)client->sent;
  const uint8_t *end = frame + client->sent_length;
  bool closed = false;
  memset(&text, 0, sizeof(text));
  frame = is_upgraded(client) ? (const uint8_t *)strstr(client->sent, "\r\n\r\n") + 4 : end;
  while (frame < end) {
    const unsigned opcode = frame[0] & 0x0Fu;
    const bool extended = frame[1] == 126u;
    const uint8_t *data = frame + (extended ? 4 : 2);
    const size_t length = extended ? jb_load_be16(frame + 2) : frame[1];
    const size_t code = opcode == OP_CLOSE && length != 0u ? jb_load_be16(data) : 1000u;
    TEST_ASSERT_TRUE(!closed && frame[0] >> 4u == 8u && names[opcode] != NULL && length <= PAYLOAD);
    closed = opcode == OP_CLOSE;
    frame = data + length;
    if (!closed && opcode != OP_PING && data < end)
      TEST_ASSERT_EQUAL_MEMORY(message, data, (size_t)((frame < end ? frame : end) - data));
    if (frame > end) {
      append(&text, "cut ");
      continue;
    }
    TEST_ASSERT_TRUE(wire_code(code) && extended == (length > 125u) && (!closed || length != 1u));
    append(&text, closed && length == 0u ? "close " : names[opcode], closed ? code : length);
  }
  return text.text;
}

static void expect_frames(const memory_connection_t *client, const char *expected) {
  TEST_ASSERT_EQUAL_STRING(expected, frames(client));
}

static void start(void) {
  static const jb_websocket_callbacks_t callbacks = {on_connect, on_message, on_disconnect,
                                                     on_upgrade};
  memory_network_reset(&network);
  network.now_ms = start_ms;
  memset(&events, 0, sizeof(events));
  memset(connected, 0, sizeof(connected));
  memset(known_pings, 0, sizeof(known_pings));
  memset(&hook, 0, sizeof(hook));
  memset(&fault, 0, sizeof(fault));
  fault.chunk = SIZE_MAX;
  closing_all = false;
  upgrade_status = HAL_OK;
  active = config;
  memset(&memory, GUARD, sizeof(memory));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_memory_size(&active, &memory_size));
  TEST_ASSERT_LESS_THAN_size_t(sizeof(memory.bytes), memory_size);
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_init(&server, &active, memory.bytes, memory_size));
  TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_set_callbacks(&server, &callbacks, &server));
}

static void finish(void) {
  hook.step = 0u;
  fault.step = 0u;
  network.accept_status = HAL_OK;
  jb_websocket_close_clients(&server);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&server));
  TEST_ASSERT_EACH_EQUAL_HEX8(0u, connected, sizeof(connected));
  for (size_t i = 0u; i < network.used; ++i) {
    TEST_ASSERT_FALSE(network.connections[i].open);
    (void)frames(&network.connections[i]);
  }
  TEST_ASSERT_EACH_EQUAL_HEX8(GUARD, memory.bytes + memory_size,
                              sizeof(memory.bytes) - memory_size);
}

static void begin_case(size_t number, size_t part) {
  finish();
  case_number = number;
  case_part = part;
  start();
}

void setUp(void) {
  const jb_websocket_config_t defaults = {&transport,  &network, "/ws", 1u, REQUEST, PAYLOAD,
                                          FRAME_KEEPS, 0u,       0u,    0u, IDLE,    true};
  config = defaults;
  start_ms = 0u;
  case_number = case_part = 0u;
  for (size_t i = 0u; i < sizeof(message); ++i)
    message[i] = (uint8_t)('a' + i % 26u);
  start();
}

/* A failed check may have left the server inside a callback, so nothing more runs then. */
void tearDown(void) {
  if (Unity.CurrentTestFailed)
    printf("Failed in case %zu, part %zu\n", case_number, case_part);
  else
    finish();
}

static void poll_after(uint32_t ms) {
  network.now_ms += ms;
  jb_websocket_poll(&server);
  fault.listener_closed = false;
}

static memory_connection_t *connect_client(void) {
  return memory_connect(&network, request, sizeof(request) - 1u);
}

static memory_connection_t *open_client(void) {
  const size_t count = jb_websocket_client_count(&server);
  memory_connection_t *client = connect_client();
  poll_after(0u);
  TEST_ASSERT_TRUE(is_upgraded(client));
  TEST_ASSERT_EQUAL_size_t(count + 1u, jb_websocket_client_count(&server));
  memset(&events, 0, sizeof(events));
  return client;
}

static void client_frame(memory_connection_t *client, unsigned opcode, const void *data,
                         size_t length) {
  static const uint8_t mask[4] = {0x5Au, 0xC3u, 0x0Fu, 0x91u};
  uint8_t frame[PAYLOAD + 8u] = {(uint8_t)(0x80u | opcode)};
  const size_t start_of_mask = length > 125u ? 4u : 2u;
  uint8_t *payload = frame + start_of_mask + sizeof(mask);
  frame[1] = (uint8_t)(0x80u | (length > 125u ? 126u : length));
  if (length > 125u)
    jb_store_be16(frame + 2, (uint16_t)length);
  memcpy(frame + start_of_mask, mask, sizeof(mask));
  for (size_t i = 0u; i < length; ++i)
    payload[i] = ((const uint8_t *)data)[i] ^ mask[i % sizeof(mask)];
  memory_client_sends(client, frame, start_of_mask + sizeof(mask) + length);
}

/* Answer the new PINGs as a live client does and return their number. */
static unsigned answer_pings(memory_connection_t *client) {
  unsigned *known = &known_pings[client - network.connections];
  unsigned count = 0u;
  for (const char *ping = frames(client); (ping = strstr(ping, "ping")) != NULL; ++ping) {
    if (++count > *known)
      client_frame(client, OP_PONG, NULL, 0u);
  }
  const unsigned fresh = count - *known;
  *known = count;
  return fresh;
}

static hal_status_t send_text(size_t length) {
  return jb_websocket_send(&server, 0u, JB_WEBSOCKET_MESSAGE_TEXT, message, length);
}

static void run_in_callback(unsigned number, action_t action) {
  hook.calls = 0u;
  hook.step = number;
  hook.action = action;
}

static void close_this(jb_websocket_client_t client) {
  const hal_status_t expected = connected[client] ? HAL_OK : HAL_ENOENT;
  TEST_ASSERT_EQUAL_INT(expected, jb_websocket_close(&server, client, 4000u));
}

static void close_everything(jb_websocket_client_t client) {
  (void)client;
  closing_all = true;
  jb_websocket_close_clients(&server);
  closing_all = false;
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&server));
  fault.listener_closed = true;
}

static void poll_again(jb_websocket_client_t client) {
  (void)client;
  jb_websocket_poll(&server);
}

static void take_long(jb_websocket_client_t client) {
  (void)client;
  network.now_ms += 10u * IDLE;
}

static void talk(jb_websocket_client_t client) {
  (void)client;
  size_t sent = 0u;
  TEST_ASSERT_EQUAL_INT(
      HAL_OK, jb_websocket_broadcast(&server, JB_WEBSOCKET_MESSAGE_TEXT, message, 5u, &sent));
  TEST_ASSERT_EQUAL_size_t(jb_websocket_client_count(&server), sent);
}

static void check_before_reply(jb_websocket_client_t client) {
  (void)client;
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&server));
  TEST_ASSERT_EQUAL_size_t(0u, network.connections[network.used - 1u].sent_length);
}

static void test_silent_client_gets_ping_then_1006(void) {
  static const uint32_t cases[][3] = {
      /* Start of the clock, limit, delay of the poll that sends the PING. */
      {0u, IDLE, 0u},
      {0u, 1u, 0u},
      {0u, 2u, 0u},
      {0u, 3u, 0u},
      {0u, UINT32_MAX, 0u},
      {0u, IDLE, 100u * IDLE},
      {UINT32_MAX - HALF + 1u, IDLE, 0u},
      {UINT32_MAX - IDLE + 1u, IDLE, 0u}};
  for (size_t i = 0u; i < 2u * COUNTOF(cases); ++i) {
    const uint32_t *row = cases[i / 2u], half = row[1] / 2u + row[1] % 2u;
    start_ms = row[0];
    config.client_idle_timeout_ms = row[1];
    begin_case(i, 0u);
    memory_connection_t *client = open_client();
    client->receives_nothing = i % 2u != 0u;
    poll_after(half - 1u);
    expect_frames(client, "");
    poll_after(1u + row[2]);
    expect_frames(client, "ping ");
    poll_after(half - 1u);
    expect_frames(client, "ping ");
    expect_events("");
    poll_after(1u);
    expect_events("-1006 ");
    expect_frames(client, "ping ");
    TEST_ASSERT_FALSE(client->open);
  }
}

static void test_received_bytes_keep_a_client_open(void) {
  config.max_clients = 2u;
  for (size_t i = 0u; i < 2u; ++i) {
    start_ms = i == 0u ? 0u : UINT32_MAX - IDLE;
    begin_case(i, 0u);
    const memory_connection_t *dead = open_client();
    memory_connection_t *live = open_client();
    for (uint32_t cycle = 0u; cycle < 10u; ++cycle) {
      poll_after(HALF - 1u);
      TEST_ASSERT_EQUAL_UINT(0u, answer_pings(live));
      poll_after(1u);
      TEST_ASSERT_EQUAL_UINT(1u, answer_pings(live));
      poll_after(cycle * HALF); /* The waiting PONG counts at the limit and after it. */
    }
    TEST_ASSERT_FALSE(dead->open);
    expect_events("-1006 ");

    client_frame(live, OP_TEXT, message, 5u);
    const size_t all = live->received_length, sent = live->sent_length;
    for (live->received_length = live->received_read; live->received_length < all;) {
      ++live->received_length;
      poll_after(HALF - 1u);
    }
    expect_events("t5 ");
    TEST_ASSERT_EQUAL_size_t(sent, live->sent_length);
  }
}

static void test_limit_covers_only_silence_of_open_clients(void) {
  memory_connection_t *client = memory_connect(&network, request, 10u);
  for (unsigned i = 0u; i < 3u; ++i)
    poll_after(10u * IDLE);
  memory_client_sends(client, request + 10, sizeof(request) - 11u);
  poll_after(0u);
  expect_events("?+ ");
  expect_frames(client, "");

  config.client_idle_timeout_ms = 0u;
  begin_case(1u, 0u);
  client = open_client();
  for (unsigned i = 0u; i < 5u; ++i)
    poll_after(INT32_MAX);
  expect_events("");
  expect_frames(client, "");

  /* Frames from the server do not prove that the client is alive. */
  config.client_idle_timeout_ms = 20u;
  begin_case(2u, 0u);
  client = open_client();
  for (unsigned ms = 1u; ms <= 20u; ++ms) {
    TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(5u));
    poll_after(1u);
    TEST_ASSERT_EQUAL(ms < 20u, client->open);
  }
  expect_events("-1006 ");
  TEST_ASSERT_NOT_NULL(strstr(frames(client), "ping "));
}

static void test_ping_waits_for_room(void) {
  for (size_t i = 0u; i < 4u; ++i) {
    const bool room = i % 2u != 0u;
    begin_case(i, 0u);
    memory_connection_t *client = open_client();
    client->send_capacity = 0u;
    poll_after(i < 2u ? HALF : 100u * IDLE); /* The other half starts in this poll, even if late. */
    poll_after(HALF - 1u);
    expect_events("");
    client->send_capacity = PAYLOAD;
    if (room) { /* The PING goes out at last and the client gets a whole half. */
      poll_after(0u);
      poll_after(HALF - 1u);
      expect_events("");
    }
    poll_after(1u);
    expect_events("-1006 ");
    expect_frames(client, room ? "ping " : "");
  }
}

static void test_only_the_rest_of_a_frame_starts_the_half_again(void) {
  /* A new frame, then also its rest before the PING is due, then also while the PING waits. */
  for (size_t i = 0u; i < 3u; ++i) {
    begin_case(i, 0u);
    memory_connection_t *client = open_client();
    const size_t before = client->sent_length;
    network.now_ms += HALF - 1u;
    client->send_capacity = 1u;
    TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(PAYLOAD));
    for (size_t turn = 0u; turn < 10u * i; ++turn) {
      if (turn == 10u)
        poll_after(HALF);
      client->send_capacity = 1u;
      network.now_ms += IDLE; /* Late, but a poll sends the rest before it checks the time. */
      if (turn % 2u == 0u)
        poll_after(0u);
      else
        TEST_ASSERT_EQUAL_INT(HAL_EAGAIN, send_text(5u));
    }
    if (i < 2u)
      poll_after(i == 0u ? 1u : HALF);
    poll_after(HALF - 1u);
    expect_events("");
    poll_after(1u);
    expect_events("-1006 ");
    TEST_ASSERT_EQUAL_size_t(before + 1u + 10u * i, client->sent_length);
  }
}

static void test_upgrade_decision_and_stalled_reply(void) {
  static const hal_status_t decisions[] = {HAL_OK, HAL_NONE, HAL_EPERM, HAL_EAGAIN, HAL_IGNORED};
  for (size_t i = 0u; i < COUNTOF(decisions); ++i) {
    const bool accepted = decisions[i] == HAL_OK;
    size_t whole = 1u;
    for (size_t room = 0u; room < whole; ++room) {
      begin_case(i, room);
      upgrade_status = decisions[i];
      run_in_callback(1u, check_before_reply);
      memory_connection_t *client = connect_client();
      client->send_capacity = room;
      poll_after(0u);
      expect_events("?");
      TEST_ASSERT_EQUAL_size_t(room, client->sent_length);
      TEST_ASSERT_FALSE(client->open);
      client = connect_client();
      poll_after(0u);
      expect_events(accepted ? "?+ " : "?");
      TEST_ASSERT_EQUAL(accepted, client->open);
      if (!accepted)
        TEST_ASSERT_EQUAL_STRING(REFUSED("403 Forbidden"), client->sent);
      whole = client->sent_length;
    }
    TEST_ASSERT_GREATER_THAN_size_t(sizeof("HTTP/1.1 101"), whole);
  }

  begin_case(COUNTOF(decisions), 0u);
  run_in_callback(1u, close_everything);
  const memory_connection_t *asking = connect_client();
  poll_after(0u);
  expect_events("?");
  TEST_ASSERT_TRUE(!asking->open && asking->sent_length == 0u);
}

static void test_server_checks_requests_before_the_callback(void) {
  static const struct {
    const char *line, *version, *upgrade, *connection, *key, *status;
    const char *detail; /* Part of the answer. NULL if an earlier check hides a wrong version. */
  } cases[] = {
      {"GET /ws HTTP/1.1", VERSION, "websocket", "Upgrade", KEY, "101", ACCEPT},
      {"GET /ws HTTP/1.1", VERSION, "websocket", "Upgrade", "!", "101",
       "ifbkLlYnnZ6VH2fexKeR04WxMg0="},
      {"GET /ws HTTP/1.1", VERSION, "websocket", "Upgrade", LONGEST_KEY, "101",
       "iYZYcc8YdDUD3vnPO7FLwSX0TD8="},
      {"GET /ws HTTP/1.9", VERSION, "websocket", "Upgrade", KEY, "101", ACCEPT},
      {"GET /ws HTTP/1.10", VERSION, "websocket", "Upgrade", KEY, "400", ""},
      {"GET /ws HTTP/2.0", VERSION, "websocket", "Upgrade", KEY, "400", ""},
      {"GET /ws HTTP/1.1", VERSION, "websocket", "Upgrade", "", "400", ""},
      {"GET /ws HTTP/1.1", VERSION, "websocket", "Upgrade", LONGEST_KEY "k", "400", ""},
      {"GET /ws HTTP/1.1", VERSION, "websocket", "close", KEY, "400", ""},
      {"GET /ws HTTP/1.1", VERSION, "h2c", "Upgrade", KEY, "400", ""},
      {"GET /ws HTTP/1.1", "X-Version: 13", "websocket", "Upgrade", KEY, "400", VERSION},
      {"GET /ws HTTP/1.1", "Sec-WebSocket-Version: 12", "h2c", "close", "", "400", VERSION},
      {"GET /ws HTTP/1.0", VERSION, "websocket", "Upgrade", KEY, "400", ""},
      {"GET /ws HTTP/1.0", "Sec-WebSocket-Version: 12", "websocket", "Upgrade", KEY, "400", NULL},
      {"GET /other HTTP/1.1", VERSION, "websocket", "Upgrade", KEY, "404", ""},
      {"POST /ws HTTP/1.1", VERSION, "websocket", "Upgrade", KEY, "404", ""},
      {"get /ws HTTP/1.1", VERSION, "websocket", "Upgrade", KEY, "404", ""},
      {"GET /other HTTP/1.0", "Sec-WebSocket-Version: 12", "h2c", "close", "", "404", NULL},
      {"POST /ws HTTP/1.0", "Sec-WebSocket-Version: 12", "h2c", "close", "", "404", NULL}};
  const jb_websocket_callbacks_t callbacks = {on_connect, on_message, on_disconnect, NULL};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    const bool correct = strcmp(cases[i].status, "101") == 0;
    text_t text = {.length = 0u};
    begin_case(i, 0u);
    append(&text,
           "%s\r\nOrigin: http://evil\r\nHost: unit\r\nUpgrade: %s\r\nConnection: %s\r\n"
           "Sec-WebSocket-Key: %s\r\n%s\r\n\r\n",
           cases[i].line, cases[i].upgrade, cases[i].connection, cases[i].key, cases[i].version);
    if (i == 0u) /* The callback is optional. */
      TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_set_callbacks(&server, &callbacks, &server));
    const memory_connection_t *client = memory_connect(&network, text.text, text.length);
    poll_after(0u);
    expect_events(i == 0u ? "+ " : correct ? "?+ " : "");
    TEST_ASSERT_EQUAL_STRING_LEN(cases[i].status, client->sent + 9, 3u);
    if (cases[i].detail != NULL)
      TEST_ASSERT_NOT_NULL(strstr(client->sent, cases[i].detail));
    else
      TEST_ASSERT_NULL(strstr(client->sent, VERSION));
    TEST_ASSERT_EQUAL(correct, client->open);
  }
}

/* Poll and check a refusal that comes before on_upgrade and before the check of the version. */
static void expect_refused(const memory_connection_t *client, const char *status) {
  poll_after(0u);
  expect_events("");
  TEST_ASSERT_EQUAL_STRING_LEN(status, client->sent + 9, 3u);
  TEST_ASSERT_NULL(strstr(client->sent, VERSION));
  TEST_ASSERT_FALSE(client->open);
}

static void test_stray_bytes_are_refused_first(void) {
  static const char other[] = "get /other HTTP/1.0\r\nX-Note\r\nSec-WebSocket-Version: 12\r\n\r\n";
  static const char bytes[] = {'\0', '\r', '\n'};
  for (size_t i = 0u; i < 2u * COUNTOF(bytes); ++i) {
    const char *text = i % 2u == 0u ? request : other;
    const size_t length = strlen(text);
    /* Before the blank line each extra CR or LF leaves one that does not end a line. */
    for (size_t place = 0u; place <= length - 4u; ++place) {
      begin_case(i, place);
      memory_connection_t *client = memory_connect(&network, text, place);
      memory_client_sends(client, &bytes[i / 2u], 1u);
      if (place % 2u != 0u) { /* Only a complete request is checked. */
        poll_after(0u);
        TEST_ASSERT_TRUE(client->open && client->sent_length == 0u);
      }
      memory_client_sends(client, text + place, length - place);
      expect_refused(client, "400");
    }
  }
}

static void test_header_lines_need_a_name_and_a_colon(void) {
  static const char *const lines[] = {"X-Note",      ":",          ": a", "X-Note : a",
                                      "X-Note\t: a", " X-Note: a", "\ta"};
  /* The line comes first, last, after a wrong version and in a request for another path. */
  static const char *const requests[][3] = {
      {"GET /ws HTTP/1.1\r\n", HEADERS, "400"},
      {"GET /ws HTTP/1.1\r\n" HEADERS, "", "400"},
      {"GET /ws HTTP/1.1\r\nSec-WebSocket-Version: 12\r\n", HEADERS, "400"},
      {"GET /other HTTP/1.1\r\n", HEADERS, "404"}};
  for (size_t i = 0u; i < COUNTOF(lines); ++i) {
    for (size_t j = 0u; j < COUNTOF(requests); ++j) {
      text_t text = {.length = 0u};
      begin_case(i, j);
      append(&text, "%s%s\r\n%s\r\n", requests[j][0], lines[i], requests[j][1]);
      expect_refused(memory_connect(&network, text.text, text.length), requests[j][2]);
    }
  }
}

static void test_request_limits(void) {
  for (size_t i = 0u; i < 2u; ++i) {
    config.max_request = sizeof(request) - 1u - i;
    begin_case(i, 0u);
    const memory_connection_t *client = connect_client();
    poll_after(0u);
    poll_after(0u);
    expect_events(i == 0u ? "?+ " : "");
    TEST_ASSERT_EQUAL_STRING_LEN(i == 0u ? "101" : "413", client->sent + 9, 3u);
  }
  config.max_request = REQUEST;
  start_ms = UINT32_MAX - 20u;
  for (size_t i = 0u; i < 3u; ++i) {
    const size_t early = i == 0u ? 0u : 10u;
    config.first_byte_timeout_ms = i == 0u ? 50u : 0u;
    config.handshake_timeout_ms = i == 1u ? 50u : 0u;
    config.idle_timeout_ms = i == 2u ? 50u : 0u;
    begin_case(2u + i, 0u);
    memory_connection_t *client = memory_connect(&network, request, early);
    poll_after(0u);
    poll_after(49u);
    TEST_ASSERT_TRUE(client->open && client->sent_length == 0u);
    memory_client_sends(client, request + early, sizeof(request) - 1u - early);
    poll_after(1u); /* Too late, because the limit is checked before reading. */
    expect_events("");
    TEST_ASSERT_EQUAL_STRING_LEN("408", client->sent + 9, 3u);
  }
}

static void check_headers(jb_websocket_client_t client) {
  static const char *const cases[][2] = {{"Origin", "http://a.example:8080"},
                                         {"ORIGIN", "http://a.example:8080"},
                                         {"x-note", "Origin: http://evil"},
                                         {"X-Inner", "a b\tc"},
                                         {"X-Empty", ""},
                                         {"sec-websocket-key", KEY},
                                         {"Sec-WebSocket-Version", "13"},
                                         {"Origi", NULL},
                                         {"Origin:", NULL},
                                         {"GET /ws?Origin", NULL},
                                         {"", NULL},
                                         {NULL, NULL}};
  const char *values[COUNTOF(cases)];
  (void)client;
  for (size_t i = 0u; i < COUNTOF(cases); ++i)
    values[i] = jb_websocket_request_get_header(current_request, cases[i][0]);
  /* After all lookups, because each value stays valid until on_upgrade returns. */
  for (size_t i = 0u; i < COUNTOF(cases); ++i)
    TEST_ASSERT_EQUAL_STRING_MESSAGE(cases[i][1], values[i], cases[i][0]);
  TEST_ASSERT_NULL(jb_websocket_request_get_header(NULL, "Origin"));
}

static void test_request_headers(void) {
  static const char text[] = "GET /ws?Origin:query HTTP/1.1\r\nX-Note: Origin: http://evil\r\n"
                             "oRiGiN: \t http://a.example:8080 \t \r\nOrigin: http://second\r\n"
                             "X-Empty: \t\r\nX-Inner:a b\tc\r\n" HEADERS "\r\n";
  const memory_connection_t *client = memory_connect(&network, text, sizeof(text) - 1u);
  run_in_callback(1u, check_headers);
  poll_after(0u);
  expect_events("?+ ");
  TEST_ASSERT_NOT_NULL(strstr(client->sent, ACCEPT));
}

/* Make the server send one frame: a message, a PONG or a PING. */
static hal_status_t emit(unsigned opcode, size_t length, memory_connection_t *client) {
  if (opcode == OP_TEXT || opcode == OP_BINARY)
    return jb_websocket_send(&server, 0u, (jb_websocket_message_type_t)opcode, message, length);
  if (opcode == OP_PONG)
    client_frame(client, OP_PING, message, length);
  poll_after(opcode == OP_PING ? HALF : 0u);
  return HAL_NONE;
}

static void test_partly_sent_frame(void) {
  static const struct {
    unsigned opcode;
    size_t length;
    const char *frames;
  } sources[] = {{OP_TEXT, PAYLOAD, "t130 "},
                 {OP_BINARY, 125u, "b125 "},
                 {OP_PONG, 125u, "pong125 "},
                 {OP_PING, 0u, "ping "}};
  static const struct {
    size_t capacity;
    bool finish, full_is_again;
  } modes[] = {{PAYLOAD + 8u, false, false},
               {FRAME_KEEPS, false, false},
               {FRAME_KEEPS, false, true},
               {FRAME_KEEPS, true, false},
               {FRAME_KEEPS, true, true}};
  for (size_t i = 0u; i < COUNTOF(sources) * COUNTOF(modes); ++i) {
    const unsigned opcode = sources[i / COUNTOF(modes)].opcode;
    const char *whole = sources[i / COUNTOF(modes)].frames;
    const size_t length = sources[i / COUNTOF(modes)].length;
    const bool keeps = modes[i % COUNTOF(modes)].finish;
    const bool full_is_again = modes[i % COUNTOF(modes)].full_is_again;
    config.frame_capacity = modes[i % COUNTOF(modes)].capacity;
    config.finish_partial_frames = keeps;
    size_t room = 0u;
    for (bool cut = true; cut; ++room) { /* Until the whole frame fits. */
      begin_case(i, room);
      memory_connection_t *client = open_client();
      const size_t before = client->sent_length;
      client->send_capacity = room;
      fault.full_is_again = full_is_again;
      fault.chunk = full_is_again ? SIZE_MAX : 1u; /* Short writes that go on are not partial. */
      const hal_status_t status = emit(opcode, length, client);
      const size_t sent = client->sent_length - before;
      cut = strcmp(frames(client), whole) != 0;
      const bool lost = cut && room != 0u && !keeps;
      TEST_ASSERT_TRUE(!cut || sent == room);
      if (status != HAL_NONE)
        TEST_ASSERT_EQUAL_INT(room == 0u ? HAL_EAGAIN : lost ? HAL_EIO : HAL_OK, status);
      expect_events(lost ? "-1006 " : "");
      TEST_ASSERT_EQUAL(!lost, client->open);
      if (lost)
        TEST_ASSERT_EQUAL_INT(HAL_ENOENT, send_text(1u));
      poll_after(0u);
      TEST_ASSERT_EQUAL_size_t(before + sent, client->sent_length);
      client->send_capacity = fault.chunk = SIZE_MAX;
      poll_after(0u);
      poll_after(0u);
      expect_events("");
      if (!lost)
        expect_frames(client, room != 0u || opcode == OP_PING ? whole : "");
    }
    TEST_ASSERT_GREATER_THAN_size_t(length + 2u, room); /* Each shorter write had its round. */
  }
}

static void test_finish_partial_frames_needs_room_for_the_rest(void) {
  static const struct {
    size_t capacity;
    bool finish;
    hal_status_t status;
  } cases[] = {{PAYLOAD + 7u, false, HAL_EINVAL},
               {PAYLOAD + 8u, false, HAL_OK},
               {PAYLOAD + 8u, true, HAL_EINVAL},
               {FRAME_KEEPS - 1u, true, HAL_EINVAL},
               {FRAME_KEEPS, true, HAL_OK}};
  static jb_websocket_t unused;
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    size_t size = 1u;
    config.frame_capacity = cases[i].capacity;
    config.finish_partial_frames = cases[i].finish;
    TEST_ASSERT_EQUAL_INT(cases[i].status, jb_websocket_memory_size(&config, &size));
    TEST_ASSERT_EQUAL(cases[i].status == HAL_OK, size != 0u);
    if (cases[i].status != HAL_OK)
      TEST_ASSERT_EQUAL_INT(
          HAL_EINVAL, jb_websocket_init(&unused, &config, memory.bytes, sizeof(memory.bytes)));
  }
}

static void test_other_traffic_waits_for_the_rest(void) {
  /* The rest lacks one byte of room, then only the CLOSE frame has none, then both fit. */
  static const char *const closing[] = {"cut ", "t130 ", "t130 close4000 "};
  for (size_t room = 1u; room < PAYLOAD + 4u; ++room) {
    const size_t next = room % 8u; /* Bytes of the seven of "t5" that fit after the rest. */
    begin_case(0u, room);
    memory_connection_t *client = open_client();
    client->send_capacity = room;
    TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(PAYLOAD));
    TEST_ASSERT_EQUAL_INT(HAL_EAGAIN, send_text(5u));
    client_frame(client, OP_TEXT, message, PAYLOAD);
    client_frame(client, OP_PING, message, 3u);
    client->received_length -= room; /* The message arrives in two parts. */
    poll_after(0u);
    client->received_length += room;
    for (unsigned i = 0u; i < 5u; ++i)
      poll_after(0u);
    expect_events("t130 ");
    client->send_capacity = PAYLOAD + 4u - room + next;
    TEST_ASSERT_EQUAL_INT(next == 0u ? HAL_EAGAIN : HAL_OK, send_text(5u));
    client->send_capacity = SIZE_MAX;
    poll_after(0u);
    expect_frames(client, next == 0u ? "t130 " : "t130 t5 ");

    for (size_t i = 0u; i < COUNTOF(closing); ++i) {
      begin_case(1u + i, room);
      client = open_client();
      client->send_capacity = room;
      TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(PAYLOAD));
      client->send_capacity = i == 2u ? SIZE_MAX : PAYLOAD + 3u - room + i;
      TEST_ASSERT_EQUAL_INT(i == 0u ? HAL_EIO : HAL_OK, jb_websocket_close(&server, 0u, 4000u));
      expect_events("-4000 ");
      expect_frames(client, closing[i]);
      client = open_client();
      poll_after(0u);
      expect_frames(client, "");
    }
  }
}

static void test_lost_client_is_reported_by_the_next_poll(void) {
  memory_connection_t *client = open_client();
  client->connected = false;
  TEST_ASSERT_FALSE(jb_websocket_is_connected(&server, 0u));
  TEST_ASSERT_EQUAL_INT(HAL_ESTATE, send_text(5u));
  TEST_ASSERT_EQUAL_INT(HAL_ENOENT, jb_websocket_close(&server, 0u, 4000u));
  TEST_ASSERT_EQUAL_size_t(1u, jb_websocket_client_count(&server));
  expect_events("");
  poll_after(0u);
  TEST_ASSERT_EQUAL_size_t(0u, jb_websocket_client_count(&server));
  expect_events("-1000 ");
  expect_frames(client, "");
}

static void test_released_slot_takes_a_client_in_the_same_poll(void) {
  static const struct {
    unsigned opcode; /* Zero for a client that sends nothing more. */
    const char *data;
    size_t length;
    hal_status_t receive_status; /* Any error also loses the connection. */
    hal_status_t send_status;
    uint32_t silence_ms;
    const char *events;
  } cases[] = {{OP_CLOSE, "\x03\xE8", 2u, HAL_OK, HAL_OK, HALF, "-1000 ?+ "},
               {OP_CLOSE, "\x03\xED", 2u, HAL_OK, HAL_OK, HALF, "-1002 ?+ "},
               {OP_TEXT, "\xFF", 1u, HAL_OK, HAL_OK, HALF, "-1007 ?+ "},
               {OP_TEXT, "abc", 3u, HAL_OK, HAL_OK, HALF, "t3 -4000 ?+ "},
               {OP_PING, "abc", 3u, HAL_OK, HAL_EIO, 0u, "-1006 ?+ "},
               {0u, NULL, 0u, HAL_OK, HAL_EIO, 0u, "-1006 ?+ "},
               {0u, NULL, 0u, HAL_EIO, HAL_OK, HALF, "-1000 ?+ "},
               {0u, NULL, 0u, HAL_EAGAIN, HAL_EIO, HALF, "-1000 ?+ "}, /* Lost, so not 1006. */
               {0u, NULL, 0u, HAL_OK, HAL_OK, HALF, "-1006 ?+ "}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    begin_case(i, 0u);
    memory_connection_t *old = open_client();
    poll_after(HALF);
    if (cases[i].opcode != 0u) {
      client_frame(old, cases[i].opcode, cases[i].data, cases[i].length);
      client_frame(old, OP_TEXT, message, 5u); /* Too late for a closed client. */
    } else if (cases[i].send_status != HAL_OK) {
      old->send_capacity = 1u; /* The next poll fails to send the rest. */
      TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(5u));
    }
    old->receive_status = cases[i].receive_status;
    old->connected = cases[i].receive_status == HAL_OK;
    old->send_status = cases[i].send_status;
    run_in_callback(1u, close_this); /* Closes in on_message, finds no client in on_disconnect. */
    const memory_connection_t *next = connect_client();
    poll_after(cases[i].silence_ms);
    expect_events(cases[i].events);
    TEST_ASSERT_TRUE(!old->open && is_upgraded(next));
  }
}

static void test_last_bytes_before_the_end_free_the_slot_at_once(void) {
  /* From an open client a message, a part of one and a CLOSE. Then a part of a request from a
   * connection accepted earlier and from one accepted in the same poll. */
  static const char *const expected[] = {"t5 -1000 ?+ ", "-1000 ?+ ", "-1001 ?+ ", "?+ ", "?+ "};
  for (size_t i = 0u; i < COUNTOF(expected); ++i) {
    begin_case(i, 0u);
    memory_connection_t *old = i < 3u ? open_client() : memory_connect(&network, request, 10u);
    if (i < 2u) {
      client_frame(old, OP_TEXT, message, 5u);
      old->received_length -= i;
    } else if (i == 2u) {
      client_frame(old, OP_CLOSE, "\x03\xE9", 2u);
    } else if (i == 3u) {
      poll_after(0u);
      memory_client_sends(old, request + 10, 10u);
    }
    old->connected = false;
    const memory_connection_t *next = connect_client();
    poll_after(0u);
    expect_events(expected[i]);
    TEST_ASSERT_TRUE(!old->open && is_upgraded(next));
  }
}

static void test_full_server_refuses_one_connection_per_poll(void) {
  for (size_t i = 0u; i < 2u; ++i)
    memory_connect(&network, NULL, 0u)->connected = false;
  const memory_connection_t *live = connect_client();
  poll_after(0u); /* Ended connections count to the limit of two. */
  TEST_ASSERT_TRUE(live->pending && !network.connections[1].pending);
  TEST_ASSERT_FALSE(network.connections[0].open || network.connections[1].open);
  poll_after(0u);
  expect_events("?+ ");

  begin_case(1u, 0u);
  for (size_t i = 0u; i < 4u; ++i)
    (void)connect_client();
  for (size_t i = 1u; i < 4u; ++i) {
    poll_after(0u);
    TEST_ASSERT_EQUAL_STRING(REFUSED("503 Service Unavailable"), network.connections[i].sent);
    TEST_ASSERT_FALSE(network.connections[i].open);
    TEST_ASSERT_EQUAL(i < 3u, network.connections[3].pending);
    TEST_ASSERT_TRUE(jb_websocket_is_connected(&server, 0u));
  }
}

static void test_closing_all_outside_poll(void) {
  static const char *const expected[] = {"-1000 -1000 -1000 ", "-4000 -1000 -1000 ",
                                         "-1006 -1000 -1000 "};
  config.max_clients = CLIENTS;
  for (size_t i = 0u; i < COUNTOF(expected); ++i) {
    begin_case(i, 0u);
    while (network.used < CLIENTS)
      (void)open_client();
    for (size_t j = 0u; j < CLIENTS; ++j)
      network.connections[j].send_status = HAL_EIO;
    run_in_callback(1u, close_everything);
    if (i == 0u)
      jb_websocket_close_clients(&server);
    else if (i == 1u)
      TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_close(&server, 0u, 4000u));
    else
      TEST_ASSERT_EQUAL_INT(HAL_EIO, send_text(5u));
    expect_events(expected[i]);
    fault.listener_closed = false;
    (void)open_client(); /* Only a running poll stops accepting. */
  }
}

static void check_close_answer(const void *payload, size_t length, size_t code) {
  begin_case(code, length);
  memory_connection_t *client = open_client();
  client_frame(client, OP_CLOSE, payload, length);
  poll_after(0u);
  expect_events(numbered("-%zu ", code));
  expect_frames(client, numbered("close%zu ", code));
}

static void test_close_codes(void) {
  static const uint16_t codes[] = {0u,    1u,    999u,  1000u, 1003u, 1004u, 1005u, 1006u, 1007u,
                                   1014u, 1015u, 1016u, 2999u, 3000u, 4999u, 5000u, 65535u};
  for (size_t i = 0u; i < COUNTOF(codes); ++i) {
    const bool allowed = wire_code(codes[i]);
    uint8_t payload[] = {0u, 0u, 'b', 'y', 'e'};
    for (size_t limit = 1u; limit <= PAYLOAD; limit += PAYLOAD - 1u) {
      config.max_payload = limit; /* A limit of one cannot carry a code, so there is no CLOSE. */
      begin_case(codes[i], limit);
      const memory_connection_t *client = open_client();
      TEST_ASSERT_EQUAL_INT(HAL_OK, jb_websocket_close(&server, 0u, codes[i]));
      expect_events(numbered("-%zu ", codes[i]));
      expect_frames(client, limit == 1u ? ""
                            : allowed   ? numbered("close%zu ", codes[i])
                                        : "close ");
      TEST_ASSERT_EQUAL_INT(HAL_ENOENT, jb_websocket_close(&server, 0u, codes[i]));
    }
    jb_store_be16(payload, codes[i]);
    check_close_answer(payload, sizeof(payload), allowed ? codes[i] : 1002u);
  }
  check_close_answer("", 0u, 1000u);
  check_close_answer("\x03", 1u, 1002u);
  check_close_answer("\x03\xE8\xC3\xA9", 4u, 1000u);
  check_close_answer("\x03\xE8\xC3", 3u, 1007u);
  check_close_answer("\x03\xED\xC3", 3u, 1002u);

  /* No room, a failed send, a failed send of the rest of a frame and a limit too small for the
   * code. The server closes first, then the client. */
  for (size_t i = 0u; i < 8u; ++i) {
    const size_t obstacle = i % 4u;
    config.max_payload = obstacle == 3u ? 1u : PAYLOAD;
    begin_case(COUNTOF(codes), i);
    memory_connection_t *client = open_client();
    client->send_capacity = 1u;
    if (obstacle == 2u)
      TEST_ASSERT_EQUAL_INT(HAL_OK, send_text(5u));
    client->send_capacity = obstacle == 0u ? 0u : SIZE_MAX;
    client->send_status = obstacle == 1u || obstacle == 2u ? HAL_EIO : HAL_OK;
    if (i < 4u) {
      TEST_ASSERT_EQUAL_INT(obstacle == 2u ? HAL_EIO : HAL_OK,
                            jb_websocket_close(&server, 0u, 1001u));
    } else {
      client_frame(client, OP_CLOSE, "\x03\xE9", obstacle == 3u ? 0u : 2u);
      poll_after(0u);
    }
    expect_events(i == 7u ? "-1000 " : "-1001 ");
    expect_frames(client, obstacle == 2u ? "cut " : "");
  }
}

static void test_malformed_frames_close_the_client(void) {
  static const struct {
    uint8_t start[10];
    size_t size; /* Bytes sent. Those after the start, also the mask, are zeros. */
    size_t limit;
    size_t code;
  } cases[] = {{{0x81u, 0x05u}, 7u, PAYLOAD, 1002u},          /* No mask. */
               {{0xC1u, 0x85u}, 11u, PAYLOAD, 1002u},         /* An extension bit. */
               {{0x01u, 0x85u}, 11u, PAYLOAD, 1002u},         /* The first fragment. */
               {{0x80u, 0x85u}, 11u, PAYLOAD, 1002u},         /* The last fragment. */
               {{0x09u, 0x80u}, 6u, PAYLOAD, 1002u},          /* A fragment of a PING. */
               {{0x81u, 0xFEu, 0u, 5u}, 13u, PAYLOAD, 1002u}, /* A short length in 16 bits. */
               {{0x83u, 0x85u}, 11u, PAYLOAD, 1003u},
               {{0x8Bu, 0x80u}, 6u, PAYLOAD, 1003u},
               {{0x89u, 0xFEu, 0u, 126u}, 134u, PAYLOAD, 1009u},
               {{0x88u, 0xFEu, 0u, 126u, 0u, 0u, 0u, 0u, 0x03u, 0xE8u}, 134u, PAYLOAD, 1009u},
               {{0x81u, 0xFEu, 0u, PAYLOAD + 1u}, PAYLOAD + 9u, PAYLOAD, 1009u},
               {{0x82u, 0xFEu, 0u, PAYLOAD + 1u}, PAYLOAD + 9u, PAYLOAD, 1009u},
               {{0x81u, 0xFFu, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 5u}, 19u, PAYLOAD, 1009u},
               /* Only the start of a frame that never fits. */
               {{0x82u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu},
                PAYLOAD + 9u,
                PAYLOAD,
                1009u},
               {{0x88u, 0x82u, 0u, 0u, 0u, 0u, 0x03u, 0xE8u}, 8u, 1u, 1009u}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    uint8_t frame[PAYLOAD + 9u] = {0u};
    memcpy(frame, cases[i].start, sizeof(cases[i].start));
    config.max_payload = cases[i].limit;
    begin_case(i, 0u);
    memory_connection_t *client = open_client();
    memory_client_sends(client, frame, cases[i].size);
    client_frame(client, OP_TEXT, message, 1u); /* Too late for a closed client. */
    poll_after(0u);
    expect_events(numbered("-%zu ", cases[i].code));
    expect_frames(client, cases[i].limit == 1u ? "" : numbered("close%zu ", cases[i].code));
  }
}

static void test_text_must_be_utf8(void) {
  /* Each space ends one case. */
  static const char *const cases[] = {
      "a \xC2\x80 \xDF\xBF \xE0\xA0\x80 \xED\x9F\xBF \xEE\x80\x80 \xEF\xBF\xBF "
      "\xF0\x90\x80\x80 \xF4\x8F\xBF\xBF ",
      "\x80 \xBF \xC0\x80 \xC1\xBF \xC3 \xC3\x28 \xE0\x9F\xBF \xE2\x82 \xE2\x28\xA1 "
      "\xED\xA0\x80 \xED\xBF\xBF \xF0\x8F\xBF\xBF \xF0\x9F\x98 \xF0\x9F\x28\x80 "
      "\xF4\x90\x80\x80 \xF5\x80\x80\x80 \xFE \xFF "};
  size_t number = 0u;
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    for (const char *bytes = cases[i]; *bytes != '\0'; bytes = strchr(bytes, ' ') + 1) {
      const size_t size = strcspn(bytes, " ");
      ++number;
      /* Each place in a machine word, at the end of the text and before its last byte. */
      for (size_t variant = 0u; variant < 68u; ++variant) {
        const size_t offset = variant / 4u, length = offset + size + variant / 2u % 2u;
        const bool text = variant % 2u == 0u, refused = text && i == 1u;
        begin_case(number, variant);
        memory_connection_t *client = open_client();
        memset(message, 'a', sizeof(message));
        memcpy(message + offset, bytes, size);
        client_frame(client, text ? OP_TEXT : OP_BINARY, message, length);
        client_frame(client, OP_TEXT, NULL, 0u);
        poll_after(0u);
        poll_after(0u);
        expect_events(refused ? "-1007 " : numbered(text ? "t%zu t0 " : "b%zu t0 ", length));
        expect_frames(client, refused ? "close1007 " : "");
      }
    }
  }
  TEST_ASSERT_EQUAL_size_t(27u, number);
}

/* Two polls, so an operation refused once gets its second chance. */
static void serve(void) {
  for (unsigned round = 0u; round < 2u; ++round) {
    network.accept_status = HAL_OK;
    for (size_t i = 0u; i < network.used; ++i) {
      memory_connection_t *client = &network.connections[i];
      client->send_capacity = SIZE_MAX;
      if (client->connected)
        client->receive_status = client->send_status = HAL_OK;
    }
    poll_after(0u);
    for (size_t i = 0u; i < network.used; ++i)
      (void)answer_pings(&network.connections[i]);
  }
}

/* Two Upgrades, a partly sent frame, a message, PING in both directions and a
 * CLOSE that releases the slot for a waiting client. */
static void run_scenario(void) {
  memory_connection_t *first = connect_client();
  serve();
  (void)connect_client();
  serve();
  first->send_capacity = 3u;
  (void)jb_websocket_broadcast(&server, JB_WEBSOCKET_MESSAGE_TEXT, message, PAYLOAD, NULL);
  serve();
  client_frame(first, OP_TEXT, message, 5u);
  client_frame(first, OP_PING, message, 3u);
  serve();
  network.now_ms += HALF;
  serve();
  client_frame(first, OP_CLOSE, "\x03\xE8", 2u);
  (void)connect_client();
  serve();
}

/* Return the number of callbacks in an undisturbed run. */
static unsigned record_baseline(void) {
  config.max_clients = 2u;
  begin_case(0u, 0u);
  run_scenario();
  TEST_ASSERT_EQUAL_STRING("?+ ?+ t5 -1000 ?+ ", events.text);
  TEST_ASSERT_EQUAL_STRING_LEN("t130 pong3 ping close", frames(&network.connections[0]), 21u);
  expect_frames(&network.connections[1], "t130 ping ");
  baseline = network;
  baseline_events = events;
  return hook.calls;
}

static void test_any_callback_may_use_the_server(void) {
  /* The first three leave the other events as they were. */
  static const action_t actions[] = {poll_again, take_long, talk, close_this, close_everything};
  const unsigned callbacks = record_baseline();
  TEST_ASSERT_EQUAL_UINT(8u, callbacks);
  for (size_t i = 0u; i < COUNTOF(actions); ++i) {
    for (unsigned call = 1u; call <= callbacks; ++call) {
      begin_case(i, call);
      run_in_callback(call, actions[i]);
      run_scenario();
      TEST_ASSERT_TRUE(hook.calls >= call);
      if (i < 3u)
        TEST_ASSERT_EQUAL_STRING(baseline_events.text, events.text);
      finish();
      (void)open_client();
    }
  }
}

static void test_any_transport_call_may_fail(void) {
  static const struct {
    hal_status_t status;
    size_t room;
    uint32_t delay_ms;
  } faults[] = {{HAL_OK, SIZE_MAX, HALF - 1u}, {HAL_OK, SIZE_MAX, HALF},
                {HAL_OK, SIZE_MAX, IDLE},      {HAL_OK, SIZE_MAX, 10u * IDLE},
                {HAL_EAGAIN, SIZE_MAX, 0u},    {HAL_EIO, SIZE_MAX, 0u},
                {HAL_ESTATE, SIZE_MAX, 0u},    {HAL_OK, 1u, 0u}};
  for (size_t i = 0u; i < 2u * COUNTOF(faults); ++i) {
    bool fired = true;
    start_ms = i % 2u == 0u ? 0u : UINT32_MAX - HALF / 2u;
    (void)record_baseline();
    for (unsigned call = 1u; fired; ++call) {
      size_t changed = 0u;
      begin_case(i, call);
      fault.status = faults[i / 2u].status;
      fault.room = faults[i / 2u].room;
      fault.delay_ms = faults[i / 2u].delay_ms;
      fault.step = call;
      run_scenario();
      fired = fault.calls >= call;
      for (size_t j = 0u; j < network.used; ++j)
        changed += memcmp(network.connections[j].sent, baseline.connections[j].sent,
                          sizeof(baseline.connections[j].sent)) != 0;
      /* A delay loses nobody, because the clients answer. An error touches one client. */
      if (!fired || fault.delay_ms != 0u)
        TEST_ASSERT_EQUAL_STRING(baseline_events.text, events.text);
      if (!fired || fault.delay_ms == 0u)
        TEST_ASSERT_LESS_OR_EQUAL_size_t(fired ? 1u : 0u, changed);
      TEST_ASSERT_TRUE(fired || call > 20u);
      finish();
      (void)open_client();
    }
  }
}

int main(void) {
  UNITY_BEGIN();
  RUN_TEST(test_silent_client_gets_ping_then_1006);
  RUN_TEST(test_received_bytes_keep_a_client_open);
  RUN_TEST(test_limit_covers_only_silence_of_open_clients);
  RUN_TEST(test_ping_waits_for_room);
  RUN_TEST(test_only_the_rest_of_a_frame_starts_the_half_again);
  RUN_TEST(test_upgrade_decision_and_stalled_reply);
  RUN_TEST(test_server_checks_requests_before_the_callback);
  RUN_TEST(test_stray_bytes_are_refused_first);
  RUN_TEST(test_header_lines_need_a_name_and_a_colon);
  RUN_TEST(test_request_limits);
  RUN_TEST(test_request_headers);
  RUN_TEST(test_partly_sent_frame);
  RUN_TEST(test_finish_partial_frames_needs_room_for_the_rest);
  RUN_TEST(test_other_traffic_waits_for_the_rest);
  RUN_TEST(test_lost_client_is_reported_by_the_next_poll);
  RUN_TEST(test_released_slot_takes_a_client_in_the_same_poll);
  RUN_TEST(test_last_bytes_before_the_end_free_the_slot_at_once);
  RUN_TEST(test_full_server_refuses_one_connection_per_poll);
  RUN_TEST(test_closing_all_outside_poll);
  RUN_TEST(test_close_codes);
  RUN_TEST(test_malformed_frames_close_the_client);
  RUN_TEST(test_text_must_be_utf8);
  RUN_TEST(test_any_callback_may_use_the_server);
  RUN_TEST(test_any_transport_call_may_fail);
  return UNITY_END();
}

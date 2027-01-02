#include "jb/websocket.h"
#include "http_internal.h"
#include "jb/endian.h"
#include "jb/utf8.h"

enum { TEXT = 1, BINARY = 2, CLOSE = 8, PING = 9, PONG = 10 };
enum {
  NORMAL = 1000,
  PROTOCOL = 1002,
  UNSUPPORTED = 1003,
  ABNORMAL = 1006,
  INVALID_TEXT = 1007,
  TOO_BIG = 1009
};
/* State of the server's own PING in jb_websocket_slot_t. */
enum { PING_NONE, PING_DUE, PING_SENT };

/* Headers of a request as name NUL value NUL pairs, ended by an empty name. */
struct jb_websocket_request {
  const char *headers;
};

static size_t stride(const jb_websocket_config_t *config) {
  const size_t request = config->max_request + 1u;
  return request > config->frame_capacity ? request : config->frame_capacity;
}

/* Part of frame_capacity for the rest of a partly sent frame. */
static size_t unsent_capacity(const jb_websocket_config_t *config) {
  return config->finish_partial_frames ? config->max_payload + 4u : 0u;
}

static bool holds_a_frame(const jb_websocket_config_t *config) {
  const size_t received = config->max_payload + 8u;
  return config->frame_capacity >= received &&
         config->frame_capacity - received >= unsent_capacity(config);
}

hal_status_t jb_websocket_memory_size(const jb_websocket_config_t *config, size_t *out_size) {
  if (out_size == NULL)
    return HAL_EINVAL;
  *out_size = 0u;
  if (config == NULL || !jb_transport_is_complete(config->transport) || config->path == NULL ||
      config->path[0] != '/' || strchr(config->path, '?') != NULL || config->max_clients == 0u ||
      config->max_clients > UINT8_MAX || config->max_request == 0u || config->max_payload == 0u)
    return HAL_EINVAL;
  if (config->max_request == SIZE_MAX || config->max_payload > SIZE_MAX - 8u)
    return HAL_EOVERFLOW;
  if (!holds_a_frame(config))
    return HAL_EINVAL;
  size_t total = config->max_payload + 4u;
  if (!jb_http_add_size(&total, config->max_clients, sizeof(jb_websocket_slot_t)) ||
      !jb_http_add_size(&total, config->max_clients, stride(config)))
    return HAL_EOVERFLOW;
  *out_size = total;
  return HAL_OK;
}

hal_status_t jb_websocket_init(jb_websocket_t *server, const jb_websocket_config_t *config,
                               void *memory, size_t size) {
  size_t needed;
  const hal_status_t status = jb_websocket_memory_size(config, &needed);
  if (status != HAL_OK)
    return status;
  if (server == NULL || !jb_http_is_pointer_aligned(memory))
    return HAL_EINVAL;
  if (size < needed)
    return HAL_ENOMEM;
  memset(server, 0, sizeof(*server));
  server->config = config;
  server->slots = memory;
  memset(memory, 0, config->max_clients * sizeof(*server->slots));
  server->rx = (uint8_t *)(server->slots + config->max_clients);
  server->tx = server->rx + config->max_clients * stride(config);
  return HAL_OK;
}

hal_status_t jb_websocket_set_callbacks(jb_websocket_t *server,
                                        const jb_websocket_callbacks_t *callbacks, void *user) {
  if (server == NULL)
    return HAL_EINVAL;
  if (callbacks != NULL)
    server->callbacks = *callbacks;
  else
    memset(&server->callbacks, 0, sizeof(server->callbacks));
  server->user = callbacks != NULL ? user : NULL;
  return HAL_OK;
}

static uint32_t now_ms(const jb_websocket_config_t *config) {
  return config->transport->now_ms(config->transport_context);
}

static uint8_t *receive_area(const jb_websocket_t *server, size_t id) {
  return server->rx + stride(server->config) * id;
}

/* The rest of a partly sent frame ends at the end of the receive area. */
static uint8_t *unsent_bytes(const jb_websocket_t *server, size_t id) {
  return receive_area(server, id) + stride(server->config) - server->slots[id].unsent;
}

static void drop(jb_websocket_t *server, size_t id, uint16_t code) {
  jb_websocket_slot_t *slot = &server->slots[id];
  const bool notify = slot->open;
  server->config->transport->close(server->config->transport_context, slot->connection);
  memset(slot, 0, sizeof(*slot));
  if (notify && server->callbacks.on_disconnect != NULL) {
    const bool polling = server->polling;
    server->polling = true;
    server->callbacks.on_disconnect((uint8_t)id, code, server->user);
    server->polling = polling;
  }
}

void jb_websocket_close_clients(jb_websocket_t *server) {
  if (server == NULL)
    return;
  server->closed = true;
  for (size_t i = 0u; i < server->config->max_clients; ++i)
    if (server->slots[i].connection != NULL)
      drop(server, i, NORMAL);
}

size_t jb_websocket_client_count(const jb_websocket_t *server) {
  size_t count = 0u;
  if (server != NULL)
    for (size_t i = 0u; i < server->config->max_clients; ++i)
      count += server->slots[i].open ? 1u : 0u;
  return count;
}

static bool connected(const jb_websocket_t *server, size_t id) {
  return server->config->transport->is_connected(server->config->transport_context,
                                                 server->slots[id].connection);
}

bool jb_websocket_is_connected(const jb_websocket_t *server, jb_websocket_client_t client) {
  return server != NULL && client < server->config->max_clients && server->slots[client].open &&
         connected(server, client);
}

/* HAL_EAGAIN means that the transport took only *sent bytes for now. */
static hal_status_t send_bytes(const jb_websocket_config_t *config, void *connection,
                               const void *data, size_t length, size_t *sent) {
  *sent = 0u;
  while (*sent < length) {
    size_t accepted = 0u;
    const hal_status_t status =
        config->transport->send(config->transport_context, connection,
                                (const uint8_t *)data + *sent, length - *sent, &accepted);
    if ((status != HAL_OK && status != HAL_EAGAIN) || accepted > length - *sent)
      return HAL_EIO;
    *sent += accepted;
    if (status == HAL_EAGAIN || accepted == 0u)
      break;
  }
  return *sent == length ? HAL_OK : HAL_EAGAIN;
}

static hal_status_t send_unsent(jb_websocket_t *server, size_t id) {
  jb_websocket_slot_t *slot = &server->slots[id];
  size_t sent;
  const hal_status_t status =
      send_bytes(server->config, slot->connection, unsent_bytes(server, id), slot->unsent, &sent);
  slot->unsent -= sent;
  if (sent != 0u)
    slot->last_ms = now_ms(server->config);
  return status;
}

static hal_status_t send_packet(jb_websocket_t *server, size_t id, const uint8_t *packet,
                                size_t length) {
  jb_websocket_slot_t *slot = &server->slots[id];
  hal_status_t status = send_unsent(server, id);
  if (status != HAL_OK)
    return status;
  size_t sent;
  status = send_bytes(server->config, slot->connection, packet, length, &sent);
  if (status != HAL_EAGAIN || sent == 0u)
    return status;
  if (!server->config->finish_partial_frames)
    return HAL_EIO;
  slot->unsent = length - sent;
  memcpy(unsent_bytes(server, id), packet + sent, slot->unsent);
  return HAL_OK;
}

static hal_status_t write_frame(jb_websocket_t *server, size_t id, uint8_t opcode, const void *data,
                                size_t length) {
  if (length > server->config->max_payload || length > UINT16_MAX)
    return HAL_EOVERFLOW;
  if (length > 0u && data == NULL)
    return HAL_EINVAL;
  uint8_t *packet = server->tx;
  packet[0] = (uint8_t)(0x80u | opcode);
  size_t header = 2u;
  if (length <= 125u)
    packet[1] = (uint8_t)length;
  else {
    packet[1] = 126u;
    jb_store_be16(packet + 2u, (uint16_t)length);
    header += 2u;
  }
  if (length != 0u)
    memcpy(packet + header, data, length);
  const hal_status_t status = send_packet(server, id, packet, header + length);
  if (status == HAL_EIO && opcode != CLOSE)
    drop(server, id, ABNORMAL);
  return status;
}

static bool message_type(jb_websocket_message_type_t type) {
  return type == JB_WEBSOCKET_MESSAGE_TEXT || type == JB_WEBSOCKET_MESSAGE_BINARY;
}

hal_status_t jb_websocket_send(jb_websocket_t *server, jb_websocket_client_t client,
                               jb_websocket_message_type_t type, const void *data, size_t length) {
  if (server == NULL)
    return HAL_EINVAL;
  if (client >= server->config->max_clients || !server->slots[client].open)
    return HAL_ENOENT;
  if (!connected(server, client))
    return HAL_ESTATE;
  if (!message_type(type))
    return HAL_EINVAL;
  return write_frame(server, client, (uint8_t)type, data, length);
}

hal_status_t jb_websocket_broadcast(jb_websocket_t *server, jb_websocket_message_type_t type,
                                    const void *data, size_t length, size_t *sent_count) {
  if (sent_count != NULL)
    *sent_count = 0u;
  if (server == NULL || !message_type(type) || (length != 0u && data == NULL))
    return HAL_EINVAL;
  if (length > server->config->max_payload)
    return HAL_EOVERFLOW;
  size_t count = 0u;
  hal_status_t result = HAL_OK;
  for (size_t i = 0u; i < server->config->max_clients; ++i) {
    if (!server->slots[i].open)
      continue;
    const hal_status_t status = jb_websocket_send(server, (uint8_t)i, type, data, length);
    if (status == HAL_OK)
      ++count;
    else if (result == HAL_OK)
      result = status;
  }
  if (sent_count != NULL)
    *sent_count = count;
  return result;
}

/* RFC 6455 7.4 and its registry. The other codes only describe a local result. */
static bool is_wire_code(uint16_t code) {
  return (code >= 1000u && code <= 1003u) || (code >= 1007u && code <= 1014u) ||
         (code >= 3000u && code <= 4999u);
}

/* HAL_EIO if the client never gets the rest of an earlier frame. */
static hal_status_t finish(jb_websocket_t *server, size_t id, uint16_t code) {
  uint8_t data[2];
  jb_store_be16(data, code);
  const bool whole = send_unsent(server, id) == HAL_OK;
  if (whole && server->config->max_payload >= sizeof(data))
    (void)write_frame(server, id, CLOSE, data, is_wire_code(code) ? sizeof(data) : 0u);
  drop(server, id, code);
  return whole ? HAL_OK : HAL_EIO;
}

hal_status_t jb_websocket_close(jb_websocket_t *server, jb_websocket_client_t client,
                                uint16_t code) {
  if (server == NULL)
    return HAL_EINVAL;
  if (!jb_websocket_is_connected(server, client))
    return HAL_ENOENT;
  return finish(server, client, code);
}
typedef struct {
  uint32_t state[5];
  uint64_t bit_len;
  uint8_t buffer[64];
  size_t buffer_len;
} ws_sha1_t;
static uint32_t rotl32(uint32_t value, uint8_t bits) {
  return (value << bits) | (value >> (32u - bits));
}

static void ws_sha1_transform(ws_sha1_t *ctx, const uint8_t block[64]) {
  uint32_t w[80];
  for (size_t i = 0u; i < 16u; ++i) {
    w[i] = jb_load_be32(block + (i * 4u));
  }
  for (size_t i = 16u; i < 80u; ++i) {
    w[i] = rotl32(w[i - 3u] ^ w[i - 8u] ^ w[i - 14u] ^ w[i - 16u], 1u);
  }

  uint32_t a = ctx->state[0];
  uint32_t b = ctx->state[1];
  uint32_t c = ctx->state[2];
  uint32_t d = ctx->state[3];
  uint32_t e = ctx->state[4];

  for (size_t i = 0u; i < 80u; ++i) {
    uint32_t f = 0u;
    uint32_t k = 0u;
    if (i < 20u) {
      f = (b & c) | ((~b) & d);
      k = 0x5a827999u;
    } else if (i < 40u) {
      f = b ^ c ^ d;
      k = 0x6ed9eba1u;
    } else if (i < 60u) {
      f = (b & c) | (b & d) | (c & d);
      k = 0x8f1bbcdcu;
    } else {
      f = b ^ c ^ d;
      k = 0xca62c1d6u;
    }

    uint32_t temp = rotl32(a, 5u) + f + e + k + w[i];
    e = d;
    d = c;
    c = rotl32(b, 30u);
    b = a;
    a = temp;
  }

  ctx->state[0] += a;
  ctx->state[1] += b;
  ctx->state[2] += c;
  ctx->state[3] += d;
  ctx->state[4] += e;
}

static void ws_sha1_init(ws_sha1_t *ctx) {
  ctx->state[0] = 0x67452301u;
  ctx->state[1] = 0xefcdab89u;
  ctx->state[2] = 0x98badcfeu;
  ctx->state[3] = 0x10325476u;
  ctx->state[4] = 0xc3d2e1f0u;
  ctx->bit_len = 0u;
  ctx->buffer_len = 0u;
}

static void ws_sha1_update(ws_sha1_t *ctx, const uint8_t *data, size_t len) {
  if (len == 0u) {
    return;
  }
  ctx->bit_len += (uint64_t)len * 8u;
  while (len > 0u) {
    size_t space = sizeof(ctx->buffer) - ctx->buffer_len;
    size_t take = len < space ? len : space;
    memcpy(ctx->buffer + ctx->buffer_len, data, take);
    ctx->buffer_len += take;
    data += take;
    len -= take;
    if (ctx->buffer_len == sizeof(ctx->buffer)) {
      ws_sha1_transform(ctx, ctx->buffer);
      ctx->buffer_len = 0u;
    }
  }
}

static void ws_sha1_final(ws_sha1_t *ctx, uint8_t digest[20]) {
  const uint64_t original_bit_len = ctx->bit_len;
  uint8_t pad = 0x80u;
  ws_sha1_update(ctx, &pad, 1u);
  uint8_t zero = 0u;
  while (ctx->buffer_len != 56u) {
    if (ctx->buffer_len == sizeof(ctx->buffer)) {
      ws_sha1_transform(ctx, ctx->buffer);
      ctx->buffer_len = 0u;
    }
    ws_sha1_update(ctx, &zero, 1u);
  }

  uint8_t len_be[8];
  jb_store_be64(len_be, original_bit_len);
  ws_sha1_update(ctx, len_be, sizeof(len_be));

  for (size_t i = 0u; i < 5u; ++i) {
    jb_store_be32(digest + (i * 4u), ctx->state[i]);
  }
}

static void base64_encode_20(const uint8_t input[20], char output[29]) {
  static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  size_t out = 0u;
  for (size_t i = 0u; i < 18u; i += 3u) {
    uint32_t v = ((uint32_t)input[i] << 16u) | ((uint32_t)input[i + 1u] << 8u) | input[i + 2u];
    output[out++] = table[(v >> 18u) & 0x3fu];
    output[out++] = table[(v >> 12u) & 0x3fu];
    output[out++] = table[(v >> 6u) & 0x3fu];
    output[out++] = table[v & 0x3fu];
  }

  uint32_t v = ((uint32_t)input[18] << 16u) | ((uint32_t)input[19] << 8u);
  output[out++] = table[(v >> 18u) & 0x3fu];
  output[out++] = table[(v >> 12u) & 0x3fu];
  output[out++] = table[(v >> 6u) & 0x3fu];
  output[out++] = '=';
  output[out] = '\0';
}
static void compute_accept_key(jb_http_span_t client_key, char out[29]) {
  static const char guid[] = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
  uint8_t digest[20];
  ws_sha1_t sha1;
  ws_sha1_init(&sha1);
  ws_sha1_update(&sha1, (const uint8_t *)client_key.data, client_key.length);
  ws_sha1_update(&sha1, (const uint8_t *)guid, strlen(guid));
  ws_sha1_final(&sha1, digest);
  base64_encode_20(digest, out);
}

static const char bad_request[] = "400 Bad Request";
/* The longest answer, see reject(). */
static const char wrong_version[] = "400 Bad Request\r\nSec-WebSocket-Version: 13";

/* Turn header lines in place into the form of struct jb_websocket_request. Each
 * pair is shorter than its line with CR LF, so it never reaches the next one.
 * False for a line of another form, which would hide a header from on_upgrade. */
static bool split_headers(char *text, size_t length) {
  jb_http_span_t rest = {text, length}, line, name, value;
  char *out = text;
  while (jb_http_next_line(&rest, &line)) {
    if (!jb_http_read_header(line, &name, &value))
      return false;
    memmove(out, name.data, name.length);
    out += name.length;
    *out++ = '\0';
    memmove(out, value.data, value.length);
    out += value.length;
    *out++ = '\0';
  }
  *out = '\0';
  return true;
}

static const char *after(const char *text) { return text + strlen(text) + 1u; }

/* First header with this name, starting at the given one, or NULL. */
static const char *find_header(const char *header, const char *name) {
  while (*header != '\0') {
    const jb_http_span_t span = {header, strlen(header)};
    if (jb_http_equals(span, name))
      return header;
    header = after(after(header));
  }
  return NULL;
}

const char *jb_websocket_request_get_header(const jb_websocket_request_t *request,
                                            const char *name) {
  if (request == NULL || name == NULL)
    return NULL;
  const char *header = find_header(request->headers, name);
  return header != NULL ? after(header) : NULL;
}

static bool list_has(const char *list, const char *token) {
  jb_http_span_t rest = {list, strlen(list)};
  for (;;) {
    const size_t comma = jb_http_find(rest, ",", 1u);
    const jb_http_span_t item = {rest.data, comma};
    if (jb_http_equals(jb_http_trim(item), token))
      return true;
    if (comma == rest.length)
      return false;
    rest = jb_http_skip(rest, comma + 1u);
  }
}

/* A list may continue in further headers with the same name. */
static bool has_token(const jb_websocket_request_t *request, const char *name, const char *token) {
  const char *header = find_header(request->headers, name);
  while (header != NULL && !list_has(after(header), token))
    header = find_header(after(after(header)), name);
  return header != NULL;
}

/* RFC 6455 4.2.1 wants HTTP/1.1 or higher, and HTTP/1.0 has no Upgrade. */
static bool is_upgrade_version(jb_http_span_t version) {
  return version.length == 8u && memcmp(version.data, "HTTP/1.", 7u) == 0 &&
         version.data[7] >= '1' && version.data[7] <= '9';
}

static const char *check_request_line(jb_http_span_t line, const char *path) {
  const size_t space = jb_http_find(line, " ", 1u);
  if (space == line.length)
    return bad_request;
  const jb_http_span_t method = {line.data, space};
  line = jb_http_skip(line, space + 1u);
  const size_t end = jb_http_find(line, " ", 1u);
  if (end == line.length)
    return bad_request;
  const jb_http_span_t target = {line.data, end};
  const size_t length = jb_http_find(target, "?", 1u);
  const jb_http_span_t version = jb_http_skip(line, end + 1u);
  if (method.length != 3u || memcmp(method.data, "GET", 3u) != 0 || length != strlen(path) ||
      memcmp(target.data, path, length) != 0)
    return "404 Not Found";
  return is_upgrade_version(version) ? NULL : bad_request;
}

static const char *check_headers(const jb_websocket_request_t *request) {
  const char *key = jb_websocket_request_get_header(request, "Sec-WebSocket-Key");
  const char *version = jb_websocket_request_get_header(request, "Sec-WebSocket-Version");
  if (version == NULL || strcmp(version, "13") != 0)
    return wrong_version;
  if (!has_token(request, "Upgrade", "websocket") || !has_token(request, "Connection", "Upgrade") ||
      key == NULL || key[0] == '\0' || strlen(key) >= 64u)
    return bad_request;
  return NULL;
}

/* Return the status of a refusal, or NULL to accept the request. */
static const char *check_upgrade(const jb_websocket_t *server, char *text, size_t length,
                                 jb_websocket_request_t *request) {
  jb_http_span_t rest = {text, length}, line = rest;
  if (jb_http_has_forbidden_byte(text, length))
    return bad_request;
  (void)jb_http_next_line(&rest, &line);
  const char *error = check_request_line(line, server->config->path);
  if (error != NULL)
    return error;
  char *headers = text + (length - rest.length);
  if (!split_headers(headers, rest.length))
    return bad_request;
  request->headers = headers;
  error = check_headers(request);
  if (error != NULL)
    return error;
  return server->callbacks.on_upgrade == NULL ||
                 server->callbacks.on_upgrade(request, server->user) == HAL_OK
             ? NULL
             : "403 Forbidden";
}

static void reject(const jb_websocket_config_t *config, void *connection, const char *status) {
  static const char prefix[] = "HTTP/1.1 ";
  static const char suffix[] = "\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
  char response[sizeof(prefix) + sizeof(wrong_version) + sizeof(suffix) - 3u];
  const size_t length = strlen(status);
  size_t sent;
  memcpy(response, prefix, sizeof(prefix) - 1u);
  memcpy(response + sizeof(prefix) - 1u, status, length);
  memcpy(response + sizeof(prefix) - 1u + length, suffix, sizeof(suffix) - 1u);
  (void)send_bytes(config, connection, response, sizeof(prefix) + length + sizeof(suffix) - 2u,
                   &sent);
}

static bool upgrade(const jb_websocket_config_t *config, void *connection, const char *key) {
  static const char prefix[] = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
                               "Connection: Upgrade\r\nSec-WebSocket-Accept: ";
  char response[sizeof(prefix) - 1u + 28u + 4u];
  const jb_http_span_t key_span = {key, strlen(key)};
  size_t sent;
  memcpy(response, prefix, sizeof(prefix) - 1u);
  compute_accept_key(key_span, response + sizeof(prefix) - 1u);
  memcpy(response + sizeof(prefix) - 1u + 28u, "\r\n\r\n", 4u);
  return send_bytes(config, connection, response, sizeof(response), &sent) == HAL_OK;
}

static void handshake(jb_websocket_t *server, size_t id, bool late) {
  jb_websocket_slot_t *slot = &server->slots[id];
  const jb_websocket_config_t *config = server->config;
  char *text = (char *)receive_area(server, id);
  jb_websocket_request_t request = {NULL};
  const char *error;
  if (late)
    error = "408 Request Timeout";
  else if (slot->used > config->max_request)
    error = "413 Payload Too Large";
  else {
    const jb_http_span_t received = {text, slot->used};
    const size_t end = jb_http_find(received, "\r\n\r\n", 4u);
    if (end == slot->used)
      return;
    error = check_upgrade(server, text, end + 2u, &request);
  }
  /* on_upgrade may have closed the clients. */
  if (slot->connection == NULL)
    return;
  if (error != NULL)
    reject(config, slot->connection, error);
  if (error != NULL || !upgrade(config, slot->connection,
                                jb_websocket_request_get_header(&request, "Sec-WebSocket-Key"))) {
    drop(server, id, PROTOCOL);
    return;
  }
  slot->used = 0u;
  slot->open = true;
  if (server->callbacks.on_connect != NULL)
    server->callbacks.on_connect((uint8_t)id, server->user);
}

static bool is_text(const uint8_t *data, size_t length) {
  return jb_utf8_validate((const char *)data, length, NULL) == HAL_OK;
}

static uint16_t received_code(const uint8_t *payload, size_t length) {
  if (length == 0u)
    return NORMAL;
  if (length == 1u || !is_wire_code(jb_load_be16(payload)))
    return PROTOCOL;
  return is_text(payload + 2u, length - 2u) ? jb_load_be16(payload) : INVALID_TEXT;
}

static void deliver(jb_websocket_t *server, size_t id, uint8_t opcode, const uint8_t *payload,
                    size_t length) {
  switch (opcode) {
  case TEXT:
  case BINARY:
    if (opcode == TEXT && !is_text(payload, length))
      (void)finish(server, id, INVALID_TEXT);
    else if (server->callbacks.on_message != NULL)
      server->callbacks.on_message((uint8_t)id, (jb_websocket_message_type_t)opcode, payload,
                                   length, server->user);
    break;
  case PING:
    (void)write_frame(server, id, PONG, payload, length);
    break;
  case PONG:
    break;
  case CLOSE:
    (void)finish(server, id, received_code(payload, length));
    break;
  default:
    (void)finish(server, id, UNSUPPORTED);
    break;
  }
}

/* Return the close code for a length the server does not take, zero for others. */
static uint16_t check_length(const uint8_t *frame, size_t length, size_t max_payload) {
  const uint8_t mark = frame[1] & 127u;
  /* RFC 6455 5.2 allows only the shortest form of a length. */
  if (mark == 126u && length < 126u)
    return PROTOCOL;
  const bool control = (frame[0] & 15u) >= CLOSE;
  return mark == 127u || length > max_payload || (control && length > 125u) ? TOO_BIG : 0u;
}

/* Return bytes consumed, zero for an incomplete frame or a closed client. */
static size_t read_frame(jb_websocket_t *server, size_t id, uint8_t *frame, size_t available) {
  if (available < 2u)
    return 0u;
  const uint8_t opcode = frame[0] & 15u;
  if ((frame[0] & 0xf0u) != 0x80u || opcode == 0u || (frame[1] & 0x80u) == 0u) {
    (void)finish(server, id, PROTOCOL);
    return 0u;
  }
  size_t length = frame[1] & 127u;
  const bool extended = length == 126u;
  const size_t header_size = extended ? 8u : 6u;
  if (extended && available < 4u)
    return 0u;
  if (extended)
    length = jb_load_be16(frame + 2u);
  const uint16_t refusal = check_length(frame, length, server->config->max_payload);
  if (refusal != 0u) {
    (void)finish(server, id, refusal);
    return 0u;
  }
  if (available < header_size + length)
    return 0u;
  uint8_t *payload = frame + header_size;
  const uint8_t *mask = payload - 4u;
  for (size_t i = 0u; i < length; ++i)
    payload[i] ^= mask[i & 3u];
  deliver(server, id, opcode, payload, length);
  return header_size + length;
}

static void frames(jb_websocket_t *server, size_t id) {
  jb_websocket_slot_t *slot = &server->slots[id];
  uint8_t *buffer = receive_area(server, id);
  size_t consumed = 0u;
  while (slot->open) {
    const size_t length = read_frame(server, id, buffer + consumed, slot->used - consumed);
    if (length == 0u)
      break;
    consumed += length;
  }
  /* A callback may already have released this slot. */
  if (slot->open && consumed != 0u) {
    slot->used -= consumed;
    memmove(buffer, buffer + consumed, slot->used);
  }
}

/* Read up to limit bytes in the receive area, false if the client is gone. */
static bool receive(jb_websocket_t *server, size_t id, size_t limit) {
  jb_websocket_slot_t *slot = &server->slots[id];
  const jb_websocket_config_t *config = server->config;
  const size_t capacity = limit - slot->used;
  size_t received = 0u;
  const hal_status_t status =
      config->transport->receive(config->transport_context, slot->connection,
                                 receive_area(server, id) + slot->used, capacity, &received);
  if (status == HAL_EAGAIN)
    return true;
  if (status != HAL_OK || received > capacity) {
    drop(server, id, NORMAL);
    return false;
  }
  slot->used += received;
  if (received != 0u) {
    slot->last_ms = now_ms(config);
    slot->ping = PING_NONE;
  }
  return true;
}

static void check_silence(jb_websocket_t *server, size_t id) {
  jb_websocket_slot_t *slot = &server->slots[id];
  const jb_websocket_config_t *config = server->config;
  const uint32_t half = config->client_idle_timeout_ms / 2u + config->client_idle_timeout_ms % 2u;
  const bool silent = jb_http_expired(now_ms(config), slot->last_ms, half);
  if (silent && slot->ping != PING_NONE) {
    drop(server, id, ABNORMAL);
    return;
  }
  if (silent) {
    slot->ping = PING_DUE;
    slot->last_ms = now_ms(config);
  }
  if (slot->ping == PING_DUE && write_frame(server, id, PING, NULL, 0u) == HAL_OK) {
    slot->ping = PING_SENT;
    slot->last_ms = now_ms(config);
  }
}

static void poll_slot(jb_websocket_t *server, size_t id) {
  const jb_websocket_slot_t *slot = &server->slots[id];
  const jb_websocket_config_t *config = server->config;
  if (slot->open) {
    /* Read first, because a CLOSE that has arrived tells more than a failed send. */
    if (receive(server, id, config->frame_capacity - unsent_capacity(config)))
      frames(server, id);
  } else {
    const bool late = jb_http_late(now_ms(config), slot->accepted_ms, slot->last_ms,
                                   slot->used != 0u, config->handshake_timeout_ms,
                                   config->first_byte_timeout_ms, config->idle_timeout_ms);
    if (receive(server, id, config->max_request + 1u))
      handshake(server, id, late);
  }
  if (slot->connection == NULL)
    return;
  /* A connection that has ended shows it only after its last bytes. */
  if (!connected(server, id))
    drop(server, id, NORMAL);
  else if (send_unsent(server, id) == HAL_EIO)
    drop(server, id, ABNORMAL);
  else if (slot->open)
    check_silence(server, id);
}

static size_t free_slot(const jb_websocket_t *server) {
  size_t id = 0u;
  while (id < server->config->max_clients && server->slots[id].connection != NULL)
    ++id;
  return id;
}

/* A callback that closed the clients may have closed the listener too. */
static void accept_clients(jb_websocket_t *server) {
  const jb_websocket_config_t *config = server->config;
  size_t budget = config->max_clients + 1u;
  jb_net_endpoint_t remote;
  uint32_t accepted_ms;
  void *connection;
  while (!server->closed &&
         (connection = jb_http_accept_live(config->transport, config->transport_context, &budget,
                                           &remote, &accepted_ms)) != NULL) {
    const size_t id = free_slot(server);
    if (id == config->max_clients) {
      reject(config, connection, "503 Service Unavailable");
      config->transport->close(config->transport_context, connection);
      return;
    }
    server->slots[id].connection = connection;
    server->slots[id].accepted_ms = accepted_ms;
    poll_slot(server, id);
  }
}

void jb_websocket_poll(jb_websocket_t *server) {
  if (server == NULL || server->polling)
    return;
  server->polling = true;
  server->closed = false;
  for (size_t i = 0u; i < server->config->max_clients; ++i)
    if (server->slots[i].connection != NULL)
      poll_slot(server, i);
  accept_clients(server);
  server->polling = false;
}

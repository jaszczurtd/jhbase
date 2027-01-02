#ifndef JB_LIBRARY_EXERCISE_H
#define JB_LIBRARY_EXERCISE_H
#include "jb/endian.h"
#include "jb/http_files.h"
#include "jb/json_number.h"
#include "jb/json_pointer.h"
#include "jb/json_writer.h"
#include "jb/literal.h"
#include "jb/sha256.h"
#include "jb/websocket.h"
#include <jb/array.h>
#include <string.h>
#ifdef JB_TEST_UNICODE
#include "jb/unicode.h"
#endif

/* A client that sends one request and keeps the answer. */
typedef struct {
  const char *request;
  bool accepted;
  char answer[256];
  size_t length;
} exercise_client_t;

static inline hal_status_t exercise_accept(void *context, void **out_connection,
                                           jb_net_endpoint_t *out_remote) {
  exercise_client_t *client = (exercise_client_t *)context;
  if (client->accepted) {
    return HAL_EAGAIN;
  }
  client->accepted = true;
  *out_connection = client;
  out_remote->family = JB_NET_AF_INET;
  return HAL_OK;
}

static inline hal_status_t exercise_receive(void *context, void *connection, void *buffer,
                                            size_t capacity, size_t *out_length) {
  (void)connection;
  const char *request = ((const exercise_client_t *)context)->request;
  *out_length = strlen(request);
  if (*out_length > capacity) {
    return HAL_EIO;
  }
  memcpy(buffer, request, *out_length);
  return HAL_OK;
}

static inline hal_status_t exercise_send(void *context, void *connection, const void *data,
                                         size_t length, size_t *out_sent) {
  (void)connection;
  exercise_client_t *client = (exercise_client_t *)context;
  if (length > sizeof(client->answer) - client->length) {
    return HAL_EIO;
  }
  memcpy(client->answer + client->length, data, length);
  client->length += length;
  *out_sent = length;
  return HAL_OK;
}

static inline bool exercise_is_connected(void *context, void *connection) {
  return context == connection;
}

static inline void exercise_close(void *context, void *connection) {
  (void)context;
  (void)connection;
}

static inline uint32_t exercise_clock(void *context) {
  (void)context;
  return 0u;
}

static inline hal_status_t exercise_stat(const char *path, jb_http_file_info_t *out_info,
                                         void *user) {
  (void)user;
  out_info->exists = strcmp(path, "/www/a.txt") == 0;
  out_info->size = 4u;
  return HAL_OK;
}

static inline hal_status_t exercise_read(const char *path, size_t offset, void *buffer,
                                         size_t capacity, size_t *out_length, void *user) {
  (void)path;
  (void)user;
  if (offset == 0u && capacity >= 4u) {
    memcpy(buffer, "text", 4u);
    *out_length = 4u;
  }
  return HAL_OK;
}

static const jb_transport_t exercise_transport = {exercise_accept, exercise_receive,
                                                  exercise_send,   exercise_is_connected,
                                                  exercise_close,  exercise_clock};

static inline bool websocket_exercise(void) {
  static exercise_client_t client = {
      "GET /ws HTTP/1.1\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n",
      false,
      {0},
      0u};
  static const jb_websocket_config_t config = {
      &exercise_transport, &client, "/ws", 1u, 160u, 8u, 28u, 0u, 0u, 0u, 0u, true};
  static _Alignas(void *) unsigned char memory[JB_WEBSOCKET_MEMORY_SIZE(1u, 160u, 8u, 28u)];
  static jb_websocket_t server;
  if (jb_websocket_init(&server, &config, memory, sizeof(memory)) != HAL_OK)
    return false;
  jb_websocket_poll(&server);
  const hal_status_t status = jb_websocket_send(&server, 0u, JB_WEBSOCKET_MESSAGE_TEXT, "ok", 2u);
  jb_websocket_close_clients(&server);
  return status == HAL_OK && client.length >= 4u &&
         memcmp(client.answer + client.length - 4u, "\x81\x02ok", 4u) == 0;
}

static inline bool http_exercise(void) {
  static exercise_client_t client = {"GET /f/a.txt HTTP/1.1\r\nHost: unit\r\n\r\n", false, {0}, 0u};
  static const jb_http_server_config_t server_config = {
      &exercise_transport, &client, 2u, 8u, 1u, 64u, 4u, 4u, 200u, 32u, 0u, 0u, 0u, 0u};
  static void *server_memory[(JB_HTTP_SERVER_MEMORY_SIZE(2u, 8u, 1u, 64u, 4u, 200u, 32u) +
                              sizeof(void *) - 1u) /
                             sizeof(void *)];
  static jb_http_server_t server;
  static const jb_http_files_config_t files_config = {&server, 1u, 16u, 16u};
  static void
      *files_memory[(JB_HTTP_FILES_MEMORY_SIZE(1u, 16u) + sizeof(void *) - 1u) / sizeof(void *)];
  static jb_http_files_t files;
  jb_http_mount_config_t mount;
  memset(&mount, 0, sizeof(mount));
  mount.url_prefix = "/f";
  mount.fs_root = "/www";
  mount.stat = exercise_stat;
  mount.read = exercise_read;
  if (jb_http_server_init(&server, &server_config, server_memory, sizeof(server_memory)) !=
          HAL_OK ||
      jb_http_files_init(&files, &files_config, files_memory, sizeof(files_memory)) != HAL_OK ||
      jb_http_files_mount(&files, &mount) != HAL_OK) {
    return false;
  }
  jb_http_server_poll(&server);
  static const char status[] = "HTTP/1.1 200 OK\r\n", body[] = "\r\n\r\ntext";
  return client.length > sizeof(status) + sizeof(body) &&
         memcmp(client.answer, status, sizeof(status) - 1u) == 0 &&
         memcmp(client.answer + client.length + 1u - sizeof(body), body, sizeof(body) - 1u) == 0;
}

/* Shared by the freestanding linker probe and the host allocation guard. */
static inline int library_exercise(void) {
#ifdef JB_TEST_UNICODE
  static int32_t unicode_work[8];
  const char *normalized = NULL;
  size_t normalized_length = 0;
  if (jb_unicode_nfc("e\xcc\x81", 3, unicode_work, COUNTOF(unicode_work), 100, &normalized,
                     &normalized_length) != HAL_OK ||
      normalized_length != 2 || (unsigned char)normalized[0] != 0xc3 ||
      (unsigned char)normalized[1] != 0xa9) {
    return 8;
  }
#endif
  static jb_sha256_context_t sha;
  uint8_t digest[JB_SHA256_DIGEST_BYTES];
  jb_sha256_init(&sha);
  jb_sha256_update(&sha, (const uint8_t *)"abc", 3u);
  jb_sha256_final(&sha, digest);
  if (jb_load_be32(digest) != 0xba7816bfu || jb_load_le16(digest + 30) != 0xad15u) {
    return 10;
  }
  if (!http_exercise() || !websocket_exercise()) {
    return 11;
  }
  static const char input[] = "{\"id\":18446744073709551615,\"gain\":0.22,\"unit\":\"V\"}";
  static jb_json_token_t tokens[4];
  static unsigned char parsing[256], numbers[4096], writing[512];
  static char output[256], literal[48];
  const jb_json_limits_t limits = {sizeof(input) - 1, COUNTOF(tokens), 1, 16, 32, 3, 64};
  const jb_json_workspace_t parse_work = {parsing, sizeof(parsing)},
                            number_work = {numbers, sizeof(numbers)};
  const jb_json_span_t source = {input, sizeof(input) - 1}, id_key = {"id", 2},
                       gain_key = {"gain", 4}, unit_key = {"unit", 4}, volts = {"V", 1};
  jb_json_doc_t doc;
  if (jb_json_parse(source, &limits, tokens, COUNTOF(tokens), parse_work, &doc, NULL) != HAL_OK) {
    return 1;
  }
  jb_json_node_t root, id, gain, unit;
  if (jb_json_root(&doc, &root) != HAL_OK || jb_json_find(root, id_key, &id) != HAL_OK ||
      jb_json_find(root, gain_key, &gain) != HAL_OK ||
      jb_json_find(root, unit_key, &unit) != HAL_OK) {
    return 2;
  }
  uint64_t identifier;
  float small;
  double wide;
  const jb_json_float_options_t options = {true, true, 1000000};
  if (jb_json_get_u64(id, &identifier) != HAL_OK || identifier != UINT64_MAX ||
      jb_json_get_f32(gain, &options, number_work, &small) != HAL_OK ||
      jb_json_get_f64(gain, &options, number_work, &wide) != HAL_OK) {
    return 3;
  }
  bool same;
  size_t required;
  jb_json_node_t pointed;
  if (jb_json_pointer_copy(gain, literal, sizeof(literal), &required) != HAL_OK || required != 5 ||
      jb_json_pointer_get(&doc, (jb_json_span_t){literal, required}, &pointed) != HAL_OK ||
      pointed.index != gain.index) {
    return 9;
  }
  if (jb_json_string_equal(unit, volts, &same) != HAL_OK || !same ||
      jb_json_string_cstr(unit, literal, sizeof(literal), &required) != HAL_OK || required != 2) {
    return 4;
  }
  if (jb_c_literal(gain, JB_C_F32, number_work, 1000000, literal, sizeof(literal), &required) !=
      HAL_OK) {
    return 5;
  }
  jb_json_writer_t writer;
  const jb_json_writer_limits_t bounds = {sizeof(output), 2, 4, 64, 128};
  jb_json_buffer_t buffer = {output, sizeof(output), 0};
  const jb_json_workspace_t work = {writing, sizeof(writing)};
  if (jb_json_writer_init(&writer, &bounds, work, jb_json_buffer_sink, &buffer) != HAL_OK) {
    return 6;
  }
  (void)jb_json_writer_array_begin(&writer);
  (void)jb_json_writer_node(&writer, root);
  (void)jb_json_writer_f32(&writer, small);
  (void)jb_json_writer_f64(&writer, wide);
  (void)jb_json_writer_u64(&writer, identifier);
  (void)jb_json_writer_i64(&writer, INT64_MIN);
  (void)jb_json_writer_string(&writer, (jb_json_span_t){"a\0b", 3});
  (void)jb_json_writer_array_end(&writer);
  return jb_json_writer_finish(&writer, &required) == HAL_OK ? 0 : 7;
}
#endif

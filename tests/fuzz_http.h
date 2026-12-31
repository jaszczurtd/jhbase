#ifndef JB_FUZZ_HTTP_H
#define JB_FUZZ_HTTP_H
#include "jb/http_server.h"
#include "memory_transport.h"
#include <stdlib.h>
#include <string.h>

#define FUZZ_HTTP_TIMEOUT_MS 10000u

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static inline void require(bool condition) {
  if (!condition)
    abort();
}

/* Send a request in pieces and take the answer in pieces of the same size. */
static inline const memory_connection_t *fuzz_http_exchange(jb_http_server_t *server,
                                                            memory_network_t *network,
                                                            const uint8_t *data, size_t size,
                                                            size_t piece) {
  memory_network_reset(network);
  memory_connection_t *client = memory_connect(network, NULL, 0u);
  size_t given = 0u;
  do {
    const size_t rest = size - given;
    const size_t length = rest < piece ? rest : piece;
    if (length != 0u)
      memory_client_sends(client, data + given, length);
    given += length;
    client->send_capacity = piece;
    jb_http_server_poll(server);
    /* Nothing else ends a connection whose request stays incomplete. */
    network->now_ms += given == size && client->sent_length == 0u ? FUZZ_HTTP_TIMEOUT_MS : 1u;
  } while (client->open);
  return client;
}

/* The method is the first word of a request, which may end early. */
static inline bool fuzz_http_is_head(const uint8_t *data, size_t size) {
  return size >= 4u && memcmp(data, "HEAD", 4u) == 0 &&
         (size == 4u || data[4] == ' ' || data[4] == '\r' || data[4] == '\0');
}

/* The answer is one complete message; return the number of lines in its head. */
static inline size_t fuzz_http_check_answer(const memory_connection_t *client, bool head_request) {
  const char *line = client->sent;
  require(strncmp(line, "HTTP/1.1 ", 9u) == 0);
  size_t lines = 0u, content_length = 0u;
  for (;;) {
    const char *end = strchr(line, '\r');
    require(end != NULL && end[1] == '\n' && memchr(line, '\n', (size_t)(end - line)) == NULL);
    if (end == line)
      break;
    if (++lines == 3u) {
      require(strncmp(line, "Content-Length: ", 16u) == 0);
      content_length = (size_t)strtoul(line + 16, NULL, 10);
    }
    line = end + 2;
  }
  const size_t body_length = client->sent_length - (size_t)(line + 2 - client->sent);
  require(body_length == (head_request ? 0u : content_length));
  return lines;
}

/* The answer must not depend on how the bytes arrive. Return the number of
 * lines in its head, or zero when the server closed without an answer. */
static inline size_t fuzz_http_request(jb_http_server_t *server, memory_network_t *network,
                                       const uint8_t *data, size_t size) {
  static memory_connection_t whole;
  whole = *fuzz_http_exchange(server, network, data, size, MEMORY_BYTES);
  const memory_connection_t *client =
      fuzz_http_exchange(server, network, data, size, 1u + size % 61u);
  require(client->sent_length == whole.sent_length &&
          memcmp(client->sent, whole.sent, whole.sent_length) == 0);
  if (client->sent_length == 0u)
    return 0u;
  return fuzz_http_check_answer(client, fuzz_http_is_head(data, size));
}

#endif

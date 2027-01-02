#include "jb/websocket.h"
#include "memory_transport.h"
#include <stdlib.h>
#include <string.h>

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static jb_websocket_t server;
static memory_network_t network;
static jb_websocket_config_t config = {
    &memory_transport, &network, "/ws", 1u, 510u, 256u, 524u, 5000u, 15000u, 5000u, 8u, false};
static _Alignas(void *) unsigned char storage[JB_WEBSOCKET_MEMORY_SIZE(1u, 510u, 256u, 524u)];

static hal_status_t on_upgrade(const jb_websocket_request_t *request, void *user) {
  (void)user;
  const char *origin = jb_websocket_request_get_header(request, "Origin");
  return origin == NULL || strcmp(origin, "http://fuzz") == 0 ? HAL_OK : HAL_EAUTH;
}

static void on_message(jb_websocket_client_t client, jb_websocket_message_type_t type,
                       const uint8_t *data, size_t length, void *user) {
  const uint8_t actions = *(const uint8_t *)user;
  if ((actions & 4u) != 0u)
    (void)jb_websocket_send(&server, client, type, data, length);
  if ((actions & 1u) != 0u)
    (void)jb_websocket_close(&server, client, 1000u);
  if ((actions & 2u) != 0u)
    jb_websocket_close_clients(&server);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  static const char upgrade[] =
      "GET /ws HTTP/1.1\r\nHost: fuzz\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\nSec-WebSocket-Version: 13\r\n\r\n";
  static const jb_websocket_callbacks_t callbacks = {NULL, on_message, NULL, on_upgrade};
  /* The opcode constrains the first byte. Vary actions with the third byte. */
  uint8_t actions = size > 2u ? data[2] : 0u;
  if (size > 1024u)
    size = 1024u;
  memory_network_reset(&network);
  config.finish_partial_frames = (actions & 16u) == 0u;
  if (jb_websocket_init(&server, &config, storage, sizeof(storage)) != HAL_OK ||
      jb_websocket_set_callbacks(&server, &callbacks, &actions) != HAL_OK)
    abort();
  memory_connection_t *c = memory_connect(&network, upgrade, sizeof(upgrade) - 1u);
  jb_websocket_poll(&server);
  if (jb_websocket_client_count(&server) != 1u)
    abort();
  memory_client_sends(c, data, size);
  while (c->open && c->received_read < c->received_length) {
    const size_t before = c->received_read;
    /* A narrow connection leaves the rest of most answers to later polls. */
    c->send_capacity = (actions & 8u) != 0u ? 3u : SIZE_MAX;
    ++network.now_ms;
    jb_websocket_poll(&server);
    if (c->open && c->received_read == before)
      abort();
  }
  jb_websocket_close_clients(&server);
  memory_network_reset(&network);
  memory_connect(&network, data, size);
  jb_websocket_poll(&server);
  jb_websocket_close_clients(&server);
  return 0;
}

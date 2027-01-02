# WebSocket server

Use [websocket.h](../../include/jb/websocket.h) to exchange text and binary
messages with several clients. The server accepts masked messages that fit
in one frame, replies to ping and handles close frames. It uses the same
[transport](http_server.md#transport) as the HTTP server. Give each server
a separate listener, configuration and storage.

## Echo messages

Open the listener, pass its transport and context to `start` and check for
`HAL_OK`. This example accepts two clients on `/ws` and echoes messages up to
256 bytes. It drops a reply if the transport has no room.

```c
#include <jb/websocket.h>

static jb_websocket_t server;
static _Alignas(void *) unsigned char memory[JB_WEBSOCKET_MEMORY_SIZE(2, 510, 256, 524)];

static void echo(jb_websocket_client_t client, jb_websocket_message_type_t type,
                 const uint8_t *data, size_t length, void *user) {
  (void)user;
  (void)jb_websocket_send(&server, client, type, data, length);
}

hal_status_t start(const jb_transport_t *transport, void *listener) {
  static jb_websocket_config_t config;
  config = (jb_websocket_config_t){
      .transport = transport, .transport_context = listener, .path = "/ws",
      .max_clients = 2, .max_request = 510, .max_payload = 256, .frame_capacity = 524,
      .first_byte_timeout_ms = 5000, .handshake_timeout_ms = 15000, .idle_timeout_ms = 5000,
      .client_idle_timeout_ms = 30000, .finish_partial_frames = true};
  const jb_websocket_callbacks_t callbacks = {.on_message = echo};
  hal_status_t status = jb_websocket_init(&server, &config, memory, sizeof(memory));
  if (status != HAL_OK)
    return status;
  return jb_websocket_set_callbacks(&server, &callbacks, NULL);
}
```

Call `jb_websocket_poll(&server)` regularly from one task. The server checks
the path without the query and calls `on_connect` after writing the entire
101 response. A pending handshake occupies a client slot. The example allows
5 seconds for the first byte, 5 seconds between reads and 15 seconds in total.
Each timeout is checked before reading. Zero disables that timeout.

Each poll serves the connected clients before it accepts new ones. A client
that reloads a page can therefore return in the same poll that reads the end
of its old connection.

You may send a reply or close clients from a callback. Copy any message bytes
you need after the callback returns. To stop, call
`jb_websocket_close_clients(&server)` and close the listener, also from
a callback. An index can refer to another client after disconnect.

## Clients that disappear

A phone that leaves the Wi-Fi range does not close its connection.
`client_idle_timeout_ms` keeps such a client from occupying a slot forever.
After half of this time without a received byte the server sends a ping, which
a browser answers by itself. If nothing arrives for the other half, the server
drops the client and reports 1006 to `on_disconnect`. Zero disables this check.

## Accept only your own page

A browser lets any web page connect to your server, even if the server is
reachable only from the local network. Set `on_upgrade` to read the request
headers and decide before the server accepts the connection. This callback
takes the allowed address, for example `http://device.local`, from `user`:

```c
static hal_status_t check_origin(const jb_websocket_request_t *request, void *user) {
  const char *origin = jb_websocket_request_get_header(request, "Origin");
  return origin == NULL || strcmp(origin, (const char *)user) == 0 ? HAL_OK : HAL_EAUTH;
}
```

If the callback returns another status than `HAL_OK`, the client gets 403.
A page cannot change the `Origin` sent by the browser. Other programs can omit
it or send any value, so this check does not replace a login.

## Storage and writes

Keep the configuration, transport, context and memory valid while the server
uses them. For limits selected at run time, call `jb_websocket_memory_size`
and provide that many bytes aligned for a pointer. Each client reuses its
request buffer for frames. Allow at least eight bytes above the payload limit
for the frame header and mask. All clients share one transmit buffer.
The payload limit applies to control frames too. Set it to at least two bytes
for a close code. With a one-byte limit a local close releases the connection
without a frame, and the server reports 1009 for a received two-byte code.

A full transport often takes only the beginning of a frame. With
`finish_partial_frames` the server keeps the rest, sends it in later polls and
`jb_websocket_send` returns `HAL_OK`. If the rest still does not fit when you
close the client, it is lost and `jb_websocket_close` returns `HAL_EIO`. The
option needs a `frame_capacity` of at least `2 * max_payload + 12` bytes.
Without it the server closes the connection, reports 1006 to `on_disconnect`
and returns `HAL_EIO`, as after a write error.

`HAL_EAGAIN` means that no byte of the message went out, and you can retry it
later. A broadcast attempts each open client and returns the first error. Use
`sent_count` to find out how many sends succeeded.

The server answers a ping with a pong in the same poll. If the pong cannot
start at once, the server skips it and keeps the connection open. A later poll
does not retry the reply.

## Text and close codes

If a client sends text that is not valid UTF-8, the server closes the
connection with 1007 and does not call `on_message`. Make sure that the text
you send is valid, because the server does not check it.

`jb_websocket_close` passes any code to `on_disconnect`, but a close frame may
carry only 1000 to 1003, 1007 to 1014 and 3000 to 4999. For other codes the
server sends a close frame without a code. A client that sends a forbidden code
gets 1002.

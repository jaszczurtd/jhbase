#ifndef JB_WEBSOCKET_H
#define JB_WEBSOCKET_H

/** @file websocket.h
 * Poll-driven WebSocket server. One owner per instance. The caller opens the
 * listener, supplies the storage and closes the listener after closing clients.
 * An instance accepts masked single-frame text and binary messages and handles
 * CLOSE and PING. If a PONG cannot start at once, the server skips that reply
 * without retrying and keeps the connection open. Text with invalid UTF-8
 * closes the connection with 1007, a payload above max_payload or above 125
 * bytes in a control frame and any 64-bit length with 1009, an unknown opcode
 * with 1003 and any other malformed frame, also a fragment or one without
 * a mask, with 1002. No extensions or fragmentation.
 * The answer to CLOSE repeats the received code, or carries 1000 if there was
 * none. A code that must not appear on the wire or a single byte gives 1002, a
 * reason with invalid UTF-8 after a permitted code gives 1007. on_disconnect
 * gets the same code, even if the answer cannot go out.
 * Transport operations must not call back into the server.
 */
#include "jb/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Index of an open client. The index may be reused after disconnect. */
typedef uint8_t jb_websocket_client_t;

/** Message opcodes for send and receive. */
typedef enum {
  JB_WEBSOCKET_MESSAGE_TEXT = 1,
  JB_WEBSOCKET_MESSAGE_BINARY = 2
} jb_websocket_message_type_t;

/** Upgrade request passed to on_upgrade, valid until that call returns. */
typedef struct jb_websocket_request jb_websocket_request_t;

/** Optional callbacks. Each may send, close a client or close all clients.
 * Data is valid until on_message returns. Polling recursively has no effect. */
typedef struct {
  void (*on_connect)(jb_websocket_client_t client, void *user);
  void (*on_message)(jb_websocket_client_t client, jb_websocket_message_type_t type,
                     const uint8_t *data, size_t length, void *user);
  void (*on_disconnect)(jb_websocket_client_t client, uint16_t code, void *user);
  /** Decide about a correct Upgrade request before the 101 response. HAL_OK
   * accepts it. Any other status sends 403 and closes the connection. Without
   * this callback the server accepts requests from every Origin. The server
   * checks the path, the version and the Upgrade and Connection headers itself.
   * It takes any Sec-WebSocket-Key of 1 to 63 characters without decoding it.
   * Closing all clients also closes the asking connection, without an answer. */
  hal_status_t (*on_upgrade)(const jb_websocket_request_t *request, void *user);
} jb_websocket_callbacks_t;

/** Immutable until the last use of the server, including transport.
 * The path bytes may change between polls when there are no clients.
 * The query is stripped from the request before the exact comparison.
 * Timeouts in milliseconds, zero disables each one. */
typedef struct {
  const jb_transport_t *transport; /**< Complete, nonblocking operations. */
  void *transport_context;         /**< Passed to all operations, may be NULL. */
  const char *path;                /**< Initial path starting with '/', excluding query. */
  size_t max_clients;              /**< 1 to 255 inclusive. */
  size_t max_request;              /**< Maximum Upgrade request bytes, at least one. */
  size_t max_payload;              /**< Applies to all frames. At least one. Wire limit 65535. */
  size_t frame_capacity;           /**< At least max_payload + 8 bytes, or 2 * max_payload + 12
                                        with finish_partial_frames. */
  uint32_t first_byte_timeout_ms;  /**< From acceptance until first byte. */
  uint32_t handshake_timeout_ms;   /**< From acceptance until complete request. */
  uint32_t idle_timeout_ms;        /**< Between reads of an incomplete request. */
  uint32_t client_idle_timeout_ms; /**< Silence of an open client, see jb_websocket_poll(). */
  bool finish_partial_frames;      /**< Keep the rest of a partly sent frame and send it later
                                        instead of closing the client, see jb_websocket_send(). */
} jb_websocket_config_t;

/** Private slot layout used by JB_WEBSOCKET_MEMORY_SIZE. */
typedef struct {
  void *connection;
  size_t used;
  size_t unsent;
  uint32_t accepted_ms;
  uint32_t last_ms;
  uint8_t ping;
  bool open;
} jb_websocket_slot_t;

/** Server state. Only use through the functions below. */
typedef struct {
  const jb_websocket_config_t *config;
  jb_websocket_slot_t *slots;
  uint8_t *rx;
  uint8_t *tx;
  jb_websocket_callbacks_t callbacks;
  void *user;
  bool polling;
  bool closed;
} jb_websocket_t;

JB_STATIC_ASSERT(JB_ALIGNOF(jb_websocket_slot_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_websocket_t) == JB_ALIGNOF(void *),
                 "jb requires natural WebSocket layout");

/** Storage in bytes for known valid, representable constant limits.
 * Request and frame share the receive area. Only one send runs at a time. */
#define JB_WEBSOCKET_MEMORY_SIZE(clients, request, payload, frame)                                 \
  ((size_t)(clients) *                                                                             \
       (sizeof(jb_websocket_slot_t) +                                                              \
        ((size_t)(request) + 1u > (size_t)(frame) ? (size_t)(request) + 1u : (size_t)(frame))) +   \
   (size_t)(payload) + 4u)

/** Validate config and calculate storage.
 * @param config Limits, path and transport.
 * @param out_size Required bytes, zero on failure if non-NULL.
 * @return HAL_OK, HAL_EINVAL for NULL, incomplete transport or invalid limits/path,
 *         HAL_EOVERFLOW if the byte counts do not fit size_t. */
hal_status_t jb_websocket_memory_size(const jb_websocket_config_t *config, size_t *out_size);

/** Initialize an unused instance with no callbacks. On failure nothing changes.
 * @param server Destination. Close all clients before reinitializing outside callbacks.
 * @param config Borrowed settings, as for jb_websocket_memory_size().
 * @param memory Exclusive non-overlapping storage aligned for a pointer.
 * @param size Available bytes.
 * @return As jb_websocket_memory_size(), HAL_EINVAL for NULL or misalignment,
 *         HAL_ENOMEM for insufficient storage. */
hal_status_t jb_websocket_init(jb_websocket_t *server, const jb_websocket_config_t *config,
                               void *memory, size_t size);

/** Replace callbacks.
 * @param server Initialized instance.
 * @param callbacks Copied by value, NULL removes all callbacks.
 * @param user Borrowed callback context, may be NULL.
 * @return HAL_OK or HAL_EINVAL for NULL server. */
hal_status_t jb_websocket_set_callbacks(jb_websocket_t *server,
                                        const jb_websocket_callbacks_t *callbacks, void *user);

/** Find a header of an Upgrade request. A browser sends the address of the page
 * that opens the connection in Origin. Other programs can send any value.
 * @param request Request passed to on_upgrade.
 * @param name Header name, ASCII case is ignored.
 * @return Value without surrounding blanks, valid until on_upgrade returns. The
 *         first one if the header repeats. NULL if it is absent or an argument
 *         is NULL. */
const char *jb_websocket_request_get_header(const jb_websocket_request_t *request,
                                            const char *name);

/** Serve the connected clients, then accept at most max_clients + 1 connections,
 * including ones that have already ended, and serve these too. A slot released
 * earlier in the same poll takes a new client. A full server replies 503 to one
 * connection and accepts no more in this poll.
 * Check handshake deadlines before reading (408 at or past a limit).
 * Each client has at most one receive per poll. A complete request gets its
 * answer in this poll. Short successful writes continue while making progress.
 * A stalled or failed Upgrade reply closes the connection. After Upgrade a
 * failed receive or lost connection reports disconnect code 1000, a failed send
 * 1006. The server keeps reading while the rest of a partly sent frame waits.
 * Open only after sending all of the 101 response. A failed handshake closes
 * without a disconnect callback. No work on a recursive call.
 *
 * A refused request gets 404 for another path or a method other than GET, 403
 * from on_upgrade, 408 at or past a limit, 413 above max_request and 400 in
 * other cases. In a complete request the server first looks for a NUL and for
 * a CR or LF that does not end a line. Then it checks the method and path, the
 * protocol (HTTP/1.1 to HTTP/1.9), whether each header line starts with a name
 * without blanks and a colon right behind it, and then the headers, starting
 * with Sec-WebSocket-Version. If that one is absent or not 13, the answer names
 * the supported version.
 *
 * With client_idle_timeout_ms set, an open client that sends nothing for half of
 * that time, rounded up, gets a PING. If nothing arrives for another half after
 * the PING, the server drops the connection with code 1006 and sends no CLOSE.
 * Every received byte starts the time again, so a client that only answers PING
 * stays open. If there is no room for the PING, polls retry it until the other
 * half passes and then drop the client. Progress of the rest of a partly sent
 * frame starts the current half again, a new frame does not. For each client
 * a poll reads, checks the connection, sends the rest of a frame and then checks
 * the time, so received bytes count even if the previous poll was long ago.
 * @param server Initialized instance, NULL is ignored. */
void jb_websocket_poll(jb_websocket_t *server);

/** Drop all connections. Open clients get one disconnect callback with 1000.
 * From a disconnect callback this finishes closing the remaining clients
 * before returning. From any callback it also stops the running poll from
 * accepting connections, so the callback may close the listener next.
 * @param server Initialized instance, NULL is ignored. */
void jb_websocket_close_clients(jb_websocket_t *server);

/** @param server Initialized instance, may be NULL.
 * @return Count of upgraded clients, zero for NULL. A lost connection counts
 *         until the next poll. */
size_t jb_websocket_client_count(const jb_websocket_t *server);

/** @param server Initialized instance, may be NULL.
 * @param client Slot index.
 * @return Whether the client is open and connected, false for NULL. */
bool jb_websocket_is_connected(const jb_websocket_t *server, jb_websocket_client_t client);

/** Send a complete frame.
 * If the transport takes only a part of it and finish_partial_frames is set,
 * the server keeps the rest and returns HAL_OK. The rest goes out in later polls
 * or before the next frame to this client. It is lost if the connection ends
 * earlier, see also jb_websocket_close().
 * @param server Initialized instance.
 * @param client Open slot.
 * @param type Text or binary. The caller provides text as valid UTF-8.
 * @param data Payload, NULL allowed for length zero.
 * @param length Payload bytes.
 * @return HAL_OK, HAL_ENOENT for a slot not open, HAL_ESTATE for a disconnected
 *         peer, HAL_EINVAL for NULL server or invalid type/data, HAL_EOVERFLOW
 *         beyond the payload or 16-bit wire limit, HAL_EAGAIN if no byte of
 *         this frame could go out (retry later), HAL_EIO for an error or for a
 *         partial write without finish_partial_frames (disconnect with 1006). */
hal_status_t jb_websocket_send(jb_websocket_t *server, jb_websocket_client_t client,
                               jb_websocket_message_type_t type, const void *data, size_t length);

/** Attempt a send to each open slot in index order.
 * @param server Initialized instance.
 * @param type Text or binary.
 * @param data Payload, NULL allowed for length zero.
 * @param length Payload bytes.
 * @param sent_count Successful sends, zero on invalid input. May be NULL.
 * @return First send error as in jb_websocket_send(), or HAL_OK even if empty.
 *         Type, data and configured limit are checked even if empty. The wire
 *         limit is checked by each send. */
hal_status_t jb_websocket_broadcast(jb_websocket_t *server, jb_websocket_message_type_t type,
                                    const void *data, size_t length, size_t *sent_count);

/** Attempt a close frame, release the connection, then notify on_disconnect.
 * The close frame is not sent if the rest of an earlier frame still does not fit.
 * A payload limit of one cannot carry the two-byte code. In that case the
 * server releases the client without sending the frame.
 * @param server Initialized instance.
 * @param client Slot index.
 * @param code Close code reported even when the frame cannot be sent. The frame
 *        carries 1000 to 1003, 1007 to 1014 and 3000 to 4999. For other codes
 *        it is empty, because they must not appear on the wire.
 * @return HAL_OK, HAL_ENOENT when not connected (the next poll reports a lost
 *         connection), HAL_EINVAL for NULL server, HAL_EIO if the rest of an
 *         earlier frame could not go out and is lost. The client is released
 *         in this case too. */
hal_status_t jb_websocket_close(jb_websocket_t *server, jb_websocket_client_t client,
                                uint16_t code);

#ifdef __cplusplus
}
#endif
#endif

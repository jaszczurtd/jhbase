#ifndef JB_TRANSPORT_H
#define JB_TRANSPORT_H

/** @file transport.h
 * Connections and time as a server sees them. Whoever implements the
 * operations opens the listener and decides what a connection is: a socket on
 * a host, a TCP connection of the firmware network stack or a buffer in a test.
 */
#include "jb/net.h"
#include "jb/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Operations of a transport. All of them are required and none may wait.
 * context is the pointer given to the server together with this structure;
 * connection is a pointer returned by accept and not closed yet.
 */
typedef struct {
  /** Take the next pending connection.
   * @param context Transport context.
   * @param out_connection Receives a non-NULL connection on HAL_OK.
   * @param out_remote Receives the address of the peer on HAL_OK; it is zero on entry.
   * @return HAL_OK, HAL_EAGAIN when nothing is pending, or another status.
   *         The server tries again in its next poll in every case.
   */
  hal_status_t (*accept)(void *context, void **out_connection, jb_net_endpoint_t *out_remote);

  /** Read bytes that already arrived.
   * @param context Transport context.
   * @param connection Open connection.
   * @param buffer Destination of at least capacity bytes.
   * @param capacity Greatest number of bytes to read, never zero.
   * @param out_length Receives the number of bytes read; it is zero on entry.
   * @return HAL_OK, HAL_EAGAIN when nothing arrived, or another status, after
   *         which the server closes the connection. HAL_OK with no bytes means
   *         the same as HAL_EAGAIN.
   */
  hal_status_t (*receive)(void *context, void *connection, void *buffer, size_t capacity,
                          size_t *out_length);

  /** Queue as many bytes as the connection takes now.
   * @param context Transport context.
   * @param connection Open connection.
   * @param data Bytes to send.
   * @param length Number of bytes, never zero.
   * @param out_sent Receives the number of accepted bytes, also with HAL_EAGAIN;
   *        it is zero on entry.
   * @return HAL_OK, HAL_EAGAIN when the send buffer is full, or another
   *         status, after which the server closes the connection.
   */
  hal_status_t (*send)(void *context, void *connection, const void *data, size_t length,
                       size_t *out_sent);

  /** Tell whether the connection can still be used. A server asks right after
   * accept and while it waits for a request. The WebSocket server also asks
   * about open clients.
   * @param context Transport context.
   * @param connection Open connection.
   * @return false when nothing more can be received; the server then closes the
   *         connection. It stays true while received bytes wait to be read.
   */
  bool (*is_connected)(void *context, void *connection);

  /** Close a connection. Bytes already accepted by send still go out, unless
   * the system resets the connection, as many do when unread input is left. A
   * transport avoids that reset by reading and dropping the input first;
   * jb_socket_transport drops up to 8192 bytes.
   * @param context Transport context.
   * @param connection Open connection; the server does not use it afterwards.
   */
  void (*close)(void *context, void *connection);

  /** Read a millisecond clock that never goes back and wraps at 32 bits.
   * @param context Transport context.
   * @return Current time in milliseconds.
   */
  uint32_t (*now_ms)(void *context);
} jb_transport_t;

/** Tell whether every operation is set.
 * @param transport Transport to check; NULL is not complete.
 * @return true when a server can use it.
 */
static inline bool jb_transport_is_complete(const jb_transport_t *transport) {
  return transport != NULL && transport->accept != NULL && transport->receive != NULL &&
         transport->send != NULL && transport->is_connected != NULL && transport->close != NULL &&
         transport->now_ms != NULL;
}

#ifdef __cplusplus
}
#endif

#endif

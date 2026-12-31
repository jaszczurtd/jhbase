#ifndef JB_SOCKET_TRANSPORT_H
#define JB_SOCKET_TRANSPORT_H

/** @file socket_transport.h
 * Transport of jb/transport.h over the sockets of jb/socket.h, for a server in
 * a host program. Enable JHBASE_HOST and link jb::host.
 */
#include "jb/socket.h"
#include "jb/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Listener of one server; the transport context of that server. */
typedef struct {
  jb_socket_pool_t *pool; /**< Pool of the listener and its connections. */
  jb_socket_t *listener;  /**< Listening socket, or NULL. */
} jb_socket_transport_t;

/** Operations whose context is an open jb_socket_transport_t. */
extern const jb_transport_t jb_socket_transport;

/** Listen for the clients of a server. The pool needs an entry for the
 * listener and one for each client. An entry more lets the server refuse a
 * client while all its places are taken; without it the pool refuses it.
 * @param transport Transport to fill.
 * @param pool Prepared pool.
 * @param local Address and port; port 0 lets the system choose, and
 *        jb_socket_local_port() of the listener reads it.
 * @param backlog Connections the system holds until they are accepted, at least 1.
 * @return HAL_OK, HAL_EINVAL, or a status of jb_tcp_listener_open(),
 *         jb_tcp_listener_bind() or jb_tcp_listener_listen(). After a failure
 *         the listener is NULL.
 */
hal_status_t jb_socket_transport_open(jb_socket_transport_t *transport, jb_socket_pool_t *pool,
                                      const jb_net_endpoint_t *local, uint8_t backlog);

/** Close the listener. Close the clients of the server before.
 * @param transport Transport; NULL and a closed one are ignored.
 */
void jb_socket_transport_close(jb_socket_transport_t *transport);

#ifdef __cplusplus
}
#endif

#endif

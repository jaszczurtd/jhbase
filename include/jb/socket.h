#ifndef JB_SOCKET_H
#define JB_SOCKET_H

/** @file socket.h
 * TCP and UDP sockets of Linux, Windows and lwIP behind one set of functions
 * and hal_status_t. Sockets come from a pool whose memory, lock and clock the
 * caller supplies; the module uses no heap.
 *
 * On a host enable JHBASE_HOST, link jb::host and take the hooks of
 * jb/socket_host.h. A firmware build compiles JHBASE_SOCKET_SOURCES of
 * cmake/sources.cmake with JB_SOCKET_LWIP defined.
 *
 * Several threads may use one pool and one socket. A socket must not be closed
 * while another thread is inside a call with it: end that call first with
 * jb_tcp_shutdown() or jb_socket_pool_shutdown().
 *
 * A call with a limit takes nothing after that limit. It returns HAL_ETIMEOUT,
 * and a connection, a datagram or bytes that it finds too late stay for the
 * next call.
 *
 * Every function that takes a socket accepts NULL, a closed socket and a
 * socket of another kind: it returns HAL_EINVAL or false and does nothing.
 */
#include "jb/net.h"
#include "jb/status.h"

#ifdef __cplusplus
extern "C" {
#endif

/** What a pool needs from its owner. All functions are required; context is
 * the pointer given to jb_socket_pool_init(). */
typedef struct {
  /** Take the lock of the pool. It is held only for calls that do not wait.
   * @param context Context of the pool.
   */
  void (*lock)(void *context);

  /** Give the lock back.
   * @param context Context of the pool.
   */
  void (*unlock)(void *context);

  /** Read a millisecond clock that never goes back and wraps at 32 bits.
   * @param context Context of the pool.
   * @return Current time in milliseconds.
   */
  uint32_t (*now_ms)(void *context);

  /** Tell whether sockets can be created now. The function runs without the
   * lock before a socket is opened, bound, connected or accepted and before a
   * name lookup, and may start the network.
   * @param context Context of the pool.
   * @return HAL_OK, or the status that the call then returns. A socket call
   *         turns HAL_EAGAIN into HAL_EUNINIT, because it returns HAL_EAGAIN
   *         only for an attempt or a wait that goes on.
   */
  hal_status_t (*ready)(void *context);
} jb_socket_hooks_t;

/** Pool entry. The fields are private; the type sizes the memory of a pool. */
typedef struct {
  struct jb_socket_pool *pool;
  intptr_t descriptor;
  jb_net_endpoint_t remote;
  hal_status_t connect_status;
  hal_status_t stream_end;
  unsigned waiting;
  uint8_t kind;
  uint8_t family;
  bool shut_down;
  bool invalidated;
} jb_socket_t;

/** Pool of sockets. The fields are private. */
typedef struct jb_socket_pool {
  jb_socket_t *sockets;
  size_t count;
  const jb_socket_hooks_t *hooks;
  void *context;
} jb_socket_pool_t;

JB_STATIC_ASSERT(JB_ALIGNOF(jb_socket_t) == JB_ALIGNOF(void *) &&
                     offsetof(jb_socket_t, remote) == 2u * sizeof(void *) &&
                     JB_ALIGNOF(jb_socket_pool_t) == JB_ALIGNOF(void *) &&
                     sizeof(jb_socket_pool_t) == 4u * sizeof(void *),
                 "jb requires natural socket layouts");

/** Prepare a pool of closed sockets.
 * @param pool Pool to fill; close the sockets of a used pool first.
 * @param sockets Memory for the sockets; it outlives the pool.
 * @param count Number of sockets, listeners included, at least 1.
 * @param hooks Complete hooks; they outlive the pool.
 * @param context Passed to every hook; may be NULL.
 * @return HAL_OK, or HAL_EINVAL for a missing argument or hook.
 */
hal_status_t jb_socket_pool_init(jb_socket_pool_t *pool, jb_socket_t *sockets, size_t count,
                                 const jb_socket_hooks_t *hooks, void *context);

/** End every open socket of a pool, for example when the network goes down.
 * Calls that wait return HAL_ECANCELED, and every later call fails until the
 * socket is closed. The entries stay taken until then.
 * @param pool Prepared pool; NULL is ignored.
 */
void jb_socket_pool_shutdown(jb_socket_pool_t *pool);

/** Read the local port of a socket.
 * @param socket Bound listener or UDP socket, or a TCP connection.
 * @param out_port Receives the port in host order.
 * @return HAL_OK, HAL_EINVAL for a missing argument or a socket without a
 *         port, or the status of the system error.
 */
hal_status_t jb_socket_local_port(const jb_socket_t *socket, uint16_t *out_port);

/** Take a socket for a TCP connection.
 * @param pool Prepared pool.
 * @param out_socket Receives the socket, or NULL on failure.
 * @return HAL_OK, HAL_EINVAL for a missing argument, HAL_ENOMEM when every
 *         entry is taken, or the status of the ready hook.
 */
hal_status_t jb_tcp_open(const jb_socket_pool_t *pool, jb_socket_t **out_socket);

/** Connect and wait for the result. A socket with a connection, also an
 * accepted one, or with an attempt in progress keeps it: a call for the same
 * peer waits for it or reports it. The socket is free for the next peer once
 * the attempt has failed, the peer has ended the connection and no received
 * bytes are left, or jb_tcp_shutdown() was called, and no other call waits for
 * it.
 * @param socket TCP socket.
 * @param remote Address and port of the peer.
 * @param timeout_ms Limit of the call, the ready hook included;
 *        JB_NET_TIMEOUT_FOREVER has no limit.
 * @return HAL_OK, HAL_EINVAL, HAL_EUNSUPPORTED for an address family without
 *         support or a wrong address length, HAL_ESTATE while the socket
 *         belongs to another peer, HAL_ETIMEOUT when the limit passed before
 *         any call has reported the connection (the attempt goes on, and the
 *         next call reports a connection made later) or the system gave up,
 *         HAL_EAGAIN instead of it for timeout_ms 0, HAL_ECANCELED after a
 *         shutdown, HAL_EIO for a refused or failed connection, or the status
 *         of the ready hook.
 */
hal_status_t jb_tcp_connect(jb_socket_t *socket, const jb_net_endpoint_t *remote,
                            uint32_t timeout_ms);

/** Start to connect without waiting.
 * @param socket TCP socket.
 * @param remote Address and port of the peer.
 * @return HAL_EAGAIN while the attempt runs, HAL_OK when it has already
 *         succeeded, or another status of jb_tcp_connect().
 */
hal_status_t jb_tcp_connect_start(jb_socket_t *socket, const jb_net_endpoint_t *remote);

/** Ask for the result of the last attempt. It stays with the socket, so
 * further calls repeat it.
 * @param socket TCP socket.
 * @return HAL_EAGAIN while the attempt runs, HAL_OK for a connected or
 *         accepted socket, HAL_EINVAL for a socket without an attempt, or the
 *         reason the attempt failed.
 */
hal_status_t jb_tcp_connect_poll(jb_socket_t *socket);

/** Send as many bytes as the connection takes now; the call does not wait.
 * @param socket Connected socket.
 * @param data Bytes to send; NULL only when length is zero.
 * @param length Number of bytes.
 * @param out_sent Receives the number of accepted bytes, possibly fewer.
 * @return HAL_OK, HAL_EINVAL, HAL_EAGAIN when the send buffer is full or the
 *         connection is not ready yet, or HAL_EIO for a broken connection.
 */
hal_status_t jb_tcp_send(jb_socket_t *socket, const void *data, size_t length, size_t *out_sent);

/** Receive bytes.
 * @param socket Connected socket.
 * @param buffer Destination; NULL only when capacity is zero.
 * @param capacity Size of buffer.
 * @param timeout_ms Longest wait for the first byte; JB_NET_TIMEOUT_FOREVER
 *        has no limit.
 * @param out_received Receives the number of bytes. Zero with HAL_OK and a
 *        capacity above zero means that the peer has ended its side, or this
 *        side has called jb_tcp_shutdown().
 * @return HAL_OK, HAL_EINVAL, HAL_ETIMEOUT, HAL_EAGAIN instead of it for
 *         timeout_ms 0 and without a wait while jb_tcp_connect_poll() returns
 *         HAL_EAGAIN, HAL_ECANCELED, or HAL_EIO for a broken connection. Bytes
 *         that arrived before a reset are returned first; Windows drops them.
 */
hal_status_t jb_tcp_receive(jb_socket_t *socket, void *buffer, size_t capacity, uint32_t timeout_ms,
                            size_t *out_received);

/** Tell whether jb_tcp_receive() would return at once.
 * @param socket TCP socket.
 * @return true for received bytes, the end of the data or a broken connection.
 */
bool jb_tcp_can_receive(jb_socket_t *socket);

/** Tell whether the connection takes bytes now.
 * @param socket TCP socket.
 * @return true when jb_tcp_send() would accept at least one byte.
 */
bool jb_tcp_can_send(jb_socket_t *socket);

/** Tell whether the connection still works.
 * @param socket TCP socket.
 * @return true until this side has called jb_tcp_shutdown(), or the peer has
 *         ended the connection and every received byte has been read.
 */
bool jb_tcp_is_connected(jb_socket_t *socket);

/** End the connection in both directions, or give up an attempt in progress.
 * A call that waits for the socket ends within about 50 ms. The socket stays
 * open for another jb_tcp_connect().
 * @param socket TCP socket.
 */
void jb_tcp_shutdown(jb_socket_t *socket);

/** Close a TCP socket and return its entry to the pool. Bytes that the system
 * has accepted still go out, but a peer that goes on sending or has more than
 * 8192 bytes unread here can lose their rest, because the system answers it
 * with a reset.
 * @param socket TCP socket, not used afterwards.
 */
void jb_tcp_close(jb_socket_t *socket);

/** Take a socket for a TCP listener.
 * @param pool Prepared pool.
 * @param out_listener Receives the listener, or NULL on failure.
 * @return As jb_tcp_open().
 */
hal_status_t jb_tcp_listener_open(const jb_socket_pool_t *pool, jb_socket_t **out_listener);

/** Give a listener its local address. The IPv6 address "::" also takes IPv4
 * clients on Linux, but not on Windows.
 * @param listener Listener.
 * @param local Address and port; port 0 lets the system choose, see
 *        jb_socket_local_port().
 * @return HAL_OK, HAL_EINVAL, HAL_EUNSUPPORTED for an address family without
 *         support or a wrong address length, HAL_EBUSY for a port in use,
 *         HAL_ESTATE for a listener bound with another family, HAL_EIO, or the
 *         status of the ready hook.
 */
hal_status_t jb_tcp_listener_bind(jb_socket_t *listener, const jb_net_endpoint_t *local);

/** Start to accept connections.
 * @param listener Bound listener.
 * @param backlog Connections the system holds until they are accepted, at least 1.
 * @return HAL_OK, HAL_EINVAL, or the status of the system error.
 */
hal_status_t jb_tcp_listener_listen(const jb_socket_t *listener, uint8_t backlog);

/** Take the next connection. A connection that finds no free entry is closed.
 * @param listener Listening socket.
 * @param out_remote Receives the address of the peer; may be NULL.
 * @param timeout_ms Longest wait; JB_NET_TIMEOUT_FOREVER has no limit.
 * @param out_socket Receives the connected socket, or NULL on failure.
 * @return HAL_OK, HAL_EINVAL, HAL_ETIMEOUT, HAL_EAGAIN instead of it for
 *         timeout_ms 0, HAL_ENOMEM when every entry is taken, HAL_ECANCELED,
 *         HAL_EIO, or the status of the ready hook.
 */
hal_status_t jb_tcp_listener_accept(const jb_socket_t *listener, jb_net_endpoint_t *out_remote,
                                    uint32_t timeout_ms, jb_socket_t **out_socket);

/** Tell whether a connection waits to be accepted.
 * @param listener Listening socket.
 * @return true when jb_tcp_listener_accept() would not wait.
 */
bool jb_tcp_listener_can_accept(const jb_socket_t *listener);

/** Close a listener and return its entry to the pool. Accepted connections stay.
 * @param listener Listener, not used afterwards.
 */
void jb_tcp_listener_close(jb_socket_t *listener);

/** Take a UDP socket. It sends and receives after jb_udp_bind().
 * @param pool Prepared pool.
 * @param out_socket Receives the socket, or NULL on failure.
 * @return As jb_tcp_open().
 */
hal_status_t jb_udp_open(const jb_socket_pool_t *pool, jb_socket_t **out_socket);

/** Give a UDP socket its local address.
 * @param socket UDP socket.
 * @param local Address and port; port 0 lets the system choose.
 * @return As jb_tcp_listener_bind(), and HAL_EPERM for a port that needs more
 *         rights.
 */
hal_status_t jb_udp_bind(jb_socket_t *socket, const jb_net_endpoint_t *local);

/** Send one datagram; the call does not wait.
 * @param socket Bound UDP socket.
 * @param data Payload; NULL only when length is zero.
 * @param length Payload size.
 * @param remote Address and port of the receiver.
 * @param out_sent Receives the number of bytes sent.
 * @return HAL_OK, HAL_EINVAL, HAL_EUNSUPPORTED for an address of another
 *         family or a wrong length, HAL_EAGAIN when the send buffer is full,
 *         HAL_ENOMEM, or HAL_EIO, also for a broadcast that was not allowed.
 */
hal_status_t jb_udp_send(const jb_socket_t *socket, const void *data, size_t length,
                         const jb_net_endpoint_t *remote, size_t *out_sent);

/** Receive one datagram. A datagram longer than the buffer is cut.
 * @param socket Bound UDP socket.
 * @param buffer Destination; NULL only when capacity is zero.
 * @param capacity Size of buffer; zero returns HAL_OK without a datagram.
 * @param out_remote Receives the address of the sender; may be NULL.
 * @param timeout_ms Longest wait; JB_NET_TIMEOUT_FOREVER has no limit.
 * @param out_received Receives the number of bytes in buffer.
 * @return HAL_OK, HAL_EINVAL, HAL_ETIMEOUT, HAL_EAGAIN instead of it for
 *         timeout_ms 0, HAL_ECANCELED, or HAL_EIO.
 */
hal_status_t jb_udp_receive(const jb_socket_t *socket, void *buffer, size_t capacity,
                            jb_net_endpoint_t *out_remote, uint32_t timeout_ms,
                            size_t *out_received);

/** Tell whether a datagram waits.
 * @param socket UDP socket.
 * @return true when jb_udp_receive() would not wait.
 */
bool jb_udp_can_receive(const jb_socket_t *socket);

/** Tell whether the socket takes a datagram now.
 * @param socket UDP socket.
 * @return true when jb_udp_send() would not return HAL_EAGAIN.
 */
bool jb_udp_can_send(const jb_socket_t *socket);

/** Allow or forbid IPv4 broadcasts; a new socket forbids them.
 * @param socket Bound UDP socket.
 * @param enabled true allows them.
 * @return HAL_OK, HAL_EINVAL, HAL_EUNSUPPORTED for an IPv6 socket, or the
 *         status of the system error.
 */
hal_status_t jb_udp_set_broadcast(const jb_socket_t *socket, bool enabled);

/** Close a UDP socket and return its entry to the pool.
 * @param socket UDP socket, not used afterwards.
 */
void jb_udp_close(jb_socket_t *socket);

/** Check the arguments of a name lookup.
 * @param hostname Name or address literal, not empty.
 * @param family JB_NET_AF_UNSPEC for every supported family, or one family.
 * @param results Destination of the lookup; NULL only when capacity is zero.
 * @param capacity Number of results that fit.
 * @param out_count Set to zero when it is not NULL.
 * @return HAL_OK, HAL_EINVAL, or HAL_EUNSUPPORTED for IPv6 on a system
 *         without it.
 */
hal_status_t jb_net_resolve_check(const char *hostname, jb_net_family_t family,
                                  const jb_net_endpoint_t *results, size_t capacity,
                                  size_t *out_count);

#ifdef __cplusplus
}
#endif

#endif

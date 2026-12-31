#if !defined(_WIN32) && !defined(JB_SOCKET_LWIP)
#define _GNU_SOURCE /* accept4 */
#endif

#include "jb/socket.h"
#include "socket_platform.h"

/* A free entry has kind SOCKET_FREE and only its pool set.
 *
 * connect_status is HAL_NONE without an attempt, HAL_EAGAIN during one, HAL_OK
 * once connected or accepted, or the reason of the failure. stream_end tells
 * how the received data ended: HAL_NONE while more may come, HAL_OK at the end
 * the peer sent, HAL_EIO for a broken connection. The system reports a failed
 * attempt and a broken connection once, and on lwIP a look at the end of the
 * data uses it up, so both are read once and kept here.
 *
 * family belongs to a bound listener or UDP socket. remote is the peer of the
 * last attempt or of an accepted connection. waiting counts the calls that wait
 * for this connection without the lock: a new attempt replaces the descriptor
 * only once each of them has seen how its wait ended. */
enum { SOCKET_FREE, SOCKET_TCP, SOCKET_LISTENER, SOCKET_UDP };

#define NO_DESCRIPTOR ((intptr_t)JB_NATIVE_FD_INVALID)

/* Longest single wait of the system. A longer one is split, so a shutdown of
 * the pool ends it soon: the network stack does not always wake a waiter, lwIP
 * never for UDP. */
#define WAIT_SLICE_MS 50u

/* Most reads of unread input before a connection is closed. */
#define DISCARD_READS 64u

static void lock(const jb_socket_pool_t *pool) { pool->hooks->lock(pool->context); }

static void unlock(const jb_socket_pool_t *pool) { pool->hooks->unlock(pool->context); }

static uint32_t now_ms(const jb_socket_pool_t *pool) { return pool->hooks->now_ms(pool->context); }

/* HAL_EAGAIN means only an attempt or a wait that goes on, so a network that
 * is not ready yet gets another status. */
static hal_status_t network_ready(const jb_socket_pool_t *pool) {
  const hal_status_t status = pool->hooks->ready(pool->context);
  return status == HAL_EAGAIN ? HAL_EUNINIT : status;
}

static jb_native_fd_t descriptor_of(const jb_socket_t *socket) {
  return (jb_native_fd_t)socket->descriptor;
}

static bool has_descriptor(const jb_socket_t *socket) {
  return socket->descriptor != NO_DESCRIPTOR;
}

/* Two statuses of the platform layer matter only to this file. */
static hal_status_t caller_status(hal_status_t status) {
  return status == HAL_EPERM || status == HAL_ESTATE ? HAL_EIO : status;
}

static hal_status_t last_status(void) { return caller_status(jb_native_last_status()); }

/* What a call that waits returns: nothing within the time is HAL_ETIMEOUT, and
 * HAL_EAGAIN without one. */
static hal_status_t wait_result(hal_status_t status, uint32_t timeout_ms) {
  return status == HAL_EAGAIN && timeout_ms != 0u ? HAL_ETIMEOUT : status;
}

/* The functions named _locked expect the lock of the pool. */

static bool is_valid_locked(const jb_socket_t *socket, uint8_t kind) {
  return socket->kind == kind && !socket->invalidated;
}

static bool is_open_locked(const jb_socket_t *socket, uint8_t kind) {
  return is_valid_locked(socket, kind) && has_descriptor(socket);
}

/* Take the lock when the socket is open; without it the result is false. */
static bool lock_open(const jb_socket_t *socket, uint8_t kind) {
  if (socket == NULL || socket->pool == NULL)
    return false;
  lock(socket->pool);
  if (is_open_locked(socket, kind))
    return true;
  unlock(socket->pool);
  return false;
}

static bool is_open(const jb_socket_t *socket, uint8_t kind) {
  if (!lock_open(socket, kind))
    return false;
  unlock(socket->pool);
  return true;
}

/* The system answers a close with unread input by a reset, which would take
 * away the bytes still on their way to the peer. */
static void discard_input(jb_native_fd_t descriptor) {
  char unread[128];
  unsigned reads = DISCARD_READS;
  while (reads != 0u && jb_native_receive(descriptor, unread, sizeof(unread), false) > 0)
    --reads;
}

static void drop_connection_locked(jb_socket_t *socket) {
  if (has_descriptor(socket)) {
    if (socket->kind == SOCKET_TCP)
      discard_input(descriptor_of(socket));
    jb_native_close(descriptor_of(socket));
  }
  socket->descriptor = NO_DESCRIPTOR;
  socket->connect_status = HAL_NONE;
  socket->stream_end = HAL_NONE;
  socket->shut_down = false;
  memset(&socket->remote, 0, sizeof(socket->remote));
}

static jb_socket_t *take_entry_locked(const jb_socket_pool_t *pool, uint8_t kind) {
  for (size_t i = 0u; i < pool->count; ++i) {
    jb_socket_t *socket = &pool->sockets[i];
    if (socket->kind == SOCKET_FREE) {
      socket->kind = kind;
      socket->invalidated = false;
      return socket;
    }
  }
  return NULL;
}

static void close_socket(jb_socket_t *socket, uint8_t kind) {
  if (socket == NULL || socket->pool == NULL)
    return;
  lock(socket->pool);
  if (socket->kind == kind) {
    drop_connection_locked(socket);
    socket->kind = SOCKET_FREE;
  }
  unlock(socket->pool);
}

hal_status_t jb_socket_pool_init(jb_socket_pool_t *pool, jb_socket_t *sockets, size_t count,
                                 const jb_socket_hooks_t *hooks, void *context) {
  if (pool == NULL || sockets == NULL || count == 0u || hooks == NULL || hooks->lock == NULL ||
      hooks->unlock == NULL || hooks->now_ms == NULL || hooks->ready == NULL)
    return HAL_EINVAL;
  pool->sockets = sockets;
  pool->count = count;
  pool->hooks = hooks;
  pool->context = context;
  memset(sockets, 0, count * sizeof(*sockets));
  for (size_t i = 0u; i < count; ++i) {
    sockets[i].pool = pool;
    sockets[i].descriptor = NO_DESCRIPTOR;
  }
  return HAL_OK;
}

void jb_socket_pool_shutdown(jb_socket_pool_t *pool) {
  if (pool == NULL)
    return;
  lock(pool);
  for (size_t i = 0u; i < pool->count; ++i) {
    jb_socket_t *socket = &pool->sockets[i];
    if (socket->kind != SOCKET_FREE) {
      socket->invalidated = true;
      if (has_descriptor(socket))
        jb_native_shutdown(descriptor_of(socket));
    }
  }
  unlock(pool);
}

static hal_status_t local_port_locked(const jb_socket_t *socket, uint16_t *out_port) {
  jb_native_address_t address;
  jb_net_endpoint_t endpoint;
  if (jb_native_local_address(descriptor_of(socket), &address) != 0)
    return last_status();
  const hal_status_t status =
      jb_native_endpoint_from(&endpoint, jb_native_sockaddr(&address), (size_t)address.length);
  if (status == HAL_OK)
    *out_port = endpoint.port;
  return status;
}

hal_status_t jb_socket_local_port(const jb_socket_t *socket, uint16_t *out_port) {
  if (socket == NULL || socket->pool == NULL || out_port == NULL)
    return HAL_EINVAL;
  lock(socket->pool);
  const hal_status_t status =
      is_open_locked(socket, socket->kind) ? local_port_locked(socket, out_port) : HAL_EINVAL;
  unlock(socket->pool);
  return status;
}

static hal_status_t open_socket(const jb_socket_pool_t *pool, uint8_t kind,
                                jb_socket_t **out_socket) {
  if (out_socket == NULL)
    return HAL_EINVAL;
  *out_socket = NULL;
  if (pool == NULL)
    return HAL_EINVAL;
  const hal_status_t status = network_ready(pool);
  if (status != HAL_OK)
    return status;
  lock(pool);
  *out_socket = take_entry_locked(pool, kind);
  unlock(pool);
  if (*out_socket == NULL)
    return HAL_ENOMEM;
  /* The network may have gone down before the entry was taken. */
  const hal_status_t still_ready = network_ready(pool);
  if (still_ready != HAL_OK) {
    close_socket(*out_socket, kind);
    *out_socket = NULL;
  }
  return still_ready;
}

static hal_status_t bind_descriptor(jb_native_fd_t descriptor, uint8_t kind,
                                    jb_native_address_t *address) {
  if (jb_native_bind(descriptor, address) == 0)
    return HAL_OK;
  const hal_status_t status = jb_native_last_status();
  return kind == SOCKET_UDP ? status : caller_status(status);
}

static hal_status_t bind_locked(jb_socket_t *socket, uint8_t family, jb_native_address_t *address) {
  if (has_descriptor(socket))
    return socket->family == family ? bind_descriptor(descriptor_of(socket), socket->kind, address)
                                    : HAL_ESTATE;
  const bool datagram = socket->kind == SOCKET_UDP;
  jb_native_fd_t descriptor;
  hal_status_t status =
      jb_native_open(jb_native_family((jb_net_family_t)family), datagram, &descriptor);
  if (status != HAL_OK)
    return caller_status(status);
  jb_native_prepare_bind(descriptor, datagram);
  status = bind_descriptor(descriptor, socket->kind, address);
  if (status == HAL_OK) {
    socket->descriptor = (intptr_t)descriptor;
    socket->family = family;
  } else {
    jb_native_close(descriptor);
  }
  return status;
}

static hal_status_t bind_socket(jb_socket_t *socket, uint8_t kind, const jb_net_endpoint_t *local) {
  if (socket == NULL || socket->pool == NULL || local == NULL)
    return HAL_EINVAL;
  hal_status_t status = network_ready(socket->pool);
  if (status != HAL_OK)
    return status;
  jb_native_address_t address;
  status = jb_native_address_from(&address, local);
  if (status != HAL_OK)
    return status;
  lock(socket->pool);
  status = is_valid_locked(socket, kind) ? bind_locked(socket, (uint8_t)local->family, &address)
                                         : HAL_EINVAL;
  unlock(socket->pool);
  return status;
}

/* HAL_OK when a read has a result, HAL_EAGAIN when it has none after the time. */
static hal_status_t check_readable(jb_native_fd_t descriptor, uint32_t timeout_ms) {
  bool failed;
  const int found = jb_native_wait(descriptor, true, timeout_ms, &failed);
  if (found < 0)
    return last_status();
  return found > 0 ? HAL_OK : HAL_EAGAIN;
}

/* HAL_OK when the socket takes bytes now, HAL_EAGAIN when it does not yet,
 * HAL_ESTATE when the connection takes no more, HAL_EIO when it is lost. */
static hal_status_t check_writable(jb_native_fd_t descriptor) {
  bool failed;
  const int found = jb_native_wait(descriptor, false, 0u, &failed);
  if (found < 0)
    return last_status();
  if (found == 0)
    return HAL_EAGAIN;
  if (!failed)
    return HAL_OK;
  const hal_status_t pending = jb_native_pending_status(descriptor);
  return pending == HAL_OK || pending == HAL_ESTATE ? HAL_ESTATE : HAL_EIO;
}

static uint32_t slice_of(const jb_socket_pool_t *pool, uint32_t started, uint32_t timeout_ms) {
  const uint32_t waited = now_ms(pool) - started;
  const uint32_t left = waited < timeout_ms ? timeout_ms - waited : 0u;
  return left < WAIT_SLICE_MS ? left : WAIT_SLICE_MS;
}

static bool wait_is_over(const jb_socket_pool_t *pool, uint32_t started, uint32_t timeout_ms) {
  return timeout_ms != JB_NET_TIMEOUT_FOREVER && (uint32_t)(now_ms(pool) - started) >= timeout_ms;
}

/* The clock counts whole milliseconds, so the limit itself is still in time. A
 * call with the limit 0 looks once and is never late. */
static bool is_late(const jb_socket_pool_t *pool, uint32_t started, uint32_t timeout_ms) {
  return timeout_ms != 0u && (uint32_t)(now_ms(pool) - started) > timeout_ms;
}

/* What ends a wait for data besides the descriptor: HAL_ECANCELED after a
 * shutdown of the pool, HAL_OK when another call has met the end of the data or
 * has shut the connection down, otherwise HAL_EAGAIN. */
static hal_status_t wait_end(const jb_socket_t *socket, uint8_t kind) {
  lock(socket->pool);
  hal_status_t status = HAL_EAGAIN;
  if (!is_valid_locked(socket, kind))
    status = HAL_ECANCELED;
  else if (socket->stream_end != HAL_NONE || socket->shut_down)
    status = HAL_OK;
  unlock(socket->pool);
  return status;
}

/* Wait without the lock until a read has a result; HAL_EAGAIN when the time has
 * passed, also for a result that came later: it stays for the next call.
 * Another thread may take the result first, so the caller of a read that finds
 * nothing waits again. */
static hal_status_t wait_readable(const jb_socket_t *socket, uint8_t kind, uint32_t started,
                                  uint32_t timeout_ms) {
  for (;;) {
    const hal_status_t status =
        check_readable(descriptor_of(socket), slice_of(socket->pool, started, timeout_ms));
    const hal_status_t ended = wait_end(socket, kind);
    if (ended != HAL_EAGAIN)
      return ended;
    if (status == HAL_OK && is_late(socket->pool, started, timeout_ms))
      return HAL_EAGAIN;
    if (status != HAL_EAGAIN || wait_is_over(socket->pool, started, timeout_ms))
      return status;
  }
}

/* Where the connection stands, without waiting. The result of an attempt is
 * read once the system has it. HAL_EAGAIN stays reserved for an attempt that
 * still runs. */
static hal_status_t settle_locked(jb_socket_t *socket) {
  if (socket->connect_status != HAL_EAGAIN || !has_descriptor(socket))
    return socket->connect_status;
  bool failed;
  hal_status_t status = HAL_EAGAIN;
  const int found = jb_native_wait(descriptor_of(socket), false, 0u, &failed);
  if (found < 0) {
    status = jb_native_last_status();
  } else if (found > 0) {
    status = jb_native_pending_status(descriptor_of(socket));
    if (status == HAL_EAGAIN || (status == HAL_OK && failed))
      status = HAL_EIO;
  }
  socket->connect_status = caller_status(status);
  return socket->connect_status;
}

/* Keep a lost connection for the receiver, whichever call has met it: the
 * system would report a clean end of the data afterwards. */
static hal_status_t keep_loss_locked(jb_socket_t *socket, hal_status_t status) {
  const hal_status_t result = status == HAL_ETIMEOUT ? HAL_EIO : status;
  if (result == HAL_EIO && socket->stream_end == HAL_NONE)
    socket->stream_end = HAL_EIO;
  return caller_status(result);
}

static bool is_writable_locked(jb_socket_t *socket) {
  return keep_loss_locked(socket, check_writable(descriptor_of(socket))) == HAL_OK &&
         socket->stream_end != HAL_EIO;
}

/* Received bytes keep a connection alive that the peer has ended, also with a
 * reset. */
static bool is_alive_locked(jb_socket_t *socket) {
  if (socket->shut_down)
    return false;
  uint8_t next;
  const intptr_t received = jb_native_receive(descriptor_of(socket), &next, 1u, true);
  if (received > 0)
    return true;
  if (received < 0)
    (void)keep_loss_locked(socket, jb_native_last_status());
  else if (socket->stream_end == HAL_NONE)
    socket->stream_end = HAL_OK;
  return socket->stream_end == HAL_NONE;
}

/* What connect answers while the socket keeps its attempt or connection, and
 * HAL_NONE when a new attempt may replace them. */
static hal_status_t kept_status_locked(jb_socket_t *socket, const jb_net_endpoint_t *remote) {
  if (socket->connect_status == HAL_NONE)
    return HAL_NONE;
  const bool attempted = socket->connect_status == HAL_EAGAIN;
  const hal_status_t current = settle_locked(socket);
  const bool ended = current == HAL_OK && !is_alive_locked(socket);
  const bool usable = current == HAL_EAGAIN || (current == HAL_OK && !ended);
  const bool same_peer =
      socket->remote.port == remote->port && jb_net_same_address(&socket->remote, remote);
  /* A refusal that nobody has seen yet goes to the call for the same peer. */
  const bool unseen = attempted && same_peer && !ended;
  if (!usable && !unseen && socket->waiting == 0u)
    return HAL_NONE;
  return same_peer && !ended ? current : HAL_ESTATE;
}

/* A new attempt gets a new descriptor: Linux answers connect() on a used one
 * with the failure of the last attempt, or with a success for another address.
 * The lock is held until the state is stored; the readiness check of another
 * thread would otherwise use up the only report of a refusal. */
static hal_status_t start_attempt_locked(jb_socket_t *socket, const jb_net_endpoint_t *remote,
                                         jb_native_address_t *address) {
  drop_connection_locked(socket);
  jb_native_fd_t descriptor;
  const hal_status_t opened = jb_native_open(jb_native_family(remote->family), false, &descriptor);
  if (opened != HAL_OK)
    return caller_status(opened);
  socket->descriptor = (intptr_t)descriptor;
  socket->remote = *remote;
  socket->connect_status = jb_native_connect(descriptor, address) == 0 ? HAL_OK : last_status();
  return socket->connect_status;
}

/* A connection that no call has reported yet comes too late after the limit of
 * this one and is left for the next. */
static hal_status_t connect_locked(jb_socket_t *socket, const jb_net_endpoint_t *remote,
                                   jb_native_address_t *address, uint32_t started,
                                   uint32_t timeout_ms) {
  bool reported = socket->connect_status == HAL_OK;
  hal_status_t status = kept_status_locked(socket, remote);
  if (status == HAL_NONE) {
    reported = false;
    status = start_attempt_locked(socket, remote, address);
  }
  return status == HAL_OK && !reported && is_late(socket->pool, started, timeout_ms) ? HAL_ETIMEOUT
                                                                                     : status;
}

/* With out_waits a running attempt counts the call as waiting, and the caller
 * goes on with connect_wait(). */
static hal_status_t connect_start(jb_socket_t *socket, const jb_net_endpoint_t *remote,
                                  uint32_t started, uint32_t timeout_ms, bool *out_waits) {
  if (socket == NULL || socket->pool == NULL || remote == NULL)
    return HAL_EINVAL;
  lock(socket->pool);
  const bool valid = is_valid_locked(socket, SOCKET_TCP);
  unlock(socket->pool);
  if (!valid)
    return HAL_EINVAL;
  hal_status_t status = network_ready(socket->pool);
  if (status != HAL_OK)
    return status;
  jb_native_address_t address;
  status = jb_native_address_from(&address, remote);
  if (status != HAL_OK)
    return status;
  lock(socket->pool);
  status = is_valid_locked(socket, SOCKET_TCP)
               ? connect_locked(socket, remote, &address, started, timeout_ms)
               : HAL_ESTATE;
  if (out_waits != NULL && status == HAL_EAGAIN) {
    ++socket->waiting;
    *out_waits = true;
  }
  unlock(socket->pool);
  return status;
}

static hal_status_t connect_wait(jb_socket_t *socket, uint32_t started, uint32_t timeout_ms) {
  for (;;) {
    bool failed;
    /* Only a pause: the result is read where it is kept. */
    (void)jb_native_wait(descriptor_of(socket), false, slice_of(socket->pool, started, timeout_ms),
                         &failed);
    lock(socket->pool);
    hal_status_t status =
        is_valid_locked(socket, SOCKET_TCP) ? settle_locked(socket) : HAL_ECANCELED;
    /* A connection made after the limit is left for the next call. */
    if (status == HAL_OK && is_late(socket->pool, started, timeout_ms))
      status = HAL_EAGAIN;
    const bool over = status != HAL_EAGAIN || wait_is_over(socket->pool, started, timeout_ms);
    if (over)
      --socket->waiting;
    unlock(socket->pool);
    if (over)
      return wait_result(status, timeout_ms);
  }
}

hal_status_t jb_tcp_open(const jb_socket_pool_t *pool, jb_socket_t **out_socket) {
  return open_socket(pool, SOCKET_TCP, out_socket);
}

hal_status_t jb_tcp_connect(jb_socket_t *socket, const jb_net_endpoint_t *remote,
                            uint32_t timeout_ms) {
  if (socket == NULL || socket->pool == NULL)
    return HAL_EINVAL;
  const uint32_t started = now_ms(socket->pool);
  bool waits = false;
  const hal_status_t status = connect_start(socket, remote, started, timeout_ms, &waits);
  return waits ? connect_wait(socket, started, timeout_ms) : status;
}

hal_status_t jb_tcp_connect_start(jb_socket_t *socket, const jb_net_endpoint_t *remote) {
  return connect_start(socket, remote, 0u, 0u, NULL);
}

hal_status_t jb_tcp_connect_poll(jb_socket_t *socket) {
  if (!lock_open(socket, SOCKET_TCP))
    return HAL_EINVAL;
  const hal_status_t status = settle_locked(socket);
  unlock(socket->pool);
  return status;
}

static hal_status_t send_locked(jb_socket_t *socket, const void *data, size_t length,
                                size_t *out_sent) {
  const hal_status_t status = settle_locked(socket);
  if (status != HAL_OK)
    return status;
  if (socket->shut_down)
    return HAL_EIO;
  const intptr_t sent = jb_native_send(descriptor_of(socket), data, length);
  if (sent < 0)
    return keep_loss_locked(socket, jb_native_last_status());
  *out_sent = (size_t)sent;
  return HAL_OK;
}

hal_status_t jb_tcp_send(jb_socket_t *socket, const void *data, size_t length, size_t *out_sent) {
  if (out_sent == NULL)
    return HAL_EINVAL;
  *out_sent = 0u;
  if ((data == NULL && length != 0u) || !lock_open(socket, SOCKET_TCP))
    return HAL_EINVAL;
  const hal_status_t status = length != 0u ? send_locked(socket, data, length, out_sent) : HAL_OK;
  unlock(socket->pool);
  return status;
}

static hal_status_t receive_locked(jb_socket_t *socket, void *buffer, size_t capacity,
                                   size_t *out_received) {
  if (!is_valid_locked(socket, SOCKET_TCP))
    return HAL_ECANCELED;
  const intptr_t received = jb_native_receive(descriptor_of(socket), buffer, capacity, false);
  if (received > 0) {
    *out_received = (size_t)received;
    return HAL_OK;
  }
  /* After jb_tcp_shutdown() some systems report an error instead of the end. */
  if (received < 0 && !socket->shut_down) {
    const hal_status_t status = keep_loss_locked(socket, jb_native_last_status());
    if (socket->stream_end == HAL_NONE)
      return status;
  } else if (socket->stream_end == HAL_NONE) {
    socket->stream_end = HAL_OK;
  }
  return socket->stream_end;
}

hal_status_t jb_tcp_receive(jb_socket_t *socket, void *buffer, size_t capacity, uint32_t timeout_ms,
                            size_t *out_received) {
  if (out_received == NULL)
    return HAL_EINVAL;
  *out_received = 0u;
  if ((buffer == NULL && capacity != 0u) || !lock_open(socket, SOCKET_TCP))
    return HAL_EINVAL;
  /* A wait would use up the failure of an attempt that still runs. */
  hal_status_t status = capacity != 0u ? settle_locked(socket) : HAL_OK;
  const bool waits = capacity != 0u && status == HAL_OK;
  if (waits)
    ++socket->waiting;
  unlock(socket->pool);
  if (!waits)
    return status;
  const uint32_t started = now_ms(socket->pool);
  for (;;) {
    status = wait_readable(socket, SOCKET_TCP, started, timeout_ms);
    lock(socket->pool);
    if (status == HAL_OK)
      status = receive_locked(socket, buffer, capacity, out_received);
    const bool over = status != HAL_EAGAIN || wait_is_over(socket->pool, started, timeout_ms);
    if (over)
      --socket->waiting;
    unlock(socket->pool);
    if (over)
      return wait_result(status, timeout_ms);
  }
}

bool jb_tcp_can_receive(jb_socket_t *socket) {
  if (!lock_open(socket, SOCKET_TCP))
    return false;
  const bool result =
      settle_locked(socket) == HAL_OK && (socket->shut_down || socket->stream_end != HAL_NONE ||
                                          check_readable(descriptor_of(socket), 0u) == HAL_OK);
  unlock(socket->pool);
  return result;
}

bool jb_tcp_can_send(jb_socket_t *socket) {
  if (!lock_open(socket, SOCKET_TCP))
    return false;
  const bool result =
      settle_locked(socket) == HAL_OK && !socket->shut_down && is_writable_locked(socket);
  unlock(socket->pool);
  return result;
}

bool jb_tcp_is_connected(jb_socket_t *socket) {
  if (!lock_open(socket, SOCKET_TCP))
    return false;
  const bool result = settle_locked(socket) == HAL_OK && is_alive_locked(socket);
  unlock(socket->pool);
  return result;
}

void jb_tcp_shutdown(jb_socket_t *socket) {
  if (!lock_open(socket, SOCKET_TCP))
    return;
  /* lwIP refuses to shut down an attempt that still runs and goes on with it. */
  if (settle_locked(socket) == HAL_EAGAIN)
    socket->connect_status = HAL_ECANCELED;
  socket->shut_down = true;
  jb_native_shutdown(descriptor_of(socket));
  unlock(socket->pool);
}

void jb_tcp_close(jb_socket_t *socket) { close_socket(socket, SOCKET_TCP); }

hal_status_t jb_tcp_listener_open(const jb_socket_pool_t *pool, jb_socket_t **out_listener) {
  return open_socket(pool, SOCKET_LISTENER, out_listener);
}

hal_status_t jb_tcp_listener_bind(jb_socket_t *listener, const jb_net_endpoint_t *local) {
  return bind_socket(listener, SOCKET_LISTENER, local);
}

hal_status_t jb_tcp_listener_listen(const jb_socket_t *listener, uint8_t backlog) {
  if (backlog == 0u || !is_open(listener, SOCKET_LISTENER))
    return HAL_EINVAL;
  return jb_native_listen(descriptor_of(listener), backlog) == 0 ? HAL_OK : last_status();
}

static hal_status_t adopt_connection(const jb_socket_t *listener, jb_native_fd_t descriptor,
                                     const jb_net_endpoint_t *remote, jb_socket_t **out_socket) {
  hal_status_t status = network_ready(listener->pool);
  if (status != HAL_OK)
    return status;
  lock(listener->pool);
  jb_socket_t *socket = NULL;
  if (!is_valid_locked(listener, SOCKET_LISTENER)) {
    status = HAL_ECANCELED;
  } else {
    socket = take_entry_locked(listener->pool, SOCKET_TCP);
    status = socket != NULL ? HAL_OK : HAL_ENOMEM;
  }
  if (socket != NULL) {
    socket->descriptor = (intptr_t)descriptor;
    socket->remote = *remote;
    socket->connect_status = HAL_OK;
  }
  unlock(listener->pool);
  *out_socket = socket;
  return status;
}

static hal_status_t accept_connection(const jb_socket_t *listener, jb_net_endpoint_t *out_remote,
                                      jb_socket_t **out_socket) {
  jb_native_address_t address;
  jb_native_fd_t descriptor;
  hal_status_t status =
      caller_status(jb_native_accept(descriptor_of(listener), &address, &descriptor));
  if (status != HAL_OK)
    return is_open(listener, SOCKET_LISTENER) ? status : HAL_ECANCELED;
  jb_net_endpoint_t remote;
  status = jb_native_endpoint_from(&remote, jb_native_sockaddr(&address), (size_t)address.length);
  if (status == HAL_OK)
    status = adopt_connection(listener, descriptor, &remote, out_socket);
  if (status != HAL_OK)
    jb_native_close(descriptor);
  else if (out_remote != NULL)
    *out_remote = remote;
  return status;
}

hal_status_t jb_tcp_listener_accept(const jb_socket_t *listener, jb_net_endpoint_t *out_remote,
                                    uint32_t timeout_ms, jb_socket_t **out_socket) {
  if (out_socket == NULL)
    return HAL_EINVAL;
  *out_socket = NULL;
  if (!is_open(listener, SOCKET_LISTENER))
    return HAL_EINVAL;
  const uint32_t started = now_ms(listener->pool);
  hal_status_t status;
  do {
    status = wait_readable(listener, SOCKET_LISTENER, started, timeout_ms);
    if (status == HAL_OK)
      status = accept_connection(listener, out_remote, out_socket);
  } while (status == HAL_EAGAIN && !wait_is_over(listener->pool, started, timeout_ms));
  return wait_result(status, timeout_ms);
}

bool jb_tcp_listener_can_accept(const jb_socket_t *listener) {
  return is_open(listener, SOCKET_LISTENER) &&
         check_readable(descriptor_of(listener), 0u) == HAL_OK;
}

void jb_tcp_listener_close(jb_socket_t *listener) { close_socket(listener, SOCKET_LISTENER); }

hal_status_t jb_udp_open(const jb_socket_pool_t *pool, jb_socket_t **out_socket) {
  return open_socket(pool, SOCKET_UDP, out_socket);
}

hal_status_t jb_udp_bind(jb_socket_t *socket, const jb_net_endpoint_t *local) {
  return bind_socket(socket, SOCKET_UDP, local);
}

hal_status_t jb_udp_send(const jb_socket_t *socket, const void *data, size_t length,
                         const jb_net_endpoint_t *remote, size_t *out_sent) {
  if (out_sent == NULL)
    return HAL_EINVAL;
  *out_sent = 0u;
  if ((data == NULL && length != 0u) || remote == NULL || !is_open(socket, SOCKET_UDP))
    return HAL_EINVAL;
  jb_native_address_t address;
  const hal_status_t status = jb_native_address_from(&address, remote);
  if (status != HAL_OK)
    return status;
  if (socket->family != (uint8_t)remote->family)
    return HAL_EUNSUPPORTED;
  const intptr_t sent = jb_native_send_to(descriptor_of(socket), data, length, &address);
  if (sent < 0)
    return last_status();
  *out_sent = (size_t)sent;
  return HAL_OK;
}

static hal_status_t receive_datagram(const jb_socket_t *socket, void *buffer, size_t capacity,
                                     jb_net_endpoint_t *out_remote, size_t *out_received) {
  jb_native_address_t address;
  const intptr_t received =
      jb_native_receive_from(descriptor_of(socket), buffer, capacity, &address);
  if (received < 0) {
    const hal_status_t status = last_status();
    return is_open(socket, SOCKET_UDP) ? status : HAL_ECANCELED;
  }
  if (out_remote != NULL) {
    const hal_status_t status =
        jb_native_endpoint_from(out_remote, jb_native_sockaddr(&address), (size_t)address.length);
    if (status != HAL_OK)
      return status;
  }
  *out_received = (size_t)received;
  return HAL_OK;
}

hal_status_t jb_udp_receive(const jb_socket_t *socket, void *buffer, size_t capacity,
                            jb_net_endpoint_t *out_remote, uint32_t timeout_ms,
                            size_t *out_received) {
  if (out_received == NULL)
    return HAL_EINVAL;
  *out_received = 0u;
  if ((buffer == NULL && capacity != 0u) || !is_open(socket, SOCKET_UDP))
    return HAL_EINVAL;
  if (capacity == 0u)
    return HAL_OK;
  const uint32_t started = now_ms(socket->pool);
  hal_status_t status;
  do {
    status = wait_readable(socket, SOCKET_UDP, started, timeout_ms);
    if (status == HAL_OK)
      status = receive_datagram(socket, buffer, capacity, out_remote, out_received);
  } while (status == HAL_EAGAIN && !wait_is_over(socket->pool, started, timeout_ms));
  return wait_result(status, timeout_ms);
}

bool jb_udp_can_receive(const jb_socket_t *socket) {
  return is_open(socket, SOCKET_UDP) && check_readable(descriptor_of(socket), 0u) == HAL_OK;
}

bool jb_udp_can_send(const jb_socket_t *socket) {
  return is_open(socket, SOCKET_UDP) && check_writable(descriptor_of(socket)) == HAL_OK;
}

hal_status_t jb_udp_set_broadcast(const jb_socket_t *socket, bool enabled) {
  if (!lock_open(socket, SOCKET_UDP))
    return HAL_EINVAL;
  hal_status_t status = HAL_OK;
  if (socket->family != JB_NET_AF_INET)
    status = HAL_EUNSUPPORTED;
  else if (jb_native_set_option(descriptor_of(socket), SO_BROADCAST, enabled ? 1 : 0) != 0)
    status = last_status();
  unlock(socket->pool);
  return status;
}

void jb_udp_close(jb_socket_t *socket) { close_socket(socket, SOCKET_UDP); }

hal_status_t jb_net_resolve_check(const char *hostname, jb_net_family_t family,
                                  const jb_net_endpoint_t *results, size_t capacity,
                                  size_t *out_count) {
  if (out_count == NULL)
    return HAL_EINVAL;
  *out_count = 0u;
  if (hostname == NULL || hostname[0] == '\0' || (results == NULL && capacity != 0u) ||
      (family != JB_NET_AF_UNSPEC && family != JB_NET_AF_INET && family != JB_NET_AF_INET6))
    return HAL_EINVAL;
  return family != JB_NET_AF_UNSPEC && jb_native_family(family) == AF_UNSPEC ? HAL_EUNSUPPORTED
                                                                             : HAL_OK;
}

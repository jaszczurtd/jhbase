#ifndef JB_SOCKET_PLATFORM_H
#define JB_SOCKET_PLATFORM_H

/* Socket calls of lwIP, POSIX and Winsock behind the same helpers: function
 * names, the descriptor type, error codes, readiness, non-blocking mode,
 * descriptor inheritance, reuse of local addresses and cut datagrams differ
 * only here. On Linux define _GNU_SOURCE before the first include. */
#include "jb/array.h"
#include "jb/net.h"
#include "jb/status.h"

#if defined(JB_SOCKET_LWIP)
#include <lwip/errno.h>
#include <lwip/sockets.h>

#include <errno.h>
#include <fcntl.h>
#elif defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <limits.h>
#include <mswsock.h> /* SIO_UDP_CONNRESET */
#define JB_NATIVE_WINSOCK 1
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#define JB_NATIVE_POSIX 1
#endif

#if defined(JB_NATIVE_WINSOCK)
typedef SOCKET jb_native_fd_t;
typedef int jb_native_length_t;
#define JB_NATIVE_FD_INVALID INVALID_SOCKET
#else
typedef int jb_native_fd_t;
typedef socklen_t jb_native_length_t;
#define JB_NATIVE_FD_INVALID (-1)
#endif

#if defined(JB_SOCKET_LWIP) && !LWIP_IPV6
#define JB_NATIVE_HAS_IPV6 0
#else
#define JB_NATIVE_HAS_IPV6 1
#endif

typedef struct {
  int code;
  hal_status_t status;
} jb_native_error_t;

/* A table, not a switch: some of these names share one value on some C
 * libraries, as EAGAIN and EWOULDBLOCK do. HAL_EAGAIN also stands for a
 * connection attempt in progress and HAL_ESTATE for a connection that only
 * takes no more bytes. Every other error is HAL_EIO. */
static const jb_native_error_t jb_native_errors[] = {
#if defined(JB_NATIVE_WINSOCK)
    {WSAEINVAL, HAL_EINVAL},
    {WSAENOTSOCK, HAL_EINVAL},
    {WSAEFAULT, HAL_EINVAL},
    {WSAEBADF, HAL_EINVAL},
    {WSAEAFNOSUPPORT, HAL_EUNSUPPORTED},
    {WSAEPROTONOSUPPORT, HAL_EUNSUPPORTED},
    {WSAEOPNOTSUPP, HAL_EUNSUPPORTED},
    {WSAENOBUFS, HAL_ENOMEM},
    {WSAEMFILE, HAL_ENOMEM},
    {WSA_NOT_ENOUGH_MEMORY, HAL_ENOMEM},
    {WSAEADDRINUSE, HAL_EBUSY},
    {WSAEACCES, HAL_EPERM},
    {WSAEALREADY, HAL_EAGAIN},
    {WSAEINPROGRESS, HAL_EAGAIN},
    {WSAEWOULDBLOCK, HAL_EAGAIN},
    {WSAEINTR, HAL_EAGAIN},
    {WSAESHUTDOWN, HAL_ESTATE},
    {WSAETIMEDOUT, HAL_ETIMEOUT},
#else
    {EINVAL, HAL_EINVAL},
    {EBADF, HAL_EINVAL},
    {ENOTSOCK, HAL_EINVAL},
    {EAFNOSUPPORT, HAL_EUNSUPPORTED},
    {EPROTONOSUPPORT, HAL_EUNSUPPORTED},
    {EOPNOTSUPP, HAL_EUNSUPPORTED},
    {ENOMEM, HAL_ENOMEM},
    {ENOBUFS, HAL_ENOMEM},
    {EMFILE, HAL_ENOMEM},
    {ENFILE, HAL_ENOMEM},
    {EADDRINUSE, HAL_EBUSY},
    {EACCES, HAL_EPERM},
    {EPERM, HAL_EPERM},
    {EALREADY, HAL_EAGAIN},
    {EINPROGRESS, HAL_EAGAIN},
    {EAGAIN, HAL_EAGAIN},
    {EWOULDBLOCK, HAL_EAGAIN},
    {EINTR, HAL_EAGAIN},
    {EPIPE, HAL_ESTATE},
    {ETIMEDOUT, HAL_ETIMEOUT},
#endif
};

static inline hal_status_t jb_native_status(int code) {
  for (size_t i = 0u; i < COUNTOF(jb_native_errors); ++i) {
    if (jb_native_errors[i].code == code)
      return jb_native_errors[i].status;
  }
  return HAL_EIO;
}

static inline hal_status_t jb_native_last_status(void) {
#if defined(JB_NATIVE_WINSOCK)
  return jb_native_status(WSAGetLastError());
#else
  return jb_native_status(errno);
#endif
}

typedef struct {
  struct sockaddr_storage storage;
  jb_native_length_t length;
} jb_native_address_t;

static inline struct sockaddr *jb_native_sockaddr(jb_native_address_t *address) {
  return (struct sockaddr *)(void *)&address->storage;
}

/* AF_UNSPEC when the system has no such family. */
static inline int jb_native_family(jb_net_family_t family) {
  if (family == JB_NET_AF_INET)
    return AF_INET;
#if JB_NATIVE_HAS_IPV6
  if (family == JB_NET_AF_INET6)
    return AF_INET6;
#endif
  return AF_UNSPEC;
}

static inline hal_status_t jb_native_address_from(jb_native_address_t *address,
                                                  const jb_net_endpoint_t *endpoint) {
  memset(address, 0, sizeof(*address));
  if (endpoint->family == JB_NET_AF_INET && endpoint->addr_len == JB_NET_IPV4_BYTES) {
    struct sockaddr_in *ipv4 = (struct sockaddr_in *)(void *)&address->storage;
    ipv4->sin_family = AF_INET;
    ipv4->sin_port = htons(endpoint->port);
    memcpy(&ipv4->sin_addr, endpoint->addr, JB_NET_IPV4_BYTES);
    address->length = (jb_native_length_t)sizeof(*ipv4);
    return HAL_OK;
  }
#if JB_NATIVE_HAS_IPV6
  if (endpoint->family == JB_NET_AF_INET6 && endpoint->addr_len == JB_NET_IPV6_BYTES) {
    struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)(void *)&address->storage;
    ipv6->sin6_family = AF_INET6;
    ipv6->sin6_port = htons(endpoint->port);
    memcpy(&ipv6->sin6_addr, endpoint->addr, JB_NET_IPV6_BYTES);
    ipv6->sin6_scope_id = endpoint->scope_id;
    address->length = (jb_native_length_t)sizeof(*ipv6);
    return HAL_OK;
  }
#endif
  return HAL_EUNSUPPORTED;
}

/* length is what the system reported for the address. */
static inline hal_status_t jb_native_endpoint_from(jb_net_endpoint_t *endpoint,
                                                   const struct sockaddr *address, size_t length) {
  memset(endpoint, 0, sizeof(*endpoint));
  if (address->sa_family == AF_INET && length >= sizeof(struct sockaddr_in)) {
    const struct sockaddr_in *ipv4 = (const struct sockaddr_in *)(const void *)address;
    endpoint->family = JB_NET_AF_INET;
    endpoint->addr_len = JB_NET_IPV4_BYTES;
    endpoint->port = ntohs(ipv4->sin_port);
    memcpy(endpoint->addr, &ipv4->sin_addr, JB_NET_IPV4_BYTES);
    return HAL_OK;
  }
#if JB_NATIVE_HAS_IPV6
  if (address->sa_family == AF_INET6 && length >= sizeof(struct sockaddr_in6)) {
    const struct sockaddr_in6 *ipv6 = (const struct sockaddr_in6 *)(const void *)address;
    endpoint->family = JB_NET_AF_INET6;
    endpoint->addr_len = JB_NET_IPV6_BYTES;
    endpoint->port = ntohs(ipv6->sin6_port);
    endpoint->scope_id = ipv6->sin6_scope_id;
    memcpy(endpoint->addr, &ipv6->sin6_addr, JB_NET_IPV6_BYTES);
    return HAL_OK;
  }
#endif
  return HAL_EUNSUPPORTED;
}

static inline void jb_native_close(jb_native_fd_t fd) {
#if defined(JB_SOCKET_LWIP)
  (void)lwip_close(fd);
#elif defined(JB_NATIVE_WINSOCK)
  (void)closesocket(fd);
#else
  (void)close(fd);
#endif
}

/* A socket stays non-blocking for its whole life: a send to a peer that stops
 * reading returns a part of the bytes instead of stalling the caller. */
static inline bool jb_native_set_nonblocking(jb_native_fd_t fd) {
#if defined(JB_NATIVE_WINSOCK)
  u_long mode = 1u;
  return ioctlsocket(fd, FIONBIO, &mode) == 0;
#elif defined(JB_SOCKET_LWIP)
  const int flags = lwip_fcntl(fd, F_GETFL, 0);
  return flags >= 0 && lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
#else
  const int flags = fcntl(fd, F_GETFL, 0);
  return flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) >= 0;
#endif
}

/* Finish a new descriptor: child processes must not inherit it on Windows,
 * and it must not block. The invalid descriptor passes with the last error. */
static inline hal_status_t jb_native_adopt(jb_native_fd_t fd, jb_native_fd_t *out) {
  *out = JB_NATIVE_FD_INVALID;
  if (fd == JB_NATIVE_FD_INVALID)
    return jb_native_last_status();
#if defined(JB_NATIVE_WINSOCK)
  (void)SetHandleInformation((HANDLE)fd, HANDLE_FLAG_INHERIT, 0);
#endif
  if (!jb_native_set_nonblocking(fd)) {
    const hal_status_t status = jb_native_last_status();
    jb_native_close(fd);
    return status;
  }
  *out = fd;
  return HAL_OK;
}

/* Never HAL_EAGAIN, which would pass for a connection attempt in progress. */
static inline hal_status_t jb_native_open(int family, bool datagram, jb_native_fd_t *out) {
  const int type = datagram ? SOCK_DGRAM : SOCK_STREAM;
  const int protocol = datagram ? IPPROTO_UDP : IPPROTO_TCP;
#if defined(JB_SOCKET_LWIP)
  const jb_native_fd_t fd = lwip_socket(family, type, protocol);
#elif defined(JB_NATIVE_WINSOCK)
  const jb_native_fd_t fd = socket(family, type, protocol);
#else
  const jb_native_fd_t fd = socket(family, type | SOCK_CLOEXEC, protocol);
#endif
  const hal_status_t status = jb_native_adopt(fd, out);
  return status == HAL_EAGAIN ? HAL_EIO : status;
}

static inline hal_status_t jb_native_accept(jb_native_fd_t fd, jb_native_address_t *address,
                                            jb_native_fd_t *out) {
  memset(address, 0, sizeof(*address));
  address->length = (jb_native_length_t)sizeof(address->storage);
#if defined(JB_SOCKET_LWIP)
  return jb_native_adopt(lwip_accept(fd, jb_native_sockaddr(address), &address->length), out);
#elif defined(JB_NATIVE_WINSOCK)
  return jb_native_adopt(accept(fd, jb_native_sockaddr(address), &address->length), out);
#else
  return jb_native_adopt(accept4(fd, jb_native_sockaddr(address), &address->length, SOCK_CLOEXEC),
                         out);
#endif
}

static inline int jb_native_set_option(jb_native_fd_t fd, int name, int value) {
#if defined(JB_SOCKET_LWIP)
  return lwip_setsockopt(fd, SOL_SOCKET, name, &value, sizeof(value));
#elif defined(JB_NATIVE_WINSOCK)
  return setsockopt(fd, SOL_SOCKET, name, (const char *)&value, (int)sizeof(value));
#else
  return setsockopt(fd, SOL_SOCKET, name, &value, sizeof(value));
#endif
}

/* Let a restarted listener take its port again on POSIX and lwIP. Windows
 * would give a port in use to a second socket, so it is reserved there.
 *
 * Winsock also reports an earlier datagram that found no receiver as an error
 * of the next receive, which the other systems do only for connected sockets. */
static inline void jb_native_prepare_bind(jb_native_fd_t fd, bool datagram) {
#if defined(JB_NATIVE_WINSOCK)
  (void)jb_native_set_option(fd, SO_EXCLUSIVEADDRUSE, 1);
  if (datagram) {
    BOOL report = FALSE;
    DWORD returned = 0;
    (void)WSAIoctl(fd, SIO_UDP_CONNRESET, &report, (DWORD)sizeof(report), NULL, 0, &returned, NULL,
                   NULL);
  }
#else
  if (!datagram)
    (void)jb_native_set_option(fd, SO_REUSEADDR, 1);
#endif
}

static inline int jb_native_bind(jb_native_fd_t fd, jb_native_address_t *address) {
#if defined(JB_SOCKET_LWIP)
  return lwip_bind(fd, jb_native_sockaddr(address), address->length);
#else
  return bind(fd, jb_native_sockaddr(address), address->length);
#endif
}

static inline int jb_native_listen(jb_native_fd_t fd, int backlog) {
#if defined(JB_SOCKET_LWIP)
  return lwip_listen(fd, backlog);
#else
  return listen(fd, backlog);
#endif
}

static inline int jb_native_connect(jb_native_fd_t fd, jb_native_address_t *address) {
#if defined(JB_SOCKET_LWIP)
  return lwip_connect(fd, jb_native_sockaddr(address), address->length);
#else
  return connect(fd, jb_native_sockaddr(address), address->length);
#endif
}

static inline int jb_native_local_address(jb_native_fd_t fd, jb_native_address_t *address) {
  memset(address, 0, sizeof(*address));
  address->length = (jb_native_length_t)sizeof(address->storage);
#if defined(JB_SOCKET_LWIP)
  return lwip_getsockname(fd, jb_native_sockaddr(address), &address->length);
#else
  return getsockname(fd, jb_native_sockaddr(address), &address->length);
#endif
}

#if defined(JB_NATIVE_WINSOCK)
/* Winsock takes int lengths; a longer request transfers its first part. */
static inline int jb_native_io_length(size_t length) {
  return length > (size_t)INT_MAX ? INT_MAX : (int)length;
}
#endif

/* The number of accepted bytes, negative on failure. A closed peer is an error,
 * never SIGPIPE. */
static inline intptr_t jb_native_send(jb_native_fd_t fd, const void *data, size_t length) {
#if defined(JB_SOCKET_LWIP)
  return lwip_send(fd, data, length, 0);
#elif defined(JB_NATIVE_WINSOCK)
  return send(fd, (const char *)data, jb_native_io_length(length), 0);
#else
  return send(fd, data, length, MSG_NOSIGNAL);
#endif
}

/* The number of received bytes, zero at the end of the data, negative on
 * failure. With peek the bytes stay unread. */
static inline intptr_t jb_native_receive(jb_native_fd_t fd, void *buffer, size_t length,
                                         bool peek) {
  const int flags = peek ? MSG_PEEK : 0;
#if defined(JB_SOCKET_LWIP)
  return lwip_recv(fd, buffer, length, flags);
#elif defined(JB_NATIVE_WINSOCK)
  return recv(fd, (char *)buffer, jb_native_io_length(length), flags);
#else
  return recv(fd, buffer, length, flags);
#endif
}

static inline intptr_t jb_native_send_to(jb_native_fd_t fd, const void *data, size_t length,
                                         jb_native_address_t *address) {
#if defined(JB_SOCKET_LWIP)
  return lwip_sendto(fd, data, length, 0, jb_native_sockaddr(address), address->length);
#elif defined(JB_NATIVE_WINSOCK)
  return sendto(fd, (const char *)data, jb_native_io_length(length), 0, jb_native_sockaddr(address),
                address->length);
#else
  return sendto(fd, data, length, 0, jb_native_sockaddr(address), address->length);
#endif
}

static inline intptr_t jb_native_receive_from(jb_native_fd_t fd, void *buffer, size_t length,
                                              jb_native_address_t *address) {
  memset(address, 0, sizeof(*address));
  address->length = (jb_native_length_t)sizeof(address->storage);
#if defined(JB_SOCKET_LWIP)
  return lwip_recvfrom(fd, buffer, length, 0, jb_native_sockaddr(address), &address->length);
#elif defined(JB_NATIVE_WINSOCK)
  /* Winsock fills the buffer with the start of a longer datagram, but calls
   * that an error; the other systems return the cut length. */
  const int received = recvfrom(fd, (char *)buffer, jb_native_io_length(length), 0,
                                jb_native_sockaddr(address), &address->length);
  return received == SOCKET_ERROR && WSAGetLastError() == WSAEMSGSIZE ? jb_native_io_length(length)
                                                                      : received;
#else
  return recvfrom(fd, buffer, length, 0, jb_native_sockaddr(address), &address->length);
#endif
}

/* The error the system holds for the socket, which this reads and clears;
 * HAL_OK when there is none. */
static inline hal_status_t jb_native_pending_status(jb_native_fd_t fd) {
  int error = 0;
  jb_native_length_t size = (jb_native_length_t)sizeof(error);
#if defined(JB_SOCKET_LWIP)
  const int status = lwip_getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size);
#elif defined(JB_NATIVE_WINSOCK)
  const int status = getsockopt(fd, SOL_SOCKET, SO_ERROR, (char *)&error, &size);
#else
  const int status = getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &size);
#endif
  if (status != 0)
    return jb_native_last_status();
  return error == 0 ? HAL_OK : jb_native_status(error);
}

static inline void jb_native_shutdown(jb_native_fd_t fd) {
#if defined(JB_SOCKET_LWIP)
  (void)lwip_shutdown(fd, SHUT_RDWR);
#elif defined(JB_NATIVE_WINSOCK)
  (void)shutdown(fd, SD_BOTH);
#else
  (void)shutdown(fd, SHUT_RDWR);
#endif
}

/* Wait at most timeout_ms until a read, or without read a write, has a result.
 * Positive when it has, zero when the time has passed or a signal came,
 * negative on failure. A lost connection counts as readable: the read tells the
 * reason after the bytes received before. For a write out_failed tells that the
 * attempt to connect has failed or that the connection takes no more bytes. */
static inline int jb_native_wait(jb_native_fd_t fd, bool read, uint32_t timeout_ms,
                                 bool *out_failed) {
  *out_failed = false;
#if defined(JB_NATIVE_POSIX)
  struct pollfd entry = {fd, (short)(read ? POLLIN : POLLOUT), 0};
  const int found = poll(&entry, 1, (int)timeout_ms);
  if (found < 0 && errno == EINTR)
    return 0;
  *out_failed = found > 0 && !read && (entry.revents & (POLLERR | POLLHUP | POLLNVAL)) != 0;
#else
  fd_set wanted;
  fd_set failed;
  FD_ZERO(&wanted);
  FD_ZERO(&failed);
  FD_SET(fd, &wanted);
  FD_SET(fd, &failed);
  struct timeval timeout;
  timeout.tv_sec = (long)(timeout_ms / 1000u);
  timeout.tv_usec = (long)((timeout_ms % 1000u) * 1000u);
#if defined(JB_SOCKET_LWIP)
  const int found = lwip_select(fd + 1, read ? &wanted : NULL, read ? NULL : &wanted,
                                read ? NULL : &failed, &timeout);
  *out_failed = found > 0 && !read && FD_ISSET(fd, &failed);
#else
  /* Winsock ignores the first argument. A failed attempt to connect sets only
   * failed; urgent data sets it as well, on a socket that is also writable. */
  const int found =
      select(0, read ? &wanted : NULL, read ? NULL : &wanted, read ? NULL : &failed, &timeout);
  *out_failed = found > 0 && !read && !FD_ISSET(fd, &wanted);
#endif
#endif
  return found;
}

#endif

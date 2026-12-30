#ifndef JB_FIXTURE_SOCKET_H
#define JB_FIXTURE_SOCKET_H
/* Loopback TCP sockets shared by the local test servers. They stay in this
 * header, so a project that compiles one of the servers needs no other file.
 * On Linux define _POSIX_C_SOURCE before the first include. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
/* windows.h then leaves out the old winsock.h, whatever the include order. */
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET hf_socket_t;
#define HF_NO_SOCKET INVALID_SOCKET
#else
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
typedef int hf_socket_t;
#define HF_NO_SOCKET (-1)
#endif

enum { HF_POLL_MS = 100 };

static inline void hf_close(hf_socket_t socket_handle) {
#ifdef _WIN32
  (void)closesocket(socket_handle);
#else
  (void)close(socket_handle);
#endif
}

/* 127.0.0.1:<service> numerically, without name resolution. */
static inline struct addrinfo *hf_loopback(const char *service) {
  struct addrinfo hints;
  memset(&hints, 0, sizeof(hints));
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_flags = AI_NUMERICHOST | AI_NUMERICSERV;
  struct addrinfo *address = NULL;
  return getaddrinfo("127.0.0.1", service, &hints, &address) == 0 ? address : NULL;
}

/* Listen on a free port of 127.0.0.1. */
static inline hf_socket_t hf_listen(uint16_t *port) {
  struct addrinfo *address = hf_loopback("0");
  if (address == NULL)
    return HF_NO_SOCKET;
  hf_socket_t listener = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
  if (listener != HF_NO_SOCKET &&
      (bind(listener, address->ai_addr, (socklen_t)address->ai_addrlen) != 0 ||
       listen(listener, 16) != 0)) {
    hf_close(listener);
    listener = HF_NO_SOCKET;
  }
  freeaddrinfo(address);
  if (listener == HF_NO_SOCKET)
    return HF_NO_SOCKET;
  struct sockaddr_storage bound;
  socklen_t length = (socklen_t)sizeof(bound);
  char service[16];
  if (getsockname(listener, (struct sockaddr *)&bound, &length) != 0 ||
      getnameinfo((struct sockaddr *)&bound, length, NULL, 0, service, (socklen_t)sizeof(service),
                  NI_NUMERICSERV) != 0) {
    hf_close(listener);
    return HF_NO_SOCKET;
  }
  *port = (uint16_t)strtoul(service, NULL, 10);
  return listener;
}

static inline hf_socket_t hf_accept(hf_socket_t listener) { return accept(listener, NULL, NULL); }

static inline hf_socket_t hf_connect(uint16_t port) {
  char service[16];
  (void)snprintf(service, sizeof(service), "%u", (unsigned)port);
  struct addrinfo *address = hf_loopback(service);
  if (address == NULL)
    return HF_NO_SOCKET;
  hf_socket_t connection = socket(address->ai_family, address->ai_socktype, address->ai_protocol);
  if (connection != HF_NO_SOCKET &&
      connect(connection, address->ai_addr, (socklen_t)address->ai_addrlen) != 0) {
    hf_close(connection);
    connection = HF_NO_SOCKET;
  }
  freeaddrinfo(address);
  return connection;
}

/* Wait up to one poll interval; negative on a socket error. */
static inline int hf_wait(hf_socket_t first, hf_socket_t second, bool *first_ready,
                          bool *second_ready) {
  fd_set readable;
  FD_ZERO(&readable);
  FD_SET(first, &readable);
  if (second != HF_NO_SOCKET)
    FD_SET(second, &readable);
  struct timeval timeout = {0, HF_POLL_MS * 1000};
#ifdef _WIN32
  const int count = select(0, &readable, NULL, NULL, &timeout);
#else
  const int highest = second != HF_NO_SOCKET && second > first ? second : first;
  const int count = select(highest + 1, &readable, NULL, NULL, &timeout);
#endif
  *first_ready = count > 0 && FD_ISSET(first, &readable);
  *second_ready = count > 0 && second != HF_NO_SOCKET && FD_ISSET(second, &readable);
  return count;
}

static inline long hf_recv(hf_socket_t connection, char *buffer, size_t capacity) {
#ifdef _WIN32
  return recv(connection, buffer, (int)capacity, 0);
#else
  return (long)recv(connection, buffer, capacity, 0);
#endif
}

static inline bool hf_send_all(hf_socket_t connection, const char *data, size_t length) {
  while (length > 0u) {
#ifdef _WIN32
    const int sent = send(connection, data, length > 65536u ? 65536 : (int)length, 0);
#else
    const ssize_t sent = send(connection, data, length, MSG_NOSIGNAL);
#endif
    if (sent <= 0)
      return false;
    data += sent;
    length -= (size_t)sent;
  }
  return true;
}
#endif

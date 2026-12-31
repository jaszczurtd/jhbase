#ifndef JB_TEST_SOCKET_FIXTURE_H
#define JB_TEST_SOCKET_FIXTURE_H
/* Real sockets on the loopback interface, shared by the socket tests. No other
 * host is contacted. */
#include "jb/array.h"
#include "jb/socket_host.h"
#include "unity.h"

#ifdef __linux__
#include <fcntl.h>
#endif

enum { FIXTURE_WAIT_MS = 2000, FIXTURE_SOCKETS = 12 };

/* Windows retries a refused loopback connection for about two seconds. */
enum { FIXTURE_REFUSAL_MS = 10000 };

static jb_socket_t fixture_sockets[FIXTURE_SOCKETS];
static jb_socket_pool_t fixture_pool;
static jb_mutex_t fixture_lock = JB_MUTEX_INIT;

static inline jb_net_endpoint_t loopback(uint16_t port) {
  jb_net_endpoint_t endpoint = {JB_NET_AF_INET, {127u, 0u, 0u, 1u}, JB_NET_IPV4_BYTES, port, 0u};
  return endpoint;
}

static inline jb_net_endpoint_t loopback_v6(uint16_t port) {
  jb_net_endpoint_t endpoint = {JB_NET_AF_INET6, {0u}, JB_NET_IPV6_BYTES, port, 0u};
  endpoint.addr[15] = 1u;
  return endpoint;
}

static inline bool time_left(uint64_t started) {
  return jb_monotonic_ms() - started < FIXTURE_WAIT_MS;
}

static inline jb_socket_t *connect_client(uint16_t port) {
  jb_socket_t *client;
  const jb_net_endpoint_t remote = loopback(port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  return client;
}

static inline void send_text(jb_socket_t *socket, const char *text) {
  const size_t length = strlen(text);
  size_t offset = 0u;
  const uint64_t started = jb_monotonic_ms();
  while (offset < length) {
    size_t sent;
    const hal_status_t status = jb_tcp_send(socket, text + offset, length - offset, &sent);
    TEST_ASSERT_TRUE(status == HAL_OK || status == HAL_EAGAIN);
    offset += sent;
    TEST_ASSERT_TRUE(time_left(started));
  }
}

/* More input than a close reads away, so closing the receiver without reading
 * resets the connection. */
static inline void send_much(jb_socket_t *socket) {
  static char text[16u * 1024u + 1u];
  memset(text, 'm', sizeof(text) - 1u);
  send_text(socket, text);
}

static inline void wait_until_readable(jb_socket_t *socket) {
  const uint64_t started = jb_monotonic_ms();
  while (!jb_tcp_can_receive(socket) && time_left(started))
    jb_sleep_ms(1u);
  TEST_ASSERT_TRUE(jb_tcp_can_receive(socket));
}

/* Descriptors of this process, counted only where the system numbers them
 * from zero. */
static inline unsigned open_descriptors(void) {
  unsigned count = 0u;
#ifdef __linux__
  for (int descriptor = 0; descriptor < 256; ++descriptor)
    count += fcntl(descriptor, F_GETFD) >= 0 ? 1u : 0u;
#endif
  return count;
}

static unsigned fixture_descriptors;

static inline void open_fixture_pool(const jb_socket_hooks_t *hooks) {
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_pool_init(&fixture_pool, fixture_sockets,
                                                COUNTOF(fixture_sockets), hooks, &fixture_lock));
  fixture_descriptors = open_descriptors();
}

/* No test leaves a descriptor open or an entry of the pool taken. */
static inline void assert_sockets_closed(void) {
  TEST_ASSERT_EQUAL(fixture_descriptors, open_descriptors());
  jb_socket_t *sockets[FIXTURE_SOCKETS];
  for (size_t i = 0u; i < COUNTOF(sockets); ++i)
    TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &sockets[i]));
  for (size_t i = 0u; i < COUNTOF(sockets); ++i)
    jb_udp_close(sockets[i]);
}

#endif

/* TCP, UDP and name lookup of jb/socket.h over the loopback interface, with
 * real sockets and real time. On Linux the test also answers some system calls
 * itself, to hold a connection back or to report an error. */
#if defined(__linux__)
#define _GNU_SOURCE
#endif
#include "socket_fixture.h"
#include <stdio.h>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#else
#include <errno.h>
#include <netdb.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdatomic.h>
#include <sys/socket.h>
#include <sys/wait.h>
extern char **environ;
#endif

static hal_status_t ready_status;
static unsigned ready_calls;
static unsigned ready_calls_allowed;
static bool ready_ends_pool;
/* The pool ends after this many times more that a call gives its lock back. */
static unsigned unlocks_before_the_end;
static uint32_t clock_offset;
/* The clock shows only this offset. */
static bool clock_stands;
/* Time that the ready hook takes on the clock. */
static uint32_t ready_ms;
/* The clock stands still, one millisecond before its first value. */
static bool clock_goes_back;
static unsigned clock_calls;
/* The calling thread loses the processor for pause_ms after this many more
 * looks at the clock. */
static unsigned looks_before_the_pause;
static uint32_t pause_ms;

static void test_lock(void *context) { jb_socket_host_hooks.lock(context); }

static void test_unlock(void *context) {
  const bool ends = unlocks_before_the_end == 1u;
  if (unlocks_before_the_end != 0u)
    --unlocks_before_the_end;
  jb_socket_host_hooks.unlock(context);
  if (ends)
    jb_socket_pool_shutdown(&fixture_pool);
}

static uint32_t test_now_ms(void *context) {
  if (clock_goes_back)
    return clock_calls++ == 0u ? 1000u : 999u;
  const uint32_t now = clock_offset + (clock_stands ? 0u : jb_socket_host_hooks.now_ms(context));
  if (looks_before_the_pause != 0u && --looks_before_the_pause == 0u)
    clock_offset += pause_ms;
  return now;
}

/* Taking the lock here would hang if the module held it. */
static hal_status_t test_ready(void *context) {
  if (ready_ends_pool)
    jb_socket_pool_shutdown(&fixture_pool);
  clock_offset += ready_ms;
  test_lock(context);
  const bool refused = ready_status != HAL_OK && ready_calls >= ready_calls_allowed;
  ++ready_calls;
  test_unlock(context);
  return refused ? ready_status : jb_socket_host_hooks.ready(context);
}

static const jb_socket_hooks_t test_hooks = {test_lock, test_unlock, test_now_ms, test_ready};

/* Let the hook succeed this many times more and then fail. */
static void refuse_after(unsigned calls, hal_status_t status) {
  ready_calls = 0u;
  ready_calls_allowed = calls;
  ready_status = status;
}

void setUp(void) {
  ready_status = HAL_OK;
  clock_offset = 0u;
  clock_stands = false;
  ready_ms = 0u;
  open_fixture_pool(&test_hooks);
}

void tearDown(void) { assert_sockets_closed(); }

/* Ports to bind start at an offset of this run and step past ports in use. The
 * range stays below the ports that Linux (32768 and up) and Windows (49152 and
 * up) give to outgoing connections of other programs at any moment. */
static uint16_t next_port(void) {
  enum { FIRST = 20000, COUNT = 12000 };
  static uint32_t offset;
  if (offset == 0u)
    offset = (uint32_t)(jb_monotonic_ms() * 7u % COUNT) + 1u;
  offset = offset % COUNT + 1u;
  return (uint16_t)(FIRST + offset - 1u);
}

static uint16_t bind_next_port(jb_socket_t *socket,
                               hal_status_t (*bind)(jb_socket_t *, const jb_net_endpoint_t *)) {
  jb_net_endpoint_t local = loopback(next_port());
  hal_status_t status = bind(socket, &local);
  for (int attempt = 1; attempt < 64 && status == HAL_EBUSY; ++attempt) {
    local.port = next_port();
    status = bind(socket, &local);
  }
  TEST_ASSERT_EQUAL(HAL_OK, status);
  return local.port;
}

static jb_socket_t *open_listener(uint16_t *out_port) {
  jb_socket_t *listener;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  *out_port = bind_next_port(listener, jb_tcp_listener_bind);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_listen(listener, 2u));
  return listener;
}

static jb_socket_t *open_client(void) {
  jb_socket_t *client;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  return client;
}

static jb_socket_t *open_udp(uint16_t *out_port) {
  jb_socket_t *socket;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &socket));
  *out_port = bind_next_port(socket, jb_udp_bind);
  return socket;
}

/* A port that refuses connections: bound once, then released. */
static uint16_t closed_port(void) {
  uint16_t port;
  jb_tcp_listener_close(open_listener(&port));
  return port;
}

static jb_socket_t *accept_client(jb_socket_t *listener) {
  jb_socket_t *socket;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &socket));
  return socket;
}

typedef struct {
  jb_socket_t *listener;
  jb_socket_t *client;
  jb_socket_t *server;
  uint16_t port;
} connection_t;

static connection_t connected_pair(void) {
  connection_t pair;
  pair.listener = open_listener(&pair.port);
  pair.client = connect_client(pair.port);
  pair.server = accept_client(pair.listener);
  return pair;
}

static void close_pair(const connection_t *pair) {
  jb_tcp_close(pair->client);
  jb_tcp_close(pair->server);
  jb_tcp_listener_close(pair->listener);
}

static void expect_text(jb_socket_t *socket, const char *expected) {
  char buffer[32] = {0};
  const size_t length = strlen(expected);
  size_t total = 0u;
  while (total < length) {
    size_t received;
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_receive(socket, buffer + total, sizeof(buffer) - 1u - total,
                                             FIXTURE_WAIT_MS, &received));
    TEST_ASSERT_NOT_EQUAL(0u, received);
    total += received;
  }
  TEST_ASSERT_EQUAL_STRING(expected, buffer);
}

/* The data has ended with this status and without another byte. */
static void expect_end(jb_socket_t *socket, hal_status_t expected) {
  char byte;
  size_t received = 1u;
  TEST_ASSERT_EQUAL(expected, jb_tcp_receive(socket, &byte, 1u, FIXTURE_WAIT_MS, &received));
  TEST_ASSERT_EQUAL(0u, received);
}

static void test_pool_checks_its_arguments(void) {
  jb_socket_pool_t pool;
  jb_socket_t socket;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_pool_init(NULL, &socket, 1u, &test_hooks, &fixture_lock));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_pool_init(&pool, NULL, 1u, &test_hooks, &fixture_lock));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_socket_pool_init(&pool, &socket, 0u, &test_hooks, &fixture_lock));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_pool_init(&pool, &socket, 1u, NULL, &fixture_lock));
  const jb_socket_hooks_t incomplete[] = {{NULL, test_unlock, test_now_ms, test_ready},
                                          {test_lock, NULL, test_now_ms, test_ready},
                                          {test_lock, test_unlock, NULL, test_ready},
                                          {test_lock, test_unlock, test_now_ms, NULL}};
  for (size_t i = 0u; i < COUNTOF(incomplete); ++i)
    TEST_ASSERT_EQUAL(HAL_EINVAL,
                      jb_socket_pool_init(&pool, &socket, 1u, &incomplete[i], &fixture_lock));
  jb_socket_pool_shutdown(NULL);
}

static void test_calls_without_a_usable_socket(void) {
  jb_socket_t foreign;
  memset(&foreign, 0, sizeof(foreign));
  jb_socket_t *closed;
  jb_socket_t *udp;
  jb_socket_t *unbound;
  jb_socket_t *idle;
  jb_socket_t *next;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &unbound));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &idle));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &closed));
  jb_tcp_close(closed);
  jb_socket_t *const unusable[] = {NULL, &foreign, closed, udp, unbound, idle};
  const jb_net_endpoint_t remote = loopback(1u);
  char byte = 0;
  for (size_t i = 0u; i < COUNTOF(unusable); ++i) {
    jb_socket_t *socket = unusable[i];
    size_t count = 1u;
    uint16_t port;
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_local_port(socket, &port));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect_poll(socket));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_send(socket, "x", 1u, &count));
    TEST_ASSERT_EQUAL(0u, count);
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_send(socket, NULL, 0u, &count));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_receive(socket, &byte, 1u, 0u, &count));
    TEST_ASSERT_FALSE(jb_tcp_can_receive(socket));
    TEST_ASSERT_FALSE(jb_tcp_can_send(socket));
    TEST_ASSERT_FALSE(jb_tcp_is_connected(socket));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_listen(socket, 1u));
    next = &foreign;
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_accept(socket, NULL, 0u, &next));
    TEST_ASSERT_NULL(next);
    TEST_ASSERT_FALSE(jb_tcp_listener_can_accept(socket));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(socket, "x", 1u, &remote, &count));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_receive(socket, &byte, 1u, NULL, 0u, &count));
    TEST_ASSERT_FALSE(jb_udp_can_receive(socket));
    TEST_ASSERT_FALSE(jb_udp_can_send(socket));
    TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_set_broadcast(socket, true));
    if (socket != idle) {
      TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect(socket, &remote, 0u));
      TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect_start(socket, &remote));
    }
    if (socket != unbound)
      TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_bind(socket, &remote));
    if (socket != udp)
      TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_bind(socket, &remote));
    jb_tcp_shutdown(socket);
  }
  /* A close of another kind leaves the socket alone. */
  jb_tcp_close(NULL);
  jb_tcp_close(&foreign);
  jb_tcp_close(udp);
  jb_tcp_close(unbound);
  jb_udp_close(unbound);
  jb_udp_close(idle);
  jb_tcp_listener_close(idle);
  for (size_t i = 0u; i < COUNTOF(fixture_sockets) - 3u; ++i)
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &next));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_tcp_open(&fixture_pool, &next));
  TEST_ASSERT_NULL(next);
  jb_udp_close(udp);
  jb_tcp_listener_close(unbound);
  for (size_t i = 0u; i < COUNTOF(fixture_sockets); ++i)
    jb_tcp_close(&fixture_sockets[i]);
}

static void test_missing_arguments(void) {
  connection_t pair = connected_pair();
  uint16_t port;
  jb_socket_t *udp = open_udp(&port);
  const jb_net_endpoint_t remote = loopback(port);
  char byte = 0;
  size_t count;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_open(&fixture_pool, NULL));
  jb_socket_t *none = pair.client;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_open(NULL, &none));
  TEST_ASSERT_NULL(none);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_local_port(pair.listener, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect(pair.client, NULL, 0u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_send(pair.client, "x", 1u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_send(pair.client, NULL, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_receive(pair.client, &byte, 1u, 0u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_receive(pair.client, NULL, 1u, 0u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_bind(pair.listener, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_listen(pair.listener, 0u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_listener_accept(pair.listener, NULL, 0u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_bind(udp, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(udp, "x", 1u, &remote, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(udp, NULL, 1u, &remote, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(udp, "x", 1u, NULL, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_receive(udp, &byte, 1u, NULL, 0u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_receive(udp, NULL, 1u, NULL, 0u, &count));

  /* An empty transfer succeeds and moves nothing. */
  send_text(pair.server, "a");
  wait_until_readable(pair.client);
  count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_send(pair.client, NULL, 0u, &count));
  TEST_ASSERT_EQUAL(0u, count);
  count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_receive(pair.client, NULL, 0u, FIXTURE_WAIT_MS, &count));
  TEST_ASSERT_EQUAL(0u, count);
  expect_text(pair.client, "a");
  count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_receive(udp, NULL, 0u, NULL, FIXTURE_WAIT_MS, &count));
  TEST_ASSERT_EQUAL(0u, count);
  jb_udp_close(udp);
  close_pair(&pair);
}

static void test_ready_hook_refuses_new_sockets(void) {
  jb_socket_t *socket = NULL;
  /* Before the entry is taken, and after. */
  for (unsigned calls = 0u; calls < 2u; ++calls) {
    refuse_after(calls, HAL_EUNINIT);
    TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_open(&fixture_pool, &socket));
    TEST_ASSERT_NULL(socket);
    TEST_ASSERT_EQUAL(calls + 1u, ready_calls);
  }
  ready_status = HAL_OK;
  jb_socket_t *udp;
  uint16_t port;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &socket));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_net_endpoint_t address;
  size_t count = 1u;
  refuse_after(0u, HAL_EUNINIT);
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_udp_bind(udp, &remote));
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_connect(socket, &remote, FIXTURE_WAIT_MS));
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_net_resolve(&fixture_pool, "127.0.0.1", JB_NET_AF_UNSPEC,
                                                &address, 1u, &count));
  TEST_ASSERT_EQUAL(0u, count);
  ready_status = HAL_OK;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(socket, &remote, FIXTURE_WAIT_MS));

  /* A connection taken while the network goes down is closed. */
  jb_socket_t *accepted = socket;
  refuse_after(0u, HAL_EUNINIT);
  TEST_ASSERT_EQUAL(HAL_EUNINIT,
                    jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &accepted));
  TEST_ASSERT_NULL(accepted);
  expect_end(socket, HAL_OK);
  ready_status = HAL_OK;
  jb_tcp_close(socket);
  jb_udp_close(udp);
  jb_tcp_listener_close(listener);
}

/* HAL_EAGAIN means an attempt or a wait that goes on. A network that is not
 * ready yet must not pass for one: the socket would report the connection it
 * already has, and the data would go to the wrong peer. */
static void test_network_that_is_not_ready_yet(void) {
  static const uint32_t timeouts[] = {0u, 10u, JB_NET_TIMEOUT_FOREVER};
  connection_t pair = connected_pair();
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *waiting = connect_client(port);
  jb_socket_t *idle;
  jb_socket_t *udp;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &idle));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  jb_socket_t *const sockets[] = {pair.client, idle};
  refuse_after(0u, HAL_EAGAIN);
  for (size_t i = 0u; i < COUNTOF(sockets); ++i) {
    for (size_t j = 0u; j < COUNTOF(timeouts); ++j)
      TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_connect(sockets[i], &remote, timeouts[j]));
    TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_connect_start(sockets[i], &remote));
  }
  jb_socket_t *none = idle;
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_open(&fixture_pool, &none));
  TEST_ASSERT_NULL(none);
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_udp_bind(udp, &remote));
  TEST_ASSERT_EQUAL(HAL_EUNINIT, jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &none));
  TEST_ASSERT_NULL(none);
  expect_end(waiting, HAL_OK);
  size_t count;
  TEST_ASSERT_EQUAL(HAL_EAGAIN,
                    jb_net_resolve(&fixture_pool, "127.0.0.1", JB_NET_AF_INET, NULL, 0u, &count));
  ready_status = HAL_OK;

  /* Nothing has changed: the first socket keeps its peer, and no call counts as
   * waiting, which would hold both sockets back from the next one. */
  TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect(pair.client, &remote, 10u));
  send_text(pair.client, "a");
  expect_text(pair.server, "a");
  for (size_t i = 0u; i < COUNTOF(sockets); ++i) {
    for (int attempt = 0; attempt < 2; ++attempt) {
      jb_tcp_shutdown(sockets[i]);
      TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(sockets[i], &remote, FIXTURE_WAIT_MS));
      jb_tcp_close(accept_client(listener));
    }
  }
  jb_tcp_close(waiting);
  jb_tcp_close(idle);
  jb_udp_close(udp);
  jb_tcp_listener_close(listener);
  close_pair(&pair);
}

/* A hook that starts the network uses up time of the call. The connection made
 * after the limit belongs to the next call. */
static void test_connect_limit_covers_the_ready_hook(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  clock_stands = true;
  ready_ms = 31u;
  const hal_status_t late = jb_tcp_connect(client, &remote, 30u);
  ready_ms = 0u;
  clock_stands = false;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, late);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_socket_t *server = accept_client(listener);
  send_text(client, "next call");
  expect_text(server, "next call");
  jb_tcp_close(server);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* The same for a call that finds the attempt of an earlier one complete. Once a
 * call has reported the connection, no later one is too late for it. */
static void test_connect_limit_covers_a_repeated_call(void) {
  static const struct {
    uint32_t ready_ms;
    uint32_t timeout_ms;
    hal_status_t status;
  } cases[] = {{30u, 30u, HAL_OK},
               {31u, 30u, HAL_ETIMEOUT},
               {1000u, 30u, HAL_ETIMEOUT},
               {1000u, 0u, HAL_OK},
               {1000u, JB_NET_TIMEOUT_FOREVER, HAL_OK}};
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    jb_socket_t *client = open_client();
    TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_tcp_connect_start(client, &remote));
    jb_socket_t *server = accept_client(listener);
    clock_stands = true;
    ready_ms = cases[i].ready_ms;
    const hal_status_t first = jb_tcp_connect(client, &remote, cases[i].timeout_ms);
    const hal_status_t next = jb_tcp_connect(client, &remote, cases[i].timeout_ms);
    ready_ms = 0u;
    clock_stands = false;
    TEST_ASSERT_EQUAL(cases[i].status, first);
    TEST_ASSERT_EQUAL(HAL_OK, next);
    send_text(client, "next call");
    expect_text(server, "next call");
    jb_tcp_close(server);
    jb_tcp_close(client);
  }
  jb_tcp_listener_close(listener);
}

static void test_pools_are_separate(void) {
  jb_socket_t sockets[2];
  jb_socket_pool_t pool;
  jb_mutex_t pool_lock = JB_MUTEX_INIT;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_pool_init(&pool, sockets, COUNTOF(sockets),
                                                &jb_socket_host_hooks, &pool_lock));
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client;
  jb_socket_t *extra;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&pool, &client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&pool, &extra));
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_udp_open(&pool, &extra));
  jb_tcp_close(&sockets[1]);
  const jb_net_endpoint_t remote = loopback(port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_socket_t *server = accept_client(listener);

  /* The end of one pool does not reach the sockets of the other. */
  jb_socket_pool_shutdown(&pool);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(client));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  expect_end(server, HAL_OK);
  jb_tcp_close(client);
  jb_tcp_close(server);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&pool, &client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(client));
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

static void test_connection_without_a_free_entry_is_closed(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client = connect_client(port);
  jb_socket_t *others[FIXTURE_SOCKETS - 2];
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &others[i]));
  jb_socket_t *server = client;
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &server));
  TEST_ASSERT_NULL(server);
  expect_end(client, HAL_OK);
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    jb_udp_close(others[i]);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

static void test_tcp_round_trip(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  TEST_ASSERT_FALSE(jb_tcp_listener_can_accept(listener));
  jb_socket_t *server;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_tcp_listener_accept(listener, NULL, 0u, &server));
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_tcp_listener_accept(listener, NULL, 20u, &server));
  jb_socket_t *client = connect_client(port);
  jb_net_endpoint_t remote;
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_tcp_listener_accept(listener, &remote, JB_NET_TIMEOUT_FOREVER, &server));
  uint16_t client_port;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(client, &client_port));
  const jb_net_endpoint_t expected = loopback(client_port);
  TEST_ASSERT_TRUE(jb_net_same_address(&expected, &remote));
  TEST_ASSERT_EQUAL(client_port, remote.port);

  /* Both ends stay connected for a later poll, also the accepted one, which
   * made no attempt of its own. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect_poll(client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect_poll(server));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(client));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(server));
  TEST_ASSERT_TRUE(jb_tcp_can_send(client));
  TEST_ASSERT_TRUE(jb_tcp_can_send(server));
  send_text(client, "ping");
  expect_text(server, "ping");
  send_text(server, "pong");
  expect_text(client, "pong");
  jb_tcp_close(client);
  jb_tcp_close(server);
  jb_tcp_listener_close(listener);
}

static void check_receive_timeout(void) {
  connection_t pair = connected_pair();
  char byte;
  size_t received = 1u;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_tcp_receive(pair.server, &byte, 1u, 0u, &received));
  TEST_ASSERT_EQUAL(0u, received);
  TEST_ASSERT_FALSE(jb_tcp_can_receive(pair.server));
  const uint64_t started = jb_monotonic_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_tcp_receive(pair.server, &byte, 1u, 130u, &received));
  const uint64_t waited = jb_monotonic_ms() - started;
  TEST_ASSERT_EQUAL(0u, received);
  TEST_ASSERT_TRUE(waited >= 110u);
  TEST_ASSERT_TRUE(waited < 1500u);
  close_pair(&pair);
}

static void test_tcp_receive_waits_for_its_timeout(void) {
  check_receive_timeout();
  /* The clock wraps during the wait. */
  clock_offset = UINT32_MAX - 40u - jb_socket_host_hooks.now_ms(&fixture_lock);
  check_receive_timeout();
}

static void test_tcp_peer_close_reads_as_the_end(void) {
  connection_t pair = connected_pair();
  jb_tcp_close(pair.client);
  expect_end(pair.server, HAL_OK);
  TEST_ASSERT_TRUE(jb_tcp_can_receive(pair.server));
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.server));

  /* Writing to the closed peer fails with a status and without SIGPIPE. The
   * first writes may be accepted before the reset arrives. */
  hal_status_t status = HAL_OK;
  for (int attempt = 0; attempt < 100 && status == HAL_OK; ++attempt) {
    size_t sent;
    status = jb_tcp_send(pair.server, "x", 1u, &sent);
    jb_sleep_ms(5u);
  }
  TEST_ASSERT_EQUAL(HAL_EIO, status);
#ifndef _WIN32
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.server));
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.server));
#endif
  /* The data had already ended well. */
  expect_end(pair.server, HAL_OK);
  jb_tcp_close(pair.server);
  jb_tcp_listener_close(pair.listener);
}

/* A peer may send its last bytes and close at once; they stay readable. */
static void test_tcp_peer_close_keeps_unread_bytes(void) {
  connection_t pair = connected_pair();
  send_text(pair.client, "bye");
  jb_tcp_close(pair.client);
  wait_until_readable(pair.server);
  TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.server));
  expect_text(pair.server, "bye");
  const uint64_t started = jb_monotonic_ms();
  while (jb_tcp_is_connected(pair.server) && time_left(started))
    jb_sleep_ms(1u);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.server));
  jb_tcp_close(pair.server);
  jb_tcp_listener_close(pair.listener);
}

/* A server that refuses a client answers and closes without reading the long
 * request, which resets the connection. */
static void refuse_with_answer(connection_t *pair) {
  send_much(pair->client);
  wait_until_readable(pair->server);
  send_text(pair->server, "busy");
  jb_tcp_close(pair->server);
  jb_sleep_ms(20u);
}

#ifndef _WIN32
/* Winsock alone drops the answer. */
static void test_tcp_peer_reset_keeps_the_answer(void) {
  connection_t pair = connected_pair();
  refuse_with_answer(&pair);
  TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
  TEST_ASSERT_TRUE(jb_tcp_can_receive(pair.client));
  expect_text(pair.client, "busy");
  expect_end(pair.client, HAL_EIO);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}
#endif

/* The system reports a reset once. A send that meets it must not turn the lost
 * connection into a clean end for the receiver. */
static void test_tcp_reset_met_by_a_send_reaches_the_receiver(void) {
  connection_t pair = connected_pair();
  refuse_with_answer(&pair);
  size_t sent;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_send(pair.client, "more", 4u, &sent));
  TEST_ASSERT_EQUAL(0u, sent);
#ifndef _WIN32
  expect_text(pair.client, "busy");
#endif
  expect_end(pair.client, HAL_EIO);
  expect_end(pair.client, HAL_EIO);
  TEST_ASSERT_TRUE(jb_tcp_can_receive(pair.client));
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.client));
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.client));
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}

/* Winsock reports a byte of urgent data the way it reports a failed attempt to
 * connect. The connection still works in both directions. */
static void test_tcp_urgent_data_is_not_a_loss(void) {
  connection_t pair = connected_pair();
#ifdef _WIN32
  const SOCKET descriptor = (SOCKET)pair.server->descriptor;
#else
  const int descriptor = (int)pair.server->descriptor;
#endif
  TEST_ASSERT_EQUAL_INT(1, (int)send(descriptor, "!", 1, MSG_OOB));
  send_text(pair.server, "ab");
  wait_until_readable(pair.client);
  TEST_ASSERT_TRUE(jb_tcp_can_send(pair.client));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
  expect_text(pair.client, "ab");
  send_text(pair.client, "cd");
  expect_text(pair.server, "cd");
  close_pair(&pair);
}

/* A peer may add bytes that nobody reads, for example an empty line behind its
 * request. The answer still arrives as a whole after the close. */
static void test_tcp_close_with_unread_input_delivers_the_answer(void) {
  static char chunk[64u * 1024u];
  connection_t pair = connected_pair();
  send_text(pair.client, "unread");
  wait_until_readable(pair.server);
  size_t sent = 0u;
  size_t accepted = 0u;
  do {
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_send(pair.server, chunk, sizeof(chunk), &sent));
    accepted += sent;
  } while (jb_tcp_can_send(pair.server) && accepted < 8u * 1024u * 1024u);
  jb_tcp_close(pair.server);
  size_t total = 0u;
  size_t received;
  do {
    TEST_ASSERT_EQUAL(
        HAL_OK, jb_tcp_receive(pair.client, chunk, sizeof(chunk), FIXTURE_WAIT_MS, &received));
    total += received;
  } while (received != 0u);
  TEST_ASSERT_EQUAL_size_t(accepted, total);
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}

/* The peer never reads. Each call returns at once and takes a part of the data
 * until the buffers are full. */
static void test_tcp_send_does_not_block(void) {
  static uint8_t chunk[64u * 1024u];
  connection_t pair = connected_pair();
  hal_status_t status = HAL_OK;
  size_t total = 0u;
  for (int attempt = 0; attempt < 8192 && status == HAL_OK; ++attempt) {
    size_t sent;
    const uint64_t started = jb_monotonic_ms();
    status = jb_tcp_send(pair.client, chunk, sizeof(chunk), &sent);
    TEST_ASSERT_TRUE(jb_monotonic_ms() - started < 500u);
    TEST_ASSERT_TRUE(sent <= sizeof(chunk));
    total += sent;
  }
  TEST_ASSERT_EQUAL(HAL_EAGAIN, status);
  TEST_ASSERT_NOT_EQUAL(0u, total);
#ifndef _WIN32
  errno = 0;
#endif
  /* A full buffer is not a loss, which would count as readable. */
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.client));
  TEST_ASSERT_FALSE(jb_tcp_can_receive(pair.client));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
  close_pair(&pair);
}

static void test_tcp_connect_to_a_closed_port_is_refused(void) {
  const jb_net_endpoint_t remote = loopback(closed_port());
  jb_socket_t *client;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_connect(client, &remote, FIXTURE_REFUSAL_MS));
  TEST_ASSERT_FALSE(jb_tcp_is_connected(client));
  jb_tcp_close(client);
}

/* The system reports a refused connection once. A readiness check before the
 * poll must not use that report up and leave the poll with a success. */
static void test_tcp_connect_in_steps_keeps_a_refusal(void) {
  const jb_net_endpoint_t remote = loopback(closed_port());
  jb_socket_t *client;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  hal_status_t status = jb_tcp_connect_start(client, &remote);
  const uint64_t started = jb_monotonic_ms();
  while (status == HAL_EAGAIN && jb_monotonic_ms() - started < FIXTURE_REFUSAL_MS) {
    jb_sleep_ms(20u);
    TEST_ASSERT_FALSE(jb_tcp_can_send(client));
    TEST_ASSERT_FALSE(jb_tcp_can_receive(client));
    status = jb_tcp_connect_poll(client);
  }
  TEST_ASSERT_EQUAL(HAL_EIO, status);
  TEST_ASSERT_FALSE(jb_tcp_can_send(client));
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_connect_poll(client));
  size_t count;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_send(client, "x", 1u, &count));
  char byte;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_receive(client, &byte, 1u, 0u, &count));
  jb_tcp_close(client);
}

/* A connected socket keeps its peer, also an accepted one: a connect elsewhere
 * is refused, one to the same peer finds the connection it has. */
static void test_tcp_repeated_connect_keeps_the_connection(void) {
  connection_t pair = connected_pair();
  const jb_net_endpoint_t peer = loopback(pair.port);
  jb_net_endpoint_t other_address = peer;
  other_address.addr[3] = 2u;
  const jb_net_endpoint_t others[] = {loopback(closed_port()), other_address,
                                      loopback_v6(pair.port)};
  /* Linux itself answers the first of these calls with a success. */
  for (size_t i = 0u; i < COUNTOF(others); ++i) {
    TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect(pair.client, &others[i], 10u));
    TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect_start(pair.server, &others[i]));
  }
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.client, &peer, 10u));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect_poll(pair.client));
  uint16_t client_port;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(pair.client, &client_port));
  const jb_net_endpoint_t client = loopback(client_port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.server, &client, 10u));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect_start(pair.server, &client));
  send_text(pair.client, "ping");
  expect_text(pair.server, "ping");
  send_text(pair.server, "pong");
  expect_text(pair.client, "pong");
  close_pair(&pair);
}

static void test_tcp_shutdown_reaches_both_ends(void) {
  const connection_t pair = connected_pair();
  send_text(pair.client, "last");
  jb_tcp_shutdown(pair.client);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));
  TEST_ASSERT_FALSE(jb_tcp_can_send(pair.client));
  expect_text(pair.server, "last");
  expect_end(pair.server, HAL_OK);
  expect_end(pair.client, HAL_OK);
  close_pair(&pair);
}

static void test_tcp_send_after_a_local_shutdown_keeps_the_clean_end(void) {
  connection_t pair = connected_pair();
  send_much(pair.client);
  wait_until_readable(pair.server);
  jb_tcp_shutdown(pair.client);
  jb_tcp_close(pair.server);
  jb_sleep_ms(20u);
  size_t sent;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_send(pair.client, "x", 1u, &sent));
  expect_end(pair.client, HAL_OK);
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}

/* Clients that connect before the program accepts them wait in the queue. */
static void test_listener_holds_its_backlog(void) {
  enum { CLIENTS = 5 };
  jb_net_endpoint_t local = loopback(0u);
  jb_socket_t *listener;
  jb_socket_t *clients[CLIENTS];
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_bind(listener, &local));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_listen(listener, CLIENTS));
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(listener, &local.port));
  for (size_t i = 0u; i < CLIENTS; ++i)
    clients[i] = connect_client(local.port);
  for (size_t i = 0u; i < CLIENTS; ++i) {
    jb_tcp_close(accept_client(listener));
    jb_tcp_close(clients[i]);
  }
  jb_tcp_listener_close(listener);
}

/* The pool ends after the system has accepted a connection. */
static void test_shutdown_of_the_pool_during_an_accept(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client = connect_client(port);
  jb_socket_t *accepted;
  ready_ends_pool = true;
  const hal_status_t status = jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &accepted);
  ready_ends_pool = false;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, status);
  TEST_ASSERT_NULL(accepted);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* The pool ends between the wait of a call and its read. */
static void test_shutdown_of_the_pool_before_the_read(void) {
  connection_t pair = connected_pair();
  send_text(pair.server, "x");
  wait_until_readable(pair.client);
  char byte;
  size_t received;
  unlocks_before_the_end = 2u;
  TEST_ASSERT_EQUAL(HAL_ECANCELED,
                    jb_tcp_receive(pair.client, &byte, 1u, FIXTURE_WAIT_MS, &received));
  TEST_ASSERT_EQUAL(0u, received);
  close_pair(&pair);

  uint16_t port;
  jb_socket_t *accepted;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client = connect_client(port);
  while (!jb_tcp_listener_can_accept(listener))
    jb_sleep_ms(1u);
  unlocks_before_the_end = 2u;
  TEST_ASSERT_EQUAL(HAL_ECANCELED,
                    jb_tcp_listener_accept(listener, NULL, FIXTURE_WAIT_MS, &accepted));
  TEST_ASSERT_NULL(accepted);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* An accepted connection may use the entry of an earlier client. It must not
 * pass for a connection to the peer of that client. */
static void test_tcp_accepted_connection_forgets_the_last_peer(void) {
  const connection_t earlier = connected_pair();
  const jb_net_endpoint_t peer = loopback(earlier.port);
  jb_socket_t *place;
  jb_tcp_close(earlier.client);
  jb_tcp_close(earlier.server);
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &place));
  TEST_ASSERT_EQUAL_PTR(earlier.client, place);
  jb_socket_t *client = connect_client(earlier.port);
  jb_udp_close(place);
  jb_socket_t *accepted = accept_client(earlier.listener);
  TEST_ASSERT_EQUAL_PTR(earlier.client, accepted);
  TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect(accepted, &peer, 0u));
  jb_tcp_close(client);
  jb_tcp_close(accepted);
  jb_tcp_listener_close(earlier.listener);
}

/* The peer has ended the connection, with a FIN or with a reset. connect then
 * makes a new connection, to the same peer or to another one, or fails. */
static void check_connect_after_the_end(bool reset, bool elsewhere) {
  uint16_t other_port;
  connection_t pair = connected_pair();
  jb_socket_t *other_listener = open_listener(&other_port);
  if (reset) {
    send_much(pair.client);
    wait_until_readable(pair.server);
  }
  jb_tcp_close(pair.server);
  expect_end(pair.client, reset ? HAL_EIO : HAL_OK);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));

  const jb_net_endpoint_t next = loopback(elsewhere ? other_port : pair.port);
  for (int attempt = 0; attempt < 3; ++attempt) {
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.client, &next, FIXTURE_WAIT_MS));
    TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
  }
  jb_socket_t *next_listener = elsewhere ? other_listener : pair.listener;
  pair.server = accept_client(next_listener);
  send_text(pair.client, "again");
  expect_text(pair.server, "again");
  jb_socket_t *extra;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_tcp_listener_accept(next_listener, NULL, 20u, &extra));
  jb_tcp_close(pair.server);
  jb_tcp_listener_close(other_listener);
  jb_tcp_listener_close(pair.listener);

  /* Nobody listens any more, so the old success must not come back. */
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_connect(pair.client, &next, FIXTURE_REFUSAL_MS));
  jb_tcp_close(pair.client);
}

static void test_tcp_connect_after_the_peer_has_ended_the_connection(void) {
  check_connect_after_the_end(false, false);
  check_connect_after_the_end(false, true);
  check_connect_after_the_end(true, false);
  check_connect_after_the_end(true, true);
}

/* Received bytes keep a connection that the peer has closed until they are
 * read; connect does not drop them. */
static void test_tcp_connect_keeps_unread_bytes(void) {
  connection_t pair = connected_pair();
  uint16_t other_port;
  jb_socket_t *other_listener = open_listener(&other_port);
  const jb_net_endpoint_t other = loopback(other_port);
  send_text(pair.server, "bye");
  jb_tcp_close(pair.server);
  wait_until_readable(pair.client);
  TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect(pair.client, &other, FIXTURE_WAIT_MS));
  expect_text(pair.client, "bye");
  expect_end(pair.client, HAL_OK);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.client, &other, FIXTURE_WAIT_MS));
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(other_listener);
  jb_tcp_listener_close(pair.listener);
}

#ifndef _WIN32
/* A reset does not cost the answer either, also when a readiness check has met
 * the reset first. */
static void test_tcp_connect_keeps_the_answer_before_a_reset(void) {
  for (int checked = 0; checked < 2; ++checked) {
    connection_t pair = connected_pair();
    uint16_t other_port;
    jb_socket_t *other_listener = open_listener(&other_port);
    const jb_net_endpoint_t other = loopback(other_port);
    refuse_with_answer(&pair);
    if (checked != 0)
      TEST_ASSERT_FALSE(jb_tcp_can_send(pair.client));
    TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_connect(pair.client, &other, FIXTURE_WAIT_MS));
    expect_text(pair.client, "busy");
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.client, &other, FIXTURE_WAIT_MS));
    TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
    jb_tcp_close(pair.client);
    jb_tcp_listener_close(other_listener);
    jb_tcp_listener_close(pair.listener);
  }
}
#endif

/* After jb_tcp_shutdown a connect makes a new connection, also when received
 * bytes were left unread. */
static void test_tcp_connect_after_a_local_shutdown(void) {
  uint16_t ports[2];
  jb_socket_t *listeners[2];
  for (size_t i = 0u; i < COUNTOF(listeners); ++i)
    listeners[i] = open_listener(&ports[i]);
  for (size_t i = 0u; i < COUNTOF(listeners); ++i) {
    jb_socket_t *client = connect_client(ports[0]);
    jb_socket_t *first = accept_client(listeners[0]);
    send_text(first, "unread");
    wait_until_readable(client);
    TEST_ASSERT_TRUE(jb_tcp_can_send(client));
    jb_tcp_shutdown(client);
    TEST_ASSERT_FALSE(jb_tcp_is_connected(client));
    TEST_ASSERT_FALSE(jb_tcp_can_send(client));

    const jb_net_endpoint_t next = loopback(ports[i]);
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &next, FIXTURE_WAIT_MS));
    TEST_ASSERT_TRUE(jb_tcp_can_send(client));
    TEST_ASSERT_TRUE(jb_tcp_is_connected(client));
    jb_socket_t *second = accept_client(listeners[i]);
    send_text(second, "new");
    expect_text(client, "new");
    jb_tcp_close(second);
    jb_tcp_close(first);
    jb_tcp_close(client);
  }
  for (size_t i = 0u; i < COUNTOF(listeners); ++i)
    jb_tcp_listener_close(listeners[i]);
}

static void test_listener_port_in_use_and_after_a_restart(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t local = loopback(port);
  jb_socket_t *busy;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &busy));
  TEST_ASSERT_EQUAL(HAL_EBUSY, jb_tcp_listener_bind(busy, &local));
  /* The listener without a port can still be bound. */
  const jb_net_endpoint_t any = loopback(0u);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_bind(busy, &any));
  const jb_net_endpoint_t other_family = loopback_v6(0u);
  TEST_ASSERT_EQUAL(HAL_ESTATE, jb_tcp_listener_bind(busy, &other_family));
  jb_tcp_listener_close(busy);

  /* A program that restarts its server binds the port again at once, while a
   * connection that the server closed first still waits in the system. */
  jb_socket_t *client = connect_client(port);
  jb_tcp_close(accept_client(listener));
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_bind(listener, &local));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_listen(listener, 2u));
  jb_tcp_listener_close(listener);
}

static void test_system_chooses_the_port(void) {
  const jb_net_endpoint_t any = loopback(0u);
  jb_socket_t *listener;
  uint16_t port = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_bind(listener, &any));
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(listener, &port));
  TEST_ASSERT_NOT_EQUAL(0u, port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_listen(listener, 1u));
  jb_tcp_close(connect_client(port));
  jb_tcp_listener_close(listener);

  jb_socket_t *udp;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_bind(udp, &any));
  port = 0u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(udp, &port));
  TEST_ASSERT_NOT_EQUAL(0u, port);
  jb_udp_close(udp);
}

/* Without IPv6 in the system the bind fails and the rest does not apply. */
static void test_ipv6_connection(void) {
  const jb_net_endpoint_t local = loopback_v6(0u);
  jb_socket_t *listener;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  if (jb_tcp_listener_bind(listener, &local) != HAL_OK) {
    jb_tcp_listener_close(listener);
    TEST_IGNORE_MESSAGE("no IPv6 loopback address");
  }
  jb_net_endpoint_t remote = local;
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(listener, &remote.port));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_listen(listener, 1u));
  jb_socket_t *client;
  jb_socket_t *server;
  jb_net_endpoint_t peer;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_accept(listener, &peer, FIXTURE_WAIT_MS, &server));
  TEST_ASSERT_TRUE(jb_net_same_address(&local, &peer));
  send_text(client, "six");
  expect_text(server, "six");
  jb_tcp_close(client);
  jb_tcp_close(server);
  jb_tcp_listener_close(listener);

  jb_socket_t *udp;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_bind(udp, &local));
  TEST_ASSERT_EQUAL(HAL_OK, jb_socket_local_port(udp, &remote.port));
  TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_udp_set_broadcast(udp, true));
  size_t count;
  const jb_net_endpoint_t ipv4 = loopback(remote.port);
  TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_udp_send(udp, "x", 1u, &ipv4, &count));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(udp, "x", 1u, &remote, &count));
  char byte = 0;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_receive(udp, &byte, 1u, &peer, FIXTURE_WAIT_MS, &count));
  TEST_ASSERT_EQUAL('x', byte);
  TEST_ASSERT_TRUE(jb_net_same_address(&local, &peer));
  jb_udp_close(udp);
}

static void test_address_without_support_is_refused(void) {
  jb_net_endpoint_t unspecified = loopback(1u);
  unspecified.family = JB_NET_AF_UNSPEC;
  jb_net_endpoint_t short_address = loopback(1u);
  short_address.addr_len = 3u;
  jb_net_endpoint_t short_v6 = loopback_v6(1u);
  short_v6.addr_len = JB_NET_IPV4_BYTES;
  const jb_net_endpoint_t refused[] = {unspecified, short_address, short_v6};
  uint16_t port;
  jb_socket_t *udp = open_udp(&port);
  jb_socket_t *client;
  jb_socket_t *listener;
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_open(&fixture_pool, &client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  for (size_t i = 0u; i < COUNTOF(refused); ++i) {
    size_t sent;
    TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_tcp_connect(client, &refused[i], 0u));
    TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_tcp_listener_bind(listener, &refused[i]));
    TEST_ASSERT_EQUAL(HAL_EUNSUPPORTED, jb_udp_send(udp, "x", 1u, &refused[i], &sent));
  }
  jb_tcp_listener_close(listener);
  jb_tcp_close(client);
  jb_udp_close(udp);
}

static void expect_datagram(jb_socket_t *socket, const char *expected, size_t capacity,
                            uint16_t expected_port) {
  char buffer[16] = {0};
  jb_net_endpoint_t sender;
  size_t received;
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_udp_receive(socket, buffer, capacity, &sender, FIXTURE_WAIT_MS, &received));
  TEST_ASSERT_EQUAL(strlen(expected), received);
  TEST_ASSERT_EQUAL_STRING(expected, buffer);
  const jb_net_endpoint_t address = loopback(expected_port);
  TEST_ASSERT_TRUE(jb_net_same_address(&address, &sender));
  TEST_ASSERT_EQUAL(expected_port, sender.port);
}

static void test_udp_datagrams(void) {
  uint16_t port;
  uint16_t receiver_port;
  jb_socket_t *receiver = open_udp(&receiver_port);
  const jb_net_endpoint_t destination = loopback(receiver_port);
  jb_socket_t *socket;
  size_t count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &socket));
  TEST_ASSERT_EQUAL(HAL_EBUSY, jb_udp_bind(socket, &destination));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(socket, "probe", 5u, &destination, &count));
  TEST_ASSERT_EQUAL(0u, count);
  port = bind_next_port(socket, jb_udp_bind);
  TEST_ASSERT_TRUE(jb_udp_can_send(socket));
  TEST_ASSERT_FALSE(jb_udp_can_receive(receiver));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(socket, "probe", 5u, &destination, &count));
  TEST_ASSERT_EQUAL(5u, count);
  expect_datagram(receiver, "probe", 15u, port);
  char buffer[16];
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT,
                    jb_udp_receive(receiver, buffer, sizeof(buffer), NULL, 30u, &count));
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_udp_receive(receiver, buffer, sizeof(buffer), NULL, 0u, &count));

  /* A datagram longer than the buffer arrives cut and is used up. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(socket, "123456789", 9u, &destination, &count));
  const uint64_t started = jb_monotonic_ms();
  while (!jb_udp_can_receive(receiver) && time_left(started))
    jb_sleep_ms(1u);
  TEST_ASSERT_TRUE(jb_udp_can_receive(receiver));
  expect_datagram(receiver, "1234", 4u, port);
  TEST_ASSERT_FALSE(jb_udp_can_receive(receiver));

  /* Winsock reports a datagram without a receiver as an error of the next
   * receive; for a receiver it is none, so the wait ends by its timeout. */
  jb_udp_close(receiver);
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(socket, "probe", 5u, &destination, &count));
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT,
                    jb_udp_receive(socket, buffer, sizeof(buffer), NULL, 200u, &count));
  TEST_ASSERT_TRUE(jb_udp_can_send(socket));
  jb_udp_close(socket);
}

static void test_udp_empty_datagram(void) {
  uint16_t port;
  jb_socket_t *socket = open_udp(&port);
  const jb_net_endpoint_t self = loopback(port);
  jb_net_endpoint_t sender = loopback_v6(0u);
  char byte;
  size_t count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(socket, NULL, 0u, &self, &count));
  TEST_ASSERT_EQUAL(0u, count);
  count = 1u;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_receive(socket, &byte, 1u, &sender, FIXTURE_WAIT_MS, &count));
  TEST_ASSERT_EQUAL(0u, count);
  TEST_ASSERT_EQUAL(port, sender.port);
  TEST_ASSERT_TRUE(jb_net_same_address(&self, &sender));
  TEST_ASSERT_EQUAL_MEMORY(self.addr, sender.addr, sizeof(self.addr));
  TEST_ASSERT_FALSE(jb_udp_can_receive(socket));
  jb_udp_close(socket);
}

static hal_status_t take_byte(jb_socket_t *socket, uint32_t timeout_ms) {
  char byte = 0;
  size_t received;
  const hal_status_t status = jb_tcp_receive(socket, &byte, 1u, timeout_ms, &received);
  TEST_ASSERT_EQUAL(status == HAL_OK ? 1u : 0u, received);
  return status;
}

static hal_status_t take_datagram(jb_socket_t *socket, uint32_t timeout_ms) {
  char byte = 0;
  size_t received;
  const hal_status_t status = jb_udp_receive(socket, &byte, 1u, NULL, timeout_ms, &received);
  TEST_ASSERT_EQUAL(status == HAL_OK ? 1u : 0u, received);
  return status;
}

static hal_status_t take_connection(jb_socket_t *listener, uint32_t timeout_ms) {
  jb_socket_t *accepted;
  const hal_status_t status = jb_tcp_listener_accept(listener, NULL, timeout_ms, &accepted);
  TEST_ASSERT_EQUAL(status == HAL_OK, accepted != NULL);
  jb_tcp_close(accepted);
  return status;
}

typedef struct {
  uint32_t pause_ms;
  uint32_t timeout_ms;
  hal_status_t status;
} late_case_t;

/* The pause comes between the start of the call and its look at the socket. */
static void check_late_result(hal_status_t (*take)(jb_socket_t *, uint32_t), jb_socket_t *socket,
                              const late_case_t *item) {
  clock_stands = true;
  pause_ms = item->pause_ms;
  looks_before_the_pause = 2u;
  const hal_status_t status = take(socket, item->timeout_ms);
  looks_before_the_pause = 0u;
  clock_stands = false;
  TEST_ASSERT_EQUAL(item->status, status);
  if (status != HAL_OK)
    TEST_ASSERT_EQUAL(HAL_OK, take(socket, FIXTURE_WAIT_MS));
}

/* A call that gets the processor back after its limit takes nothing: bytes,
 * datagrams and connections stay for the next one. */
static void test_what_comes_late_stays_for_the_next_call(void) {
  static const late_case_t cases[] = {{30u, 30u, HAL_OK},
                                      {31u, 30u, HAL_ETIMEOUT},
                                      {1000u, 0u, HAL_OK},
                                      {1000u, JB_NET_TIMEOUT_FOREVER, HAL_OK}};
  connection_t pair = connected_pair();
  uint16_t port;
  jb_socket_t *udp = open_udp(&port);
  const jb_net_endpoint_t self = loopback(port);
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    send_text(pair.client, "x");
    wait_until_readable(pair.server);
    check_late_result(take_byte, pair.server, &cases[i]);
    size_t sent;
    TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(udp, "x", 1u, &self, &sent));
    while (!jb_udp_can_receive(udp))
      jb_sleep_ms(1u);
    check_late_result(take_datagram, udp, &cases[i]);
    jb_socket_t *client = connect_client(pair.port);
    while (!jb_tcp_listener_can_accept(pair.listener))
      jb_sleep_ms(1u);
    check_late_result(take_connection, pair.listener, &cases[i]);
    jb_tcp_close(client);
  }
  jb_udp_close(udp);
  close_pair(&pair);
}

/* A wait is made of slices, but never lasts a whole slice for a shorter time. */
static void test_short_waits_stay_short(void) {
  enum { WAITS = 20 };
  uint16_t port;
  char byte;
  size_t count;
  jb_socket_t *socket = open_udp(&port);
  const uint64_t started = jb_monotonic_ms();
  for (int i = 0; i < WAITS; ++i)
    TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_udp_receive(socket, &byte, 1u, NULL, 2u, &count));
  TEST_ASSERT_LESS_THAN(WAITS * 40u, (unsigned)(jb_monotonic_ms() - started));
  jb_udp_close(socket);
}

static void test_udp_broadcast_needs_permission(void) {
  uint16_t port;
  jb_socket_t *socket = open_udp(&port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_set_broadcast(socket, true));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_set_broadcast(socket, false));
#ifdef __linux__
  /* Linux routes this directed broadcast through loopback. */
  jb_net_endpoint_t broadcast = loopback(port);
  memset(broadcast.addr + 1, 0xff, 3u);
  size_t sent = 1u;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_udp_send(socket, "probe", 5u, &broadcast, &sent));
  TEST_ASSERT_EQUAL(0u, sent);
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_set_broadcast(socket, true));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(socket, "probe", 5u, &broadcast, &sent));
  TEST_ASSERT_EQUAL(5u, sent);
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_set_broadcast(socket, false));
  TEST_ASSERT_EQUAL(HAL_EIO, jb_udp_send(socket, "probe", 5u, &broadcast, &sent));
#endif
  jb_udp_close(socket);
}

static void test_resolver_names_literals_and_capacity(void) {
  jb_net_endpoint_t results[8];
  size_t count;
  TEST_ASSERT_EQUAL(HAL_OK, jb_net_resolve(&fixture_pool, "localhost", JB_NET_AF_INET, results,
                                           COUNTOF(results), &count));
  TEST_ASSERT_TRUE(count >= 1u);
  const jb_net_endpoint_t expected = loopback(0u);
  bool found = false;
  for (size_t i = 0u; i < count; ++i) {
    TEST_ASSERT_EQUAL(JB_NET_AF_INET, results[i].family);
    TEST_ASSERT_EQUAL(0u, results[i].port);
    found = found || jb_net_same_address(&results[i], &expected);
    for (size_t other = 0u; other < i; ++other)
      TEST_ASSERT_FALSE(jb_net_same_address(&results[i], &results[other]));
  }
  TEST_ASSERT_TRUE(found);

  size_t needed = 0u;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_net_resolve(&fixture_pool, "localhost", JB_NET_AF_INET, NULL, 0u, &needed));
  TEST_ASSERT_EQUAL(count, needed);

  const jb_net_endpoint_t expected_v6 = loopback_v6(0u);
  TEST_ASSERT_EQUAL(HAL_OK,
                    jb_net_resolve(&fixture_pool, "::1", JB_NET_AF_INET6, results, 1u, &count));
  TEST_ASSERT_EQUAL(1u, count);
  TEST_ASSERT_TRUE(jb_net_same_address(&results[0], &expected_v6));

#ifndef JB_TEST_WRAPS_SOCKET_CALLS
  /* An unknown name is absent, or the resolver is offline. With wrapped calls
   * test_resolver_statuses() covers this without asking a name server. */
  const hal_status_t unknown = jb_net_resolve(&fixture_pool, "unknown.invalid", JB_NET_AF_UNSPEC,
                                              results, COUNTOF(results), &count);
  TEST_ASSERT_TRUE(unknown == HAL_ENOENT || unknown == HAL_EAGAIN);
  TEST_ASSERT_EQUAL(0u, count);
#endif
}

static void test_resolver_checks_its_arguments(void) {
  jb_net_endpoint_t result = loopback(0u);
  size_t count = 1u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_net_resolve_check("a", JB_NET_AF_INET, &result, 1u, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_net_resolve_check(NULL, JB_NET_AF_INET, &result, 1u, &count));
  TEST_ASSERT_EQUAL(0u, count);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_net_resolve_check("", JB_NET_AF_INET, &result, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_net_resolve_check("a", JB_NET_AF_INET, NULL, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_net_resolve_check("a", (jb_net_family_t)3, &result, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_OK, jb_net_resolve_check("a", JB_NET_AF_UNSPEC, NULL, 0u, &count));
  TEST_ASSERT_EQUAL(HAL_OK, jb_net_resolve_check("a", JB_NET_AF_INET, &result, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_OK, jb_net_resolve_check("a", JB_NET_AF_INET6, &result, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_net_resolve(NULL, "127.0.0.1", JB_NET_AF_INET, &result, 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL,
                    jb_net_resolve(&fixture_pool, "", JB_NET_AF_INET, &result, 1u, &count));
}

static void test_same_address(void) {
  const jb_net_endpoint_t first = loopback(80u);
  jb_net_endpoint_t second = loopback(8080u);
  TEST_ASSERT_TRUE(jb_net_same_address(&first, &second));
  second.addr[3] = 2u;
  TEST_ASSERT_FALSE(jb_net_same_address(&first, &second));
  jb_net_endpoint_t mapped = first;
  mapped.family = JB_NET_AF_INET6;
  TEST_ASSERT_FALSE(jb_net_same_address(&first, &mapped));
  mapped.addr_len = JB_NET_IPV6_BYTES;
  jb_net_endpoint_t scoped = mapped;
  TEST_ASSERT_TRUE(jb_net_same_address(&mapped, &scoped));
  scoped.scope_id = 2u;
  TEST_ASSERT_FALSE(jb_net_same_address(&mapped, &scoped));
  scoped = mapped;
  scoped.addr_len = JB_NET_IPV4_BYTES;
  TEST_ASSERT_FALSE(jb_net_same_address(&mapped, &scoped));
  jb_net_endpoint_t oversized = mapped;
  oversized.addr_len = JB_NET_IPV6_BYTES + 1u;
  scoped = oversized;
  TEST_ASSERT_FALSE(jb_net_same_address(&oversized, &scoped));
  TEST_ASSERT_FALSE(jb_net_same_address(&first, NULL));
  TEST_ASSERT_FALSE(jb_net_same_address(NULL, &first));
}

/* A child process that lives for about two seconds and inherits every
 * inheritable handle of this process. */
#ifdef _WIN32
typedef PROCESS_INFORMATION child_t;
#else
typedef pid_t child_t;
#endif

static child_t start_child(void) {
  child_t child;
#ifdef _WIN32
  STARTUPINFOA startup;
  memset(&startup, 0, sizeof(startup));
  startup.cb = sizeof(startup);
  char command[] = "cmd.exe /c ping -n 3 127.0.0.1 >nul";
  TEST_ASSERT_TRUE(CreateProcessA(NULL, command, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL,
                                  &startup, &child) != 0);
#else
  char program[] = "sleep";
  char seconds[] = "2";
  char *const arguments[] = {program, seconds, NULL};
  TEST_ASSERT_EQUAL(0, posix_spawnp(&child, "sleep", NULL, NULL, arguments, environ));
#endif
  return child;
}

static void stop_child(child_t child) {
#ifdef _WIN32
  (void)TerminateProcess(child.hProcess, 0);
  (void)WaitForSingleObject(child.hProcess, INFINITE);
  (void)CloseHandle(child.hThread);
  (void)CloseHandle(child.hProcess);
#else
  int status;
  (void)kill(child, SIGTERM);
  (void)waitpid(child, &status, 0);
#endif
}

/* A program starts a child process while it serves. Closing its sockets must
 * still release the ports and end the connection. */
static void test_child_processes_do_not_inherit_sockets(void) {
  connection_t pair = connected_pair();
  uint16_t udp_port;
  jb_socket_t *udp = open_udp(&udp_port);
  const child_t child = start_child();
  jb_tcp_close(pair.server);
  jb_tcp_listener_close(pair.listener);
  jb_udp_close(udp);
  char byte;
  size_t received = 1u;
  const hal_status_t ended = jb_tcp_receive(pair.client, &byte, 1u, 1000u, &received);
  const jb_net_endpoint_t tcp_local = loopback(pair.port);
  const jb_net_endpoint_t udp_local = loopback(udp_port);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &pair.listener));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  const hal_status_t tcp_bound = jb_tcp_listener_bind(pair.listener, &tcp_local);
  const hal_status_t udp_bound = jb_udp_bind(udp, &udp_local);
  stop_child(child);
  TEST_ASSERT_EQUAL(HAL_OK, ended);
  TEST_ASSERT_EQUAL(0u, received);
  TEST_ASSERT_EQUAL(HAL_OK, tcp_bound);
  TEST_ASSERT_EQUAL(HAL_OK, udp_bound);
  jb_udp_close(udp);
  jb_tcp_listener_close(pair.listener);
  jb_tcp_close(pair.client);
}

/* One call on a thread of its own. The other thread reads the result after the
 * join, or under the lock of the pool. */
typedef struct {
  jb_thread_t thread;
  jb_thread_fn function;
  jb_socket_t *socket;
  jb_net_endpoint_t remote;
  uint32_t timeout_ms;
  bool running;
  hal_status_t status;
  size_t received;
  jb_socket_t *accepted;
} waiting_call_t;

static void set_result(waiting_call_t *call, hal_status_t status) {
  jb_mutex_lock(&fixture_lock);
  call->status = status;
  jb_mutex_unlock(&fixture_lock);
}

static hal_status_t result_of(waiting_call_t *call) {
  jb_mutex_lock(&fixture_lock);
  const hal_status_t status = call->status;
  jb_mutex_unlock(&fixture_lock);
  return status;
}

static void receive_datagram(void *context) {
  waiting_call_t *call = (waiting_call_t *)context;
  char byte;
  set_result(call,
             jb_udp_receive(call->socket, &byte, 1u, NULL, call->timeout_ms, &call->received));
}

static void receive_byte(void *context) {
  waiting_call_t *call = (waiting_call_t *)context;
  char byte;
  set_result(call, jb_tcp_receive(call->socket, &byte, 1u, call->timeout_ms, &call->received));
}

static void accept_connection(void *context) {
  waiting_call_t *call = (waiting_call_t *)context;
  set_result(call, jb_tcp_listener_accept(call->socket, NULL, call->timeout_ms, &call->accepted));
}

static void run_call(void *context) {
  waiting_call_t *call = (waiting_call_t *)context;
  jb_mutex_lock(&fixture_lock);
  call->running = true;
  jb_mutex_unlock(&fixture_lock);
  call->function(call);
}

static bool is_running(waiting_call_t *call) {
  jb_mutex_lock(&fixture_lock);
  const bool running = call->running;
  jb_mutex_unlock(&fixture_lock);
  return running;
}

/* A busy Windows starts a thread only after some hundred milliseconds, later
 * than the cases end its wait. */
static void start_call(waiting_call_t *call, jb_thread_fn function, jb_socket_t *socket,
                       uint32_t timeout_ms) {
  call->function = function;
  call->socket = socket;
  call->timeout_ms = timeout_ms;
  call->running = false;
  call->status = HAL_NONE;
  call->received = 1u;
  call->accepted = NULL;
  TEST_ASSERT_EQUAL(HAL_OK, jb_thread_start(&call->thread, run_call, call));
  while (!is_running(call))
    jb_sleep_ms(1u);
}

/* A wait without a limit goes on whatever the clock shows. */
static void test_tcp_receive_without_a_limit(void) {
  const connection_t pair = connected_pair();
  waiting_call_t call;
  clock_calls = 0u;
  clock_goes_back = true;
  start_call(&call, receive_byte, pair.client, JB_NET_TIMEOUT_FOREVER);
  jb_sleep_ms(50u);
  const hal_status_t before = result_of(&call);
  send_text(pair.server, "x");
  jb_thread_join(&call.thread);
  clock_goes_back = false;
  TEST_ASSERT_EQUAL(HAL_NONE, before);
  TEST_ASSERT_EQUAL(HAL_OK, call.status);
  TEST_ASSERT_EQUAL(1u, call.received);
  close_pair(&pair);
}

/* Two threads wait on one socket. An event ends one call, and the other goes on
 * waiting for the next event. */
static void test_threads_share_a_waiting_socket(void) {
  enum { ROUNDS = 10 };
  uint16_t port;
  jb_socket_t *socket = open_udp(&port);
  const jb_net_endpoint_t self = loopback(port);
  for (int round = 0; round < ROUNDS; ++round) {
    waiting_call_t calls[2];
    size_t sent;
    for (size_t i = 0u; i < COUNTOF(calls); ++i)
      start_call(&calls[i], receive_datagram, socket, JB_NET_TIMEOUT_FOREVER);
    jb_sleep_ms(10u);
    const hal_status_t first = jb_udp_send(socket, "a", 1u, &self, &sent);
    jb_sleep_ms(10u);
    const hal_status_t second = jb_udp_send(socket, "b", 1u, &self, &sent);
    for (size_t i = 0u; i < COUNTOF(calls); ++i)
      jb_thread_join(&calls[i].thread);
    TEST_ASSERT_EQUAL(HAL_OK, first);
    TEST_ASSERT_EQUAL(HAL_OK, second);
    for (size_t i = 0u; i < COUNTOF(calls); ++i)
      TEST_ASSERT_EQUAL(HAL_OK, calls[i].status);
  }
  jb_udp_close(socket);
}

/* Shut a connection down while another thread waits for its data. The result is
 * HAL_ETIMEOUT when that call had ended before. */
static hal_status_t shutdown_during_a_receive(jb_socket_t *socket, size_t *out_received) {
  waiting_call_t call;
  start_call(&call, receive_byte, socket, FIXTURE_WAIT_MS);
  jb_sleep_ms(100u);
  const hal_status_t before = result_of(&call);
  const uint64_t started = jb_monotonic_ms();
  jb_tcp_shutdown(socket);
  jb_thread_join(&call.thread);
  *out_received = call.received;
  return before == HAL_NONE && jb_monotonic_ms() - started < 1000u ? call.status : HAL_ETIMEOUT;
}

static void test_tcp_shutdown_ends_a_waiting_receive(void) {
  const connection_t pair = connected_pair();
  size_t received;
  TEST_ASSERT_EQUAL(HAL_OK, shutdown_during_a_receive(pair.client, &received));
  TEST_ASSERT_EQUAL(0u, received);
  TEST_ASSERT_TRUE(jb_tcp_can_receive(pair.client));
  expect_end(pair.client, HAL_OK);
  close_pair(&pair);
}

/* The end of the pool ends waits in other threads, also where the shutdown of
 * a socket does not wake the waiter (UDP). */
static void test_shutdown_of_the_pool_ends_waits(void) {
  connection_t pair = connected_pair();
  uint16_t port;
  jb_socket_t *udp = open_udp(&port);
  waiting_call_t calls[3];
  start_call(&calls[0], receive_datagram, udp, JB_NET_TIMEOUT_FOREVER);
  start_call(&calls[1], receive_byte, pair.server, JB_NET_TIMEOUT_FOREVER);
  start_call(&calls[2], accept_connection, pair.listener, JB_NET_TIMEOUT_FOREVER);
  jb_sleep_ms(200u);
  hal_status_t before[3];
  for (size_t i = 0u; i < COUNTOF(calls); ++i)
    before[i] = result_of(&calls[i]);
  const uint64_t started = jb_monotonic_ms();
  jb_socket_pool_shutdown(&fixture_pool);
  for (size_t i = 0u; i < COUNTOF(calls); ++i)
    jb_thread_join(&calls[i].thread);
  const uint64_t ended_after = jb_monotonic_ms() - started;
  for (size_t i = 0u; i < COUNTOF(calls); ++i) {
    TEST_ASSERT_EQUAL(HAL_NONE, before[i]);
    TEST_ASSERT_EQUAL(HAL_ECANCELED, calls[i].status);
  }
  TEST_ASSERT_TRUE(ended_after < 1000u);

  /* Every later call fails until the socket is closed. */
  size_t count;
  const jb_net_endpoint_t remote = loopback(pair.port);
  TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_send(pair.client, "x", 1u, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_tcp_connect(pair.client, &remote, 0u));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_udp_send(udp, "x", 1u, &remote, &count));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_socket_local_port(pair.listener, &port));
  close_pair(&pair);
  jb_udp_close(udp);
}

#ifdef JB_TEST_WRAPS_SOCKET_CALLS
/* What the wrapped system calls do. The tests change one of these at a time
 * and restore it before their assertions. */

/* A socket error that the system holds for a connection: poll flags the socket
 * and SO_ERROR returns the error once. */
static atomic_int pending_error;
/* The system does not tell yet how a connection attempt ended. */
static atomic_bool attempt_held;
/* Time that passes after a wait for such an attempt. The attempt ends in it. */
static uint32_t stall_ms;
/* The next descriptor cannot be made because of this error. */
static atomic_int socket_error;
/* A thread that waits for a socket goes on only once this is cleared, although
 * its wait has ended. */
static atomic_bool wait_end_held;
static atomic_bool wait_ended;
static atomic_uint connect_calls;
static atomic_int poll_error;
/* lwIP hands the end of the data to one receive only, also to one that just
 * looks: the socket is not readable afterwards, and a receive fails. */
static atomic_bool end_once;
static atomic_bool end_used;
/* The next call that sends to a connection, receives, accepts or binds reports
 * this error. */
static atomic_int call_error;
/* A socket that another thread checks before connect returns; the refusal is
 * pending then. */
static jb_socket_t *_Atomic probed_socket;
static jb_thread_t probe;
static atomic_bool probe_ended;
static hal_status_t probe_status;

static void check_probed_socket(void *context) {
  jb_socket_t *socket = (jb_socket_t *)context;
  (void)jb_tcp_can_send(socket);
  probe_status = jb_tcp_connect_poll(socket);
  probe_ended = true;
}

/* The error of the next change of SO_BROADCAST. */
static atomic_int option_error;
/* The loss of a connection in the moment before the connection also counts as
 * readable: a wait sees only an error, and the first call that asks gets it.
 * Another thread looks at the connection right after that call. */
static atomic_int held_loss;
static jb_socket_t *lost_socket;
/* A read or an accept finds nothing although the wait before it has ended. */
static atomic_bool nothing_left;
/* What the last bind received. */
static struct sockaddr_storage bound_address;
static socklen_t bound_length;

static bool takes_call_error(void) {
  const int error = nothing_left ? EAGAIN : atomic_exchange(&call_error, 0);
  if (error != 0)
    errno = error;
  return error != 0;
}

int __real_poll(struct pollfd *entries, nfds_t count, int timeout);
int __wrap_poll(struct pollfd *entries, nfds_t count, int timeout);
int __wrap_poll(struct pollfd *entries, nfds_t count, int timeout) {
  const bool writes = (entries[0].events & POLLOUT) != 0;
  if (poll_error != 0) {
    errno = atomic_exchange(&poll_error, 0);
    return -1;
  }
  if (held_loss != 0 && !writes) {
    entries[0].revents = POLLERR;
    return 1;
  }
  if (writes ? attempt_held : end_used) {
    jb_sleep_ms((uint32_t)timeout);
    if (stall_ms != 0u) {
      clock_offset += stall_ms;
      attempt_held = false;
    }
    return 0;
  }
  const int ready = __real_poll(entries, count, timeout);
  if (ready > 0 && timeout > 0 && wait_end_held) {
    wait_ended = true;
    const uint64_t started = jb_monotonic_ms();
    while (wait_end_held && jb_monotonic_ms() - started < FIXTURE_REFUSAL_MS)
      jb_sleep_ms(1u);
  }
  if (pending_error == 0 || !writes)
    return ready;
  entries[0].revents |= POLLERR;
  return 1;
}

int __real_getsockopt(int descriptor, int level, int name, void *value, socklen_t *length);
int __wrap_getsockopt(int descriptor, int level, int name, void *value, socklen_t *length);
int __wrap_getsockopt(int descriptor, int level, int name, void *value, socklen_t *length) {
  const int loss = atomic_exchange(&held_loss, 0);
  if (loss != 0)
    (void)jb_tcp_is_connected(lost_socket);
  const int pending = loss != 0 ? loss : atomic_exchange(&pending_error, 0);
  if (pending == 0)
    return __real_getsockopt(descriptor, level, name, value, length);
  memcpy(value, &pending, sizeof(pending));
  return 0;
}

ssize_t __real_send(int descriptor, const void *data, size_t length, int flags);
ssize_t __wrap_send(int descriptor, const void *data, size_t length, int flags);
ssize_t __wrap_send(int descriptor, const void *data, size_t length, int flags) {
  return takes_call_error() ? -1 : __real_send(descriptor, data, length, flags);
}

ssize_t __real_recv(int descriptor, void *buffer, size_t length, int flags);
ssize_t __wrap_recv(int descriptor, void *buffer, size_t length, int flags);
ssize_t __wrap_recv(int descriptor, void *buffer, size_t length, int flags) {
  if (takes_call_error())
    return -1;
  const int loss = atomic_exchange(&held_loss, 0);
  if (loss != 0) {
    errno = loss;
    return -1;
  }
  if (end_used) {
    errno = ENOTCONN;
    return -1;
  }
  const ssize_t received = __real_recv(descriptor, buffer, length, flags);
  end_used = end_once && received == 0;
  return received;
}

ssize_t __real_recvfrom(int descriptor, void *buffer, size_t length, int flags,
                        struct sockaddr *address, socklen_t *address_length);
ssize_t __wrap_recvfrom(int descriptor, void *buffer, size_t length, int flags,
                        struct sockaddr *address, socklen_t *address_length);
ssize_t __wrap_recvfrom(int descriptor, void *buffer, size_t length, int flags,
                        struct sockaddr *address, socklen_t *address_length) {
  return takes_call_error()
             ? -1
             : __real_recvfrom(descriptor, buffer, length, flags, address, address_length);
}

int __real_accept4(int descriptor, struct sockaddr *address, socklen_t *length, int flags);
int __wrap_accept4(int descriptor, struct sockaddr *address, socklen_t *length, int flags);
int __wrap_accept4(int descriptor, struct sockaddr *address, socklen_t *length, int flags) {
  return takes_call_error() ? -1 : __real_accept4(descriptor, address, length, flags);
}

int __real_bind(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_bind(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_bind(int descriptor, const struct sockaddr *address, socklen_t length) {
  bound_length = length;
  memcpy(&bound_address, address, length);
  return takes_call_error() ? -1 : __real_bind(descriptor, address, length);
}

int __real_setsockopt(int descriptor, int level, int name, const void *value, socklen_t length);
int __wrap_setsockopt(int descriptor, int level, int name, const void *value, socklen_t length);
int __wrap_setsockopt(int descriptor, int level, int name, const void *value, socklen_t length) {
  const int error = name == SO_BROADCAST ? atomic_exchange(&option_error, 0) : 0;
  if (error == 0)
    return __real_setsockopt(descriptor, level, name, value, length);
  errno = error;
  return -1;
}

int __real_socket(int family, int type, int protocol);
int __wrap_socket(int family, int type, int protocol);
int __wrap_socket(int family, int type, int protocol) {
  const int error = atomic_exchange(&socket_error, 0);
  if (error == 0)
    return __real_socket(family, type, protocol);
  errno = error;
  return -1;
}

int __real_connect(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_connect(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_connect(int descriptor, const struct sockaddr *address, socklen_t length) {
  ++connect_calls;
  const int result = __real_connect(descriptor, address, length);
  const int error = errno;
  if (clock_stands) {
    struct pollfd entry = {descriptor, POLLOUT, 0};
    (void)__real_poll(&entry, 1, FIXTURE_WAIT_MS);
  }
  jb_socket_t *probed = atomic_exchange(&probed_socket, NULL);
  if (probed != NULL) {
    pending_error = ECONNREFUSED;
    probe_ended = false;
    (void)jb_thread_start(&probe, check_probed_socket, probed);
    /* The check may have to wait until the state of the attempt is known. */
    const uint64_t started = jb_monotonic_ms();
    while (!probe_ended && jb_monotonic_ms() - started < 100u)
      jb_sleep_ms(1u);
  }
  errno = error;
  return result;
}

/* Names that the wrapped lookup answers itself. */
static struct sockaddr_storage answer_addresses[5];
static struct addrinfo answer_nodes[COUNTOF(answer_addresses)];
static struct addrinfo answer_hints;

/* 192.0.2.1, an address without support, 192.0.2.1 again, 192.0.2.2 and
 * fe80::1 with a scope. */
static struct addrinfo *repeated_addresses(void) {
  static const uint32_t addresses[] = {0xC0000201u, 0u, 0xC0000201u, 0xC0000202u};
  memset(answer_addresses, 0, sizeof(answer_addresses));
  memset(answer_nodes, 0, sizeof(answer_nodes));
  for (size_t i = 0u; i < COUNTOF(addresses); ++i) {
    struct sockaddr_in *ipv4 = (struct sockaddr_in *)&answer_addresses[i];
    ipv4->sin_family = addresses[i] != 0u ? AF_INET : AF_UNIX;
    ipv4->sin_port = htons(80);
    ipv4->sin_addr.s_addr = htonl(addresses[i]);
    answer_nodes[i].ai_addrlen = sizeof(*ipv4);
    answer_nodes[i].ai_next = &answer_nodes[i + 1u];
  }
  struct sockaddr_in6 *ipv6 = (struct sockaddr_in6 *)&answer_addresses[COUNTOF(addresses)];
  ipv6->sin6_family = AF_INET6;
  ipv6->sin6_port = htons(80);
  ipv6->sin6_scope_id = 3u;
  ipv6->sin6_addr.s6_addr[0] = 0xfeu;
  ipv6->sin6_addr.s6_addr[1] = 0x80u;
  ipv6->sin6_addr.s6_addr[15] = 1u;
  answer_nodes[COUNTOF(addresses)].ai_addrlen = sizeof(*ipv6);
  for (size_t i = 0u; i < COUNTOF(answer_nodes); ++i)
    answer_nodes[i].ai_addr = (struct sockaddr *)&answer_addresses[i];
  return answer_nodes;
}

int __real_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result);
int __wrap_getaddrinfo(const char *node, const char *service, const struct addrinfo *hints,
                       struct addrinfo **result) {
  int code;
  if (sscanf(node, "error%d.invalid", &code) == 1)
    return code;
  if (strcmp(node, "repeated.invalid") != 0)
    return __real_getaddrinfo(node, service, hints, result);
  answer_hints = *hints;
  *result = repeated_addresses();
  return 0;
}

void __real_freeaddrinfo(struct addrinfo *result);
void __wrap_freeaddrinfo(struct addrinfo *result);
void __wrap_freeaddrinfo(struct addrinfo *result) {
  if (result != answer_nodes)
    __real_freeaddrinfo(result);
}

static void test_resolver_gives_every_address_once(void) {
  static const jb_net_endpoint_t expected[] = {
      {JB_NET_AF_INET, {192u, 0u, 2u, 1u}, JB_NET_IPV4_BYTES, 0u, 0u},
      {JB_NET_AF_INET, {192u, 0u, 2u, 2u}, JB_NET_IPV4_BYTES, 0u, 0u},
      {JB_NET_AF_INET6,
       {0xfeu, 0x80u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 1u},
       JB_NET_IPV6_BYTES,
       0u,
       3u}};
  jb_net_endpoint_t results[COUNTOF(expected)];
  memset(results, 0xa5, sizeof(results));
  size_t count;
  TEST_ASSERT_EQUAL(HAL_EOVERFLOW,
                    jb_net_resolve(&fixture_pool, "repeated.invalid", JB_NET_AF_UNSPEC, results,
                                   COUNTOF(results) - 1u, &count));
  TEST_ASSERT_EQUAL(COUNTOF(expected), count);
  TEST_ASSERT_EQUAL(0xa5u, results[0].addr[0]);
  TEST_ASSERT_EQUAL(HAL_OK, jb_net_resolve(&fixture_pool, "repeated.invalid", JB_NET_AF_UNSPEC,
                                           results, COUNTOF(results), &count));
  TEST_ASSERT_EQUAL(COUNTOF(expected), count);
  for (size_t i = 0u; i < COUNTOF(expected); ++i) {
    TEST_ASSERT_TRUE(jb_net_same_address(&expected[i], &results[i]));
    TEST_ASSERT_EQUAL(0u, results[i].port);
    TEST_ASSERT_EQUAL(expected[i].scope_id, results[i].scope_id);
  }
}

/* The system would list each address once for every socket type. */
static void test_resolver_asks_for_the_family(void) {
  static const struct {
    jb_net_family_t family;
    int native;
  } cases[] = {
      {JB_NET_AF_UNSPEC, AF_UNSPEC}, {JB_NET_AF_INET, AF_INET}, {JB_NET_AF_INET6, AF_INET6}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    size_t count;
    TEST_ASSERT_EQUAL(HAL_EOVERFLOW, jb_net_resolve(&fixture_pool, "repeated.invalid",
                                                    cases[i].family, NULL, 0u, &count));
    TEST_ASSERT_EQUAL(cases[i].native, answer_hints.ai_family);
    TEST_ASSERT_EQUAL(SOCK_STREAM, answer_hints.ai_socktype);
  }
}

static void test_resolver_statuses(void) {
  static const struct {
    int code;
    hal_status_t status;
  } cases[] = {{EAI_AGAIN, HAL_EAGAIN},        {EAI_MEMORY, HAL_ENOMEM},
               {EAI_NONAME, HAL_ENOENT},       {EAI_NODATA, HAL_ENOENT},
               {EAI_FAMILY, HAL_EUNSUPPORTED}, {EAI_FAIL, HAL_EIO},
               {EAI_ADDRFAMILY, HAL_ENOENT}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    char name[32];
    (void)snprintf(name, sizeof(name), "error%d.invalid", cases[i].code);
    jb_net_endpoint_t result;
    size_t count = 1u;
    TEST_ASSERT_EQUAL(cases[i].status,
                      jb_net_resolve(&fixture_pool, name, JB_NET_AF_UNSPEC, &result, 1u, &count));
    TEST_ASSERT_EQUAL(0u, count);
  }
}

/* The system reports a loss once, and only the read that gets it may tell. */
static void test_tcp_loss_met_by_a_wait_is_kept(void) {
  connection_t pair = connected_pair();
  jb_tcp_close(pair.server);
  wait_until_readable(pair.client);
  lost_socket = pair.client;
  held_loss = ECONNRESET;
  expect_end(pair.client, HAL_EIO);
  TEST_ASSERT_EQUAL(0, held_loss);
  expect_end(pair.client, HAL_EIO);
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}

static void test_refused_broadcast_option(void) {
  uint16_t port;
  jb_socket_t *socket = open_udp(&port);
  option_error = ENOMEM;
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_udp_set_broadcast(socket, true));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_set_broadcast(socket, true));
  jb_udp_close(socket);
}

/* The address as the system gets it, also where IPv6 is switched off. */
static void test_ipv6_address_of_the_system(void) {
  jb_net_endpoint_t local = {JB_NET_AF_INET6, {0xfeu, 0x80u}, JB_NET_IPV6_BYTES, 4660u, 7u};
  local.addr[15] = 9u;
  struct sockaddr_in6 expected;
  memset(&expected, 0, sizeof(expected));
  expected.sin6_family = AF_INET6;
  expected.sin6_port = htons(4660);
  expected.sin6_scope_id = 7u;
  memcpy(&expected.sin6_addr, local.addr, sizeof(expected.sin6_addr));
  jb_socket_t *socket;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &socket));
  call_error = EADDRINUSE;
  const hal_status_t status = jb_udp_bind(socket, &local);
  jb_udp_close(socket);
  if (call_error != 0) {
    call_error = 0;
    TEST_IGNORE_MESSAGE("no IPv6 sockets");
  }
  TEST_ASSERT_EQUAL(HAL_EBUSY, status);
  TEST_ASSERT_EQUAL(sizeof(expected), bound_length);
  TEST_ASSERT_EQUAL_MEMORY(&expected, &bound_address, sizeof(expected));
}

/* Another thread may take what a wait has found, and a client may leave the
 * queue of a listener. A call that can wait goes on for the rest of its time. */
static void test_nothing_left_after_a_wait(void) {
  static const struct {
    int error;
    uint32_t timeout_ms;
    hal_status_t status;
  } cases[] = {{EAGAIN, 0u, HAL_EAGAIN},
               {ENOMEM, FIXTURE_WAIT_MS, HAL_ENOMEM},
               {ENOMEM, 0u, HAL_ENOMEM},
               {EAGAIN, FIXTURE_WAIT_MS, HAL_OK},
               {EAGAIN, JB_NET_TIMEOUT_FOREVER, HAL_OK}};
  char byte;
  size_t received;
  uint16_t udp_port;
  jb_socket_t *accepted;
  jb_socket_t *udp = open_udp(&udp_port);
  const jb_net_endpoint_t self = loopback(udp_port);
  const connection_t pair = connected_pair();
  jb_socket_t *others[] = {connect_client(pair.port), connect_client(pair.port)};
  send_text(pair.server, "tt");
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(udp, "u", 1u, &self, &received));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(udp, "u", 1u, &self, &received));

  nothing_left = true;
  const uint64_t started = jb_monotonic_ms();
  const hal_status_t late[] = {jb_tcp_receive(pair.client, &byte, 1u, 70u, &received),
                               jb_udp_receive(udp, &byte, 1u, NULL, 70u, &received),
                               jb_tcp_listener_accept(pair.listener, NULL, 70u, &accepted)};
  const uint64_t waited = jb_monotonic_ms() - started;
  nothing_left = false;
  for (size_t i = 0u; i < COUNTOF(late); ++i)
    TEST_ASSERT_EQUAL(HAL_ETIMEOUT, late[i]);
  TEST_ASSERT_TRUE(waited >= 200u);
  TEST_ASSERT_TRUE(waited < 1500u);

  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    call_error = cases[i].error;
    TEST_ASSERT_EQUAL(cases[i].status,
                      jb_tcp_receive(pair.client, &byte, 1u, cases[i].timeout_ms, &received));
    call_error = cases[i].error;
    TEST_ASSERT_EQUAL(cases[i].status,
                      jb_udp_receive(udp, &byte, 1u, NULL, cases[i].timeout_ms, &received));
    call_error = cases[i].error;
    TEST_ASSERT_EQUAL(cases[i].status,
                      jb_tcp_listener_accept(pair.listener, NULL, cases[i].timeout_ms, &accepted));
    TEST_ASSERT_EQUAL(cases[i].status == HAL_OK, accepted != NULL);
    jb_tcp_close(accepted);
  }

  /* An error behind the end of the pool is only the consequence. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_send(udp, "u", 1u, &self, &received));
  call_error = ENOMEM;
  unlocks_before_the_end = 2u;
  TEST_ASSERT_EQUAL(HAL_ECANCELED,
                    jb_udp_receive(udp, &byte, 1u, NULL, FIXTURE_WAIT_MS, &received));
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    jb_tcp_close(others[i]);
  jb_udp_close(udp);
  close_pair(&pair);
}

static void test_bind_without_rights(void) {
  jb_socket_t *udp;
  jb_socket_t *listener;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_open(&fixture_pool, &listener));
  const jb_net_endpoint_t local = loopback(0u);
  call_error = EACCES;
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_udp_bind(udp, &local));
  call_error = EACCES;
  TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_listener_bind(listener, &local));
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_bind(udp, &local));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_listener_bind(listener, &local));
  jb_udp_close(udp);
  jb_tcp_listener_close(listener);
}

/* The reason of a failed attempt, also a timeout of the system itself, stays
 * with the socket. */
static void test_reasons_of_a_failed_attempt(void) {
  static const struct {
    int code;
    hal_status_t status;
  } cases[] = {{ECONNREFUSED, HAL_EIO},
               {EHOSTUNREACH, HAL_EIO},
               {ETIMEDOUT, HAL_ETIMEOUT},
               {ENOBUFS, HAL_ENOMEM},
               {EADDRINUSE, HAL_EBUSY},
               {EACCES, HAL_EIO},
               {EPERM, HAL_EIO},
               {EPIPE, HAL_EIO},
               {EINPROGRESS, HAL_EIO},
               {EINVAL, HAL_EINVAL},
               {EAFNOSUPPORT, HAL_EUNSUPPORTED}};
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    jb_socket_t *client = open_client();
    const hal_status_t started = jb_tcp_connect_start(client, &remote);
    pending_error = cases[i].code;
    const hal_status_t first = jb_tcp_connect_poll(client);
    const hal_status_t second = jb_tcp_connect_poll(client);
    const bool sendable = jb_tcp_can_send(client);
    pending_error = 0;
    TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
    TEST_ASSERT_EQUAL(cases[i].status, first);
    TEST_ASSERT_EQUAL(cases[i].status, second);
    TEST_ASSERT_FALSE(sendable);
    jb_tcp_close(client);
    jb_tcp_close(accept_client(listener));
  }
  jb_tcp_listener_close(listener);
}

/* A signal or a short lack of memory in a check does not end the attempt. */
static void test_interrupted_checks_go_on(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  attempt_held = true;
  const hal_status_t started = jb_tcp_connect_start(client, &remote);
  static const int errors[] = {EINTR, EAGAIN};
  hal_status_t checked[COUNTOF(errors)];
  for (size_t i = 0u; i < COUNTOF(errors); ++i) {
    poll_error = errors[i];
    checked[i] = jb_tcp_connect_poll(client);
  }
  attempt_held = false;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
  for (size_t i = 0u; i < COUNTOF(errors); ++i)
    TEST_ASSERT_EQUAL(HAL_EAGAIN, checked[i]);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_socket_t *server = accept_client(listener);
  send_text(server, "a");
  wait_until_readable(client);
  poll_error = EINTR;
  expect_text(client, "a");
  char byte;
  size_t received;
  send_text(server, "b");
  wait_until_readable(client);
  call_error = EINTR;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, jb_tcp_receive(client, &byte, 1u, 0u, &received));
  expect_text(client, "b");
  jb_tcp_close(server);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* A failure of the wait itself is reported, but the connection stays. */
static void test_failed_wait_is_reported(void) {
  connection_t pair = connected_pair();
  char byte;
  size_t received;
  poll_error = ENOMEM;
  TEST_ASSERT_EQUAL(HAL_ENOMEM, jb_tcp_receive(pair.client, &byte, 1u, FIXTURE_WAIT_MS, &received));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
  send_text(pair.server, "a");
  expect_text(pair.client, "a");
  close_pair(&pair);

  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  attempt_held = true;
  const hal_status_t started = jb_tcp_connect_start(client, &remote);
  poll_error = ENOMEM;
  const hal_status_t checked = jb_tcp_connect_poll(client);
  attempt_held = false;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
  TEST_ASSERT_EQUAL(HAL_ENOMEM, checked);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* Another thread can check the socket while the connection starts. It sees the
 * attempt and must not use up the refusal before that state is stored. */
static void test_tcp_check_during_connect_keeps_the_refusal(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  probed_socket = client;
  const hal_status_t started = jb_tcp_connect_start(client, &remote);
  jb_thread_join(&probe);
  const hal_status_t first = jb_tcp_connect_poll(client);
  const hal_status_t second = jb_tcp_connect_poll(client);
  pending_error = 0;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
  TEST_ASSERT_EQUAL(HAL_EIO, probe_status);
  TEST_ASSERT_EQUAL(HAL_EIO, first);
  TEST_ASSERT_EQUAL(HAL_EIO, second);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* A second connect during an attempt reports that attempt instead of starting
 * another one. */
static void test_tcp_connect_during_an_attempt_reports_it(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  const hal_status_t started = jb_tcp_connect_start(client, &remote);
  const unsigned calls = connect_calls;
  pending_error = ETIMEDOUT;
  const hal_status_t repeated = jb_tcp_connect_start(client, &remote);
  const hal_status_t polled = jb_tcp_connect_poll(client);
  pending_error = 0;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, repeated);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, polled);
  TEST_ASSERT_EQUAL(calls, connect_calls);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* The wait for a connection can end before the attempt does. The socket still
 * belongs to that attempt, so its result must not pass for a connection to
 * another address, port or family. */
static void test_tcp_connect_elsewhere_during_an_attempt_is_refused(void) {
  uint16_t port;
  uint16_t other_port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *other_listener = open_listener(&other_port);
  const jb_net_endpoint_t remote = loopback(port);
  const jb_net_endpoint_t others[] = {loopback(other_port), loopback_v6(port)};
  hal_status_t refused[2][COUNTOF(others)];
  jb_socket_t *client = open_client();
  attempt_held = true;
  const hal_status_t started = jb_tcp_connect(client, &remote, 30u);
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    refused[0][i] = jb_tcp_connect(client, &others[i], 30u);
  const hal_status_t pending = jb_tcp_connect_poll(client);
  const hal_status_t not_waiting = jb_tcp_connect(client, &remote, 0u);
  size_t count;
  const hal_status_t sent = jb_tcp_send(client, "x", 1u, &count);
  char byte;
  const hal_status_t received = jb_tcp_receive(client, &byte, 1u, FIXTURE_WAIT_MS, &count);
  attempt_held = false;
  /* The attempt has succeeded meanwhile, and nobody has asked for that yet. */
  for (size_t i = 0u; i < COUNTOF(others); ++i)
    refused[1][i] = jb_tcp_connect(client, &others[i], 30u);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, started);
  TEST_ASSERT_EQUAL(HAL_EAGAIN, pending);
  TEST_ASSERT_EQUAL(HAL_EAGAIN, not_waiting);
  TEST_ASSERT_EQUAL(HAL_EAGAIN, sent);
  TEST_ASSERT_EQUAL(HAL_EAGAIN, received);
  for (size_t i = 0u; i < COUNTOF(others); ++i) {
    TEST_ASSERT_EQUAL(HAL_ESTATE, refused[0][i]);
    TEST_ASSERT_EQUAL(HAL_ESTATE, refused[1][i]);
  }
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  send_text(client, "A");
  jb_socket_t *server = accept_client(listener);
  expect_text(server, "A");
  jb_socket_t *stray;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_tcp_listener_accept(other_listener, NULL, 20u, &stray));
  jb_tcp_close(server);
  jb_tcp_close(client);
  jb_tcp_listener_close(other_listener);
  jb_tcp_listener_close(listener);
}

/* A failed attempt leaves the socket free for the next address of either
 * family, also when nobody has read the failure. */
static void test_tcp_connect_elsewhere_after_a_failed_attempt(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  const uint16_t unused_port = closed_port();
  const struct {
    bool read_failure;
    jb_net_endpoint_t closed;
  } cases[] = {{true, loopback(unused_port)},
               {false, loopback(unused_port)},
               {true, loopback_v6(unused_port)}};
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    jb_socket_t *client = open_client();
    attempt_held = true;
    const hal_status_t started = jb_tcp_connect_start(client, &cases[i].closed);
    attempt_held = false;
    /* Without IPv6 in the system the attempt fails at once. */
    TEST_ASSERT_NOT_EQUAL(HAL_OK, started);
    if (cases[i].read_failure)
      TEST_ASSERT_NOT_EQUAL(HAL_OK, jb_tcp_connect_poll(client));
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
    jb_tcp_close(accept_client(listener));
    jb_tcp_close(client);
  }
  jb_tcp_listener_close(listener);
}

/* Windows and lwIP do not wake a waiting receive, and the next one fails. */
static void test_tcp_shutdown_without_a_wakeup(void) {
  const connection_t pair = connected_pair();
  size_t received;
  end_used = true;
  const hal_status_t status = shutdown_during_a_receive(pair.client, &received);
  const bool readable = jb_tcp_can_receive(pair.client);
  end_used = false;
  TEST_ASSERT_EQUAL(HAL_OK, status);
  TEST_ASSERT_EQUAL(0u, received);
  TEST_ASSERT_TRUE(readable);
  close_pair(&pair);
}

static void test_shutdown_of_the_pool_without_a_wakeup(void) {
  uint16_t port;
  jb_socket_t *udp = open_udp(&port);
  waiting_call_t call;
  end_used = true;
  start_call(&call, receive_datagram, udp, FIXTURE_WAIT_MS);
  jb_sleep_ms(20u);
  jb_socket_pool_shutdown(&fixture_pool);
  jb_thread_join(&call.thread);
  end_used = false;
  TEST_ASSERT_EQUAL(HAL_ECANCELED, call.status);
  jb_udp_close(udp);
}

static bool wait_until_held(void) {
  const uint64_t started = jb_monotonic_ms();
  while (!wait_ended && time_left(started))
    jb_sleep_ms(1u);
  return atomic_exchange(&wait_ended, false);
}

static void connect_and_send(void *context) {
  waiting_call_t *call = (waiting_call_t *)context;
  const hal_status_t status = jb_tcp_connect(call->socket, &call->remote, call->timeout_ms);
  call->received = 0u;
  if (status == HAL_OK)
    (void)jb_tcp_send(call->socket, "A", 1u, &call->received);
  set_result(call, status);
}

/* A thread waits for its connection. Until it has read how that ended, another
 * thread cannot start the next attempt and leave it with the wrong result. */
static void test_tcp_waiting_connect_gets_its_own_result(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  waiting_call_t call;
  call.remote = loopback(closed_port());
  wait_end_held = true;
  start_call(&call, connect_and_send, client, FIXTURE_WAIT_MS);
  const bool held = wait_until_held();
  hal_status_t elsewhere[2];
  hal_status_t repeated[2];
  for (size_t i = 0u; i < COUNTOF(elsewhere); ++i) {
    elsewhere[i] = jb_tcp_connect_start(client, &remote);
    repeated[i] = jb_tcp_connect_start(client, &call.remote);
  }
  wait_end_held = false;
  jb_thread_join(&call.thread);
  TEST_ASSERT_TRUE(held);
  TEST_ASSERT_EQUAL(HAL_EIO, call.status);
  TEST_ASSERT_EQUAL(0u, call.received);
  for (size_t i = 0u; i < COUNTOF(elsewhere); ++i) {
    TEST_ASSERT_EQUAL(HAL_ESTATE, elsewhere[i]);
    TEST_ASSERT_EQUAL(HAL_EIO, repeated[i]);
  }
  /* Nobody waits any more, so the socket is free for the next address. */
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_tcp_close(accept_client(listener));
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* The same for a thread that waits for data: it reads the end of its own
 * connection, never the bytes of the next one. With once a connect that looks
 * at the connection meanwhile uses up the only report of the end. */
static void check_waiting_receive(bool once) {
  connection_t pair = connected_pair();
  uint16_t other_port;
  jb_socket_t *other_listener = open_listener(&other_port);
  const jb_net_endpoint_t other = loopback(other_port);
  waiting_call_t call;
  end_once = once;
  wait_end_held = true;
  start_call(&call, receive_byte, pair.client, FIXTURE_WAIT_MS);
  jb_tcp_close(pair.server);
  const bool held = wait_until_held();
  const hal_status_t elsewhere = jb_tcp_connect_start(pair.client, &other);
  wait_end_held = false;
  jb_thread_join(&call.thread);
  const uint64_t started = jb_monotonic_ms();
  const bool readable = jb_tcp_can_receive(pair.client);
  char byte;
  size_t later = 1u;
  const hal_status_t repeated = jb_tcp_receive(pair.client, &byte, 1u, FIXTURE_WAIT_MS, &later);
  const uint64_t repeated_ms = jb_monotonic_ms() - started;
  const bool connected = jb_tcp_is_connected(pair.client);
  end_once = false;
  end_used = false;
  TEST_ASSERT_TRUE(held);
  TEST_ASSERT_EQUAL(HAL_ESTATE, elsewhere);
  TEST_ASSERT_EQUAL(HAL_OK, call.status);
  TEST_ASSERT_EQUAL(0u, call.received);
  TEST_ASSERT_TRUE(readable);
  TEST_ASSERT_EQUAL(HAL_OK, repeated);
  TEST_ASSERT_EQUAL(0u, later);
  TEST_ASSERT_TRUE(repeated_ms < FIXTURE_WAIT_MS);
  TEST_ASSERT_FALSE(connected);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(pair.client, &other, FIXTURE_WAIT_MS));
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(other_listener);
  jb_tcp_listener_close(pair.listener);
}

static void test_tcp_waiting_receive_stays_with_its_connection(void) {
  check_waiting_receive(false);
  check_waiting_receive(true);
}

/* A readiness check that meets the report of a broken connection keeps it for
 * the receiver, whatever its reason is. */
static void test_tcp_loss_met_by_a_check_reaches_the_receiver(void) {
  static const int errors[] = {ECONNRESET, ETIMEDOUT};
  for (size_t i = 0u; i < COUNTOF(errors); ++i) {
    connection_t pair = connected_pair();
    send_text(pair.server, "ab");
    jb_tcp_close(pair.server);
    wait_until_readable(pair.client);
    pending_error = errors[i];
    const bool sendable = jb_tcp_can_send(pair.client);
    pending_error = 0;
    TEST_ASSERT_FALSE(sendable);
    TEST_ASSERT_TRUE(jb_tcp_is_connected(pair.client));
    expect_text(pair.client, "ab");
    TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));
    expect_end(pair.client, HAL_EIO);
    expect_end(pair.client, HAL_EIO);
    jb_tcp_close(pair.client);
    jb_tcp_listener_close(pair.listener);
  }
}

/* The peer has ended its side well, and the check only learns that it takes no
 * more bytes. */
static void test_tcp_end_of_sending_keeps_the_clean_end(void) {
  connection_t pair = connected_pair();
  jb_tcp_close(pair.server);
  wait_until_readable(pair.client);
  pending_error = EPIPE;
  const bool sendable = jb_tcp_can_send(pair.client);
  pending_error = 0;
  TEST_ASSERT_FALSE(sendable);
  expect_end(pair.client, HAL_OK);
  jb_tcp_close(pair.client);
  jb_tcp_listener_close(pair.listener);
}

/* The system gives a silent connection up with its own timeout. That is a lost
 * connection and not the end of one wait. */
static void test_tcp_timeout_of_the_system_is_a_loss(void) {
  enum { RECEIVE, CHECK, SEND, CALLS };
  for (int first = RECEIVE; first < CALLS; ++first) {
    connection_t pair = connected_pair();
    jb_tcp_close(pair.server);
    wait_until_readable(pair.client);
    call_error = ETIMEDOUT;
    size_t sent;
    if (first == CHECK)
      TEST_ASSERT_FALSE(jb_tcp_is_connected(pair.client));
    else if (first == SEND)
      TEST_ASSERT_EQUAL(HAL_EIO, jb_tcp_send(pair.client, "x", 1u, &sent));
    expect_end(pair.client, HAL_EIO);
    expect_end(pair.client, HAL_EIO);
    jb_tcp_close(pair.client);
    jb_tcp_listener_close(pair.listener);
  }
}

/* The limit covers the whole call, from before the ready hook to the last look
 * at the attempt. A connection that comes later is not the result of this call,
 * but the next one gets it. */
static void test_tcp_connect_does_not_accept_a_late_connection(void) {
  static const struct {
    uint32_t ready_ms;
    uint32_t stall_ms;
    uint32_t timeout_ms;
    hal_status_t status;
  } cases[] = {{30u, 0u, 30u, HAL_OK},         {31u, 0u, 30u, HAL_ETIMEOUT},
               {0u, 30u, 30u, HAL_OK},         {0u, 31u, 30u, HAL_ETIMEOUT},
               {0u, 1000u, 30u, HAL_ETIMEOUT}, {20u, 20u, 30u, HAL_ETIMEOUT},
               {1000u, 1000u, 0u, HAL_OK},     {1000u, 1000u, JB_NET_TIMEOUT_FOREVER, HAL_OK}};
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    jb_socket_t *client = open_client();
    /* The clock may wrap during the call. */
    clock_offset = UINT32_MAX - 10u;
    clock_stands = true;
    ready_ms = cases[i].ready_ms;
    stall_ms = cases[i].stall_ms;
    attempt_held = stall_ms != 0u;
    const hal_status_t status = jb_tcp_connect(client, &remote, cases[i].timeout_ms);
    attempt_held = false;
    stall_ms = 0u;
    ready_ms = 0u;
    clock_stands = false;
    TEST_ASSERT_EQUAL(cases[i].status, status);
    TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, 1u));
    jb_socket_t *server = accept_client(listener);
    send_text(client, "late");
    expect_text(server, "late");
    jb_tcp_close(server);
    jb_tcp_close(client);
  }

  /* A refusal is the end of the attempt, so a late one is no less true. */
  jb_socket_t *client = open_client();
  attempt_held = true;
  stall_ms = 1000u;
  pending_error = ECONNREFUSED;
  const hal_status_t refused = jb_tcp_connect(client, &remote, 30u);
  attempt_held = false;
  stall_ms = 0u;
  pending_error = 0;
  TEST_ASSERT_EQUAL(HAL_EIO, refused);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* A descriptor that cannot be made now is no attempt that runs. */
static void test_tcp_connect_without_a_descriptor(void) {
  static const struct {
    int code;
    hal_status_t status;
  } cases[] = {{EINTR, HAL_EIO}, {EAGAIN, HAL_EIO}, {EMFILE, HAL_ENOMEM}};
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  const jb_net_endpoint_t remote = loopback(port);
  jb_socket_t *client = open_client();
  jb_socket_t *udp;
  TEST_ASSERT_EQUAL(HAL_OK, jb_udp_open(&fixture_pool, &udp));
  for (size_t i = 0u; i < COUNTOF(cases); ++i) {
    socket_error = cases[i].code;
    TEST_ASSERT_EQUAL(cases[i].status, jb_tcp_connect(client, &remote, 30u));
    socket_error = cases[i].code;
    TEST_ASSERT_EQUAL(cases[i].status, jb_tcp_connect_start(client, &remote));
    socket_error = cases[i].code;
    TEST_ASSERT_EQUAL(cases[i].status, jb_udp_bind(udp, &remote));
  }
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  jb_udp_close(udp);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

/* A wait that ends with its own limit leaves the socket free for another
 * address once the connection has ended. */
static void test_tcp_calls_that_time_out_do_not_hold_the_socket(void) {
  uint16_t port;
  uint16_t other_port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *other_listener = open_listener(&other_port);
  const jb_net_endpoint_t remote = loopback(port);
  const jb_net_endpoint_t other = loopback(other_port);
  jb_socket_t *client = open_client();
  attempt_held = true;
  const hal_status_t started = jb_tcp_connect(client, &remote, 30u);
  const bool connected = jb_tcp_is_connected(client);
  attempt_held = false;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, started);
  TEST_ASSERT_FALSE(connected);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &remote, FIXTURE_WAIT_MS));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(client));
  char byte;
  size_t received;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_tcp_receive(client, &byte, 1u, 10u, &received));
  jb_tcp_close(accept_client(listener));
  expect_end(client, HAL_OK);
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &other, FIXTURE_WAIT_MS));
  jb_tcp_close(client);
  jb_tcp_listener_close(other_listener);
  jb_tcp_listener_close(listener);
}

/* lwIP goes on with an attempt that shutdown should end, so the socket gives
 * it up itself, also for a call that waits. */
static void test_tcp_shutdown_ends_an_attempt(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client = open_client();
  waiting_call_t call;
  call.remote = loopback(port);
  attempt_held = true;
  const hal_status_t started = jb_tcp_connect_start(client, &call.remote);
  start_call(&call, connect_and_send, client, FIXTURE_WAIT_MS);
  jb_sleep_ms(20u);
  jb_tcp_shutdown(client);
  jb_thread_join(&call.thread);
  attempt_held = false;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, started);
  TEST_ASSERT_EQUAL(HAL_ECANCELED, call.status);
  TEST_ASSERT_EQUAL(HAL_ECANCELED, jb_tcp_connect_poll(client));
  TEST_ASSERT_FALSE(jb_tcp_is_connected(client));
  TEST_ASSERT_EQUAL(HAL_OK, jb_tcp_connect(client, &call.remote, FIXTURE_WAIT_MS));
  TEST_ASSERT_TRUE(jb_tcp_is_connected(client));
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}

static void test_shutdown_of_the_pool_ends_a_waiting_connect(void) {
  uint16_t port;
  jb_socket_t *listener = open_listener(&port);
  jb_socket_t *client = open_client();
  waiting_call_t call;
  call.remote = loopback(port);
  attempt_held = true;
  start_call(&call, connect_and_send, client, JB_NET_TIMEOUT_FOREVER);
  jb_sleep_ms(80u);
  const hal_status_t before = result_of(&call);
  jb_socket_pool_shutdown(&fixture_pool);
  jb_thread_join(&call.thread);
  attempt_held = false;
  TEST_ASSERT_EQUAL(HAL_NONE, before);
  TEST_ASSERT_EQUAL(HAL_ECANCELED, call.status);
  jb_tcp_close(client);
  jb_tcp_listener_close(listener);
}
#endif

int main(void) {
  /* Keep every result line when a test crashes the process. */
  (void)setvbuf(stdout, NULL, _IONBF, 0);
  UNITY_BEGIN();
  RUN_TEST(test_pool_checks_its_arguments);
  RUN_TEST(test_calls_without_a_usable_socket);
  RUN_TEST(test_missing_arguments);
  RUN_TEST(test_ready_hook_refuses_new_sockets);
  RUN_TEST(test_network_that_is_not_ready_yet);
  RUN_TEST(test_connect_limit_covers_the_ready_hook);
  RUN_TEST(test_connect_limit_covers_a_repeated_call);
  RUN_TEST(test_pools_are_separate);
  RUN_TEST(test_connection_without_a_free_entry_is_closed);
  RUN_TEST(test_tcp_round_trip);
  RUN_TEST(test_tcp_receive_waits_for_its_timeout);
  RUN_TEST(test_tcp_peer_close_reads_as_the_end);
  RUN_TEST(test_tcp_peer_close_keeps_unread_bytes);
#ifndef _WIN32
  RUN_TEST(test_tcp_peer_reset_keeps_the_answer);
  RUN_TEST(test_tcp_connect_keeps_the_answer_before_a_reset);
#endif
  RUN_TEST(test_tcp_reset_met_by_a_send_reaches_the_receiver);
  RUN_TEST(test_tcp_urgent_data_is_not_a_loss);
  RUN_TEST(test_tcp_close_with_unread_input_delivers_the_answer);
  RUN_TEST(test_tcp_send_does_not_block);
  RUN_TEST(test_tcp_connect_to_a_closed_port_is_refused);
  RUN_TEST(test_tcp_connect_in_steps_keeps_a_refusal);
  RUN_TEST(test_tcp_repeated_connect_keeps_the_connection);
  RUN_TEST(test_tcp_accepted_connection_forgets_the_last_peer);
  RUN_TEST(test_tcp_shutdown_reaches_both_ends);
  RUN_TEST(test_tcp_send_after_a_local_shutdown_keeps_the_clean_end);
  RUN_TEST(test_listener_holds_its_backlog);
  RUN_TEST(test_shutdown_of_the_pool_during_an_accept);
  RUN_TEST(test_shutdown_of_the_pool_before_the_read);
  RUN_TEST(test_tcp_connect_after_the_peer_has_ended_the_connection);
  RUN_TEST(test_tcp_connect_keeps_unread_bytes);
  RUN_TEST(test_tcp_connect_after_a_local_shutdown);
  RUN_TEST(test_listener_port_in_use_and_after_a_restart);
  RUN_TEST(test_system_chooses_the_port);
  RUN_TEST(test_ipv6_connection);
  RUN_TEST(test_address_without_support_is_refused);
  RUN_TEST(test_udp_datagrams);
  RUN_TEST(test_udp_empty_datagram);
  RUN_TEST(test_what_comes_late_stays_for_the_next_call);
  RUN_TEST(test_short_waits_stay_short);
  RUN_TEST(test_udp_broadcast_needs_permission);
  RUN_TEST(test_resolver_names_literals_and_capacity);
  RUN_TEST(test_resolver_checks_its_arguments);
  RUN_TEST(test_same_address);
  RUN_TEST(test_child_processes_do_not_inherit_sockets);
  RUN_TEST(test_tcp_receive_without_a_limit);
  RUN_TEST(test_threads_share_a_waiting_socket);
  RUN_TEST(test_tcp_shutdown_ends_a_waiting_receive);
  RUN_TEST(test_shutdown_of_the_pool_ends_waits);
#ifdef JB_TEST_WRAPS_SOCKET_CALLS
  RUN_TEST(test_resolver_gives_every_address_once);
  RUN_TEST(test_resolver_asks_for_the_family);
  RUN_TEST(test_resolver_statuses);
  RUN_TEST(test_reasons_of_a_failed_attempt);
  RUN_TEST(test_interrupted_checks_go_on);
  RUN_TEST(test_failed_wait_is_reported);
  RUN_TEST(test_tcp_loss_met_by_a_wait_is_kept);
  RUN_TEST(test_tcp_shutdown_without_a_wakeup);
  RUN_TEST(test_shutdown_of_the_pool_without_a_wakeup);
  RUN_TEST(test_refused_broadcast_option);
  RUN_TEST(test_ipv6_address_of_the_system);
  RUN_TEST(test_nothing_left_after_a_wait);
  RUN_TEST(test_bind_without_rights);
  RUN_TEST(test_tcp_check_during_connect_keeps_the_refusal);
  RUN_TEST(test_tcp_connect_during_an_attempt_reports_it);
  RUN_TEST(test_tcp_connect_elsewhere_during_an_attempt_is_refused);
  RUN_TEST(test_tcp_connect_elsewhere_after_a_failed_attempt);
  RUN_TEST(test_tcp_waiting_connect_gets_its_own_result);
  RUN_TEST(test_tcp_waiting_receive_stays_with_its_connection);
  RUN_TEST(test_tcp_loss_met_by_a_check_reaches_the_receiver);
  RUN_TEST(test_tcp_end_of_sending_keeps_the_clean_end);
  RUN_TEST(test_tcp_timeout_of_the_system_is_a_loss);
  RUN_TEST(test_tcp_connect_does_not_accept_a_late_connection);
  RUN_TEST(test_tcp_connect_without_a_descriptor);
  RUN_TEST(test_tcp_calls_that_time_out_do_not_hold_the_socket);
  RUN_TEST(test_tcp_shutdown_ends_an_attempt);
  RUN_TEST(test_shutdown_of_the_pool_ends_a_waiting_connect);
#endif
  return UNITY_END();
}

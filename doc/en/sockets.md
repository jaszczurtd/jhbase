# TCP and UDP sockets

[socket.h](../../include/jb/socket.h) gives Linux, Windows and lwIP one set of
TCP and UDP functions with `hal_status_t` results. Sockets come from a pool in
memory that the program provides. The module uses no heap and starts no
threads. Enable `JHBASE_HOST=ON` and link `jb::host`; the
[last section](#firmware-builds) covers firmware.

## A pool

A pool needs memory for its sockets, a lock, a clock and a check whether the
network is ready. In a host program these come from
[socket_host.h](../../include/jb/socket_host.h):

```c
static jb_mutex_t lock = JB_MUTEX_INIT;
static jb_socket_t sockets[4];
static jb_socket_pool_t pool;

hal_status_t ask(const jb_net_endpoint_t *remote, char *answer, size_t capacity, size_t *length) {
  jb_socket_t *socket;
  size_t sent;
  hal_status_t status =
      jb_socket_pool_init(&pool, sockets, COUNTOF(sockets), &jb_socket_host_hooks, &lock);
  if (status == HAL_OK)
    status = jb_tcp_open(&pool, &socket);
  if (status != HAL_OK)
    return status;
  status = jb_tcp_connect(socket, remote, 5000);
  if (status == HAL_OK)
    status = jb_tcp_send(socket, "status\n", 7, &sent);
  if (status == HAL_OK)
    status = jb_tcp_receive(socket, answer, capacity, 5000, length);
  jb_tcp_close(socket);
  return status;
}
```

Every connection and every listener takes one entry of the pool. When all of
them are taken, opening a socket gives `HAL_ENOMEM`.

## Connections

`jb_tcp_connect` gives a connection made within the given time. After that it
returns `HAL_ETIMEOUT`, while the attempt goes on. A second call for the same
peer waits for it again, or reports the connection made in the meantime. For an
accepted socket that peer is its client. To connect without waiting, call
`jb_tcp_connect_start` and then `jb_tcp_connect_poll` until the result is no
longer `HAL_EAGAIN`.

`jb_tcp_send` never waits. It queues as many bytes as the system takes now and
returns their number, so send the rest later. `jb_tcp_receive` waits up to its
timeout. `HAL_OK` with zero bytes is the end of the data sent by the peer, and
`HAL_EIO` a broken connection. A loss first noticed by a send stays with the
socket and reaches the receiver too, after the bytes that arrived before it;
Windows drops those bytes.

`jb_tcp_close` returns at once, and the system still delivers the bytes it has
accepted. A peer can lose their rest when it goes on sending or when more than
8192 of its bytes are still unread: the system then resets the connection. When
this matters, receive until the peer has ended its side, and close then.

With a timeout of zero a call returns `HAL_EAGAIN` when nothing is ready.
`JB_NET_TIMEOUT_FOREVER` waits without a limit. With any other timeout a call
takes nothing after the time has passed: bytes, datagrams and connections that
it finds too late, for example on a busy computer, stay for the next call.

## Listeners and UDP

Bind a listener or a UDP socket to port 0 to let the system choose a port, and
read it with `jb_socket_local_port`. A port in use gives `HAL_EBUSY`; on Linux
a restarted program can take its port again at once. A listener on the IPv6
address `::` also takes IPv4 clients on Linux; on Windows open a second one for
them.

A UDP socket sends and receives after `jb_udp_bind`. A datagram longer than the
buffer is cut. Sending to a broadcast address needs `jb_udp_set_broadcast`.

## Names

`jb_net_resolve` asks the system for the addresses of a name and lists each of
them once. When they do not fit in the array, it gives `HAL_EOVERFLOW` and the
number needed. The call may wait for many seconds and cannot be interrupted, so
run it in [a thread](host.md#threads) when the program must keep responding.

## Several threads

Threads may share a pool and also one socket, for example one that sends and
one that receives. Do not close a socket while another thread is inside a call
with it. End that call first with `jb_tcp_shutdown`, or with
`jb_socket_pool_shutdown`, which ends every socket of the pool. A waiting call
notices this within about 50 ms and returns `HAL_ECANCELED` after a shutdown of
the pool.

## An HTTP server on a port

[socket_transport.h](../../include/jb/socket_transport.h) connects the
[HTTP server](http_server.md) to a listener. Use `jb_socket_transport` as the
transport of the configuration and a `jb_socket_transport_t` as its context:

```c
static jb_socket_transport_t listener;

static const jb_http_server_config_t config = {
    .transport = &jb_socket_transport,
    .transport_context = &listener,
    /* limits and timeouts as in the HTTP server guide */
};

hal_status_t listen_on(uint16_t port) {
  const jb_net_endpoint_t local = {JB_NET_AF_INET, {127, 0, 0, 1}, JB_NET_IPV4_BYTES, port, 0};
  return jb_socket_transport_open(&listener, &pool, &local, 8);
}
```

The pool needs one entry for the listener and one for each client. With one
entry more, the server closes a client that comes while all places are taken;
without it, the pool does. At the end call `jb_http_server_close_clients` and
then `jb_socket_transport_close`.

The address `127.0.0.1` accepts only programs on the same computer. With
`0.0.0.0` every computer that reaches this one can connect, and neither the
connection nor the server is protected by encryption or a password.

## Firmware builds

A firmware project with lwIP compiles `JHBASE_SOCKET_SOURCES` from
[sources.cmake](../../cmake/sources.cmake) with `JB_SOCKET_LWIP` defined and
supplies its own hooks. The source calls the socket functions of lwIP, so lwIP
needs `LWIP_SOCKET`. The time that the `ready` hook takes, for example to start
the network, counts toward the limit of `jb_tcp_connect`. `jb_net_resolve` and
the HTTP transport belong to `jb::host`; `jb_net_resolve_check` helps a firmware
lookup to check its arguments the same way.

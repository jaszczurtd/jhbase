#include "jb/socket_transport.h"

static hal_status_t transport_accept(void *context, void **out_connection,
                                     jb_net_endpoint_t *out_remote) {
  const jb_socket_transport_t *transport = (const jb_socket_transport_t *)context;
  jb_socket_t *socket;
  const hal_status_t status = jb_tcp_listener_accept(transport->listener, out_remote, 0u, &socket);
  *out_connection = socket;
  return status;
}

static hal_status_t transport_receive(void *context, void *connection, void *buffer,
                                      size_t capacity, size_t *out_length) {
  (void)context;
  return jb_tcp_receive((jb_socket_t *)connection, buffer, capacity, 0u, out_length);
}

static hal_status_t transport_send(void *context, void *connection, const void *data, size_t length,
                                   size_t *out_sent) {
  (void)context;
  return jb_tcp_send((jb_socket_t *)connection, data, length, out_sent);
}

static bool transport_is_connected(void *context, void *connection) {
  (void)context;
  return jb_tcp_is_connected((jb_socket_t *)connection);
}

static void transport_close(void *context, void *connection) {
  (void)context;
  jb_tcp_close((jb_socket_t *)connection);
}

static uint32_t transport_now_ms(void *context) {
  const jb_socket_pool_t *pool = ((const jb_socket_transport_t *)context)->pool;
  return pool->hooks->now_ms(pool->context);
}

const jb_transport_t jb_socket_transport = {transport_accept, transport_receive,
                                            transport_send,   transport_is_connected,
                                            transport_close,  transport_now_ms};

hal_status_t jb_socket_transport_open(jb_socket_transport_t *transport, jb_socket_pool_t *pool,
                                      const jb_net_endpoint_t *local, uint8_t backlog) {
  if (transport == NULL)
    return HAL_EINVAL;
  transport->pool = pool;
  hal_status_t status = jb_tcp_listener_open(pool, &transport->listener);
  if (status != HAL_OK)
    return status;
  status = jb_tcp_listener_bind(transport->listener, local);
  if (status == HAL_OK)
    status = jb_tcp_listener_listen(transport->listener, backlog);
  if (status != HAL_OK)
    jb_socket_transport_close(transport);
  return status;
}

void jb_socket_transport_close(jb_socket_transport_t *transport) {
  if (transport == NULL)
    return;
  jb_tcp_listener_close(transport->listener);
  transport->listener = NULL;
}

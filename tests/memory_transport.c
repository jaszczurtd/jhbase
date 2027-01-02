#include "memory_transport.h"
#include <stdlib.h>
#include <string.h>

static hal_status_t accept_connection(void *context, void **out_connection,
                                      jb_net_endpoint_t *out_remote) {
  memory_network_t *network = (memory_network_t *)context;
  if (*out_connection != NULL || out_remote->family != JB_NET_AF_UNSPEC)
    abort();
  if (network->accept_status != HAL_OK)
    return network->accept_status;
  for (size_t i = 0u; i < network->used; ++i) {
    memory_connection_t *connection = &network->connections[i];
    if (!connection->pending)
      continue;
    connection->pending = false;
    connection->open = true;
    *out_connection = connection;
    *out_remote = connection->remote;
    return HAL_OK;
  }
  return HAL_EAGAIN;
}

static memory_connection_t *open_connection(void *pointer) {
  memory_connection_t *connection = (memory_connection_t *)pointer;
  if (!connection->open || connection->failed)
    abort();
  return connection;
}

static hal_status_t fail(memory_connection_t *connection, hal_status_t status) {
  connection->failed = status != HAL_EAGAIN;
  return status;
}

static hal_status_t receive_bytes(void *context, void *pointer, void *buffer, size_t capacity,
                                  size_t *out_length) {
  (void)context;
  memory_connection_t *connection = open_connection(pointer);
  if (capacity == 0u || *out_length != 0u)
    abort();
  const size_t waiting = connection->received_length - connection->received_read;
  const size_t length = waiting < capacity ? waiting : capacity;
  if (connection->receive_status != HAL_OK)
    return fail(connection, connection->receive_status);
  if (length == 0u)
    return connection->receives_nothing ? HAL_OK : HAL_EAGAIN;
  memcpy(buffer, connection->received + connection->received_read, length);
  connection->received_read += length;
  *out_length = length + connection->receive_excess;
  return HAL_OK;
}

static hal_status_t send_bytes(void *context, void *pointer, const void *data, size_t length,
                               size_t *out_sent) {
  (void)context;
  memory_connection_t *connection = open_connection(pointer);
  if (length == 0u || *out_sent != 0u)
    abort();
  if (connection->send_status != HAL_OK)
    return fail(connection, connection->send_status);
  if (connection->send_capacity == 0u)
    return HAL_EAGAIN;
  const size_t taken = length < connection->send_capacity ? length : connection->send_capacity;
  if (taken > MEMORY_BYTES - connection->sent_length)
    abort();
  memcpy(connection->sent + connection->sent_length, data, taken);
  connection->sent_length += taken;
  connection->sent[connection->sent_length] = '\0';
  connection->send_capacity -= taken;
  *out_sent = taken + connection->send_excess;
  return HAL_OK;
}

static bool is_connected(void *context, void *pointer) {
  memory_connection_t *connection = open_connection(pointer);
  ((memory_network_t *)context)->now_ms += connection->first_check_delay_ms;
  connection->first_check_delay_ms = 0u;
  return connection->connected || connection->received_read < connection->received_length;
}

static void close_connection(void *context, void *pointer) {
  (void)context;
  memory_connection_t *connection = (memory_connection_t *)pointer;
  if (!connection->open)
    abort();
  connection->open = false;
}

static uint32_t read_clock(void *context) { return ((const memory_network_t *)context)->now_ms; }

const jb_transport_t memory_transport = {accept_connection, receive_bytes,    send_bytes,
                                         is_connected,      close_connection, read_clock};

void memory_network_reset(memory_network_t *network) {
  memset(network, 0, sizeof(*network));
  network->accept_status = HAL_OK;
}

memory_connection_t *memory_connect(memory_network_t *network, const void *data, size_t length) {
  if (network->used == MEMORY_CONNECTIONS)
    abort();
  memory_connection_t *connection = &network->connections[network->used++];
  const jb_net_endpoint_t remote = {
      JB_NET_AF_INET, {192u, 0u, 2u, 7u}, JB_NET_IPV4_BYTES, 51000u, 0u};
  connection->send_capacity = SIZE_MAX;
  connection->receive_status = HAL_OK;
  connection->send_status = HAL_OK;
  connection->pending = true;
  connection->connected = true;
  connection->remote = remote;
  memory_client_sends(connection, data, length);
  return connection;
}

void memory_client_sends(memory_connection_t *connection, const void *data, size_t length) {
  if (length > MEMORY_BYTES - connection->received_length)
    abort();
  if (length != 0u)
    memcpy(connection->received + connection->received_length, data, length);
  connection->received_length += length;
}

#ifndef JB_TEST_MEMORY_TRANSPORT_H
#define JB_TEST_MEMORY_TRANSPORT_H

#include "jb/transport.h"

#define MEMORY_CONNECTIONS 8u
#define MEMORY_BYTES 8192u

/* One scripted connection: the test plays the client. */
typedef struct {
  char received[MEMORY_BYTES]; /* Bytes the client sent. */
  size_t received_length;
  size_t received_read;
  char sent[MEMORY_BYTES + 1u]; /* Bytes the server sent, with a NUL. */
  size_t sent_length;
  size_t send_capacity;          /* Bytes the client still takes. */
  size_t receive_excess;         /* Added to the length a receive reports. */
  size_t send_excess;            /* Added to the length a send reports. */
  uint32_t first_check_delay_ms; /* Time spent checking the newly accepted connection. */
  hal_status_t receive_status;
  hal_status_t send_status;
  bool receives_nothing; /* A receive without bytes succeeds. */
  bool pending;
  bool open;
  bool failed; /* A call reported an error, so the server may only close. */
  bool connected;
  jb_net_endpoint_t remote;
} memory_connection_t;

typedef struct {
  memory_connection_t connections[MEMORY_CONNECTIONS];
  size_t used;
  hal_status_t accept_status;
  uint32_t now_ms;
} memory_network_t;

/* Transport whose context is a memory_network_t. */
extern const jb_transport_t memory_transport;

void memory_network_reset(memory_network_t *network);

/* Queue a connection that already sent these bytes. */
memory_connection_t *memory_connect(memory_network_t *network, const void *data, size_t length);

void memory_client_sends(memory_connection_t *connection, const void *data, size_t length);

#endif

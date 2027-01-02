#ifndef JB_HTTP_SERVER_H
#define JB_HTTP_SERVER_H

/** @file http_server.h
 * Small HTTP/1.1 server driven by polling. It answers one request per
 * connection from a buffer, runs on any jb/transport.h and uses no heap:
 * limits come from the configuration and memory from the caller.
 *
 * A server belongs to one thread. Handlers run inside jb_http_server_poll()
 * and may add and remove routes or close the clients of their server.
 */
#include "jb/transport.h"

#ifdef __cplusplus
extern "C" {
#endif

/** Smallest max_response_head: the longest head of the server's own answers. */
#define JB_HTTP_SERVER_MIN_RESPONSE_HEAD 128u

/** Request method. */
typedef enum {
  JB_HTTP_METHOD_UNKNOWN = 0, /**< Any method without its own value; answered with 400. */
  JB_HTTP_METHOD_GET,
  JB_HTTP_METHOD_HEAD, /**< The body of the answer is not sent. */
  JB_HTTP_METHOD_POST,
  JB_HTTP_METHOD_PUT,
  JB_HTTP_METHOD_DELETE,
  JB_HTTP_METHOD_OPTIONS
} jb_http_method_t;

/** One request header without surrounding spaces and tabs. */
typedef struct {
  const char *name;  /**< Name as the client wrote it. */
  const char *value; /**< Value, possibly empty. */
} jb_http_header_t;

/** Request passed to a handler. Every pointer is valid until the handler returns. */
typedef struct {
  jb_http_method_t method;         /**< Known method. */
  const char *path;                /**< Path without the query, not percent-decoded. */
  const char *query;               /**< Text after '?', or an empty string. */
  const char *body;                /**< Body bytes followed by a NUL. */
  size_t body_len;                 /**< Body size without that NUL. */
  const jb_http_header_t *headers; /**< Headers in the order of the request. */
  size_t header_count;             /**< Number of headers kept, at most max_request_headers. */
  jb_net_endpoint_t remote;        /**< Address of the client. */
} jb_http_request_t;

/** Answer under construction; valid until the handler returns. */
typedef struct jb_http_response jb_http_response_t;

/** Handle a request.
 * @param request Parsed request.
 * @param response Answer, starting as an empty 200 OK of type text/plain.
 * @param user Pointer given with the route.
 * @return HAL_OK to send the answer. Any other status replaces its status and
 *         body with 500 Internal Server Error.
 */
typedef hal_status_t (*jb_http_handler_t)(const jb_http_request_t *request,
                                          jb_http_response_t *response, void *user);

/** Limits and timeouts of a server. The server keeps the pointer, so the
 * structure must outlive it; a constant in flash is enough.
 *
 * The response buffer of a client has max_response_head + max_response_body
 * bytes. A timeout of zero never expires. The server checks the timeouts before
 * it reads: a request whose last bytes it finds after a limit gets 408 and
 * reaches no handler, so poll more often than the shortest timeout.
 */
typedef struct {
  const jb_transport_t *transport; /**< Complete transport. */
  void *transport_context;         /**< Context of the transport; may be NULL. */
  size_t max_routes;               /**< Routes registered at once, at least 1. */
  size_t max_route_path;           /**< Longest route path, at least 1. */
  size_t max_clients;              /**< Connections served at once, at least 1. */
  size_t max_request;              /**< Longest request with its headers and body, at least 1. */
  size_t max_request_headers;      /**< Headers passed to a handler; later ones are left out. */
  size_t max_response_headers;     /**< Headers added by jb_http_response_set_header(). */
  size_t max_response_head;        /**< Longest status line and headers of an answer, at least
                                        JB_HTTP_SERVER_MIN_RESPONSE_HEAD. Content-Length counts
                                        with the digits of max_response_body, whatever the body. */
  size_t max_response_body;        /**< Longest body of an answer. */
  uint32_t first_byte_timeout_ms;  /**< From accepting a client to the first byte. */
  uint32_t request_timeout_ms;     /**< From accepting a client to the complete request. */
  uint32_t idle_timeout_ms;        /**< Since the last byte from or to the client; before the
                                        first one only the two timeouts above count. */
  uint32_t response_timeout_ms;    /**< From the handler's return to the last byte sent. */
} jb_http_server_config_t;

/** Registered route. The fields are private; the type sizes the memory block. */
typedef struct {
  jb_http_handler_t handler;
  void *user;
  jb_http_method_t method;
  bool prefix;
} jb_http_route_t;

/** Connected client. The fields are private; the type sizes the memory block. */
typedef struct {
  void *connection;
  size_t request_length;
  size_t response_length;
  size_t response_sent;
  uint32_t started_ms;
  uint32_t last_activity_ms;
  jb_net_endpoint_t remote;
} jb_http_client_t;

/** Server instance. The fields are private. */
typedef struct {
  const jb_http_server_config_t *config;
  jb_http_client_t *clients;
  jb_http_route_t *routes;
  jb_http_header_t *headers;
  char *route_paths;
  char *requests;
  char *responses;
  bool polling;
  bool closed;
} jb_http_server_t;

JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_request_t) == JB_ALIGNOF(void *) &&
                     offsetof(jb_http_request_t, path) == sizeof(void *) &&
                     offsetof(jb_http_request_t, remote) == 7u * sizeof(void *),
                 "jb requires natural jb_http_request_t layout");
JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_server_config_t) == JB_ALIGNOF(void *) &&
                     offsetof(jb_http_server_config_t, first_byte_timeout_ms) ==
                         10u * sizeof(void *) &&
                     sizeof(jb_http_server_config_t) == 10u * sizeof(void *) + 16u,
                 "jb requires natural jb_http_server_config_t layout");
JB_STATIC_ASSERT(JB_ALIGNOF(jb_http_client_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_http_route_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_http_header_t) == JB_ALIGNOF(void *) &&
                     JB_ALIGNOF(jb_http_server_t) == JB_ALIGNOF(void *),
                 "jb requires natural HTTP server layouts");

/** Bytes that jb_http_server_init() needs, as a constant expression for a
 * static buffer. The arguments are the fields of jb_http_server_config_t with
 * the same names. The macro does not check for overflow; use
 * jb_http_server_memory_size() for limits known only at run time.
 */
#define JB_HTTP_SERVER_MEMORY_SIZE(max_routes, max_route_path, max_clients, max_request,           \
                                   max_request_headers, max_response_head, max_response_body)      \
  ((size_t)(max_clients) * (sizeof(jb_http_client_t) + (size_t)(max_request) + 1u +                \
                            (size_t)(max_response_head) + (size_t)(max_response_body)) +           \
   (size_t)(max_routes) * (sizeof(jb_http_route_t) + (size_t)(max_route_path) + 1u) +              \
   (size_t)(max_request_headers) * sizeof(jb_http_header_t))

/** Check a configuration and compute the memory it needs.
 * @param config Configuration to check.
 * @param out_size Receives the size in bytes; zero on failure.
 * @return HAL_OK, HAL_EINVAL for a missing argument, an incomplete transport or
 *         a limit below its minimum, HAL_EOVERFLOW when the size does not fit.
 */
hal_status_t jb_http_server_memory_size(const jb_http_server_config_t *config, size_t *out_size);

/** Start a server without routes and clients.
 * @param server Server to fill; any previous contents are replaced, so close
 *        the clients of a used server first.
 * @param config Configuration that outlives the server.
 * @param memory Block that outlives the server, aligned like a pointer.
 * @param size Size of memory in bytes.
 * @return HAL_OK, a status of jb_http_server_memory_size(), HAL_EINVAL for
 *         missing or misaligned memory, HAL_ENOMEM when it is too small.
 */
hal_status_t jb_http_server_init(jb_http_server_t *server, const jb_http_server_config_t *config,
                                 void *memory, size_t size);

/** Register a handler for one path, or replace the handler of the same route.
 * @param server Started server.
 * @param method Method other than JB_HTTP_METHOD_UNKNOWN.
 * @param path Path starting with '/', compared byte by byte; it is copied.
 * @param handler Function to call.
 * @param user Passed to handler; may be NULL.
 * @return HAL_OK, HAL_EINVAL, HAL_EOVERFLOW for a path longer than
 *         max_route_path, HAL_ENOMEM when max_routes routes exist.
 */
hal_status_t jb_http_server_route(jb_http_server_t *server, jb_http_method_t method,
                                  const char *path, jb_http_handler_t handler, void *user);

/** Register a handler for a path and everything below it. An exact route wins
 * over a prefix and a longer prefix over a shorter one.
 * @param server Started server.
 * @param method Method other than JB_HTTP_METHOD_UNKNOWN.
 * @param path_prefix Path starting with '/'; "/files" matches "/files" and
 *        "/files/a", but not "/files2".
 * @param handler Function to call.
 * @param user Passed to handler; may be NULL.
 * @return As jb_http_server_route().
 */
hal_status_t jb_http_server_route_prefix(jb_http_server_t *server, jb_http_method_t method,
                                         const char *path_prefix, jb_http_handler_t handler,
                                         void *user);

/** Remove the routes with this handler and this pointer.
 * @param server Started server; NULL is ignored.
 * @param handler Handler given with the routes.
 * @param user Pointer given with the routes.
 */
void jb_http_server_remove_routes(jb_http_server_t *server, jb_http_handler_t handler,
                                  const void *user);

/** Remove all routes.
 * @param server Started server; NULL is ignored.
 */
void jb_http_server_clear_routes(jb_http_server_t *server);

/** Accept clients, read requests, call handlers and send answers, as far as
 * this is possible without waiting. A client gets at most one receive and one
 * send per call. A call serves the connected clients first and then takes at
 * most max_clients + 1 new connections, also into slots that have just become
 * free. One that has ended before is closed and takes no client slot. When every
 * slot is taken, the next connection is refused by closing it at once, one per
 * call.
 * @param server Started server; NULL and a call from a handler are ignored.
 */
void jb_http_server_poll(jb_http_server_t *server);

/** Close all connections and drop unsent answers. The routes stay. From
 * a handler it also stops the running poll from accepting connections, so the
 * handler may close the listener next.
 * @param server Started server; NULL is ignored.
 */
void jb_http_server_close_clients(jb_http_server_t *server);

/** Set the status line.
 * @param response Answer of the running handler.
 * @param status_code Code from 100 to 599.
 * @param reason Reason phrase without CR and LF. It is not copied and must
 *        outlive the handler, as a string literal does.
 * @return HAL_OK, HAL_EINVAL, or HAL_EOVERFLOW when the head would exceed
 *         max_response_head; the previous status then stays.
 */
hal_status_t jb_http_response_set_status(jb_http_response_t *response, uint16_t status_code,
                                         const char *reason);

/** Set Content-Type.
 * @param response Answer of the running handler.
 * @param content_type Value without CR and LF. It is not copied and must
 *        outlive the handler, as a string literal does.
 * @return HAL_OK, HAL_EINVAL, or HAL_EOVERFLOW when the head would exceed
 *         max_response_head; the previous type then stays.
 */
hal_status_t jb_http_response_set_content_type(jb_http_response_t *response,
                                               const char *content_type);

/** Add a header or replace the one with the same name, ignoring ASCII case.
 * @param response Answer of the running handler.
 * @param name Printable ASCII without spaces and ':'; it is copied. The server
 *        writes Content-Type, Content-Length, Transfer-Encoding and Connection
 *        itself, so they are refused with HAL_EINVAL; see
 *        jb_http_response_set_content_type().
 * @param value Value without CR and LF; it is copied.
 * @return HAL_OK, HAL_EINVAL, HAL_ENOMEM when max_response_headers headers
 *         exist, or HAL_EOVERFLOW when the head would exceed
 *         max_response_head; a failure changes nothing.
 */
hal_status_t jb_http_response_set_header(jb_http_response_t *response, const char *name,
                                         const char *value);

/** Append bytes to the body.
 * @param response Answer of the running handler.
 * @param data Bytes to copy; NULL only when length is zero.
 * @param length Number of bytes.
 * @return HAL_OK, HAL_EINVAL, or HAL_EOVERFLOW when the body would exceed
 *         max_response_body; the bytes written before then stay.
 */
hal_status_t jb_http_response_write(jb_http_response_t *response, const void *data, size_t length);

/** Append a string to the body.
 * @param response Answer of the running handler.
 * @param text NUL-terminated text.
 * @return As jb_http_response_write().
 */
hal_status_t jb_http_response_write_str(jb_http_response_t *response, const char *text);

/** Find a request header.
 * @param request Request of the running handler; NULL finds nothing.
 * @param name Name to look for, ignoring ASCII case.
 * @return Value of the first such header, or NULL.
 */
const char *jb_http_request_get_header(const jb_http_request_t *request, const char *name);

/** Name a method.
 * @param method Any value.
 * @return Method in upper case, or "UNKNOWN".
 */
const char *jb_http_method_to_string(jb_http_method_t method);

#ifdef __cplusplus
}
#endif

#endif

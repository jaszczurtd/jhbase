#include "http_internal.h"
#include "jb/array.h"

typedef enum { REQUEST_PENDING, REQUEST_COMPLETE, REQUEST_BAD, REQUEST_TOO_LARGE } request_state_t;

static const char head_end[] = "\r\nConnection: close\r\n\r\n";
static const char bad_request[] = "Bad Request";

static bool expired(uint32_t now, uint32_t since, uint32_t timeout) {
  return timeout != 0u && (uint32_t)(now - since) >= timeout;
}

static uint32_t now_ms(const jb_http_server_t *server) {
  return server->config->transport->now_ms(server->config->transport_context);
}

/* The last byte holds a terminator. */
static size_t request_capacity(const jb_http_server_config_t *config) {
  return config->max_request + 1u;
}

static size_t response_capacity(const jb_http_server_config_t *config) {
  return config->max_response_head + config->max_response_body;
}

static char *request_buffer(const jb_http_server_t *server, const jb_http_client_t *client) {
  return server->requests + (size_t)(client - server->clients) * request_capacity(server->config);
}

static char *response_buffer(const jb_http_server_t *server, const jb_http_client_t *client) {
  return server->responses + (size_t)(client - server->clients) * response_capacity(server->config);
}

static char *route_path(const jb_http_server_t *server, const jb_http_route_t *route) {
  return server->route_paths +
         (size_t)(route - server->routes) * (server->config->max_route_path + 1u);
}

hal_status_t jb_http_server_memory_size(const jb_http_server_config_t *config, size_t *out_size) {
  if (out_size == NULL)
    return HAL_EINVAL;
  *out_size = 0u;
  if (config == NULL || !jb_transport_is_complete(config->transport) || config->max_routes == 0u ||
      config->max_route_path == 0u || config->max_clients == 0u || config->max_request == 0u ||
      config->max_response_head < JB_HTTP_SERVER_MIN_RESPONSE_HEAD)
    return HAL_EINVAL;
  size_t client = sizeof(jb_http_client_t) + 1u;
  size_t route = sizeof(jb_http_route_t) + 1u;
  size_t total = 0u;
  if (!jb_http_add_size(&client, config->max_request, 1u) ||
      !jb_http_add_size(&client, config->max_response_head, 1u) ||
      !jb_http_add_size(&client, config->max_response_body, 1u) ||
      !jb_http_add_size(&route, config->max_route_path, 1u) ||
      !jb_http_add_size(&total, config->max_clients, client) ||
      !jb_http_add_size(&total, config->max_routes, route) ||
      !jb_http_add_size(&total, config->max_request_headers, sizeof(jb_http_header_t)))
    return HAL_EOVERFLOW;
  *out_size = total;
  return HAL_OK;
}

hal_status_t jb_http_server_init(jb_http_server_t *server, const jb_http_server_config_t *config,
                                 void *memory, size_t size) {
  size_t needed;
  const hal_status_t status = jb_http_server_memory_size(config, &needed);
  if (status != HAL_OK)
    return status;
  if (server == NULL || !jb_http_is_pointer_aligned(memory))
    return HAL_EINVAL;
  if (size < needed)
    return HAL_ENOMEM;
  memset(server, 0, sizeof(*server));
  server->config = config;
  server->clients = (jb_http_client_t *)memory;
  server->routes = (jb_http_route_t *)(void *)(server->clients + config->max_clients);
  server->headers = (jb_http_header_t *)(void *)(server->routes + config->max_routes);
  server->route_paths = (char *)(server->headers + config->max_request_headers);
  server->requests = server->route_paths + config->max_routes * (config->max_route_path + 1u);
  server->responses = server->requests + config->max_clients * request_capacity(config);
  memset(memory, 0, needed);
  return HAL_OK;
}

static hal_status_t add_route(jb_http_server_t *server, jb_http_method_t method, const char *path,
                              bool prefix, jb_http_handler_t handler, void *user) {
  if (server == NULL || method == JB_HTTP_METHOD_UNKNOWN || path == NULL || path[0] != '/' ||
      handler == NULL)
    return HAL_EINVAL;
  const size_t length = strlen(path);
  if (length > server->config->max_route_path)
    return HAL_EOVERFLOW;
  jb_http_route_t *slot = NULL;
  for (size_t i = 0u; i < server->config->max_routes; ++i) {
    jb_http_route_t *route = &server->routes[i];
    if (route->handler == NULL) {
      if (slot == NULL)
        slot = route;
    } else if (route->method == method && route->prefix == prefix &&
               strcmp(route_path(server, route), path) == 0) {
      slot = route;
      break;
    }
  }
  if (slot == NULL)
    return HAL_ENOMEM;
  memcpy(route_path(server, slot), path, length + 1u);
  slot->method = method;
  slot->prefix = prefix;
  slot->handler = handler;
  slot->user = user;
  return HAL_OK;
}

hal_status_t jb_http_server_route(jb_http_server_t *server, jb_http_method_t method,
                                  const char *path, jb_http_handler_t handler, void *user) {
  return add_route(server, method, path, false, handler, user);
}

hal_status_t jb_http_server_route_prefix(jb_http_server_t *server, jb_http_method_t method,
                                         const char *path_prefix, jb_http_handler_t handler,
                                         void *user) {
  return add_route(server, method, path_prefix, true, handler, user);
}

void jb_http_server_remove_routes(jb_http_server_t *server, jb_http_handler_t handler,
                                  const void *user) {
  if (server == NULL)
    return;
  for (size_t i = 0u; i < server->config->max_routes; ++i) {
    jb_http_route_t *route = &server->routes[i];
    if (route->handler == handler && route->user == user)
      memset(route, 0, sizeof(*route));
  }
}

void jb_http_server_clear_routes(jb_http_server_t *server) {
  if (server != NULL)
    memset(server->routes, 0, server->config->max_routes * sizeof(*server->routes));
}

static bool prefix_covers(const char *prefix, size_t length, const char *path) {
  return strncmp(prefix, path, length) == 0 &&
         (prefix[length - 1u] == '/' || path[length] == '\0' || path[length] == '/');
}

static const jb_http_route_t *find_route(const jb_http_server_t *server, jb_http_method_t method,
                                         const char *path) {
  const jb_http_route_t *best = NULL;
  size_t best_length = 0u;
  for (size_t i = 0u; i < server->config->max_routes; ++i) {
    const jb_http_route_t *route = &server->routes[i];
    if (route->handler == NULL || route->method != method)
      continue;
    const char *registered = route_path(server, route);
    if (!route->prefix) {
      if (strcmp(registered, path) == 0)
        return route;
      continue;
    }
    const size_t length = strlen(registered);
    if (length > best_length && prefix_covers(registered, length, path)) {
      best = route;
      best_length = length;
    }
  }
  return best;
}

static void close_client(const jb_http_server_t *server, jb_http_client_t *client) {
  if (client->connection == NULL)
    return;
  server->config->transport->close(server->config->transport_context, client->connection);
  memset(client, 0, sizeof(*client));
}

void jb_http_server_close_clients(jb_http_server_t *server) {
  if (server == NULL)
    return;
  for (size_t i = 0u; i < server->config->max_clients; ++i)
    close_client(server, &server->clients[i]);
}

/* The put functions only count when out is NULL. */
static size_t put_text(char *out, size_t at, const char *text) {
  const size_t length = strlen(text);
  if (out != NULL)
    memcpy(out + at, text, length);
  return at + length;
}

static size_t put_number(char *out, size_t at, size_t value) {
  size_t digits = 1u;
  for (size_t rest = value; rest >= 10u; rest /= 10u)
    ++digits;
  for (size_t i = digits; out != NULL && i > 0u; --i) {
    out[at + i - 1u] = (char)('0' + (int)(value % 10u));
    value /= 10u;
  }
  return at + digits;
}

static size_t put_head_start(char *out, const jb_http_response_t *response, size_t body_length) {
  size_t at = put_text(out, 0u, "HTTP/1.1 ");
  at = put_number(out, at, response->status_code);
  at = put_text(out, at, " ");
  at = put_text(out, at, response->reason);
  at = put_text(out, at, "\r\nContent-Type: ");
  at = put_text(out, at, response->content_type);
  at = put_text(out, at, "\r\nContent-Length: ");
  return put_number(out, at, body_length);
}

/* The longest Content-Length counts, so a body written later never makes an
 * accepted head too long. */
static bool head_fits(const jb_http_response_t *response) {
  return put_head_start(NULL, response, response->config->max_response_body) +
             response->lines_length + sizeof(head_end) - 1u <=
         response->config->max_response_head;
}

/* A line break would let a value add headers of its own. */
static bool is_single_line(const char *text) {
  return text != NULL && strpbrk(text, "\r\n") == NULL;
}

static hal_status_t apply_if_fits(jb_http_response_t *response, const jb_http_response_t *changed) {
  if (!head_fits(changed))
    return HAL_EOVERFLOW;
  *response = *changed;
  return HAL_OK;
}

hal_status_t jb_http_response_set_status(jb_http_response_t *response, uint16_t status_code,
                                         const char *reason) {
  if (response == NULL || status_code < 100u || status_code > 599u || !is_single_line(reason))
    return HAL_EINVAL;
  jb_http_response_t changed = *response;
  changed.status_code = status_code;
  changed.reason = reason;
  return apply_if_fits(response, &changed);
}

hal_status_t jb_http_response_set_content_type(jb_http_response_t *response,
                                               const char *content_type) {
  if (response == NULL || !is_single_line(content_type))
    return HAL_EINVAL;
  jb_http_response_t changed = *response;
  changed.content_type = content_type;
  return apply_if_fits(response, &changed);
}

static bool is_header_name(jb_http_span_t name) {
  for (size_t i = 0u; i < name.length; ++i) {
    if (name.data[i] <= ' ' || name.data[i] > '~' || name.data[i] == ':')
      return false;
  }
  return name.length != 0u;
}

/* A second line of these would change how the client reads the answer. */
static bool is_written_by_server(jb_http_span_t name) {
  static const char *const names[] = {"Content-Type", "Content-Length", "Transfer-Encoding",
                                      "Connection"};
  for (size_t i = 0u; i < COUNTOF(names); ++i) {
    if (jb_http_equals(name, names[i]))
      return true;
  }
  return false;
}

/* Offset of the line with this name, or the length of all lines. */
static size_t find_header_line(const jb_http_response_t *response, const char *name,
                               size_t *out_length) {
  const jb_http_span_t lines = {response->buffer, response->lines_length};
  for (size_t at = 0u; at < lines.length; at += *out_length) {
    const jb_http_span_t rest = jb_http_skip(lines, at + 2u);
    const jb_http_span_t line = {rest.data, jb_http_find(rest, "\r\n", 2u)};
    const jb_http_span_t found = {line.data, jb_http_find(line, ":", 1u)};
    *out_length = line.length + 2u;
    if (jb_http_equals(found, name))
      return at;
  }
  *out_length = 0u;
  return lines.length;
}

hal_status_t jb_http_response_set_header(jb_http_response_t *response, const char *name,
                                         const char *value) {
  if (response == NULL || name == NULL || !is_single_line(value))
    return HAL_EINVAL;
  const jb_http_span_t name_span = {name, strlen(name)};
  if (!is_header_name(name_span) || is_written_by_server(name_span))
    return HAL_EINVAL;
  size_t old_length;
  const size_t at = find_header_line(response, name, &old_length);
  jb_http_response_t changed = *response;
  if (old_length == 0u) {
    if (response->header_count >= response->config->max_response_headers)
      return HAL_ENOMEM;
    ++changed.header_count;
  }
  const size_t new_length = name_span.length + strlen(value) + 4u;
  changed.lines_length += new_length - old_length;
  const hal_status_t status = apply_if_fits(response, &changed);
  if (status != HAL_OK)
    return status;
  char *line = response->buffer + at;
  memmove(line + new_length, line + old_length, changed.lines_length - at - new_length);
  size_t end = put_text(line, 0u, "\r\n");
  end = put_text(line, end, name);
  end = put_text(line, end, ": ");
  (void)put_text(line, end, value);
  return HAL_OK;
}

hal_status_t jb_http_response_write(jb_http_response_t *response, const void *data, size_t length) {
  if (response == NULL || (data == NULL && length != 0u))
    return HAL_EINVAL;
  if (length > response->config->max_response_body - response->body_length)
    return HAL_EOVERFLOW;
  if (length != 0u)
    memcpy(response->buffer + response->config->max_response_head + response->body_length, data,
           length);
  response->body_length += length;
  return HAL_OK;
}

hal_status_t jb_http_response_write_str(jb_http_response_t *response, const char *text) {
  return text != NULL ? jb_http_response_write(response, text, strlen(text)) : HAL_EINVAL;
}

static void send_response(const jb_http_server_t *server, jb_http_client_t *client) {
  const jb_http_server_config_t *config = server->config;
  const uint32_t now = now_ms(server);
  if (expired(now, client->started_ms, config->response_timeout_ms) ||
      expired(now, client->last_activity_ms, config->idle_timeout_ms)) {
    close_client(server, client);
    return;
  }
  const size_t remaining = client->response_length - client->response_sent;
  size_t sent = 0u;
  const hal_status_t status = config->transport->send(
      config->transport_context, client->connection,
      response_buffer(server, client) + client->response_sent, remaining, &sent);
  if (sent > remaining || (status != HAL_OK && status != HAL_EAGAIN)) {
    close_client(server, client);
    return;
  }
  client->response_sent += sent;
  if (sent == remaining)
    close_client(server, client);
  else if (sent > 0u)
    client->last_activity_ms = now_ms(server);
}

static void begin_response(const jb_http_server_t *server, const jb_http_client_t *client,
                           jb_http_response_t *response) {
  memset(response, 0, sizeof(*response));
  response->config = server->config;
  response->buffer = response_buffer(server, client);
  response->status_code = 200u;
  response->reason = "OK";
  response->content_type = "text/plain";
}

/* The method is the first word. It ends with a NUL in an unfinished request and
 * after the request line has been cut into strings. */
static bool is_head_request(const char *request) {
  return strncmp(request, "HEAD", 4u) == 0 && strcspn(request, " \r") == 4u;
}

/* Put the head before the stored header lines and the body right behind it. */
static void finish_response(const jb_http_server_t *server, jb_http_client_t *client,
                            const jb_http_response_t *response) {
  char *out = response->buffer;
  const size_t start = put_head_start(NULL, response, response->body_length);
  memmove(out + start, out, response->lines_length);
  (void)put_head_start(out, response, response->body_length);
  const size_t head = put_text(out, start + response->lines_length, head_end);
  const size_t body = is_head_request(request_buffer(server, client)) ? 0u : response->body_length;
  memmove(out + head, out + server->config->max_response_head, body);
  client->response_length = head + body;
  client->started_ms = now_ms(server);
  client->last_activity_ms = client->started_ms;
  send_response(server, client);
}

static void answer_with_error(const jb_http_server_t *server, jb_http_client_t *client,
                              uint16_t status_code, const char *reason) {
  jb_http_response_t response;
  begin_response(server, client, &response);
  (void)jb_http_response_set_status(&response, status_code, reason);
  if (jb_http_response_write_str(&response, reason) == HAL_OK)
    (void)jb_http_response_write_str(&response, "\n");
  finish_response(server, client, &response);
}

static request_state_t parse_length(jb_http_span_t text, size_t *out_length) {
  size_t length = 0u;
  if (text.length == 0u)
    return REQUEST_BAD;
  for (size_t i = 0u; i < text.length; ++i) {
    if (text.data[i] < '0' || text.data[i] > '9')
      return REQUEST_BAD;
    const size_t digit = (size_t)(text.data[i] - '0');
    if (length > (SIZE_MAX - digit) / 10u)
      return REQUEST_TOO_LARGE;
    length = length * 10u + digit;
  }
  *out_length = length;
  return REQUEST_COMPLETE;
}

/* Find the body length in the header lines. Framing that two readers could
 * understand differently is refused. */
static request_state_t parse_framing(jb_http_span_t headers, size_t *out_body_length) {
  jb_http_span_t line, name, value;
  bool length_seen = false;
  *out_body_length = 0u;
  while (jb_http_next_line(&headers, &line)) {
    if (!jb_http_split_header(line, &name, &value) || jb_http_equals(name, "Transfer-Encoding"))
      return REQUEST_BAD;
    if (!jb_http_equals(name, "Content-Length"))
      continue;
    if (length_seen)
      return REQUEST_BAD;
    length_seen = true;
    const request_state_t state = parse_length(value, out_body_length);
    if (state != REQUEST_COMPLETE)
      return state;
  }
  return REQUEST_COMPLETE;
}

/* Parts of a complete request as offsets into the request buffer. */
typedef struct {
  size_t line_length;
  size_t head_length;
  size_t body_length;
} request_parts_t;

/* length is at most max_request. Bytes behind a complete request are ignored,
 * so the result does not depend on how the bytes arrive. */
static request_state_t examine_request(const char *request, size_t length, size_t max_request,
                                       request_parts_t *parts) {
  const char *end = strstr(request, "\r\n\r\n");
  if (end == NULL)
    return length < max_request ? REQUEST_PENDING : REQUEST_TOO_LARGE;
  parts->line_length = (size_t)(strstr(request, "\r\n") - request);
  parts->head_length = (size_t)(end - request) + 4u;
  const size_t headers_start = parts->line_length + 2u;
  jb_http_span_t headers = {request + headers_start, 0u};
  if (parts->head_length > headers_start + 2u)
    headers.length = parts->head_length - headers_start - 4u;
  const request_state_t state = parse_framing(headers, &parts->body_length);
  if (state != REQUEST_COMPLETE)
    return state;
  if (parts->body_length > max_request - parts->head_length)
    return REQUEST_TOO_LARGE;
  return length - parts->head_length >= parts->body_length ? REQUEST_COMPLETE : REQUEST_PENDING;
}

static jb_http_method_t parse_method(const char *text) {
  for (int method = JB_HTTP_METHOD_GET; method <= JB_HTTP_METHOD_OPTIONS; ++method) {
    if (strcmp(text, jb_http_method_to_string((jb_http_method_t)method)) == 0)
      return (jb_http_method_t)method;
  }
  return JB_HTTP_METHOD_UNKNOWN;
}

/* End a string at a separator and return the text behind it, or NULL. */
static char *cut(char *text, char separator) {
  while (*text != separator) {
    if (*text == '\0')
      return NULL;
    ++text;
  }
  *text = '\0';
  return text + 1;
}

/* Turn header lines into strings in place. */
static size_t parse_headers(char *text, size_t length, jb_http_header_t *headers, size_t capacity) {
  jb_http_span_t rest = {text, length}, line, name, value;
  size_t count = 0u;
  while (count < capacity && jb_http_next_line(&rest, &line)) {
    if (!jb_http_split_header(line, &name, &value) || !is_header_name(name))
      continue;
    text[(size_t)(name.data - text) + name.length] = '\0';
    text[(size_t)(value.data - text) + value.length] = '\0';
    headers[count].name = name.data;
    headers[count].value = value.data;
    ++count;
  }
  return count;
}

static bool parse_request(char *text, const request_parts_t *parts, jb_http_request_t *request) {
  text[parts->line_length] = '\0';
  char *target = cut(text, ' ');
  const char *version = target != NULL ? cut(target, ' ') : NULL;
  if (version == NULL || strncmp(version, "HTTP/", 5u) != 0 || target[0] != '/')
    return false;
  const char *query = cut(target, '?');
  request->method = parse_method(text);
  request->path = target;
  request->query = query != NULL ? query : "";
  text[parts->head_length + parts->body_length] = '\0';
  request->body = text + parts->head_length;
  request->body_len = parts->body_length;
  return request->method != JB_HTTP_METHOD_UNKNOWN;
}

static void run_handler(const jb_http_route_t *route, const jb_http_request_t *request,
                        jb_http_response_t *response) {
  if (route->handler(request, response, route->user) == HAL_OK)
    return;
  static const char reason[] = "Internal Server Error";
  response->body_length = 0u;
  if (jb_http_response_set_status(response, 500u, reason) != HAL_OK) {
    response->lines_length = 0u;
    response->content_type = "text/plain";
    (void)jb_http_response_set_status(response, 500u, reason);
  }
  (void)jb_http_response_write_str(response, "Internal Server Error\n");
}

static void process_request(jb_http_server_t *server, jb_http_client_t *client,
                            const request_parts_t *parts) {
  char *text = request_buffer(server, client);
  jb_http_request_t request = {0};
  if (!parse_request(text, parts, &request)) {
    answer_with_error(server, client, 400u, bad_request);
    return;
  }
  const jb_http_route_t *route = find_route(server, request.method, request.path);
  if (route == NULL) {
    answer_with_error(server, client, 404u, "Not Found");
    return;
  }
  const size_t headers_start = parts->line_length + 2u;
  request.headers = server->headers;
  request.header_count = parse_headers(text + headers_start, parts->head_length - headers_start,
                                       server->headers, server->config->max_request_headers);
  request.remote = client->remote;
  jb_http_response_t response;
  begin_response(server, client, &response);
  run_handler(route, &request, &response);
  /* The handler may have closed the clients. */
  if (client->connection != NULL)
    finish_response(server, client, &response);
}

/* Read what arrived; false when the client is gone. */
static bool receive_request(const jb_http_server_t *server, jb_http_client_t *client) {
  const jb_http_server_config_t *config = server->config;
  char *text = request_buffer(server, client);
  const size_t capacity = config->max_request - client->request_length;
  size_t received = 0u;
  const hal_status_t status =
      config->transport->receive(config->transport_context, client->connection,
                                 text + client->request_length, capacity, &received);
  if (status == HAL_EAGAIN)
    return true;
  if (status != HAL_OK || received > capacity) {
    close_client(server, client);
    return false;
  }
  client->request_length += received;
  text[client->request_length] = '\0';
  if (received > 0u)
    client->last_activity_ms = now_ms(server);
  return true;
}

static bool request_expired(const jb_http_server_t *server, const jb_http_client_t *client) {
  const jb_http_server_config_t *config = server->config;
  const uint32_t now = now_ms(server);
  return expired(now, client->started_ms, config->request_timeout_ms) ||
         (client->request_length == 0u
              ? expired(now, client->started_ms, config->first_byte_timeout_ms)
              : expired(now, client->last_activity_ms, config->idle_timeout_ms));
}

static void poll_client(jb_http_server_t *server, jb_http_client_t *client) {
  const jb_http_server_config_t *config = server->config;
  /* A client may end its side after the request and still wait for the answer. */
  if (client->response_length > 0u) {
    send_response(server, client);
    return;
  }
  if (!config->transport->is_connected(config->transport_context, client->connection)) {
    close_client(server, client);
    return;
  }
  /* Bytes that come after a limit neither extend it nor complete the request.
   * They are read all the same, because a close with unread input would reset
   * the answer. */
  const bool late = request_expired(server, client);
  if (!receive_request(server, client))
    return;
  if (late) {
    answer_with_error(server, client, 408u, "Request Timeout");
    return;
  }
  request_parts_t parts;
  switch (examine_request(request_buffer(server, client), client->request_length,
                          config->max_request, &parts)) {
  case REQUEST_COMPLETE:
    process_request(server, client, &parts);
    break;
  case REQUEST_BAD:
    answer_with_error(server, client, 400u, bad_request);
    break;
  case REQUEST_TOO_LARGE:
    answer_with_error(server, client, 413u, "Payload Too Large");
    break;
  case REQUEST_PENDING:
    break;
  }
}

static jb_http_client_t *free_client(const jb_http_server_t *server) {
  for (size_t i = 0u; i < server->config->max_clients; ++i) {
    if (server->clients[i].connection == NULL)
      return &server->clients[i];
  }
  return NULL;
}

/* A connection that has already ended takes no place, which would refuse a
 * client behind it. The count bounds a poll while such connections keep coming. */
static void accept_clients(const jb_http_server_t *server) {
  const jb_transport_t *transport = server->config->transport;
  void *context = server->config->transport_context;
  for (size_t taken = 0u; taken <= server->config->max_clients; ++taken) {
    void *connection = NULL;
    jb_net_endpoint_t remote = {JB_NET_AF_UNSPEC, {0u}, 0u, 0u, 0u};
    if (transport->accept(context, &connection, &remote) != HAL_OK || connection == NULL)
      return;
    if (!transport->is_connected(context, connection)) {
      transport->close(context, connection);
      continue;
    }
    jb_http_client_t *client = free_client(server);
    if (client == NULL) {
      transport->close(context, connection);
      return;
    }
    client->connection = connection;
    client->remote = remote;
    client->started_ms = now_ms(server);
    request_buffer(server, client)[0] = '\0';
  }
}

void jb_http_server_poll(jb_http_server_t *server) {
  if (server == NULL || server->polling)
    return;
  server->polling = true;
  accept_clients(server);
  for (size_t i = 0u; i < server->config->max_clients; ++i) {
    if (server->clients[i].connection != NULL)
      poll_client(server, &server->clients[i]);
  }
  server->polling = false;
}

const char *jb_http_request_get_header(const jb_http_request_t *request, const char *name) {
  if (request == NULL || name == NULL)
    return NULL;
  for (size_t i = 0u; i < request->header_count; ++i) {
    const jb_http_span_t header = {request->headers[i].name, strlen(request->headers[i].name)};
    if (jb_http_equals(header, name))
      return request->headers[i].value;
  }
  return NULL;
}

const char *jb_http_method_to_string(jb_http_method_t method) {
  switch (method) {
  case JB_HTTP_METHOD_GET:
    return "GET";
  case JB_HTTP_METHOD_HEAD:
    return "HEAD";
  case JB_HTTP_METHOD_POST:
    return "POST";
  case JB_HTTP_METHOD_PUT:
    return "PUT";
  case JB_HTTP_METHOD_DELETE:
    return "DELETE";
  case JB_HTTP_METHOD_OPTIONS:
    return "OPTIONS";
  default:
    return "UNKNOWN";
  }
}

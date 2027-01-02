#ifndef JB_HTTP_INTERNAL_H
#define JB_HTTP_INTERNAL_H

#include "jb/http_server.h"
#include <string.h>

/* The answer is built in the response buffer of its client: header lines,
 * each stored as CR LF name ": " value, at the start and the body at
 * max_response_head. */
struct jb_http_response {
  const jb_http_server_config_t *config;
  char *buffer;
  const char *reason;
  const char *content_type;
  size_t lines_length;
  size_t header_count;
  size_t body_length;
  uint16_t status_code;
};

/* Text without a terminator inside a request. */
typedef struct {
  const char *data;
  size_t length;
} jb_http_span_t;

/* Add count elements of size bytes, never zero, to a total; false when it does
 * not fit. */
static inline bool jb_http_add_size(size_t *total, size_t count, size_t size) {
  if (count > (SIZE_MAX - *total) / size)
    return false;
  *total += count * size;
  return true;
}

static inline bool jb_http_is_pointer_aligned(const void *memory) {
  return memory != NULL && (uintptr_t)memory % JB_ALIGNOF(void *) == 0u;
}

static inline char jb_http_lower(char value) {
  return value >= 'A' && value <= 'Z' ? (char)(value + ('a' - 'A')) : value;
}

/* Compare a span with a string, ignoring ASCII case. */
static inline bool jb_http_equals(jb_http_span_t span, const char *text) {
  for (size_t i = 0u; i < span.length; ++i) {
    if (text[i] == '\0' || jb_http_lower(span.data[i]) != jb_http_lower(text[i]))
      return false;
  }
  return text[span.length] == '\0';
}

static inline bool jb_http_is_blank(char value) { return value == ' ' || value == '\t'; }

static inline jb_http_span_t jb_http_skip(jb_http_span_t span, size_t length) {
  const jb_http_span_t rest = {span.data + length, span.length - length};
  return rest;
}

static inline jb_http_span_t jb_http_trim_right(jb_http_span_t span) {
  while (span.length > 0u && jb_http_is_blank(span.data[span.length - 1u]))
    --span.length;
  return span;
}

static inline jb_http_span_t jb_http_trim(jb_http_span_t span) {
  while (span.length > 0u && jb_http_is_blank(span.data[0]))
    span = jb_http_skip(span, 1u);
  return jb_http_trim_right(span);
}

/* Offset of the first text in a span, or the span length. */
static inline size_t jb_http_find(jb_http_span_t span, const char *text, size_t text_length) {
  for (size_t at = 0u; span.length - at >= text_length; ++at) {
    if (memcmp(span.data + at, text, text_length) == 0)
      return at;
  }
  return span.length;
}

/* Tell whether there is a NUL, or a CR or LF that does not end a line. Another
 * reader could see other headers there (RFC 9110 5.5, RFC 9112 2.2). */
static inline bool jb_http_has_forbidden_byte(const char *head, size_t length) {
  for (size_t i = 0u; i < length; ++i) {
    if (head[i] == '\r' && i + 1u < length && head[i + 1u] == '\n')
      ++i;
    else if (head[i] == '\r' || head[i] == '\n' || head[i] == '\0')
      return true;
  }
  return false;
}

/* Take the next line of a header block, whose last line has no CR LF. */
static inline bool jb_http_next_line(jb_http_span_t *block, jb_http_span_t *line) {
  if (block->length == 0u)
    return false;
  line->data = block->data;
  line->length = jb_http_find(*block, "\r\n", 2u);
  *block = jb_http_skip(*block, line->length);
  if (block->length != 0u)
    *block = jb_http_skip(*block, 2u);
  return true;
}

/* Split a header line at its first colon and trim the blanks around both parts
 * except those before the name. */
static inline bool jb_http_split_header(jb_http_span_t line, jb_http_span_t *name,
                                        jb_http_span_t *value) {
  const size_t colon = jb_http_find(line, ":", 1u);
  if (colon == line.length)
    return false;
  const jb_http_span_t before = {line.data, colon};
  *name = jb_http_trim_right(before);
  *value = jb_http_trim(jb_http_skip(line, colon + 1u));
  return true;
}

static inline bool jb_http_is_header_name(jb_http_span_t name) {
  for (size_t i = 0u; i < name.length; ++i) {
    if (name.data[i] <= ' ' || name.data[i] > '~' || name.data[i] == ':')
      return false;
  }
  return name.length != 0u;
}

/* Split a line that starts with a header name and a colon right behind it.
 * Programs read any other line in different ways (RFC 9112 5.1 and 5.2). */
static inline bool jb_http_read_header(jb_http_span_t line, jb_http_span_t *name,
                                       jb_http_span_t *value) {
  return jb_http_split_header(line, name, value) && jb_http_is_header_name(*name) &&
         line.data[name->length] == ':';
}

static inline bool jb_http_expired(uint32_t now, uint32_t since, uint32_t timeout) {
  return timeout != 0u && (uint32_t)(now - since) >= timeout;
}

static inline bool jb_http_late(uint32_t now, uint32_t start, uint32_t last, bool begun,
                                uint32_t total, uint32_t first, uint32_t idle) {
  return jb_http_expired(now, start, total) ||
         jb_http_expired(now, begun ? last : start, begun ? idle : first);
}

/* Bound work even if clients keep leaving before accept. */
static inline void *jb_http_accept_live(const jb_transport_t *transport, void *context,
                                        size_t *budget, jb_net_endpoint_t *remote,
                                        uint32_t *accepted_ms) {
  while (*budget != 0u) {
    --*budget;
    void *connection = NULL;
    memset(remote, 0, sizeof(*remote));
    if (transport->accept(context, &connection, remote) != HAL_OK || connection == NULL)
      return NULL;
    *accepted_ms = transport->now_ms(context);
    if (transport->is_connected(context, connection))
      return connection;
    transport->close(context, connection);
  }
  return NULL;
}

#endif

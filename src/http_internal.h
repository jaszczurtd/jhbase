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

/* Offset of the first text in a span, or the span length. */
static inline size_t jb_http_find(jb_http_span_t span, const char *text, size_t text_length) {
  for (size_t at = 0u; span.length - at >= text_length; ++at) {
    if (memcmp(span.data + at, text, text_length) == 0)
      return at;
  }
  return span.length;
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
  *value = jb_http_trim_right(jb_http_skip(line, colon + 1u));
  while (value->length > 0u && jb_http_is_blank(value->data[0]))
    *value = jb_http_skip(*value, 1u);
  return true;
}

#endif

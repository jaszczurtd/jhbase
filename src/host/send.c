#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "jb/send.h"
#include "jb/array.h"
#include "jb/filesystem.h"
#include "jb/string.h"
#include "jb/utf8.h"
#include "transfer_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum {
  /* Encoded bytes of one RFC 2047 word, so its line stays below 76 characters. */
  JS_WORD = 52,
  JS_PLAIN_TEXT = 60, /* longer header texts are encoded, because only that folds them */
  JS_ADDRESS = 254,   /* RFC 5321 */
  JS_FIELD = 255,     /* a file name or media type; its header line stays below 998 bytes */
  JS_LOGIN_START = 6, /* bytes compared with a server text */
  JS_ANSWER = 240
};

/* One message on its way. The worker owns the fields until it is done. */
typedef struct {
  jb_transfer_t base;
  struct curl_slist *sender, *recipients, *headers;
  curl_mime *mime;
  const jb_mail_server_t *server; /* for the calling thread; NULL for a POST request */
  bool needs_login, logged_in, login_missing;
  char answer[JS_ANSWER]; /* last refusal of an SMTP server */
  size_t answer_length;
  bool answer_open; /* more lines of the same reply follow */
  char *response;
  size_t response_size, response_capacity;
  bool response_cut;
} js_job_t;

static void js_destroy(jb_transfer_t *base) {
  js_job_t *job = (js_job_t *)base;
  curl_mime_free(job->mime);
  curl_slist_free_all(job->headers);
  curl_slist_free_all(job->recipients);
  curl_slist_free_all(job->sender);
  free(job->response);
  free(job);
}

/* libcurl calls this after TLS and an SMTP login, right before the message or
 * the request: the connection limit ends here. */
static int js_connected(void *context, char *remote_address, char *local_address, int remote_port,
                        int local_port) {
  jb_transfer_t *base = context;
  (void)remote_address;
  (void)local_address;
  (void)remote_port;
  (void)local_port;
  jb_mutex_lock(&base->lock);
  base->connected = true;
  jb_mutex_unlock(&base->lock);
  return CURL_PREREQFUNC_OK;
}

static const jb_transfer_ops_t js_ops = {NULL, NULL, NULL, js_destroy};

static js_job_t *js_create(void) {
  js_job_t *job = calloc(1u, sizeof(*job));
  if (job != NULL && !jb_transfer_init(&job->base, &js_ops)) {
    free(job);
    job = NULL;
  }
  return job;
}

static hal_status_t js_fail(jb_send_result_t *result, hal_status_t status, const char *text) {
  return jb_transfer_fail(result->message, sizeof(result->message), status, text);
}

static bool js_blank(const char *text) { return text == NULL || text[0] == '\0'; }

/* Header text built step by step; the first failure stays. */
typedef struct {
  jb_string_t text;
  hal_status_t status;
} js_text_t;

static void js_text_init(js_text_t *out) {
  memset(out, 0, sizeof(*out));
  out->status = jb_string_init(&out->text, jb_heap_allocator());
}

static void js_add(js_text_t *out, const char *data, size_t length) {
  if (out->status == HAL_OK)
    out->status = jb_string_append(&out->text, data, length);
}

static void js_puts(js_text_t *out, const char *text) { js_add(out, text, strlen(text)); }

/* Valid UTF-8 without control characters other than the allowed ones; in a
 * header they could start another one. */
static bool js_is_text(const char *text, const char *allowed) {
  const size_t length = strlen(text);
  for (size_t offset = 0u, size = 0u; offset < length; offset += size) {
    uint32_t scalar = 0u;
    if (jb_utf8_decode(text + offset, length - offset, &scalar, &size) != HAL_OK)
      return false;
    if (jb_utf8_is_control(scalar) && strchr(allowed, text[offset]) == NULL)
      return false;
  }
  return true;
}

static bool js_is_ascii(const char *text) {
  for (; *text != '\0'; ++text) {
    if ((unsigned char)*text < 0x20u || (unsigned char)*text > 0x7eu)
      return false;
  }
  return true;
}

/* RFC 2047 "Q" words of whole characters, one per line. */
static void js_put_words(js_text_t *out, const char *text) {
  static const char hex[] = "0123456789ABCDEF";
  static const char literal[] =
      "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789!*+-/";
  const size_t length = strlen(text);
  size_t column = 0u;
  js_puts(out, "=?UTF-8?Q?");
  for (size_t offset = 0u; offset < length;) {
    uint32_t scalar = 0u;
    size_t count = 1u, used = 0u;
    char cell[12];
    (void)jb_utf8_decode(text + offset, length - offset, &scalar, &count);
    for (size_t index = 0u; index < count; ++index) {
      const unsigned char byte = (unsigned char)text[offset + index];
      if (strchr(literal, byte) != NULL) {
        cell[used++] = (char)byte;
      } else {
        cell[used++] = '=';
        cell[used++] = hex[byte >> 4u];
        cell[used++] = hex[byte & 0xfu];
      }
    }
    if (column + used > JS_WORD) {
      js_puts(out, "?=\r\n =?UTF-8?Q?");
      column = 0u;
    }
    js_add(out, cell, used);
    column += used;
    offset += count;
  }
  js_puts(out, "?=");
}

static bool js_needs_words(const char *text) {
  return !js_is_ascii(text) || strlen(text) > JS_PLAIN_TEXT || strstr(text, "=?") != NULL;
}

/* A display name: a quoted string or encoded words. */
static void js_put_name(js_text_t *out, const char *name) {
  if (js_needs_words(name)) {
    js_put_words(out, name);
    return;
  }
  js_puts(out, "\"");
  for (; *name != '\0'; ++name) {
    if (*name == '"' || *name == '\\')
      js_puts(out, "\\");
    js_add(out, name, 1u);
  }
  js_puts(out, "\"");
}

/* The text up to closing without its escapes; NULL when closing is missing. */
static const char *js_quoted(js_text_t *out, const char *text, char closing) {
  for (; *text != closing; ++text) {
    if (*text == '\\' && closing == '"')
      ++text;
    if (*text == '\0')
      return NULL;
    js_add(out, text, 1u);
  }
  return text + 1u;
}

static void js_trim(js_text_t *out) {
  if (out->status != HAL_OK)
    return;
  const char *text = jb_string_data(&out->text);
  size_t length = jb_string_size(&out->text);
  while (length > 0u && text[length - 1u] == ' ')
    --length;
  out->status = jb_string_resize(&out->text, length, '\0');
  const size_t leading = strspn(text, " ");
  if (out->status == HAL_OK)
    out->status = jb_string_erase(&out->text, 0u, leading);
}

/* Split one list entry into its display name and address. NULL when the entry
 * is malformed, otherwise the position after it. */
static const char *js_entry(const char *text, js_text_t *name, js_text_t *address) {
  bool bracketed = false;
  while (*text != '\0' && *text != ',') {
    if (*text == '"' && !bracketed) {
      text = js_quoted(name, text + 1u, '"');
    } else if (*text == '<' && !bracketed) {
      text = js_quoted(address, text + 1u, '>');
      bracketed = true;
    } else if (!bracketed) {
      js_add(name, text++, 1u);
    } else if (*text == ' ') {
      ++text;
    } else {
      return NULL;
    }
    if (text == NULL)
      return NULL;
  }
  js_trim(name);
  js_trim(address);
  if (!bracketed) {
    const js_text_t whole = *name;
    *name = *address;
    *address = whole;
  }
  return text;
}

/* user@host, or only the user for a mailbox of the server itself. It fits an
 * SMTP command and a header as it is. */
static bool js_is_address(const char *address) {
  const size_t length = strlen(address), user = strcspn(address, "@");
  const bool local = user == length;
  return user != 0u && length <= JS_ADDRESS &&
         (local || (user + 1u < length && strchr(address + user + 1u, '@') == NULL)) &&
         js_is_ascii(address) && strpbrk(address, " <>(),;\"\\") == NULL;
}

static CURLcode js_append(struct curl_slist **list, const char *text) {
  struct curl_slist *extended = curl_slist_append(*list, text);
  if (extended == NULL)
    return CURLE_OUT_OF_MEMORY;
  *list = extended;
  return CURLE_OK;
}

/* Append one parsed entry to the header text and to the envelope. */
static hal_status_t js_put_entry(js_text_t *header, struct curl_slist **envelope,
                                 const js_text_t *name, const js_text_t *address) {
  if (name->status != HAL_OK || address->status != HAL_OK)
    return HAL_ENOMEM;
  const char *display = jb_string_data(&name->text), *target = jb_string_data(&address->text);
  if (!js_is_address(target))
    return HAL_EINVAL;
  if (*envelope != NULL)
    js_puts(header, ",\r\n ");
  if (display[0] != '\0') {
    js_put_name(header, display);
    js_puts(header, "\r\n <");
  }
  js_puts(header, target);
  if (display[0] != '\0')
    js_puts(header, ">");
  return js_append(envelope, target) == CURLE_OK ? HAL_OK : HAL_ENOMEM;
}

/* Parse a comma-separated list into a header line and the envelope. */
static hal_status_t js_addresses(js_job_t *job, const char *header_name, const char *list,
                                 struct curl_slist **envelope) {
  js_text_t header;
  js_text_init(&header);
  js_puts(&header, header_name);
  hal_status_t status = HAL_OK;
  static const char separators[] = " ,";
  const char *text = list + strspn(list, separators);
  while (status == HAL_OK && *text != '\0') {
    js_text_t name, address;
    js_text_init(&name);
    js_text_init(&address);
    text = js_entry(text, &name, &address);
    status = text == NULL ? HAL_EINVAL : js_put_entry(&header, envelope, &name, &address);
    jb_string_destroy(&name.text);
    jb_string_destroy(&address.text);
    if (text != NULL)
      text += strspn(text, separators);
  }
  if (status == HAL_OK && *envelope == NULL)
    status = HAL_EINVAL;
  if (status == HAL_OK && (header.status != HAL_OK ||
                           js_append(&job->headers, jb_string_data(&header.text)) != CURLE_OK))
    status = HAL_ENOMEM;
  jb_string_destroy(&header.text);
  return status;
}

/* RFC 5322 date in UTC, whatever the locale. */
static CURLcode js_put_date(js_job_t *job) {
  static const char days[][4] = {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"};
  static const char months[][4] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                   "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
  const time_t now = time(NULL);
  struct tm utc;
#ifdef _WIN32
  if (gmtime_s(&utc, &now) != 0)
#else
  if (gmtime_r(&now, &utc) == NULL)
#endif
    return CURLE_OK; /* the first server adds a missing date */
  char line[96];
  (void)snprintf(line, sizeof(line), "Date: %s, %02d %s %04d %02d:%02d:%02d +0000",
                 days[utc.tm_wday % 7], utc.tm_mday, months[utc.tm_mon % 12], utc.tm_year + 1900,
                 utc.tm_hour, utc.tm_min, utc.tm_sec);
  return js_append(&job->headers, line);
}

static CURLcode js_put_subject(js_job_t *job, const char *subject) {
  js_text_t header;
  js_text_init(&header);
  js_puts(&header, "Subject: ");
  if (js_needs_words(subject))
    js_put_words(&header, subject);
  else
    js_puts(&header, subject);
  const CURLcode code = header.status == HAL_OK
                            ? js_append(&job->headers, jb_string_data(&header.text))
                            : CURLE_OUT_OF_MEMORY;
  jb_string_destroy(&header.text);
  return code;
}

static CURLcode js_add_part(js_job_t *job, const char *name, const char *type, const char *encoder,
                            const void *data, size_t size) {
  curl_mimepart *part = curl_mime_addpart(job->mime);
  if (part == NULL)
    return CURLE_OUT_OF_MEMORY;
  CURLcode code = curl_mime_data(part, size != 0u ? data : "", size);
  if (code == CURLE_OK)
    code = curl_mime_type(part, type);
  if (code == CURLE_OK)
    code = curl_mime_encoder(part, encoder);
  if (code == CURLE_OK && name != NULL)
    code = curl_mime_filename(part, name);
  return code;
}

/* The body with CRLF line ends, which the quoted-printable encoder keeps. */
static CURLcode js_add_body(js_job_t *job, const char *body) {
  js_text_t text;
  js_text_init(&text);
  while (*body != '\0') {
    const size_t line = strcspn(body, "\r\n");
    js_add(&text, body, line);
    body += line;
    if (*body == '\0')
      break;
    js_puts(&text, "\r\n");
    body += body[0] == '\r' && body[1] == '\n' ? 2 : 1;
  }
  const CURLcode code =
      text.status == HAL_OK
          ? js_add_part(job, NULL, "text/plain; charset=utf-8", "quoted-printable",
                        jb_string_data(&text.text), jb_string_size(&text.text))
          : CURLE_OUT_OF_MEMORY;
  jb_string_destroy(&text.text);
  return code;
}

static CURLcode js_add_parts(js_job_t *job, const jb_mail_t *mail) {
  job->mime = curl_mime_init(job->base.handle);
  if (job->mime == NULL)
    return CURLE_OUT_OF_MEMORY;
  CURLcode code = js_add_body(job, mail->body);
  for (size_t index = 0u; code == CURLE_OK && index < mail->attachment_count; ++index) {
    const jb_mail_attachment_t *file = &mail->attachments[index];
    code =
        js_add_part(job, file->name, file->type != NULL ? file->type : "application/octet-stream",
                    "base64", file->data, file->size);
  }
  return code;
}

/* Keep the refusal text of the server and guard the login: libcurl sends
 * without one when the server offers no mechanism it knows. */
// cppcheck-suppress constParameterCallback
static size_t js_answer(char *data, size_t size, size_t count, void *context) {
  js_job_t *job = context;
  const size_t length = size * count;
  char line[JS_ANSWER];
  size_t used = length < sizeof(line) ? length : sizeof(line) - 1u;
  memcpy(line, data, used);
  while (used > 0u && (line[used - 1u] == '\r' || line[used - 1u] == '\n'))
    --used;
  line[used] = '\0';
  if (strncmp(line, "235", 3u) == 0)
    job->logged_in = true;
  if (strncmp(line, "354", 3u) == 0 && job->needs_login && !job->logged_in) {
    job->login_missing = true;
    return CURL_WRITEFUNC_ERROR;
  }
  if (line[0] != '4' && line[0] != '5')
    return length;
  if (!job->answer_open)
    job->answer_length = 0u;
  /* Later lines of one reply repeat its code. */
  const char *text = job->answer_open && used > 4u ? line + 3u : line;
  const int written = snprintf(job->answer + job->answer_length,
                               sizeof(job->answer) - job->answer_length, "%s", text);
  if (written > 0)
    job->answer_length = strlen(job->answer);
  job->answer_open = used > 3u && line[3] == '-';
  return length;
}

// cppcheck-suppress constParameterCallback
static size_t js_response(char *data, size_t size, size_t count, void *context) {
  js_job_t *job = context;
  const size_t length = size * count;
  const size_t room = job->response_capacity - job->response_size;
  const size_t kept = length < room ? length : room;
  if (kept != 0u)
    memcpy(job->response + job->response_size, data, kept);
  job->response_size += kept;
  if (length > room)
    job->response_cut = true;
  return length;
}

/* smtp://host:port/client name; the parts are checked by libcurl. */
static CURLUcode js_mail_url(const jb_mail_server_t *server, char **url) {
  char port[8];
  (void)snprintf(port, sizeof(port), "%u", (unsigned)server->port);
  CURLU *parts = curl_url();
  if (parts == NULL)
    return CURLUE_OUT_OF_MEMORY;
  CURLUcode code =
      curl_url_set(parts, CURLUPART_SCHEME, server->security == JB_MAIL_TLS ? "smtps" : "smtp", 0u);
  if (code == CURLUE_OK)
    code = curl_url_set(parts, CURLUPART_HOST, server->host, 0u);
  if (code == CURLUE_OK)
    code = curl_url_set(parts, CURLUPART_PORT, port, 0u);
  if (code == CURLUE_OK)
    code = curl_url_set(parts, CURLUPART_PATH, "/[127.0.0.1]", CURLU_URLENCODE);
  if (code == CURLUE_OK)
    code = curl_url_get(parts, CURLUPART_URL, url, 0u);
  curl_url_cleanup(parts);
  return code;
}

static jb_transfer_common_t js_common(const char *url, const char *protocols,
                                      const jb_send_options_t *options) {
  const jb_transfer_common_t common = {.url = url,
                                       .protocols = protocols,
                                       .ca_file = options->ca_file,
                                       .connect_timeout_ms = options->connect_timeout_ms,
                                       .keep_error_text = true};
  return common;
}

static CURLcode js_configure(js_job_t *job, const jb_transfer_common_t *common) {
  CURLcode code = jb_transfer_configure(&job->base, common);
  if (code == CURLE_OK)
    code = curl_easy_setopt(job->base.handle, CURLOPT_PREREQFUNCTION, js_connected);
  return jb_transfer_set_pointer(job->base.handle, CURLOPT_PREREQDATA, &job->base, code);
}

static CURLcode js_configure_mail(js_job_t *job, const char *url, const jb_mail_server_t *server,
                                  const jb_mail_t *mail, const jb_send_options_t *options) {
  CURL *handle = job->base.handle;
  const jb_transfer_common_t common =
      js_common(url, server->security == JB_MAIL_TLS ? "smtps" : "smtp", options);
  CURLcode code = js_configure(job, &common);
  code = jb_transfer_set_long(
      handle, CURLOPT_USE_SSL,
      server->security == JB_MAIL_STARTTLS ? CURLUSESSL_ALL : CURLUSESSL_NONE, code);
  code = jb_transfer_set_text(handle, CURLOPT_PROXY, "", code);
  /* A server may think longer than libcurl's default about a message. */
  code = jb_transfer_set_long(handle, CURLOPT_SERVER_RESPONSE_TIMEOUT_MS,
                              jb_transfer_long_value(options->timeout_ms), code);
  job->server = server;
  job->needs_login = !js_blank(server->user);
  if (job->needs_login) {
    code = jb_transfer_set_long(handle, CURLOPT_SASL_IR, 1L, code);
    code = jb_transfer_set_text(handle, CURLOPT_USERNAME, server->user, code);
    code = jb_transfer_set_text(handle, CURLOPT_PASSWORD,
                                server->password != NULL ? server->password : "", code);
  }
  code = jb_transfer_set_text(handle, CURLOPT_MAIL_FROM, job->sender->data, code);
  code = jb_transfer_set_pointer(handle, CURLOPT_MAIL_RCPT, job->recipients, code);
  code = jb_transfer_set_long(handle, CURLOPT_MAIL_RCPT_ALLOWFAILS,
                              mail->allow_refused_recipients ? 1L : 0L, code);
  code = jb_transfer_set_pointer(handle, CURLOPT_HTTPHEADER, job->headers, code);
  code = jb_transfer_set_pointer(handle, CURLOPT_MIMEPOST, job->mime, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, js_answer);
  return jb_transfer_set_pointer(handle, CURLOPT_HEADERDATA, job, code);
}

static CURLcode js_configure_post(js_job_t *job, const jb_https_post_t *request,
                                  const jb_send_options_t *options) {
  CURL *handle = job->base.handle;
  jb_transfer_common_t common = js_common(request->url, "https", options);
  /* The error buffer can quote a malformed proxy URL including credentials. */
  common.keep_error_text = !request->use_proxy_environment;
  CURLcode code = js_configure(job, &common);
  if (!request->use_proxy_environment)
    code = jb_transfer_set_text(handle, CURLOPT_PROXY, "", code);
  code = jb_transfer_set_long(handle, CURLOPT_FOLLOWLOCATION, 0L, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_POSTFIELDSIZE_LARGE, (curl_off_t)request->body_size);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_COPYPOSTFIELDS,
                            request->body_size != 0u ? request->body : "");
  code = jb_transfer_set_pointer(handle, CURLOPT_HTTPHEADER, job->headers, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, js_response);
  return jb_transfer_set_pointer(handle, CURLOPT_WRITEDATA, job, code);
}

/* A refusal by the SMTP server decides over the general status of its libcurl code. */
static hal_status_t js_mail_status(const jb_transfer_t *base, hal_status_t status) {
  static const CURLcode refusals[] = {CURLE_SEND_ERROR, CURLE_WEIRD_SERVER_REPLY,
                                      CURLE_REMOTE_ACCESS_DENIED, CURLE_USE_SSL_FAILED,
                                      CURLE_LOGIN_DENIED};
  const long reply = base->reply;
  bool refused = false;
  for (size_t index = 0u; index < COUNTOF(refusals); ++index)
    refused = refused || base->code == refusals[index];
  if (!refused || reply < 400)
    return status;
  if (reply < 500)
    return HAL_EAGAIN;
  if (reply == 530 || reply == 534 || reply == 535 || reply == 538)
    return HAL_EAUTH;
  return base->code == CURLE_LOGIN_DENIED ? HAL_EAUTH : HAL_EPROTO;
}

static hal_status_t js_status(const js_job_t *job) {
  const jb_transfer_t *base = &job->base;
  bool transient = false;
  const hal_status_t status = jb_transfer_status(base, &transient);
  if (job->login_missing)
    return HAL_EAUTH;
  if (job->server != NULL)
    return js_mail_status(base, status);
  return base->code == CURLE_OK && base->reply / 100 != 2
             ? jb_transfer_http_status(base->reply, &transient)
             : status;
}

/* Tell whether text has the Base64 form, without padding, of at most
 * JS_LOGIN_START bytes. */
static bool js_contains_base64(const char *text, const char *data, size_t length) {
  static const char digits[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  char encoded[JS_LOGIN_START * 4 / 3 + 1];
  size_t used = 0u;
  unsigned bits = 0u, count = 0u;
  for (size_t index = 0u; index < length; ++index) {
    bits = bits << 8u | (unsigned char)data[index];
    for (count += 8u; count >= 6u; ++used) {
      count -= 6u;
      encoded[used] = digits[bits >> count & 63u];
    }
  }
  if (count != 0u)
    encoded[used++] = digits[bits << (6u - count) & 63u];
  encoded[used] = '\0';
  return strstr(text, encoded) != NULL;
}

/* Tell whether a server text repeats the password: as it is, or the start of
 * what AUTH PLAIN or AUTH LOGIN sends. */
static bool js_repeats_login(const char *text, const jb_mail_server_t *server) {
  if (server == NULL || js_blank(server->user) || js_blank(server->password))
    return false;
  char start[JS_LOGIN_START + 1] = "";
  const size_t password = strlen(server->password);
  const int sent =
      snprintf(start + 1, sizeof(start) - 1u, "%s%c%s", server->user, '\0', server->password);
  return strstr(text, server->password) != NULL ||
         js_contains_base64(text, server->password,
                            password < JS_LOGIN_START ? password : JS_LOGIN_START) ||
         js_contains_base64(text, start,
                            sent < JS_LOGIN_START ? (size_t)sent + 1u : JS_LOGIN_START);
}

/* The reason of libcurl, followed by what the server answered. */
static hal_status_t js_explain(const js_job_t *job, hal_status_t status, jb_send_result_t *result) {
  const jb_transfer_t *base = &job->base;
  const char *reason = base->error[0] != '\0' ? base->error : curl_easy_strerror(base->code);
  const char *answer = job->answer;
  if (js_repeats_login(answer, job->server))
    answer = "the reply repeats the login";
  if (job->login_missing)
    reason = "the server offers no supported login";
  else if (jb_transfer_proxy_refused(base))
    reason = "the proxy refused the connection";
  else if (base->code == CURLE_OK)
    reason = "the server refused the request";
  char text[CURL_ERROR_SIZE + JS_ANSWER + 4];
  const bool refused = base->reply >= 400 && answer[0] != '\0';
  (void)snprintf(text, sizeof(text), "%s%s%s", reason, refused ? ": " : "", refused ? answer : "");
  return js_fail(result, status, text);
}

/* The result of a finished worker. */
static hal_status_t js_finish(const js_job_t *job, const jb_transfer_stop_t *stop,
                              jb_send_result_t *result) {
  const jb_transfer_t *base = &job->base;
  result->reply = jb_transfer_reply(jb_transfer_proxy_refused(base) ? base->proxy : base->reply);
  result->transfer_error = (int32_t)base->code;
  const hal_status_t status = js_status(job);
  /* A stop request that came too late changes nothing. */
  if (status == HAL_OK)
    return HAL_OK;
  if (base->code == CURLE_ABORTED_BY_CALLBACK && stop->status != HAL_OK)
    return stop->status;
  return js_explain(job, status, result);
}

static void js_store_response(const js_job_t *job, const jb_https_post_t *request,
                              jb_send_result_t *result) {
  if (request == NULL || request->response == NULL)
    return;
  if (job->response_size != 0u)
    memcpy(request->response, job->response, job->response_size);
  result->response_size = job->response_size;
  result->response_cut = job->response_cut;
}

/* The limits of a call that began at entered_ms. */
static jb_transfer_watch_t js_watch(const jb_send_options_t *options, uint64_t entered_ms) {
  const jb_transfer_watch_t watch = {.deadline = entered_ms + options->timeout_ms,
                                     .connect_timeout_ms = options->connect_timeout_ms,
                                     .canceled = options->canceled,
                                     .context = options->context};
  return watch;
}

/* Run a configured transfer to its end; consumes job. request is NULL for mail. */
static hal_status_t js_run(js_job_t *job, CURLcode configured, const jb_https_post_t *request,
                           const jb_transfer_watch_t *watch, jb_send_result_t *result) {
  hal_status_t status = HAL_OK;
  if (configured != CURLE_OK) {
    result->transfer_error = (int32_t)configured;
    status = js_fail(result, jb_transfer_option_status(configured), curl_easy_strerror(configured));
  } else {
    status = jb_transfer_start(&job->base, watch);
    if (status != HAL_OK)
      (void)js_fail(result, status, jb_transfer_problem(status));
  }
  if (status != HAL_OK) {
    jb_transfer_discard(&job->base);
    return status;
  }
  jb_transfer_stop_t stop;
  if (jb_transfer_watch(&job->base, watch, &stop)) {
    js_store_response(job, request, result);
    status = js_finish(job, &stop, result);
  } else {
    status = stop.status;
  }
  jb_transfer_release(&job->base);
  if (result->message[0] == '\0' && status != HAL_OK)
    (void)js_fail(result, status, jb_transfer_problem(status));
  return status;
}

static bool js_options_valid(const jb_send_options_t *options) {
  return options != NULL && options->connect_timeout_ms != 0u && options->timeout_ms != 0u;
}

/* Text of a header line that nothing folds. */
static bool js_is_field(const char *text) {
  return !js_blank(text) && strlen(text) <= JS_FIELD && js_is_ascii(text);
}

static const char *js_check_attachments(const jb_mail_t *mail) {
  if (mail->attachment_count != 0u && mail->attachments == NULL)
    return "invalid arguments";
  for (size_t index = 0u; index < mail->attachment_count; ++index) {
    const jb_mail_attachment_t *file = &mail->attachments[index];
    if (!js_is_field(file->name) || (file->type != NULL && !js_is_field(file->type)) ||
        (file->data == NULL && file->size != 0u))
      return "invalid attachment";
  }
  return NULL;
}

/* NULL, or what is wrong with a message before any network access. */
static const char *js_check_mail(const jb_mail_t *mail) {
  if (mail == NULL || mail->from == NULL || mail->to == NULL || mail->subject == NULL ||
      mail->body == NULL)
    return "invalid arguments";
  if (!js_is_text(mail->subject, ""))
    return "invalid subject";
  if (!js_is_text(mail->body, "\r\n\t"))
    return "invalid body";
  if (!js_is_text(mail->from, "") || !js_is_text(mail->to, ""))
    return "invalid address";
  return js_check_attachments(mail);
}

/* Headers and envelope of the message. */
static hal_status_t js_prepare_mail(js_job_t *job, const jb_mail_t *mail,
                                    jb_send_result_t *result) {
  hal_status_t status = js_addresses(job, "From: ", mail->from, &job->sender);
  if (status == HAL_OK && job->sender->next != NULL)
    status = HAL_EINVAL;
  if (status != HAL_OK)
    return js_fail(result, status,
                   status == HAL_EINVAL ? "invalid sender address" : "out of memory");
  status = js_addresses(job, "To: ", mail->to, &job->recipients);
  if (status != HAL_OK)
    return js_fail(result, status,
                   status == HAL_EINVAL ? "invalid recipient address" : "out of memory");
  if (js_put_subject(job, mail->subject) != CURLE_OK || js_put_date(job) != CURLE_OK ||
      js_add_parts(job, mail) != CURLE_OK)
    return js_fail(result, HAL_ENOMEM, "out of memory");
  return HAL_OK;
}

hal_status_t jb_mail_send(const jb_mail_server_t *server, const jb_mail_t *mail,
                          const jb_send_options_t *options, jb_send_result_t *result) {
  if (result == NULL)
    return HAL_EINVAL;
  const uint64_t entered = jb_monotonic_ms();
  memset(result, 0, sizeof(*result));
  if (server == NULL || js_blank(server->host) || server->port == 0u ||
      (unsigned)server->security > (unsigned)JB_MAIL_PLAINTEXT || !js_options_valid(options))
    return js_fail(result, HAL_EINVAL, "invalid arguments");
  const char *problem = js_check_mail(mail);
  if (problem != NULL)
    return js_fail(result, HAL_EINVAL, problem);
  const jb_transfer_watch_t watch = js_watch(options, entered);
  char *url = NULL;
  const CURLUcode parsed = js_mail_url(server, &url);
  if (parsed != CURLUE_OK)
    return js_fail(result, parsed == CURLUE_OUT_OF_MEMORY ? HAL_ENOMEM : HAL_EINVAL,
                   curl_url_strerror(parsed));
  js_job_t *job = js_create();
  hal_status_t status = job != NULL ? js_prepare_mail(job, mail, result)
                                    : js_fail(result, HAL_ENOMEM, "out of memory");
  if (status == HAL_OK)
    status = js_run(job, js_configure_mail(job, url, server, mail, options), NULL, &watch, result);
  else if (job != NULL)
    jb_transfer_discard(&job->base);
  curl_free(url);
  return status;
}

static CURLcode js_prepare_post(js_job_t *job, const jb_https_post_t *request) {
  js_text_t header;
  js_text_init(&header);
  js_puts(&header, "Content-Type: ");
  js_puts(&header, request->content_type);
  CURLcode code = header.status == HAL_OK ? js_append(&job->headers, jb_string_data(&header.text))
                                          : CURLE_OUT_OF_MEMORY;
  jb_string_destroy(&header.text);
  /* An abandoned worker keeps writing, so it gets a buffer of its own. */
  if (code == CURLE_OK && request->response != NULL && request->response_capacity > 1u) {
    job->response_capacity = request->response_capacity - 1u;
    job->response = malloc(job->response_capacity);
    if (job->response == NULL)
      code = CURLE_OUT_OF_MEMORY;
  }
  return code;
}

static hal_status_t js_post(const jb_https_post_t *request, const jb_send_options_t *options,
                            const jb_transfer_watch_t *watch, jb_send_result_t *result) {
  const hal_status_t status =
      jb_transfer_check_https(request->url, result->message, sizeof(result->message));
  if (status != HAL_OK)
    return status;
  js_job_t *job = js_create();
  if (job == NULL)
    return js_fail(result, HAL_ENOMEM, "out of memory");
  CURLcode code = js_prepare_post(job, request);
  if (code == CURLE_OK)
    code = js_configure_post(job, request, options);
  return js_run(job, code, request, watch, result);
}

hal_status_t jb_https_post(const jb_https_post_t *request, const jb_send_options_t *options,
                           jb_send_result_t *result) {
  if (result == NULL)
    return HAL_EINVAL;
  const uint64_t entered = jb_monotonic_ms();
  memset(result, 0, sizeof(*result));
  if (request == NULL || request->url == NULL || js_blank(request->content_type) ||
      !js_is_ascii(request->content_type) || (request->body == NULL && request->body_size != 0u) ||
      (request->response == NULL) != (request->response_capacity == 0u) ||
      !js_options_valid(options))
    return js_fail(result, HAL_EINVAL, "invalid arguments");
  const jb_transfer_watch_t watch = js_watch(options, entered);
  const hal_status_t status = js_post(request, options, &watch, result);
  /* Only now: the request may use the same memory. */
  if (request->response != NULL)
    request->response[result->response_size] = '\0';
  return status;
}

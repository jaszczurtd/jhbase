#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "mail_fixture.h"
#include "fixture_socket.h"
#include "jb/filesystem.h"
#include "jb/string.h"
#include "jb/thread.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef JB_TEST_TLS
#include <openssl/ssl.h>
#endif

enum { MF_LINE = 4096 };

struct mf_server {
  mf_options_t options;
  jb_mutex_t lock;
  jb_thread_t thread;
  bool stop;
  jb_string_t record;
  hf_socket_t listener;
  uint16_t port;
#ifdef JB_TEST_TLS
  SSL_CTX *context;
#endif
};

/* One accepted client. */
typedef struct {
  mf_server_t *server;
  hf_socket_t socket;
#ifdef JB_TEST_TLS
  SSL *tls;
#endif
  char pending[MF_LINE];
  size_t used;
} mf_client_t;

static bool mf_stopping(mf_server_t *server) {
  jb_mutex_lock(&server->lock);
  const bool stop = server->stop;
  jb_mutex_unlock(&server->lock);
  return stop;
}

static void mf_note(mf_server_t *server, const char *data, size_t length) {
  jb_mutex_lock(&server->lock);
  (void)jb_string_append(&server->record, data, length);
  jb_mutex_unlock(&server->lock);
}

static bool mf_secure(mf_client_t *client) {
#ifdef JB_TEST_TLS
  client->tls = SSL_new(client->server->context);
  if (client->tls == NULL || SSL_set_fd(client->tls, client->socket) != 1 ||
      SSL_accept(client->tls) != 1)
    return false;
  mf_note(client->server, "[TLS]\n", 6u);
  return true;
#else
  (void)client;
  return false;
#endif
}

static bool mf_readable(mf_client_t *client) {
#ifdef JB_TEST_TLS
  if (client->tls != NULL && SSL_pending(client->tls) > 0)
    return true;
#endif
  bool ready = false, unused = false;
  return hf_wait(client->socket, HF_NO_SOCKET, &ready, &unused) != 0;
}

/* Read more bytes behind the pending ones; false at the end or on a stop. */
static bool mf_fill(mf_client_t *client) {
  while (!mf_stopping(client->server)) {
    if (!mf_readable(client))
      continue;
    char *target = client->pending + client->used;
    const size_t room = sizeof(client->pending) - 1u - client->used;
    long count = 0;
#ifdef JB_TEST_TLS
    if (client->tls != NULL)
      count = SSL_read(client->tls, target, (int)room);
    else
#endif
      count = hf_recv(client->socket, target, room);
    if (count <= 0)
      return false;
    mf_note(client->server, target, (size_t)count);
    client->used += (size_t)count;
    client->pending[client->used] = '\0';
    return true;
  }
  return false;
}

static void mf_drop(mf_client_t *client, size_t count) {
  client->used -= count;
  memmove(client->pending, client->pending + count, client->used + 1u);
}

/* Record and discard everything until the client leaves. */
static void mf_hold(mf_client_t *client) {
  do {
    mf_drop(client, client->used);
  } while (mf_fill(client));
}

static bool mf_send(mf_client_t *client, const char *text) {
#ifdef JB_TEST_TLS
  if (client->tls != NULL)
    return SSL_write(client->tls, text, (int)strlen(text)) > 0;
#endif
  return hf_send_all(client->socket, text, strlen(text));
}

/* Take one line without its end. */
static bool mf_line(mf_client_t *client, char *line) {
  const char *end = NULL;
  while ((end = strstr(client->pending, "\r\n")) == NULL) {
    if (client->used + 1u >= sizeof(client->pending) || !mf_fill(client))
      return false;
  }
  const size_t length = (size_t)(end - client->pending);
  memcpy(line, client->pending, length);
  line[length] = '\0';
  mf_drop(client, length + 2u);
  return true;
}

static const mf_rule_t *mf_rule(const mf_client_t *client, const char *command) {
  const mf_options_t *options = &client->server->options;
  for (size_t index = 0; index < options->rule_count; ++index) {
    const char *expected = options->rules[index].command;
    if (expected[0] == '\0' ? command[0] == '\0'
                            : strncmp(command, expected, strlen(expected)) == 0)
      return &options->rules[index];
  }
  return NULL;
}

/* Answer by rule or with the usual reply; false when the session is over. */
static bool mf_reply(mf_client_t *client, const char *command, const char *usual) {
  const mf_rule_t *rule = mf_rule(client, command);
  if (rule != NULL && rule->reply == NULL) {
    mf_hold(client);
    return false;
  }
  return mf_send(client, rule != NULL ? rule->reply : usual) && mf_send(client, "\r\n");
}

static bool mf_hello(mf_client_t *client) {
  const mf_options_t *options = &client->server->options;
  char reply[1024];
  bool offer = options->security == MF_STARTTLS;
#ifdef JB_TEST_TLS
  offer = offer && client->tls == NULL;
#endif
  (void)snprintf(reply, sizeof(reply), "250-mail.test\r\n%s%s250 SIZE 10000000",
                 options->capabilities != NULL ? options->capabilities : "",
                 offer ? "250-STARTTLS\r\n" : "");
  return mf_reply(client, "EHLO", reply);
}

static bool mf_message(mf_client_t *client) {
  char line[MF_LINE];
  if (!mf_reply(client, "DATA", "354 end with a dot"))
    return false;
  const mf_rule_t *rule = mf_rule(client, "DATA");
  if (rule != NULL && strncmp(rule->reply, "354", 3u) != 0)
    return true;
  do {
    if (!mf_line(client, line))
      return false;
  } while (strcmp(line, ".") != 0);
  return mf_reply(client, ".", "250 2.0.0 queued");
}

static bool mf_command(mf_client_t *client, const char *line) {
  if (strncmp(line, "EHLO", 4u) == 0)
    return mf_hello(client);
  if (strcmp(line, "STARTTLS") == 0)
    return mf_reply(client, line, "220 go ahead") && mf_secure(client);
  if (strncmp(line, "AUTH", 4u) == 0)
    return mf_reply(client, line, "235 2.7.0 accepted");
  if (strcmp(line, "DATA") == 0)
    return mf_message(client);
  if (strcmp(line, "QUIT") == 0) {
    (void)mf_reply(client, line, "221 2.0.0 bye");
    return false;
  }
  return mf_reply(client, line, "250 2.0.0 ok");
}

static void mf_mail(mf_client_t *client) {
  char line[MF_LINE];
  bool open = mf_reply(client, "", "220 mail.test ESMTP");
  while (open && mf_line(client, line))
    open = mf_command(client, line);
}

static void mf_http(mf_client_t *client, const char *response) {
  char line[MF_LINE];
  size_t body = 0u;
  while (mf_line(client, line) && line[0] != '\0') {
    static const char length[] = "Content-Length: ";
    if (strncmp(line, length, sizeof(length) - 1u) == 0)
      body = (size_t)strtoul(line + sizeof(length) - 1u, NULL, 10);
  }
  while (body > client->used) {
    body -= client->used;
    mf_drop(client, client->used);
    if (!mf_fill(client))
      return;
  }
  if (response[0] == '\0')
    mf_hold(client);
  else
    (void)mf_send(client, response);
}

static void mf_serve(mf_server_t *server, hf_socket_t socket) {
  mf_client_t client;
  memset(&client, 0, sizeof(client));
  client.server = server;
  client.socket = socket;
  if (server->options.security != MF_TLS || mf_secure(&client)) {
    if (server->options.http_response != NULL)
      mf_http(&client, server->options.http_response);
    else
      mf_mail(&client);
  }
#ifdef JB_TEST_TLS
  if (client.tls != NULL)
    (void)SSL_shutdown(client.tls);
  SSL_free(client.tls);
#endif
  hf_close(socket);
  mf_note(server, "[end]\n", 6u);
}

static void mf_run(void *context) {
  mf_server_t *server = context;
  while (!mf_stopping(server)) {
    bool ready = false, unused = false;
    if (hf_wait(server->listener, HF_NO_SOCKET, &ready, &unused) <= 0 || !ready)
      continue;
    const hf_socket_t socket = hf_accept(server->listener);
    if (socket != HF_NO_SOCKET)
      mf_serve(server, socket);
  }
}

static bool mf_prepare_tls(mf_server_t *server) {
  const mf_options_t *options = &server->options;
  if (options->security == MF_PLAINTEXT)
    return true;
#ifdef JB_TEST_TLS
  server->context = SSL_CTX_new(TLS_server_method());
  return server->context != NULL &&
         SSL_CTX_use_certificate_file(server->context, options->certificate, SSL_FILETYPE_PEM) ==
             1 &&
         SSL_CTX_use_PrivateKey_file(server->context, options->key, SSL_FILETYPE_PEM) == 1;
#else
  return false;
#endif
}

static void mf_free(mf_server_t *server) {
#ifdef JB_TEST_TLS
  SSL_CTX_free(server->context);
#endif
  if (server->listener != HF_NO_SOCKET)
    hf_close(server->listener);
  jb_string_destroy(&server->record);
  jb_mutex_destroy(&server->lock);
  free(server);
}

mf_server_t *mf_start(const mf_options_t *options) {
  mf_server_t *server = calloc(1u, sizeof(*server));
  if (server == NULL)
    return NULL;
  server->options = *options;
  server->listener = hf_listen(&server->port);
  (void)jb_mutex_init(&server->lock);
  if (server->listener == HF_NO_SOCKET ||
      jb_string_init(&server->record, jb_heap_allocator()) != HAL_OK || !mf_prepare_tls(server) ||
      jb_thread_start(&server->thread, mf_run, server) != HAL_OK) {
    mf_free(server);
    return NULL;
  }
  return server;
}

uint16_t mf_port(const mf_server_t *server) { return server->port; }

void mf_record(mf_server_t *server, char *out, size_t capacity) {
  jb_mutex_lock(&server->lock);
  const size_t size = jb_string_size(&server->record);
  const size_t length = size < capacity ? size : capacity - 1u;
  memcpy(out, jb_string_data(&server->record), length);
  out[length] = '\0';
  jb_mutex_unlock(&server->lock);
}

void mf_stop(mf_server_t **server) {
  mf_server_t *owned = *server;
  *server = NULL;
  if (owned == NULL)
    return;
  jb_mutex_lock(&owned->lock);
  owned->stop = true;
  jb_mutex_unlock(&owned->lock);
  jb_thread_join(&owned->thread);
  mf_free(owned);
}

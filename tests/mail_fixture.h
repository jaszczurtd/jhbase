#ifndef JB_MAIL_FIXTURE_H
#define JB_MAIL_FIXTURE_H
/* One local SMTP or HTTPS server on 127.0.0.1 that accepts everything, except
 * where a rule says otherwise, and records what the client sent. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct mf_server mf_server_t;

typedef enum { MF_PLAINTEXT = 0, MF_STARTTLS, MF_TLS } mf_security_t;

/* Reply to a client line that starts with command; "." is the end of a
 * message and "" the new connection. A NULL reply keeps silent and connected. */
typedef struct {
  const char *command, *reply;
} mf_rule_t;

typedef struct {
  mf_security_t security;   /* the TLS modes need JB_TEST_TLS */
  const char *certificate;  /* PEM file of the TLS modes */
  const char *key;          /* PEM file of the TLS modes */
  const char *capabilities; /* complete EHLO lines such as "250-AUTH PLAIN\r\n"; may be NULL */
  const mf_rule_t *rules;   /* replies without their line end */
  size_t rule_count;
  const char *http_response; /* not NULL: an HTTP server that sends these bytes; "" is silent */
} mf_options_t;

/* NULL when the server cannot start. Texts and rules must outlive it. */
mf_server_t *mf_start(const mf_options_t *options);
uint16_t mf_port(const mf_server_t *server);
/* Copy the recorded bytes, cut to capacity. "[TLS]" marks a finished handshake
 * and "[end]" the end of a connection. */
void mf_record(mf_server_t *server, char *out, size_t capacity);
void mf_stop(mf_server_t **server);
#endif

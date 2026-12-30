#ifndef JB_SEND_H
#define JB_SEND_H

/** @file send.h
 * Mail over SMTP and HTTPS POST on Linux and Windows, for host programs that
 * report their result. Enable JHBASE_HOST, JHBASE_DOWNLOAD and JHBASE_SEND,
 * then link jb::send. Call jb_download_global_init and
 * jb_download_global_cleanup of jb/download.h around the use of this header.
 *
 * TLS always verifies the certificate and the host name. libcurl runs each
 * call on a worker thread, while cancellation and the time limits stay on the
 * calling thread. A worker held by a blocking system call is abandoned, as for
 * downloads, so the call returns within about 0.3 s after a limit. Only the
 * start of the thread, before anything is sent, can last longer on a stalled
 * system. Independent calls may run concurrently.
 *
 * A call sends once and never retries. After HAL_ETIMEOUT, HAL_ECANCELED or a
 * lost connection the receiver may still have accepted the message.
 */
#include "jb/cancel.h"
#include "jb/status.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Byte size of the text in jb_send_result_t. */
enum { JB_SEND_MESSAGE_CAPACITY = 384 };

/** Zero-initialize before setting fields. */
typedef struct {
  const char *ca_file;         /**< UTF-8 path of a PEM bundle that replaces the system store;
                                  NULL uses the store described in jb/download.h. */
  jb_cancel_fn canceled;       /**< Polled on the calling thread before the transfer, where true
                                  means that nothing is sent, and at least every 50 ms while it
                                  runs; NULL disables it. */
  void *context;               /**< Passed unchanged to canceled; NULL allowed. */
  uint32_t connect_timeout_ms; /**< Required; limit of name lookup, TCP and TLS, for mail also of
                                  the greeting and the login. */
  uint32_t timeout_ms;         /**< Required; limit of the whole call from its entry. */
} jb_send_options_t;

/** Always cleared first by the functions below when non-NULL. */
typedef struct {
  uint32_t reply;         /**< Last SMTP reply code or HTTP status, also of a proxy that refused
                             the connection; 0 without an answer. */
  int32_t transfer_error; /**< libcurl result code; 0 after a complete exchange. */
  size_t response_size;   /**< Bytes that jb_https_post stored in its response. */
  bool response_cut;      /**< The response body was longer than its buffer. */
  char message[JB_SEND_MESSAGE_CAPACITY]; /**< UTF-8 reason for a failure, with the refusal text
                                             of an SMTP server; empty on success. '?' replaces
                                             control characters and invalid bytes, and a text
                                             that repeats the password is left out. */
} jb_send_result_t;

/** How an SMTP session is protected. */
typedef enum {
  JB_MAIL_STARTTLS = 0, /**< Upgrade to TLS before anything else; a server without STARTTLS
                           ends the call. */
  JB_MAIL_TLS,          /**< TLS from the first byte (port 465). */
  JB_MAIL_PLAINTEXT     /**< No encryption, also for the password. */
} jb_mail_security_t;

/** Zero-initialize before setting fields. */
typedef struct {
  const char *host; /**< Required name or IPv4 address, or an IPv6 address in brackets. */
  uint16_t port;    /**< Required. */
  jb_mail_security_t security;
  const char *user;     /**< NULL or "" sends without login. Otherwise the message is sent only
                           after a successful login (PLAIN or LOGIN). */
  const char *password; /**< Used with user; NULL means an empty password. */
} jb_mail_server_t;

/** One attached file. */
typedef struct {
  const char *name; /**< Required file name of 1 through 255 printable ASCII characters. */
  const char *type; /**< Media type such as "text/plain; charset=utf-8" with the same limits;
                       NULL is "application/octet-stream". */
  const void *data; /**< May be NULL when size is 0. */
  size_t size;
} jb_mail_attachment_t;

/** One message. Texts are UTF-8 without control characters, except line ends and
 * tabs in body. Zero-initialize before setting fields. */
typedef struct {
  const char *from;    /**< Required single address: "user@host" or "Name <user@host>", at most
                          254 characters without the name. "user" alone is a mailbox of the
                          server itself, which many servers refuse. */
  const char *to;      /**< Required comma-separated addresses in the same form. A name with a
                          comma needs quotes. */
  const char *subject; /**< Required; may be empty. */
  const char *body;    /**< Required plain text; any line ends. */
  const jb_mail_attachment_t *attachments; /**< NULL without attachments. */
  size_t attachment_count;
  bool allow_refused_recipients; /**< Send when the server accepts at least one recipient. */
} jb_mail_t;

/** Send one message over a direct connection to an SMTP server; proxy settings
 * of the environment are ignored. The server sees "[127.0.0.1]" as the name of
 * this client.
 * @return HAL_OK after the server accepted the message; HAL_EINVAL for
 * arguments or an unreadable ca_file; HAL_EAUTH when TLS verification fails,
 * the server refuses or demands a login or offers no supported one; HAL_ENOENT
 * for an unknown host; HAL_EAGAIN for a temporary refusal of any step (reply
 * 4xx) or when no thread can start now; HAL_EPROTO for another refusal, missing
 * STARTTLS or another TLS failure; HAL_ETIMEOUT; HAL_ECANCELED; HAL_ENOMEM;
 * HAL_EIO for other transfer failures. */
hal_status_t jb_mail_send(const jb_mail_server_t *server, const jb_mail_t *mail,
                          const jb_send_options_t *options, jb_send_result_t *result);

/** One POST request. Zero-initialize before setting fields. */
typedef struct {
  const char *url;          /**< Required https URL. It is not repeated in diagnostics. */
  const char *content_type; /**< Required header value of printable ASCII characters. */
  const void *body;         /**< May be NULL when body_size is 0. */
  size_t body_size;
  char *response;             /**< Receives the response body and a NUL; NULL ignores it. May use
                                 the memory of the request, which is copied first. */
  size_t response_capacity;   /**< Bytes at response, including the NUL. */
  bool use_proxy_environment; /**< Let libcurl apply https_proxy, all_proxy and no_proxy. Keep
                                 the environment unchanged until jb_download_global_cleanup. */
} jb_https_post_t;

/** Send one POST request. Redirects are not followed. The response body is
 * stored for every HTTP status; a longer one is cut and marked in result.
 * @return HAL_OK for a 2xx status; HAL_EPERM for a URL other than https;
 * HAL_EAUTH for HTTP 401, 403 and 407 or a failed TLS verification;
 * HAL_ENOENT for HTTP 404 and 410 or an unknown host; HAL_EAGAIN for HTTP
 * 408, 429, 500, 502, 503 and 504 or when no thread can start now; HAL_EPROTO
 * for another HTTP status or an answer that is not HTTP; HAL_EINVAL,
 * HAL_ETIMEOUT, HAL_ECANCELED, HAL_ENOMEM or HAL_EIO as for jb_mail_send. The
 * HTTP status can come from the server or from a proxy that refused the
 * connection. */
hal_status_t jb_https_post(const jb_https_post_t *request, const jb_send_options_t *options,
                           jb_send_result_t *result);

#ifdef __cplusplus
}
#endif
#endif

#ifndef JB_TRANSFER_INTERNAL_H
#define JB_TRANSFER_INTERNAL_H
/* One libcurl transfer on a worker thread, under limits that the calling
 * thread enforces. jb::download and jb::send build on it. Schannel verifies
 * certificates and fetches CRLs in blocking calls that no libcurl option
 * limits; a worker held by such a call is abandoned and cleans up later. */
#include "jb/cancel.h"
#include "jb/status.h"
#include "jb/thread.h"
#include <curl/curl.h>
#include <stdbool.h>
#include <stdint.h>

/* Longest wait between two polls of cancellation and of the time limits. */
enum { JB_TRANSFER_POLL_MS = 50, JB_TRANSFER_SCHEME_CAPACITY = 16 };

typedef struct jb_transfer jb_transfer_t;
typedef struct jb_transfer_thread jb_transfer_thread_t;

/* What the owner of a transfer adds. All but destroy run on the worker, without
 * the lock and in this order. code, reply, proxy and whatever they store belong
 * to the worker until done, then to the caller. NULL skips an operation other
 * than destroy. */
typedef struct {
  /* Before the transfer; false ends the job without one. */
  bool (*begin)(jb_transfer_t *job);
  void (*step)(jb_transfer_t *job); /* after each step of libcurl */
  /* The handle, code, reply and proxy have the results. True asks for publish. */
  bool (*ended)(jb_transfer_t *job);
  /* After every begin. publish: the call was still within its limits after
   * ended, and the caller waits for the end of this step without a limit. */
  void (*settle)(jb_transfer_t *job, bool publish);
  void (*destroy)(jb_transfer_t *job); /* free the structure that holds job */
} jb_transfer_ops_t;

/* First member of the owner's structure. */
struct jb_transfer {
  const jb_transfer_ops_t *ops;
  jb_mutex_t lock;
  jb_cond_t changed;
  unsigned refs; /* the caller and the worker */
  jb_transfer_thread_t *thread;
  bool go, stop, publish;              /* set by the caller */
  bool began, running, complete, done; /* set by the worker */
  uint64_t started_ms;                 /* of a transfer that began */
  uint64_t deadline;                   /* set by jb_transfer_start: that of its watch */
  bool connected;                      /* set by the owner; ends the connection limit */
  uint64_t last_activity_ms;           /* set by the owner; 0 keeps the idle limit off */
  CURLcode code;
  long reply; /* last HTTP or SMTP status */
  long proxy; /* last proxy answer to CONNECT, or 0 */
  /* The worker owns the handle until done. */
  CURL *handle;
  char error[CURL_ERROR_SIZE];
};

/* False when memory is short; nothing is left to release then. */
bool jb_transfer_init(jb_transfer_t *job, const jb_transfer_ops_t *ops);
/* Before the worker starts, or when it failed to: the caller owns everything. */
void jb_transfer_discard(jb_transfer_t *job);
/* Give up the caller's share after jb_transfer_watch. */
void jb_transfer_release(jb_transfer_t *job);

typedef struct {
  uint64_t deadline;           /* jb_monotonic_ms value; UINT64_MAX for none */
  uint32_t connect_timeout_ms; /* from job->started_ms until job->connected */
  uint32_t idle_timeout_ms;    /* while the transfer runs */
  jb_cancel_fn canceled;       /* may be NULL */
  void *context;
  void (*report)(void *context); /* after each wait, on the calling thread; may be NULL */
  void *report_context;
} jb_transfer_watch_t;

/* HAL_OK while the call may go on, otherwise HAL_ECANCELED or HAL_ETIMEOUT. */
hal_status_t jb_transfer_ready(const jb_transfer_watch_t *watch);
/* Start the worker. HAL_OK, a status of jb_transfer_ready, or why no worker could start.
 * After HAL_OK the worker waits for jb_transfer_watch. */
hal_status_t jb_transfer_start(jb_transfer_t *job, const jb_transfer_watch_t *watch);
/* The reason for a failure of jb_transfer_ready or jb_transfer_start. */
const char *jb_transfer_problem(hal_status_t status);

typedef struct {
  hal_status_t status;  /* HAL_OK, HAL_ECANCELED or HAL_ETIMEOUT: what ended the wait */
  bool within_deadline; /* the timeout came before the deadline of the whole call */
  bool began;           /* so did a transfer */
} jb_transfer_stop_t;

/* Let the worker go on unless the call has ended by now. Then wait for it on the
 * calling thread, poll cancellation and enforce the limits. A stop request gives
 * the worker a short grace. True when it is done, false when it was abandoned;
 * stop tells whether and why it was asked to stop. */
bool jb_transfer_watch(jb_transfer_t *job, const jb_transfer_watch_t *watch,
                       jb_transfer_stop_t *stop);
/* Wait until no worker thread is left, also of abandoned transfers. */
void jb_transfer_wait_for_workers(void);

/* Each helper keeps the first failure, so the caller checks once. */
CURLcode jb_transfer_set_long(CURL *handle, CURLoption option, long value, CURLcode previous);
CURLcode jb_transfer_set_text(CURL *handle, CURLoption option, const char *value,
                              CURLcode previous);
CURLcode jb_transfer_set_pointer(CURL *handle, CURLoption option, void *value, CURLcode previous);
/* curl takes long values, which have 32 bits on Windows. */
long jb_transfer_long_value(uint64_t value);
/* A CURLINFO_*_TIME_T timer has stopped: that phase of the transfer is over. */
bool jb_transfer_phase_done(CURL *handle, CURLINFO timer);

typedef struct {
  const char *url, *protocols;
  const char *ca_file; /* NULL uses the system store */
  uint32_t connect_timeout_ms;
  bool keep_error_text; /* false where libcurl's text could quote a secret */
} jb_transfer_common_t;
/* The options every transfer shares: TLS verification, limits, the CA bundle. */
CURLcode jb_transfer_configure(jb_transfer_t *job, const jb_transfer_common_t *common);

/* The status of a failure to set an option. */
hal_status_t jb_transfer_option_status(CURLcode code);
/* transient tells whether another attempt may succeed. */
hal_status_t jb_transfer_http_status(long status, bool *transient);
/* The proxy answered CONNECT without opening the tunnel. */
bool jb_transfer_proxy_refused(const jb_transfer_t *job);
/* The status of an ended transfer; HAL_OK whatever the server replied. */
hal_status_t jb_transfer_status(const jb_transfer_t *job, bool *transient);
/* A status as the results report it; 0 without one. */
uint32_t jb_transfer_reply(long reply);
/* Parse a URL and copy its lower-case scheme; any scheme parses, so the caller
 * decides about schemes this build lacks. flags are CURLU_ bits. */
hal_status_t jb_transfer_url_scheme(const char *url, unsigned int flags, char *scheme,
                                    size_t capacity, char *message, size_t message_capacity);
/* HAL_OK only for a well-formed https URL. */
hal_status_t jb_transfer_check_https(const char *url, char *message, size_t message_capacity);
/* Copy a reason, cut to whole UTF-8 characters, and return status. The text can
 * come from a server: '?' replaces control characters and invalid bytes. */
hal_status_t jb_transfer_fail(char *message, size_t capacity, hal_status_t status,
                              const char *text);

#endif

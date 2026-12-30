#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "jb/array.h"
#include "jb/utf8.h"
#include "transfer_internal.h"
#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <signal.h>
#include <time.h>
#endif

enum {
  /* How long a stopped worker may take to end before it is abandoned. */
  JT_STOP_GRACE_MS = 2 * JB_TRANSFER_POLL_MS,
  /* How long after libcurl's own connection limit the caller's one ends. */
  JT_CONNECT_LEAD_MS = 2 * JB_TRANSFER_POLL_MS
};

struct jb_transfer_thread {
  jb_thread_t native;
  jb_transfer_thread_t *next;
};

/* Worker threads still running, also abandoned ones, and those to join. A
 * thread that nobody joins could still clean up its OpenSSL data while the
 * process exits. */
static jb_mutex_t jt_workers_lock = JB_MUTEX_INIT;
static jb_cond_t jt_workers_idle = JB_COND_INIT;
static unsigned long jt_workers;
static jb_transfer_thread_t *jt_ended_workers;

/* The last action of a worker. */
static void jt_worker_ended(jb_transfer_thread_t *thread) {
  jb_mutex_lock(&jt_workers_lock);
  thread->next = jt_ended_workers;
  jt_ended_workers = thread;
  if (--jt_workers == 0u)
    jb_cond_notify_all(&jt_workers_idle);
  jb_mutex_unlock(&jt_workers_lock);
}

/* Under jt_workers_lock. A thread can still clean up after jt_worker_ended; it
 * stays for a later call, because no transfer may wait for it. */
static void jt_release_ended_workers(void) {
  for (jb_transfer_thread_t **link = &jt_ended_workers; *link != NULL;) {
    jb_transfer_thread_t *thread = *link;
    if (jb_thread_try_join(&thread->native)) {
      *link = thread->next;
      free(thread);
    } else {
      link = &thread->next;
    }
  }
}

void jb_transfer_wait_for_workers(void) {
  jb_mutex_lock(&jt_workers_lock);
  while (jt_workers != 0u)
    jb_cond_wait(&jt_workers_idle, &jt_workers_lock);
  jb_transfer_thread_t *ended = jt_ended_workers;
  jt_ended_workers = NULL;
  jb_mutex_unlock(&jt_workers_lock);
  while (ended != NULL) {
    jb_transfer_thread_t *thread = ended;
    ended = thread->next;
    jb_thread_join(&thread->native);
    free(thread);
  }
}

bool jb_transfer_init(jb_transfer_t *job, const jb_transfer_ops_t *ops) {
  if (jb_cond_init(&job->changed) != HAL_OK)
    return false;
  if (jb_mutex_init(&job->lock) != HAL_OK) {
    jb_cond_destroy(&job->changed);
    return false;
  }
  job->handle = curl_easy_init();
  if (job->handle == NULL) {
    jb_mutex_destroy(&job->lock);
    jb_cond_destroy(&job->changed);
    return false;
  }
  job->ops = ops;
  job->refs = 2u;
  return true;
}

static void jt_destroy(jb_transfer_t *job) {
  jb_mutex_destroy(&job->lock);
  jb_cond_destroy(&job->changed);
  job->ops->destroy(job);
}

void jb_transfer_discard(jb_transfer_t *job) {
  curl_easy_cleanup(job->handle);
  jt_destroy(job);
}

void jb_transfer_release(jb_transfer_t *job) {
  jb_mutex_lock(&job->lock);
  const bool last = --job->refs == 0u;
  jb_mutex_unlock(&job->lock);
  if (last)
    jt_destroy(job);
}

static CURLcode jt_multi_error(CURLMcode code) {
  return code == CURLM_OUT_OF_MEMORY ? CURLE_OUT_OF_MEMORY : CURLE_FAILED_INIT;
}

static bool jt_stop_requested(jb_transfer_t *job) {
  jb_mutex_lock(&job->lock);
  const bool stop = job->stop;
  jb_mutex_unlock(&job->lock);
  return stop;
}

/* End the transfer from inside libcurl. Removing a running SMTP handle instead
 * waits for the reply to a message that was never sent. libcurl also calls
 * this about once a second while it waits for an SMTP reply. */
static int jt_stop_transfer(void *context, curl_off_t download_total, curl_off_t downloaded,
                            curl_off_t upload_total, curl_off_t uploaded) {
  (void)download_total;
  (void)downloaded;
  (void)upload_total;
  (void)uploaded;
  return jt_stop_requested(context) ? 1 : 0;
}

/* Run the handle on multi until it ends or the caller asks for a stop. Quick
 * exit detaches a resolver thread still waiting for a slow DNS server instead
 * of joining it; that thread ends when the lookup returns. */
static CURLcode jt_drive(jb_transfer_t *job, CURLM *multi) {
  if (multi == NULL)
    return CURLE_OUT_OF_MEMORY;
  CURLcode result = CURLE_OK;
  CURLMcode code = curl_multi_setopt(multi, CURLMOPT_QUICK_EXIT, 1L);
  if (code == CURLM_OK)
    code = curl_multi_add_handle(multi, job->handle);
  if (code != CURLM_OK)
    return jt_multi_error(code);
  for (bool stop = false;;) {
    int running = 0;
    code = curl_multi_perform(multi, &running);
    if (code != CURLM_OK) {
      result = jt_multi_error(code);
      break;
    }
    if (job->ops->step != NULL)
      job->ops->step(job);
    if (running == 0) {
      int queued = 0;
      const CURLMsg *message = curl_multi_info_read(multi, &queued);
      result = message != NULL && message->msg == CURLMSG_DONE ? message->data.result
                                                               : CURLE_FAILED_INIT;
      break;
    }
    if (stop) {
      result = CURLE_ABORTED_BY_CALLBACK;
      break;
    }
    stop = jt_stop_requested(job);
    if (stop)
      continue; /* one more round for jt_stop_transfer */
    code = curl_multi_poll(multi, NULL, 0, JB_TRANSFER_POLL_MS, NULL);
    if (code != CURLM_OK) {
      result = jt_multi_error(code);
      break;
    }
  }
  (void)curl_multi_remove_handle(multi, job->handle);
  return result;
}

/* Starting a thread can take long, also after the worker runs already. Until the
 * caller has seen that the call may still go on, no transfer begins. */
static bool jt_wait_for_go(jb_transfer_t *job) {
  jb_mutex_lock(&job->lock);
  while (!job->go && !job->stop)
    jb_cond_wait(&job->changed, &job->lock);
  const bool go = !job->stop;
  jb_mutex_unlock(&job->lock);
  return go;
}

static CURLcode jt_run(jb_transfer_t *job, CURLM *multi) {
  if (!jt_wait_for_go(job))
    return CURLE_ABORTED_BY_CALLBACK;
  if (job->deadline != UINT64_MAX) {
    const uint64_t now = jb_monotonic_ms();
    if (now >= job->deadline)
      return CURLE_OPERATION_TIMEDOUT;
    const CURLcode code = jb_transfer_set_long(
        job->handle, CURLOPT_TIMEOUT_MS, jb_transfer_long_value(job->deadline - now), CURLE_OK);
    if (code != CURLE_OK)
      return code;
  }
  return jt_drive(job, multi);
}

static void jt_worker(void *context) {
  jb_transfer_t *job = context;
  jb_transfer_thread_t *thread = job->thread;
#ifndef _WIN32
  /* A peer closing the connection must not stop the process. libcurl already
   * sends with MSG_NOSIGNAL where it can; this thread and the resolver threads
   * it starts block SIGPIPE, and one raised meanwhile is consumed below. */
  sigset_t pipe_set;
  (void)sigemptyset(&pipe_set);
  (void)sigaddset(&pipe_set, SIGPIPE);
  (void)pthread_sigmask(SIG_BLOCK, &pipe_set, NULL);
#endif
  CURLM *multi = curl_multi_init();
  job->code = jt_run(job, multi);
  if (curl_easy_getinfo(job->handle, CURLINFO_RESPONSE_CODE, &job->reply) != CURLE_OK)
    job->reply = 0;
  if (curl_easy_getinfo(job->handle, CURLINFO_HTTP_CONNECTCODE, &job->proxy) != CURLE_OK)
    job->proxy = 0;
  if (job->ops->ended != NULL)
    job->ops->ended(job);
  curl_easy_cleanup(job->handle);
  job->handle = NULL;
  jb_mutex_lock(&job->lock);
  job->done = true;
  const bool gave_up = job->gave_up;
  jb_cond_notify_all(&job->changed);
  jb_mutex_unlock(&job->lock);
  if (gave_up && job->ops->abandoned != NULL)
    job->ops->abandoned(job);
  /* Closing the connection can wait for the server, as SMTP does after QUIT;
   * the caller already has its result. */
  (void)curl_multi_cleanup(multi);
#ifndef _WIN32
  sigset_t pending;
  if (sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1) {
    const struct timespec immediately = {0, 0};
    (void)sigtimedwait(&pipe_set, NULL, &immediately);
  }
#endif
  jb_transfer_release(job);
  jt_worker_ended(thread);
}

hal_status_t jb_transfer_ready(const jb_transfer_watch_t *watch) {
  if (watch->canceled != NULL && watch->canceled(watch->context))
    return HAL_ECANCELED;
  return jb_monotonic_ms() >= watch->deadline ? HAL_ETIMEOUT : HAL_OK;
}

hal_status_t jb_transfer_start(jb_transfer_t *job, const jb_transfer_watch_t *watch) {
  jb_transfer_thread_t *thread = calloc(1u, sizeof(*thread));
  if (thread == NULL)
    return HAL_ENOMEM;
  jb_mutex_lock(&jt_workers_lock);
  jt_release_ended_workers();
  jb_mutex_unlock(&jt_workers_lock);
  job->thread = thread;
  job->deadline = watch->deadline;
  const hal_status_t ready = jb_transfer_ready(watch);
  /* Without the lock: the system can take long to start a thread, and other
   * transfers must not wait for this one. */
  const hal_status_t status =
      ready == HAL_OK ? jb_thread_start(&thread->native, jt_worker, job) : ready;
  if (status != HAL_OK) {
    job->thread = NULL;
    free(thread);
    return status;
  }
  jb_mutex_lock(&jt_workers_lock);
  ++jt_workers;
  jb_mutex_unlock(&jt_workers_lock);
  return HAL_OK;
}

const char *jb_transfer_problem(hal_status_t status) {
  if (status == HAL_ECANCELED)
    return "canceled";
  return status == HAL_ETIMEOUT ? "the call outlived its time limit"
                                : "cannot start a transfer thread";
}

/* Called with the lock held. HAL_OK while the transfer may go on. */
static hal_status_t jt_limit(const jb_transfer_t *job, const jb_transfer_watch_t *watch,
                             bool canceled, uint64_t now) {
  const uint64_t active = job->last_activity_ms;
  const uint64_t connect_limit = (uint64_t)watch->connect_timeout_ms + JT_CONNECT_LEAD_MS;
  if (canceled)
    return HAL_ECANCELED;
  if (now >= watch->deadline || (!job->connected && now - job->started_ms >= connect_limit) ||
      (active != 0u && now - active >= watch->idle_timeout_ms))
    return HAL_ETIMEOUT;
  return HAL_OK;
}

/* Called with the lock held: ask the worker to stop and grant it the grace. */
static bool jt_stop_worker(jb_transfer_t *job, uint64_t now) {
  const uint64_t until = now + JT_STOP_GRACE_MS;
  job->stop = true;
  jb_cond_notify_all(&job->changed);
  for (uint64_t current = now; !job->done && current < until; current = jb_monotonic_ms())
    jb_cond_wait_for(&job->changed, &job->lock, (uint32_t)(until - current));
  job->gave_up = !job->done;
  return job->done;
}

/* Let the worker begin the transfer, or stop it when the call has ended while
 * its thread started. */
static hal_status_t jt_go(jb_transfer_t *job, const jb_transfer_watch_t *watch) {
  const hal_status_t ready = jb_transfer_ready(watch);
  jb_mutex_lock(&job->lock);
  const uint64_t now = jb_monotonic_ms();
  if (ready == HAL_OK) {
    job->started_ms = now;
    job->go = true;
    jb_cond_notify_all(&job->changed);
  } else {
    (void)jt_stop_worker(job, now);
  }
  jb_mutex_unlock(&job->lock);
  return ready;
}

bool jb_transfer_watch(jb_transfer_t *job, const jb_transfer_watch_t *watch,
                       jb_transfer_stop_t *stop) {
  const hal_status_t ready = jt_go(job, watch);
  *stop = (jb_transfer_stop_t){.status = ready, .began = ready == HAL_OK};
  if (!stop->began)
    return !job->gave_up;
  for (;;) {
    jb_mutex_lock(&job->lock);
    if (!job->done)
      jb_cond_wait_for(&job->changed, &job->lock, JB_TRANSFER_POLL_MS);
    const bool done = job->done;
    jb_mutex_unlock(&job->lock);
    if (watch->report != NULL)
      watch->report(watch->report_context);
    if (done)
      return true;
    const bool canceled = watch->canceled != NULL && watch->canceled(watch->context);
    jb_mutex_lock(&job->lock);
    const uint64_t now = jb_monotonic_ms();
    bool ended = job->done;
    /* A cancellation is answered once, also when the worker ended meanwhile. */
    if (!ended || canceled)
      stop->status = jt_limit(job, watch, canceled, now);
    if (stop->status != HAL_OK) {
      stop->within_deadline = now < watch->deadline;
      ended = jt_stop_worker(job, now);
    }
    jb_mutex_unlock(&job->lock);
    if (ended || stop->status != HAL_OK) {
      /* What the worker still did since the last report. */
      if (watch->report != NULL)
        watch->report(watch->report_context);
      return ended;
    }
  }
}

long jb_transfer_long_value(uint64_t value) {
  return value > (uint64_t)LONG_MAX ? LONG_MAX : (long)value;
}

bool jb_transfer_phase_done(CURL *handle, CURLINFO timer) {
  curl_off_t elapsed = 0;
  return curl_easy_getinfo(handle, timer, &elapsed) == CURLE_OK && elapsed > 0;
}

CURLcode jb_transfer_set_long(CURL *handle, CURLoption option, long value, CURLcode previous) {
  return previous != CURLE_OK ? previous : curl_easy_setopt(handle, option, value);
}

CURLcode jb_transfer_set_text(CURL *handle, CURLoption option, const char *value,
                              CURLcode previous) {
  return previous != CURLE_OK ? previous : curl_easy_setopt(handle, option, value);
}

CURLcode jb_transfer_set_pointer(CURL *handle, CURLoption option, void *value, CURLcode previous) {
  return previous != CURLE_OK ? previous : curl_easy_setopt(handle, option, value);
}

CURLcode jb_transfer_configure(jb_transfer_t *job, const jb_transfer_common_t *common) {
  CURL *handle = job->handle;
  CURLcode code = common->keep_error_text
                      ? curl_easy_setopt(handle, CURLOPT_ERRORBUFFER, job->error)
                      : CURLE_OK;
  code = jb_transfer_set_text(handle, CURLOPT_URL, common->url, code);
  code = jb_transfer_set_text(handle, CURLOPT_PROTOCOLS_STR, common->protocols, code);
  code = jb_transfer_set_long(handle, CURLOPT_NOSIGNAL, 1L, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_XFERINFOFUNCTION, jt_stop_transfer);
  code = jb_transfer_set_pointer(handle, CURLOPT_XFERINFODATA, job, code);
  code = jb_transfer_set_long(handle, CURLOPT_NOPROGRESS, 0L, code);
  code = jb_transfer_set_long(handle, CURLOPT_SSL_VERIFYPEER, 1L, code);
  code = jb_transfer_set_long(handle, CURLOPT_SSL_VERIFYHOST, 2L, code);
  /* libcurl also ends the connection phase at the total limit. */
  code = jb_transfer_set_long(handle, CURLOPT_CONNECTTIMEOUT_MS,
                              jb_transfer_long_value(common->connect_timeout_ms), code);
  if (common->ca_file != NULL) {
    /* The bundle replaces the system store, including the Linux CA directory,
     * for the server and for an https proxy. */
    code = jb_transfer_set_text(handle, CURLOPT_CAINFO, common->ca_file, code);
    code = jb_transfer_set_text(handle, CURLOPT_PROXY_CAINFO, common->ca_file, code);
#ifndef _WIN32
    code = jb_transfer_set_text(handle, CURLOPT_CAPATH, NULL, code);
    code = jb_transfer_set_text(handle, CURLOPT_PROXY_CAPATH, NULL, code);
#endif
  }
  return code;
}

hal_status_t jb_transfer_option_status(CURLcode code) {
  switch (code) {
  case CURLE_OUT_OF_MEMORY:
    return HAL_ENOMEM;
  case CURLE_UNKNOWN_OPTION:
  case CURLE_NOT_BUILT_IN:
  case CURLE_UNSUPPORTED_PROTOCOL:
    return HAL_EUNSUPPORTED;
  default:
    return HAL_EINVAL;
  }
}

/* The status of a libcurl result. */
static hal_status_t jt_code_status(CURLcode code, bool *transient) {
  static const struct {
    CURLcode code;
    hal_status_t status;
    bool transient;
  } table[] = {
      {CURLE_OK, HAL_OK, false},
      {CURLE_COULDNT_RESOLVE_PROXY, HAL_ENOENT, true},
      {CURLE_COULDNT_RESOLVE_HOST, HAL_ENOENT, true},
      {CURLE_OPERATION_TIMEDOUT, HAL_ETIMEOUT, true},
      {CURLE_COULDNT_CONNECT, HAL_EIO, true},
      {CURLE_PARTIAL_FILE, HAL_EIO, true},
      {CURLE_SEND_ERROR, HAL_EIO, true},
      {CURLE_RECV_ERROR, HAL_EIO, true},
      {CURLE_GOT_NOTHING, HAL_EIO, true},
      {CURLE_PEER_FAILED_VERIFICATION, HAL_EAUTH, false},
      {CURLE_SSL_ISSUER_ERROR, HAL_EAUTH, false},
      {CURLE_SSL_INVALIDCERTSTATUS, HAL_EAUTH, false},
      {CURLE_SSL_PINNEDPUBKEYNOTMATCH, HAL_EAUTH, false},
      {CURLE_LOGIN_DENIED, HAL_EAUTH, false},
      {CURLE_SSL_CONNECT_ERROR, HAL_EPROTO, false},
      {CURLE_SSL_CERTPROBLEM, HAL_EPROTO, false},
      {CURLE_SSL_CIPHER, HAL_EPROTO, false},
      {CURLE_USE_SSL_FAILED, HAL_EPROTO, false},
      {CURLE_REMOTE_ACCESS_DENIED, HAL_EPROTO, false},
      {CURLE_WEIRD_SERVER_REPLY, HAL_EPROTO, false},
      {CURLE_PROXY, HAL_EPROTO, false},
      {CURLE_UNSUPPORTED_PROTOCOL, HAL_EPROTO, false},
      {CURLE_URL_MALFORMAT, HAL_EINVAL, false},
      {CURLE_SSL_CACERT_BADFILE, HAL_EINVAL, false},
      {CURLE_TOO_MANY_REDIRECTS, HAL_EOVERFLOW, false},
      {CURLE_FILESIZE_EXCEEDED, HAL_EOVERFLOW, false},
      {CURLE_ABORTED_BY_CALLBACK, HAL_ECANCELED, false},
      {CURLE_OUT_OF_MEMORY, HAL_ENOMEM, false},
      {CURLE_NOT_BUILT_IN, HAL_EUNSUPPORTED, false},
      {CURLE_UNKNOWN_OPTION, HAL_EUNSUPPORTED, false},
  };
  for (size_t index = 0; index < COUNTOF(table); ++index) {
    if (table[index].code == code) {
      *transient = table[index].transient;
      return table[index].status;
    }
  }
  *transient = false;
  return HAL_EIO;
}

hal_status_t jb_transfer_http_status(long status, bool *transient) {
  *transient = status == 408 || status == 429 || status == 500 || status == 502 || status == 503 ||
               status == 504;
  if (status == 404 || status == 410)
    return HAL_ENOENT;
  if (status == 401 || status == 403 || status == 407)
    return HAL_EAUTH;
  return *transient ? HAL_EAGAIN : HAL_EPROTO;
}

bool jb_transfer_proxy_refused(const jb_transfer_t *job) {
  return (job->code == CURLE_COULDNT_CONNECT || job->code == CURLE_HTTP_RETURNED_ERROR) &&
         job->proxy != 0 && job->proxy / 100 != 2;
}

hal_status_t jb_transfer_status(const jb_transfer_t *job, bool *transient) {
  if (jb_transfer_proxy_refused(job))
    return jb_transfer_http_status(job->proxy, transient);
  return jt_code_status(job->code, transient);
}

uint32_t jb_transfer_reply(long reply) { return reply > 0 && reply <= 999 ? (uint32_t)reply : 0u; }

hal_status_t jb_transfer_url_scheme(const char *url, unsigned int flags, char *scheme,
                                    size_t capacity, char *message, size_t message_capacity) {
  CURLU *parsed = curl_url();
  if (parsed == NULL)
    return jb_transfer_fail(message, message_capacity, HAL_ENOMEM, "out of memory");
  hal_status_t status = HAL_OK;
  char *text = NULL;
  CURLUcode code = curl_url_set(parsed, CURLUPART_URL, url, flags | CURLU_NON_SUPPORT_SCHEME);
  if (code == CURLUE_OK)
    code = curl_url_get(parsed, CURLUPART_SCHEME, &text, 0);
  if (code == CURLUE_OUT_OF_MEMORY)
    status = jb_transfer_fail(message, message_capacity, HAL_ENOMEM, "out of memory");
  else if (code != CURLUE_OK)
    status = jb_transfer_fail(message, message_capacity, HAL_EINVAL, curl_url_strerror(code));
  else if (strlen(text) >= capacity)
    status = jb_transfer_fail(message, message_capacity, HAL_EINVAL, "unsupported URL scheme");
  else
    memcpy(scheme, text, strlen(text) + 1u);
  curl_free(text);
  curl_url_cleanup(parsed);
  return status;
}

hal_status_t jb_transfer_check_https(const char *url, char *message, size_t message_capacity) {
  char scheme[JB_TRANSFER_SCHEME_CAPACITY];
  const hal_status_t status =
      jb_transfer_url_scheme(url, 0u, scheme, sizeof(scheme), message, message_capacity);
  if (status == HAL_OK && strcmp(scheme, "https") != 0)
    return jb_transfer_fail(message, message_capacity, HAL_EPERM, "only https URLs are allowed");
  return status;
}

hal_status_t jb_transfer_fail(char *message, size_t capacity, hal_status_t status,
                              const char *text) {
  const size_t length = strlen(text);
  size_t used = 0u;
  for (size_t offset = 0u, size = 1u; offset < length; offset += size) {
    uint32_t scalar = 0u;
    size = 1u;
    const bool readable =
        jb_utf8_decode(text + offset, length - offset, &scalar, &size) == HAL_OK &&
        !jb_utf8_is_control(scalar);
    const size_t count = readable ? size : 1u;
    if (count >= capacity - used)
      break;
    memcpy(message + used, readable ? text + offset : "?", count);
    used += count;
  }
  message[used] = '\0';
  return status;
}

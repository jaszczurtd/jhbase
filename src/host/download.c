#include "jb/download.h"
#include "jb/array.h"
#include "jb/file.h"
#include "jb/thread.h"
#include "transfer_internal.h"
#include <stdlib.h>
#include <string.h>

JB_STATIC_ASSERT(sizeof(curl_off_t) == sizeof(int64_t), "jb requires a 64-bit curl_off_t");

typedef struct {
  uint64_t deadline; /* UINT64_MAX when only inactivity limits the transfer. */
  uint32_t idle_timeout_ms;
  bool environment_proxy;
} jd_limits_t;

/* One attempt. The calling thread keeps the callbacks and the limits. */
typedef struct {
  jb_transfer_t base;
  bool overflow;
  uint64_t bytes, expected, retry_after_ms;
  hal_status_t write_status, prepare_status;
  /* The worker owns the writer until done; it then returns to the caller
   * unless the job was abandoned. */
  jb_file_writer_t *writer;
  uint64_t max_bytes;
  bool watch_activity;
  bool left_https; /* a redirect led to another scheme */
} jd_job_t;

static hal_status_t jd_fail(jb_download_result_t *result, hal_status_t status, const char *text) {
  return jb_transfer_fail(result->message, sizeof(result->message), status, text);
}

static bool jd_canceled(const jb_download_options_t *options) {
  return options->canceled != NULL && options->canceled(options->context);
}

/* libcurl fixes this signature (curl_write_callback), so data stays non-const. */
// cppcheck-suppress constParameterCallback
static size_t jd_write(char *data, size_t size, size_t count, void *context) {
  jd_job_t *job = context;
  /* curl passes size 1; the product cannot overflow for its buffers. */
  const size_t length = size * count;
  const hal_status_t status = jb_file_writer_write(job->writer, data, length);
  /* Also the bytes a failed append stored before its error. */
  uint64_t stored = 0;
  (void)jb_file_writer_size(job->writer, &stored);
  jb_mutex_lock(&job->base.lock);
  if (job->watch_activity && stored > job->bytes)
    job->base.last_activity_ms = jb_monotonic_ms();
  job->bytes = stored;
  if (status != HAL_OK)
    job->write_status = status;
  jb_mutex_unlock(&job->base.lock);
  return status == HAL_OK ? length : CURL_WRITEFUNC_ERROR;
}

/* The last line of a header block: libcurl has settled the body size of the
 * response by now. A 2xx body announced over max_bytes ends the attempt before
 * any of it is read; redirect and error bodies are never stored. */
// cppcheck-suppress constParameterCallback
static size_t jd_header(char *data, size_t size, size_t count, void *context) {
  jd_job_t *job = context;
  const size_t length = size * count;
  if (job->watch_activity && length != 0u) {
    jb_mutex_lock(&job->base.lock);
    job->base.last_activity_ms = jb_monotonic_ms();
    jb_mutex_unlock(&job->base.lock);
  }
  if (length == 0u || length > 2u || (data[0] != '\r' && data[0] != '\n'))
    return length;
  long code = 0;
  curl_off_t announced = -1;
  if (curl_easy_getinfo(job->base.handle, CURLINFO_RESPONSE_CODE, &code) != CURLE_OK ||
      code / 100 != 2 ||
      curl_easy_getinfo(job->base.handle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &announced) !=
          CURLE_OK ||
      announced < 0 || (uint64_t)announced <= job->max_bytes)
    return length;
  jb_mutex_lock(&job->base.lock);
  job->overflow = true;
  job->expected = (uint64_t)announced;
  jb_mutex_unlock(&job->base.lock);
  return 0u;
}

static CURLcode jd_configure(jd_job_t *job, const char *url, const jb_download_options_t *options,
                             bool environment_proxy) {
  CURL *handle = job->base.handle;
  /* The error buffer can quote a malformed proxy URL including credentials. */
  const jb_transfer_common_t common = {.url = url,
                                       .protocols = "https",
                                       .ca_file = options->ca_file,
                                       .connect_timeout_ms = options->connect_timeout_ms,
                                       .keep_error_text = !environment_proxy};
  CURLcode code = jb_transfer_configure(&job->base, &common);
  code = jb_transfer_set_text(handle, CURLOPT_REDIR_PROTOCOLS_STR, "https", code);
  code = jb_transfer_set_long(handle, CURLOPT_FOLLOWLOCATION, 1L, code);
  code = jb_transfer_set_long(handle, CURLOPT_MAXREDIRS,
                              jb_transfer_long_value(options->max_redirects), code);
  code = jb_transfer_set_long(handle, CURLOPT_FAILONERROR, 1L, code);
  /* An empty proxy disables the proxy environment variables; an empty no-proxy
   * list makes an explicit proxy apply to every host, whatever no_proxy says. */
  if (!environment_proxy)
    code = jb_transfer_set_text(handle, CURLOPT_PROXY, options->proxy != NULL ? options->proxy : "",
                                code);
  if (options->proxy != NULL) {
    /* Credentials in the proxy URL use libcurl's default, Basic; the build
     * has no other HTTP authentication method. */
    code = jb_transfer_set_text(handle, CURLOPT_NOPROXY, "", code);
  }
  if (environment_proxy || options->proxy != NULL)
    code = jb_transfer_set_long(handle, CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_HEADERFUNCTION, jd_header);
  code = jb_transfer_set_pointer(handle, CURLOPT_HEADERDATA, job, code);
  if (code == CURLE_OK)
    code = curl_easy_setopt(handle, CURLOPT_WRITEFUNCTION, jd_write);
  return jb_transfer_set_pointer(handle, CURLOPT_WRITEDATA, job, code);
}

/* Publish the announced size and whether TLS (also through a proxy) is up. */
static void jd_note_progress(jd_job_t *job) {
  curl_off_t expected = -1;
  if (curl_easy_getinfo(job->base.handle, CURLINFO_CONTENT_LENGTH_DOWNLOAD_T, &expected) !=
      CURLE_OK)
    expected = -1;
  const bool connected = jb_transfer_phase_done(job->base.handle, CURLINFO_APPCONNECT_TIME_T);
  jb_mutex_lock(&job->base.lock);
  if (expected > 0)
    job->expected = (uint64_t)expected;
  if (connected && !job->base.connected) {
    job->base.connected = true;
    if (job->watch_activity && job->base.last_activity_ms == 0u)
      job->base.last_activity_ms = jb_monotonic_ms();
  }
  jb_mutex_unlock(&job->base.lock);
}

static void jd_step(jb_transfer_t *base) { jd_note_progress((jd_job_t *)base); }

/* libcurl refuses another scheme and an answer that is not HTTP with the same
 * code. The effective URL tells which: that of the refused redirect or that of
 * the server which answered. */
static bool jd_left_https(const jb_transfer_t *base) {
  const char *url = NULL;
  return base->code == CURLE_UNSUPPORTED_PROTOCOL &&
         curl_easy_getinfo(base->handle, CURLINFO_EFFECTIVE_URL, &url) == CURLE_OK && url != NULL &&
         curl_strnequal(url, "https:", 6u) == 0;
}

static void jd_ended(jb_transfer_t *base) {
  jd_job_t *job = (jd_job_t *)base;
  job->left_https = jd_left_https(base);
  curl_off_t after = 0;
  if (curl_easy_getinfo(base->handle, CURLINFO_RETRY_AFTER, &after) != CURLE_OK || after < 0)
    after = 0;
  if (base->code == CURLE_OK && base->reply / 100 == 2) {
    /* A disk that takes long to store the file is no silence of the server. */
    jb_mutex_lock(&base->lock);
    base->last_activity_ms = 0u;
    jb_mutex_unlock(&base->lock);
    job->prepare_status = jb_file_writer_prepare(job->writer);
  }
  job->retry_after_ms = (uint64_t)after > UINT64_MAX / 1000u ? UINT64_MAX : (uint64_t)after * 1000u;
}

/* The worker deletes the temporary file of an abandoned attempt. */
static void jd_abandoned(jb_transfer_t *base) {
  (void)jb_file_writer_abort(&((jd_job_t *)base)->writer);
}

static void jd_destroy(jb_transfer_t *base) { free(base); }

static const jb_transfer_ops_t jd_ops = {jd_step, jd_ended, jd_abandoned, jd_destroy};

static hal_status_t jd_transfer_status(const jd_job_t *job, bool *transient) {
  const CURLcode code = job->base.code;
  const long http = job->base.reply;
  const hal_status_t status = jb_transfer_status(&job->base, transient);
  if ((code == CURLE_OK && http / 100 != 2) ||
      (code == CURLE_HTTP_RETURNED_ERROR && !jb_transfer_proxy_refused(&job->base)))
    return jb_transfer_http_status(http, transient);
  if (job->left_https)
    return HAL_EPERM;
  if (code == CURLE_WRITE_ERROR && job->overflow)
    return HAL_EOVERFLOW;
  return code == CURLE_WRITE_ERROR && job->write_status != HAL_OK ? job->write_status : status;
}

/* Only https URLs with a host, and only proxy schemes libcurl can use;
 * checked before any file or network access. */
static hal_status_t jd_check_urls(const char *url, const char *proxy,
                                  jb_download_result_t *result) {
  static const char *const proxy_schemes[] = {"http",    "https",  "socks4",
                                              "socks4a", "socks5", "socks5h"};
  char scheme[JB_TRANSFER_SCHEME_CAPACITY];
  hal_status_t status = jb_transfer_check_https(url, result->message, sizeof(result->message));
  if (status != HAL_OK || proxy == NULL)
    return status;
  /* libcurl reads a proxy without a scheme as an HTTP proxy, whatever its host
   * name; parsing it with a default scheme only checks the rest. */
  if (strstr(proxy, "://") == NULL)
    return jb_transfer_url_scheme(proxy, CURLU_DEFAULT_SCHEME, scheme, sizeof(scheme),
                                  result->message, sizeof(result->message));
  status = jb_transfer_url_scheme(proxy, 0u, scheme, sizeof(scheme), result->message,
                                  sizeof(result->message));
  if (status != HAL_OK)
    return status;
  for (size_t index = 0; index < COUNTOF(proxy_schemes); ++index) {
    if (strcmp(scheme, proxy_schemes[index]) == 0)
      return HAL_OK;
  }
  return jd_fail(result, HAL_EINVAL, "unsupported proxy scheme");
}

/* Before the worker starts or when it failed to. */
static hal_status_t jd_discard(jd_job_t *job, hal_status_t status) {
  (void)jb_file_writer_abort(&job->writer);
  jb_transfer_discard(&job->base);
  return status;
}

/* Reports progress on the calling thread. */
typedef struct {
  jd_job_t *job;
  const jb_download_options_t *options;
  jb_download_result_t *result;
  uint32_t attempt;
  uint64_t bytes, expected; /* as reported last */
} jd_report_t;

static void jd_report(void *context) {
  jd_report_t *report = context;
  jb_mutex_lock(&report->job->base.lock);
  const uint64_t bytes = report->job->bytes, expected = report->job->expected;
  jb_mutex_unlock(&report->job->base.lock);
  report->result->bytes = bytes;
  if (report->options->progress == NULL || (bytes == report->bytes && expected == report->expected))
    return;
  report->bytes = bytes;
  report->expected = expected;
  report->options->progress(report->options->context, report->attempt, bytes, expected);
}

/* Replace the destination with the prepared file. A cancellation or the deadline
 * that came with the last fragment still wins. */
static hal_status_t jd_publish(jd_job_t *job, const jb_transfer_watch_t *watch,
                               jb_download_result_t *result) {
  hal_status_t status = jb_transfer_ready(watch);
  const char *reason = jb_transfer_problem(status);
  if (status == HAL_OK) {
    status = job->prepare_status;
    if (status == HAL_OK)
      status = jb_file_writer_commit(&job->writer, &result->replaced);
    reason = result->replaced
                 ? "the destination is replaced, but its directory cannot be flushed to the disk"
                 : "cannot publish the destination file";
  }
  (void)jb_file_writer_abort(&job->writer);
  return status == HAL_OK ? HAL_OK : jd_fail(result, status, reason);
}

/* The result of a transfer whose worker is done; its writer is ours again. */
static hal_status_t jd_finish(jd_job_t *job, const jb_transfer_watch_t *watch,
                              const jb_transfer_stop_t *stop, jb_download_result_t *result,
                              bool *transient) {
  const jb_transfer_t *base = &job->base;
  const bool obeyed = stop->status == HAL_ETIMEOUT && base->code == CURLE_ABORTED_BY_CALLBACK;
  hal_status_t status = jd_transfer_status(job, transient);
  if (stop->status == HAL_ECANCELED) {
    status = HAL_ECANCELED;
    *transient = false;
  } else if (obeyed) {
    status = HAL_ETIMEOUT;
    *transient = stop->within_deadline;
  }
  if (status == HAL_OK)
    return jd_publish(job, watch, result);
  (void)jb_file_writer_abort(&job->writer);
  const char *reason = base->error[0] != '\0' ? base->error : curl_easy_strerror(base->code);
  if (status == HAL_ECANCELED)
    reason = "canceled";
  else if (obeyed)
    reason = "the attempt outlived its time limit";
  else if (job->overflow)
    reason = "the announced body is larger than max_bytes";
  else if (base->code == CURLE_WRITE_ERROR)
    reason = "cannot write the destination file";
  else if (base->code == CURLE_OK)
    reason = "the final response is not 2xx";
  return jd_fail(result, status, reason);
}

/* One transfer into a new temporary file; publishes it on success. */
static hal_status_t jd_attempt(const char *url, const char *destination,
                               const jb_download_options_t *options, uint32_t attempt,
                               const jd_limits_t *limits, jb_download_result_t *result,
                               bool *transient, uint64_t *retry_after_ms) {
  *transient = false;
  *retry_after_ms = 0u;
  jd_job_t *job = calloc(1u, sizeof(*job));
  if (job == NULL || !jb_transfer_init(&job->base, &jd_ops)) {
    free(job);
    return jd_fail(result, HAL_ENOMEM, "out of memory");
  }
  job->write_status = HAL_OK;
  job->max_bytes = options->max_bytes;
  job->watch_activity = limits->idle_timeout_ms != 0u;
  hal_status_t status = jb_file_writer_begin(destination, options->max_bytes, &job->writer);
  if (status != HAL_OK)
    return jd_discard(job, jd_fail(result, status, "cannot create the destination file"));
  const CURLcode configured = jd_configure(job, url, options, limits->environment_proxy);
  if (configured != CURLE_OK) {
    result->transfer_error = (int32_t)configured;
    return jd_discard(job, jd_fail(result, jb_transfer_option_status(configured),
                                   curl_easy_strerror(configured)));
  }
  jd_report_t report = {job, options, result, attempt, 0u, 0u};
  const jb_transfer_watch_t watch = {.deadline = limits->deadline,
                                     .connect_timeout_ms = options->connect_timeout_ms,
                                     .idle_timeout_ms = limits->idle_timeout_ms,
                                     .canceled = options->canceled,
                                     .context = options->context,
                                     .report = jd_report,
                                     .report_context = &report};
  status = jb_transfer_start(&job->base, &watch);
  if (status != HAL_OK)
    return jd_discard(job, jd_fail(result, status, jb_transfer_problem(status)));
  jb_transfer_stop_t stop;
  const bool done = jb_transfer_watch(&job->base, &watch, &stop);
  if (stop.began) {
    result->attempts = attempt;
    result->http_status = done ? jb_transfer_reply(job->base.reply) : 0u;
    result->proxy_status = done ? jb_transfer_reply(job->base.proxy) : 0u;
    result->transfer_error = done ? (int32_t)job->base.code : 0;
  }
  if (done) {
    *retry_after_ms = job->retry_after_ms;
    status = jd_finish(job, &watch, &stop, result, transient);
  } else {
    /* The worker deletes the temporary file when libcurl returns. */
    *transient = stop.status == HAL_ETIMEOUT && stop.within_deadline;
    status =
        jd_fail(result, stop.status,
                stop.status == HAL_ECANCELED ? "canceled" : "the attempt outlived its time limit");
  }
  jb_transfer_release(&job->base);
  return status;
}

/* Wait before another attempt; false when canceled. */
static bool jd_delay(const jb_download_options_t *options, uint64_t delay_ms) {
  const uint64_t end = jb_monotonic_ms() + delay_ms;
  for (;;) {
    if (jd_canceled(options))
      return false;
    const uint64_t now = jb_monotonic_ms();
    if (now >= end)
      return true;
    jb_sleep_ms(end - now < JB_TRANSFER_POLL_MS ? (uint32_t)(end - now) : JB_TRANSFER_POLL_MS);
  }
}

hal_status_t jb_download_file_with_policy(const char *url, const char *destination,
                                          const jb_download_options_t *options,
                                          const jb_download_policy_t *policy,
                                          jb_download_result_t *result) {
  if (result == NULL)
    return HAL_EINVAL;
  memset(result, 0, sizeof(*result));
  const uint32_t idle_timeout = policy != NULL ? policy->idle_timeout_ms : 0u;
  if (url == NULL || destination == NULL || options == NULL || options->connect_timeout_ms == 0u ||
      (options->timeout_ms == 0u && idle_timeout == 0u) || options->max_attempts == 0u)
    return jd_fail(result, HAL_EINVAL, "invalid arguments");
  hal_status_t status = jd_check_urls(url, options->proxy, result);
  if (status != HAL_OK)
    return status;
  const jd_limits_t limits = {
      .deadline = options->timeout_ms != 0u ? jb_monotonic_ms() + options->timeout_ms : UINT64_MAX,
      .idle_timeout_ms = idle_timeout,
      .environment_proxy =
          policy != NULL && policy->use_proxy_environment && options->proxy == NULL};
  for (uint32_t attempt = 1u;; ++attempt) {
    memset(result->message, 0, sizeof(result->message));
    bool transient = false;
    uint64_t retry_after_ms = 0u;
    if (jd_canceled(options))
      return jd_fail(result, HAL_ECANCELED, "canceled");
    status = jd_attempt(url, destination, options, attempt, &limits, result, &transient,
                        &retry_after_ms);
    if (status == HAL_OK || !transient || attempt == options->max_attempts)
      return status;
    const uint64_t delay =
        retry_after_ms > options->retry_delay_ms ? retry_after_ms : options->retry_delay_ms;
    const uint64_t now = jb_monotonic_ms();
    if (limits.deadline == UINT64_MAX ? delay > idle_timeout
                                      : now >= limits.deadline || delay >= limits.deadline - now)
      return status;
    if (!jd_delay(options, delay))
      return jd_fail(result, HAL_ECANCELED, "canceled before another attempt");
  }
}

hal_status_t jb_download_file(const char *url, const char *destination,
                              const jb_download_options_t *options, jb_download_result_t *result) {
  return jb_download_file_with_policy(url, destination, options, NULL, result);
}

hal_status_t jb_download_info(jb_download_info_t *out) {
  if (out == NULL)
    return HAL_EINVAL;
  memset(out, 0, sizeof(*out));
  const curl_version_info_data *info = curl_version_info(CURLVERSION_NOW);
  if (info == NULL || info->version == NULL)
    return HAL_EUNSUPPORTED;
  const char *backend = info->ssl_version != NULL ? info->ssl_version : "";
  if (strlen(info->version) >= sizeof(out->version) || strlen(backend) >= sizeof(out->tls_backend))
    return HAL_EOVERFLOW;
  memcpy(out->version, info->version, strlen(info->version) + 1u);
  memcpy(out->tls_backend, backend, strlen(backend) + 1u);
  out->version_number = info->version_num;
  for (const char *const *protocol = info->protocols; protocol != NULL && *protocol != NULL;
       ++protocol)
    out->https = out->https || strcmp(*protocol, "https") == 0;
  out->async_dns = (info->features & CURL_VERSION_ASYNCHDNS) != 0;
  out->threadsafe = (info->features & CURL_VERSION_THREADSAFE) != 0;
  return HAL_OK;
}

hal_status_t jb_download_global_init(void) {
  jb_download_info_t info;
  const hal_status_t status = jb_download_info(&info);
  if (status != HAL_OK)
    return status;
  const curl_version_info_data *features = curl_version_info(CURLVERSION_NOW);
  if (!info.https || !info.async_dns || !info.threadsafe || info.tls_backend[0] == '\0' ||
      (features->features & CURL_VERSION_SSL) == 0)
    return HAL_EUNSUPPORTED;
  const CURLcode code = curl_global_init(CURL_GLOBAL_DEFAULT);
  if (code == CURLE_OK)
    return HAL_OK;
  return code == CURLE_OUT_OF_MEMORY ? HAL_ENOMEM : HAL_EIO;
}

void jb_download_global_cleanup(void) {
  /* Abandoned attempts end when their blocking system call returns. */
  jb_transfer_wait_for_workers();
  curl_global_cleanup();
}

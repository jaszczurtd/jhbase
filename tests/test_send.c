#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "https_fixture.h"
#include "jb/array.h"
#include "jb/download.h"
#include "jb/filesystem.h"
#include "jb/send.h"
#include "jb/thread.h"
#include "mail_fixture.h"
#include "unity.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef JB_TEST_WRAPS_THREAD_START
#include <netinet/in.h>
#include <openssl/ssl.h>
#include <stdatomic.h>
#include <sys/socket.h>
#endif
#ifdef _WIN32
#include <process.h>
#define test_process_id _getpid
#else
#include <signal.h>
#include <unistd.h>
#define test_process_id getpid
#endif

static mf_server_t *server;
static char record[1 << 16];
static jb_send_result_t result;
#ifdef JB_TEST_TLS
static char pki[4096], root_ca[4096], leaf[4096], wrong[4096], untrusted[4096], key[4096];
#endif

static const char hello[] = "EHLO [127.0.0.1]\r\n";
static const char login_offer[] = "250-AUTH PLAIN LOGIN\r\n";

void setUp(void) { memset(&result, 0xa5, sizeof(result)); }
void tearDown(void) { mf_stop(&server); }

static jb_send_options_t send_options(void) {
  jb_send_options_t options;
  memset(&options, 0, sizeof(options));
  options.connect_timeout_ms = 20000u;
  options.timeout_ms = 30000u;
#ifdef JB_TEST_TLS
  options.ca_file = root_ca;
#endif
  return options;
}

static jb_mail_server_t mail_server(jb_mail_security_t security) {
  jb_mail_server_t target;
  memset(&target, 0, sizeof(target));
  target.host = "localhost";
  target.port = server != NULL ? mf_port(server) : 25u;
  target.security = security;
  return target;
}

static jb_mail_t simple_mail(void) {
  jb_mail_t mail;
  memset(&mail, 0, sizeof(mail));
  mail.from = "sender@test";
  mail.to = "one@test";
  mail.subject = "Status";
  mail.body = "Line\n";
  return mail;
}

#ifdef JB_TEST_WRAPS_THREAD_START
static bool refuse_thread, delay_end;
static jb_thread_fn worker_entry;
static atomic_uint ended_threads, connect_delay_ms, handshake_delay_ms;
static atomic_bool may_end;
static unsigned reaped_threads;
/* The next jb_thread_start takes this long before it starts the thread, or
 * after that. The first one tells when it began. */
static atomic_uint start_delay_ms, return_delay_ms;
static atomic_bool start_delayed;
static unsigned late_return_ms; /* return_delay_ms of the next transfer */
/* The client blocks in the read that brings it the data of this number, counted
 * from the end of the TLS handshake when reads_after_handshake is set. */
static atomic_uint read_delay_ms, reads_until_delay;
static atomic_bool reads_after_handshake;

/* A thread that still runs after the work of the worker, as one that cleans up
 * its OpenSSL data does. */
static void end_later(void *context) {
  worker_entry(context);
  for (int waits = 0; waits < 2000 && !atomic_load(&may_end); ++waits)
    jb_sleep_ms(10);
  (void)atomic_fetch_add(&ended_threads, 1u);
}
bool __real_jb_thread_try_join(jb_thread_t *thread);
bool __wrap_jb_thread_try_join(jb_thread_t *thread);
bool __wrap_jb_thread_try_join(jb_thread_t *thread) {
  const bool ended = __real_jb_thread_try_join(thread);
  reaped_threads += ended ? 1u : 0u;
  return ended;
}
int __real_connect(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_connect(int descriptor, const struct sockaddr *address, socklen_t length);
int __wrap_connect(int descriptor, const struct sockaddr *address, socklen_t length) {
  jb_sleep_ms(atomic_load(&connect_delay_ms));
  return __real_connect(descriptor, address, length);
}
int __real_SSL_connect(SSL *ssl);
int __wrap_SSL_connect(SSL *ssl);
int __wrap_SSL_connect(SSL *ssl) {
  jb_sleep_ms(atomic_load(&handshake_delay_ms));
  const int connected = __real_SSL_connect(ssl);
  if (connected == 1)
    atomic_store(&reads_after_handshake, false);
  return connected;
}
static bool is_client(int descriptor) {
  struct sockaddr_in peer;
  socklen_t length = sizeof(peer);
  return getpeername(descriptor, (struct sockaddr *)&peer, &length) == 0 &&
         peer.sin_family == AF_INET && ntohs(peer.sin_port) == mf_port(server);
}
ssize_t __real_recv(int descriptor, void *data, size_t size, int flags);
ssize_t __wrap_recv(int descriptor, void *data, size_t size, int flags);
ssize_t __wrap_recv(int descriptor, void *data, size_t size, int flags) {
  const ssize_t received = __real_recv(descriptor, data, size, flags);
  if (received > 0 && atomic_load(&reads_until_delay) != 0u &&
      !atomic_load(&reads_after_handshake) && is_client(descriptor) &&
      atomic_fetch_sub(&reads_until_delay, 1u) == 1u)
    jb_sleep_ms(atomic_load(&read_delay_ms));
  return received;
}
hal_status_t __real_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context);
hal_status_t __wrap_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context);
hal_status_t __wrap_jb_thread_start(jb_thread_t *thread, jb_thread_fn entry, void *context) {
  if (refuse_thread)
    return HAL_EAGAIN;
  const unsigned delay_ms = atomic_exchange(&start_delay_ms, 0u);
  if (delay_ms != 0u) {
    atomic_store(&start_delayed, true);
    jb_sleep_ms(delay_ms);
  }
  if (delay_end)
    worker_entry = entry;
  const hal_status_t status =
      __real_jb_thread_start(thread, delay_end ? end_later : entry, context);
  jb_sleep_ms(atomic_exchange(&return_delay_ms, 0u));
  return status;
}

static void test_a_refused_thread_is_reported(void) {
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  const jb_send_options_t limits = send_options();
  refuse_thread = true;
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  refuse_thread = false;
  TEST_ASSERT_EQUAL(HAL_EAGAIN, status);
  TEST_ASSERT_EQUAL_STRING("cannot start a transfer thread", result.message);
}
#endif

static void start(const mf_options_t *options) {
  server = mf_start(options);
  TEST_ASSERT_NOT_NULL(server);
}

/* Send mail to a plaintext server and take what it received after it stopped. */
static hal_status_t send_plain(const mf_options_t *options, const jb_mail_t *mail) {
  start(options);
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  const jb_send_options_t limits = send_options();
  const hal_status_t status = jb_mail_send(&target, mail, &limits, &result);
  mf_record(server, record, sizeof(record));
  return status;
}

static void assert_delivered(hal_status_t status) {
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, status, result.message);
  TEST_ASSERT_EQUAL_STRING("", result.message);
  TEST_ASSERT_EQUAL_INT32(0, result.transfer_error);
}

static void assert_failed(hal_status_t expected, hal_status_t status, const char *reason) {
  TEST_ASSERT_EQUAL_MESSAGE(expected, status, result.message);
  TEST_ASSERT_NOT_NULL_MESSAGE(strstr(result.message, reason), result.message);
}

static void assert_received(const char *text) {
  TEST_ASSERT_NOT_NULL_MESSAGE(strstr(record, text), record);
}

static void assert_not_received(const char *text) {
  TEST_ASSERT_NULL_MESSAGE(strstr(record, text), record);
}

static void test_a_message_arrives_as_written(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  const jb_mail_attachment_t files[] = {
      {"log.txt", "text/plain; charset=utf-8", "\x00\x01last\n", 7u},
      {"empty.bin", NULL, NULL, 0u}};
  jb_mail_t mail = simple_mail();
  mail.body = "Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87 = 1\n.dot\r\nold\rend\tx";
  mail.attachments = files;
  mail.attachment_count = COUNTOF(files);
  assert_delivered(send_plain(&options, &mail));
  TEST_ASSERT_EQUAL_UINT32(250u, result.reply);
  TEST_ASSERT_EQUAL_STRING_LEN(hello, record, sizeof(hello) - 1u);
  assert_received("MAIL FROM:<sender@test>");
  assert_received("RCPT TO:<one@test>\r\nDATA\r\n");
  assert_received("\r\nFrom: sender@test\r\nTo: one@test\r\nSubject: Status\r\nDate: ");
  assert_received("Mime-Version: 1.0\r\n");
  assert_received("Content-Type: text/plain; charset=utf-8\r\n");
  assert_received("Za=C5=BC=C3=B3=C5=82=C4=87 =3D 1\r\n..dot\r\nold\r\nend\tx\r\n");
  assert_received("Content-Disposition: attachment; filename=\"log.txt\"\r\n");
  assert_received("AAFsYXN0Cg==\r\n");
  assert_received("Content-Type: application/octet-stream\r\n");
  assert_received("filename=\"empty.bin\"");
  assert_not_received("AUTH");
}

static void test_date_is_rfc5322_in_utc(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  const jb_mail_t mail = simple_mail();
  assert_delivered(send_plain(&options, &mail));
  const char *date = strstr(record, "\r\nDate: ");
  TEST_ASSERT_NOT_NULL(date);
  char day[4], month[4], zone[6];
  int number = 0, year = 0, hour = 0, minute = 0, second = 0, used = 0;
#ifdef _MSC_VER
  const int fields = sscanf_s(date, " Date: %3s, %2d %3s %4d %2d:%2d:%2d %5s%n", day, 4u, &number,
                              month, 4u, &year, &hour, &minute, &second, zone, 6u, &used);
#else
  const int fields = sscanf(date, " Date: %3s, %2d %3s %4d %2d:%2d:%2d %5s%n", day, &number, month,
                            &year, &hour, &minute, &second, zone, &used);
#endif
  TEST_ASSERT_EQUAL_INT(8, fields);
  TEST_ASSERT_NOT_NULL(strstr("Sun Mon Tue Wed Thu Fri Sat", day));
  TEST_ASSERT_NOT_NULL(strstr("Jan Feb Mar Apr May Jun Jul Aug Sep Oct Nov Dec", month));
  TEST_ASSERT_TRUE(number >= 1 && number <= 31 && year >= 2026 && hour < 24 && minute < 60);
  TEST_ASSERT_EQUAL_STRING("+0000", zone);
  TEST_ASSERT_EQUAL_STRING_LEN("\r\n", date + used, 2u);
}

static void test_header_texts_are_encoded_and_folded(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  static const struct {
    const char *subject, *line;
  } cases[] = {
      {"", "Subject: \r\n"},
      {"a \"b\" <c>", "Subject: a \"b\" <c>\r\n"},
      {"=?x", "Subject: =?UTF-8?Q?=3D=3Fx?=\r\n"},
      {"\xc5\xbb \xe2\x82\xac_", "Subject: =?UTF-8?Q?=C5=BB=20=E2=82=AC=5F?=\r\n"},
      /* 60 characters stay readable; 61 are encoded to get a line end. */
      {"123456789012345678901234567890123456789012345678901234567890",
       "Subject: 123456789012345678901234567890123456789012345678901234567890\r\n"},
      {"1234567890123456789012345678901234567890123456789012345678901",
       "Subject: =?UTF-8?Q?1234567890123456789012345678901234567890123456789012?=\r\n"
       " =?UTF-8?Q?345678901?=\r\n"},
      /* A character of several bytes is never split between two words. */
      {"12345678901234567890123456789012345678901234567\xe2\x82\xac",
       "Subject: =?UTF-8?Q?12345678901234567890123456789012345678901234567?=\r\n"
       " =?UTF-8?Q?=E2=82=AC?=\r\n"},
  };
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    jb_mail_t mail = simple_mail();
    mail.subject = cases[index].subject;
    assert_delivered(send_plain(&options, &mail));
    assert_received(cases[index].line);
    mf_stop(&server);
  }
}

static void test_address_lists_keep_names_out_of_the_envelope(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  jb_mail_t mail = simple_mail();
  mail.from = " Raspberry Pi  < pi@test > ";
  mail.to =
      "one@test,, \"Last, \\\"First\\\"\" <two@test>, \xc5\x81ukasz <three@test>, <four@test>,";
  assert_delivered(send_plain(&options, &mail));
  assert_received("MAIL FROM:<pi@test>");
  assert_received("RCPT TO:<one@test>\r\nRCPT TO:<two@test>\r\nRCPT TO:<three@test>\r\n"
                  "RCPT TO:<four@test>\r\nDATA\r\n");
  assert_received("\r\nFrom: \"Raspberry Pi\"\r\n <pi@test>\r\n"
                  "To: one@test,\r\n \"Last, \\\"First\\\"\"\r\n <two@test>,\r\n"
                  " =?UTF-8?Q?=C5=81ukasz?=\r\n <three@test>,\r\n four@test\r\nSubject: ");
}

static void test_bad_mail_is_refused_before_any_connection(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  static const jb_mail_attachment_t unnamed = {"", NULL, "x", 1u},
                                    foreign = {"\xc4\x85", NULL, "x", 1u},
                                    injected = {"a", "text/plain\r\nX: y", "x", 1u},
                                    untyped = {"a", "", "x", 1u}, missing = {"a", NULL, NULL, 1u};
  static const char *const senders[] = {
      "",   " ",     "a@test, b@test", "a b@test", "a b",
      "a@", "@test", "a@@test",        "a@b@c",    "a@test\r\nBcc: x@y"};
  static const char *const recipients[] = {"",
                                           ",",
                                           "a@test <b@test",
                                           "\"a <b@test>",
                                           "<a@test> b",
                                           "<a> <b>",
                                           "a@test\nX: y",
                                           "a;b@test",
                                           "\xc4\x85@test",
                                           "<a@te st>",
                                           "Name <>",
                                           "b@test, <>",
                                           "b@test, \"\"",
                                           "N\xc2\x85 <a@test>",
                                           "\xff <a@test>"};
  const jb_mail_attachment_t *const files[] = {&unnamed, &foreign, &injected, &untyped, &missing};
  static const char *const bodies[] = {"\xff", "a\x01", "\x1b[0m", "\x7f", "a\xc2\x85", "\xc2\x9b"};
  static const char *const hosts[] = {"", "a b", "user@localhost", "localhost/x", "local:host"};
  start(&options);
  const jb_send_options_t limits = send_options();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  jb_mail_t mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(senders); ++index) {
    mail.from = senders[index];
    assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "address");
  }
  mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(recipients); ++index) {
    mail.to = recipients[index];
    assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "address");
  }
  mail = simple_mail();
  mail.attachment_count = 1u;
  assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "invalid");
  for (size_t index = 0; index < COUNTOF(files); ++index) {
    mail.attachments = files[index];
    assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "attachment");
  }
  mail = simple_mail();
  static const char *const subjects[] = {"a\r\nBcc: x@test", "a\tb", "\xc2\x80"};
  for (size_t index = 0; index < COUNTOF(subjects); ++index) {
    mail.subject = subjects[index];
    assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "subject");
  }
  mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(bodies); ++index) {
    mail.body = bodies[index];
    assert_failed(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, &result), "body");
  }
  mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(hosts); ++index) {
    jb_mail_server_t other = target;
    other.host = hosts[index];
    TEST_ASSERT_EQUAL_MESSAGE(HAL_EINVAL, jb_mail_send(&other, &mail, &limits, &result),
                              hosts[index]);
  }
  mf_record(server, record, sizeof(record));
  TEST_ASSERT_EQUAL_STRING("", record);
}

/* A mail line has at most 998 bytes, and nothing folds these texts. */
static void test_long_fields_are_refused(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  char address[256], field[257];
  memset(address, 'a', sizeof(address));
  memcpy(address + 249u, "@test", 6u);
  memset(field, 'f', sizeof(field));
  field[255] = '\0';
  const jb_mail_attachment_t file = {field, field, "x", 1u};
  jb_mail_t mail = simple_mail();
  mail.from = mail.to = address;
  mail.attachments = &file;
  mail.attachment_count = 1u;
  assert_delivered(send_plain(&options, &mail));
  assert_received(address);
  size_t longest = 0u;
  for (const char *line = strstr(record, "\r\nFrom: "); line != NULL; line = strstr(line, "\r\n")) {
    line += 2u;
    const size_t length = strcspn(line, "\r");
    longest = length > longest ? length : longest;
  }
  TEST_ASSERT_TRUE(longest > 255u && longest <= 998u);
  mf_stop(&server);
  field[255] = 'f';
  field[256] = '\0';
  const jb_mail_attachment_t named = {field, NULL, "x", 1u}, typed = {"a", field, "x", 1u};
  mail.attachments = &named;
  assert_failed(HAL_EINVAL, send_plain(&options, &mail), "attachment");
  mf_stop(&server);
  mail.attachments = &typed;
  assert_failed(HAL_EINVAL, send_plain(&options, &mail), "attachment");
  mf_stop(&server);
  mail = simple_mail();
  memcpy(address + 249u, "a@test", 7u);
  mail.to = address;
  assert_failed(HAL_EINVAL, send_plain(&options, &mail), "address");
}

static void test_a_mailbox_of_the_server_needs_no_host(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  jb_mail_t mail = simple_mail();
  mail.from = "robot";
  mail.to = "root, Admin <admin>";
  assert_delivered(send_plain(&options, &mail));
  assert_received("MAIL FROM:<robot>");
  assert_received("RCPT TO:<root>\r\nRCPT TO:<admin>\r\nDATA\r\n");
  assert_received("\r\nFrom: robot\r\nTo: root,\r\n \"Admin\"\r\n <admin>\r\nSubject: ");
}

static void test_arguments_are_checked(void) {
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(&target, &mail, &limits, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(NULL, &mail, &limits, &result));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(&target, NULL, &limits, &result));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(&target, &mail, NULL, &result));
  jb_send_options_t unlimited = limits;
  unlimited.timeout_ms = 0u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(&target, &mail, &unlimited, &result));
  jb_mail_server_t portless = target;
  portless.port = 0u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_mail_send(&portless, &mail, &limits, &result));
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  request.url = "https://localhost/";
  request.content_type = "text/plain";
  char response[8] = "before";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(&request, &limits, NULL));
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(NULL, &limits, &result));
  request.response = response;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(&request, &limits, &result));
  request.response_capacity = sizeof(response);
  request.body_size = 1u;
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(&request, &limits, &result));
  request.body_size = 0u;
  request.content_type = "text/plain\r\nX: y";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(&request, &limits, &result));
  TEST_ASSERT_EQUAL_STRING("before", response);
  request.content_type = "text/plain";
  request.url = "http://localhost/";
  TEST_ASSERT_EQUAL(HAL_EPERM, jb_https_post(&request, &limits, &result));
  request.url = "https://";
  TEST_ASSERT_EQUAL(HAL_EINVAL, jb_https_post(&request, &limits, &result));
}

/* Mail through a server that offers and expects a login. */
static hal_status_t send_with_login(const mf_options_t *options) {
  start(options);
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  target.user = "user";
  target.password = "pass";
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  mf_record(server, record, sizeof(record));
  return status;
}

static void test_login_comes_before_the_message(void) {
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.capabilities = login_offer;
  assert_delivered(send_with_login(&options));
  assert_received("AUTH PLAIN AHVzZXIAcGFzcw==\r\nMAIL FROM:");
  mf_stop(&server);
  static const mf_rule_t steps[] = {{"AUTH LOGIN", "334 VXNlcm5hbWU6"},
                                    {"dXNlcg==", "334 UGFzc3dvcmQ6"},
                                    {"cGFzcw==", "235 2.7.0 accepted"}};
  options.capabilities = "250-AUTH LOGIN\r\n";
  options.rules = steps;
  options.rule_count = COUNTOF(steps);
  assert_delivered(send_with_login(&options));
}

static void test_a_refused_login_reports_the_server_text(void) {
  static const mf_rule_t rule = {"AUTH", "535-5.7.8 Not accepted.\r\n535 5.7.8 See help"};
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.capabilities = "250-AUTH PLAIN\r\n";
  options.rules = &rule;
  options.rule_count = 1u;
  assert_failed(HAL_EAUTH, send_with_login(&options), "535-5.7.8 Not accepted. 5.7.8 See help");
  TEST_ASSERT_EQUAL_UINT32(535u, result.reply);
  assert_not_received("MAIL FROM");
}

/* A server that repeats the login must not put the password into a message or log. */
static void test_a_repeated_login_is_left_out(void) {
  static const struct {
    const char *reply, *text;
  } cases[] = {
      {"535 AUTH PLAIN AHVzZXIAcGFzcw== refused", "the reply repeats the login"},
      {"535 AUTH PLAIN AHVzZXIAcGF", "the reply repeats the login"},
      {"535 cGFzcw== refused", "the reply repeats the login"},
      {"535 pass refused", "the reply repeats the login"},
      {"535 user refused", "535 user refused"},
  };
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    const mf_rule_t rule = {"AUTH", cases[index].reply};
    mf_options_t options = {.security = MF_PLAINTEXT};
    options.capabilities = "250-AUTH PLAIN\r\n";
    options.rules = &rule;
    options.rule_count = 1u;
    assert_failed(HAL_EAUTH, send_with_login(&options), cases[index].text);
    TEST_ASSERT_NULL_MESSAGE(strstr(result.message, "pass"), result.message);
    TEST_ASSERT_NULL_MESSAGE(strstr(result.message, "cGFz"), result.message);
    TEST_ASSERT_NULL_MESSAGE(strstr(result.message, "AHVz"), result.message);
    mf_stop(&server);
  }
}

static void test_a_missing_login_keeps_the_message(void) {
  static const struct {
    const char *offer, *reason;
  } cases[] = {{NULL, "no supported login"}, {"250-AUTH GSSAPI\r\n", "Login denied"}};
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    mf_options_t options = {.security = MF_PLAINTEXT};
    options.capabilities = cases[index].offer;
    assert_failed(HAL_EAUTH, send_with_login(&options), cases[index].reason);
    mf_stop(&server);
    assert_not_received("Subject:");
  }
}

static void test_refusals_name_the_reason(void) {
  static const struct {
    mf_rule_t rule;
    hal_status_t status;
    const char *text;
  } cases[] = {
      {{"", "421 4.3.0 too busy"}, HAL_EAGAIN, "421 4.3.0 too busy"},
      {{"", "554 no service"}, HAL_EPROTO, "554 no service"},
      {{"MAIL", "550 5.7.1 sender refused"},
       HAL_EPROTO,
       "MAIL failed: 550: 550 5.7.1 sender refused"},
      {{"MAIL", "530 5.7.0 login first"}, HAL_EAUTH, "530 5.7.0 login first"},
      {{"RCPT", "451 4.7.1 greylisted"}, HAL_EAGAIN, "451 4.7.1 greylisted"},
      {{"DATA", "554 5.5.1 no"}, HAL_EPROTO, "554 5.5.1 no"},
      {{".", "552 5.3.4 too large"}, HAL_EPROTO, "552 5.3.4 too large"},
  };
  const jb_mail_t mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    mf_options_t options = {.security = MF_PLAINTEXT};
    options.rules = &cases[index].rule;
    options.rule_count = 1u;
    assert_failed(cases[index].status, send_plain(&options, &mail), cases[index].text);
    TEST_ASSERT_EQUAL_UINT32(strtoul(cases[index].rule.reply, NULL, 10), result.reply);
    mf_stop(&server);
  }
}

/* The steps before the message: a plaintext server that offers STARTTLS refuses it. */
static void test_refused_session_steps(void) {
  static const char offer[] = "250-STARTTLS\r\n250-AUTH PLAIN\r\n";
  static const struct {
    mf_rule_t rules[2];
    jb_mail_security_t security;
    hal_status_t status;
    uint32_t reply;
  } cases[] = {
      {{{"EHLO", "502 no"}, {"HELO", "421 later"}}, JB_MAIL_PLAINTEXT, HAL_EAGAIN, 421u},
      {{{"EHLO", "502 no"}, {"HELO", "550 no"}}, JB_MAIL_PLAINTEXT, HAL_EPROTO, 550u},
      {{{"EHLO", "502 no"}, {"HELO", "334 what"}}, JB_MAIL_PLAINTEXT, HAL_EPROTO, 334u},
      {{{"EHLO", "451 later"}, {"", "220 hi"}}, JB_MAIL_STARTTLS, HAL_EAGAIN, 451u},
      {{{"STARTTLS", "454 later"}, {"", "220 hi"}}, JB_MAIL_STARTTLS, HAL_EAGAIN, 454u},
      {{{"STARTTLS", "501 no"}, {"", "220 hi"}}, JB_MAIL_STARTTLS, HAL_EPROTO, 501u},
      {{{"AUTH", "454 4.7.0 later"}, {"", "220 hi"}}, JB_MAIL_PLAINTEXT, HAL_EAGAIN, 454u},
      {{{"AUTH", "504 5.5.4 no"}, {"", "220 hi"}}, JB_MAIL_PLAINTEXT, HAL_EAUTH, 504u},
  };
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    const mf_options_t options = {.security = MF_PLAINTEXT,
                                  .capabilities = offer,
                                  .rules = cases[index].rules,
                                  .rule_count = COUNTOF(cases[index].rules)};
    start(&options);
    jb_mail_server_t target = mail_server(cases[index].security);
    target.user = "user";
    target.password = "secret";
    const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
    mf_record(server, record, sizeof(record));
    mf_stop(&server);
    TEST_ASSERT_EQUAL_MESSAGE(cases[index].status, status, result.message);
    TEST_ASSERT_EQUAL_UINT32(cases[index].reply, result.reply);
    assert_not_received("MAIL FROM");
  }
}

/* The text of a server reaches terminals and logs. */
static void test_server_text_is_made_readable(void) {
  static const mf_rule_t rule = {
      "MAIL", "550-\x1b[31mno\xe9 way\xc2\x9b\r\n550 Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87"};
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.rules = &rule;
  options.rule_count = 1u;
  const jb_mail_t mail = simple_mail();
  assert_failed(HAL_EPROTO, send_plain(&options, &mail),
                "550-?[31mno? way? Za\xc5\xbc\xc3\xb3\xc5\x82\xc4\x87");
}

static void test_mail_ignores_the_proxy_environment(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  const jb_mail_t mail = simple_mail();
  char address[64];
  (void)snprintf(address, sizeof(address), "http://127.0.0.1:%u", (unsigned)hf_unused_port());
  TEST_ASSERT_TRUE(hf_set_environment("all_proxy", address));
  const hal_status_t status = send_plain(&options, &mail);
  TEST_ASSERT_TRUE(hf_set_environment("all_proxy", NULL));
  assert_delivered(status);
}

static void test_refused_recipients(void) {
  static const mf_rule_t one[] = {{"RCPT TO:<bad@test>", "550 5.1.1 unknown"}},
                         all[] = {{"RCPT", "550 5.1.1 unknown"}};
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.rules = one;
  options.rule_count = 1u;
  jb_mail_t mail = simple_mail();
  mail.to = "bad@test, good@test";
  assert_failed(HAL_EPROTO, send_plain(&options, &mail), "550 5.1.1 unknown");
  mf_stop(&server);
  mail.allow_refused_recipients = true;
  assert_delivered(send_plain(&options, &mail));
  assert_received("RCPT TO:<good@test>\r\nDATA\r\n");
  mf_stop(&server);
  options.rules = all;
  assert_failed(HAL_EPROTO, send_plain(&options, &mail), "550 5.1.1 unknown");
  assert_not_received("Subject:");
}

static void test_a_lost_connection_is_an_error(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  start(&options);
  jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  target.port = hf_unused_port();
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  TEST_ASSERT_EQUAL(HAL_EIO, jb_mail_send(&target, &mail, &limits, &result));
  TEST_ASSERT_EQUAL_UINT32(0u, result.reply);
  TEST_ASSERT_NOT_EQUAL('\0', result.message[0]);
}

static void test_a_silent_server_hits_the_time_limit(void) {
  static const mf_rule_t silent[] = {{"", NULL}, {"MAIL", NULL}, {".", NULL}};
  const jb_mail_t mail = simple_mail();
  for (size_t index = 0; index < COUNTOF(silent); ++index) {
    mf_options_t options = {.security = MF_PLAINTEXT};
    options.rules = &silent[index];
    options.rule_count = 1u;
    start(&options);
    const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
    jb_send_options_t limits = send_options();
    limits.timeout_ms = 1000u;
    const uint64_t started = jb_monotonic_ms();
    TEST_ASSERT_EQUAL_MESSAGE(HAL_ETIMEOUT, jb_mail_send(&target, &mail, &limits, &result),
                              result.message);
    TEST_ASSERT_TRUE(jb_monotonic_ms() - started >= 900u);
    TEST_ASSERT_NOT_EQUAL('\0', result.message[0]);
    mf_stop(&server);
  }
}

/* Milliseconds until no worker runs, also no abandoned one. */
static uint64_t wait_for_workers(void) {
  const uint64_t started = jb_monotonic_ms();
  TEST_ASSERT_EQUAL(HAL_OK, jb_download_global_init());
  jb_download_global_cleanup();
  return jb_monotonic_ms() - started;
}

static bool message_arrived(void *context) {
  (void)context;
  mf_record(server, record, sizeof(record));
  return strstr(record, "\r\n.\r\n") != NULL;
}

/* Counts down to the poll that cancels. */
static bool canceled_at_the_last_poll(void *context) {
  unsigned *polls = context;
  return *polls == 0u || --*polls == 0u;
}

/* True only after the polls that come before the transfer. */
static unsigned waiting_polls;
static bool canceled_while_waiting(void *context) {
  (void)context;
  return ++waiting_polls > 4u;
}

static bool wait_a_while(void *context) {
  jb_sleep_ms(*(const uint32_t *)context);
  return false;
}

/* Cancel a delivery to a server silent after `command`; the worker ends too. */
static void cancel_delivery(const char *command, jb_mail_security_t security,
                            bool (*canceled)(void *)) {
  static mf_rule_t silent; /* the server uses it until tearDown */
  silent.command = command;
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.rules = &silent;
  options.rule_count = 1u;
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(security);
  jb_send_options_t limits = send_options();
  limits.canceled = canceled;
  waiting_polls = 0u;
  assert_failed(HAL_ECANCELED, jb_mail_send(&target, &mail, &limits, &result), "canceled");
  TEST_ASSERT_LESS_THAN_UINT64(5000u, wait_for_workers());
}

/* What ends the call before the transfer keeps the server out of it. */
static void test_a_call_that_ended_early_sends_nothing(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  jb_send_options_t limits = send_options();
  unsigned polls = 1u;
  limits.canceled = canceled_at_the_last_poll;
  limits.context = &polls;
  assert_failed(HAL_ECANCELED, jb_mail_send(&target, &mail, &limits, &result), "canceled");
  TEST_ASSERT_EQUAL_UINT(0u, polls);
  /* The limit counts from the entry and ends during the poll. */
  uint32_t delay = 60u;
  limits.canceled = wait_a_while;
  limits.context = &delay;
  limits.timeout_ms = 50u;
  assert_failed(HAL_ETIMEOUT, jb_mail_send(&target, &mail, &limits, &result), "time limit");
  mf_record(server, record, sizeof(record));
  TEST_ASSERT_EQUAL_STRING("", record);
}

static void test_cancellation_stops_a_waiting_worker(void) {
  cancel_delivery("", JB_MAIL_PLAINTEXT, canceled_while_waiting);
}

static void test_cancellation_stops_a_tls_handshake(void) {
  cancel_delivery("", JB_MAIL_TLS, canceled_while_waiting);
}

/* libcurl waits for the final reply in one blocking call and looks up about once
 * a second, so the caller leaves without the worker, which ends soon after. */
static void test_cancellation_leaves_a_blocked_worker(void) {
  cancel_delivery(".", JB_MAIL_PLAINTEXT, message_arrived);
}

#ifdef JB_TEST_WRAPS_THREAD_START
/* A thread left behind could use OpenSSL while the process exits. One that is
 * still ending holds up no other call, only the cleanup. */
static void test_ended_workers_are_joined(void) {
  const mf_options_t options = {.security = MF_PLAINTEXT};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  const jb_send_options_t limits = send_options();
  (void)wait_for_workers();
  delay_end = true;
  for (int calls = 0; calls < 3; ++calls) {
    assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
    jb_sleep_ms(50); /* lets the worker finish its work */
  }
  delay_end = false;
  TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&ended_threads));
  atomic_store(&may_end, true);
  reaped_threads = 0u;
  for (int calls = 0; calls < 200 && reaped_threads < 3u; ++calls) {
    jb_sleep_ms(10);
    assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
  }
  TEST_ASSERT_GREATER_OR_EQUAL_UINT(3u, reaped_threads);
  TEST_ASSERT_EQUAL_UINT(3u, atomic_load(&ended_threads));
  delay_end = true;
  assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
  delay_end = false;
  (void)wait_for_workers();
  TEST_ASSERT_EQUAL_UINT(4u, atomic_load(&ended_threads));
}

typedef struct {
  const jb_mail_server_t *target;
  jb_send_result_t result;
  hal_status_t status;
} late_call_t;

static void send_with_a_late_thread(void *context) {
  late_call_t *call = context;
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  atomic_store(&start_delay_ms, 2000u);
  call->status = jb_mail_send(call->target, &mail, &limits, &call->result);
}

/* The system can take long to start a thread. That holds up neither another
 * call nor the limit of the same one, which then sends nothing. */
static void test_a_late_thread_delays_only_its_own_call(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  jb_send_options_t limits = send_options();
  late_call_t late = {.target = &target};
  jb_thread_t thread;
  atomic_store(&start_delayed, false);
  TEST_ASSERT_EQUAL(HAL_OK, jb_thread_start(&thread, send_with_a_late_thread, &late));
  while (!atomic_load(&start_delayed))
    jb_sleep_ms(1u);
  const uint64_t started = jb_monotonic_ms();
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  const uint64_t elapsed = jb_monotonic_ms() - started;
  jb_thread_join(&thread);
  assert_delivered(status);
  TEST_ASSERT_LESS_THAN_UINT64(1500u, elapsed);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_OK, late.status, late.result.message);
  mf_stop(&server);

  start(&options);
  const jb_mail_server_t unused = mail_server(JB_MAIL_PLAINTEXT);
  limits.timeout_ms = 200u;
  atomic_store(&start_delay_ms, 400u);
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, jb_mail_send(&unused, &mail, &limits, &result));
  (void)wait_for_workers();
  mf_record(server, record, sizeof(record));
  TEST_ASSERT_EQUAL_STRING("", record);
}

/* The caller can learn late that its thread runs. What has ended the call by
 * then keeps the server out of it. */
static bool canceled_soon(void *context) {
  uint64_t *first_poll_ms = context;
  const uint64_t now = jb_monotonic_ms();
  if (*first_poll_ms == 0u)
    *first_poll_ms = now;
  return now - *first_poll_ms >= 80u;
}

typedef hal_status_t (*send_fn)(const jb_send_options_t *limits);

static hal_status_t send_simple_mail(const jb_send_options_t *limits) {
  static const mf_options_t options = {.security = MF_PLAINTEXT};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  atomic_store(&return_delay_ms, late_return_ms);
  const hal_status_t status = jb_mail_send(&target, &mail, limits, &result);
  (void)wait_for_workers();
  mf_record(server, record, sizeof(record));
  mf_stop(&server);
  return status;
}

static void check_a_late_return_of_the_start(send_fn send, const char *request) {
  jb_send_options_t limits = send_options();
  uint64_t first_poll_ms = 0u;
  limits.canceled = canceled_soon;
  limits.context = &first_poll_ms;
  late_return_ms = 300u;
  assert_failed(HAL_ECANCELED, send(&limits), "canceled");
  TEST_ASSERT_EQUAL_STRING("", record);
  limits = send_options();
  limits.timeout_ms = 100u;
  assert_failed(HAL_ETIMEOUT, send(&limits), "time limit");
  TEST_ASSERT_EQUAL_STRING("", record);
  limits = send_options();
  limits.connect_timeout_ms = 500u; /* it counts from the start of the transfer */
  late_return_ms = 1000u;
  const hal_status_t status = send(&limits);
  late_return_ms = 0u;
  assert_delivered(status);
  assert_received(request);
}

static void test_a_late_return_of_the_start(void) {
  check_a_late_return_of_the_start(send_simple_mail, "Subject: Status");
}

/* libcurl cannot end a connect() that blocks, so the caller does. */
static void check_blocked_step(const mf_options_t *options, jb_mail_security_t security,
                               atomic_uint *delay_ms) {
  start(options);
  const jb_mail_t mail = simple_mail();
  jb_mail_server_t target = mail_server(security);
  target.user = "user";
  target.password = "pass";
  jb_send_options_t limits = send_options();
  limits.connect_timeout_ms = 300u; /* enough to reach the handshake */
  atomic_store(delay_ms, 2000u);
  const uint64_t started = jb_monotonic_ms();
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  const uint64_t elapsed = jb_monotonic_ms() - started;
  atomic_store(delay_ms, 0u);
  assert_failed(HAL_ETIMEOUT, status, "time limit");
  TEST_ASSERT_LESS_THAN_UINT64(1500u, elapsed);
  (void)wait_for_workers();
  mf_stop(&server);
}

static void test_a_blocked_connection_ends_at_its_limit(void) {
  static const mf_options_t plaintext = {.security = MF_PLAINTEXT};
  const mf_options_t tls = {.security = MF_STARTTLS, .certificate = leaf, .key = key};
  check_blocked_step(&plaintext, JB_MAIL_PLAINTEXT, &connect_delay_ms);
  check_blocked_step(&tls, JB_MAIL_STARTTLS, &handshake_delay_ms);
}

/* The greeting, the capabilities and the login belong to the connection. */
static void test_a_blocked_session_start_ends_at_the_connection_limit(void) {
  static const struct {
    mf_security_t offered;
    jb_mail_security_t wanted;
    unsigned reads;
  } cases[] = {{MF_PLAINTEXT, JB_MAIL_PLAINTEXT, 1u}, /* greeting */
               {MF_PLAINTEXT, JB_MAIL_PLAINTEXT, 2u}, /* EHLO */
               {MF_PLAINTEXT, JB_MAIL_PLAINTEXT, 3u}, /* AUTH */
               {MF_STARTTLS, JB_MAIL_STARTTLS, 1u},
               {MF_TLS, JB_MAIL_TLS, 1u}};
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    const mf_options_t options = {.security = cases[index].offered,
                                  .certificate = leaf,
                                  .key = key,
                                  .capabilities = login_offer};
    atomic_store(&reads_after_handshake, cases[index].offered != MF_PLAINTEXT);
    atomic_store(&reads_until_delay, cases[index].reads);
    check_blocked_step(&options, cases[index].wanted, &read_delay_ms);
    TEST_ASSERT_EQUAL_UINT(0u, atomic_load(&reads_until_delay));
  }
}
#endif

/* libcurl waits about a second for the reply to QUIT. The server has accepted the
 * message by then, so only the worker waits. */
static void test_an_unanswered_quit_changes_nothing(void) {
  static const mf_rule_t silent = {"QUIT", NULL};
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.rules = &silent;
  options.rule_count = 1u;
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(JB_MAIL_PLAINTEXT);
  const jb_send_options_t limits = send_options();
  assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
  TEST_ASSERT_GREATER_THAN_UINT64(300u, wait_for_workers());
}

/* The connection limit ends with the connection, not with the exchange. */
static void expect_total_limit(const mf_options_t *options, jb_mail_security_t security) {
  start(options);
  const jb_mail_t mail = simple_mail();
  const jb_mail_server_t target = mail_server(security);
  jb_send_options_t limits = send_options();
  limits.connect_timeout_ms = 1000u;
  limits.timeout_ms = 2000u;
  const uint64_t started = jb_monotonic_ms();
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  const uint64_t elapsed = jb_monotonic_ms() - started;
  mf_stop(&server);
  TEST_ASSERT_EQUAL_MESSAGE(HAL_ETIMEOUT, status, result.message);
  TEST_ASSERT_GREATER_THAN_UINT64(1900u, elapsed);
}

static void test_the_connection_limit_ends_with_the_connection(void) {
  static const mf_rule_t silent = {"MAIL", NULL};
  mf_options_t options = {.security = MF_PLAINTEXT};
  options.rules = &silent;
  options.rule_count = 1u;
  expect_total_limit(&options, JB_MAIL_PLAINTEXT);
#ifdef JB_TEST_TLS
  options.certificate = leaf;
  options.key = key;
  options.security = MF_STARTTLS;
  expect_total_limit(&options, JB_MAIL_STARTTLS);
  options.security = MF_TLS;
  expect_total_limit(&options, JB_MAIL_TLS);
#endif
}

#ifdef JB_TEST_TLS
static hal_status_t send_secure(mf_security_t offered, const char *certificate,
                                jb_mail_security_t wanted) {
  const mf_options_t options = {.security = offered,
                                .certificate = certificate,
                                .key = key,
                                .capabilities = "250-AUTH PLAIN\r\n"};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  jb_mail_server_t target = mail_server(wanted);
  target.user = "user";
  target.password = "pass";
  const hal_status_t status = jb_mail_send(&target, &mail, &limits, &result);
  mf_stop(&server);
  return status;
}

static void test_mail_over_tls(void) {
  static const char upgraded[] = "EHLO [127.0.0.1]\r\nSTARTTLS\r\n[TLS]\nEHLO [127.0.0.1]\r\nAUTH ";
  static const char implicit[] = "[TLS]\nEHLO [127.0.0.1]\r\nAUTH ";
  mf_options_t options = {.security = MF_STARTTLS,
                          .certificate = leaf,
                          .key = key,
                          .capabilities = "250-AUTH PLAIN\r\n"};
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  start(&options);
  jb_mail_server_t target = mail_server(JB_MAIL_STARTTLS);
  target.user = "user";
  target.password = "pass";
  assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
  mf_record(server, record, sizeof(record));
  TEST_ASSERT_EQUAL_STRING_LEN(upgraded, record, sizeof(upgraded) - 1u);
  mf_stop(&server);
  options.security = MF_TLS;
  start(&options);
  target.port = mf_port(server);
  target.security = JB_MAIL_TLS;
  assert_delivered(jb_mail_send(&target, &mail, &limits, &result));
  mf_record(server, record, sizeof(record));
  TEST_ASSERT_EQUAL_STRING_LEN(implicit, record, sizeof(implicit) - 1u);
}

static void test_tls_is_never_skipped(void) {
  static const mf_options_t options = {.security = MF_PLAINTEXT,
                                       .capabilities = "250-AUTH PLAIN\r\n"};
  start(&options);
  const jb_mail_t mail = simple_mail();
  const jb_send_options_t limits = send_options();
  jb_mail_server_t target = mail_server(JB_MAIL_STARTTLS);
  target.user = "user";
  target.password = "pass";
  assert_failed(HAL_EPROTO, jb_mail_send(&target, &mail, &limits, &result), "STARTTLS");
  mf_record(server, record, sizeof(record));
  assert_not_received("AUTH");
  assert_not_received("MAIL");
  mf_stop(&server);
  static const mf_security_t offers[] = {MF_STARTTLS, MF_TLS};
  static const jb_mail_security_t wanted[] = {JB_MAIL_STARTTLS, JB_MAIL_TLS};
  for (size_t index = 0; index < COUNTOF(offers); ++index) {
    TEST_ASSERT_EQUAL(HAL_EAUTH, send_secure(offers[index], wrong, wanted[index]));
    TEST_ASSERT_EQUAL(HAL_EAUTH, send_secure(offers[index], untrusted, wanted[index]));
  }
}

static hal_status_t post(const char *answer, jb_https_post_t *request,
                         const jb_send_options_t *limits) {
  mf_options_t options = {.security = MF_TLS};
  options.certificate = leaf;
  options.key = key;
  options.http_response = answer;
  start(&options);
  char url[128];
  (void)snprintf(url, sizeof(url), "https://localhost:%u/bot-secret/send",
                 (unsigned)mf_port(server));
  request->url = url;
  request->content_type = "application/json";
  if (request->body == NULL)
    request->body = "{\"a\":1}";
  request->body_size = 7u;
#ifdef JB_TEST_WRAPS_THREAD_START
  atomic_store(&return_delay_ms, late_return_ms);
#endif
  const hal_status_t status = jb_https_post(request, limits, &result);
  mf_record(server, record, sizeof(record));
  mf_stop(&server);
  TEST_ASSERT_NULL(strstr(result.message, "secret"));
  return status;
}

static void test_post_returns_the_response(void) {
  static const struct {
    const char *answer;
    hal_status_t status;
    uint32_t reply;
    const char *body;
    bool cut;
  } cases[] = {
      {"HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntrue", HAL_OK, 200u, "true", false},
      {"HTTP/1.1 200 OK\r\nContent-Length: 10\r\n\r\n1234567890", HAL_OK, 200u, "1234567", true},
      {"HTTP/1.1 200 OK\r\nContent-Length: 7\r\n\r\n1234567", HAL_OK, 200u, "1234567", false},
      {"HTTP/1.1 204 No Content\r\n\r\n", HAL_OK, 204u, "", false},
      {"220 mail.test ESMTP\r\n", HAL_EPROTO, 0u, "", false},
      {"HTTP/1.1 400 Bad\r\nContent-Length: 3\r\n\r\nbad", HAL_EPROTO, 400u, "bad", false},
      {"HTTP/1.1 401 No\r\nContent-Length: 2\r\n\r\nno", HAL_EAUTH, 401u, "no", false},
      {"HTTP/1.1 503 Busy\r\nContent-Length: 0\r\n\r\n", HAL_EAGAIN, 503u, "", false},
      {"HTTP/1.1 302 Moved\r\nLocation: https://localhost:1/\r\nContent-Length: 0\r\n\r\n",
       HAL_EPROTO, 302u, "", false},
  };
  const jb_send_options_t limits = send_options();
  for (size_t index = 0; index < COUNTOF(cases); ++index) {
    char response[8];
    memset(response, 'x', sizeof(response));
    jb_https_post_t request;
    memset(&request, 0, sizeof(request));
    request.response = response;
    request.response_capacity = sizeof(response);
    TEST_ASSERT_EQUAL_MESSAGE(cases[index].status, post(cases[index].answer, &request, &limits),
                              result.message);
    TEST_ASSERT_EQUAL_UINT32(cases[index].reply, result.reply);
    TEST_ASSERT_EQUAL_STRING(cases[index].body, response);
    TEST_ASSERT_EQUAL_size_t(strlen(cases[index].body), result.response_size);
    TEST_ASSERT_EQUAL(cases[index].cut, result.response_cut);
    TEST_ASSERT_EQUAL(cases[index].status == HAL_OK, result.message[0] == '\0');
    assert_received("[TLS]\nPOST /bot-secret/send HTTP/1.1\r\n");
    assert_received("Content-Type: application/json\r\n");
    assert_received("\r\n\r\n{\"a\":1}");
  }
}

static hal_status_t post_with_proxy(const char *variable, bool use_environment) {
  static const char answer[] = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntrue";
  const jb_send_options_t limits = send_options();
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  request.use_proxy_environment = use_environment;
  TEST_ASSERT_TRUE(hf_set_environment("https_proxy", variable));
  const hal_status_t status = post(answer, &request, &limits);
  TEST_ASSERT_TRUE(hf_set_environment("https_proxy", NULL));
  return status;
}

static void test_post_through_the_proxy_of_the_environment(void) {
  hf_server_t *proxy = hf_proxy_start();
  TEST_ASSERT_NOT_NULL(proxy);
  char address[64];
  (void)snprintf(address, sizeof(address), "http://127.0.0.1:%u", (unsigned)hf_server_port(proxy));
  const hal_status_t direct = post_with_proxy(address, false);
  const uint32_t unused = hf_server_connections(proxy);
  const hal_status_t proxied = post_with_proxy(address, true);
  const uint32_t used = hf_server_connections(proxy);
  /* A refusal of the proxy is no lost connection. */
  hf_proxy_require(proxy, "Basic realm=\"jhbase\"", "Basic none");
  const hal_status_t refused = post_with_proxy(address, true);
  const jb_send_result_t refusal = result;
  hf_proxy_require(proxy, NULL, NULL);
  char closed[128];
  (void)snprintf(closed, sizeof(closed), "https://localhost:%u/", (unsigned)hf_unused_port());
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  request.url = closed;
  request.content_type = "text/plain";
  request.use_proxy_environment = true;
  const jb_send_options_t limits = send_options();
  TEST_ASSERT_TRUE(hf_set_environment("https_proxy", address));
  const hal_status_t unreachable = jb_https_post(&request, &limits, &result);
  TEST_ASSERT_TRUE(hf_set_environment("https_proxy", NULL));
  hf_server_stop(&proxy);
  TEST_ASSERT_EQUAL(HAL_OK, direct);
  TEST_ASSERT_EQUAL_UINT32(0u, unused);
  TEST_ASSERT_EQUAL(HAL_OK, proxied);
  TEST_ASSERT_EQUAL_UINT32(1u, used);
  TEST_ASSERT_EQUAL(HAL_EAUTH, refused);
  TEST_ASSERT_EQUAL_UINT32(407u, refusal.reply);
  TEST_ASSERT_EQUAL_STRING("the proxy refused the connection", refusal.message);
  TEST_ASSERT_EQUAL(HAL_EAGAIN, unreachable);
  TEST_ASSERT_EQUAL_UINT32(502u, result.reply);
  /* libcurl's own text would repeat this URL. */
  TEST_ASSERT_NOT_EQUAL(HAL_OK, post_with_proxy("http://test:proxy-secret@127.0.0.1:bad", true));
}

static void test_post_limits_and_verification(void) {
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  jb_send_options_t limits = send_options();
  assert_delivered(post("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntrue", &request, &limits));
  limits.timeout_ms = 1000u;
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, post("", &request, &limits));
  TEST_ASSERT_NOT_EQUAL('\0', result.message[0]);
  /* The connection limit is over once the request goes out. */
  limits.connect_timeout_ms = 800u;
  limits.timeout_ms = 1800u;
  const uint64_t started = jb_monotonic_ms();
  TEST_ASSERT_EQUAL(HAL_ETIMEOUT, post("", &request, &limits));
  TEST_ASSERT_GREATER_THAN_UINT64(1700u, jb_monotonic_ms() - started);
  limits = send_options();
  limits.ca_file = untrusted;
  TEST_ASSERT_EQUAL(HAL_EAUTH, post("HTTP/1.1 200 OK\r\n\r\n", &request, &limits));
  TEST_ASSERT_NULL_MESSAGE(strstr(record, "POST"), record);
}

#ifdef JB_TEST_WRAPS_THREAD_START
static hal_status_t send_simple_post(const jb_send_options_t *limits) {
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  return post("HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntrue", &request, limits);
}

static void test_a_late_return_of_the_start_of_a_post(void) {
  check_a_late_return_of_the_start(send_simple_post, "{\"a\":1}");
}
#endif

static void test_post_and_response_can_share_a_buffer(void) {
  static const char answer[] = "HTTP/1.1 200 OK\r\nContent-Length: 4\r\n\r\ntrue";
  const jb_send_options_t limits = send_options();
  char shared[] = "{\"a\":1}";
  jb_https_post_t request;
  memset(&request, 0, sizeof(request));
  request.body = shared;
  request.response = shared;
  request.response_capacity = sizeof(shared);
  assert_delivered(post(answer, &request, &limits));
  assert_received("\r\n\r\n{\"a\":1}");
  TEST_ASSERT_EQUAL_STRING("true", shared);
}

static bool prepare_pki(const char *root, const char *openssl) {
  char output[4096];
  size_t required = 0;
  if (jb_fs_path_join(root, "pki", pki, sizeof(pki), &required) != HAL_OK ||
      jb_fs_mkdir(pki, true) != HAL_OK)
    return false;
  if (hf_pki_create(openssl, pki, 1u, 1u, output, sizeof(output)) != HAL_OK) {
    fprintf(stderr, "Cannot create the test PKI with %s:\n%s\n", openssl, output);
    return false;
  }
  return jb_fs_path_join(pki, "root.pem", root_ca, sizeof(root_ca), &required) == HAL_OK &&
         jb_fs_path_join(pki, "leaf.pem", leaf, sizeof(leaf), &required) == HAL_OK &&
         jb_fs_path_join(pki, "wrong.pem", wrong, sizeof(wrong), &required) == HAL_OK &&
         jb_fs_path_join(pki, "untrusted.pem", untrusted, sizeof(untrusted), &required) == HAL_OK &&
         jb_fs_path_join(pki, "leaf.key", key, sizeof(key), &required) == HAL_OK;
}
#endif

int main(int argc, char **argv) {
  if (argc != 3) {
    fprintf(stderr, "Usage: test_send WORK_PREFIX OPENSSL\n");
    return 2;
  }
  char cwd[4096], name[4096], root[4096];
  size_t required = 0;
  const int count =
      snprintf(name, sizeof(name), "%s-%lu", argv[1], (unsigned long)test_process_id());
#ifndef _WIN32
  /* Only the server of this test writes to closed connections. */
  (void)signal(SIGPIPE, SIG_IGN);
#endif
  if (count < 0 || (size_t)count >= sizeof(name) ||
      jb_fs_cwd(cwd, sizeof(cwd), &required) != HAL_OK ||
      jb_fs_path_join(cwd, name, root, sizeof(root), &required) != HAL_OK ||
      jb_fs_mkdir(root, true) != HAL_OK || !hf_init() || jb_download_global_init() != HAL_OK) {
    fprintf(stderr, "Cannot prepare the send fixture\n");
    return 2;
  }
#ifdef JB_TEST_TLS
  if (!prepare_pki(root, argv[2]))
    return 2;
#endif
  UNITY_BEGIN();
  RUN_TEST(test_a_message_arrives_as_written);
  RUN_TEST(test_date_is_rfc5322_in_utc);
  RUN_TEST(test_header_texts_are_encoded_and_folded);
  RUN_TEST(test_address_lists_keep_names_out_of_the_envelope);
  RUN_TEST(test_bad_mail_is_refused_before_any_connection);
  RUN_TEST(test_long_fields_are_refused);
  RUN_TEST(test_a_mailbox_of_the_server_needs_no_host);
  RUN_TEST(test_arguments_are_checked);
  RUN_TEST(test_login_comes_before_the_message);
  RUN_TEST(test_a_refused_login_reports_the_server_text);
  RUN_TEST(test_a_repeated_login_is_left_out);
  RUN_TEST(test_a_missing_login_keeps_the_message);
  RUN_TEST(test_refusals_name_the_reason);
  RUN_TEST(test_refused_session_steps);
  RUN_TEST(test_server_text_is_made_readable);
  RUN_TEST(test_mail_ignores_the_proxy_environment);
  RUN_TEST(test_refused_recipients);
  RUN_TEST(test_a_lost_connection_is_an_error);
#ifdef JB_TEST_WRAPS_THREAD_START
  RUN_TEST(test_a_refused_thread_is_reported);
  RUN_TEST(test_ended_workers_are_joined);
  RUN_TEST(test_a_blocked_connection_ends_at_its_limit);
  RUN_TEST(test_a_blocked_session_start_ends_at_the_connection_limit);
  RUN_TEST(test_a_late_thread_delays_only_its_own_call);
  RUN_TEST(test_a_late_return_of_the_start);
#endif
  RUN_TEST(test_a_silent_server_hits_the_time_limit);
  RUN_TEST(test_the_connection_limit_ends_with_the_connection);
  RUN_TEST(test_a_call_that_ended_early_sends_nothing);
  RUN_TEST(test_cancellation_stops_a_waiting_worker);
  RUN_TEST(test_cancellation_stops_a_tls_handshake);
  RUN_TEST(test_cancellation_leaves_a_blocked_worker);
  RUN_TEST(test_an_unanswered_quit_changes_nothing);
#ifdef JB_TEST_TLS
  RUN_TEST(test_mail_over_tls);
  RUN_TEST(test_tls_is_never_skipped);
  RUN_TEST(test_post_returns_the_response);
  RUN_TEST(test_post_through_the_proxy_of_the_environment);
  RUN_TEST(test_post_limits_and_verification);
#ifdef JB_TEST_WRAPS_THREAD_START
  RUN_TEST(test_a_late_return_of_the_start_of_a_post);
#endif
  RUN_TEST(test_post_and_response_can_share_a_buffer);
#endif
  const int failures = UNITY_END();
  jb_download_global_cleanup();
  hf_shutdown();
  if (failures == 0 && jb_fs_remove(root, true) != HAL_OK)
    return 3;
  return failures == 0 ? 0 : 1;
}

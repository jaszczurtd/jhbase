# Sending messages

`jb/send.h` sends mail over SMTP and single HTTPS POST requests from host
programs on Linux and Windows. Enable `JHBASE_HOST=ON`, `JHBASE_DOWNLOAD=ON`
and `JHBASE_SEND=ON`, then link `jb::send`. It shares libcurl, TLS verification
and the worker thread with [`jb::download`](download.md); call
`jb_download_global_init()` before the first message and
`jb_download_global_cleanup()` after the last one.

Every call sends once. A repeated message would arrive twice, so the module
never retries, and after a timeout, a cancellation or a lost connection the
receiver may still have accepted the message.

## Mail

`jb_mail_send(server, mail, options, result)` connects directly to one SMTP
server and ignores proxy settings of the environment:

- `server.security` selects the protection. `JB_MAIL_STARTTLS`, the default,
  upgrades the session before the login and ends the call when the server
  offers no STARTTLS. `JB_MAIL_TLS` starts with TLS, as on port 465.
  `JB_MAIL_PLAINTEXT` encrypts nothing.
- With `server.user`, the message leaves only after a successful login by
  `PLAIN` or `LOGIN`. A server that offers no login gives `HAL_EAUTH`.
- `mail.from` is one address and `mail.to` a comma-separated list, each as
  `user@host` or `Name <user@host>`. Quote a name that contains a comma. `user`
  without a host is a mailbox of the server itself, such as `root` on a local
  mail server.
- `mail.subject`, `mail.body` and names are UTF-8. The module encodes them and
  adds the `Date` header.
- An attachment has a name of ASCII characters, an optional media type and
  its bytes in memory. The name and the type have at most 255 characters, an
  address at most 254.
- One refused recipient ends the call. `mail.allow_refused_recipients` sends
  the message when the server accepts at least one of them.

```c
const jb_mail_server_t server = {
    .host = "smtp.example.org", .port = 587, .user = "robot", .password = password};
const jb_mail_t mail = {.from = "Robot <robot@example.org>",
                        .to = "me@example.org",
                        .subject = "Nightly build",
                        .body = "All tests passed.\n"};
const jb_send_options_t options = {.connect_timeout_ms = 30000, .timeout_ms = 120000};
jb_send_result_t result;
if (jb_mail_send(&server, &mail, &options, &result) != HAL_OK)
  fprintf(stderr, "mail failed (SMTP %u): %s\n", (unsigned)result.reply, result.message);
```

A temporary refusal (reply 4xx) gives `HAL_EAGAIN`, whichever step of the
session it ends. A refused or demanded login gives `HAL_EAUTH`, another refusal
`HAL_EPROTO`. `result.reply` holds the last reply code and `result.message` the
text of the server. There `?` replaces control characters and bytes that are not
UTF-8, and a text that repeats the password is left out. Addresses and texts with control
characters give `HAL_EINVAL` before any connection; `mail.body` may contain
line ends and tabs.

## HTTPS POST

`jb_https_post(request, options, result)` sends `request.body` to an `https`
URL and copies the response body into `request.response`, also for an error
status. A longer response is cut and sets `result.response_cut`. Redirects are
not followed. The request and the response may share one buffer. A status
outside 2xx gives the same codes as for downloads, and `result.reply` holds it.
With `use_proxy_environment` libcurl applies `https_proxy`, `all_proxy` and
`no_proxy`. A proxy that refuses the connection gives the code of its status,
which `result.reply` then holds.

Diagnostics never repeat the URL, because services such as Telegram carry a
token in it.

## Limits and TLS

`options.connect_timeout_ms` and `options.timeout_ms` are required. The first
covers the name lookup, TCP and TLS, for mail also the greeting and the login.
The second counts from the entry of the function, so it includes the preparation
of the message. The calling thread enforces both and polls `options.canceled`
before the transfer and then at least every 50 ms. A call that is canceled or
out of time before the transfer sends nothing. When a blocking call holds the
worker thread, the function returns within about 0.3 s after the limit and
`jb_download_global_cleanup` waits for the worker. The limits do not interrupt
the start of the worker thread: when the system holds it up, the call returns
once the thread has started and sends nothing after its limit.

The certificate and host name of the server are always verified.
`options.ca_file` replaces the system store with a PEM bundle, as described in
[TLS and trust](download.md#tls-and-trust).

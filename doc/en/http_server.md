# HTTP server and files

[http_server.h](../../include/jb/http_server.h) answers HTTP/1.1 requests on a
connection of any kind, and [http_files.h](../../include/jb/http_files.h) adds
downloads and uploads of files. Both are portable C11 code, work from C++17
and use neither the heap nor threads: the program calls a poll function and
provides all memory. The same source runs in firmware and in host programs.

## A server

Connections and time come from a [transport](#transport), limits from a
configuration, and memory from a buffer whose size a macro computes.

```c
enum { ROUTES = 8, ROUTE_PATH = 64, CLIENTS = 2, REQUEST = 1024, HEADERS = 12, HEAD = 512, BODY = 2048 };

static const jb_http_server_config_t config = {
    .transport = &my_transport,
    .transport_context = &my_listener,
    .max_routes = ROUTES,
    .max_route_path = ROUTE_PATH,
    .max_clients = CLIENTS,
    .max_request = REQUEST,
    .max_request_headers = HEADERS,
    .max_response_headers = 8,
    .max_response_head = HEAD,
    .max_response_body = BODY,
    .first_byte_timeout_ms = 5000,
    .request_timeout_ms = 15000,
    .idle_timeout_ms = 5000,
    .response_timeout_ms = 15000,
};
static _Alignas(void *) unsigned char memory[JB_HTTP_SERVER_MEMORY_SIZE(
    ROUTES, ROUTE_PATH, CLIENTS, REQUEST, HEADERS, HEAD, BODY)];
static jb_http_server_t server;

static hal_status_t show_status(const jb_http_request_t *request, jb_http_response_t *response,
                                void *user) {
  (void)request;
  (void)jb_http_response_set_content_type(response, "application/json");
  return jb_http_response_write_str(response, (const char *)user);
}

hal_status_t start(void) {
  hal_status_t status = jb_http_server_init(&server, &config, memory, sizeof(memory));
  if (status == HAL_OK)
    status = jb_http_server_route(&server, JB_HTTP_METHOD_GET, "/status", show_status,
                                  "{\"ready\":true}");
  return status;
}
```

Call `jb_http_server_poll(&server)` in the main loop. It accepts clients, reads
what arrived, calls handlers and sends as much as the connections take, all
without waiting. A slow client therefore does not delay the others. The
configuration must outlive the server, so a constant is the usual choice.

When all `max_clients` places are taken, the server closes the next connection
at once. A place that becomes free during a call takes a waiting client in the
same call. A connection that its client ended before the server could accept it
takes no place, so clients that gave up do not push out the one behind them. The
server still answers a whole request that arrived before that end.

An exact route wins over a prefix route, and a longer prefix over a shorter
one. The prefix `/files` covers `/files` and `/files/a`, but not `/files2`.

## Requests and answers

A connection carries one request, and the server closes it after the answer.
The whole request, headers and body, has to fit in `max_request` bytes; a larger
one gets 413. A body needs `Content-Length`. The server answers 400 to
`Transfer-Encoding`, to a repeated `Content-Length`, to a header line that does
not start with a name and a colon right behind it, to a NUL in the headers and
to a CR or LF there that does not end a line, because another reader could find
a different end of such a request. Bytes behind a complete request are ignored.

A request that is not complete within the timeouts of the configuration gets
408. The server checks them before it reads, so bytes found after a limit no
longer count. Call the poll function more often than the shortest timeout, and
remember that a slow handler uses up the time of the other clients. An answer to
HEAD never has a body, also when it reports an error.

The handler gets the path without the query and as the client sent it, without
percent-decoding. `body` may contain any bytes; `body_len` gives its size.
All pointers of the request are valid until the handler returns.

An answer starts as an empty `200 OK` of type `text/plain`. The status line and
headers must fit in `max_response_head`, the body in `max_response_body`. The
functions that build the answer check these limits at once, and a refused call
changes nothing. `Content-Length` always counts with as many digits as
`max_response_body` has, also for a short or empty body, so a body written later
cannot make the headers too long. The functions also refuse CR and LF in the
reason, the content type and header values, so text from a client cannot add
headers of its own, and the headers that the server writes itself, such as
`Content-Length`. When a handler returns an error, the client gets 500 instead
of the prepared body.

A handler may add and remove routes and call `jb_http_server_close_clients()`.
After that it may close the listener, because the running call accepts no more
connections.
A nested `jb_http_server_poll()` does nothing. One server belongs to one
thread; separate servers are independent.

## Files

The file service registers routes in a server and reaches the storage through
callbacks, so it can serve a flash file system, a host directory or memory.

```c
static const jb_http_files_config_t files_config = {
    .server = &server, .max_mounts = 1, .max_path = 127, .max_read = 512};
static _Alignas(void *) unsigned char files_memory[JB_HTTP_FILES_MEMORY_SIZE(1, 127)];
static jb_http_files_t files;

hal_status_t serve_directory(void) {
  static const jb_http_mount_config_t mount = {
      .url_prefix = "/files",
      .fs_root = "/www",
      .enable_upload = true,
      .stat = my_stat,
      .read = my_read,
      .write = my_write,
      .authorize_upload = my_authorize,
  };
  const hal_status_t status =
      jb_http_files_init(&files, &files_config, files_memory, sizeof(files_memory));
  return status == HAL_OK ? jb_http_files_mount(&files, &mount) : status;
}
```

`GET /files/a.css` reads `/www/a.css`, and a path ending with a slash gives
`index.html`. The content type comes from the extension unless the stat
callback chooses one. Every file gets an ETag made of its path, size and
modification time, so a client that sends it back in `If-None-Match` gets 304.
The service adds `ETag` and `Cache-Control`, so `max_response_headers` must be at
least 2. A file has to fit in `max_response_body`; a larger one gets 413. When
one of these headers or a text such as `Uploaded` does not fit in the limits of
the server, the client gets the same status without it.

An upload arrives as a PUT whose body is the file, or as a `multipart/form-data`
form sent with POST to `/upload`. A form may carry several files. Its field
`path` names the directory of the files that follow it. Uploads need the
`authorize_upload` callback, which sees the headers and the client address. It
runs when the whole request has arrived, before the service looks at the body
or stores anything. Two directories with uploads need different values of
`upload_path`, because the later one takes over the path.

Paths are percent-decoded once. The service refuses `.` and `..` segments,
backslashes and NUL characters before it touches the storage, so a request
cannot leave the root of its mount. Symbolic links are the callbacks' concern.

A form is processed part by part. When a later part is damaged, the client
gets an error, although the files before it are already stored.

`jb_http_files_clear()` ends the service: it removes the routes of all its
directories. Call it before the memory of the service goes away, if the server
runs longer.

## Transport

[transport.h](../../include/jb/transport.h) lists six operations: accept
a connection, receive, send, check the connection, close it and read
a millisecond clock. None of them may wait; `HAL_EAGAIN` means that nothing
arrived or that the send buffer is full. A connection counts as ended only when
no received bytes are left to read. The program opens the listener itself
and passes it as the context. For host programs a ready transport listens on
[a TCP port](sockets.md#an-http-server-on-a-port). An encrypted connection is possible the same way:
its receive and send operations return the decrypted bytes.

The server has no encryption, passwords or sessions of its own. In a network
that others can use, add them in the transport and in the handlers.

## Memory and firmware builds

`JB_HTTP_SERVER_MEMORY_SIZE` and `JB_HTTP_FILES_MEMORY_SIZE` are constant
expressions for static buffers. They do not check for overflow. For limits that
are known only at run time use `jb_http_server_memory_size()` and
`jb_http_files_memory_size()`, which do.

Both modules are part of `jb::base`. A firmware library that does not link it
can compile them into its own archive:
[sources.cmake](../../cmake/sources.cmake) sets `JHBASE_HTTP_SERVER_SOURCES` and
`JHBASE_HTTP_FILES_SOURCES`. The file service needs both lists.

#include "jb/http_files.h"
#include "http_internal.h"
#include "jb/array.h"

/* Texts kept for every mount. */
enum { TEXT_PREFIX, TEXT_ROOT, TEXT_INDEX, TEXT_COUNT };

static const char content_type_default[] = "application/octet-stream";

static size_t text_capacity(const jb_http_files_config_t *config) { return config->max_path + 1u; }

static char *mount_text(const jb_http_files_t *files, const jb_http_mount_t *mount, size_t which) {
  return files->texts +
         ((size_t)(mount - files->mounts) * TEXT_COUNT + which) * text_capacity(files->config);
}

static jb_http_span_t span_of(const char *text) {
  const jb_http_span_t span = {text, strlen(text)};
  return span;
}

hal_status_t jb_http_files_memory_size(const jb_http_files_config_t *config, size_t *out_size) {
  if (out_size == NULL)
    return HAL_EINVAL;
  *out_size = 0u;
  if (config == NULL || config->server == NULL || config->max_mounts == 0u ||
      config->max_path == 0u || config->max_read == 0u)
    return HAL_EINVAL;
  size_t text = 1u;
  size_t mount = sizeof(jb_http_mount_t);
  size_t total = 0u;
  if (!jb_http_add_size(&text, config->max_path, 1u) ||
      !jb_http_add_size(&mount, TEXT_COUNT, text) ||
      !jb_http_add_size(&total, config->max_mounts, mount) || !jb_http_add_size(&total, text, 1u))
    return HAL_EOVERFLOW;
  *out_size = total;
  return HAL_OK;
}

hal_status_t jb_http_files_init(jb_http_files_t *files, const jb_http_files_config_t *config,
                                void *memory, size_t size) {
  size_t needed;
  const hal_status_t status = jb_http_files_memory_size(config, &needed);
  if (status != HAL_OK)
    return status;
  if (files == NULL || !jb_http_is_pointer_aligned(memory))
    return HAL_EINVAL;
  if (size < needed)
    return HAL_ENOMEM;
  memset(memory, 0, needed);
  files->config = config;
  files->mounts = (jb_http_mount_t *)memory;
  files->texts = (char *)(files->mounts + config->max_mounts);
  files->path = files->texts + config->max_mounts * TEXT_COUNT * text_capacity(config);
  return HAL_OK;
}

const char *jb_http_files_content_type_for_path(const char *path) {
  static const struct {
    const char *extension;
    const char *type;
  } types[] = {
      {"html", "text/html; charset=utf-8"},
      {"htm", "text/html; charset=utf-8"},
      {"css", "text/css; charset=utf-8"},
      {"js", "application/javascript"},
      {"json", "application/json"},
      {"txt", "text/plain; charset=utf-8"},
      {"log", "text/plain; charset=utf-8"},
      {"png", "image/png"},
      {"jpg", "image/jpeg"},
      {"jpeg", "image/jpeg"},
      {"svg", "image/svg+xml"},
      {"ico", "image/x-icon"},
      {"wasm", "application/wasm"},
  };
  if (path == NULL)
    return content_type_default;
  const char *directory = strrchr(path, '/');
  const char *dot = strrchr(directory != NULL ? directory : path, '.');
  if (dot == NULL)
    return content_type_default;
  for (size_t i = 0u; i < COUNTOF(types); ++i) {
    if (jb_http_equals(span_of(dot + 1), types[i].extension))
      return types[i].type;
  }
  return content_type_default;
}

/* Write at least eight hexadecimal digits. */
static size_t put_hex(char *out, size_t at, size_t value) {
  size_t digits = 8u;
  while (digits < 2u * sizeof(value) && (value >> (4u * digits)) != 0u)
    ++digits;
  for (size_t i = digits; i > 0u; --i)
    out[at++] = "0123456789abcdef"[(value >> (4u * (i - 1u))) & 15u];
  return at;
}

hal_status_t jb_http_files_make_etag(const char *path, const jb_http_file_info_t *info, char *out,
                                     size_t out_size) {
  if (path == NULL || info == NULL || out == NULL)
    return HAL_EINVAL;
  const uint32_t prime = UINT32_C(16777619);
  uint32_t hash = UINT32_C(2166136261);
  for (; *path != '\0'; ++path)
    hash = (hash ^ (uint8_t)*path) * prime;
  hash = ((hash ^ (uint32_t)info->size) * prime) ^ info->mtime;
  char etag[JB_HTTP_FILES_ETAG_BYTES] = "W/\"";
  size_t length = put_hex(etag, 3u, hash);
  etag[length++] = '-';
  length = put_hex(etag, length, info->size);
  etag[length++] = '"';
  etag[length++] = '\0';
  if (length > out_size)
    return HAL_EOVERFLOW;
  memcpy(out, etag, length);
  return HAL_OK;
}

/* Replace whatever the answer holds with a short text. The smallest head has
 * room for each of these statuses, and a text that is longer than the body may
 * be is left out. */
static hal_status_t answer_with(jb_http_response_t *response, uint16_t status_code,
                                const char *reason, const char *text) {
  response->content_type = "text/plain";
  response->lines_length = 0u;
  response->body_length = 0u;
  (void)jb_http_response_write_str(response, text);
  return jb_http_response_set_status(response, status_code, reason);
}

static hal_status_t refuse_large_file(jb_http_response_t *response) {
  return answer_with(response, 413u, "Payload Too Large", "Payload Too Large\n");
}

static hal_status_t refuse_access(jb_http_response_t *response) {
  return answer_with(response, 403u, "Forbidden", "Forbidden\n");
}

static int hex_value(char digit) {
  if (digit >= '0' && digit <= '9')
    return digit - '0';
  digit = jb_http_lower(digit);
  return digit >= 'a' && digit <= 'f' ? digit - 'a' + 10 : -1;
}

/* Paths are built in files->path: first relative to the root of the mount,
 * then place_below_root() inserts the root. */
static hal_status_t decode_path(const jb_http_files_t *files, jb_http_span_t text) {
  size_t length = 0u;
  for (size_t i = 0u; i < text.length; ++i) {
    char value = text.data[i];
    if (value == '%') {
      const int high = text.length - i > 2u ? hex_value(text.data[i + 1u]) : -1;
      const int low = high >= 0 ? hex_value(text.data[i + 2u]) : -1;
      if (low < 0)
        return HAL_EPROTO;
      value = (char)(high * 16 + low);
      i += 2u;
    } else if (value == '+') {
      value = ' ';
    }
    if (value == '\0' || value == '\\')
      return HAL_EINVAL;
    if (length == files->config->max_path)
      return HAL_EOVERFLOW;
    files->path[length++] = value;
  }
  files->path[length] = '\0';
  return HAL_OK;
}

static bool append_to_path(const jb_http_files_t *files, jb_http_span_t text) {
  const size_t length = strlen(files->path);
  if (text.length > files->config->max_path - length)
    return false;
  memcpy(files->path + length, text.data, text.length);
  files->path[length + text.length] = '\0';
  return true;
}

static bool ends_with_slash(const char *path) {
  const size_t length = strlen(path);
  return length != 0u && path[length - 1u] == '/';
}

static bool has_no_dot_segments(const char *path) {
  while (*path != '\0') {
    const size_t length = strcspn(path, "/");
    if (path[0] == '.' && (length == 1u || (length == 2u && path[1] == '.')))
      return false;
    path += length;
    path += strspn(path, "/");
  }
  return true;
}

static bool place_below_root(const jb_http_files_t *files, const jb_http_mount_t *mount) {
  char *path = files->path;
  const char *relative = path + strspn(path, "/");
  const size_t length = strlen(relative);
  const char *root = mount_text(files, mount, TEXT_ROOT);
  const size_t root_length = strlen(root);
  const size_t start = root_length + (ends_with_slash(root) ? 0u : 1u);
  if (!has_no_dot_segments(relative) || start > files->config->max_path ||
      length > files->config->max_path - start)
    return false;
  memmove(path + start, relative, length + 1u);
  memcpy(path, root, root_length);
  path[start - 1u] = '/';
  return true;
}

/* Turn a request path into files->path. HAL_EPERM means a path that is valid
 * but cannot be reached below the root, any other failure a bad request. */
static hal_status_t locate_url(const jb_http_mount_t *mount, const char *url) {
  const jb_http_files_t *files = mount->files;
  /* The routes of a mount lead only to paths with its prefix. */
  url += strlen(mount_text(files, mount, TEXT_PREFIX));
  url += strspn(url, "/");
  const hal_status_t status = decode_path(files, span_of(url));
  if (status != HAL_OK)
    return status;
  if (!has_no_dot_segments(files->path))
    return HAL_EINVAL;
  if ((files->path[0] == '\0' || ends_with_slash(files->path)) &&
      !append_to_path(files, span_of(mount_text(files, mount, TEXT_INDEX))))
    return HAL_EOVERFLOW;
  return place_below_root(files, mount) ? HAL_OK : HAL_EPERM;
}

static hal_status_t refuse_url(jb_http_response_t *response, hal_status_t reason) {
  return reason == HAL_EPERM ? refuse_access(response)
                             : answer_with(response, 400u, "Bad Request", "Bad Request\n");
}

/* Read straight into the body of the answer. */
static hal_status_t read_file(const jb_http_mount_t *mount, jb_http_response_t *response) {
  const jb_http_files_t *files = mount->files;
  const jb_http_server_config_t *limits = response->config;
  char *body = response->buffer + limits->max_response_head;
  for (;;) {
    const size_t space = limits->max_response_body - response->body_length;
    char beyond;
    char *target = space != 0u ? body + response->body_length : &beyond;
    const size_t wanted = space != 0u ? space : 1u;
    const size_t capacity = wanted < files->config->max_read ? wanted : files->config->max_read;
    size_t length = 0u;
    if (mount->read(files->path, response->body_length, target, capacity, &length, mount->user) !=
            HAL_OK ||
        length > capacity)
      return answer_with(response, 500u, "Internal Server Error", "Read failed\n");
    if (length == 0u)
      return HAL_OK;
    if (space == 0u)
      return refuse_large_file(response);
    response->body_length += length;
  }
}

static hal_status_t serve_file(const jb_http_mount_t *mount, const jb_http_request_t *request,
                               jb_http_response_t *response) {
  const char *path = mount->files->path;
  hal_status_t status = locate_url(mount, request->path);
  if (status != HAL_OK)
    return refuse_url(response, status);
  jb_http_file_info_t info;
  memset(&info, 0, sizeof(info));
  if (mount->stat(path, &info, mount->user) != HAL_OK || !info.exists || info.is_dir)
    return answer_with(response, 404u, "Not Found", "Not Found\n");
  char made_etag[JB_HTTP_FILES_ETAG_BYTES];
  (void)jb_http_files_make_etag(path, &info, made_etag, sizeof(made_etag));
  const char *etag = info.etag != NULL ? info.etag : made_etag;
  const char *known = jb_http_request_get_header(request, "If-None-Match");
  const bool unchanged = known != NULL && strcmp(known, etag) == 0;
  if (!unchanged && info.size > response->config->max_response_body)
    return refuse_large_file(response);
  if (info.content_type == NULL)
    info.content_type = jb_http_files_content_type_for_path(path);
  status = unchanged ? jb_http_response_set_status(response, 304u, "Not Modified")
                     : jb_http_response_set_content_type(response, info.content_type);
  if (status != HAL_OK)
    return status;
  /* The answer stays right without the headers for caches. */
  (void)jb_http_response_set_header(response, "ETag", etag);
  if (unchanged)
    return HAL_OK;
  (void)jb_http_response_set_header(response, "Cache-Control", "no-cache");
  return read_file(mount, response);
}

static hal_status_t confirm_upload(jb_http_response_t *response) {
  return answer_with(response, 201u, "Created", "Uploaded\n");
}

static hal_status_t store_file(const jb_http_mount_t *mount, jb_http_span_t data) {
  return mount->write(mount->files->path, 0u, data.data, data.length, true, mount->user);
}

static hal_status_t refuse_store(jb_http_response_t *response) {
  return answer_with(response, 500u, "Internal Server Error", "Upload write failed\n");
}

static hal_status_t upload_raw(const jb_http_mount_t *mount, const jb_http_request_t *request,
                               jb_http_response_t *response) {
  const hal_status_t status = locate_url(mount, request->path);
  if (status != HAL_OK)
    return refuse_url(response, status);
  const jb_http_span_t body = {request->body, request->body_len};
  return store_file(mount, body) == HAL_OK ? confirm_upload(response) : refuse_store(response);
}

/* Value in front of text; an unfinished or half quoted one counts as empty. */
static jb_http_span_t parameter_value(jb_http_span_t text) {
  const bool quoted = text.length != 0u && text.data[0] == '"';
  if (quoted)
    text = jb_http_skip(text, 1u);
  size_t length = 0u;
  while (length < text.length &&
         (quoted ? text.data[length] != '"'
                 : text.data[length] != ';' && !jb_http_is_blank(text.data[length])))
    ++length;
  jb_http_span_t value = {text.data, length};
  if (quoted ? length == text.length : jb_http_find(value, "\"", 1u) != length)
    value.length = 0u;
  return value;
}

/* Value of name=value or name="value" in a header value, empty when missing. */
static jb_http_span_t find_parameter(jb_http_span_t text, const char *name) {
  const jb_http_span_t missing = {text.data, 0u};
  const size_t name_length = strlen(name);
  bool at_start = true;
  while (text.length > name_length) {
    const jb_http_span_t candidate = {text.data, name_length};
    if (at_start && text.data[name_length] == '=' && jb_http_equals(candidate, name))
      return parameter_value(jb_http_skip(text, name_length + 1u));
    at_start = text.data[0] == ';' || jb_http_is_blank(text.data[0]);
    size_t step = 1u;
    if (text.data[0] == '"') {
      const size_t quote = jb_http_find(jb_http_skip(text, 1u), "\"", 1u);
      step = quote + 2u;
    }
    if (step > text.length)
      break;
    text = jb_http_skip(text, step);
  }
  return missing;
}

/* One part of a multipart/form-data body. */
typedef struct {
  jb_http_span_t name;
  jb_http_span_t filename;
  jb_http_span_t data;
} form_part_t;

/* Offset of CR LF "--" boundary, or the span length. */
static size_t find_boundary(jb_http_span_t text, jb_http_span_t boundary) {
  size_t at = 0u;
  while (at < text.length) {
    at += jb_http_find(jb_http_skip(text, at), "\r\n--", 4u);
    if (at < text.length) {
      const jb_http_span_t rest = jb_http_skip(text, at + 4u);
      if (rest.length >= boundary.length && memcmp(rest.data, boundary.data, boundary.length) == 0)
        return at;
      at += 4u;
    }
  }
  return text.length;
}

/* Move behind the first boundary, which may start the body. */
static bool enter_form(jb_http_span_t *form, jb_http_span_t boundary) {
  size_t length = boundary.length + 2u;
  if (form->length < length || memcmp(form->data, "--", 2u) != 0 ||
      memcmp(form->data + 2u, boundary.data, boundary.length) != 0) {
    const size_t at = find_boundary(*form, boundary);
    if (at == form->length)
      return false;
    length += at + 2u;
  }
  *form = jb_http_skip(*form, length);
  return true;
}

/* Read the part behind a boundary and move behind the next one. Returns an
 * error text or NULL; part->data.data is NULL at the end of the form. */
static const char *read_part(jb_http_span_t *form, jb_http_span_t boundary, form_part_t *part) {
  memset(part, 0, sizeof(*part));
  if (form->length < 2u)
    return "Malformed multipart body\n";
  if (memcmp(form->data, "--", 2u) == 0)
    return NULL;
  if (memcmp(form->data, "\r\n", 2u) != 0)
    return "Malformed multipart body\n";
  /* The line break behind the boundary counts here: a part without headers has
   * an empty line at once. */
  jb_http_span_t headers = {form->data, jb_http_find(*form, "\r\n\r\n", 4u)};
  const size_t part_length = find_boundary(*form, boundary);
  if (headers.length == form->length || part_length < headers.length + 4u)
    return "Malformed multipart headers\n";
  if (part_length == form->length)
    return "Missing multipart terminator\n";
  part->data.data = form->data + headers.length + 4u;
  part->data.length = part_length - headers.length - 4u;
  *form = jb_http_skip(*form, part_length + 4u + boundary.length);
  jb_http_span_t line, name, value;
  while (jb_http_next_line(&headers, &line)) {
    if (jb_http_split_header(line, &name, &value) && jb_http_equals(name, "Content-Disposition")) {
      part->name = find_parameter(value, "name");
      part->filename = find_parameter(value, "filename");
      break;
    }
  }
  return NULL;
}

/* A client may send its own full path; only the last component counts. */
static bool locate_upload(const jb_http_mount_t *mount, jb_http_span_t directory,
                          jb_http_span_t filename) {
  size_t start = filename.length;
  while (start > 0u && filename.data[start - 1u] != '/' && filename.data[start - 1u] != '\\')
    --start;
  const jb_http_span_t base = jb_http_skip(filename, start);
  const jb_http_files_t *files = mount->files;
  return base.length != 0u && memchr(base.data, '\0', base.length) == NULL &&
         decode_path(files, directory) == HAL_OK &&
         (ends_with_slash(files->path) || append_to_path(files, span_of("/"))) &&
         append_to_path(files, base) && place_below_root(files, mount);
}

static hal_status_t upload_form(const jb_http_mount_t *mount, const jb_http_request_t *request,
                                jb_http_response_t *response) {
  static const char bad_request[] = "Bad Request";
  const char *content_type = jb_http_request_get_header(request, "Content-Type");
  const jb_http_span_t boundary =
      find_parameter(span_of(content_type != NULL ? content_type : ""), "boundary");
  if (boundary.length == 0u)
    return answer_with(response, 400u, bad_request, "Missing multipart boundary\n");
  jb_http_span_t form = {request->body, request->body_len};
  jb_http_span_t directory = {"", 0u};
  bool stored = false;
  bool more = enter_form(&form, boundary);
  while (more) {
    form_part_t part;
    const char *error = read_part(&form, boundary, &part);
    if (error != NULL)
      return answer_with(response, 400u, bad_request, error);
    more = part.data.data != NULL;
    if (part.filename.length != 0u) {
      if (!locate_upload(mount, directory, part.filename) || store_file(mount, part.data) != HAL_OK)
        return refuse_store(response);
      stored = true;
    } else if (part.name.length == 4u && memcmp(part.name.data, "path", 4u) == 0) {
      if (part.data.length > mount->files->config->max_path)
        return answer_with(response, 413u, "Payload Too Large", "Upload path too long\n");
      directory = part.data;
    }
  }
  return stored ? confirm_upload(response)
                : answer_with(response, 400u, bad_request, "No file part\n");
}

static hal_status_t handle_file_request(const jb_http_request_t *request,
                                        jb_http_response_t *response, void *user) {
  const jb_http_mount_t *mount = (const jb_http_mount_t *)user;
  if (request->method == JB_HTTP_METHOD_GET || request->method == JB_HTTP_METHOD_HEAD)
    return serve_file(mount, request, response);
  if (mount->write == NULL)
    return answer_with(response, 405u, "Method Not Allowed", "Method Not Allowed\n");
  const bool raw = request->method == JB_HTTP_METHOD_PUT;
  if (mount->authorize_upload(request,
                              raw ? JB_HTTP_FILE_UPLOAD_RAW : JB_HTTP_FILE_UPLOAD_MULTIPART,
                              mount->user) != HAL_OK)
    return refuse_access(response);
  return raw ? upload_raw(mount, request, response) : upload_form(mount, request, response);
}

static bool is_mount_config(const jb_http_mount_config_t *config) {
  return config != NULL && config->url_prefix != NULL && config->url_prefix[0] == '/' &&
         config->stat != NULL && config->read != NULL &&
         (!config->enable_upload || (config->write != NULL && config->authorize_upload != NULL));
}

static bool copy_text(const jb_http_files_t *files, char *out, const char *text) {
  const size_t length = strlen(text);
  if (length > files->config->max_path)
    return false;
  memcpy(out, text, length + 1u);
  return true;
}

/* Copy an absolute path without the slashes at its end. */
static bool copy_url(const jb_http_files_t *files, char *out, const char *url) {
  if (url[0] != '/' || !copy_text(files, out, url))
    return false;
  for (size_t length = strlen(out); length > 1u && out[length - 1u] == '/'; --length)
    out[length - 1u] = '\0';
  return true;
}

static hal_status_t add_routes(jb_http_server_t *server, jb_http_mount_t *mount, const char *prefix,
                               const char *upload_path) {
  static const jb_http_method_t methods[] = {JB_HTTP_METHOD_GET, JB_HTTP_METHOD_HEAD,
                                             JB_HTTP_METHOD_PUT};
  const size_t count = mount->write != NULL ? COUNTOF(methods) : COUNTOF(methods) - 1u;
  hal_status_t status = HAL_OK;
  for (size_t i = 0u; status == HAL_OK && i < count; ++i)
    status = jb_http_server_route_prefix(server, methods[i], prefix, handle_file_request, mount);
  if (status == HAL_OK && mount->write != NULL)
    status =
        jb_http_server_route(server, JB_HTTP_METHOD_POST, upload_path, handle_file_request, mount);
  return status;
}

static void release_mount(jb_http_server_t *server, jb_http_mount_t *mount) {
  jb_http_server_remove_routes(server, handle_file_request, mount);
  memset(mount, 0, sizeof(*mount));
}

hal_status_t jb_http_files_mount(jb_http_files_t *files, const jb_http_mount_config_t *config) {
  if (files == NULL || !is_mount_config(config))
    return HAL_EINVAL;
  jb_http_mount_t *mount = files->mounts;
  const jb_http_mount_t *end = files->mounts + files->config->max_mounts;
  while (mount != end && mount->files != NULL)
    ++mount;
  if (mount == end)
    return HAL_ENOMEM;
  char *prefix = mount_text(files, mount, TEXT_PREFIX);
  if (!copy_url(files, prefix, config->url_prefix))
    return HAL_EINVAL;
  if (!copy_text(files, mount_text(files, mount, TEXT_ROOT),
                 config->fs_root != NULL ? config->fs_root : "/") ||
      !copy_text(files, mount_text(files, mount, TEXT_INDEX),
                 config->index_name != NULL ? config->index_name : "index.html"))
    return HAL_EOVERFLOW;
  if (!copy_url(files, files->path, config->upload_path != NULL ? config->upload_path : "/upload"))
    return HAL_EINVAL;
  mount->files = files;
  mount->stat = config->stat;
  mount->read = config->read;
  mount->write = config->enable_upload ? config->write : NULL;
  mount->authorize_upload = config->authorize_upload;
  mount->user = config->user;
  const hal_status_t status = add_routes(files->config->server, mount, prefix, files->path);
  if (status != HAL_OK)
    release_mount(files->config->server, mount);
  return status;
}

void jb_http_files_clear(jb_http_files_t *files) {
  if (files == NULL)
    return;
  for (size_t i = 0u; i < files->config->max_mounts; ++i)
    release_mount(files->config->server, &files->mounts[i]);
}

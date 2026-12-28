#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif

#include "jb_tool_recipes.h"
#include "../src/host/file_internal.h"

#include <jb/archive.h>
#include <jb/array.h>
#include <jb/file.h>
#include <jb/filesystem.h>
#include <jb/installer.h>
#include <jb/installer_source.h>
#include <jb/process.h>
#include <jb/string.h>
#include <jb/vector.h>

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef _WIN32
#include <unistd.h>
#endif

static const char *const tool_names[] = {
    "unity",           "cppcheck",         "pmd",           "metrixpp",
    "riscv-toolchain", "xtensa-toolchain", "cmake-minimum", "utf8proc",
    "unicode-test",    "libarchive",       "zlib",          "curl"};
JB_STATIC_ASSERT(COUNTOF(tool_names) == JB_TOOL_COUNT, "one name per tool");

const char *jb_tool_name(jb_tool_id_t id) { return tool_names[id]; }

static bool windows(jb_tool_host_t host) {
  return host == JB_TOOL_WINDOWS_X64 || host == JB_TOOL_WINDOWS_OTHER;
}

static hal_status_t report_ready(const jb_tool_options_t *tool, const char *root,
                                 const char *relative, bool changed) {
  if (!tool->ready)
    return HAL_OK;
  if (!relative)
    return tool->ready(tool->ready_context, root, changed);
  char *path = jb_tool_path(root, relative);
  const hal_status_t status = path ? tool->ready(tool->ready_context, path, changed) : HAL_ENOMEM;
  free(path);
  return status;
}

bool jb_tool_default(jb_tool_id_t id, jb_tool_host_t host) {
  return !windows(host) || id >= JB_TOOL_UTF8PROC || id == JB_TOOL_UNITY || id == JB_TOOL_PMD ||
         (id == JB_TOOL_RISCV && host == JB_TOOL_WINDOWS_X64);
}

static char *format(const char *pattern, ...) {
  va_list args, sizing;
  va_start(args, pattern);
  va_copy(sizing, args);
  const int count = vsnprintf(NULL, 0, pattern, sizing);
  va_end(sizing);
  char *out = count < 0 ? NULL : malloc((size_t)count + 1u);
  if (out)
    (void)vsnprintf(out, (size_t)count + 1u, pattern, args);
  va_end(args);
  return out;
}

char *jb_tool_path(const char *base, const char *path) {
  size_t size = 0;
  if (jb_fs_path_join(base, path, NULL, 0, &size) != HAL_OK)
    return NULL;
  char *out = malloc(size);
  if (out && jb_fs_path_join(base, path, out, size, &size) != HAL_OK) {
    free(out);
    out = NULL;
  }
  return out;
}

typedef struct {
  jb_string_t *capture;
  bool quiet;
  bool log_to_stderr;
} child_output_t;

static hal_status_t child_output(void *context, jb_process_stream_t stream,
                                 const unsigned char *data, size_t length) {
  child_output_t *output = context;
  if (output->capture) {
    if (stream == JB_PROCESS_STDERR)
      return HAL_OK;
    if (length > 64u * 1024u - jb_string_size(output->capture))
      return HAL_ECONFIG;
    return jb_string_append(output->capture, (const char *)data, length);
  }
  if (output->quiet)
    return HAL_OK;
  FILE *file = stream == JB_PROCESS_STDERR || output->log_to_stderr ? stderr : stdout;
  return fwrite(data, 1, length, file) == length ? HAL_OK : HAL_EIO;
}

static hal_status_t child(const jb_tool_options_t *tool, const char *binary, const char *cwd,
                          const char *const *args, jb_string_t *capture, bool quiet) {
  child_output_t output = {capture, quiet, tool->log_to_stderr};
  const jb_process_options_t process = {.executable = binary,
                                        .arguments = args,
                                        .working_directory = cwd,
                                        .timeout_ms = quiet ? 30000u : 0u,
                                        .output = child_output,
                                        .canceled = tool->canceled,
                                        .context = &output};
  jb_process_result_t result;
  const hal_status_t status = jb_process_run(&process, &result);
  if (status != HAL_OK)
    return quiet && (status == HAL_ETIMEOUT || status == HAL_EPERM) ? HAL_ECONFIG : status;
  if (!result.exited || result.exit_code || result.term_signal) {
    if (!quiet)
      fprintf(stderr, "%s exited with code %lu (signal %ld)\n", binary,
              (unsigned long)result.exit_code, (long)result.term_signal);
    return HAL_ECONFIG;
  }
  return HAL_OK;
}

typedef struct {
  const char *key;
  char *value;
} pin_field_t;

static hal_status_t pin_entry(void *context, const char *key, const char *value) {
  pin_field_t *field = context;
  for (; field->key; ++field) {
    if (strcmp(field->key, key) == 0) {
      field->value = format("%s", value);
      return field->value ? HAL_OK : HAL_ENOMEM;
    }
  }
  return HAL_OK;
}

static void release_pin(pin_field_t *fields) {
  for (size_t i = 0; fields[i].key; ++i)
    free(fields[i].value);
}

static hal_status_t read_pin(const jb_tool_options_t *tool, const char *name, pin_field_t *fields) {
  char *file = jb_tool_path(tool->source_root, name);
  if (!file)
    return HAL_ENOMEM;
  hal_status_t status = jb_install_read_pin(file, pin_entry, fields);
  if (status != HAL_OK)
    fprintf(stderr, "Cannot read tool pin %s (%s)\n", file, hal_status_to_string(status));
  for (size_t i = 0; status == HAL_OK && fields[i].key; ++i) {
    if (!fields[i].value) {
      fprintf(stderr, "%s requires %s\n", file, fields[i].key);
      status = HAL_ECONFIG;
    }
  }
  free(file);
  return status;
}

static bool digits(const char *text, const char *alphabet, size_t size) {
  return strlen(text) == size && strspn(text, alphabet) == size;
}

static bool filename_token(const char *text) {
  return *text && strcmp(text, ".") != 0 && strcmp(text, "..") != 0 &&
         strspn(text, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-") ==
             strlen(text);
}

static hal_status_t file_kind(const char *path, jb_fs_kind_t kind, bool follow) {
  jb_fs_info_t info;
  const hal_status_t status = jb_fs_status(path, follow, &info);
  return status == HAL_OK && info.kind != kind ? HAL_ETYPE : status;
}

static hal_status_t regular_in(const char *directory, const char *name) {
  char *path = jb_tool_path(directory, name);
  const hal_status_t status = path ? file_kind(path, JB_FS_REGULAR, true) : HAL_ENOMEM;
  free(path);
  return status;
}

static hal_status_t executable_file(const char *path) {
  const hal_status_t status = file_kind(path, JB_FS_REGULAR, true);
#ifndef _WIN32
  if (status == HAL_OK && access(path, X_OK) != 0)
    return HAL_ECONFIG;
#endif
  return status;
}

static hal_status_t publish(const jb_tool_options_t *tool, const char *destination,
                            const char *stamp, jb_install_tree_fn prepare,
                            jb_install_tree_fn verify, void *context, bool *changed) {
  const jb_install_options_t options = {.destination = destination,
                                        .stamp = stamp,
                                        .check_only = tool->check,
                                        .lock_timeout_ms = UINT32_MAX,
                                        .canceled = tool->canceled,
                                        .prepare = prepare,
                                        .verify = verify,
                                        .context = context};
  const hal_status_t status = jb_install_tree(&options, changed);
  if (status == HAL_OK && tool->check && *changed) {
    *tool->repair_required = true;
    return HAL_ECONFIG;
  }
  return status;
}

typedef struct {
  const jb_tool_options_t *tool;
  const char *repo;
  const char *ref;
  bool unity;
} checkout_t;

static hal_status_t checkout(const char *directory, void *context) {
  const checkout_t *work = context;
  const char *const init[] = {"init", "-q", directory, NULL};
  hal_status_t status = child(work->tool, work->tool->git, directory, init, NULL, false);
  char *attributes = jb_tool_path(directory, ".git/info/attributes");
  if (status == HAL_OK && !attributes)
    status = HAL_ENOMEM;
  static const char content[] = "* -text -eol -filter -ident -working-tree-encoding\n";
  bool changed = false;
  if (status == HAL_OK)
    status = jb_file_write_atomic(attributes, content, sizeof content - 1u, false, &changed);
  free(attributes);
  const char *const fetch[] = {
      "-c", "core.autocrlf=false", "fetch", "-q", "--depth=1", work->repo, work->ref, NULL};
  if (status == HAL_OK)
    status = child(work->tool, work->tool->git, directory, fetch, NULL, false);
  const char *const detach[] = {"-c",       "core.autocrlf=false", "checkout", "-q",
                                "--detach", "FETCH_HEAD",          NULL};
  if (status == HAL_OK)
    status = child(work->tool, work->tool->git, directory, detach, NULL, false);
  return status;
}

static bool first_line(const char *output, const char *expected) {
  const size_t length = strcspn(output, "\r\n");
  return length == strlen(expected) && memcmp(output, expected, length) == 0;
}

static hal_status_t checkout_current(const char *directory, void *context) {
  const checkout_t *work = context;
  char *git_dir = jb_tool_path(directory, ".git");
  hal_status_t status = git_dir ? file_kind(git_dir, JB_FS_DIRECTORY, false) : HAL_ENOMEM;
  free(git_dir);
  jb_string_t output = {0};
  if (status == HAL_OK)
    status = jb_string_init(&output, jb_heap_allocator());
  const char *const head[] = {"rev-parse", "HEAD", NULL};
  if (status == HAL_OK)
    status = child(work->tool, work->tool->git, directory, head, &output, true);
  if (status == HAL_OK && !first_line(jb_string_data(&output), work->ref))
    status = HAL_ECONFIG;
  jb_string_clear(&output);
  const char *const clean[] = {"--no-optional-locks",         "status", "--porcelain",
                               "--untracked-files=all",       "--",     ".",
                               ":(exclude).jhbase-component", NULL};
  if (status == HAL_OK)
    status = child(work->tool, work->tool->git, directory, clean, &output, true);
  if (status == HAL_OK && jb_string_size(&output) != 0)
    status = HAL_ECONFIG;
  jb_string_destroy(&output);
  if (status != HAL_OK || !work->unity)
    return status;
  char *definition = format("-DJHBASE_UNITY_ROOT=%s", directory);
  char *script = jb_tool_path(work->tool->source_root, "cmake/dependencies.cmake");
  const char *const args[] = {definition, "-P", script, NULL};
  status = definition && script ? child(work->tool, work->tool->cmake, directory, args, NULL, true)
                                : HAL_ENOMEM;
  free(script);
  free(definition);
  return status;
}

static bool valid_checkout(const char *repo, const char *ref, const char *version) {
  return strncmp(repo, "https://", 8u) == 0 && repo[8] != '\0' &&
         strcspn(repo, " \t") == strlen(repo) && digits(ref, "0123456789abcdef", 40u) &&
         filename_token(version);
}

static hal_status_t install_unity(const jb_tool_options_t *tool) {
  pin_field_t fields[] = {
      {"UNITY_REPO", NULL}, {"UNITY_REF", NULL}, {"UNITY_VERSION", NULL}, {NULL, NULL}};
  hal_status_t status = read_pin(tool, "third_party/unity_version.conf", fields);
  const char *repo = fields[0].value, *ref = fields[1].value, *version = fields[2].value;
  char *destination = NULL, *stamp = NULL;
  if (status == HAL_OK && !valid_checkout(repo, ref, version))
    status = HAL_ECONFIG;
  if (status == HAL_OK) {
    destination = jb_tool_path(tool->tools_root, "Unity");
    stamp = format("unity|%s", ref);
    if (!destination || !stamp)
      status = HAL_ENOMEM;
  }
  bool changed = false;
  checkout_t work = {tool, repo, ref, true};
  if (status == HAL_OK)
    status = publish(tool, destination, stamp, checkout, checkout_current, &work, &changed);
  if (status == HAL_OK && changed)
    fprintf(tool->log_to_stderr ? stderr : stdout, "Unity %s ready: %s\n", version, destination);
  if (status == HAL_OK)
    status = report_ready(tool, destination, NULL, changed);
  free(stamp);
  free(destination);
  release_pin(fields);
  return status;
}

/* Snapshot the names before moving entries out of the private directory. */
static hal_status_t save_name(void *context, const char *name, const jb_fs_info_t *info) {
  (void)info;
  char *copy = format("%s", name);
  if (!copy)
    return HAL_ENOMEM;
  const hal_status_t status = jb_vector_append(context, &copy, 1);
  if (status != HAL_OK)
    free(copy);
  return status;
}

static hal_status_t move_contents(const char *source, const char *destination) {
  jb_vector_t names = {0};
  hal_status_t status = jb_vector_init(&names, sizeof(char *), jb_heap_allocator());
  if (status == HAL_OK)
    status = jb_fs_list(source, save_name, &names);
  for (size_t i = 0; i < jb_vector_size(&names); ++i) {
    char **name = jb_vector_at(&names, i);
    if (status == HAL_OK) {
      char *from = jb_tool_path(source, *name);
      char *to = jb_tool_path(destination, *name);
      status = from && to ? jb_fs_rename(from, to) : HAL_ENOMEM;
      free(to);
      free(from);
    }
    free(*name);
  }
  jb_vector_destroy(&names);
  return status == HAL_OK ? jb_fs_remove(source, false) : status;
}

typedef struct {
  checkout_t checkout;
  const char *version;
  const char *const *definitions;
} cppcheck_t;

static hal_status_t cppcheck_current(const char *directory, void *context) {
  const cppcheck_t *work = context;
  const jb_tool_options_t *tool = work->checkout.tool;
  hal_status_t status = regular_in(directory, "bin/cfg/std.cfg");
  char *binary = jb_tool_path(directory, windows(tool->host) ? "bin/cppcheck.exe" : "bin/cppcheck");
  char *expected = format("Cppcheck %s", work->version);
  if (status == HAL_OK && (!binary || !expected))
    status = HAL_ENOMEM;
  if (status == HAL_OK)
    status = executable_file(binary);
  jb_string_t output = {0};
  if (status == HAL_OK)
    status = jb_string_init(&output, jb_heap_allocator());
  const char *const args[] = {"--version", NULL};
  if (status == HAL_OK)
    status = child(tool, binary, directory, args, &output, true);
  if (status == HAL_OK && !first_line(jb_string_data(&output), expected))
    status = HAL_ECONFIG;
  jb_string_destroy(&output);
  free(expected);
  free(binary);
  return status;
}

static hal_status_t prepare_cppcheck(const char *directory, void *context) {
  cppcheck_t *work = context;
  const jb_tool_options_t *tool = work->checkout.tool;
  char *source = jb_tool_path(tool->tools_root, "cppcheck-source");
  char *stamp = format("cppcheck-source|%s", work->checkout.ref);
  bool changed = false;
  hal_status_t status = source && stamp ? publish(tool, source, stamp, checkout, checkout_current,
                                                  &work->checkout, &changed)
                                        : HAL_ENOMEM;
  if (status == HAL_OK) {
    const char *const *d = work->definitions;
    /* The pinned cppcheck's match generator misquotes spaces on Makefiles
     * and MSVC. It is an optional optimization of the same source. */
    const bool match_no = windows(tool->host) || strchr(source, ' ') || strchr(directory, ' ');
    const char *const args[] = {"-E",
                                "env",
                                "CMAKE_POLICY_VERSION_MINIMUM=3.5",
                                tool->cmake,
                                "-S",
                                source,
                                "-B",
                                directory,
                                d[0],
                                d[1],
                                d[2],
                                d[3],
                                d[4],
                                match_no ? "-DUSE_MATCHCOMPILER=Off" : NULL,
                                NULL};
    status = child(tool, tool->cmake, directory, args, NULL, false);
  }
  if (status == HAL_OK) {
    const char *const args[] = {"--build",    directory,  "--config", "Release",
                                "--parallel", tool->jobs, NULL};
    status = child(tool, tool->cmake, directory, args, NULL, false);
  }
  if (status == HAL_OK && windows(tool->host)) {
    char *bin = jb_tool_path(directory, "bin");
    char *release = jb_tool_path(directory, "bin/Release");
    status = bin && release ? file_kind(release, JB_FS_DIRECTORY, false) : HAL_ENOMEM;
    if (status == HAL_OK)
      status = move_contents(release, bin);
    else if (status == HAL_ENOENT)
      status = HAL_OK; /* A single-config generator already uses bin. */
    free(release);
    free(bin);
  }
  free(stamp);
  free(source);
  return status;
}

static hal_status_t install_cppcheck(const jb_tool_options_t *tool) {
  pin_field_t fields[] = {
      {"CPPCHECK_REPO", NULL}, {"CPPCHECK_REF", NULL}, {"CPPCHECK_VERSION", NULL}, {NULL, NULL}};
  hal_status_t status = read_pin(tool, "third_party/cppcheck_version.conf", fields);
  const char *repo = fields[0].value, *ref = fields[1].value, *version = fields[2].value;
  char *destination = NULL, *filesdir = NULL, *stamp = NULL;
  const char *definitions[] = {"-DCMAKE_BUILD_TYPE=Release", NULL, "-DBUILD_GUI=OFF",
                               "-DBUILD_TESTS=OFF", "-DDISABLE_DMAKE=ON"};
  if (status == HAL_OK && !valid_checkout(repo, ref, version))
    status = HAL_ECONFIG;
  if (status == HAL_OK) {
    destination = jb_tool_path(tool->tools_root, "cppcheck");
    if (destination) {
      filesdir = format("-DFILESDIR=%s/bin", destination);
      definitions[1] = filesdir;
      if (filesdir)
        stamp = format("cppcheck|%s|%s %s %s %s %s", ref, definitions[0], definitions[1],
                       definitions[2], definitions[3], definitions[4]);
    }
    if (!stamp)
      status = HAL_ENOMEM;
  }
  cppcheck_t work = {{tool, repo, ref, false}, version, definitions};
  bool changed = false;
  if (status == HAL_OK)
    status = publish(tool, destination, stamp, prepare_cppcheck, cppcheck_current, &work, &changed);
  if (status == HAL_OK && changed)
    fprintf(tool->log_to_stderr ? stderr : stdout, "cppcheck %s ready: %s/bin/cppcheck%s\n",
            version, destination, windows(tool->host) ? ".exe" : "");
  if (status == HAL_OK)
    status = report_ready(tool, destination,
                          windows(tool->host) ? "bin/cppcheck.exe" : "bin/cppcheck", changed);
  free(stamp);
  free(filesdir);
  free(destination);
  release_pin(fields);
  return status;
}

typedef struct {
  const jb_tool_options_t *tool;
  jb_tool_id_t id;
  const char *version;
  const char *major;
  const char *binary;
  const char *url;
  const char *digest;
} archive_tool_t;

/* A script the system interpreter runs: the sealed contents are the pinned release. */
static hal_status_t check_script_tool(const char *directory, void *context) {
  const archive_tool_t *work = context;
  const hal_status_t integrity = jb_tool_archive_contents(directory, true, work->tool->canceled);
  return integrity == HAL_OK ? regular_in(directory, work->binary) : integrity;
}

static hal_status_t check_arch_tool(const char *directory, void *context) {
  const archive_tool_t *work = context;
  const hal_status_t integrity = jb_tool_archive_contents(directory, true, work->tool->canceled);
  if (integrity != HAL_OK)
    return integrity;
  char *binary = jb_tool_path(directory, work->binary);
  if (!binary)
    return HAL_ENOMEM;
  hal_status_t status = executable_file(binary);
  if (status == HAL_OK && work->id == JB_TOOL_PMD) {
    char *jar = format("pmd-bin-%s/lib/pmd-cli-%s.jar", work->version, work->version);
    status = jar ? regular_in(directory, jar) : HAL_ENOMEM;
    free(jar);
    free(binary);
    return status;
  }
  jb_string_t output = {0};
  if (status == HAL_OK)
    status = jb_string_init(&output, jb_heap_allocator());
  const char *const args[] = {"--version", NULL};
  if (status == HAL_OK)
    status = child(work->tool, binary, directory, args, &output, true);
  if (status == HAL_OK) {
    const bool cmake = work->id == JB_TOOL_CMAKE_MINIMUM;
    char *expected =
        cmake ? format("cmake version %s", work->version) : format(" %s.", work->major);
    const char *text = jb_string_data(&output);
    const char *found = expected && !cmake ? strstr(text, expected) : NULL;
    if (!expected)
      status = HAL_ENOMEM;
    else if (cmake ? !first_line(text, expected)
                   : (!found || (size_t)(found - text) >= strcspn(text, "\r\n")))
      status = HAL_ECONFIG;
    free(expected);
  }
  jb_string_destroy(&output);
  free(binary);
  return status;
}

#ifndef JB_INSTALL_CHECK_ONLY
static hal_status_t check_pmd_version(const char *directory, const archive_tool_t *work) {
  const jb_tool_options_t *tool = work->tool;
  const bool win = windows(tool->host);
  char *entrypoint = win ? format("pmd-bin-%s/bin", work->version) : format("%s", work->binary);
  char *pmd = entrypoint ? jb_tool_path(directory, entrypoint) : NULL;
  free(entrypoint);
  if (!pmd)
    return HAL_ENOMEM;
  jb_string_t output = {0};
  hal_status_t status = jb_string_init(&output, jb_heap_allocator());
  if (status == HAL_OK && win && !tool->cmd)
    status = HAL_ENOENT;
  if (status == HAL_OK) {
    const char *const native_args[] = {"--version", NULL};
    /* The batch filename is fixed. The path supplied by the user is passed
     * only as the native working directory, outside the cmd command text. */
    const char *const command_args[] = {"/d", "/c", ".\\pmd.bat", "--version", NULL};
    status = child(tool, win ? tool->cmd : pmd, win ? pmd : directory,
                   win ? command_args : native_args, &output, true);
  }
  if (status == HAL_OK) {
    char *expected = format("PMD %s", work->version);
    const char *found = expected ? strstr(jb_string_data(&output), expected) : NULL;
    if (!expected) {
      status = HAL_ENOMEM;
    } else {
      const char after = found ? found[strlen(expected)] : 0;
      if (!found || (after && after != ' ' && after != '\r' && after != '\n'))
        status = HAL_ECONFIG;
    }
    free(expected);
  }
  if (status == HAL_ECONFIG)
    fprintf(stderr, "PMD %s version probe failed. Check that java is available.\n", work->version);
  jb_string_destroy(&output);
  free(pmd);
  return status;
}

typedef struct {
  const archive_tool_t *work;
  const char *directory;
  jb_install_archive_kind_t kind;
} extract_t;

static hal_status_t extract_archive(const char *archive, void *context) {
  const extract_t *stage = context;
  const jb_tool_options_t *tool = stage->work->tool;
  if (stage->kind == JB_INSTALL_TAR_XZ) {
    if (stage->work->id != JB_TOOL_XTENSA)
      return HAL_EUNSUPPORTED;
    /* This pinned .tar.xz has already passed SHA-256 verification. */
    const char *const args[] = {"-E", "tar", "xf", archive, NULL};
    return child(tool, tool->cmake, stage->directory, args, NULL, false);
  }
  const jb_archive_options_t options = {
      .max_entries = 200000u,
      .max_total_bytes = UINT64_C(8) * 1024u * 1024u * 1024u,
      .max_file_bytes = UINT64_C(1024) * 1024u * 1024u,
      .format = stage->kind == JB_INSTALL_ZIP ? JB_ARCHIVE_ZIP : JB_ARCHIVE_TAR_GZIP,
      .canceled = tool->canceled};
  jb_archive_result_t result;
  const hal_status_t status = jb_archive_extract(archive, stage->directory, &options, &result);
  if (status != HAL_OK)
    fprintf(stderr, "Cannot extract %s: %s (%s)\n", archive, result.message, result.entry);
  return status;
}

typedef struct {
  size_t count;
  char *name;
} archive_root_t;

static hal_status_t archive_root(void *context, const char *name, const jb_fs_info_t *info) {
  archive_root_t *root = context;
  ++root->count;
  if (root->count != 1 || info->kind != JB_FS_DIRECTORY)
    return HAL_OK;
  root->name = format("%s", name);
  return root->name ? HAL_OK : HAL_ENOMEM;
}

static hal_status_t unpack_root(const char *directory, const char *binary) {
  /* Some toolchain archives already place bin in the extraction root. */
  hal_status_t status = regular_in(directory, binary);
  if (status != HAL_ENOENT)
    return status;
  archive_root_t root = {0};
  status = jb_fs_list(directory, archive_root, &root);
  if (status == HAL_OK && (root.count != 1 || !root.name))
    status = HAL_ECONFIG;
  jb_temp_dir_t *scratch = NULL;
  if (status == HAL_OK)
    status = jb_temp_dir_create(directory, &scratch);
  if (status == HAL_OK) {
    /* A child of the archive root may have the root's own name (Xtensa). */
    char *child_dir = jb_tool_path(directory, root.name);
    char *moved = jb_tool_path(jb_temp_dir_path(scratch), "archive-root");
    status = child_dir && moved ? jb_fs_rename(child_dir, moved) : HAL_ENOMEM;
    if (status == HAL_OK)
      status = move_contents(moved, directory);
    free(moved);
    free(child_dir);
  }
  const hal_status_t removed = jb_temp_dir_remove(&scratch);
  if (removed != HAL_OK)
    jb_temp_dir_forget(&scratch);
  free(root.name);
  return status == HAL_OK ? removed : status;
}

static hal_status_t prepare_archive_tool(const char *directory, void *context) {
  const archive_tool_t *work = context;
  const jb_tool_options_t *tool = work->tool;
  char *cache = jb_tool_path(tool->tools_root, "downloads");
  if (!cache)
    return HAL_ENOMEM;
  extract_t stage = {.work = work, .directory = directory};
  hal_status_t status = jb_install_archive_kind(work->url, &stage.kind);
  if (status == HAL_OK)
    status = jb_download_global_init();
  if (status == HAL_OK) {
    const jb_download_options_t options = {.max_bytes = UINT64_C(2) * 1024u * 1024u * 1024u,
                                           .canceled = tool->canceled,
                                           .connect_timeout_ms = 30000u,
                                           .retry_delay_ms = 1000u,
                                           .max_attempts = 4u,
                                           .max_redirects = 8u};
    const jb_download_policy_t policy = {.idle_timeout_ms = 120000u, .use_proxy_environment = true};
    jb_download_result_t result;
    status = jb_install_fetch_with_policy(work->url, work->digest, cache, &options, &policy,
                                          UINT32_MAX, extract_archive, &stage, &result);
    if (status != HAL_OK && result.message[0])
      fprintf(stderr, "%s: %s\n", work->url, result.message);
    jb_download_global_cleanup();
  }
  if (status == HAL_OK) {
    status = work->id == JB_TOOL_PMD ? check_pmd_version(directory, work)
                                     : unpack_root(directory, work->binary);
  }
  if (status == HAL_OK)
    status = jb_tool_archive_contents(directory, false, tool->canceled);
  free(cache);
  return status;
}
#else
static hal_status_t prepare_archive_tool(const char *directory, void *context) {
  (void)directory;
  (void)context;
  return HAL_EUNSUPPORTED;
}
#endif

static hal_status_t install_archive_tool(archive_tool_t *work, const char *stamp) {
  if (!digits(work->digest, "0123456789abcdefABCDEF", 64u))
    return HAL_ECONFIG;
  jb_install_archive_kind_t kind;
  const hal_status_t classified = jb_install_archive_kind(work->url, &kind);
  if (classified != HAL_OK)
    return classified;
  const char *name = jb_tool_name(work->id);
  char *destination = jb_tool_path(work->tool->tools_root, name);
  bool changed = false;
  hal_status_t status =
      destination ? publish(work->tool, destination, stamp, prepare_archive_tool,
                            work->id == JB_TOOL_METRIXPP ? check_script_tool : check_arch_tool,
                            work, &changed)
                  : HAL_ENOMEM;
  if (status == HAL_OK && changed)
    fprintf(work->tool->log_to_stderr ? stderr : stdout, "%s %s ready: %s/%s\n", name,
            work->version, destination, work->binary);
  if (status == HAL_OK)
    status = report_ready(work->tool, destination, work->binary, changed);
  free(destination);
  return status;
}

typedef struct {
  const char *file;
  const char *version;
  const char *url;
  const char *digest;
} plain_pin_t;

static const plain_pin_t plain_pins[] = {
    {"third_party/pmd_version.conf", "PMD_VERSION", "PMD_URL", "PMD_SHA256"},
    {"third_party/metrixpp_version.conf", "METRIXPP_VERSION", "METRIXPP_URL", "METRIXPP_SHA256"},
};
JB_STATIC_ASSERT(COUNTOF(plain_pins) == JB_TOOL_METRIXPP - JB_TOOL_PMD + 1,
                 "one manifest per archive shared by every host");

static hal_status_t install_plain(const jb_tool_options_t *tool, jb_tool_id_t id) {
  const plain_pin_t *pin = &plain_pins[id - JB_TOOL_PMD];
  pin_field_t fields[] = {
      {pin->version, NULL}, {pin->url, NULL}, {pin->digest, NULL}, {NULL, NULL}};
  hal_status_t status = read_pin(tool, pin->file, fields);
  const char *version = fields[0].value, *url = fields[1].value, *digest = fields[2].value;
  char *binary = NULL, *stamp = NULL;
  if (status == HAL_OK && !filename_token(version))
    status = HAL_ECONFIG;
  if (status == HAL_OK) {
    binary = id == JB_TOOL_PMD
                 ? format("pmd-bin-%s/bin/%s", version, windows(tool->host) ? "pmd.bat" : "pmd")
                 : format("metrix++.py");
    stamp = format("%s|%s|%s", jb_tool_name(id), version, digest);
    if (!binary || !stamp)
      status = HAL_ENOMEM;
  }
  archive_tool_t work = {tool, id, version, NULL, binary, url, digest};
  if (status == HAL_OK)
    status = install_archive_tool(&work, stamp);
  free(stamp);
  free(binary);
  release_pin(fields);
  return status;
}

typedef struct {
  const char *file;
  const char *prefix;
  const char *revision;
  const char *stem;
  const char *major;
  const char *triple;
} arch_pin_t;

static const arch_pin_t arch_pins[] = {
    {"third_party/riscv_toolchain_version.conf", "RISCV_TOOLCHAIN", "RISCV_TOOLCHAIN_TAG",
     "RISCV_TOOLCHAIN_ASSET_STEM", "RISCV_TOOLCHAIN_GCC_MAJOR", "RISCV_TOOLCHAIN_TRIPLE"},
    {"third_party/xtensa_toolchain_version.conf", "XTENSA_TOOLCHAIN", "XTENSA_TOOLCHAIN_VERSION",
     "XTENSA_TOOLCHAIN_ASSET_STEM", "XTENSA_TOOLCHAIN_GCC_MAJOR", NULL},
    {"third_party/cmake_minimum_version.conf", "CMAKE_MINIMUM", "CMAKE_MINIMUM_VERSION", NULL, NULL,
     NULL},
};
JB_STATIC_ASSERT(COUNTOF(arch_pins) == JB_TOOL_CMAKE_MINIMUM - JB_TOOL_RISCV + 1,
                 "one manifest per platform-specific archive");

static hal_status_t install_arch(const jb_tool_options_t *tool, jb_tool_id_t id) {
  const arch_pin_t *pin = &arch_pins[id - JB_TOOL_RISCV];
  const bool win = windows(tool->host);
  const bool cmake = id == JB_TOOL_CMAKE_MINIMUM;
  const char *arch = NULL, *checksum = NULL;
  switch (tool->host) {
  case JB_TOOL_LINUX_X86_64:
    arch = "x86_64";
    checksum = "X86_64_LIN";
    break;
  case JB_TOOL_LINUX_AARCH64:
    arch = "aarch64";
    checksum = "AARCH64_LIN";
    break;
  case JB_TOOL_WINDOWS_X64:
    if (id == JB_TOOL_RISCV) {
      arch = "x64";
      checksum = "X64_WIN";
    }
    break;
  case JB_TOOL_LINUX_OTHER:
  case JB_TOOL_WINDOWS_OTHER:
    break;
  }
  if (!arch)
    return HAL_EUNSUPPORTED;
  char *url_key = format("%s_RELEASE_BASE", pin->prefix);
  char *sha_key = format("%s_SHA256_%s", pin->prefix, checksum);
  pin_field_t fields[] = {{url_key, NULL},   {pin->revision, NULL}, {sha_key, NULL},
                          {pin->stem, NULL}, {pin->major, NULL},    {pin->triple, NULL},
                          {NULL, NULL}};
  hal_status_t status = url_key && sha_key ? read_pin(tool, pin->file, fields) : HAL_ENOMEM;
  const char *version = fields[1].value, *digest = fields[2].value;
  const char *stem = fields[3].value, *major = fields[4].value, *triple = fields[5].value;
  char *asset = NULL, *binary = NULL, *url = NULL, *stamp = NULL;
  if (status == HAL_OK &&
      (!filename_token(version) ||
       (!cmake && (!filename_token(stem) || !digits(major, "0123456789", strlen(major)))) ||
       (triple && !filename_token(triple))))
    status = HAL_ECONFIG;
  if (status == HAL_OK) {
    if (cmake) {
      asset = format("cmake-%s-linux-%s.tar.gz", version, arch);
      binary = format("bin/cmake");
    } else if (id == JB_TOOL_XTENSA) {
      asset = format("%s-%s-linux-gnu.tar.xz", stem, arch);
      binary = format("bin/xtensa-esp32s3-elf-gcc");
    } else {
      asset = format("%s-%s-%s", stem, arch, win ? "win.zip" : "lin.tar.gz");
      binary = format("bin/%s-gcc%s", triple, win ? ".exe" : "");
    }
    if (asset && binary) {
      url = format("%s/%s%s/%s", fields[0].value, cmake ? "v" : "", version, asset);
      stamp = format("%s|%s|%s|%s", jb_tool_name(id), version, asset, digest);
    }
    if (!url || !stamp)
      status = HAL_ENOMEM;
  }
  archive_tool_t work = {tool, id, version, major, binary, url, digest};
  if (status == HAL_OK)
    status = install_archive_tool(&work, stamp);
  free(stamp);
  free(url);
  free(binary);
  free(asset);
  release_pin(fields);
  free(sha_key);
  free(url_key);
  return status;
}

static hal_status_t dependency(const jb_tool_options_t *tool, jb_tool_id_t id) {
  const char *name = jb_tool_name(id);
  char *relative =
      format("scripts/ensure_%s.cmake", id == JB_TOOL_UNICODE_TEST ? "unicode_test" : name);
  char *script = relative ? jb_tool_path(tool->source_root, relative) : NULL;
  char *git = format("-Djb_git=%s", tool->git);
  free(relative);
  const char *const args[] = {"-DJB_VERIFY_ONLY=ON", git, "-P", script, NULL};
  const hal_status_t status = script && git ? child(tool, tool->cmake, tool->source_root,
                                                    args + (tool->check ? 0u : 1u), NULL, false)
                                            : HAL_ENOMEM;
  free(git);
  free(script);
  return status;
}

hal_status_t jb_tool_run(jb_tool_id_t id, const jb_tool_options_t *options) {
  bool repair = false;
  jb_tool_options_t settings = *options;
  settings.repair_required = &repair;
  const jb_tool_options_t *tool = &settings;
  hal_status_t status;
  if (id == JB_TOOL_UNITY)
    status = install_unity(tool);
  else if (id == JB_TOOL_CPPCHECK)
    status = install_cppcheck(tool);
  else if (id <= JB_TOOL_METRIXPP)
    status = install_plain(tool, id);
  else if (id <= JB_TOOL_CMAKE_MINIMUM)
    status = install_arch(tool, id);
  else
    status = dependency(tool, id);
  if (options->repair_required)
    *options->repair_required = repair;
  if (repair && tool->ready == NULL)
    fprintf(stderr,
            "Pinned %s is not ready below %s. The installation or its integrity "
            "manifest is missing or different. Rerun setup without --check for the same "
            "tools root.\n",
            jb_tool_name(id), tool->tools_root);
  else if (status != HAL_OK && tool->ready == NULL)
    fprintf(stderr, "%s: %s (%s)\n", jb_tool_name(id),
            status == HAL_EUNSUPPORTED ? "No pinned tool for this host"
                                       : "Cannot prepare pinned tool",
            hal_status_to_string(status));
  return status;
}

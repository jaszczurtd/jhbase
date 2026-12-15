#ifndef _WIN32
#define _GNU_SOURCE /* sched_getaffinity */
#endif

#include "jb_tool_recipes.h"

#include <jb/filesystem.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <sched.h>
#include <stdatomic.h>
#include <sys/utsname.h>
#include <unistd.h>
#endif

#ifdef _WIN32
static volatile LONG interrupted;

static BOOL WINAPI on_interrupt(DWORD event) {
  if (event != CTRL_C_EVENT && event != CTRL_BREAK_EVENT)
    return FALSE;
  (void)InterlockedExchange(&interrupted, 1);
  return TRUE;
}

static bool canceled(void *context) {
  (void)context;
  return InterlockedCompareExchange(&interrupted, 0, 0) != 0;
}

static char *utf8_text(const wchar_t *text) {
  const int count =
      WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, NULL, 0, NULL, NULL);
  if (count <= 0)
    return NULL;
  char *out = malloc((size_t)count);
  if (out && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text, -1, out, count, NULL, NULL) !=
                 count) {
    free(out);
    out = NULL;
  }
  return out;
}

static char *command_processor(void) {
  wchar_t directory[MAX_PATH];
  const UINT count = GetSystemDirectoryW(directory, MAX_PATH);
  if (count == 0 || count >= MAX_PATH)
    return NULL;
  char *base = utf8_text(directory);
  char *cmd = base ? jb_tool_path(base, "cmd.exe") : NULL;
  free(base);
  return cmd;
}

static jb_tool_host_t native_host(void) {
  SYSTEM_INFO info;
  GetNativeSystemInfo(&info);
  return info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ? JB_TOOL_WINDOWS_X64
                                                                     : JB_TOOL_WINDOWS_OTHER;
}

static unsigned default_jobs(void) {
  SYSTEM_INFO info;
  GetSystemInfo(&info);
  return info.dwNumberOfProcessors ? (unsigned)info.dwNumberOfProcessors : 4u;
}
#else
JB_STATIC_ASSERT(ATOMIC_INT_LOCK_FREE == 2, "signal flag must be lock-free");
static atomic_int interrupted;

static void on_interrupt(int signum) {
  (void)signum;
  atomic_store_explicit(&interrupted, 1, memory_order_relaxed);
}

static bool canceled(void *context) {
  (void)context;
  return atomic_load_explicit(&interrupted, memory_order_relaxed) != 0;
}

static jb_tool_host_t native_host(void) {
  struct utsname host;
  if (uname(&host) == 0) {
    if (strcmp(host.machine, "x86_64") == 0)
      return JB_TOOL_LINUX_X86_64;
    if (strcmp(host.machine, "aarch64") == 0 || strcmp(host.machine, "arm64") == 0)
      return JB_TOOL_LINUX_AARCH64;
  }
  return JB_TOOL_LINUX_OTHER;
}

static unsigned default_jobs(void) {
  cpu_set_t cpus;
  if (sched_getaffinity(0, sizeof cpus, &cpus) == 0) {
    const int count = CPU_COUNT(&cpus);
    if (count > 0)
      return (unsigned)count;
  }
  const long count = sysconf(_SC_NPROCESSORS_ONLN);
  return count > 0 && count <= INT_MAX ? (unsigned)count : 4u;
}
#endif

static bool jobs_valid(const char *text) {
  unsigned value = 0;
  for (; *text; ++text) {
    if (*text < '0' || *text > '9')
      return false;
    const unsigned digit = (unsigned)(*text - '0');
    if (value > ((unsigned)INT_MAX - digit) / 10u)
      return false;
    value = 10u * value + digit;
  }
  return value != 0;
}

static bool absolute(const char *path) {
  bool is_absolute = false;
  return path && jb_fs_path_is_absolute(path, &is_absolute) == HAL_OK && is_absolute;
}

static void help(void) {
  puts("Usage: jb_install_tools --source-root ABS --cmake ABS --git ABS"
       " [--check] [--tools-root PATH] [-j N]");
  fputs("       [", stdout);
  for (int id = 0; id < JB_TOOL_COUNT; ++id)
    printf("%s%s", id ? "|" : "", jb_tool_name((jb_tool_id_t)id));
  puts(" ...]");
}

static hal_status_t tools_path(const jb_tool_options_t *options, const char *override, char **out) {
  const char *directory = override;
#ifdef _WIN32
  char *env_path = NULL;
  if (!directory) {
    size_t size = 0;
    (void)_wgetenv_s(&size, NULL, 0, L"JHBASE_TOOLS_ROOT");
    if (size) {
      wchar_t *wide = calloc(size, sizeof *wide);
      if (!wide || _wgetenv_s(&size, wide, size, L"JHBASE_TOOLS_ROOT") != 0) {
        free(wide);
        return HAL_ENOMEM;
      }
      env_path = utf8_text(wide);
      free(wide);
      if (!env_path)
        return HAL_EPROTO;
    }
    directory = env_path;
  }
#else
  if (!directory)
    directory = getenv("JHBASE_TOOLS_ROOT");
#endif
  char *path = NULL;
  if (!directory || !*directory) {
    path = jb_tool_path(options->source_root, ".build/tools");
  } else if (absolute(directory)) {
    path = jb_tool_path(options->source_root, directory);
  } else {
    size_t size = 0;
    if (jb_fs_cwd(NULL, 0, &size) == HAL_OK) {
      char *cwd = malloc(size);
      if (cwd && jb_fs_cwd(cwd, size, &size) == HAL_OK)
        path = jb_tool_path(cwd, directory);
      free(cwd);
    }
  }
#ifdef _WIN32
  free(env_path);
#endif
  if (!path)
    return HAL_EINVAL;
  hal_status_t status = options->check ? HAL_OK : jb_fs_mkdir(path, true);
#ifndef _WIN32
  /* The legacy Linux stamp for cppcheck contains the physical tools path. */
  size_t size = 0;
  if (status == HAL_OK)
    status = jb_fs_realpath(path, NULL, 0, &size);
  if (status == HAL_OK) {
    char *resolved = malloc(size);
    status = resolved ? jb_fs_realpath(path, resolved, size, &size) : HAL_ENOMEM;
    if (status == HAL_OK) {
      free(path);
      path = resolved;
    } else {
      free(resolved);
    }
  } else if (options->check && status == HAL_ENOENT) {
    status = HAL_OK;
  }
#endif
  if (status == HAL_OK)
    *out = path;
  else
    free(path);
  return status;
}

static int install(jb_tool_options_t *options, const char *override, const jb_tool_id_t *selected,
                   size_t count) {
  char *tools = NULL;
  hal_status_t status = tools_path(options, override, &tools);
  if (status != HAL_OK) {
    fprintf(stderr, "Cannot prepare tools root (%s)\n", hal_status_to_string(status));
    return 1;
  }
  options->tools_root = tools;
#ifdef _WIN32
  char *cmd = command_processor();
  options->cmd = cmd;
  (void)SetConsoleCtrlHandler(on_interrupt, TRUE);
#else
  (void)signal(SIGINT, on_interrupt);
  (void)signal(SIGTERM, on_interrupt);
  struct sigaction hangup;
  if (sigaction(SIGHUP, NULL, &hangup) == 0 && hangup.sa_handler != SIG_IGN)
    (void)signal(SIGHUP, on_interrupt);
#endif
  for (size_t i = 0; i < count && status == HAL_OK; ++i) {
    status = canceled(NULL) ? HAL_ECANCELED : jb_tool_run(selected[i], options);
  }
  if (status == HAL_OK)
    printf("Pinned tools ready below %s\n", tools);
#ifdef _WIN32
  (void)SetConsoleCtrlHandler(on_interrupt, FALSE);
  free(cmd);
#endif
  free(tools);
  return status == HAL_OK ? 0 : status == HAL_ECANCELED ? 130 : 1;
}

static int run(int argc, const char *const *argv) {
  char jobs[16];
  (void)snprintf(jobs, sizeof jobs, "%u", default_jobs());
  jb_tool_options_t options = {.jobs = jobs, .host = native_host(), .canceled = canceled};
  const char *override = NULL;
  jb_tool_id_t *selected = calloc((size_t)argc + JB_TOOL_COUNT, sizeof *selected);
  if (!selected)
    return 1;
  size_t count = 0;
  int result = 2;
  for (int i = 1; i < argc; ++i) {
    const char *arg = argv[i];
    const char **value = NULL;
    if (strcmp(arg, "--help") == 0) {
      help();
      result = 0;
      goto done;
    }
    if (strcmp(arg, "--check") == 0) {
      options.check = true;
      continue;
    }
    if (strcmp(arg, "--source-root") == 0)
      value = &options.source_root;
    else if (strcmp(arg, "--tools-root") == 0)
      value = &override;
    else if (strcmp(arg, "--cmake") == 0)
      value = &options.cmake;
    else if (strcmp(arg, "--git") == 0)
      value = &options.git;
    else if (strcmp(arg, "-j") == 0)
      value = &options.jobs;
    if (value) {
      if (++i == argc || !*argv[i]) {
        fprintf(stderr, "%s requires a value\n", arg);
        goto done;
      }
      *value = argv[i];
    } else if (strncmp(arg, "-j", 2) == 0) {
      options.jobs = arg + 2;
    } else if (*arg == '-') {
      fprintf(stderr, "Unknown argument: %s\n", arg);
      goto done;
    } else {
      int id = 0;
      while (id < JB_TOOL_COUNT && strcmp(arg, jb_tool_name((jb_tool_id_t)id)) != 0)
        ++id;
      if (id == JB_TOOL_COUNT) {
        fprintf(stderr, "Unknown tool: %s\n", arg);
        result = 1;
        goto done;
      }
      selected[count++] = (jb_tool_id_t)id;
    }
  }
  if (!absolute(options.source_root) || !absolute(options.cmake) || !absolute(options.git) ||
      !jobs_valid(options.jobs)) {
    fputs("--source-root, --cmake and --git require absolute paths and -j requires a positive "
          "count\n",
          stderr);
    goto done;
  }
#ifdef JB_INSTALL_CHECK_ONLY
  if (!options.check) {
    fputs("This tools verifier requires --check\n", stderr);
    goto done;
  }
#endif
  if (count == 0)
    for (int id = 0; id < JB_TOOL_COUNT; ++id)
      if (jb_tool_default((jb_tool_id_t)id, options.host))
        selected[count++] = (jb_tool_id_t)id;
  result = install(&options, override, selected, count);
done:
  free(selected);
  return result;
}

#ifdef _WIN32
int wmain(int argc, wchar_t **wide) {
  const char **argv = calloc((size_t)argc + 1u, sizeof *argv);
  if (!argv)
    return 1;
  int i = 0;
  while (i < argc && (argv[i] = utf8_text(wide[i])) != NULL)
    ++i;
  const int result = i == argc ? run(argc, argv) : 1;
  for (int j = 0; j < i; ++j)
    free((void *)argv[j]);
  free(argv);
  return result;
}
#else
int main(int argc, char **argv) { return run(argc, (const char *const *)argv); }
#endif

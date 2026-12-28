#ifndef JB_TOOL_RECIPES_H
#define JB_TOOL_RECIPES_H

#include <jb/cancel.h>
#include <jb/status.h>

typedef enum {
  JB_TOOL_UNITY,
  JB_TOOL_CPPCHECK,
  JB_TOOL_PMD,
  JB_TOOL_METRIXPP,
  JB_TOOL_RISCV,
  JB_TOOL_XTENSA,
  JB_TOOL_CMAKE_MINIMUM,
  JB_TOOL_UTF8PROC,
  JB_TOOL_UNICODE_TEST,
  JB_TOOL_LIBARCHIVE,
  JB_TOOL_ZLIB,
  JB_TOOL_CURL,
  JB_TOOL_COUNT
} jb_tool_id_t;

typedef enum {
  JB_TOOL_LINUX_X86_64,
  JB_TOOL_LINUX_AARCH64,
  JB_TOOL_LINUX_OTHER,
  JB_TOOL_WINDOWS_X64,
  JB_TOOL_WINDOWS_OTHER
} jb_tool_host_t;

/* Report the verified local executable, or the Unity checkout directory. */
typedef hal_status_t (*jb_tool_ready_fn)(void *context, const char *path, bool changed);

typedef struct {
  const char *source_root;
  const char *tools_root;
  const char *cmake;
  const char *git;
  const char *cmd;
  const char *jobs;
  jb_tool_host_t host;
  bool check;
  bool log_to_stderr;
  jb_cancel_fn canceled;
  jb_tool_ready_fn ready;
  void *ready_context;
  bool *repair_required; /* Check found an outdated installation. */
} jb_tool_options_t;

const char *jb_tool_name(jb_tool_id_t id);
bool jb_tool_default(jb_tool_id_t id, jb_tool_host_t host);
hal_status_t jb_tool_run(jb_tool_id_t id, const jb_tool_options_t *options);

/* Build an owned absolute child path. The caller frees the result. */
char *jb_tool_path(const char *base, const char *path);

/* Seal a staged archive tree or compare its exact entries and contents.
 * Links are recorded separately and their targets are never traversed. */
hal_status_t jb_tool_archive_contents(const char *directory, bool check, jb_cancel_fn canceled);

#endif

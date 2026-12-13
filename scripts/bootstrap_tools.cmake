cmake_minimum_required(VERSION 3.22)
file(REAL_PATH "${CMAKE_CURRENT_LIST_DIR}/.." jb_root)

if(JB_BOOTSTRAP_MODE STREQUAL "help")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E echo
    "Usage: ensure_tools [--check] [--tools-root PATH] [--cmake PATH] [--git PATH] [-j N] [TOOL ...]")
  execute_process(COMMAND "${CMAKE_COMMAND}" -E echo
    "The default tool set depends on the host. See doc/en/dependencies.md.")
  return()
endif()

if(JB_BOOTSTRAP_MODE STREQUAL "hooks")
  # A source export may be inside an unrelated Git repository.
  if(EXISTS "${jb_root}/.git")
    find_program(jb_git NAMES git REQUIRED)
    if(NOT CMAKE_HOST_WIN32)
      execute_process(COMMAND chmod +x "${jb_root}/.githooks/pre-commit"
        "${jb_root}/.githooks/commit-msg" COMMAND_ERROR_IS_FATAL ANY)
    endif()
    execute_process(COMMAND "${jb_git}" -C "${jb_root}" config core.hooksPath .githooks
      COMMAND_ERROR_IS_FATAL ANY)
    message(STATUS "Git hooks configured: .githooks")
  endif()
  return()
endif()

if(NOT JB_BOOTSTRAP_MODE MATCHES "^(check|install)$")
  message(FATAL_ERROR "The tools launcher must provide a mode.")
endif()

set(jb_filename jb_install_tools)
set(jb_generator Ninja)
if(CMAKE_HOST_WIN32)
  set(jb_filename jb_install_tools.exe)
  set(jb_generator "Visual Studio 17 2022")
endif()

# Keep the executable with its checkout. Detached gate worktrees can build
# the verifier offline, independently of the installed tools they share.
set(jb_directory ".build/bootstrap-${JB_BOOTSTRAP_MODE}")
set(jb_build "${jb_root}/${jb_directory}")
file(MAKE_DIRECTORY "${jb_build}")
file(LOCK "${jb_build}/bootstrap.lock" GUARD PROCESS)
if(JB_BOOTSTRAP_MODE STREQUAL "install")
  find_program(jb_git NAMES git REQUIRED)
  foreach(jb_dep IN ITEMS libarchive zlib curl)
    execute_process(COMMAND "${CMAKE_COMMAND}" "-Djb_git=${jb_git}"
      -P "${jb_root}/scripts/ensure_${jb_dep}.cmake"
      OUTPUT_VARIABLE jb_output COMMAND_ERROR_IS_FATAL ANY)
  endforeach()
  set(jb_options -DJHBASE_ARCHIVE=ON -DJHBASE_DOWNLOAD=ON -DJHBASE_INSTALLER=ON "-Djb_git=${jb_git}")
else()
  set(jb_options -DJHBASE_CHECK_TOOLS=ON)
endif()
if(NOT CMAKE_HOST_WIN32)
  list(APPEND jb_options -DCMAKE_BUILD_TYPE=Release)
endif()
if(JB_BOOTSTRAP_MODE STREQUAL "install" OR NOT EXISTS "${jb_build}/CMakeCache.txt")
  execute_process(COMMAND "${CMAKE_COMMAND}" -S "${jb_root}" -B "${jb_build}"
    -G "${jb_generator}" -DBUILD_TESTING=OFF
    -DJHBASE_HOST=ON ${jb_options}
    OUTPUT_VARIABLE jb_output RESULT_VARIABLE jb_result)
  if(NOT jb_result STREQUAL "0")
    message(FATAL_ERROR "Could not configure jb_install_tools (${JB_BOOTSTRAP_MODE}).\n${jb_output}")
  endif()
endif()
set(jb_parallel)
if(DEFINED JB_BOOTSTRAP_JOBS AND NOT JB_BOOTSTRAP_JOBS STREQUAL "")
  set(jb_parallel --parallel "${JB_BOOTSTRAP_JOBS}")
endif()
execute_process(COMMAND "${CMAKE_COMMAND}" --build "${jb_build}"
  --target jb_install_tools --config Release ${jb_parallel}
  OUTPUT_VARIABLE jb_output RESULT_VARIABLE jb_result)
if(NOT jb_result STREQUAL "0")
  message(FATAL_ERROR "Could not build jb_install_tools (${JB_BOOTSTRAP_MODE}).\n${jb_output}")
endif()

# Keep launchers away from the linker output when another build runs. Publish
# a complete executable and leave it alone on an unchanged build.
set(jb_relative "${jb_directory}/launcher/${jb_filename}")
set(jb_program "${jb_root}/${jb_relative}")
set(jb_built "${jb_build}/bin/${jb_filename}")
execute_process(COMMAND "${CMAKE_COMMAND}" -E compare_files "${jb_built}" "${jb_program}"
  RESULT_VARIABLE jb_same)
if(NOT jb_same STREQUAL "0")
  file(MAKE_DIRECTORY "${jb_build}/launcher")
  set(jb_stage "${jb_program}.staging")
  file(REMOVE "${jb_stage}")
  file(COPY_FILE "${jb_built}" "${jb_stage}")
  if(NOT CMAKE_HOST_WIN32)
    file(CHMOD "${jb_stage}" PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
      GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
  endif()
  file(RENAME "${jb_stage}" "${jb_program}" RESULT jb_result)
  if(NOT jb_result STREQUAL "0")
    file(REMOVE "${jb_stage}")
    message(FATAL_ERROR "Could not publish jb_install_tools: ${jb_result}")
  endif()
endif()

# The launchers resolve this ASCII path relative to the source root.
execute_process(COMMAND "${CMAKE_COMMAND}" -E echo "${jb_relative}")

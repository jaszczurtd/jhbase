cmake_minimum_required(VERSION 3.22)
file(REMOVE_RECURSE "${JB_TEST_ROOT}")
set(root "${JB_TEST_ROOT}")
set(source "${root}/checkout")
file(COPY "${JB_SOURCE}/CMakeLists.txt" "${JB_SOURCE}/cmake" "${JB_SOURCE}/include"
  "${JB_SOURCE}/src" "${JB_SOURCE}/tools" DESTINATION "${source}")
file(COPY "${JB_SOURCE}/third_party/ryu" DESTINATION "${source}/third_party")
file(COPY "${JB_SOURCE}/scripts/bootstrap_tools.cmake" DESTINATION "${source}/scripts")

function(bootstrap out)
  execute_process(COMMAND "${CMAKE_COMMAND}" -DJB_BOOTSTRAP_MODE=check -DJB_BOOTSTRAP_JOBS=2
    -P "${source}/scripts/bootstrap_tools.cmake"
    RESULT_VARIABLE status OUTPUT_VARIABLE program ERROR_VARIABLE error
    OUTPUT_STRIP_TRAILING_WHITESPACE)
  if(NOT status STREQUAL "0" OR NOT EXISTS "${source}/${program}")
    message(FATAL_ERROR "Offline verifier bootstrap returned ${status}.\n${program}${error}")
  endif()
  set(${out} "${source}/${program}" PARENT_SCOPE)
endfunction()

bootstrap(before)
file(APPEND "${source}/src/json_parse.c" "\n/* A source edit between checks. */\n")
file(WRITE "${source}/src/.json_parse.c.swp" "")
bootstrap(JB_INSTALLER_EXE)
if(NOT before STREQUAL JB_INSTALLER_EXE)
  message(FATAL_ERROR "Rechecking after an edit changed the verifier location")
endif()
set(JB_TEST_ROOT "${root}/cli")
include("${JB_SOURCE}/tests/check_installer_cli.cmake")
file(REMOVE_RECURSE "${root}")

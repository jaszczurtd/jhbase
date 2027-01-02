# Check owned source text, including files outside Git in a clean source copy.
file(GLOB_RECURSE sources "${JB_SOURCE}/include/*.h" "${JB_SOURCE}/src/*.[ch]" "${JB_SOURCE}/src/*.cpp"
  "${JB_SOURCE}/doc/*.md" "${JB_SOURCE}/cmake/*.cmake" "${JB_SOURCE}/scripts/*.sh"
  "${JB_SOURCE}/scripts/*.cmake" "${JB_SOURCE}/scripts/*.ps1" "${JB_SOURCE}/tools/*.[ch]"
  "${JB_SOURCE}/.vscode/*.json")
file(GLOB test_sources "${JB_SOURCE}/tests/*.[ch]" "${JB_SOURCE}/tests/*.cpp"
  "${JB_SOURCE}/tests/*.cmake" "${JB_SOURCE}/tests/*.ld" "${JB_SOURCE}/tests/*.sh"
  "${JB_SOURCE}/.githooks/*" "${JB_SOURCE}/third_party/*.conf")
list(APPEND sources ${test_sources})
file(GLOB_RECURSE examples "${JB_SOURCE}/examples/*.c")
list(APPEND sources ${examples})
list(APPEND sources "${JB_SOURCE}/CMakeLists.txt" "${JB_SOURCE}/runalltests.sh"
  "${JB_SOURCE}/runalltests.ps1" "${JB_SOURCE}/README.md" "${JB_SOURCE}/README.pl.md")
foreach(path IN LISTS sources)
  file(READ "${path}" content)
  if(path MATCHES "/src/(http_server|websocket)[.]c$" AND content MATCHES "->accept[ ]*[(]")
    message(FATAL_ERROR "Use jb_http_accept_live for the shared accept budget and ended connections: ${path}")
  endif()
  if(content MATCHES "[ \t]+\n" OR content MATCHES "\r" OR NOT content MATCHES "\n$")
    message(FATAL_ERROR "Trailing whitespace, CR or missing final newline: ${path}")
  endif()
endforeach()

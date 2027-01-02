#!/usr/bin/env bash
# Acceptance of the jhbase library on Linux. --prepare bootstraps the pinned
# dependencies for the selected stages. Test runs build an offline verifier.
set -euo pipefail

JB_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
JB_HAL="${JHBASE_HAL_ROOT:-${JB_ROOT}/../JaszczurHAL}"
JB_TOOLS="${JHBASE_TOOLS_ROOT:-${JB_ROOT}/.build/tools}"
JB_JOBS=4
JB_STAGE=""
JB_COMMIT=""
JB_PREPARE=0
JB_STAGES=(host sanitizers memcheck fuzz freestanding comparison clean analysis complexity quality)
while (($#)); do
  case "$1" in
    --stage) JB_STAGE="${2:?--stage needs a name}"; shift 2 ;;
    --commit)
      JB_COMMIT=HEAD; shift
      if (($#)) && [[ "$1" != -* ]]; then JB_COMMIT="$1"; shift; fi ;;
    --hal-root) JB_HAL="${2:?--hal-root needs a path}"; shift 2 ;;
    --tools-root) JB_TOOLS="${2:?--tools-root needs a path}"; shift 2 ;;
    --prepare) JB_PREPARE=1; shift ;;
    --list-stages) printf '%s\n' "${JB_STAGES[@]}"; exit 0 ;;
    -j) JB_JOBS="${2:?missing job count}"; shift 2 ;;
    -j[0-9]*) JB_JOBS="${1#-j}"; shift ;;
    --help)
      printf '%s\n' 'Usage: ./runalltests.sh [--stage NAME] [--commit [REF]] [--hal-root PATH]' \
        '                       [--tools-root PATH] [-j N]' \
        '       ./runalltests.sh --prepare [--stage NAME] [--tools-root PATH] [-j N]'
      exit 0 ;;
    *) printf 'Unknown argument: %s\n' "$1" >&2; exit 2 ;;
  esac
done
[[ "$JB_JOBS" =~ ^[1-9][0-9]*$ ]] || { printf '%s\n' 'Invalid job count' >&2; exit 2; }
if ((JB_PREPARE)) && [[ -n "$JB_COMMIT" ]]; then
  printf '%s\n' '--prepare applies to the current checkout' >&2
  exit 2
fi
if ((!JB_PREPARE)); then
  JB_HAL="$(cd "$JB_HAL" && pwd -P)"
fi
mkdir -p "$JB_TOOLS"
JB_TOOLS="$(cd "$JB_TOOLS" && pwd -P)"
JB_GATE="${JB_ROOT}/.build/gate"
mkdir -p "$JB_GATE"
export LC_ALL=C

if [[ -n "$JB_COMMIT" ]]; then
  JB_REVISION="$(git -C "$JB_ROOT" rev-parse --verify "${JB_COMMIT}^{commit}")"
  JB_CHECKOUT="$(mktemp -d "${JB_GATE}/commit-XXXXXXXX")"
  rmdir "$JB_CHECKOUT"
  git -C "$JB_ROOT" worktree add --detach "$JB_CHECKOUT" "$JB_REVISION"
  trap 'git -C "$JB_ROOT" worktree remove --force "$JB_CHECKOUT"' EXIT
  if [[ -f "${JB_CHECKOUT}/third_party/utf8proc_version.conf" && -d "${JB_ROOT}/third_party/utf8proc/.git" ]]; then
    mkdir -p "${JB_CHECKOUT}/third_party/utf8proc"
    cp -a "${JB_ROOT}/third_party/utf8proc/." "${JB_CHECKOUT}/third_party/utf8proc/"
    cmake -DJB_VERIFY_ONLY=ON -P "${JB_CHECKOUT}/scripts/ensure_utf8proc.cmake"
  fi
  for jb_dependency in libarchive zlib curl; do
    if [[ -f "${JB_CHECKOUT}/third_party/${jb_dependency}_version.conf" && -d "${JB_ROOT}/third_party/${jb_dependency}/.git" ]]; then
      mkdir -p "${JB_CHECKOUT}/third_party/${jb_dependency}"
      cp -a "${JB_ROOT}/third_party/${jb_dependency}/." "${JB_CHECKOUT}/third_party/${jb_dependency}/"
      cmake -DJB_VERIFY_ONLY=ON -P "${JB_CHECKOUT}/scripts/ensure_${jb_dependency}.cmake"
    fi
  done
  if [[ -f "${JB_CHECKOUT}/third_party/unicode_test_version.conf" && -d "${JB_ROOT}/tests/fixtures/unicode" ]]; then
    mkdir -p "${JB_CHECKOUT}/tests/fixtures"
    cp -a "${JB_ROOT}/tests/fixtures/unicode" "${JB_CHECKOUT}/tests/fixtures/unicode"
    cmake -DJB_VERIFY_ONLY=ON -P "${JB_CHECKOUT}/scripts/ensure_unicode_test.cmake"
  fi
  JB_ARGS=(--hal-root "$JB_HAL" -j "$JB_JOBS")
  [[ -z "$JB_STAGE" ]] || JB_ARGS+=(--stage "$JB_STAGE")
  JHBASE_TOOLS_ROOT="$JB_TOOLS" \
    JHBASE_COMPARISON_ROOT="${JHBASE_COMPARISON_ROOT:-${JB_ROOT}/.build/comparison}" \
    "${JB_CHECKOUT}/runalltests.sh" "${JB_ARGS[@]}"
  exit 0
fi

if [[ -n "$JB_STAGE" ]]; then
  jb_found=0
  for jb_name in "${JB_STAGES[@]}"; do
    [[ "$jb_name" != "$JB_STAGE" ]] || jb_found=1
  done
  ((jb_found)) || { printf 'Unknown stage: %s\n' "$JB_STAGE" >&2; exit 2; }
  JB_STAGES=("$JB_STAGE")
fi

# Preparation and verification share the same list of pinned dependencies.
jb_tools_needed=()
for jb_name in "${JB_STAGES[@]}"; do
  case "$jb_name" in
    host | sanitizers | memcheck) jb_stage_tools=(unity utf8proc unicode-test libarchive zlib curl) ;;
    clean) jb_stage_tools=(unity cmake-minimum utf8proc unicode-test libarchive zlib curl) ;;
    freestanding) jb_stage_tools=(riscv-toolchain xtensa-toolchain utf8proc) ;;
    analysis) jb_stage_tools=(cppcheck utf8proc libarchive curl) ;;
    complexity) jb_stage_tools=(metrixpp unity utf8proc unicode-test libarchive zlib curl) ;;
    fuzz) jb_stage_tools=(utf8proc) ;;
    quality) jb_stage_tools=(pmd) ;;
    *) continue ;;
  esac
  for jb_tool in "${jb_stage_tools[@]}"; do
    [[ " ${jb_tools_needed[*]-} " == *" ${jb_tool} "* ]] || jb_tools_needed+=("$jb_tool")
  done
done
if ((JB_PREPARE)); then
  if ((${#jb_tools_needed[@]})); then
    "${JB_ROOT}/scripts/ensure_tools.sh" --tools-root "$JB_TOOLS" -j "$JB_JOBS" "${jb_tools_needed[@]}"
  fi
  if [[ " ${JB_STAGES[*]} " == *' comparison '* ]]; then
    "${JB_ROOT}/scripts/prepare_comparison.sh"
  fi
  exit 0
fi
if ((${#jb_tools_needed[@]})); then
  "${JB_ROOT}/scripts/ensure_tools.sh" --check --tools-root "$JB_TOOLS" -j "$JB_JOBS" "${jb_tools_needed[@]}"
fi
# shellcheck source=/dev/null
source "${JB_ROOT}/third_party/pmd_version.conf"
# shellcheck source=/dev/null
source "${JB_ROOT}/third_party/riscv_toolchain_version.conf"
# shellcheck source=/dev/null
source "${JB_ROOT}/third_party/cmake_minimum_version.conf"
# shellcheck source=scripts/freestanding.sh
source "${JB_ROOT}/scripts/freestanding.sh"
JB_UNITY="${JB_TOOLS}/Unity"

cmake -P "${JB_ROOT}/cmake/dependencies.cmake"

configure_tree() {
  local jb_dir="$1"; shift
  cmake -S "$JB_ROOT" -B "$jb_dir" -G Ninja \
    "-DJHBASE_HAL_ROOT=${JB_HAL}" "-DJHBASE_UNITY_ROOT=${JB_UNITY}" -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_TESTING=ON -DJHBASE_LTO=OFF -DJHBASE_SANITIZERS=OFF -DJHBASE_UNICODE=OFF -DJHBASE_HOST=ON \
    -DJHBASE_ARCHIVE=ON -DJHBASE_DOWNLOAD=ON -DJHBASE_SEND=ON -DJHBASE_INSTALLER=ON \
    -DJHBASE_FUZZ=OFF -DJHBASE_COMPARE=OFF \
    -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
    -DCMAKE_C_FLAGS= -DCMAKE_CXX_FLAGS= "$@"
}

configure() {
  configure_tree "$@"
  cmake --build "$1" -j "$JB_JOBS"
}

host() {
  configure "${JB_GATE}/host" -DJHBASE_LTO=ON
  ctest --test-dir "${JB_GATE}/host" --output-on-failure \
    --output-junit "${JB_GATE}/host/ctest.xml"
  configure "${JB_GATE}/unicode" -DJHBASE_LTO=ON -DJHBASE_UNICODE=ON
  ctest --test-dir "${JB_GATE}/unicode" --output-on-failure \
    --output-junit "${JB_GATE}/unicode/ctest.xml"
  # JHBASE_DOWNLOAD without JHBASE_SEND builds another libcurl.
  configure_tree "${JB_GATE}/download" -DJHBASE_SEND=OFF
  cmake --build "${JB_GATE}/download" -j "$JB_JOBS" --target test_download
  ctest --test-dir "${JB_GATE}/download" --output-on-failure -R '^download$' \
    --output-junit "${JB_GATE}/download/ctest.xml"
}

sanitizers() {
  configure "${JB_GATE}/sanitizers" -DJHBASE_SANITIZERS=ON -DJHBASE_UNICODE=ON \
    -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
    UBSAN_OPTIONS=halt_on_error=1:print_stacktrace=1 \
    ctest --test-dir "${JB_GATE}/sanitizers" --output-on-failure \
      --output-junit "${JB_GATE}/sanitizers/ctest.xml"
}

memcheck_host() (
  local jb_logs jb_pid jb_parent_log jb_log jb_rc=0
  jb_logs="$(mktemp -d "${JB_GATE}/memcheck/valgrind-XXXXXXXX")" || return 1
  trap 'rm -rf -- "$jb_logs"' EXIT
  (
    printf '%s\n' "$BASHPID" > "${jb_logs}/parent.pid" || exit 1
    exec valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
      --errors-for-leak-kinds=all --error-markers=JHBASE_MEMCHECK_BEGIN,JHBASE_MEMCHECK_END \
      --log-file="${jb_logs}/%p.log" "$@"
  ) || jb_rc=$?
  read -r jb_pid < "${jb_logs}/parent.pid" || return 1
  jb_parent_log="${jb_logs}/${jb_pid}.log"
  cat "$jb_parent_log" >&2 || jb_rc=1

  # A successful exec can leave only a banner in the forked child's log.
  # A child reporting a launch error exits with the inherited heap still
  # reachable. Keep every other memory error, even in an unfinished report.
  for jb_log in "${jb_logs}"/*.log; do
    [[ "$jb_log" == "$jb_parent_log" || ! -s "$jb_log" ]] && continue
    if ! awk '
      /^==[0-9]+== JHBASE_MEMCHECK_BEGIN$/ { marked++ }
      /^==[0-9]+== [0-9,]+ bytes in [0-9,]+ blocks are still reachable in loss record / { reachable++ }
      /^==[0-9]+== ERROR SUMMARY: [0-9,]+ errors from / {
        gsub(/,/, "", $4)
        errors = $4 + 0
        summaries++
      }
      END { exit !(summaries == 1 ? errors == reachable : summaries == 0 && marked == 0) }
    ' "$jb_log"; then
      cat "$jb_log" >&2
      jb_rc=99
    fi
  done
  return "$jb_rc"
)

memcheck() {
  configure "${JB_GATE}/memcheck" -DJHBASE_LTO=ON -DJHBASE_UNICODE=ON
  for jb_test in test_utf8 test_json test_numbers test_writer test_containers test_map test_endian \
      test_sha256 test_http_server test_http_files test_websocket test_websocket_api test_cxx \
      test_float_format test_allocation test_serial test_thread test_socket test_http_loopback \
      test_literal_probe_c test_literal_probe_cpp example_json_numbers_c \
      example_json_numbers_cpp example_json_writer_c example_json_writer_cpp \
      example_containers_c example_containers_cpp \
      test_api_en_c test_api_en_cpp test_api_pl_c test_api_pl_cpp; do
    valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
      --errors-for-leak-kinds=all "${JB_GATE}/memcheck/${jb_test}"
  done
  memcheck_host "${JB_GATE}/memcheck/test_host_memcheck" "${JB_GATE}/memcheck/host-files"
  valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
    --errors-for-leak-kinds=all "${JB_GATE}/memcheck/test_filesystem" "${JB_GATE}/memcheck/filesystem-files"
  valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
    --errors-for-leak-kinds=all "${JB_GATE}/memcheck/test_archive" "${JB_GATE}/memcheck/archive-files"
  for jb_test in test_installer test_installer_source; do
    valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
      --errors-for-leak-kinds=all "${JB_GATE}/memcheck/${jb_test}" "${JB_GATE}/memcheck"
  done
  # The openssl children are not traced; the test processes are.
  for jb_test in download send; do
    valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
      --errors-for-leak-kinds=all "${JB_GATE}/memcheck/test_${jb_test}" \
      "${JB_GATE}/memcheck/${jb_test}-files" "$(command -v openssl)"
  done
  valgrind --error-exitcode=99 --leak-check=full --show-leak-kinds=all \
    --errors-for-leak-kinds=all "${JB_GATE}/memcheck/test_literals" \
    "${JB_HAL}/tests/fixtures/device_tree/cases.json"
}

fuzz() {
  local jb_seeds
  configure "${JB_GATE}/fuzz" -DBUILD_TESTING=OFF -DJHBASE_FUZZ=ON -DJHBASE_UNICODE=ON -DJHBASE_HOST=OFF \
    -DJHBASE_ARCHIVE=OFF -DJHBASE_DOWNLOAD=OFF -DJHBASE_SEND=OFF -DJHBASE_INSTALLER=OFF \
    -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18
  for jb_fuzzer in json numbers writer http_server http_files websocket; do
    jb_seeds="${JB_ROOT}/tests/corpus"
    [[ "$jb_fuzzer" != http_* && "$jb_fuzzer" != websocket ]] || jb_seeds+="/${jb_fuzzer}"
    mkdir -p "${JB_GATE}/fuzz/${jb_fuzzer}/corpus" "${JB_GATE}/fuzz/${jb_fuzzer}/artifacts"
    find "$jb_seeds" -maxdepth 1 -type f -exec cp -t "${JB_GATE}/fuzz/${jb_fuzzer}/corpus/" {} +
    # The commit hook keeps the seeds in LF, while HTTP lines end with CRLF.
    [[ "$jb_fuzzer" != http_* && "$jb_fuzzer" != websocket ]] || sed -i 's/$/\r/' "${JB_GATE}/fuzz/${jb_fuzzer}/corpus/"*.http
    ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
      "${JB_GATE}/fuzz/fuzz_${jb_fuzzer}" "${JB_GATE}/fuzz/${jb_fuzzer}/corpus" \
        -runs=100000 -seed=8259 -max_len=4096 -timeout=3 \
        "-artifact_prefix=${JB_GATE}/fuzz/${jb_fuzzer}/artifacts/"
  done
}

freestanding_profile() {
  local jb_name="$1" jb_directory="${JB_GATE}/arm/$1${2:+-unicode}"
  jb_profile_compile "$jb_name" "$jb_directory" "${2:-}"
  "${JB_PROFILE_TOOL}-gcc" "${JB_PROFILE_COMMON[@]}" "${JB_PROFILE_FLAGS[@]}" \
    "${JB_PROFILE_WARNINGS[@]}" -c "${JB_ROOT}/tests/link_probe.c" \
    -o "${jb_directory}/link_probe.o"
  # Only libc and libgcc: no syscall stubs (libnosys), whose link warnings
  # fire before section GC drops Ryu's unused allocating API.
  "${JB_PROFILE_TOOL}-gcc" "${JB_PROFILE_FLAGS[@]}" -nostdlib \
    -Wl,--gc-sections,--fatal-warnings "-Wl,-T,${JB_ROOT}/tests/link_probe.ld" \
    "${jb_directory}/link_probe.o" "${JB_PROFILE_OBJECTS[@]}" -lc -lgcc \
    -o "${jb_directory}/link_probe.elf"
  "${JB_PROFILE_TOOL}-nm" -u "${JB_PROFILE_OWNED[@]}" > "${jb_directory}/undefined.txt"
  "${JB_PROFILE_TOOL}-nm" "${jb_directory}/link_probe.elf" > "${jb_directory}/linked-symbols.txt"
  # Ryu's unused allocating APIs are removed by section GC. Check both owned
  # object references and the complete linked probe, including upstream/libc.
  if rg -n '\b(malloc|calloc|realloc|free|alloca|_malloc_r|_calloc_r|_realloc_r|_free_r)\b' \
      "${jb_directory}/undefined.txt" "${jb_directory}/linked-symbols.txt"; then
    printf '%s\n' 'Portable code depends on dynamic allocation' >&2; return 1
  fi
  "${JB_PROFILE_TOOL}-size" "${JB_PROFILE_OBJECTS[@]}" > "${jb_directory}/object-sizes.txt"
  "${JB_PROFILE_TOOL}-size" "${jb_directory}/link_probe.elf" > "${jb_directory}/linked-probe-size.txt"
}

# The ABI probes of the host stage with the compilers and flags of a profile:
# some layout faults (pack(4) on a uint64_t member) exist only on 32 bits.
freestanding_abi() {
  local jb_flags
  jb_profile "$1"
  jb_flags="$(IFS=';'; printf '%s' "${JB_PROFILE_FLAGS[*]}")"
  cmake "-DJB_SOURCE=${JB_ROOT}" "-DJB_WORK=${JB_GATE}/arm/$1-abi" \
    "-DJB_CC=${JB_PROFILE_TOOL}-gcc" "-DJB_CXX=${JB_PROFILE_TOOL}-g++" -DJB_MSVC=OFF \
    "-DJB_FLAGS=${jb_flags}" -P "${JB_ROOT}/tests/check_abi.cmake"
}

freestanding() {
  for jb_name in "${JB_PROFILES[@]}"; do
    freestanding_profile "$jb_name"
    freestanding_profile "$jb_name" unicode
    freestanding_abi "$jb_name"
  done
}

comparison() {
  local jb_reference="${JHBASE_COMPARISON_ROOT:-${JB_ROOT}/.build/comparison}"
  configure "${JB_GATE}/comparison" -DBUILD_TESTING=OFF -DJHBASE_COMPARE=ON -DJHBASE_HOST=OFF \
    -DJHBASE_ARCHIVE=OFF -DJHBASE_DOWNLOAD=OFF -DJHBASE_SEND=OFF -DJHBASE_INSTALLER=OFF \
    -DJHBASE_SANITIZERS=ON -DCMAKE_C_COMPILER=clang-18 -DCMAKE_CXX_COMPILER=clang++-18 \
    "-DJHBASE_COREJSON_ROOT=${jb_reference}/coreJSON" "-DJHBASE_YYJSON_ROOT=${jb_reference}/yyjson"
  ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 UBSAN_OPTIONS=halt_on_error=1 \
    "${JB_GATE}/comparison/compare_parsers" | tee "${JB_GATE}/comparison/results.csv"
  JHBASE_COMPARISON_ROOT="$jb_reference" "${JB_ROOT}/scripts/compare_targets.sh"
}

clean() {
  # All writes stay inside this project, including objects of external Unity.
  # The oldest supported CMake configures, builds and runs the tests (their
  # cmake -P scripts included); every declared minimum must name its version.
  local jb_copy="${JB_GATE}/clean source" jb_cmake="${JB_TOOLS}/cmake-minimum/bin"
  local jb_minimum="${CMAKE_MINIMUM_VERSION%.*}" jb_declared
  jb_declared="$(git -C "$JB_ROOT" grep -h -o -E 'cmake_minimum_required\(VERSION [0-9.]+' -- \
    '*.cmake' '*CMakeLists.txt' | sed 's/.* //' | sort -u)"
  [[ "$jb_declared" == "$jb_minimum" ]] ||
    { printf 'cmake_minimum_required must declare %s, found: %s\n' "$jb_minimum" "$jb_declared" >&2; return 1; }
  cmake -E rm -rf "$jb_copy"
  mkdir -p "$jb_copy"
  # Every .build directory stays out, also the device builds in tests/device.
  tar -C "$JB_ROOT" --exclude=./.git --exclude=.build --exclude=./evidence \
    --exclude=./NOW.md -cf - . | tar -C "$jb_copy" -xf -
  "${jb_cmake}/cmake" -S "$jb_copy" -B "${jb_copy}/.build/host" -G Ninja \
    "-DJHBASE_HAL_ROOT=${JB_HAL}" "-DJHBASE_UNITY_ROOT=${JB_UNITY}" \
    -DCMAKE_BUILD_TYPE=Release -DJHBASE_LTO=ON -DJHBASE_UNICODE=ON -DJHBASE_HOST=ON \
    -DJHBASE_ARCHIVE=ON -DJHBASE_DOWNLOAD=ON -DJHBASE_SEND=ON -DJHBASE_INSTALLER=ON \
    -DCMAKE_C_COMPILER=gcc -DCMAKE_CXX_COMPILER=g++ \
    -DCMAKE_C_FLAGS= -DCMAKE_CXX_FLAGS=
  "${jb_cmake}/cmake" --build "${jb_copy}/.build/host" -j "$JB_JOBS"
  "${jb_cmake}/ctest" --test-dir "${jb_copy}/.build/host" --output-on-failure \
    --output-junit "${jb_copy}/.build/host/ctest.xml"
  # This records a second no-op build, preserving the first-run evidence.
  "${jb_cmake}/cmake" --build "${jb_copy}/.build/host" -j "$JB_JOBS"
}

analysis() {
  # Inline suppressions name one finding at its line with the reason beside it.
  "${JB_TOOLS}/cppcheck/bin/cppcheck" \
    --enable=warning,style,performance,portability --error-exitcode=1 --inline-suppr \
    --std=c11 --language=c \
    "-I${JB_ROOT}/include" "-I${JB_ROOT}/third_party/ryu" \
    "-I${JB_ROOT}/third_party/utf8proc" -DUTF8PROC_STATIC \
    "-I${JB_ROOT}/third_party/libarchive/libarchive" -DLIBARCHIVE_STATIC \
    "-I${JB_ROOT}/third_party/curl/include" -DCURL_STATICLIB \
    "${JB_ROOT}"/src/*.c "${JB_ROOT}"/src/host/*.c "${JB_ROOT}"/tools/*.c
  "${JB_TOOLS}/cppcheck/bin/cppcheck" \
    --enable=warning,style,performance,portability --error-exitcode=1 \
    --std=c++17 --language=c++ "-I${JB_ROOT}/include" "${JB_ROOT}"/src/host/*.cpp
}

# Cognitive complexity from clang-tidy over the compile database of a
# configured tree, cyclomatic complexity from the pinned Metrix++; both
# compared with tests/complexity_baseline.tsv.
complexity() {
  local jb_dir="${JB_GATE}/complexity" jb_pattern
  local jb_metrixpp="${JB_TOOLS}/metrixpp/metrix++.py"
  cmake -E rm -rf "$jb_dir"
  configure_tree "${jb_dir}/build" -DJHBASE_UNICODE=ON -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
  jb_pattern="$(printf '%s' "$JB_ROOT" | sed 's/[][\.*^$+?(){}|]/\\&/g')"
  run-clang-tidy -p "${jb_dir}/build" -quiet -j "$JB_JOBS" \
    "-header-filter=^${jb_pattern}/(include|src|tools)/" "^${jb_pattern}/(src|tools)/" \
    > "${jb_dir}/clang-tidy.log" 2>&1 ||
    { cat "${jb_dir}/clang-tidy.log" >&2; return 1; }
  # -B keeps the interpreter from writing bytecode into the sealed tool tree.
  cmake "-DJB_ROOT=${JB_ROOT}" "-DJB_OUTPUT=${jb_dir}/report" \
    "-DJB_METRIXPP=python3;-B;-E;-s;${jb_metrixpp}" \
    "-DJB_TIDY_LOGS=${jb_dir}/clang-tidy.log" \
    "-DJB_COMPILE_DATABASE=${jb_dir}/build/compile_commands.json" \
    -P "${JB_ROOT}/tests/check_complexity.cmake"
}

quality() {
  bash -n "${JB_ROOT}/runalltests.sh"
  for jb_script in "${JB_ROOT}"/scripts/*.sh "${JB_ROOT}"/tests/*.sh; do bash -n "$jb_script"; done
  for jb_hook in "${JB_ROOT}"/.githooks/*; do sh -n "$jb_hook"; done
  # The JaszczurHAL commit rules, exercised in a scratch repository.
  "${JB_ROOT}/tests/check_hooks.sh"
  clang-format --dry-run --Werror "${JB_ROOT}"/include/jb/*.h \
    "${JB_ROOT}"/src/*.[ch] "${JB_ROOT}"/tests/*.c "${JB_ROOT}"/tests/*.h \
    "${JB_ROOT}"/tests/*.cpp "${JB_ROOT}"/src/host/*.[ch] "${JB_ROOT}"/src/host/*.cpp \
    "${JB_ROOT}"/examples/*.c "${JB_ROOT}"/tools/*.[ch]
  cmake "-DJB_SOURCE=${JB_ROOT}" -P "${JB_ROOT}/tests/check_source.cmake"
  if git -C "$JB_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git -C "$JB_ROOT" diff --check
  fi
  local jb_pmd="${JB_TOOLS}/pmd/pmd-bin-${PMD_VERSION}/bin/pmd"
  # A flat list keeps device-test sources out of the default checks.
  printf '%s\n' "${JB_ROOT}"/tests/*.[ch] "${JB_ROOT}"/tests/*.cpp \
    "${JB_ROOT}"/examples/*.c > "${JB_GATE}/test-sources.txt"
  "$jb_pmd" cpd --minimum-tokens 100 --language cpp --dir "${JB_ROOT}/src" \
    --dir "${JB_ROOT}/include" --dir "${JB_ROOT}/tools" \
    --format text --report-file "${JB_GATE}/production-cpd.txt"
  "$jb_pmd" cpd --minimum-tokens 100 --language cpp --file-list "${JB_GATE}/test-sources.txt" \
    --format text --report-file "${JB_GATE}/tests-cpd.txt"
}

for jb_name in "${JB_STAGES[@]}"; do
  printf 'Stage: %s\n' "$jb_name"
  "$jb_name"
done
printf '%s\n' 'PASS: all requested jhbase prototype stages'

#!/usr/bin/env bash
# Build the native tools installer or its offline verifier in this checkout.
set -euo pipefail

jb_root="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd -P)"
jb_tools="${JHBASE_TOOLS_ROOT:-${jb_root}/.build/tools}"
jb_mode=install
jb_cmake=cmake
jb_git=git
jb_jobs=
jb_arguments=()
while (($#)); do
  case "$1" in
    --check) jb_mode=check; jb_arguments+=("$1") ;;
    --help) exec "$jb_cmake" -DJB_BOOTSTRAP_MODE=help -P "$jb_root/scripts/bootstrap_tools.cmake" ;;
    --tools-root|--cmake|--git|-j)
      if (($# < 2)) || [[ -z "$2" ]]; then
        printf '%s needs a value\n' "$1" >&2
        exit 2
      fi
      case "$1" in
        --tools-root) jb_tools="$2" ;;
        --cmake) jb_cmake="$2" ;;
        --git) jb_git="$2" ;;
        -j) jb_jobs="$2" ;;
      esac
      shift ;;
    -j?*) jb_jobs="${1#-j}" ;;
    *) jb_arguments+=("$1") ;;
  esac
  shift
done
if [[ -n "$jb_jobs" && ! "$jb_jobs" =~ ^[1-9][0-9]*$ ]]; then
  printf '%s\n' 'Invalid job count' >&2
  exit 2
fi

program_path() {
  local path
  if ! path="$(type -P -- "$1")"; then
    printf 'Executable not found: %s\n' "$1" >&2
    return 1
  fi
  [[ "$path" == /* ]] || path="$PWD/$path"
  if [[ "$OSTYPE" == msys* && -f "$path.exe" ]]; then
    path="$path.exe"
  fi
  printf '%s\n' "$path"
}
jb_cmake="$(program_path "$jb_cmake")"
jb_git="$(program_path "$jb_git")"
jb_arguments+=(--source-root "$jb_root" --tools-root "$jb_tools" --cmake "$jb_cmake" --git "$jb_git")
if [[ -n "$jb_jobs" ]]; then
  jb_arguments+=(-j "$jb_jobs")
fi

jb_bootstrap="$jb_root/scripts/bootstrap_tools.cmake"
jb_native="$("$jb_cmake" "-DJB_BOOTSTRAP_MODE=$jb_mode" \
  "-DJB_BOOTSTRAP_JOBS=$jb_jobs" "-Djb_git=$jb_git" -P "$jb_bootstrap")"
jb_native="${jb_native%$'\r'}"
if [[ "$jb_mode" == check ]]; then
  exec -- "$jb_root/$jb_native" "${jb_arguments[@]}"
fi
"$jb_root/$jb_native" "${jb_arguments[@]}"
"$jb_cmake" -DJB_BOOTSTRAP_MODE=hooks "-Djb_git=$jb_git" -P "$jb_bootstrap"

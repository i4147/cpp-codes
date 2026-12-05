#!/usr/bin/env bash
set -euo pipefail

usage() {
  cat <<'EOF'
Usage: ./builder.sh [options] source.cpp [-- app-arguments...]

Options:
  -f                 Overwrite an existing CMakeLists.txt without asking
  --install PREFIX   Install the built executable under PREFIX
  -h, --help         Show this help

Example:
  ./builder.sh extinfo.cpp -- --help
  ./builder.sh -f --install "$PREFIX" extinfo.cpp
EOF
}

force=0
install_prefix=""
source_file=""
app_args=()

while (($#)); do
  case "$1" in
    -f)
      force=1
      shift
      ;;
    --install)
      (($# >= 2)) || { echo "Missing PREFIX after --install" >&2; exit 2; }
      install_prefix=$2
      shift 2
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    --)
      shift
      app_args=("$@")
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      usage >&2
      exit 2
      ;;
    *)
      [[ -z "$source_file" ]] || {
        echo "Specify only one source file; use -- before app arguments." >&2
        exit 2
      }
      source_file=$1
      shift
      ;;
  esac
done

if [[ -z "$source_file" ]]; then
  read -r -p "Source file name (e.g. extinfo.cpp): " source_file
fi

if [[ "$source_file" == */* ]]; then
  echo "Run this script from the directory containing the source file." >&2
  exit 1
fi
if [[ ! -f "$source_file" ]]; then
  echo "Source file not found: $source_file" >&2
  exit 1
fi
case "$source_file" in
  *.cpp|*.cc|*.cxx) ;;
  *)
    echo "Expected a .cpp, .cc, or .cxx file." >&2
    exit 1
    ;;
esac
if [[ ! "$source_file" =~ ^[A-Za-z0-9_.+-]+$ ]]; then
  echo "Use a source filename containing only letters, numbers, ., _, +, or -." >&2
  exit 1
fi

app_name="${source_file%.*}"
app_name="${app_name//[^A-Za-z0-9_-]/_}"

if [[ -e CMakeLists.txt && $force -eq 0 ]]; then
  read -r -p "CMakeLists.txt exists. Overwrite? [y/N] " answer
  [[ "$answer" =~ ^[Yy]$ ]] || { echo "Aborted."; exit 1; }
fi

cat > CMakeLists.txt <<'CMAKE'
cmake_minimum_required(VERSION 3.16)

set(APP_NAME   "__APP_NAME__")
set(APP_SOURCE "__APP_SOURCE__")

project(${APP_NAME} VERSION 1.0.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

add_executable(${APP_NAME} ${APP_SOURCE})
target_compile_options(${APP_NAME} PRIVATE -Wall -Wextra -Wpedantic)

include(CheckIPOSupported)
check_ipo_supported(RESULT ipo_supported OUTPUT ipo_msg)
if(ipo_supported)
  set_property(TARGET ${APP_NAME} PROPERTY INTERPROCEDURAL_OPTIMIZATION TRUE)
endif()

install(TARGETS ${APP_NAME} RUNTIME DESTINATION bin)
CMAKE

# Replace the two template values without relying on a separate template file.
APP_NAME="$app_name" APP_SOURCE="$source_file" python3 - <<'PY'
import os
from pathlib import Path

path = Path("CMakeLists.txt")
text = path.read_text()
text = text.replace("__APP_NAME__", os.environ["APP_NAME"])
text = text.replace("__APP_SOURCE__", os.environ["APP_SOURCE"])
path.write_text(text)
PY

echo "Wrote CMakeLists.txt (target: $app_name, source: $source_file)"
cmake -S . -B build
cmake --build build -j

"./build/$app_name" "${app_args[@]}"

if [[ -n "$install_prefix" ]]; then
  cmake --install build --prefix "$install_prefix"
fi

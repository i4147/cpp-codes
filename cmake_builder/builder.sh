#!/usr/bin/env bash
# gen_cmake.sh - write a CMakeLists.txt for a single C++ source file.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
TEMPLATE="$SCRIPT_DIR/CMakeLists.template.txt"
OUT="CMakeLists.txt"

usage() {
  cat <<'EOF'
Usage: ./gen_cmake.sh [source.cpp] [-f]

  source.cpp   C++ file to build (prompted if omitted). Run from the
               directory that contains the file.
  -f           Overwrite an existing CMakeLists.txt without asking
  -h, --help   Show this help
EOF
}

FORCE=0
FNAME=""
for arg in "$@"; do
  case "$arg" in
    -f) FORCE=1 ;;
    -h|--help) usage; exit 0 ;;
    -*) echo "gen_cmake.sh: unknown option: $arg" >&2; usage >&2; exit 2 ;;
    *) FNAME="$arg" ;;
  esac
done

if [[ -z "$FNAME" ]]; then
  read -r -p "Source file name (e.g. extinfo.cpp): " FNAME
fi

[[ "$FNAME" != */* ]] || { echo "gen_cmake.sh: run this from the directory containing $FNAME" >&2; exit 1; }
[[ -f "$FNAME" ]] || { echo "gen_cmake.sh: file not found: $FNAME" >&2; exit 1; }
case "$FNAME" in
  *.cpp|*.cc|*.cxx) ;;
  *) echo "gen_cmake.sh: expected a .cpp, .cc, or .cxx file" >&2; exit 1 ;;
esac
[[ -f "$TEMPLATE" ]] || { echo "gen_cmake.sh: missing template: $TEMPLATE" >&2; exit 1; }

# Target name = file name without extension, with unsafe characters replaced.
APP_NAME="${FNAME%.*}"
APP_NAME="${APP_NAME//[^A-Za-z0-9_-]/_}"

if [[ -e "$OUT" && $FORCE -eq 0 ]]; then
  read -r -p "$OUT exists. Overwrite? [y/N] " ans
  [[ "$ans" =~ ^[Yy]$ ]] || { echo "Aborted."; exit 1; }
fi

sed -e "s|__APP_NAME__|$APP_NAME|g" -e "s|__APP_SOURCE__|$FNAME|g" "$TEMPLATE" > "$OUT"
echo "Wrote $OUT (target: $APP_NAME, source: $FNAME)"

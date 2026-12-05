#!/usr/bin/env bash
# build.sh - compile extinfo.cpp into an optimized ./extinfo executable (Termux).
set -euo pipefail

cd "$(dirname "$0")"

SRC="extinfo.cpp"
OUT="extinfo"
INSTALL_DIR="${PREFIX:-/data/data/com.termux/files/usr}/bin"

usage() {
  cat <<'EOF'
Usage: ./build.sh [options]

Options:
  (none)       Build the optimized release binary ./extinfo
  --debug      Build with -O0 -g for debugging
  --install    Copy the binary to $PREFIX/bin so "extinfo" works anywhere
  --clean      Remove the built binary
  -h, --help   Show this help

Environment:
  CXX          Override the compiler (default: clang++, then g++)
EOF
}

MODE="release"
INSTALL=0
CLEAN=0

for arg in "$@"; do
  case "$arg" in
    --debug)    MODE="debug" ;;
    --install)  INSTALL=1 ;;
    --clean)    CLEAN=1 ;;
    -h|--help)  usage; exit 0 ;;
    *)          echo "build.sh: unknown option: $arg" >&2; usage >&2; exit 2 ;;
  esac
done

if [[ $CLEAN -eq 1 ]]; then
  rm -f "$OUT"
  echo "Removed ./$OUT"
  exit 0
fi

[[ -f "$SRC" ]] || { echo "build.sh: $SRC not found" >&2; exit 1; }

if [[ -z "${CXX:-}" ]]; then
  if command -v clang++ >/dev/null 2>&1; then
    CXX="clang++"
  elif command -v g++ >/dev/null 2>&1; then
    CXX="g++"
  else
    echo "build.sh: no C++ compiler found. Install one with: pkg install clang" >&2
    exit 1
  fi
fi

FLAGS=(-std=c++17 -Wall -Wextra -Wpedantic -pipe)


if [[ "$MODE" == "release" ]]; then
  FLAGS+=(-O3 -DNDEBUG -flto)
else
  FLAGS+=(-O0 -g)
fi

echo "Compiling $SRC with $CXX ($MODE)..."
"$CXX" "${FLAGS[@]}" "$SRC" -o "$OUT"

if [[ "$MODE" == "release" ]]; then
  strip "$OUT" 2>/dev/null || true
fi
chmod +x "$OUT"

echo "Built ./$OUT ($(wc -c < "$OUT") bytes)"

if [[ $INSTALL -eq 1 ]]; then
  mkdir -p "$INSTALL_DIR"
  cp "$OUT" "$INSTALL_DIR/$OUT"
  chmod 755 "$INSTALL_DIR/$OUT"
  echo "Installed to $INSTALL_DIR/$OUT"
fi

#!/usr/bin/env bash
# One command for Linux and macOS:
#   1. finds out which OS this is
#   2. builds autoswap with clang (first time, or after the code changed)
#   3. checks this machine (OS, CPU, RAM, swap disk, permissions)
#   4. starts autoswap with the right permissions
#
# Usage:
#   ./run.sh                               daily profile
#   ./run.sh gaming                        or: coding, llm
#   ./run.sh coding --dry-run --protect "Antigravity*"
#
# On Windows use run.cmd instead.

cd "$(dirname "$0")" || exit 1

PROFILE="daily"
if [ $# -gt 0 ] && [ "${1#-}" = "$1" ]; then
  PROFILE="$1"
  shift
fi

OS="$(uname -s)"
case "$OS" in
  Linux)  PLATFORM_SRC="src/platform/linux.cpp" ;;
  Darwin) PLATFORM_SRC="src/platform/macos.cpp" ;;
  *)
    echo "This script is for Linux and macOS. On Windows run: run.cmd"
    exit 1
    ;;
esac

if ! command -v clang++ >/dev/null 2>&1; then
  echo "clang++ was not found. Install it, then run this again:"
  if [ "$OS" = "Darwin" ]; then
    echo "  xcode-select --install"
  elif command -v apt-get >/dev/null 2>&1; then
    echo "  sudo apt install clang"
  elif command -v dnf >/dev/null 2>&1; then
    echo "  sudo dnf install clang"
  elif command -v pacman >/dev/null 2>&1; then
    echo "  sudo pacman -S clang"
  elif command -v zypper >/dev/null 2>&1; then
    echo "  sudo zypper install clang"
  else
    echo "  install the 'clang' package with your package manager"
  fi
  exit 1
fi

BIN="build/autoswap"
if [ ! -x "$BIN" ] || [ -n "$(find src include -newer "$BIN" -print 2>/dev/null | head -n 1)" ]; then
  echo "Building autoswap with $(clang++ --version | head -n 1) ..."
  mkdir -p build
  if ! clang++ -std=c++17 -O2 -Iinclude \
      src/main.cpp src/config.cpp src/policy.cpp src/engine.cpp src/sysinfo.cpp \
      "$PLATFORM_SRC" -o "$BIN"; then
    echo "Build failed."
    exit 1
  fi
  echo
fi

"$BIN" check --profile "$PROFILE"
CHECK=$?
case $CHECK in
  0 | 3) ;;  # ready, or monitor only
  1)
    echo
    echo "Fix the [FAIL] items above, then run ./run.sh again."
    exit 1
    ;;
  *) exit "$CHECK" ;;  # bad profile name or other usage error
esac

echo
echo "Starting autoswap with the '$PROFILE' profile. Press Ctrl+C to stop."
echo

# Linux needs root or CAP_SYS_NICE to trim other apps.
if [ "$OS" = "Linux" ] && [ "$CHECK" -eq 0 ] && [ "$(id -u)" -ne 0 ]; then
  if ! (command -v getcap >/dev/null 2>&1 && getcap "$BIN" | grep -q cap_sys_nice); then
    exec sudo "$BIN" run --profile "$PROFILE" "$@"
  fi
fi
exec "$BIN" run --profile "$PROFILE" "$@"

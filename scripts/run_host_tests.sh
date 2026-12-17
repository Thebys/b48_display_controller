#!/bin/sh
# Builds and runs the host unit tests (no ESPHome or ESP-IDF needed, only a C++20 compiler).
set -e
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
COMPONENT="$ROOT/components/b48_display_controller"
OUT="$(mktemp -d)"
trap 'rm -rf "$OUT"' EXIT
${CXX:-c++} -std=c++20 -Wall -Wextra -Werror -I"$COMPONENT" -o "$OUT/test_encoder" \
  "$ROOT/tests/host/test_encoder.cpp" "$COMPONENT/character_mappings.cpp"
"$OUT/test_encoder"

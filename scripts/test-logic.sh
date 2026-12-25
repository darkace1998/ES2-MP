#!/usr/bin/env bash
# Build and run the tests that need no game (mod/test/*_test.cpp) with the machine's own C++ compiler.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="$(mktemp -d)"; trap 'rm -rf "$OUT"' EXIT
for t in "$ROOT"/mod/test/*_test.cpp; do
  "${CXX:-c++}" -std=c++20 -O1 -Wall -o "$OUT/t" "$t"
  "$OUT/t"
done

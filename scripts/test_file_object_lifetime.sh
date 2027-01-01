#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT

cc -std=c11 -pthread -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/object.c" "$ROOT/kernel/file_object.c" \
    "$ROOT/tests/file_object_lifetime_test.c" -o "$BUILD/file_object_lifetime_test"
"$BUILD/file_object_lifetime_test"

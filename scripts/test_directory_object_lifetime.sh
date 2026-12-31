#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$(mktemp -d)"
trap 'rm -rf "$BUILD"' EXIT

cc -std=c11 -pthread -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/object.c" "$ROOT/kernel/directory_object.c" \
    "$ROOT/tests/directory_object_lifetime_test.c" -o "$BUILD/directory_object_lifetime_test"
"$BUILD/directory_object_lifetime_test"

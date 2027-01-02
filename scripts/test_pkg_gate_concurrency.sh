#!/usr/bin/env bash
# Host contention test for the exact admission primitive used by kernel/package_manager.c.
set -euo pipefail
cd "$(dirname "$0")/.."
out=build/pkg-gate-test
mkdir -p "$out"
"${CC:-gcc}" -std=c11 -O2 -Wall -Wextra -Werror -pedantic -pthread \
    -Ikernel/include tests/pkg_service_gate_concurrency_test.c \
    -o "$out/pkg_service_gate_concurrency_test"
"$out/pkg_service_gate_concurrency_test"

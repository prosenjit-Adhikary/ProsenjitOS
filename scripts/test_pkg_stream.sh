#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
mkdir -p build
gcc -std=c11 -Wall -Wextra -Werror -pedantic -ffunction-sections -fdata-sections \
  -Iuser/pkg -Ikernel/include user/pkg/pkg_stream.c kernel/security_file.c \
  tests/pkg_stream_test.c -Wl,--gc-sections -o build/pkg_stream_test
build/pkg_stream_test

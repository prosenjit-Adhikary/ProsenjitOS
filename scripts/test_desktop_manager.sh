#!/usr/bin/env bash
set -Eeuo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CC_BIN="${CC:-cc}"
TMP_DIR="$(mktemp -d)"
trap 'rm -rf "$TMP_DIR"' EXIT

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/tests/desktop_manager_test.c" \
  -o "$TMP_DIR/desktop_manager_test"

"$TMP_DIR/desktop_manager_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/user/desktop/dml_runtime.c" \
  "$ROOT/user/desktop/dml_session_group.c" \
  "$ROOT/user/desktop/dml_service.c" \
  "$ROOT/tests/desktop_runtime_test.c" \
  -pthread \
  -o "$TMP_DIR/desktop_runtime_test"

"$TMP_DIR/desktop_runtime_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/desktop_manager.c" \
  "$ROOT/user/desktop/dml_runtime.c" \
  "$ROOT/user/desktop/dml_native_backend.c" \
  "$ROOT/tests/desktop_native_backend_test.c" \
  -o "$TMP_DIR/desktop_native_backend_test"

"$TMP_DIR/desktop_native_backend_test"

"$CC_BIN" \
  -std=c11 -Wall -Wextra -Werror -pedantic -O2 \
  -I"$ROOT/user/desktop" \
  "$ROOT/user/desktop/dml_session_control.c" \
  "$ROOT/tests/dml_session_control_test.c" \
  -o "$TMP_DIR/dml_session_control_test"

"$TMP_DIR/dml_session_control_test"


# Compile the native DML implementation with the kernel's CPL3 code-generation
# constraints as well as the host test flags above. This is a compile-time ABI
# gate only; it does not claim that the resulting objects have been launched
# by the kernel or that the DML backend has passed a QEMU lifecycle test.
FREESTANDING_CFLAGS=(
  -std=c11 -Wall -Wextra -Werror -pedantic -O2
  -m64 -march=x86-64 -mtune=generic
  -ffreestanding -fno-builtin -fno-pie -fno-stack-protector
  -Wframe-larger-than=2048
  -mno-red-zone -mno-sse -mno-mmx
  -I"$ROOT/user/desktop" -I"$ROOT/include"
)
mkdir -p "$TMP_DIR/freestanding"
for source in \
  desktop_manager.c \
  dml_runtime.c \
  dml_session_group.c \
  dml_service.c \
  dml_native_backend.c \
  dml_session_control.c
do
  "$CC_BIN" "${FREESTANDING_CFLAGS[@]}" -c \
    "$ROOT/user/desktop/$source" \
    -o "$TMP_DIR/freestanding/${source%.c}.o"
done

# Resolve cross-translation-unit references without introducing a userspace
# runtime or pretending this is a final executable link. A relocatable link
# catches duplicate definitions and incompatible object formats while leaving
# platform syscall/runtime symbols for the eventual native userspace link.
LD_BIN="${LD:-ld}"
"$LD_BIN" -m elf_x86_64 -r \
  "$TMP_DIR/freestanding/desktop_manager.o" \
  "$TMP_DIR/freestanding/dml_runtime.o" \
  "$TMP_DIR/freestanding/dml_session_group.o" \
  "$TMP_DIR/freestanding/dml_service.o" \
  "$TMP_DIR/freestanding/dml_native_backend.o" \
  "$TMP_DIR/freestanding/dml_session_control.o" \
  -o "$TMP_DIR/freestanding/dml-session-runtime.o"

# Build and structurally validate a static ET_EXEC containing the DML runtime.
# This is an artifact/loader-contract test, not a boot-time CPL3 launch.
bash -n "$ROOT/scripts/test_dml_user_elf.sh"
bash "$ROOT/scripts/test_dml_user_elf.sh"

# Catalog consistency remains part of the same desktop-only CI entry point.
bash -n "$ROOT/scripts/test_desktop_catalog.sh"
bash "$ROOT/scripts/test_desktop_catalog.sh"

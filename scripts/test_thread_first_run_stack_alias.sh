#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
CC="${CC:-cc}"

"$CC" -std=c11 -O2 -Wall -Wextra -Werror \
  -I"$ROOT/kernel/include" \
  "$ROOT/tests/thread_first_run_stack_alias_test.c" \
  -o "$TMP/thread-first-run-stack-alias-test"
"$TMP/thread-first-run-stack-alias-test"

THREAD_C="$ROOT/kernel/thread.c"
THREAD_H="$ROOT/kernel/include/thread.h"
CONTEXT_ASM="$ROOT/kernel/context_switch.asm"

grep -Fq '*(--stack) = (uint64_t)(uintptr_t)thread_start_trampoline;' "$THREAD_C"
grep -Fq 'const size_t kernel_frame_size = sizeof(struct pros_interrupt_frame);' "$THREAD_C"
grep -Fq 'PROS_THREAD_COOPERATIVE_STARTUP_WORDS * sizeof(uint64_t)' "$THREAD_C"
grep -Fq 'kernel_stack_top - kernel_frame_size - cooperative_frame_size' "$THREAD_C"
grep -Fq '#define PROS_THREAD_COOPERATIVE_STARTUP_WORDS 7u' "$THREAD_H"
grep -Fq '_Static_assert(sizeof(struct pros_interrupt_frame) == 160,' "$THREAD_H"
grep -Fq 'pop r15' "$CONTEXT_ASM"
grep -Fq 'pop r14' "$CONTEXT_ASM"
grep -Fq 'pop r13' "$CONTEXT_ASM"
grep -Fq 'pop r12' "$CONTEXT_ASM"
grep -Fq 'pop rbp' "$CONTEXT_ASM"
grep -Fq 'pop rbx' "$CONTEXT_ASM"
grep -Fq 'thread_start_trampoline:' "$CONTEXT_ASM"

echo "ProsenjitOS: first-run cooperative/IRET stack alias source contract verified"

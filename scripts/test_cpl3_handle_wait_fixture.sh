#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/boot/entry.asm"
SYSCALL="$ROOT/kernel/syscall.c"

# The real CPL3 fixture must exercise the guest ABI, not a synthetic CPL0 frame.
grep -Fq 'PROSENJIT_SYS_EVENT_CREATE' "$ASM"
grep -Fq 'PROSENJIT_SYS_HANDLE_WAIT' "$ASM"
grep -Fq 'PROSENJIT_SYS_EVENT_RESET' "$ASM"
grep -Fq 'PROSENJIT_SYS_EVENT_SET' "$ASM"
grep -Fq 'PROSENJIT_SYS_WIN_HANDLE_CLOSE' "$ASM"
grep -Fq 'SYNCHRONIZE | EVENT_MODIFY_STATE' "$ASM"
grep -Fq 'mov rdx, 0x60' "$ASM"
grep -Fq 'cmp rax, 258' "$ASM"
grep -Fq 'PROSENJIT_SYSCALL_EFAULT' "$ASM"
grep -Fq 'syscall_windows_handle_wait(' "$SYSCALL"
grep -Fq 'address_space_validate_user_range' "$SYSCALL"
grep -Fq 'copy_from_user(&process->address_space, handles, user_handles' "$SYSCALL"

# Explicitly prevent this fixture from being mistaken for a blocking-wake test.
grep -Fq 'already signaled, must not block' "$ASM"
echo "CPL3 HANDLE wait ABI fixture source guards passed (nonblocking paths only)"

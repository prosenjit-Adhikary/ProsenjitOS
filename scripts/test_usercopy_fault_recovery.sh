#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/kernel/usercopy.asm"
USERCOPY_C="$ROOT/kernel/usercopy.c"
KERNEL_C="$ROOT/kernel/kernel.c"
for file in "$ASM" "$USERCOPY_C" "$ROOT/kernel/include/usercopy.h" "$KERNEL_C"; do
    [[ -f "$file" ]] || { echo "missing user-copy source: $file" >&2; exit 1; }
done
grep -Fq 'rip == usercopy_fault_user_rip_state' "$USERCOPY_C"
grep -Fq 'cr2 == usercopy_fault_user_address_state' "$USERCOPY_C"
grep -Fq 'usercopy_fault_active_state == 1u' "$USERCOPY_C"
grep -Fq 'usercopy_fault_rip_state != 0u' "$USERCOPY_C"
grep -Fq 'usercopy_fault_rip_state = 0u' "$KERNEL_C"
grep -Fq 'usercopy_fault_active_state = 2u' "$KERNEL_C"
grep -Fq 'failure does not roll back bytes already moved' "$ROOT/kernel/include/usercopy.h"
grep -Fq 'address_space_validate_user_range(space, user_destination, size, 1)' "$USERCOPY_C"
grep -Fq 'copy_to_user_asm((void *)(uintptr_t)user_destination' "$USERCOPY_C"
grep -Fq 'copy_to_user_asm((void *)(uintptr_t)invalid_user_address, &source, 1u)' "$KERNEL_C"
grep -Fq 'usercopy_fault_frame_test_gpr_snapshot[15]' "$KERNEL_C"
grep -Fq 'usercopy_fault_saved_gprs_preserved(raw)' "$KERNEL_C"
grep -Fq 'const uint64_t *saved_gprs = frame - 15' "$KERNEL_C"
grep -Fq 'usercopy_fault_frame_test_cr2 != invalid_user_address' "$KERNEL_C"
grep -Fq 'partial_va + PROSENJIT_PAGE_SIZE - 2u' "$KERNEL_C"
grep -Fq 'usercopy_fault_frame_test_cr2 != partial_va + PROSENJIT_PAGE_SIZE' "$KERNEL_C"
grep -Fq 'copy_from_user_asm(&destination' "$KERNEL_C"
grep -Fq 'usercopy_fault_user_rip_state != 0u' "$KERNEL_C"
grep -Fq 'usercopy_fault_user_address_state != 0u' "$KERNEL_C"
grep -Fq 'copy_from_user and copy_to_user fault-recovery regressions passed' "$KERNEL_C"
to_body="$(sed -n '/^copy_to_user_asm:/,/^section .note/p' "$ASM")"
[[ -n "$to_body" ]] || { echo "copy_to_user_asm body not found" >&2; exit 1; }
for invariant in \
    'mov qword [rel usercopy_fault_active_state], 1' \
    'lea rax, [rel .to_fault]' \
    'lea rax, [rel .to_user_store]' \
    'mov [rel usercopy_fault_user_rip_state], rax' \
    'mov [rel usercopy_fault_user_address_state], rdi' \
    '.to_user_store:'; do
    grep -Fq "$invariant" <<<"$to_body" || {
        echo "copy_to_user fault provenance invariant missing: $invariant" >&2
        exit 1
    }
done
awk '
    /^\.to_loop:/ { success = 1 }
    /^\.to_success:/ { success = 0 }
    /^\.to_fault:/ { success = 0; fault = 1 }
    success && /usercopy_fault_active_state\], 0/ { s_active = NR }
    success && /usercopy_fault_rip_state\], 0/ { s_fixup = NR }
    success && /usercopy_fault_user_rip_state\], 0/ { s_rip = NR }
    success && /usercopy_fault_user_address_state\], 0/ { s_address = NR }
    fault && /usercopy_fault_active_state\], 0/ { f_active = NR }
    fault && /usercopy_fault_rip_state\], 0/ { f_fixup = NR }
    fault && /usercopy_fault_user_rip_state\], 0/ { f_rip = NR }
    fault && /usercopy_fault_user_address_state\], 0/ { f_address = NR }
    success && /popfq/ { s_pop = NR; success = 0 }
    fault && /popfq/ { f_pop = NR; fault = 0 }
    END {
        if (!(s_active && s_fixup && s_rip && s_address && s_pop &&
              s_active < s_pop && s_fixup < s_pop &&
              s_rip < s_pop && s_address < s_pop)) {
            print "copy_to_user success path does not clear complete recovery state" > "/dev/stderr"
            exit 1
        }
        if (!(f_active && f_fixup && f_rip && f_address && f_pop &&
              f_active < f_pop && f_fixup < f_pop &&
              f_rip < f_pop && f_address < f_pop)) {
            print "copy_to_user fault path does not clear complete recovery state" > "/dev/stderr"
            exit 1
        }
    }
' <<<"$to_body"
from_body="$(sed -n '/^copy_from_user_asm:/,/^copy_to_user_asm:/p' "$ASM")"
[[ -n "$from_body" ]] || { echo "copy_from_user_asm body not found" >&2; exit 1; }
grep -Fq 'mov qword [rel usercopy_fault_user_rip_state], 0' <<<"$from_body"
grep -Fq 'mov qword [rel usercopy_fault_user_address_state], 0' <<<"$from_body"
grep -Fq 'usercopy_fault_matches(frame[2], cr2)' "$KERNEL_C"
grep -Fq 'usercopy_fault_clear();' "$KERNEL_C"
grep -Fq 'frame[2] = fixup_rip;' "$KERNEL_C"
echo "ProsenjitOS: user-copy fault-recovery source invariants passed"

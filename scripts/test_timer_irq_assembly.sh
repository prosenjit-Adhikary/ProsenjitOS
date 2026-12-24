#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
BOOT_ASM="$ROOT/boot/entry.asm"
[[ -f "$ASM" ]] || { echo "missing $ASM" >&2; exit 1; }

user_entry="$(sed -n '/^enter_user_mode:/,/^user_mode_exit_trampoline:/p' "$BOOT_ASM")"
grep -Fq 'or qword [rsp], 0x200' <<<"$user_entry" || {
    echo "initial CPL3 IRET frame must enable IF after kernel setup completes" >&2
    exit 1
}
if grep -Eq 'and qword \[rsp\], *~0x200' <<<"$user_entry"; then
    echo "initial CPL3 entry must not suppress maskable timer interrupts" >&2
    exit 1
fi

isr="$(sed -n '/^isr32:/,/^%macro ISR_NO_ERROR/p' "$ASM")"
[[ -n "$isr" ]] || { echo "isr32 block not found" >&2; exit 1; }

line_of() {
    local pattern="$1"
    local line
    line="$(grep -nFm1 "$pattern" <<<"$isr" | cut -d: -f1)"
    [[ -n "$line" ]] || { echo "missing ISR32 invariant: $pattern" >&2; exit 1; }
    printf '%s\n' "$line"
}

saved_stack="$(line_of 'mov rbx, rsp')"
frame_arg="$(line_of 'lea rdi, [rbx + 16]')"
dispatch="$(line_of 'call timer_dispatch')"
preempt="$(line_of 'call timer_should_preempt')"
save_decision="$(line_of 'mov r12d, eax')"
eoi="$(line_of 'call kernel_timer_irq_eoi')"
schedule="$(line_of 'call thread_schedule_interrupt')"
frame_kind_kernel="$(line_of 'mov esi, 1')"
frame_kind_test="$(grep -nF 'test qword [rbx + 144], 3' <<<"$isr" | sed -n '2p' | cut -d: -f1)"
frame_kind_user="$(line_of 'mov esi, 2')"
frame_kind_ready="$(line_of '.timer_frame_kind_ready:')"
compare="$(line_of 'cmp rax, rdx')"
user_switch_test="$(grep -nF 'test qword [rbx + 144], 3' <<<"$isr" | sed -n '3p' | cut -d: -f1)"
user_switch_count="$(line_of 'lock inc qword [rel timer_user_to_user_preemptions]')"
[[ -n "$frame_kind_test" && -n "$user_switch_test" ]] || {
    echo "timer entry must distinguish frame-kind and actual outgoing/incoming CPL3 frames" >&2
    exit 1
}
if grep -Fq 'jnz .timer_no_switch' <<<"$isr"; then
    echo "PIC timer still rejects CPL3 frames before scheduler handoff" >&2
    exit 1
fi
(( preempt < eoi && eoi < frame_kind_kernel &&
   frame_kind_kernel < frame_kind_test &&
   frame_kind_test < frame_kind_user &&
   frame_kind_user < frame_kind_ready &&
   frame_kind_ready < schedule &&
   schedule < compare &&
   compare < user_switch_test &&
   user_switch_test < user_switch_count )) || {
    echo "PIC timer does not preserve typed CPL3 frame scheduling and count only real user-to-user switches" >&2
    exit 1
}

syscall_isr="$(sed -n '/^isr128:/,/^; Dedicated fixed-vector LAPIC timer entry/p' "$ASM")"
grep -Fq 'test qword [rbx + 128], 3' <<<"$syscall_isr" || {
    echo "syscall entry does not derive frame kind from saved CS" >&2
    exit 1
}
grep -Fq 'call thread_schedule_interrupt' <<<"$syscall_isr" || {
    echo "syscall entry does not use the typed scheduler handoff" >&2
    exit 1
}
no_switch="$(line_of '.timer_no_switch:')"
skip_words="$(line_of 'add rsp, 16')"
restore_switched="$(line_of '.timer_restore_switched:')"

(( saved_stack < frame_arg && frame_arg < dispatch && dispatch < preempt ))
(( preempt < save_decision && save_decision < eoi && eoi < schedule ))
(( schedule < compare && compare < no_switch && no_switch < skip_words && skip_words < restore_switched ))
[[ "$(grep -Fc 'add rsp, 16' <<<"$isr")" -eq 1 ]] || {
    echo "timer no-switch path must skip exactly vector/error (16 bytes)" >&2
    exit 1
}

alignment_count="$(grep -Fc 'and rsp, -16' <<<"$isr")"
[[ "$alignment_count" -eq 5 ]] || {
    echo "expected five explicitly aligned C-call sites in ISR32; found $alignment_count" >&2
    exit 1
}

assert_aligned_call_and_restore() {
    local target="$1"
    awk -v target="call $target" '
        /and rsp, -16/ { aligned = 1; next }
        index($0, target) {
            if (!aligned) exit 1
            if (calls++) exit 1
            aligned = 0
            expect_restore = 1
            next
        }
        /call[[:space:]]/ { aligned = 0; next }
        expect_restore {
            if ($0 !~ /^[[:space:]]*mov rsp, rbx[[:space:]]*$/) exit 1
            expect_restore = 0
        }
        END {
            if (calls != 1 || expect_restore) exit 1
        }
    ' <<<"$isr" || {
        echo "C call $target is not dynamically aligned/restored" >&2
        exit 1
    }
}

assert_aligned_call_and_restore timer_dispatch
assert_aligned_call_and_restore timer_should_preempt
assert_aligned_call_and_restore kernel_timer_irq_eoi
assert_aligned_call_and_restore thread_schedule_interrupt

eoi_count="$(grep -Fc 'call kernel_timer_irq_eoi' <<<"$isr")"
[[ "$eoi_count" -eq 1 ]] || {
    echo "expected exactly one PIC/LAPIC ExtINT EOI dispatcher call in ISR32; found $eoi_count" >&2
    exit 1
}

grep -Fq 'test r12d, r12d' <<<"$isr" || {
    echo "preemption decision is not tested after EOI" >&2
    exit 1
}
grep -Fq 'je .timer_no_switch' <<<"$isr" || {
    echo "unchanged IRQ frame does not branch to vector/error cleanup" >&2
    exit 1
}

# The switched-frame restore path must not skip the IRQ vector/error pair:
# saved thread frames start at RAX and IRETQ always consumes the complete
# five-qword RIP/CS/RFLAGS/RSP/SS tail in 64-bit mode.
switched_block="$(sed -n '/^\.timer_restore_switched:/,/^%macro ISR_NO_ERROR/p' <<<"$isr")"
[[ -n "$switched_block" ]] || {
    echo "switched-frame restore block not found" >&2
    exit 1
}
if grep -Fq 'add rsp, 24' <<<"$switched_block"; then
    echo "switched-frame restore incorrectly skips vector/error words" >&2
    exit 1
fi
grep -Fq 'pop r15' <<<"$switched_block" || {
    echo "switched-frame restore does not restore the final saved GPR" >&2
    exit 1
}
grep -Fq 'iretq' <<<"$switched_block" || {
    echo "switched-frame restore does not return with IRETQ" >&2
    exit 1
}

echo "ProsenjitOS: timer IRQ assembly source invariants passed"

# The dedicated LAPIC timer vector uses the same compact scheduler frame ABI,
# but delegates exactly one LAPIC EOI to apic_interrupt_dispatch.
lapic_isr="$(sed -n '/^isr_apic_timer:/,/^isr32:/p' "$ASM")"
[[ -n "$lapic_isr" ]] || {
    echo "dedicated LAPIC timer ISR block not found" >&2
    exit 1
}
for invariant in \
    'push qword 0x40' \
    'call apic_interrupt_dispatch' \
    'call timer_should_preempt' \
    'test qword [rbx + 144], 3' \
    'lea rdi, [rbx + 16]' \
    'call thread_schedule_interrupt' \
    'add rsp, 16' \
    '.lapic_timer_restore_switched:' \
    'iretq'; do
    grep -Fq "$invariant" <<<"$lapic_isr" || {
        echo "missing LAPIC timer ISR invariant: $invariant" >&2
        exit 1
    }
done
[[ "$(grep -Fc 'call apic_interrupt_dispatch' <<<"$lapic_isr")" -eq 1 ]]
[[ "$(grep -Fc 'call thread_schedule_interrupt' <<<"$lapic_isr")" -eq 1 ]]
[[ "$(grep -Fc 'add rsp, 16' <<<"$lapic_isr")" -eq 1 ]]
grep -Fq 'dq isr_apic_timer' "$ASM" || {
    echo "fixed LAPIC timer vector is not wired to its scheduler-aware entry" >&2
    exit 1
}
echo "ProsenjitOS: LAPIC timer scheduler-entry source invariants passed"


# Cross-check the C/assembly frame-kind ABI, not just the timer stub.
HEADER="$ROOT/kernel/include/thread.h"
THREAD_C="$ROOT/kernel/thread.c"
[[ -f "$HEADER" && -f "$THREAD_C" ]] || {
    echo "missing scheduler frame ABI source" >&2
    exit 1
}

for invariant in \
    'PROS_INTERRUPT_FRAME_NONE = 0' \
    'PROS_INTERRUPT_FRAME_KERNEL = 1' \
    'PROS_INTERRUPT_FRAME_USER = 2' \
    'offsetof(struct pros_interrupt_frame, rip) == 120' \
    'offsetof(struct pros_interrupt_frame, user_rsp) == 144' \
    'sizeof(struct pros_interrupt_frame) == 160' \
    'struct pros_interrupt_frame user_interrupt_frame_storage'; do
    grep -Fq "$invariant" "$HEADER" || {
        echo "missing interrupt-frame ABI declaration: $invariant" >&2
        exit 1
    }
done

for invariant in \
    'pros_kernel_iret_frame_valid(' \
    'pros_user_iret_frame_valid(' \
    'thread_interrupt_frame_valid(current_frame, frame_kind)' \
    'thread_interrupt_frame_valid(' \
    'next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE' \
    'thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER' \
    'thread_saved_interrupt_frame_valid(' \
    'frame != &thread->user_interrupt_frame_storage' \
    'frame == &thread->kernel_interrupt_frame_storage' \
    'frame->user_rsp >= base && frame->user_rsp <= top' \
    'thread_capture_interrupt_frame(' \
    'destination_words[i] = source[i]' \
    'return &thread->user_interrupt_frame_storage' \
    'return &thread->kernel_interrupt_frame_storage' \
    'thread->interrupt_frame->rip = original_rip - 2u' \
    'thread->interrupt_frame->rax = blocked_syscall' \
    'thread->interrupt_frame->rip = original_rip' \
    'thread->interrupt_frame->rax = original_rax' \
    'thread->state = PROS_THREAD_READY' \
    'thread->state = PROS_THREAD_BLOCKED'; do
    grep -Fq "$invariant" "$THREAD_C" || {
        echo "missing scheduler frame validation/wakeup invariant: $invariant" >&2
        exit 1
    }
done

KERNEL_FRAME_H="$ROOT/kernel/include/kernel_iret_frame.h"
[[ -f "$KERNEL_FRAME_H" ]] || {
    echo "missing complete kernel IRETQ frame seeder" >&2
    exit 1
}
for invariant in \
    'PROS_KERNEL_IRET_FRAME_QWORDS 20u' \
    'words[11] = thread_pointer' \
    'words[15] = entry' \
    'words[16] = 0x08u' \
    'words[17] = 0x002u' \
    'words[18] = stack_top' \
    'words[19] = 0x10u'; do
    grep -Fq "$invariant" "$KERNEL_FRAME_H" || {
        echo "missing complete kernel IRETQ frame field: $invariant" >&2
        exit 1
    }
done
for invariant in \
    'const size_t kernel_frame_size = sizeof(*next_frame)' \
    'pros_kernel_iret_frame_seed(' ; do
    grep -Fq "$invariant" "$THREAD_C" || {
        echo "missing complete first-run IRETQ frame construction: $invariant" >&2
        exit 1
    }
done

USER_FRAME_H="$ROOT/kernel/include/user_iret_frame.h"
[[ -f "$USER_FRAME_H" ]] || {
    echo "missing pure user IRET-frame validator" >&2
    exit 1
}
for invariant in \
    'rip != 0u && rip < user_address_limit' \
    'cs == 0x1Bu' \
    'user_rsp != 0u && user_rsp < user_address_limit' \
    'user_ss == 0x23u' \
    '(rflags & 0x2u) != 0u' \
    '(rflags & forbidden_rflags) == 0u'; do
    grep -Fq "$invariant" "$USER_FRAME_H" || {
        echo "missing user IRET-frame validation rule: $invariant" >&2
        exit 1
    }
done

# The syscall stub's frame starts at saved RAX: RIP is +120 and CS is +128.
syscall_cs_test="$(grep -nF 'test qword [rbx + 128], 3' <<<"$syscall_isr" | cut -d: -f1)"
syscall_kernel_kind="$(grep -nF 'mov esi, 1' <<<"$syscall_isr" | cut -d: -f1)"
syscall_user_kind="$(grep -nF 'mov esi, 2' <<<"$syscall_isr" | cut -d: -f1)"
syscall_schedule="$(grep -nF 'call thread_schedule_interrupt' <<<"$syscall_isr" | cut -d: -f1)"
[[ -n "$syscall_cs_test" && -n "$syscall_kernel_kind" && \
   -n "$syscall_user_kind" && -n "$syscall_schedule" ]] || {
    echo "syscall frame-kind dispatch is incomplete" >&2
    exit 1
}
(( syscall_kernel_kind < syscall_cs_test &&
   syscall_cs_test < syscall_user_kind &&
   syscall_user_kind < syscall_schedule )) || {
    echo "syscall frame-kind tag is not derived from saved CS before scheduler handoff" >&2
    exit 1
}

# IPC receiver resume metadata must be published before waiter registration.
SYSCALL_C="$ROOT/kernel/syscall.c"
ipc_wait_block="$(sed -n '/ipc_receive_retry:/,/if (rc != PROSENJIT_IPC_OK)/p' "$SYSCALL_C")"
[[ -n "$ipc_wait_block" ]] || {
    echo "IPC receive retry/block section not found" >&2
    exit 1
}
# Compare all publication/rollback positions inside one AWK process.
# Avoid splitting captured line numbers through shell command substitution/read.
awk '
    /current->interrupt_frame = 0;/ { frame_invalidate = NR }
    /current->interrupt_frame_kind = PROS_INTERRUPT_FRAME_NONE;/ { frame_kind_clear = NR }
    /current->blocked_syscall = PROSENJIT_SYS_IPC_RECEIVE;/ { resume_publish = NR }
    /ipc_channel_wait\(/ { wait_register = NR }
    /current->blocked_syscall = 0;/ {
        clear_count++
        if (clear_count == 1) already_clear = NR
        if (clear_count == 2) error_clear = NR
    }
    END {
        if (clear_count != 2 ||
            !frame_invalidate || !frame_kind_clear || !resume_publish || !wait_register ||
            !(frame_invalidate < frame_kind_clear &&
              frame_kind_clear < resume_publish &&
              resume_publish < wait_register &&
              wait_register < already_clear &&
              already_clear < error_clear)) {
            print "IPC wait must invalidate stale frame before publication and clear resume state on retry/error" > "/dev/stderr"
            exit 1
        }
    }
' <<<"$ipc_wait_block" || exit 1

IPC_C="$ROOT/kernel/ipc.c"
KERNEL_C="$ROOT/kernel/kernel.c"
grep -Fq 'IPC early-wakeup stale-frame retry regression passed' "$KERNEL_C" || {
    echo "runtime IPC early-wakeup regression is missing" >&2
    exit 1
}
grep -Fq 'thread_schedule_interrupt(&scheduler_init_frame, PROS_INTERRUPT_FRAME_USER)' "$KERNEL_C" || {
    echo "runtime IPC regression does not exercise the interrupt scheduler handoff" >&2
    exit 1
}
grep -Fq 'two independent CPL3 threads made progress under timer preemption passed' "$KERNEL_C" || {
    echo "runtime proof for two timer-preempted CPL3 threads is missing" >&2
    exit 1
}
grep -Fq 'inc qword [r14 + 8]' "$ROOT/boot/entry.asm" || {
    echo "main CPL3 thread must record progress before waiting for the worker" >&2
    exit 1
}
grep -Fq 'cmp qword [r14 + 16], 0' "$ROOT/boot/entry.asm" || {
    echo "main CPL3 thread must still wait for worker-owned progress" >&2
    exit 1
}
grep -Fq 'user_preempt_worker_thread.interrupt_frame_kind = PROS_INTERRUPT_FRAME_USER' "$KERNEL_C" || {
    echo "second CPL3 thread is not initialized with a validated USER IRET frame" >&2
    exit 1
}
grep -Fq 'PROSENJIT_USER_WORKER_STACK_VA' "$KERNEL_C" || {
    echo "second CPL3 thread does not receive a distinct mapped user stack" >&2
    exit 1
}
[[ "$(grep -Fc 'lock inc qword [rel timer_user_to_user_preemptions]' "$ASM")" -eq 2 ]] || {
    echo "PIC and LAPIC timer paths must each count real CPL3-to-CPL3 switches" >&2
    exit 1
}
grep -Fq 'channel->count <= channel->wake_outstanding' "$IPC_C" || {
    echo "IPC wakeup can over-reserve receivers beyond queued messages" >&2
    exit 1
}
grep -Fq 'thread->ipc_wake_reserved = 1u' "$IPC_C" || {
    echo "IPC wake reservation is not published before scheduler enqueue" >&2
    exit 1
}
grep -Fq 'ipc_release_waiter(current)' "$IPC_C" || {
    echo "IPC wake ownership is not released when receive completes" >&2
    exit 1
}
grep -Fq 'ipc_channel_wake_thread(' "$THREAD_C" || {
    echo "scheduler does not retry the exact IPC waiter after frame publication" >&2
    exit 1
}
grep -Fq 'if (prev && prev->state == PROS_THREAD_RUNNING)' "$THREAD_C" || {
    echo "scheduler may enqueue an IPC-woken predecessor twice" >&2
    exit 1
}
frame_store="$(grep -nF 'prev->interrupt_frame = thread_capture_interrupt_frame(' "$THREAD_C" | head -n1 | cut -d: -f1)"
pending_wake="$(grep -nF 'ipc_channel_wake_thread(' "$THREAD_C" | head -n1 | cut -d: -f1)"
[[ -n "$frame_store" && -n "$pending_wake" ]] && (( frame_store < pending_wake )) || {
    echo "scheduler retries IPC wake before publishing the fresh interrupt frame" >&2
    exit 1
}

# Verify the TSS IST contract as well as the interrupt-frame ABI.
IDT_C="$ROOT/kernel/kernel.c"
ENTRY_ASM="$ROOT/boot/entry.asm"
for invariant in \
    'idt_set_gate(2, handlers[2], 1)' \
    'idt_set_gate(8, handlers[8], 2)' \
    'idt_set_gate(14, handlers[14], 3)' \
    'idt_set_gate(128, isr128, 0)'; do
    grep -Fq "$invariant" "$IDT_C" || {
        echo "missing IDT IST assignment: $invariant" >&2
        exit 1
    }
done
for invariant in \
    'mov [tss64 + 36], rax' \
    'mov [tss64 + 44], rax' \
    'mov [tss64 + 52], rax' \
    'ist1_stack_bottom:' \
    'ist2_stack_bottom:' \
    'ist3_stack_bottom:'; do
    grep -Fq "$invariant" "$ENTRY_ASM" || {
        echo "missing dedicated TSS IST stack: $invariant" >&2
        exit 1
    }
done

# Cooperative context switching must never consume an interrupt-return frame.
COOPERATIVE_SCHEDULER="$(sed -n '/^int thread_schedule(void)/,/^static int thread_kernel_stack_bounds/p' "$THREAD_C")"
[[ -n "$COOPERATIVE_SCHEDULER" ]] || {
    echo "cooperative scheduler function not found" >&2
    exit 1
}
for invariant in \
    'uint64_t scan_budget = 0u' \
    'thread_saved_interrupt_frame_valid(' \
    'defer_to_iret = 1' \
    'thread_requeue_transferred(next)' \
    'if (!claimed_candidate)'; do
    grep -Fq "$invariant" <<<"$COOPERATIVE_SCHEDULER" || {
        echo "cooperative scheduler IRET isolation invariant missing: $invariant" >&2
        exit 1
    }
done
grep -Fq 'cooperative scheduler defers saved USER IRET frame passed' "$KERNEL_C" || {
    echo "runtime USER-frame cooperative-scheduler regression is missing" >&2
    exit 1
}
grep -Fq 'cooperative scheduler defers saved KERNEL IRET frame passed' "$KERNEL_C" || {
    echo "runtime KERNEL-frame cooperative-scheduler regression is missing" >&2
    exit 1
}

echo "ProsenjitOS: typed CPL0/CPL3 frame ABI and IPC wakeup source invariants passed"
echo "ProsenjitOS: NMI/double-fault/page-fault IST assignments passed"

# APIC entry ABI: preserve every GPR, pass vector/error/RIP frame, and return
# through IRETQ. The syscall vector is intentionally absent from the stub table.
APIC_ISR="$(sed -n '/^apic_isr_common:/,/^; Safely write IA32_APIC_BASE/p' "$ASM")"
[[ -n "$APIC_ISR" ]] || {
    echo "APIC common ISR block not found" >&2
    exit 1
}
for reg in r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx rax; do
    grep -Fq "push $reg" <<<"$APIC_ISR" || {
        echo "APIC ISR does not preserve $reg" >&2
        exit 1
    }
    grep -Fq "pop $reg" <<<"$APIC_ISR" || {
        echo "APIC ISR does not restore $reg" >&2
        exit 1
    }
done
for invariant in \
    'and rsp, -16' \
    'cld' \
    'lea rdi, [rbx + 120]' \
    'call apic_interrupt_dispatch' \
    'mov rsp, rbx' \
    'add rsp, 16' \
    'iretq'; do
    grep -Fq "$invariant" <<<"$APIC_ISR" || {
        echo "APIC ISR missing frame/return invariant: $invariant" >&2
        exit 1
    }
done
grep -Fq 'global isr_apic_error' "$ASM" || {
    echo "LAPIC error-vector ISR is missing" >&2
    exit 1
}
grep -Fq 'global isr_apic_keyboard' "$ASM" || {
    echo "fixed APIC keyboard-vector ISR is missing" >&2
    exit 1
}
grep -Fq 'push qword 0x41' "$ASM" || {
    echo "APIC keyboard ISR must report canonical vector 0x41" >&2
    exit 1
}
grep -Fq 'dq isr_apic_keyboard' "$ASM" || {
    echo "APIC vector table must use the fixed keyboard-vector stub" >&2
    exit 1
}
grep -Fq 'global isr255' "$ASM" || {
    echo "LAPIC spurious-vector ISR is missing" >&2
    exit 1
}
grep -Fq 'push qword 0x4F' "$ASM" || {
    echo "LAPIC error ISR must report canonical vector 0x4F" >&2
    exit 1
}
grep -Fq 'push qword 0xFF' "$ASM" || {
    echo "LAPIC spurious ISR must report canonical vector 0xFF" >&2
    exit 1
}
grep -Fq '%rep 0x3F' "$ASM" || {
    echo "APIC generic stub table must be bounded to vectors 0x40..0x7E" >&2
    exit 1
}
grep -Fq 'dq isr_apic_error' "$ASM" || {
    echo "APIC vector table must use the dedicated 0x4F error stub" >&2
    exit 1
}
grep -Fq 'global apic_vector_stub_table' "$ASM" || {
    echo "external APIC vector stub table is missing" >&2
    exit 1
}
for invariant in \
    'global pros_apic_rdmsr_fault_site' \
    'global pros_apic_wrmsr_fault_site' \
    'pros_apic_wrmsr_fault_fixup:' \
    'wrmsr'; do
    grep -Fq "$invariant" "$ASM" || {
        echo "fault-contained APIC MSR helper missing: $invariant" >&2
        exit 1
    }
done
grep -Fq 'pros_apic_wrmsr_fault_site' "$KERNEL_C" || {
    echo "kernel does not recover only the exact APIC WRMSR fault site" >&2
    exit 1
}
APIC_STUB_TABLE="$(sed -n '/^apic_vector_stub_table:/,/^section .note.GNU-stack/p' "$ASM")"
grep -Fq '%rep 0x3F' "$ASM" || {
    echo "APIC stub table must contain only the 63 vectors 0x40..0x7E" >&2
    exit 1
}
if grep -Eq 'dq (isr_apic_128|0x80|128)' <<<"$APIC_STUB_TABLE"; then
    echo "syscall vector 0x80 must remain outside the APIC external stub table" >&2
    exit 1
fi
grep -Fq '#define PROS_APIC_VECTOR_SYSCALL        0x80u' "$ROOT/kernel/include/apic_vectors.h" || {
    echo "canonical syscall vector must remain fixed at 0x80" >&2
    exit 1
}

# APIC EOI and route lifecycle must be wired to a live IDT handler. Spurious
# delivery is the exception: its architectural rule explicitly forbids EOI.
KERNEL_C="$ROOT/kernel/kernel.c"
APIC_DISPATCH="$(sed -n '/^void apic_interrupt_dispatch(/,/^static uint64_t apic_local_irq_save/p' "$KERNEL_C")"
[[ -n "$APIC_DISPATCH" ]] || {
    echo "APIC interrupt dispatcher not found" >&2
    exit 1
}
SPURIOUS_BLOCK="$(sed -n '/if (vector == PROS_APIC_VECTOR_SPURIOUS)/,/if (vector == PROS_APIC_VECTOR_ERROR)/p' <<<"$APIC_DISPATCH")"
grep -Fq '++apic_spurious_interrupt_count' <<<"$SPURIOUS_BLOCK" || {
    echo "spurious APIC vector is not counted" >&2
    exit 1
}
if grep -Fq 'pros_apic_lapic_eoi' <<<"$SPURIOUS_BLOCK"; then
    echo "spurious APIC vector must not issue EOI" >&2
    exit 1
fi
for invariant in \
    'boot_apic_handlers[vector](frame)' \
    'pros_apic_lapic_eoi(boot_lapic_mmio)' \
    'pros_apic_lapic_read_clear_esr(boot_lapic_mmio)' \
    'kernel_apic_unmask_gsi' \
    'pros_apic_vector_can_route' \
    'pros_apic_ioapic_program_masked' \
    'pros_apic_ioapic_set_mask' \
    'pic_get_irq_mask' \
    'pic_set_irq_mask' \
    'timer_route.gsi' \
    'source_irq == 0u || source_irq == 2u'; do
    grep -Fq "$invariant" "$KERNEL_C" || {
        echo "APIC live route/EOI contract missing: $invariant" >&2
        exit 1
    }
done

APIC_H="$ROOT/kernel/include/apic.h"
VECTORS_H="$ROOT/kernel/include/apic_vectors.h"
grep -Fq '#include "apic_vectors.h"' "$APIC_H" || {
    echo "APIC public header must consume the canonical vector namespace" >&2
    exit 1
}
for invariant in \
    '#define PROS_APIC_VECTOR_TIMER          0x40u' \
    '#define PROS_APIC_VECTOR_KEYBOARD       0x41u' \
    '#define PROS_APIC_VECTOR_ERROR          0x4Fu' \
    '#define PROS_APIC_VECTOR_DEVICE_FIRST   0x42u' \
    '#define PROS_APIC_VECTOR_DEVICE_LAST    0x7Eu' \
    '#define PROS_APIC_VECTOR_SPURIOUS       0xFFu'; do
    grep -Fq "$invariant" "$VECTORS_H" || {
        echo "canonical APIC vector contract missing: $invariant" >&2
        exit 1
    }
done
if grep -Eq '^#define PROS_APIC_VECTOR_(FIRST_EXTERNAL|LAST_EXTERNAL|ERROR|SYSCALL|SPURIOUS)' "$APIC_H"; then
    echo "duplicate APIC vector numeric definitions remain in apic.h" >&2
    exit 1
fi
grep -Fq 'apic_vector_is_allocatable' "$ROOT/kernel/apic.c" || {
    echo "APIC allocator and IOAPIC route builder must share the allocatable predicate" >&2
    exit 1
}
grep -Fq 'slot->route_active || slot->handler_registered' "$ROOT/kernel/apic.c" || {
    echo "handler-registered APIC vectors must not be recycled without hardware quiescence" >&2
    exit 1
}
grep -Fq 'idt_set_gate(PROS_APIC_VECTOR_KEYBOARD, isr_apic_keyboard, 0)' "$ROOT/kernel/kernel.c" || {
    echo "IDT must install the fixed keyboard-vector entry stub" >&2
    exit 1
}
grep -Fq 'idt_set_gate(PROS_APIC_VECTOR_ERROR, isr_apic_error, 0)' "$ROOT/kernel/kernel.c" || {
    echo "IDT must install the canonical dedicated LAPIC error handler" >&2
    exit 1
}
grep -Fq 'PROS_APIC_VECTOR_TIMER' "$ROOT/kernel/kernel.c" || {
    echo "kernel LAPIC timer path must use the fixed 0x40 vector" >&2
    exit 1
}

APIC_HW="$ROOT/kernel/apic_hw.c"
for invariant in \
    'pros_apic_lapic_initialize' \
    'error_vector != PROS_APIC_VECTOR_ERROR' \
    'PROS_APIC_VECTOR_ERROR' \
    'LAPIC_LVT_MASK' \
    'registers[LAPIC_SVR / 4u]' \
    'pros_apic_ioapic_mask_all' \
    'PROS_APIC_IOAPIC_MAX_REDIRECTIONS'; do
    grep -Fq "$invariant" "$APIC_HW" || {
        echo "APIC hardware hardening invariant missing: $invariant" >&2
        exit 1
    }
done

# Boot fallback and the controlled GSI self-test are fail-closed. No-MADT,
# x2APIC, failed route setup, or failed quiescence must retain PIC/PIT and
# must not release a vector while a route may still deliver.
BOOT_APIC="$(sed -n '/^static void apic_discover_boot_base(/,/^static void native_storage_fail/p' "$KERNEL_C")"
for invariant in \
    'if (decoded.x2apic_enabled)' \
    'if (boot_acpi_madt.cpu_count == 0u)' \
    'no validated MADT; APIC hardware routing remains disabled' \
    'PIC/PIT retained'; do
    grep -Fq "$invariant" <<<"$BOOT_APIC" || {
        echo "APIC boot fallback invariant missing: $invariant" >&2
        exit 1
    }
done
RTC_TEST="$(sed -n '/^static void apic_test_rtc_gsi_delivery(/,/^void exception_dispatch/p' "$KERNEL_C")"
for invariant in \
    'kernel_apic_route_isa_irq_masked(8u' \
    'kernel_apic_mask_vector(vector, owner)' \
    'apic_wait_vector_quiescent(vector)' \
    'route_quiescent' \
    'apic_fallback_to_legacy_pic_pit(' \
    'apic_rtc_cmos_write(0x0Bu, old_register_b)' \
    'apic_rtc_cmos_write(0x0Au, old_register_a)' \
    'apic_lapic_timer_eoi_count - timer_eoi_count_before' \
    'eoi_count_delta - timer_eoi_delta' \
    'boot_apic_rtc_handler_entries'; do
    grep -Fq "$invariant" <<<"$RTC_TEST" || {
        echo "RTC GSI rollback/EOI invariant missing: $invariant" >&2
        exit 1
    }
done

# Every IOREGSEL/IOWIN transaction must be serialized. Local IF=0 is still
# required for early-BSP callers; the atomic lock protects the selector/window
# pair from cross-CPU interleaving if a later boot stage starts APs.
for invariant in \
    '__atomic_exchange_n(&ioapic_register_lock, 1u' \
    '__ATOMIC_ACQUIRE' \
    '__atomic_store_n(&ioapic_register_lock, 0u, __ATOMIC_RELEASE)' \
    'ioapic_register_lock_acquire();' \
    'ioapic_register_lock_release();' \
    '!interrupts_disabled())'; do
    grep -Fq "$invariant" "$APIC_HW" || {
        echo "IOAPIC selector/window serialization invariant missing: $invariant" >&2
        exit 1
    }
done

IOAPIC_MASK_ALL="$(sed -n '/^int pros_apic_ioapic_mask_all(/,/^int pros_apic_probe_ioapic/p' "$APIC_HW")"
IOAPIC_PROBE="$(sed -n '/^int pros_apic_probe_ioapic(/,/^int pros_apic_ioapic_program_masked/p' "$APIC_HW")"
IOAPIC_PROGRAM="$(sed -n '/^int pros_apic_ioapic_program_masked(/,/^int pros_apic_ioapic_set_mask/p' "$APIC_HW")"
IOAPIC_SET_MASK="$(sed -n '/^int pros_apic_ioapic_set_mask(/,/^void pros_apic_unmap_ioapic/p' "$APIC_HW")"
for block in "$IOAPIC_MASK_ALL" "$IOAPIC_PROBE" "$IOAPIC_PROGRAM" "$IOAPIC_SET_MASK"; do
    grep -Fq 'ioapic_register_lock_acquire();' <<<"$block" || {
        echo "IOAPIC hardware transaction is missing lock acquisition" >&2
        exit 1
    }
    grep -Fq 'ioapic_register_lock_release();' <<<"$block" || {
        echo "IOAPIC hardware transaction is missing lock release" >&2
        exit 1
    }
done


# LAPIC timer programming must be masked-first, bounded, and readback checked.
APIC_TIMER_CONFIGURE="$(sed -n '/^int pros_apic_lapic_timer_configure(/,/^int pros_apic_lapic_timer_set_mask/p' "$APIC_HW")"
APIC_TIMER_UNMASK="$(sed -n '/^int pros_apic_lapic_timer_set_mask(/,/^int pros_apic_lapic_timer_stop/p' "$APIC_HW")"
APIC_TIMER_STOP="$(sed -n '/^int pros_apic_lapic_timer_stop(/,/^uint32_t pros_apic_lapic_timer_current_count/p' "$APIC_HW")"
for invariant in \
    '!interrupts_disabled()' \
    'initial_count == 0u' \
    'divide_encoding > 7u' \
    'pros_apic_encode_lapic_timer_lvt' \
    'LAPIC_LVT_TIMER_MASK' \
    'LAPIC_TIMER_DIVIDE_CONFIG' \
    'LAPIC_TIMER_INITIAL_COUNT' \
    'return PROS_APIC_EBUSY'; do
    grep -Fq "$invariant" <<<"$APIC_TIMER_CONFIGURE" || {
        echo "LAPIC timer masked-first/readback invariant missing: $invariant" >&2
        exit 1
    }
done
for invariant in \
    '!interrupts_disabled()' \
    'masked > 1u' \
    'initial count' \
    'readback'; do
    if [[ "$invariant" == "initial count" ]]; then
        grep -Fq 'LAPIC_TIMER_INITIAL_COUNT' <<<"$APIC_TIMER_UNMASK" || {
            echo "LAPIC timer cannot reject unmask with zero initial count" >&2
            exit 1
        }
    elif [[ "$invariant" == "readback" ]]; then
        grep -Fq 'registers[LAPIC_LVT_TIMER / 4u]' <<<"$APIC_TIMER_UNMASK" || {
            echo "LAPIC timer unmask does not verify LVT readback" >&2
            exit 1
        }
    else
        grep -Fq "$invariant" <<<"$APIC_TIMER_UNMASK" || {
            echo "LAPIC timer unmask contract missing: $invariant" >&2
            exit 1
        }
    fi
done
for invariant in \
    '!interrupts_disabled()' \
    'LAPIC_LVT_TIMER_MASK' \
    'LAPIC_TIMER_INITIAL_COUNT' \
    'return PROS_APIC_EBUSY'; do
    grep -Fq "$invariant" <<<"$APIC_TIMER_STOP" || {
        echo "LAPIC timer stop/fail-closed invariant missing: $invariant" >&2
        exit 1
    }
done

APIC_QUIESCENT_WAIT="$(sed -n '/^static int apic_wait_vector_quiescent(/,/^\/\*/p' "$KERNEL_C")"
for invariant in \
    'spin_budget' \
    'sti; pause' \
    'cli' \
    'return !apic_vector_pending(vector)'; do
    grep -Fq "$invariant" <<<"$APIC_QUIESCENT_WAIT" || {
        echo "APIC vector teardown must have a bounded, IF-safe quiescence wait: $invariant" >&2
        exit 1
    }
done

APIC_TIMER_TEST="$(sed -n '/^static void apic_test_lapic_timer(/,/^void exception_dispatch/p' "$KERNEL_C")"
[[ -n "$APIC_TIMER_TEST" ]] || {
    echo "LAPIC timer QEMU integration test not found" >&2
    exit 1
}
for invariant in \
    'const uint8_t vector = PROS_APIC_VECTOR_TIMER' \
    'timer_frequency_hz()' \
    'pros_apic_lapic_timer_configure' \
    'pros_apic_lapic_timer_current_count' \
    'pros_apic_calculate_lapic_timer_count' \
    'reference_ticks' \
    'sti; pause' \
    'spin_budget' \
    'pros_apic_lapic_timer_stop' \
    'apic_wait_vector_quiescent' \
    'boot_apic_lapic_timer_interrupts' \
    'apic_fallback_to_legacy_pic_pit' \
    'apic_eoi_dispatch_count - eoi_count_before' \
    'diagnostic periodic interrupt/EOI test passed'; do
    grep -Fq "$invariant" <<<"$APIC_TIMER_TEST" || {
        echo "fixed LAPIC timer calibration/delivery invariant missing: $invariant" >&2
        exit 1
    }
done
if grep -Fq 'kernel_apic_vector_allocate' <<<"$APIC_TIMER_TEST" ||
   grep -Fq 'kernel_apic_vector_release' <<<"$APIC_TIMER_TEST"; then
    echo "fixed LAPIC timer diagnostic must not borrow or release a dynamic device vector" >&2
    exit 1
fi

APIC_RTC_TEST="$(sed -n '/^static void apic_test_rtc_gsi_delivery(/,/^static int apic_activate_lapic_scheduler_clock(/p' "$KERNEL_C")"
grep -Fq 'release_rc == PROS_APIC_EBUSY' <<<"$APIC_RTC_TEST" || {
    echo "RTC test must retain handler ownership when vector release is not hardware-quiescent" >&2
    exit 1
}
grep -Fq 'handler_registered == 1u' <<<"$APIC_RTC_TEST" || {
    echo "RTC test must prove handler remains published on retained vector" >&2
    exit 1
}
grep -Fq 'cross-CPU handler retirement is not available' <<<"$APIC_RTC_TEST" || {
    echo "RTC test must document the BSP-only quiescence boundary" >&2
    exit 1
}


# LINT0 may carry the legacy PIC as ExtINT only when firmware did not reserve
# that pin for an NMI on the bootstrap processor.
LINT0_EXTINT="$(sed -n '/^int pros_apic_lapic_lint0_set_extint(/,$p' "$APIC_HW")"
for invariant in \
    '!interrupts_disabled()' \
    'LAPIC_LVT_DELIVERY_EXTINT' \
    'LAPIC_LVT_LINT0' \
    'LAPIC_LVT_MASK' \
    'return PROS_APIC_EBUSY'; do
    grep -Fq "$invariant" <<<"$LINT0_EXTINT" || {
        echo "LINT0 ExtINT fail-closed/readback invariant missing: $invariant" >&2
        exit 1
    }
done
BSP_NMI_SETUP="$(sed -n '/^static void apic_enable_bsp_lint_nmis(/,/^static void apic_enable_pic_extint_compat/p' "$KERNEL_C")"
nmi_preflight="$(grep -nF 'pros_acpi_madt_has_lint_nmi(&boot_acpi_madt, bsp_uid, 0u)' <<<"$BSP_NMI_SETUP" | head -n1 | cut -d: -f1)"
nmi_delivery="$(grep -nF 'pros_apic_lapic_send_nmi_self' <<<"$BSP_NMI_SETUP" | head -n1 | cut -d: -f1)"
[[ -n "$nmi_preflight" && -n "$nmi_delivery" ]] && (( nmi_preflight < nmi_delivery )) || {
    echo "BSP LINT0 NMI reservation must be checked before enabling any BSP NMI route" >&2
    exit 1
}
grep -Fq 'BSP LINT0 NMI route deferred' <<<"$BSP_NMI_SETUP" || {
    echo "BSP LINT0 NMI/PIT interlock deferral is missing" >&2
    exit 1
}
PIC_EXTINT_COMPAT="$(sed -n '/^static void apic_enable_pic_extint_compat(/,/^static void native_storage_fail/p' "$KERNEL_C")"
for invariant in \
    'pros_acpi_madt_has_lint_nmi' \
    'pros_apic_lapic_lint0_set_extint' \
    'boot_lapic_lint0_extint_enabled' \
    'BSP LINT0 reserved for NMI'; do
    grep -Fq "$invariant" <<<"$PIC_EXTINT_COMPAT" || {
        echo "MADT-guarded PIC ExtINT compatibility invariant missing: $invariant" >&2
        exit 1
    }
done
# LINT0 compatibility must not steal a firmware NMI route. A validated
# PM timer permits APIC retention; otherwise the shared fail-safe helper
# quiesces local delivery, verifies global disable, and restores PIC/PIT.
for invariant in \
    'boot_acpi_pm_timer_valid' \
    'apic_fallback_to_legacy_pic_pit(' \
    'FADT PM timer selected as independent LAPIC calibration reference'; do
    grep -Fq "$invariant" <<<"$PIC_EXTINT_COMPAT" || {
        echo "reserved-LINT0 routing policy missing: $invariant" >&2
        exit 1
    }
done
APIC_FALLBACK="$(sed -n '/^static void apic_fallback_to_legacy_pic_pit(/,/^static void apic_quiesce_boot_lapic/p' "$KERNEL_C")"
for invariant in \
    'pros_apic_lapic_disable_delivery(' \
    'rc = apic_disable_global_delivery();' \
    'if (rc != PROS_APIC_OK)' \
    'pic_set_irq_mask(0u, 0u)' \
    'boot_lapic_mmio = 0;' \
    'boot_apic_lapic_timer_scheduler_active = 0u;'; do
    grep -Fq "$invariant" <<<"$APIC_FALLBACK" || {
        echo "APIC-to-PIC/PIT fail-safe invariant missing: $invariant" >&2
        exit 1
    }
done
fallback_disable="$(grep -nF 'pros_apic_lapic_disable_delivery(' <<<"$APIC_FALLBACK" | head -n1 | cut -d: -f1)"
fallback_global="$(grep -nF 'rc = apic_disable_global_delivery();' <<<"$APIC_FALLBACK" | head -n1 | cut -d: -f1)"
fallback_pointer="$(grep -nF 'boot_lapic_mmio = 0;' <<<"$APIC_FALLBACK" | head -n1 | cut -d: -f1)"
fallback_restore="$(grep -nF 'popfq' <<<"$APIC_FALLBACK" | head -n1 | cut -d: -f1)"
[[ -n "$fallback_disable" && -n "$fallback_global" && -n "$fallback_pointer" && -n "$fallback_restore" ]] && \
    (( fallback_disable < fallback_global && fallback_global < fallback_pointer && fallback_pointer < fallback_restore )) || {
    echo "legacy fallback must quiesce LAPIC, verify global disable, clear pointer, then restore IF" >&2
    exit 1
}
TIMER_EOI="$(sed -n '/^void kernel_timer_irq_eoi(/,/^static uint64_t apic_local_irq_save/p' "$KERNEL_C")"
for invariant in \
    'pic_eoi_master();' \
    'boot_lapic_lint0_extint_enabled' \
    'pros_apic_lapic_eoi(boot_lapic_mmio)' \
    'boot_pic_extint_lapic_eoi_count'; do
    grep -Fq "$invariant" <<<"$TIMER_EOI" || {
        echo "PIC/LAPIC dual-EOI ExtINT contract missing: $invariant" >&2
        exit 1
    }
done


# The calibrated fixed LAPIC timer vector must hand off from diagnostic
# delivery to the scheduler clock without moving the PIT source. The PIT is
# masked and verified before LAPIC unmask; rollback stops LAPIC before restore.
SCHEDULER_HANDOFF="$(sed -n '/^static int apic_activate_lapic_scheduler_clock(/,/^static void apic_test_lapic_timer/p' "$KERNEL_C")"
for invariant in \
    'const uint8_t vector = PROS_APIC_VECTOR_TIMER;' \
    'pic_set_irq_mask(0u, 1u)' \
    'pic_get_irq_mask(0u, &verify_masked)' \
    'pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u)' \
    'timer_irq_count() - irq_before' \
    'apic_lapic_timer_eoi_count - timer_eoi_before' \
    'pros_apic_lapic_timer_stop(boot_lapic_mmio)' \
    'pic_set_irq_mask(0u, 0u)' \
    'monotonic tick counter preserved'; do
    grep -Fq "$invariant" <<<"$SCHEDULER_HANDOFF" || {
        echo "LAPIC scheduler-clock handoff invariant missing: $invariant" >&2
        exit 1
    }
done
pit_mask_line="$(grep -nF 'pic_set_irq_mask(0u, 1u)' <<<"$SCHEDULER_HANDOFF" | head -n1 | cut -d: -f1)"
lapic_unmask_line="$(grep -nF 'pros_apic_lapic_timer_set_mask(boot_lapic_mmio, 0u)' <<<"$SCHEDULER_HANDOFF" | head -n1 | cut -d: -f1)"
stop_line="$(grep -nF 'pros_apic_lapic_timer_stop(boot_lapic_mmio)' <<<"$SCHEDULER_HANDOFF" | head -n1 | cut -d: -f1)"
restore_pit_line="$(grep -nF 'pic_set_irq_mask(0u, 0u)' <<<"$SCHEDULER_HANDOFF" | head -n1 | cut -d: -f1)"
[[ -n "$pit_mask_line" && -n "$lapic_unmask_line" && -n "$stop_line" && -n "$restore_pit_line" ]] && \
    (( pit_mask_line < lapic_unmask_line && stop_line < restore_pit_line )) || {
    echo "scheduler-clock handoff must be break-before-make and rollback stop-before-restore" >&2
    exit 1
}
grep -Fq 'boot_apic_handlers[PROS_APIC_VECTOR_TIMER] = timer_dispatch;' "$KERNEL_C" || {
    echo "fixed LAPIC scheduler vector is not connected to the monotonic timer dispatcher" >&2
    exit 1
}


# Reserved BSP LINT0 may carry firmware NMI only after the independent PM
# reference has calibrated and activated the fixed LAPIC scheduler clock.
LINT0_COMPAT="$(sed -n '/^static void apic_enable_pic_extint_compat(/,/^static void native_storage_fail/p' "$KERNEL_C")"
BSP_NMI_SETUP="$(sed -n '/^static void apic_enable_bsp_lint_nmis(/,/^static void apic_enable_pic_extint_compat/p' "$KERNEL_C")"
LAPIC_TIMER_TEST="$(sed -n '/^static void apic_test_lapic_timer(/,/^\/\* Dedicated NMI callback/p' "$KERNEL_C")"
for invariant in \
    'boot_acpi_pm_timer_valid' \
    'FADT PM timer selected as independent LAPIC calibration reference' \
    'apic_fallback_to_legacy_pic_pit'; do
    grep -Fq "$invariant" <<<"$LINT0_COMPAT" || {
        echo "reserved-LINT0 compatibility invariant missing: $invariant" >&2
        exit 1
    }
done
for invariant in \
    'acpi_pm_timer_read(&pm_start)' \
    'acpi_pm_timer_delta(pm_start, pm_now)' \
    'PROS_ACPI_PM_TIMER_HZ'; do
    grep -Fq "$invariant" <<<"$LAPIC_TIMER_TEST" || {
        echo "PM-timer LAPIC calibration invariant missing: $invariant" >&2
        exit 1
    }
done
grep -Fq 'boot_apic_lapic_timer_scheduler_active = 1u;' <<<"$SCHEDULER_HANDOFF" || {
    echo "scheduler clock activation does not publish the verified active state" >&2
    exit 1
}
grep -Fq '!boot_apic_lapic_timer_scheduler_active' <<<"$BSP_NMI_SETUP" || {
    echo "BSP LINT0 NMI activation is not gated on verified scheduler clock" >&2
    exit 1
}
compat_line="$(grep -nF 'apic_enable_pic_extint_compat();' "$KERNEL_C" | tail -n1 | cut -d: -f1)"
timer_line="$(grep -nF 'apic_test_lapic_timer();' "$KERNEL_C" | tail -n1 | cut -d: -f1)"
rtc_line="$(grep -nF 'apic_test_rtc_gsi_delivery();' "$KERNEL_C" | tail -n1 | cut -d: -f1)"
nmi_line="$(grep -nF 'apic_enable_bsp_lint_nmis();' "$KERNEL_C" | tail -n1 | cut -d: -f1)"
[[ -n "$compat_line" && -n "$timer_line" && -n "$rtc_line" && -n "$nmi_line" ]] && \
    (( compat_line < timer_line && timer_line < rtc_line && rtc_line < nmi_line )) || {
    echo "APIC boot order must establish scheduler clock and RTC route before enabling BSP LINT NMIs" >&2
    exit 1
}

echo "ProsenjitOS: APIC ISR, scheduler timer handoff, spurious/EOI, guarded GSI route, and IOAPIC serialization contracts passed"


# The BSP must not inherit CR4.FSGSBASE from its bootloader. Until the
# complete FS/GS ABI exists, userspace must not be able to write live bases
# through FSGSBASE instructions.
for source in "$ROOT/boot/entry.asm" "$ROOT/boot/ap_trampoline.asm"; do
    grep -Fq 'and eax, 0xFFFEFFFF' "$source" || {
        echo "boot entry must clear CR4.FSGSBASE before enabling kernel execution: $source" >&2
        exit 1
    }
done

# Any future assembly CR4 writer must be explicitly audited and added to the
# allowlist above with its own FSGSBASE-clear check. Reject silent new writers.
while IFS= read -r source; do
    if grep -Eiq '(^|[[:space:]])mov[[:space:]]+cr4[[:space:]]*,' "$source"; then
        case "$source" in
            "$ROOT/boot/entry.asm"|"$ROOT/boot/ap_trampoline.asm") ;;
            *)
                echo "unreviewed CR4 writer bypasses the FSGSBASE boot invariant: $source" >&2
                exit 1
                ;;
        esac
    fi
done < <(find "$ROOT/boot" "$ROOT/kernel" -type f \( -name '*.asm' -o -name '*.s' -o -name '*.S' \) -print)

# FSGSBASE remains disabled on both BSP and AP entry paths. The kernel
# owns FS_BASE/GS_BASE via the centralized segment-state implementation.
for source in "$ROOT/boot/entry.asm" "$ROOT/boot/ap_trampoline.asm"; do
    grep -Fq 'and eax, 0xFFFEFFFF' "$source" || {
        echo "boot entry must clear CR4.FSGSBASE before kernel execution: $source" >&2
        exit 1
    }
done
while IFS= read -r source; do
    if grep -Eiq '(^|[[:space:]])mov[[:space:]]+cr4[[:space:]]*,' "$source"; then
        case "$source" in
            "$ROOT/boot/entry.asm"|"$ROOT/boot/ap_trampoline.asm") ;;
            *)
                echo "unreviewed CR4 writer bypasses the FSGSBASE boot invariant: $source" >&2
                exit 1
                ;;
        esac
    fi
done < <(find "$ROOT/boot" "$ROOT/kernel" -type f \( -name '*.asm' -o -name '*.s' -o -name '*.S' \) -print)

# First CPL3 launch uses a direct IRETQ path and must SWAPGS before leaving CPL0.
ENTRY_ASM="$ROOT/boot/entry.asm"
USER_ENTRY="$(sed -n '/^enter_user_mode:/,/^user_mode_exit_trampoline:/p' "$ENTRY_ASM")"
entry_swap="$(grep -nF 'swapgs' <<<"$USER_ENTRY" | head -n1 | cut -d: -f1)"
entry_iret="$(grep -nF 'iretq' <<<"$USER_ENTRY" | head -n1 | cut -d: -f1)"
[[ -n "$entry_swap" && -n "$entry_iret" ]] && (( entry_swap < entry_iret )) || {
    echo "initial user IRETQ must activate the user's GS base with SWAPGS" >&2
    exit 1
}

# Syscall entry/return, PIC timer entry/return and APIC vector entry/return
# all use the same kernel-GS ownership convention.
[[ "$(grep -Fc 'swapgs' <<<"$syscall_isr")" -ge 2 ]] || {
    echo "syscall CPL3 entry and selected-frame return must both SWAPGS" >&2
    exit 1
}
[[ "$(grep -Fc 'swapgs' <<<"$isr")" -ge 3 ]] || {
    echo "PIC timer ISR lacks SWAPGS at entry and both IRETQ return paths" >&2
    exit 1
}
[[ "$(grep -Fc 'swapgs' <<<"$APIC_ISR")" -ge 2 ]] || {
    echo "APIC ISR lacks SWAPGS entry/return handling" >&2
    exit 1
}

LAPIC_TIMER_ISR="$(sed -n '/^isr_apic_timer:/,/^isr32:/p' "$ASM")"
[[ -n "$LAPIC_TIMER_ISR" ]] || {
    echo "dedicated LAPIC scheduler timer ISR is missing" >&2
    exit 1
}
[[ "$(grep -Fc 'swapgs' <<<"$LAPIC_TIMER_ISR")" -ge 3 ]] || {
    echo "dedicated LAPIC timer must SWAPGS on CPL3 entry and both return paths" >&2
    exit 1
}
grep -Fq 'test qword [rbx + 144], 3' <<<"$LAPIC_TIMER_ISR" || {
    echo "dedicated LAPIC timer does not derive entry privilege from saved CS" >&2
    exit 1
}
grep -Fq 'test qword [rsp + 8], 3' <<<"$LAPIC_TIMER_ISR" || {
    echo "dedicated LAPIC timer does not derive return privilege from selected frame" >&2
    exit 1
}
grep -Fq 'mov esi, 2' <<<"$LAPIC_TIMER_ISR" || {
    echo "dedicated LAPIC timer does not pass USER frame kind to the scheduler" >&2
    exit 1
}
grep -Fq '.lapic_timer_frame_kind_ready:' <<<"$LAPIC_TIMER_ISR" || {
    echo "dedicated LAPIC timer USER frame-kind selection label is missing" >&2
    exit 1
}
grep -Fq 'lock inc qword [rel timer_user_to_user_preemptions]' <<<"$LAPIC_TIMER_ISR" || {
    echo "dedicated LAPIC timer does not count real CPL3-to-CPL3 handoffs" >&2
    exit 1
}
if grep -Fq 'jnz .lapic_timer_no_switch' <<<"$LAPIC_TIMER_ISR"; then
    echo "dedicated LAPIC timer still gates CPL3 frames off from scheduling" >&2
    exit 1
fi
PARANOID_ISR="$(sed -n '/^isr_common:/,/^; Read IA32_APIC_BASE/p' "$ASM")"
grep -Fq 'ISR_NO_ERROR 2' "$ASM" || {
    echo "NMI vector 2 must use the shared paranoid SWAPGS entry" >&2
    exit 1
}
if grep -Eq '^(global[[:space:]]+isr2|isr2):?$' "$ASM"; then
    echo "private vector-2 stub bypasses the shared paranoid SWAPGS entry" >&2
    exit 1
fi
grep -Fq 'cmp qword [rbx + 120], 2' <<<"$PARANOID_ISR" || {
    echo "shared paranoid entry lacks the dedicated lock-free vector-2 dispatch" >&2
    exit 1
}
for invariant in 'mov ecx, 0xC0000101' 'rdmsr' 'call nmi_dispatch' 'swapgs' '.isr_invalid_gs_halt'; do
    grep -Fq "$invariant" <<<"$PARANOID_ISR" || {
        echo "paranoid exception/NMI SWAPGS invariant missing: $invariant" >&2
        exit 1
    }
done

# FS/GS MSR access stays centralized in segment_state.c; assembly reads only
# IA32_GS_BASE for the paranoid transition-window decision.
while IFS= read -r source; do
    case "$source" in
        "$ROOT/kernel/segment_state.c"|"$ROOT/kernel/idt.asm"|"$ROOT/kernel/include/segment_state.h") ;;
        *)
            echo "unreviewed FS/GS MSR access outside segment-state/entry ABI: $source" >&2
            exit 1
            ;;
    esac
done < <(grep -ERil --include='*.c' --include='*.h' --include='*.asm' --include='*.s' --include='*.S' \
    'IA32_(FS|GS|KERNEL_GS)_BASE|0x[cC]000010[012]' "$ROOT/boot" "$ROOT/kernel")

# All scheduler publication sites switch the thread-owned FS/GS pair while
# holding scheduler_queue_lock; idle/park handoffs detach it before clearing
# the CPU's current-thread owner.
grep -Fq 'pros_segment_state_switch(prev, next)' "$THREAD_C" || {
    echo "scheduler does not save/restore per-thread FS/GS state" >&2
    exit 1
}
grep -Fq 'pros_segment_state_detach_current(prev)' "$THREAD_C" || {
    echo "scheduler idle/park path does not clear user FS/GS bases" >&2
    exit 1
}
reset_count="$(grep -Fc 'cpu->current_thread = 0u;' "$THREAD_C")"
detach_count="$(grep -Fc 'pros_segment_state_detach_current(prev)' "$THREAD_C")"
[[ "$reset_count" == "$detach_count" ]] || {
    echo "every scheduler current-thread idle/park reset must detach FS/GS first (resets=$reset_count detaches=$detach_count)" >&2
    exit 1
}
THREAD_EXIT_BLOCK="$(sed -n '/^void thread_bootstrap(/,/^extern void thread_start_trampoline/p' "$THREAD_C")"
exit_detach_line="$(grep -nF 'pros_segment_state_detach_current(thread)' <<<"$THREAD_EXIT_BLOCK" | head -n1 | cut -d: -f1)"
exit_clear_line="$(grep -nF 'thread_set_current_local(0)' <<<"$THREAD_EXIT_BLOCK" | head -n1 | cut -d: -f1)"
[[ -n "$exit_detach_line" && -n "$exit_clear_line" ]] && (( exit_detach_line < exit_clear_line )) || {
    echo "thread exit must detach per-thread FS/GS before clearing the CPU owner" >&2
    exit 1
}
grep -Fq 'pros_segment_state_init_cpu(bsp)' "$KERNEL_C" || {
    echo "BSP does not install its per-CPU kernel GS base" >&2
    exit 1
}
grep -Fq 'pros_segment_state_init_cpu(cpu)' "$KERNEL_C" || {
    echo "AP C-entry does not install the executing AP's per-CPU kernel GS base" >&2
    exit 1
}
grep -Fq 'pros_segment_state_selftest(bsp)' "$KERNEL_C" || {
    echo "BSP runtime SWAPGS/NMI self-test is missing" >&2
    exit 1
}
grep -Fq 'pros_segment_state_thread_switch_selftest()' "$KERNEL_C" || {
    echo "hardware FS/GS thread-switch self-test is missing" >&2
    exit 1
}
grep -Fq 'pros_segment_state_test_reset' "$ROOT/tests/segment_state_test.c" || {
    echo "host FS/GS MSR backend tests are missing" >&2
    exit 1
}

# The host-side paranoid GS policy oracle must remain free of privileged ops.
if grep -Eiq '(^|[^[:alnum:]_])(asm|__asm__)([^[:alnum:]_]|$)' \
    "$ROOT/kernel/include/gs_transition_policy.h" \
    "$ROOT/tests/gs_transition_policy_test.c"; then
    echo "GS transition policy host model must not execute privileged instructions" >&2
    exit 1
fi

echo "ProsenjitOS: per-CPU GS ownership, SWAPGS syscall/timer/APIC/NMI entry/exit, and FS/GS scheduler contracts passed"

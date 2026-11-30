#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
THREAD_H="$ROOT/kernel/include/thread.h"
THREAD_C="$ROOT/kernel/thread.c"
PROCESS_C="$ROOT/kernel/process.c"
PROCESS_H="$ROOT/kernel/include/process.h"
ADDRESS_C="$ROOT/kernel/address_space.c"
ADDRESS_H="$ROOT/kernel/include/address_space.h"
IDT_ASM="$ROOT/kernel/idt.asm"
ENTRY_ASM="$ROOT/boot/entry.asm"
KERNEL_C="$ROOT/kernel/kernel.c"
for file in "$THREAD_H" "$THREAD_C" "$PROCESS_C" "$PROCESS_H" "$ADDRESS_C" "$ADDRESS_H" "$IDT_ASM" "$ENTRY_ASM" "$KERNEL_C"; do
    [[ -f "$file" ]] || { echo "missing scheduler/frame dependency: $file" >&2; exit 1; }
done

# C and assembly share one 15-GPR + IRET-tail frame ABI.
for invariant in \
    'PROS_INTERRUPT_FRAME_KERNEL = 1' \
    'PROS_INTERRUPT_FRAME_USER = 2' \
    'PROS_INTERRUPT_FRAME_USER_IST = 3' \
    'offsetof(struct pros_interrupt_frame, rip) == 120' \
    'offsetof(struct pros_interrupt_frame, user_rsp) == 144' \
    'sizeof(struct pros_interrupt_frame) == 160'; do
    grep -Fq "$invariant" "$THREAD_H" || {
        echo "interrupt-frame ABI declaration missing: $invariant" >&2
        exit 1
    }
done

# A user frame is validated and fully constructed before thread publication.
user_init="$(sed -n '/^int thread_init_user(/,/^int thread_spawn_process_rollback_preflight(/p' "$THREAD_C")"
for invariant in \
    'address_space_translate_user(&process->address_space, entry' \
    '!(flags & PROSENJIT_PAGE_USER)' \
    '(flags & PROSENJIT_PAGE_NX) != 0' \
    'frame.rip = entry;' \
    'frame.cs = 0x1Bu;' \
    'frame.rflags = 0x2u;' \
    'frame.user_rsp = user_rsp;' \
    'frame.user_ss = 0x23u'; do
    grep -Fq "$invariant" <<<"$user_init" || {
        echo "initial CPL3 frame construction invariant missing: $invariant" >&2
        exit 1
    }
done
thread_init_body="$(sed -n '/^static int thread_initialize(/,/^int thread_init(/p' "$THREAD_C")"
awk '
    /thread->user_interrupt_frame_storage = \*user_frame;/ { frame = NR }
    /thread_registry_slots\[thread->kernel_stack_slot\] = thread;/ { slot = NR }
    /thread_registry = thread;/ { publish = NR }
    END { if (!frame || !slot || !publish || !(frame < slot && slot < publish)) exit 1 }
' <<<"$thread_init_body" || {
    echo "initial CPL3 frame must be stored before thread registry publication" >&2
    exit 1
}

# Spawn publication must follow ELF admission and complete thread/frame setup.
spawn_body="$(sed -n '/^static int process_spawn_internal(/,/^int process_spawn(/p' "$PROCESS_C")"
grep -Fq 'uint64_t irq_flags = process_irq_save();' <<<"$spawn_body"
grep -Fq 'process_irq_restore(irq_flags);' <<<"$spawn_body"
awk '
    /pros_elf_load_with_args\(/ { elf = NR }
    /thread_init_user\(/ { user_thread = NR }
    /process_register\(child\)/ { process_publish = NR }
    /child->state = PROS_PROCESS_READY;/ { ready = NR }
    /thread_enqueue\(thread\)/ { enqueue = NR }
    END {
        if (!(elf && user_thread && process_publish && ready && enqueue &&
              elf < user_thread && user_thread < process_publish &&
              process_publish < ready && ready < enqueue)) exit 1
    }
' <<<"$spawn_body" || {
    echo "spawn must load ELF, construct CPL3 frame, publish process, then enqueue thread" >&2
    exit 1
}

# TSS RSP0 is a shared assembly/C contract and uses the architectural offset.
grep -Fq 'mov [tss64 + 4], rdi' "$ENTRY_ASM"
grep -Fq 'mov rax, [tss64 + 4]' "$ENTRY_ASM"
grep -Fq 'return cpu_set_kernel_stack(top);' "$THREAD_C"
grep -Fq 'thread_kernel_stack_valid(thread)' "$THREAD_C"

# IDT privilege/IST routing and syscall frame-kind dispatch must agree.
grep -Fq 'idt_set_gate(2, handlers[2], 1)' "$KERNEL_C"
grep -Fq 'idt_set_gate(8, handlers[8], 2)' "$KERNEL_C"
grep -Fq 'idt_set_gate(14, handlers[14], 3)' "$KERNEL_C"
grep -Fq 'idt_set_gate(128, isr128, 0)' "$KERNEL_C"
syscall_body="$(sed -n '/^isr128:/,/^isr32:/p' "$IDT_ASM")"
grep -Fq 'lea rsi, [rbx + 120]' <<<"$syscall_body"
grep -Fq 'test qword [rbx + 128], 3' <<<"$syscall_body"
grep -Fq 'mov esi, 2' <<<"$syscall_body"
grep -Fq 'call thread_schedule_interrupt' <<<"$syscall_body"
grep -Fq 'jnz .timer_no_switch' "$IDT_ASM"

# IST-origin returns must construct the extra RSP/SS tail for a CPL0 target.
grep -Fq 'thread_make_ist_kernel_frame(next, 0)' "$THREAD_C"
grep -Fq 'frame->user_rsp = resume_rsp;' "$THREAD_C"
grep -Fq 'frame->user_ss = resume_ss;' "$THREAD_C"
grep -Fq 'thread_capture_interrupt_frame(' "$THREAD_C"
grep -Fq 'thread_interrupt_frame_storage_valid(it)' "$THREAD_C"
grep -Fq 'thread_registry_contains(prev)' "$THREAD_C"
grep -Fq 'rejected_frame_pointer' "$THREAD_C"
grep -Fq 'rejected_frame_kind' "$THREAD_C"
grep -Fq '&probe.user_interrupt_frame_storage' "$THREAD_C"
grep -Fq 'thread_interrupt_frame_valid(current_frame, effective_frame_kind)' "$THREAD_C"
grep -Fq 'thread_invalid_frame_cleanup(next)' "$THREAD_C"
grep -Fq 'thread_invalid_frame_cleanup(&probe) != 0' "$THREAD_C"
grep -Fq 'thread_entry_is_user_address(entry) != (user_frame != 0)' "$THREAD_C"
grep -Fq 'thread_entry_is_user_address(next->entry)' "$THREAD_C"
grep -Fq 'cooperative_schedule_rc != 0' "$THREAD_C"
grep -Fq 'A malformed USER frame must therefore cancel its still-linked' "$THREAD_C"
grep -Fq 'thread_interrupt_frame_valid(' "$THREAD_C"
grep -Fq '(enum pros_interrupt_frame_kind)next->interrupt_frame_kind' "$THREAD_C"
grep -Fq 'thread_activate_kernel_stack(next)' "$THREAD_C"
grep -Fq 'thread_restore_kernel_stack(prev)' "$THREAD_C"

# These runtime markers are emitted only after the corresponding QEMU tests pass.
for marker in \
    'scheduler test frames use owning kernel stacks' \
    'thread registry and saved-frame provenance self-test passed' \
    'interrupt-frame scheduler save/restore test passed' \
    'TSS RSP0 follows interrupt-frame scheduler switches passed' \
    'TSS RSP0 rollback after failed CR3 switch passed' \
    'scheduler-created native user process launch passed' \
    'native spawn exit/wait/reap transaction passed' \
    'CPL3 user-fault exit/wait/reap transaction passed'; do
    grep -Fq "$marker" "$KERNEL_C" || {
        echo "scheduler/frame runtime regression marker missing: $marker" >&2
        exit 1
    }
done

grep -Fq '((uintptr_t)init_thread.kernel_stack_base + 256u)' "$KERNEL_C"
grep -Fq '((uintptr_t)worker_thread.kernel_stack_base + 512u)' "$KERNEL_C"

echo "ProsenjitOS: scheduler and interrupt-frame cross-file lifecycle invariants passed"

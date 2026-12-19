#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ASM="$ROOT/kernel/idt.asm"
[[ -f "$ASM" ]] || { echo "missing $ASM" >&2; exit 1; }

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
eoi="$(line_of 'call pic_eoi_irq')"
schedule="$(line_of 'call thread_schedule_interrupt')"
frame_kind="$(line_of 'mov esi, 1')"
user_cpl="$(line_of 'test qword [rbx + 144], 3')"
user_preempt_gate="$(line_of 'jnz .timer_no_switch')"
frame_kind_test="$(grep -nF 'test qword [rbx + 144], 3' <<<"$isr" | tail -n1 | cut -d: -f1)"
compare="$(line_of 'cmp rax, rdx')"
(( user_cpl < user_preempt_gate && user_preempt_gate < frame_kind &&
   frame_kind < frame_kind_test && frame_kind_test < schedule )) || {
    echo "timer entry does not gate CPL3 preemption before scheduler handoff" >&2
    exit 1
}

syscall_isr="$(sed -n '/^isr128:/,/^isr32:/p' "$ASM")"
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

alignment_count="$(grep -Fc 'and rsp, -16' <<<"$isr")"
[[ "$alignment_count" -eq 4 ]] || {
    echo "expected four explicitly aligned C-call sites in ISR32; found $alignment_count" >&2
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
assert_aligned_call_and_restore pic_eoi_irq
assert_aligned_call_and_restore thread_schedule_interrupt

eoi_count="$(grep -Fc 'call pic_eoi_irq' <<<"$isr")"
[[ "$eoi_count" -eq 1 ]] || {
    echo "expected exactly one early PIC IRQ EOI in ISR32; found $eoi_count" >&2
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
# saved thread frames start at RAX; 64-bit IRETQ always consumes the five-word
# RIP/CS/RFLAGS/RSP/SS tail, including same-CPL returns.
switched_block="$(sed -n '/^\.timer_restore_switched:/,/^%macro ISR_NO_ERROR/p' <<<"$isr")"
[[ -n "$switched_block" ]] || {
    echo "switched-frame restore block not found" >&2
    exit 1
}
if grep -Fq 'add rsp, 16' <<<"$switched_block"; then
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

# The optional PS/2 keyboard vector must preserve every GPR and use a
# separately aligned C-call stack before returning through IRETQ.
keyboard_isr="$(sed -n '/^isr33:/,/^idt_load:/p' "$ASM")"
[[ -n "$keyboard_isr" ]] || {
    echo "PS/2 keyboard ISR33 block not found" >&2
    exit 1
}
keyboard_line() {
    local pattern="$1"
    local line
    line="$(grep -nFm1 "$pattern" <<<"$keyboard_isr" | cut -d: -f1)"
    [[ -n "$line" ]] || {
        echo "missing ISR33 invariant: $pattern" >&2
        exit 1
    }
    printf '%s\n' "$line"
}
keyboard_cli="$(keyboard_line 'cli')"
keyboard_save="$(keyboard_line 'mov rbx, rsp')"
keyboard_align="$(keyboard_line 'and rsp, -16')"
keyboard_call="$(keyboard_line 'call pros_ps2_keyboard_irq')"
keyboard_restore="$(keyboard_line 'mov rsp, rbx')"
keyboard_iret="$(keyboard_line 'iretq')"
(( keyboard_cli < keyboard_save && keyboard_save < keyboard_align &&
   keyboard_align < keyboard_call && keyboard_call < keyboard_restore &&
   keyboard_restore < keyboard_iret )) || {
    echo "PS/2 ISR33 call/restore ordering is invalid" >&2
    exit 1
}
for reg in r15 r14 r13 r12 r11 r10 r9 r8 rbp rdi rsi rdx rcx rbx rax; do
    grep -Fq "push $reg" <<<"$keyboard_isr" || {
        echo "PS/2 ISR33 does not preserve $reg" >&2
        exit 1
    }
    grep -Fq "pop $reg" <<<"$keyboard_isr" || {
        echo "PS/2 ISR33 does not restore $reg" >&2
        exit 1
    }
done
[[ "$(grep -Ec '^[[:space:]]*call[[:space:]]' <<<"$keyboard_isr")" -eq 1 ]] || {
    echo "PS/2 ISR33 must make exactly one C call" >&2
    exit 1
}
! grep -Eq '^[[:space:]]*sti([[:space:]]|$)' <<<"$keyboard_isr" || {
    echo "PS/2 ISR33 must restore interrupt state only through IRETQ" >&2
    exit 1
}
grep -Fq 'idt_set_gate(33, isr33, 0)' "$ROOT/kernel/kernel.c" || {
    echo "PS/2 IRQ1 vector is not installed in the IDT" >&2
    exit 1
}
grep -Fq 'pic_enable_irq(1u)' "$ROOT/kernel/input.c" || {
    echo "PS/2 keyboard initialization does not enable IRQ1 after ACK" >&2
    exit 1
}
grep -Fq 'pic_eoi_irq(1u);' "$ROOT/kernel/input.c" || {
    echo "PS/2 IRQ handler does not acknowledge IRQ1 through the shared PIC EOI API" >&2
    exit 1
}
grep -Fq 'pic_read_isr(0x20u)' "$ROOT/kernel/pic.c" || {
    echo "PIC IRQ7 path does not inspect the master in-service register" >&2
    exit 1
}
grep -Fq 'pic_read_isr(0xA0u)' "$ROOT/kernel/pic.c" || {
    echo "PIC IRQ15 path does not inspect the slave in-service register" >&2
    exit 1
}
grep -Fq 'PIC_EOI_ACTION_MASTER_ONLY' "$ROOT/kernel/pic.c" || {
    echo "PIC IRQ15 spurious path does not restrict EOI to the master" >&2
    exit 1
}
grep -Fq 'pic_out8(0x21, 0xFEu)' "$ROOT/kernel/pic.c" || {
    echo "PIC initialization must mask every master IRQ except PIT IRQ0" >&2
    exit 1
}
echo "ProsenjitOS: PS/2 keyboard IRQ assembly and PIC routing invariants passed"

echo "ProsenjitOS: timer IRQ assembly source invariants passed"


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
    'return frame->cs == 0x08u' \
    'frame->cs == 0x1Bu' \
    'frame->user_ss == 0x23u' \
    'frame->user_rsp < 0x0000800000000000ULL' \
    'thread_interrupt_frame_valid(current_frame, frame_kind)' \
    'thread_interrupt_frame_valid(' \
    'next->interrupt_frame_kind != PROS_INTERRUPT_FRAME_NONE' \
    'thread->interrupt_frame_kind != PROS_INTERRUPT_FRAME_USER' \
    'thread->interrupt_frame, PROS_INTERRUPT_FRAME_USER)' \
    'thread_capture_interrupt_frame(' \
    'destination[i] = source[i]' \
    'return &thread->user_interrupt_frame_storage' \
    'const uint64_t frame_size = sizeof(struct pros_interrupt_frame);' \
    'uint64_t frame_size = sizeof(struct pros_interrupt_frame);' \
    'const size_t kernel_frame_size = sizeof(struct pros_interrupt_frame);' \
    'frame->user_rsp = first_run_stack_top;' \
    'frame->user_ss = 0x10u;' \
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

# A blocked syscall continuation must be repaired before READY publication and
# run-queue visibility. Clear wait ownership only after enqueue succeeds.
wake_impl="$(sed -n '/^int thread_wake(/,/^}/p' "$THREAD_C")"
[[ -n "$wake_impl" ]] || {
    echo "thread_wake implementation not found" >&2
    exit 1
}
awk '
    /thread->interrupt_frame->rax = blocked_syscall/ { frame_rax = NR }
    /thread->interrupt_frame->rip = original_rip - 2u/ { frame_rip = NR }
    /thread->state = PROS_THREAD_READY/ { ready = NR }
    /thread_enqueue\(thread\)/ { enqueue = NR }
    /thread->blocked_syscall = 0/ { clear_syscall = NR }
    /thread->wait_channel = 0/ { clear_waiter = NR }
    END {
        if (!frame_rax || !frame_rip || !ready || !enqueue ||
            !clear_syscall || !clear_waiter ||
            !(frame_rax < frame_rip && frame_rip < ready &&
              ready < enqueue && enqueue < clear_syscall &&
              clear_syscall < clear_waiter)) {
            print "thread_wake must repair the saved syscall frame before READY/enqueue and clear wait ownership only after enqueue" > "/dev/stderr"
            exit 1
        }
    }
' <<<"$wake_impl" || exit 1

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

# IPC receiver resume metadata and object pins must survive handle close while blocked.
SYSCALL_C="$ROOT/kernel/syscall.c"
OBJECT_C="$ROOT/kernel/object.c"
THREAD_C="$ROOT/kernel/thread.c"
ipc_receive_block="$(sed -n '/case PROSENJIT_SYS_IPC_RECEIVE:/,/case PROSENJIT_SYS_USER_TEST_COMPLETE:/p' "$SYSCALL_C")"
[[ -n "$ipc_receive_block" ]] || {
    echo "IPC receive implementation section not found" >&2
    exit 1
}
for invariant in \
    'handle_acquire(&process->handles,handle,PROSENJIT_CAP_READ,PROS_OBJECT_IPC,&object,0)' \
    'current->blocked_object=object' \
    'ipc_channel_wait((struct pros_ipc_channel *)current->blocked_object,current)' \
    'syscall_take_ipc_retry_pin(current, &object)' \
    'struct pros_object *resume_pin = current ? current->blocked_object : 0' \
    'resume_pin != object' \
    'syscall_release_ipc_resume_pin(current, resume_pin)'; do
    grep -Fq "$invariant" <<<"$ipc_receive_block" || {
        echo "missing IPC object lifetime invariant: $invariant" >&2
        exit 1
    }
done
awk '
    /current->blocked_object=object/ { pin_publish = NR }
    /ipc_channel_wait\(/ { wait_register = NR }
    /syscall_take_ipc_retry_pin\(current, &object\)/ { pin_reclaim = NR; reclaim_count++ }
    END {
        if (!pin_publish || !wait_register || !pin_reclaim || reclaim_count < 1 ||
            !(pin_publish < wait_register && wait_register < pin_reclaim)) {
            print "IPC wait must publish the retained object before waiter registration and transfer/reclaim it on retry" > "/dev/stderr"
            exit 1
        }
    }
' <<<"$ipc_receive_block" || exit 1

# EALREADY retry must validate and transfer the exact retained IPC pin.
retry_pin_helper="$(sed -n '/^static int syscall_take_ipc_retry_pin(/,/^}/p' "$SYSCALL_C")"
[[ -n "$retry_pin_helper" ]] || {
    echo "checked IPC EALREADY retry-pin helper is missing" >&2
    exit 1
}
for invariant in \
    'thread->blocked_object->type != PROS_OBJECT_IPC' \
    'thread->wait_channel' \
    'thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE' \
    '*object = thread->blocked_object' \
    'thread->blocked_object = 0' \
    'thread->blocked_syscall = 0u'; do
    grep -Fq "$invariant" <<<"$retry_pin_helper" || {
        echo "IPC EALREADY retry helper lacks invariant: $invariant" >&2
        exit 1
    }
done
grep -Fq 'syscall_take_ipc_retry_pin(&retry_pin_probe, &retry_pin_out)' "$SYSCALL_C" || {
    echo "syscall selftest does not exercise EALREADY retry-pin transfer" >&2
    exit 1
}

# A resumed receive keeps its old object pin through capability lookup, then
# verifies that the handle still resolves to that exact object before dropping
# the old pin. The checked helper must preserve the slot when release fails.
resume_release_helper="$(sed -n '/^static int syscall_release_ipc_resume_pin(/,/^}/p' "$SYSCALL_C")"
[[ -n "$resume_release_helper" ]] || {
    echo "checked IPC continuation-pin release helper is missing" >&2
    exit 1
}
for invariant in \
    'thread->blocked_object = 0;' \
    'object_release(pin)' \
    'thread->blocked_object = pin;'; do
    grep -Fq "$invariant" <<<"$resume_release_helper" || {
        echo "checked IPC continuation-pin release helper lacks invariant: $invariant" >&2
        exit 1
    }
done
awk '
    index($0, "syscall_release_ipc_resume_pin(") { helper_line = NR }
    helper_line && NR <= helper_line + 3 && /current,[[:space:]]*current->blocked_object/ {
        found = 1
    }
    END { exit !found }
' "$SYSCALL_C" || {
    echo "IPC waiter-registration failure does not preserve its pin on release failure" >&2
    exit 1
}
# The syscall-level receive path must publish the continuation before it
# registers the waiter, and only return the internal block sentinel after a
# successful waiter registration. This is a source-order guard, not a runtime
# proof of the full CPL3 receive/wakeup/IRETQ interleaving.
awk '
    /current->blocked_syscall=PROSENJIT_SYS_IPC_RECEIVE/ { continuation = NR }
    /ipc_channel_wait\(/ { waiter = NR }
    /registers\[0\]=PROSENJIT_SYSCALL_INTERNAL_BLOCK/ { block_return = NR }
    END {
        if (!continuation || !waiter || !block_return ||
            !(continuation < waiter && waiter < block_return)) {
            print "IPC receive must publish syscall continuation before waiter registration and block return" > "/dev/stderr"
            exit 1
        }
    }
' <<<"$ipc_receive_block" || exit 1

grep -Fq 'if (wait_rc!=PROSENJIT_IPC_OK)' <<<"$ipc_receive_block" || {
    echo "IPC receive does not fail closed when waiter registration fails" >&2
    exit 1
}
grep -Fq 'registers[0]=PROSENJIT_SYSCALL_INTERNAL_BLOCK; return;' <<<"$ipc_receive_block" || {
    echo "IPC receive does not use the internal scheduler block sentinel" >&2
    exit 1
}

grep -Fq 'if (wait_rc==PROSENJIT_IPC_EALREADY)' <<<"$ipc_receive_block" || {
    echo "IPC retry path does not handle a message arriving before waiter registration" >&2
    exit 1
}
grep -Fq 'syscall_take_ipc_retry_pin(current, &object)' <<<"$ipc_receive_block" || {
    echo "IPC early-message retry does not transfer the retained pin back through the checked helper" >&2
    exit 1
}
resume_lookup="$(grep -nF 'struct pros_object *resume_pin = current ? current->blocked_object : 0' <<<"$ipc_receive_block" | cut -d: -f1)"
resume_acquire="$(grep -nF 'handle_acquire(&process->handles,handle,PROSENJIT_CAP_READ,PROS_OBJECT_IPC,&object,0)' <<<"$ipc_receive_block" | tail -n1 | cut -d: -f1)"
resume_compare="$(grep -nF 'if (resume_pin != object)' <<<"$ipc_receive_block" | cut -d: -f1)"
resume_release="$(grep -nF 'syscall_release_ipc_resume_pin(current, resume_pin)' <<<"$ipc_receive_block" | tail -n1 | cut -d: -f1)"
[[ -n "$resume_lookup" && -n "$resume_acquire" && -n "$resume_compare" && -n "$resume_release" ]] && \
   (( resume_lookup < resume_acquire && resume_acquire < resume_compare && resume_compare < resume_release )) || {
    echo "IPC resume must retain and identity-check its original channel through handle reacquisition" >&2
    exit 1
}
resume_pin_release_helper="$(sed -n '/^static int syscall_release_ipc_resume_pin(/,/^}/p' "$SYSCALL_C")"
[[ -n "$resume_pin_release_helper" ]] || {
    echo "checked IPC resume-pin release helper is missing" >&2
    exit 1
}
for invariant in \
    'thread->blocked_object = 0;' \
    'thread->blocked_object = pin;' \
    'object_release(pin) != 0'; do
    grep -Fq "$invariant" <<<"$resume_pin_release_helper" || {
        echo "IPC resume-pin release helper lacks invariant: $invariant" >&2
        exit 1
    }
done
grep -Fq 'syscall_release_ipc_resume_pin(current, resume_pin)' <<<"$ipc_receive_block" || {
    echo "IPC resume error paths do not use checked retained-pin release" >&2
    exit 1
}

grep -Fq 'object_release(thread->blocked_object)' "$THREAD_C" || {
    echo "thread termination/reap does not release its retained IPC object" >&2
    exit 1
}
grep -Fq '!thread->wait_channel' "$THREAD_C" || {
    echo "IPC teardown does not reject an orphaned retained-object pin" >&2
    exit 1
}
grep -Fq 'thread->blocked_syscall != PROSENJIT_SYS_IPC_RECEIVE' "$THREAD_C" || {
    echo "IPC teardown does not validate blocked syscall ownership" >&2
    exit 1
}
grep -Fq 'IPC orphan waiter metadata preflight regression passed' "$ROOT/kernel/kernel.c" || {
    echo "runtime IPC orphan-waiter metadata regression is missing" >&2
    exit 1
}
grep -Fq 'int handle_acquire(' "$OBJECT_C" || {
    echo "synchronized handle acquire API is missing" >&2
    exit 1
}
grep -Fq 'handle_table_lock(table)' "$OBJECT_C" || {
    echo "handle table operations are not serialized" >&2
    exit 1
}
if grep -Fq 'process->handles.entries[slot]' "$SYSCALL_C"; then
    echo "syscall path still dereferences raw handle-table entries" >&2
    exit 1
fi

IPC_C="$ROOT/kernel/ipc.c"
KERNEL_C="$ROOT/kernel/kernel.c"
grep -Fq 'IPC stale-frame wake deferred until USER-frame publication passed' "$KERNEL_C" || {
    echo "IPC deferred-wakeup unit regression is missing" >&2
    exit 1
}
grep -Fq 'init_thread.user_interrupt_frame_storage' "$KERNEL_C" || {
    echo "IPC wake regression does not use thread-owned USER-frame storage" >&2
    exit 1
}
if grep -Eq 'scheduler_(init|worker)_frame|thread_schedule_interrupt\\([^;]*PROS_INTERRUPT_FRAME_USER' "$KERNEL_C"; then
    echo "boot self-test must not fabricate active interrupt frames for scheduler handoff" >&2
    exit 1
fi
grep -Fq 'channel->waiter_count == 0 || channel->count == 0' "$IPC_C" || {
    echo "IPC wakeup can resume a receiver without a queued message" >&2
    exit 1
}
grep -Fq 'ipc_channel_wake_one(' "$THREAD_C" || {
    echo "scheduler does not retry an early IPC wake after frame publication" >&2
    exit 1
}
grep -Fq 'if (prev && prev->state == PROS_THREAD_RUNNING)' "$THREAD_C" || {
    echo "scheduler may enqueue an IPC-woken predecessor twice" >&2
    exit 1
}
frame_store="$(grep -nF 'prev->interrupt_frame = thread_capture_interrupt_frame(' "$THREAD_C" | head -n1 | cut -d: -f1)"
pending_wake="$(grep -nF 'ipc_channel_wake_one(' "$THREAD_C" | head -n1 | cut -d: -f1)"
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

echo "ProsenjitOS: typed CPL0/CPL3 frame ABI and IPC wakeup source invariants passed"
echo "ProsenjitOS: NMI/double-fault/page-fault IST assignments passed"

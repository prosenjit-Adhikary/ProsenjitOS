#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
HW="$ROOT/kernel/apic_hw.c"
POLICY="$ROOT/kernel/apic.c"
KERNEL="$ROOT/kernel/kernel.c"
PREPARE="$ROOT/kernel/include/ap_cpu_prepare.h"
STARTUP="$ROOT/kernel/ap_startup.c"

probe="$(sed -n '/^int pros_apic_probe_lapic(/,/^void pros_apic_unmap_lapic/p' "$HW")"
for token in \
    'pros_apic_read_base_msr' \
    'pros_apic_decode_base_msr' \
    'paging_map_mmio_region(base.physical_base, 0x1000u' \
    'registers[0x020u / 4u]' \
    'registers[0x030u / 4u]' \
    'pros_apic_validate_lapic_admission' \
    'paging_unmap_mmio_region(mapped, 0x1000u)'; do
    grep -Fq "$token" <<<"$probe" || {
        echo "::error::LAPIC admission probe is missing: $token" >&2
        exit 1
    }
done
if grep -Eq 'pros_apic_write_base_msr|pros_apic_lapic_initialize|registers\[[^]]+\][[:space:]]*=' <<<"$probe"; then
    echo "::error::LAPIC admission probe must not write MSR or LAPIC registers" >&2
    exit 1
fi

admission="$(sed -n '/^int pros_apic_validate_lapic_admission(/,/^}/p' "$POLICY")"
for token in 'base->globally_enabled' 'base->x2apic_enabled' 'base->is_bsp' \
             'madt_lapic_address != base->physical_base' \
             'lapic->apic_id != expected_bsp_apic_id'; do
    grep -Fq "$token" <<<"$admission" || {
        echo "::error::LAPIC admission policy is missing: $token" >&2
        exit 1
    }
done

ipi="$(sed -n '/^int pros_apic_send_ipi_with_ops(/,$p' "$POLICY")"
grep -Fq 'apic_wait_icr_idle(io, poll_limit)' <<<"$ipi"
grep -Fq 'destination_apic_id == 0xFFu' <<<"$ipi"
grep -Fq 'PROS_APIC_EAMBIGUOUS' <<<"$ipi"
high_line="$(grep -nF 'PROS_APIC_ICR_HIGH_OFFSET,' <<<"$ipi" | head -n1 | cut -d: -f1)"
low_line="$(grep -nF 'PROS_APIC_ICR_LOW_OFFSET,' <<<"$ipi" | tail -n1 | cut -d: -f1)"
[[ -n "$high_line" && -n "$low_line" && "$high_line" -lt "$low_line" ]] || {
    echo "::error::xAPIC ICR destination-high must be written before command-low" >&2
    exit 1
}

wrapper="$(sed -n '/^int pros_apic_send_ipi(/,/^}/p' "$HW")"
grep -Fq 'interrupts_disabled()' <<<"$wrapper"
grep -Fq 'lapic_icr_lock_acquire()' <<<"$wrapper"
grep -Fq 'lapic_icr_lock_release()' <<<"$wrapper"

grep -Fq 'pros_apic_probe_lapic(' "$KERNEL"
grep -Fq 'retaining PIC/PIT scheduler clock' "$KERNEL"

# The BSP probe remains strictly read-only. Production IPI sends are allowed
# only through the bounded, physical-unicast INIT/SIPI adapters.
init_adapter="$(sed -n '/^static int kernel_ap_startup_send_init(/,/^}/p' "$KERNEL")"
sipi_adapter="$(sed -n '/^static int kernel_ap_startup_send_sipi(/,/^}/p' "$KERNEL")"
startup="$(sed -n '/^static int kernel_ap_startup_all(/,/^}/p' "$KERNEL")"
entry="$(sed -n '/^void pros_ap_kernel_entry(/,/^}/p' "$KERNEL")"
ready_idle="$(sed -n '/^void kernel_ap_ready_idle_entry(/,/^}/p' "$KERNEL")"
bootstrap_handoff="$(sed -n '/^void kernel_ap_idle_on_bootstrap_stack(/,/^}/p' "$KERNEL")"
grep -Fq 'pros_ap_startup_mailbox_validate(' <<<"$entry"
grep -Fq 'cpu->online, __ATOMIC_ACQUIRE) != 0u' <<<"$entry"
grep -Fq 'cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u' <<<"$entry"
if grep -Eq 'pros_cpu_runtime_mark_ready|PROS_AP_STARTUP_STATE_READY|pros_cpu_runtime_mark_online|cpu->online, *1u' <<<"$entry"; then
    echo "::error::AP C-entry must defer READY and must not publish ONLINE." >&2
    exit 1
fi
grep -Fq '__atomic_store_n(&cpu->ipi_ready, 1u, __ATOMIC_RELEASE)' <<<"$entry"
grep -Fq 'pros_apic_lapic_timer_start_periodic(' <<<"$entry"
grep -Fq 'kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)' <<<"$entry"
grep -Fq 'call kernel_ap_ready_idle_entry' <<<"$bootstrap_handoff"
grep -Fq 'movq %2, %%rsi' <<<"$bootstrap_handoff"
grep -Fq 'movq %1, %%rdi' <<<"$bootstrap_handoff"
grep -Fq 'movq %0, %%rsp' <<<"$bootstrap_handoff"
# Stack bounds live in the shared validator used by both AP preparation and
# the final bootstrap-stack handoff; keep the source contract on that helper.
grep -Fq 'pros_ap_cpu_bootstrap_stack_top_valid(top)' <<<"$bootstrap_handoff"
validator="$(sed -n '/^static inline int pros_ap_cpu_bootstrap_stack_top_valid(/,/^}/p' "$PREPARE")"
for token in 'PROS_AP_CPU_PREPARE_LOW_BASE' \
             'PROS_AP_CPU_BOOTSTRAP_STACK_BYTES' \
             'PROS_AP_CPU_PREPARE_LOW_LIMIT' '(top & 0xFULL) == 0u'; do
    grep -Fq "$token" <<<"$validator"
done
grep -Fq 'serial_write_hex64_line("ProsenjitOS: AP bootstrap stack validated; top=", top, "\n")' <<<"$bootstrap_handoff"
grep -Fq 'serial_write("ProsenjitOS: AP bootstrap stack rejected; top=")' <<<"$bootstrap_handoff"
if grep -Fq '0xFFFF800000000000ULL' <<<"$bootstrap_handoff"; then
    echo "::error::AP bootstrap handoff must accept the validated low identity stack range" >&2
    exit 1
fi
# The first periodic timer/EOI must be observed in C-entry before stack handoff.
grep -Fq 'periodic_ticks_before' <<<"$entry"
grep -Fq 'periodic_eoi_before' <<<"$entry"
grep -Fq 'periodic_timer_delivered' <<<"$entry"
grep -Fq 'kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)' <<<"$entry"

# Final-stack READY publication consumes the C-entry proof; it does not add
# another timed wait that can race the BSP's READY deadline.
grep -Fq '__atomic_load_n(&cpu->timer_local_tick_count, __ATOMIC_ACQUIRE) < 2u' <<<"$ready_idle"
grep -Fq '__atomic_load_n(&cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE) < 2u' <<<"$ready_idle"
if grep -Eq 'periodic_ticks_before|periodic_timer_delivered' <<<"$ready_idle"; then
    echo "::error::READY helper must not perform a second pre-READY timer wait" >&2
    exit 1
fi
grep -Fq 'pros_cpu_runtime_mark_ready(' <<<"$ready_idle"
grep -Fq 'PROS_AP_STARTUP_STATE_READY' <<<"$ready_idle"
grep -Fq 'kernel_ap_idle_wait_loop(cpu)' <<<"$ready_idle"

admit="$(sed -n '/^static int kernel_ap_admit_ready_cpus(/,/^}/p' "$KERNEL")"
grep -Fq 'pros_cpu_runtime_mark_online(' <<<"$admit"
grep -Fq '__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)' <<<"$admit"
grep -Fq 'timer_ticks_before' <<<"$admit"
grep -Fq 'timer_eoi_before' <<<"$admit"
grep -Fq 'timer_progress' <<<"$admit"
grep -Fq '"post-ONLINE-timer/EOI"' <<<"$admit"
diagnostic="$(sed -n '/^static void kernel_ap_admission_report_failure(/,/^}/p' "$KERNEL")"
grep -Fq 'pros_cpu_local_validate_identity(' <<<"$diagnostic"
grep -Fq 'pros_cpu_local_validate(' <<<"$diagnostic"
grep -Fq 'pros_cpu_local_validate_retry(' <<<"$admit"
grep -Fq 'PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES' <<<"$admit"
if grep -Eq 'pros_apic_write_base_msr|pros_apic_lapic_initialize|registers\[[^]]+\][[:space:]]*=' <<<"$probe"; then
    echo "::error::BSP LAPIC admission probe must remain read-only" >&2
    exit 1
fi

grep -Fq 'pros_apic_encode_lapic_timer' "$POLICY"
grep -Fq 'pros_apic_lapic_timer_start' "$HW"
grep -Fq 'pros_apic_encode_lapic_timer_periodic' "$POLICY"
grep -Fq 'pros_apic_lapic_timer_start_periodic' "$HW"
grep -Fq 'LAPIC_DIVIDE_CONFIG' "$HW"
grep -Fq 'LAPIC_INITIAL_COUNT' "$HW"
grep -Fq 'kernel_ap_lapic_timer_selftest' "$KERNEL"
grep -Fq '#define PROS_AP_STARTUP_MAX_READY_POLLS 10000u' "$ROOT/kernel/include/ap_startup.h"
grep -Fq '#define PROS_AP_STARTUP_READY_WAIT_INTERVAL_US PROS_AP_STARTUP_PIT_MAX_DELAY_US' "$ROOT/kernel/include/ap_startup.h"
grep -Fq '#define PROS_AP_STARTUP_KERNEL_READY_POLLS 1000u' "$ROOT/kernel/include/ap_startup.h"
grep -Fq 'PROS_AP_STARTUP_MAX_READY_POLLS' "$ROOT/kernel/ap_startup.c"
grep -Fq 'PROS_AP_STARTUP_READY_WAIT_INTERVAL_US' "$ROOT/kernel/ap_startup.c"
grep -Fq 'PROS_AP_STARTUP_KERNEL_READY_POLLS' "$KERNEL"
grep -Fq 'sti; hlt; cli' "$KERNEL"
grep -Fq 'lapic_registers, apic_info.max_lvt_entry, 250000u' "$KERNEL"
grep -Fq 'registers, max_lvt_entry, 250000u' "$KERNEL"
grep -Fq 'serial_write("; mailbox=")' "$KERNEL"
grep -Fq 'serial_write("; timer_test=")' "$KERNEL"
grep -Fq 'kernel_cpu_current_local_candidate()' "$KERNEL"
grep -Fq 'ap_timer_test_state' "$KERNEL"
grep -Fq 'timer_local_tick_count' "$KERNEL"
grep -Fq 'lapic_timer_eoi_count' "$KERNEL"
grep -Fq 'idt_set_gate(64, isr64, 0)' "$KERNEL"
grep -Fq 'global isr64' "$ROOT/kernel/idt.asm"
grep -Fq 'call kernel_lapic_timer_dispatch' "$ROOT/kernel/idt.asm"
grep -Fq 'call kernel_lapic_timer_should_preempt' "$ROOT/kernel/idt.asm"
grep -Fq 'call thread_schedule_interrupt_deferred' "$ROOT/kernel/idt.asm"
grep -Fq 'kernel_lapic_timer_should_preempt(void)' "$KERNEL"
grep -Fq 'ticks - last < 10u' "$KERNEL"
grep -Fq 'pros_apic_lapic_disable_delivery(registers, max_lvt_entry)' "$KERNEL"

echo "Read-only BSP LAPIC probe, C-entry timer/EOI before READY, and final-stack timer/EOI after ONLINE contracts passed."

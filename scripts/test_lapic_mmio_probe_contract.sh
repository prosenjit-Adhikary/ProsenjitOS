#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
HW="$ROOT/kernel/apic_hw.c"
POLICY="$ROOT/kernel/apic.c"
KERNEL="$ROOT/kernel/kernel.c"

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

# Only bounded physical-unicast INIT/SIPI are allowed before runtime admission.
init_adapter="$(sed -n '/^static int kernel_ap_send_init(/,/^}/p' "$KERNEL")"
sipi_adapter="$(sed -n '/^static int kernel_ap_send_sipi(/,/^}/p' "$KERNEL")"
startup="$(sed -n '/^static int kernel_ap_startup_all(/,/^}/p' "$KERNEL")"
entry="$(sed -n '/^void kernel_ap_c_entry(/,/^}/p' "$KERNEL")"
call_count="$(grep -oF 'pros_apic_send_ipi(' "$KERNEL" | wc -l)"
[[ "$call_count" -eq 2 ]] || {
    echo "::error::Only the AP INIT/SIPI adapters may send hardware IPIs before runtime admission." >&2
    exit 1
}
for token in 'context != &boot_lapic_probe' 'destination_apic_id >= 0xFFu' 'PROS_APIC_IPI_INIT'; do
    grep -Fq "$token" <<<"$init_adapter" || {
        echo "::error::AP INIT adapter lacks physical-unicast guard: $token" >&2
        exit 1
    }
done
for token in 'context != &boot_lapic_probe' 'destination_apic_id >= 0xFFu' 'PROS_APIC_IPI_STARTUP'; do
    grep -Fq "$token" <<<"$sipi_adapter" || {
        echo "::error::AP SIPI adapter lacks physical-unicast guard: $token" >&2
        exit 1
    }
done
grep -Fq 'pros_ap_startup_start_validated(' <<<"$startup"
grep -Fq 'kernel_ap_send_init' <<<"$startup"
grep -Fq 'kernel_ap_send_sipi' <<<"$startup"
grep -Fq 'pros_cpu_runtime_mark_ready(&boot_cpu_runtime_state' <<<"$entry"
grep -Fq 'cpu->online, __ATOMIC_ACQUIRE' <<<"$entry"
grep -Fq 'cpu->ipi_ready, __ATOMIC_ACQUIRE' <<<"$entry"
if grep -Eq 'pros_cpu_runtime_mark_online|cpu->online, *1u|cpu->ipi_ready, *1u' <<<"$entry"; then
    echo "::error::AP C-entry must stop at READY; online/IPI admission remain gated." >&2
    exit 1
fi

echo "Read-only BSP LAPIC admission and bounded unicast AP INIT/SIPI contracts passed."

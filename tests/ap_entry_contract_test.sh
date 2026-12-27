#!/usr/bin/env bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"
ASM="$ROOT/kernel/idt.asm"
BUILD="$ROOT/scripts/build.sh"

# The post-paging AP coordinator must not dereference low BIOS Data Area
# addresses; the E820 map and conservative 512-KiB ceiling bound SIPI search.
if grep -Eq 'kernel_read_bda_u16|0x40[Ee]u|0x413u' "$KERNEL"; then
    echo "AP startup must not read unmapped BIOS Data Area addresses" >&2
    exit 1
fi
grep -Fq 'PROS_AP_CONSERVATIVE_EBDA_SEGMENT' "$KERNEL"
grep -Fq 'PROS_AP_CONVENTIONAL_SCAN_CEILING_KB' "$KERNEL"
grep -Fq 'PROS_AP_CONSERVATIVE_EBDA_SEGMENT 0x8000u' "$ROOT/kernel/include/ap_trampoline_page.h"
grep -Fq 'PROS_AP_CONVENTIONAL_SCAN_CEILING_KB 512u' "$ROOT/kernel/include/ap_trampoline_page.h"

# PMM excludes the first MiB from the RAM direct map. AP handoff must install
# and validate one RW+NX supervisor identity leaf before writing the mailbox.
grep -Fq 'paging_map_page(physical_page, physical_page' "$KERNEL"
grep -Fq 'paging_query_page(physical_page, &flags)' "$KERNEL"
grep -Fq 'PROSENJIT_PAGE_PRESENT | PROSENJIT_PAGE_WRITABLE |' "$KERNEL"
grep -Fq '(flags & PROSENJIT_PAGE_USER) != 0u' "$KERNEL"
python3 - "$KERNEL" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
startup = source[source.index("static int kernel_ap_startup_all(void)"):]
map_call = startup.find("kernel_ap_trampoline_identity_map(")
prepare = startup.find("pros_ap_startup_trampoline_page_prepare(")
mailbox = startup.find("pros_ap_startup_mailbox_prepare(")
ready = startup.find("boot_ap_ready_count = ready_count;")
if min(map_call, prepare, mailbox, ready) < 0 or not (
        map_call < prepare < mailbox < ready):
    raise SystemExit("SIPI identity mapping must precede trampoline/mailbox publication")
if "paging_unmap_page(trampoline_page)" in startup[ready:]:
    raise SystemExit("SIPI alias cannot be removed while AP TLBs may retain the low mapping")
PY

grep -q 'void pros_ap_kernel_entry(struct pros_ap_startup_mailbox \*mailbox' "$KERNEL"
grep -q 'pros_ap_startup_mailbox_validate(' "$KERNEL"
grep -q 'kernel_cpu_current_local_candidate()' "$KERNEL"
grep -q 'pros_cpu_arch_load_private(&gdtr, cpu->tss_selector)' "$KERNEL"
grep -q 'idt_load(&idtr)' "$KERNEL"
grep -q 'pros_segment_state_init_cpu(cpu)' "$KERNEL"
grep -q 'pros_apic_lapic_initialize(' "$KERNEL"
grep -q 'kernel_ap_lapic_timer_selftest(' "$KERNEL"
grep -q 'pros_apic_lapic_timer_start_periodic(' "$KERNEL"
grep -q '__atomic_store_n(&cpu->ipi_ready, 1u, __ATOMIC_RELEASE)' "$KERNEL"
grep -q 'kernel_ap_idle_on_bootstrap_stack(cpu)' "$KERNEL"
grep -q 'call kernel_ap_idle_wait_loop' "$KERNEL"
grep -q 'pros_cpu_runtime_mark_ready(&boot_cpu_runtime_state' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_ENTERED' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_READY' "$KERNEL"
grep -q 'AP C-entry verified and READY; online/scheduler admission withheld' "$KERNEL"
grep -q 'mailbox_address > 0xA0000u - PROS_AP_STARTUP_MAILBOX_BYTES' "$KERNEL"
grep -q 'pros_ap_startup_pit_count(200u)' "$KERNEL"
grep -q 'kernel_ap_startup_outb(0x43u, 0xB0u)' "$KERNEL"
grep -q 'kernel_ap_startup_inb(0x61u) & 0x20u' "$KERNEL"
grep -q 'PROS_AP_STARTUP_PIT_BASE_HZ 1193182u' "$ROOT/kernel/include/ap_startup.h"
grep -q 'global pros_cpu_arch_load_private' "$ASM"
grep -q 'lgdt \[rdi\]' "$ASM"
grep -q 'ltr ax' "$ASM"
grep -q '"$BUILD/obj/ap_long_mode_transition.o"' "$BUILD"

echo "ap_entry_contract_test: PASS (linked trampoline, private GDT/TSS/IDT/GS, AP timer/EOI, IPI-ready and offline READY gate)"

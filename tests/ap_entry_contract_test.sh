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
python3 - "$KERNEL" "$ROOT/kernel/include/ap_cpu_prepare.h" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
prepare_header = Path(sys.argv[2]).read_text()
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
grep -q 'kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)' "$KERNEL"
grep -q 'call kernel_ap_ready_idle_entry' "$KERNEL"
grep -q 'periodic_ticks_before' "$KERNEL"
grep -q 'periodic_eoi_before' "$KERNEL"
grep -q 'kernel_ap_idle_wait_loop(cpu)' "$KERNEL"
grep -q 'pros_cpu_runtime_mark_ready(' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_ENTERED' "$KERNEL"
grep -q 'PROS_AP_STARTUP_STATE_READY' "$KERNEL"
python3 - "$KERNEL" "$ROOT/kernel/include/ap_cpu_prepare.h" <<'PY'
from pathlib import Path
import sys

source = Path(sys.argv[1]).read_text()
prepare_header = Path(sys.argv[2]).read_text()

def function_body(signature: str, end_signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f"missing function: {signature}")
    end = source.find(end_signature, start)
    if end < 0:
        raise SystemExit(f"missing function end: {signature}")
    return source[start:end]

stack_switch = function_body(
    "void kernel_ap_idle_on_bootstrap_stack(",
    "static uint32_t boot_ap_ready_count")
ready_idle = function_body(
    "void kernel_ap_ready_idle_entry(",
    "void kernel_ap_idle_on_bootstrap_stack(")
entry = function_body(
    "void pros_ap_kernel_entry(",
    "static int kernel_ap_startup_send_init(")
admit = function_body(
    "static int kernel_ap_admit_ready_cpus(",
    "uint64_t kernel_exception_count(")
startup = function_body(
    "static int kernel_ap_startup_all(void)",
    "static void kernel_ap_admission_report_failure(")
if ("pros_cpu_local_timer_stats_snapshot_retry(" not in startup or
        "PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES" not in startup):
    raise SystemExit("AP startup must retry transient remote timer-stat snapshots with a finite bound")

for token in ("!pros_ap_cpu_bootstrap_stack_top_valid(top)",
              'serial_write_hex64_line("ProsenjitOS: AP bootstrap stack validated; top=", top, "\\n")',
              'serial_write("ProsenjitOS: AP bootstrap stack rejected; top=")',
              "cpu->kernel_stack_top",
              "call kernel_ap_ready_idle_entry", "movq %2, %%rsi",
              "movq %1, %%rdi", "movq %0, %%rsp"):
    if token not in stack_switch:
        raise SystemExit(f"bootstrap stack handoff missing: {token}")

helper_signature = "static inline int pros_ap_cpu_bootstrap_stack_top_valid(uint64_t top)"
helper_start = prepare_header.find(helper_signature)
if helper_start < 0:
    raise SystemExit("shared bootstrap-stack address validator is missing")
helper_brace = prepare_header.find("{", helper_start)
helper_depth = 0
for pos in range(helper_brace, len(prepare_header)):
    if prepare_header[pos] == "{":
        helper_depth += 1
    elif prepare_header[pos] == "}":
        helper_depth -= 1
        if helper_depth == 0:
            bootstrap_validator = prepare_header[helper_brace:pos + 1]
            break
else:
    raise SystemExit("unterminated shared bootstrap-stack address validator")
for token in ("PROS_AP_CPU_PREPARE_LOW_BASE",
              "PROS_AP_CPU_BOOTSTRAP_STACK_BYTES",
              "PROS_AP_CPU_PREPARE_LOW_LIMIT",
              "(top & 0xFULL) == 0u"):
    if token not in bootstrap_validator:
        raise SystemExit(f"shared bootstrap-stack validator missing: {token}")
if "0xFFFF800000000000ULL" in bootstrap_validator:
    raise SystemExit("low identity bootstrap stacks must not be rejected as high-half-ineligible")

if "0xFFFF800000000000ULL" in stack_switch:
    raise SystemExit("AP bootstrap stack must accept the kernel's low identity map")

# C-entry owns the first periodic delivery proof before switching stacks.
for token in ("periodic_ticks_before", "periodic_eoi_before",
              "periodic_timer_delivered",
              "kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)"):
    if token not in entry:
        raise SystemExit(f"AP C-entry periodic timer proof missing: {token}")
if entry.find("periodic_timer_delivered") > entry.find(
        "kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)"):
    raise SystemExit("C-entry must prove periodic timer/EOI before stack handoff")

# READY is published on the final bootstrap stack without another timed wait.
for token in ("__atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u",
              "__atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 1u",
              "__atomic_load_n(&cpu->timer_local_tick_count, __ATOMIC_ACQUIRE) < 2u",
              "__atomic_load_n(&cpu->lapic_timer_eoi_count, __ATOMIC_ACQUIRE) < 2u",
              'serial_write_hex64_line("ProsenjitOS: AP final bootstrap stack entered; CPU=", cpu->logical_id, "\\n")',
              "pros_cpu_runtime_mark_ready(",
              'serial_write_hex64_line("ProsenjitOS: AP runtime READY published; CPU=", cpu->logical_id, "\\n")',
              "PROS_AP_STARTUP_STATE_READY",
              'serial_write_hex64_line("ProsenjitOS: AP mailbox READY published; CPU=", cpu->logical_id, "\\n")',
              "kernel_ap_idle_wait_loop(cpu)"):
    if token not in ready_idle:
        raise SystemExit(f"bootstrap READY contract missing: {token}")
if "periodic_ticks_before" in ready_idle or "periodic_timer_delivered" in ready_idle:
    raise SystemExit("bootstrap READY helper must not add a second pre-READY timer wait")
if not (ready_idle.find("timer_local_tick_count") <
        ready_idle.find("pros_cpu_runtime_mark_ready(") <
        ready_idle.find("PROS_AP_STARTUP_STATE_READY") <
        ready_idle.find("kernel_ap_idle_wait_loop(cpu)")):
    raise SystemExit("AP READY ordering must follow recorded C-entry timer proof")

if "pros_cpu_runtime_mark_ready(" in entry or \
        "PROS_AP_STARTUP_STATE_READY" in entry:
    raise SystemExit("AP C-entry must defer READY publication until bootstrap-stack handoff")

# The next real timer/EOI proof belongs after the BSP publishes ONLINE.
for token in ("timer_ticks_before", "timer_eoi_before", "timer_progress",
              "__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)",
              '"post-ONLINE-timer/EOI"'):
    if token not in admit:
        raise SystemExit(f"post-ONLINE timer/EOI admission gate missing: {token}")
baseline = admit.find("timer_ticks_before[i] =")
online = admit.find("__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)")
progress = admit.find("timer_progress = 1u")
snapshot = admit.rfind(
    "pros_cpu_local_timer_stats_snapshot_retry(", 0, online)
if min(baseline, online, progress, snapshot) < 0 or not (
    snapshot < baseline < online < progress
):
    raise SystemExit(
        "coherent timer baseline must precede ONLINE; fresh timer/EOI progress must follow it")
if "PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES" not in admit:
    raise SystemExit("AP preflight and pre-ONLINE timer snapshots must use the finite retry budget")

final_snapshot = admit.find('"ONLINE-timer-final-snapshot"')
retry_snapshot = admit.find(
    "pros_cpu_local_timer_stats_snapshot_retry(", online)
if final_snapshot < 0 or retry_snapshot < 0 or not (
    online < retry_snapshot < final_snapshot
):
    raise SystemExit(
        "post-ONLINE final timer snapshot must retry transient EBUSY before failing closed")
if "snapshot_rc != PROS_CPU_LOCAL_OK" not in admit:
    raise SystemExit("final timer snapshot retry must fail closed on a missing coherent sample")
PY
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

echo "ap_entry_contract_test: PASS (C-entry timer/EOI before READY, final bootstrap-stack timer/EOI after ONLINE, IPI-ready and offline admission gate)"

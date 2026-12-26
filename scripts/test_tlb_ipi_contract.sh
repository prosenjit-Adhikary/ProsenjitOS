#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
bash -n "$ROOT/scripts/test_tlb_ipi_contract.sh"

python3 - "$ROOT" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
kernel = (root / "kernel/kernel.c").read_text()
idt = (root / "kernel/idt.asm").read_text()
cpu = (root / "kernel/cpu_local.c").read_text()
local_h = (root / "kernel/include/cpu_local.h").read_text()
apic_hw = (root / "kernel/apic_hw.c").read_text()
ipi = (root / "kernel/smp_ipi.c").read_text()


def body(source: str, signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise SystemExit(f"missing function: {signature}")
    brace = source.find("{", start)
    if brace < 0:
        raise SystemExit(f"missing function body: {signature}")
    depth = 0
    for pos in range(brace, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start:pos + 1]
    raise SystemExit(f"unterminated function: {signature}")


dispatch = body(ipi, "void pros_smp_ipi_dispatch(")
local_dispatch = body(ipi, "int pros_smp_ipi_dispatch_local(")
handler = body(cpu, "int pros_cpu_local_tlb_request_handle(")
finish = body(cpu, "int pros_cpu_local_tlb_request_finish(")
begin = body(cpu, "int pros_cpu_local_tlb_request_begin(")

# The IDT uses the architectural vector numbers directly.
for token in ("idt_set_gate(66, isr66, 0)", "idt_set_gate(67, isr67, 0)"):
    if token not in kernel:
        raise SystemExit(f"missing IDT gate: {token}")

for token in ("%macro ISR_NO_ERROR 1", "global isr%1", "ISR_NO_ERROR 66", "ISR_NO_ERROR 67"):
    if token not in idt:
        raise SystemExit(f"missing assembly IPI entry contract: {token}")

# Reserved vectors are routed by the common paranoid-SWAPGS assembly entry,
# before the ordinary exception dispatcher. They do not pass through the
# fatal exception_dispatch() C path.
route_start = idt.find(".isr_dispatch:")
ipi_start = idt.find(".isr_ipi_dispatch:", route_start)
exception_start = idt.find(".isr_exception_dispatch:", route_start)
if min(route_start, ipi_start, exception_start) < 0 or not (route_start < ipi_start < exception_start):
    raise SystemExit("IPI assembly route must precede the ordinary exception path")
route = idt[route_start:exception_start]
for token in (
    "cmp qword [rbx + 120], 66",
    "cmp qword [rbx + 120], 67",
    "je .isr_ipi_dispatch",
    "call pros_smp_ipi_dispatch",
):
    if token not in route:
        raise SystemExit(f"assembly IPI route missing: {token}")

if local_dispatch.count("ops->eoi(ops->context)") != 1:
    raise SystemExit("local receive dispatcher must have exactly one EOI site")
for token in (
    "pros_cpu_local_tlb_request_handle(",
    "PROS_APIC_VECTOR_RESCHEDULE",
    "reschedule_pending",
    "smp_ipi_entry_count",
    "smp_ipi_eoi_count",
):
    if token not in local_dispatch:
        raise SystemExit(f"IPI local dispatcher missing: {token}")
for forbidden in (
    "thread_schedule_interrupt(",
    "thread_schedule(",
    "thread_wake(",
    "pros_apic_send_ipi(",
):
    if forbidden in local_dispatch or forbidden in dispatch:
        raise SystemExit(f"IPI receive path must not call {forbidden}")

if "ipi_ready, __ATOMIC_ACQUIRE" not in dispatch:
    raise SystemExit("hardware dispatch must fail closed until per-CPU IPI readiness")
if "kernel_cpu_lapic_probe()" not in dispatch:
    raise SystemExit("hardware dispatch must require validated LAPIC mapping")

busy2 = handler.find("tlb_ipi_busy, 2u")
ack = handler.find("tlb_ipi_ack_generation, request")
if busy2 < 0 or ack < 0 or busy2 > ack:
    raise SystemExit("late-ACK state busy=2 must publish before ack_generation")

for token in (
    "online, __ATOMIC_ACQUIRE",
    "ipi_ready, __ATOMIC_ACQUIRE",
    "tlb_ipi_request_generation",
    "tlb_ipi_abandoned_generation",
):
    if token not in handler:
        raise SystemExit(f"TLB IPI handler missing fail-closed gate: {token}")
if "UINT64_MAX" not in begin:
    raise SystemExit("TLB request generation must reject wraparound")
if "tlb_ipi_abandoned_generation" not in finish:
    raise SystemExit("TLB timeout completion must publish abandonment")
if "reschedule_pending" not in local_h:
    raise SystemExit("CPU-local reschedule-pending state is missing")
if "registers[LAPIC_EOI / 4u] = 0u;" not in apic_hw:
    raise SystemExit("LAPIC EOI must write zero to the EOI register")
if "pros_apic_send_ipi(" in kernel:
    raise SystemExit("boot must not send IPIs before AP/TLB/scheduler gates pass")

print("TLB/reschedule IPI IDT, assembly routing, EOI and generation/quarantine contracts passed.")
PY

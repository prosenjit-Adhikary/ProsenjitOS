#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
bash -n "$ROOT/scripts/test_tlb_shootdown_contract.sh"

python3 - "$ROOT" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
header = (root / "kernel/include/tlb_shootdown.h").read_text()
source = (root / "kernel/tlb_shootdown.c").read_text()
address = (root / "kernel/address_space.c").read_text()
ipi = (root / "kernel/smp_ipi.c").read_text()
cpu_local = (root / "kernel/cpu_local.c").read_text()
test = (root / "tests/tlb_shootdown_test.c").read_text()


def body(text: str, signature: str) -> str:
    start = text.find(signature)
    if start < 0:
        raise SystemExit(f"missing function: {signature}")
    brace = text.find("{", start)
    depth = 0
    for pos in range(brace, len(text)):
        if text[pos] == "{":
            depth += 1
        elif text[pos] == "}":
            depth -= 1
            if depth == 0:
                return text[brace:pos + 1]
    raise SystemExit(f"unterminated function: {signature}")


start = body(source, "int pros_tlb_shootdown_start(")
wait = body(source, "int pros_tlb_shootdown_wait(")
request_begin = body(cpu_local, "int pros_cpu_local_tlb_request_begin(")
for token in ("active_cpu_mask", "initiator_cpu_id", "target_mask",
              "started_mask", "pending_mask", "generation"):
    if token not in start:
        raise SystemExit(f"start contract missing {token}")
if "pros_cpu_local_tlb_request_begin(" not in start:
    raise SystemExit("fanout must publish one generation per target CPU")
if "cpu->apic_id >= 0xFFu" not in source:
    raise SystemExit("xAPIC broadcast APIC ID 0xFF must never be accepted as unicast")
for token in ("send_fixed_ipi", "PROS_APIC_VECTOR_TLB_SHOOTDOWN",
              "tlb_ipi_ack_generation", "pros_cpu_local_tlb_request_finish",
              "poll_limit", "generation, 1u"):
    if token not in wait:
        raise SystemExit(f"wait/ACK contract missing {token}")
if "ticket->pending_mask" not in wait:
    raise SystemExit("a missing ACK must retain the target in the ticket")
if "generation[i]" not in wait:
    raise SystemExit("retry must use the original per-target generation")
if "finish(" not in wait:
    raise SystemExit("matching ACK must retire the request state")
# An ACKed-but-unretired generation still belongs to its original pending
# address-space ticket. New callers must not recycle it behind that ticket.
for token in ("state != 0u", "request != ack", "abandoned != 0u"):
    if token not in request_begin:
        raise SystemExit(f"TLB single-flight/late-ACK ownership guard missing: {token}")
if "original ticket" not in cpu_local:
    raise SystemExit("late ACK must remain quarantined until original ticket retirement")
for marker in ("different address-space sender", "late_generation"):
    if marker not in test:
        raise SystemExit(f"missing late-ACK ownership race regression: {marker}")
if "pending_mask" not in header or "generation[PROS_CPU_TOPOLOGY_MAX_CPUS]" not in header:
    raise SystemExit("ticket must retain every pending target generation")
if "pros_cpu_local_tlb_request_handle(" not in ipi:
    raise SystemExit("receive side must continue to ACK only after INVLPG")
for marker in ("active-mask fanout", "all-target ACK", "timeout quarantine",
               "same-generation retry", "fail-closed validation"):
    if marker not in test:
        raise SystemExit(f"missing host regression marker: {marker}")

# The coordinator alone must not reclaim resources. Address-space mutation
# remains gated until the production caller stores/retires the ticket safely.
if "address_space_unmap_user_page" not in address:
    raise SystemExit("address-space mutation API missing")
print("SMP TLB coordinator source/lifetime contracts passed.")
PY

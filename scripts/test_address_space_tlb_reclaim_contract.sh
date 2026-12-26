#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." && pwd)"
bash -n "$ROOT/scripts/test_address_space_tlb_reclaim_contract.sh"

python3 - "$ROOT" <<'PY'
from pathlib import Path
import sys

root = Path(sys.argv[1])
source = (root / "kernel/address_space.c").read_text()
header = (root / "kernel/include/address_space.h").read_text()
kernel_cpu = (root / "kernel/include/kernel_cpu.h").read_text()
kernel = (root / "kernel/kernel.c").read_text()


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


unmap = body(source, "static int address_space_unmap_user_page_impl(")
progress = body(source, "static int address_space_tlb_shootdown_progress(")
sender = body(source, "static int address_space_tlb_send_fixed_ipi(")
finish = body(source, "static int address_space_finish_pending_unmap_locked(")
reap = body(source, "static int address_space_reap_all_pending_locked(")
destroy = body(source, "static int address_space_destroy_impl(")
map_public = body(source, "int address_space_map_user_page(")
map_owned_public = body(source, "int address_space_map_user_page_owned(")
unmap_public = body(source, "int address_space_unmap_user_page(")

# PTE removal must precede the all-target barrier, while the frame and detached
# paging levels remain unavailable to the allocator until ACK completion.
if unmap.find("pt[pti] = 0u;") < 0 or unmap.find("address_space_tlb_shootdown_progress") < 0:
    raise SystemExit("unmap must clear the PTE and run the remote shootdown barrier")
if unmap.find("address_space_release_pending_tables") < 0:
    raise SystemExit("successful unmap must release detached page-table levels")
if "space->pending_unmaps = pending;" not in unmap or "return -6;" not in unmap:
    raise SystemExit("timeout must quarantine the complete unmap record")
barrier = unmap.find("address_space_tlb_shootdown_progress")
if "physical_page_free" in unmap[:barrier]:
    raise SystemExit("unmap must not free a frame or page table before shootdown")

for token in ("pros_tlb_shootdown_start", "pros_tlb_shootdown_wait",
              "active_cpu_mask", "kernel_cpu_local_registry"):
    if token not in progress:
        raise SystemExit(f"shootdown progress missing {token}")
for token in ("pros_apic_send_ipi", "PROS_APIC_VECTOR_TLB_SHOOTDOWN"):
    if token not in sender:
        raise SystemExit(f"fixed LAPIC TLB sender missing {token}")

if "address_space_release_pending_tables" not in finish or "physical_page_free" not in finish:
    raise SystemExit("pending completion must reclaim resources only after ACK")
if "address_space_tlb_shootdown_progress" not in reap:
    raise SystemExit("destroy must retry every retained shootdown ticket")
if "pending_unmaps" not in destroy:
    raise SystemExit("destroy must reject un-reaped pending mappings")
for fn in (map_public, map_owned_public):
    if "address_space_has_pending_unmap" not in fn:
        raise SystemExit("a quarantined VA must not be remapped before its old ACK")
    if "address_space_mutation_allowed_locked(space, 0u)" not in fn:
        raise SystemExit("map must stay single-resident until publication rollback is SMP-safe")
if "address_space_find_pending_unmap" not in unmap_public or    "address_space_finish_pending_unmap_locked" not in unmap_public:
    raise SystemExit("repeated unmap must resume the original generation ticket")
if "current->logical_id != initiator_id" not in progress:
    raise SystemExit("pending unmap retries must stay on the ticket's original initiator CPU")
if "pending_unmaps" not in header:
    raise SystemExit("address-space object must own the pending-unmap quarantine list")
if "kernel_cpu_local_registry" not in kernel_cpu or    "kernel_cpu_local_registry(void)" not in kernel:
    raise SystemExit("shootdown must use the executing CPU's validated registry")

print("Address-space remote TLB ACK and deferred-reclamation contracts passed.")
PY

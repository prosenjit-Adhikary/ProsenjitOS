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
worker_asm = (root / "boot/entry.asm").read_text()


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


pending_record = body(source, "struct pros_tlb_pending_unmap")
unmap_impl = body(source, "static int address_space_unmap_user_page_impl(")
progress = body(source, "static int address_space_tlb_shootdown_progress(")
local_service = body(source, "static int address_space_tlb_service_local_target(")
wait_helper = body(source, "static int address_space_tlb_shootdown_wait(")
progress_pending = body(source, "static int address_space_progress_pending_unmap(")
sender = body(source, "static int address_space_tlb_send_fixed_ipi(")
finish = body(source, "static int address_space_finish_pending_unmap_locked(")
reap = body(source, "static int address_space_reap_all_pending(")
destroy_impl = body(source, "static int address_space_destroy_impl(")
map_public = body(source, "int address_space_map_user_page(")
map_owned_public = body(source, "int address_space_map_user_page_owned(")
unmap_public = body(source, "int address_space_unmap_user_page(")
destroy_public = body(source, "int address_space_destroy_reserved(")
destroy_reserve = body(source, "int address_space_destroy_reserve(")
destroy_abort = body(source, "int address_space_destroy_abort(")
destroy_wrapper = body(source, "int address_space_destroy(")
cpu_enter = body(source, "int address_space_cpu_enter(")
cpu_leave = body(source, "int address_space_cpu_leave(")
switch = body(source, "int address_space_switch(")

# Capture residency and initiator while the address-space lock excludes
# concurrent CPU enter/leave, then publish the PTE removal into quarantine.
for token in ("active_cpu_mask", "initiator_cpu_id", "progress_busy"):
    if token not in pending_record:
        raise SystemExit(f"pending-unmap record missing {token}")
for token in ("pending->active_cpu_mask", "pending->initiator_cpu_id",
              "pending->progress_busy = 1u", "pt[pti] = 0u",
              "space->pending_unmaps = pending",
              "return ADDRESS_SPACE_UNMAP_STAGED"):
    if token not in unmap_impl:
        raise SystemExit(f"unmap staging is missing {token}")
if "address_space_tlb_shootdown_progress" in unmap_impl:
    raise SystemExit("unmap implementation must not wait for a remote IPI under space->lock")
if "physical_page_free" in unmap_impl or "address_space_release_pending_tables" in unmap_impl:
    raise SystemExit("unmap staging must quarantine frames and detached page tables until ACK")

# The original residency snapshot must drive every retry; it must not be
# replaced by a later active_cpu_mask read after dropping the lock.
for token in ("pending->active_cpu_mask", "pending->initiator_cpu_id",
              "pros_tlb_shootdown_start", "address_space_tlb_shootdown_wait(",
              "pending->ticket.target_mask"):
    if token not in progress:
        raise SystemExit(f"shootdown progress is missing {token}")
if "__atomic_load_n(&space->active_cpu_mask" in progress:
    raise SystemExit("shootdown retries must use the immutable pending residency snapshot")
for token in ("pending->ticket.pending_mask", "pending->ticket.generation[cpu_id]",
              "pros_cpu_local_tlb_request_handle(",
              "address_space_tlb_invalidate_page"):
    if token not in local_service:
        raise SystemExit(f"local-target TLB completion is missing {token}")
if "address_space_tlb_service_local_target(current, pending)" not in wait_helper:
    raise SystemExit("a coordinator that is itself a target must ACK locally before remote wait")
if "pros_tlb_shootdown_wait(" not in wait_helper:
    raise SystemExit("local self-target service must continue the original remote ACK ticket")

# Unmap releases the lock before IPI delivery/wait, then reacquires it only
# to commit reclamation or release the per-record progress claim on timeout.
wait_pos = progress_pending.find("address_space_tlb_shootdown_progress")
lock_pos = progress_pending.find("pros_ticket_lock_acquire(&space->lock)")
finish_pos = progress_pending.find("address_space_finish_pending_unmap_locked")
if min(wait_pos, lock_pos, finish_pos) < 0 or not wait_pos < lock_pos < finish_pos:
    raise SystemExit("pending-unmap progress must wait outside space->lock and reclaim only after ACK")
if "pending->progress_busy = 0u" not in progress_pending:
    raise SystemExit("failed shootdown must release the progress claim for a safe retry")
if "pending->progress_busy == 0u" not in finish:
    raise SystemExit("pending resource reclamation must require an active progress owner")
if "address_space_tlb_shootdown_progress" in finish:
    raise SystemExit("finish helper must only reclaim after its caller observed all ACKs")

unmap_release = unmap_public.find("pros_ticket_lock_release(&space->lock, irq)")
unmap_progress = unmap_public.find("address_space_progress_pending_unmap(")
if min(unmap_release, unmap_progress) < 0 or not unmap_release < unmap_progress:
    raise SystemExit("public unmap must release space->lock before remote TLB progress")
if "pending->progress_busy = 1u" not in unmap_public:
    raise SystemExit("public unmap must claim an existing generation before unlocking")
if "pros_irq_save_disable()" not in unmap_public or "pros_irq_restore(caller_irq)" not in unmap_public:
    raise SystemExit("unmap must pin its coordinator CPU with IF disabled across remote ACK wait")

# Destroy closes new residency, releases the lock, drains ACK-pending records,
# then reacquires the lock to dispose of the root and remaining owned pages.
destroy_release = destroy_public.find("pros_ticket_lock_release(&space->lock, irq)")
destroy_reap = destroy_public.find("address_space_reap_all_pending(space)")
destroy_reacquire = destroy_public.rfind("pros_ticket_lock_acquire(&space->lock)")
if min(destroy_release, destroy_reap, destroy_reacquire) < 0 or not (
        destroy_release < destroy_reap < destroy_reacquire):
    raise SystemExit("destroy must release space->lock around pending TLB ACK waits")
if "space->destroying, 1u" not in destroy_reserve:
    raise SystemExit("destroy reservation must publish the new-residency gate")
if "space->destroying, 0u" not in destroy_abort:
    raise SystemExit("explicit destroy abort must reopen admission only for a live root")
if "destroying, __ATOMIC_ACQUIRE" not in destroy_public or "active_cpu_mask" not in destroy_public:
    raise SystemExit("reserved destroy must retain the gate and refuse active CPU residency")
if "pros_irq_save_disable()" not in destroy_public or "pros_irq_restore(caller_irq)" not in destroy_public:
    raise SystemExit("reserved destroy must pin its coordinator CPU with IF disabled across remote ACK wait")
if "address_space_destroy_reserve(space)" not in destroy_wrapper or "address_space_destroy_reserved(space)" not in destroy_wrapper:
    raise SystemExit("compatibility destroy wrapper must delegate through reserve and reserved commit")

reap_release = reap.find("pros_ticket_lock_release(&space->lock, irq)")
reap_progress = reap.find("address_space_tlb_shootdown_progress(space, pending)")
reap_reacquire = reap.find("irq = pros_ticket_lock_acquire(&space->lock)", reap_progress)
if min(reap_release, reap_progress, reap_reacquire) < 0 or not (
        reap_release < reap_progress < reap_reacquire):
    raise SystemExit("pending reaper must never hold space->lock during IPI/ACK wait")
if "pending->progress_busy != 0u" not in reap:
    raise SystemExit("destroy reaper must not steal another progress owner's ticket")
if "pending_unmaps" not in destroy_impl or "active_cpu_mask" not in destroy_impl:
    raise SystemExit("destroy implementation must reject un-reaped or resident address spaces")

for fn in (map_public, map_owned_public):
    if "address_space_has_pending_unmap" not in fn:
        raise SystemExit("a quarantined VA must not be remapped before its old ACK")
    if "address_space_mutation_allowed_locked(space, 0u)" not in fn:
        raise SystemExit("map must stay single-resident until publication rollback is SMP-safe")
if "address_space_find_pending_unmap" not in unmap_public:
    raise SystemExit("repeated unmap must resume the original generation ticket")
resume_region = progress[progress.find("} else {"):]
if "current->logical_id != initiator_id" in resume_region:
    raise SystemExit("pending generation must be resumable from a different coordinator CPU")

if "pending_unmaps" not in header or "destroying" not in header:
    raise SystemExit("address-space object must own pending quarantine and teardown gate")
if "destroying, __ATOMIC_ACQUIRE" not in cpu_enter:
    raise SystemExit("address_space_cpu_enter must reject new residency during teardown")
if "destroying, __ATOMIC_ACQUIRE" not in switch:
    raise SystemExit("address_space_switch must reject CR3 entry during teardown")
if "destroying" in cpu_leave:
    raise SystemExit("address_space_cpu_leave must remain available to retire an existing residency")
if "kernel_cpu_local_registry" not in kernel_cpu or "kernel_cpu_local_registry(void)" not in kernel:
    raise SystemExit("shootdown must use the executing CPU's validated registry")

# The UEFI four-vCPU boot path must exercise the real hardware target path
# across all three APs: prepare the TLB page while only the BSP is resident,
# start three process-owned user workers with isolated stacks, wait until all
# three APs are resident in that address space, then reclaim after every ACK.
prepare_runtime = body(kernel, "static int kernel_smp_runtime_tlb_reclaim_prepare(")
verify_runtime = body(kernel, "static int kernel_smp_runtime_tlb_reclaim_verify(")
map_worker = body(kernel, "static int kernel_smp_map_private_user_stack(")
prepare_worker = body(kernel, "static int kernel_smp_prepare_user_worker_thread(")
kernel_main = body(kernel, "void kernel_main(")
for token in ("address_space_map_user_page_owned(",
              "virtual_address", "physical_page_alloc_user()"):
    if token not in prepare_runtime:
        raise SystemExit(f"runtime TLB probe preparation missing {token}")
if "PROSENJIT_USER_SMP_TLB_TEST_VA" not in kernel_main or \
        "(uint64_t)round * PROSENJIT_PAGE_SIZE" not in kernel_main:
    raise SystemExit("runtime TLB probe must stage four consecutive reserved VAs before AP admission")
for token in ("active_cpu_mask", "ipi_ready", "tlb_ipi_invalidation_count",
              "smp_ipi_entry_count", "smp_ipi_eoi_count",
              "tlb_ipi_request_generation", "tlb_ipi_ack_generation",
              "tlb_ipi_busy", "address_space_unmap_user_page(",
              "physical_page_is_allocated(physical_page)",
              "remote_targets == 0u", "expected_remote_targets",
              "remote_targets != expected_remote_targets"):
    if token not in verify_runtime:
        raise SystemExit(f"runtime TLB reclaim proof missing {token}")
if "physical_page_is_allocated(physical_page) != 0" not in verify_runtime:
    raise SystemExit("owned page must be proven freed only after remote ACKs")
prepare_call = kernel_main.find("kernel_smp_runtime_tlb_reclaim_prepare(")
admit_call = kernel_main.find("kernel_ap_admit_ready_cpus(expected_process_threads)")
verify_call = kernel_main.find("kernel_smp_runtime_tlb_reclaim_verify(")
if min(prepare_call, admit_call, verify_call) < 0 or not (
        prepare_call < admit_call < verify_call):
    raise SystemExit("runtime TLB page must be mapped before AP admission and reclaimed after it")
if "SMP runtime TLB shootdown + ACK + owned-page reclaim passed" not in verify_runtime:
    raise SystemExit("runtime TLB reclaim success marker is missing")
if "KERNEL_SMP_RUNTIME_STRESS_ROUNDS" not in verify_runtime or \
        "round >= KERNEL_SMP_RUNTIME_STRESS_ROUNDS" not in verify_runtime:
    raise SystemExit("runtime TLB reclaim must validate the bounded stress round index")
if kernel_main.count("for (uint32_t round = 0u;") < 2 or \
        "smp_tlb_test_pages[round]" not in kernel_main:
    raise SystemExit("four TLB pages must be prepared before ONLINE and reclaimed in separate rounds")

# The UEFI four-vCPU fixture must have three distinct process-owned workers
# with isolated user stacks, then wait until each AP is actually resident
# before the production TLB coordinator begins the multi-target shootdown.
if "address_space_map_user_page_owned(" not in map_worker or \
        "physical_page_alloc_user()" not in map_worker:
    raise SystemExit("additional AP workers need owned private user-stack mappings")
for token in ("thread_init(", "PROS_THREAD_READY", "thread_enqueue(",
              "user_entry", "user_argument", "cpu_affinity_mask",
              "frame->rip", "frame->rdi", "thread->cpu_affinity_mask",
              "user_interrupt_frame_storage", "PROS_INTERRUPT_FRAME_USER"):
    if token not in prepare_worker:
        raise SystemExit(f"additional AP worker initialization missing {token}")
for token in ("worker_stack_2_va", "worker_stack_3_va", "0x100u", "0x101u",
              "kernel_smp_prepare_user_worker_thread(", "user_preempt_worker_entry",
              "user_smp_ipc_sender_entry", "smp_ipc_test_handle",
              "smp_ipc_sender_cpu_mask", "initial_cpu->logical_id"):
    if token not in kernel_main:
        raise SystemExit(f"multi-AP worker preparation is missing {token}")
admit_body = body(kernel, "static int kernel_ap_admit_ready_cpus(")
if "expected_process_threads" not in admit_body or \
        "observed_process_threads >= expected_process_threads" not in admit_body:
    raise SystemExit("AP admission must wait for the requested number of process-owned threads")
if "remote_targets != expected_remote_targets" not in verify_runtime:
    raise SystemExit("TLB reclaim must require the expected number of remote APs")
verify_call = kernel_main.find("kernel_smp_runtime_tlb_reclaim_verify(")
if verify_call < 0 or "expected_remote_targets" not in kernel_main[verify_call:verify_call + 300]:
    raise SystemExit("TLB runtime test must pass the expected active remote AP count")
for token in ("worker_stack_2_va = 0x0000008000006000ULL",
              "worker_stack_3_va = 0x0000008000008000ULL",
              'serial_write("ProsenjitOS: SMP runtime TLB shootdown + ACK + owned-page reclaim passed; remote targets=")'):
    if token not in kernel:
        raise SystemExit(f"three-AP fixture constant/marker is missing: {token}")
if "expected_process_threads =\n                boot_ap_ready_count < 3u ? boot_ap_ready_count : 3u" not in kernel_main:
    raise SystemExit("AP admission must wait for up to three independently runnable process workers")

# Verify each user worker actually touches its mapped private CPL3 stack page.
worker_start = worker_asm.find("user_preempt_worker_entry:")
worker_end = worker_asm.find(".user_preempt_worker_spin:", worker_start)
if worker_start < 0 or worker_end < 0:
    raise SystemExit("CPL3 preemption worker entry/loop labels are missing")
worker_entry = worker_asm[worker_start:worker_end]
push_at = worker_entry.find("push rax")
marker_at = worker_entry.find("mov byte [rax], 0xA5")
pop_at = worker_entry.find("pop rax")
if min(push_at, marker_at, pop_at) < 0 or not push_at < marker_at < pop_at:
    raise SystemExit("CPL3 worker must write through its own user RSP before publishing progress")

# The dedicated IPC sender replaces one ordinary spin worker in the four-AP
# fixture. Its push/pop proves that it executes on its separately mapped stack.
sender_start = worker_asm.find("user_smp_ipc_sender_entry:")
sender_end = worker_asm.find("section .data", sender_start)
if sender_start < 0 or sender_end < 0:
    raise SystemExit("dedicated CPL3 IPC sender entry is missing")
sender_entry = worker_asm[sender_start:sender_end]
sender_push = sender_entry.find("push rax")
sender_stack_touch = sender_entry.find("mov byte [rax], 0xA5")
sender_pop = sender_entry.find("pop rax")
if min(sender_push, sender_stack_touch, sender_pop) < 0 or not (
        sender_push < sender_stack_touch < sender_pop):
    raise SystemExit("CPL3 IPC sender must touch its own user RSP before waiting")

print("Address-space TLB ACK, lock-release, single-owner progress, teardown gate, deferred reclamation, private CPL3 worker-stack touch and live three-AP shootdown/reclaim contracts passed.")
PY

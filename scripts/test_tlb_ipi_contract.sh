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
thread = (root / "kernel/thread.c").read_text()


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
                return source[brace:pos + 1]
    raise SystemExit(f"unterminated function: {signature}")


dispatch = body(ipi, "void pros_smp_ipi_dispatch(")
runtime_reschedule = body(kernel, "static int kernel_smp_runtime_reschedule_ipi_verify(")
local_dispatch = body(ipi, "int pros_smp_ipi_dispatch_local(")
completion = body(ipi, "static void pros_smp_ipi_invalidate_and_eoi(")
registry_cpu = body(ipi, "static int pros_smp_ipi_registry_cpu(")
send_one = body(ipi, "int pros_smp_ipi_send_reschedule_local(")
send_all = body(ipi, "int pros_smp_ipi_send_reschedule_all_local(")
hardware_send = body(ipi, "static int pros_smp_ipi_hardware_send_fixed(")
wake = body(thread, "int thread_wake(")
exception = body(kernel, "void exception_dispatch(uint64_t *frame)")
handler = body(cpu, "int pros_cpu_local_tlb_request_handle(")
finish = body(cpu, "int pros_cpu_local_tlb_request_finish(")
begin = body(cpu, "int pros_cpu_local_tlb_request_begin(")

for vector, gate_handler in ((66, "isr66"), (67, "isr67")):
    token = f"idt_set_gate({vector}, {gate_handler}, 0)"
    if token not in kernel:
        raise SystemExit(f"missing IDT gate: {token}")
# The IDT uses architectural vector numbers 66/67 (0x42/0x43),
# matching the public APIC vector constants in apic.h.
for token in ("PROS_APIC_VECTOR_TLB_SHOOTDOWN 0x42u",
              "PROS_APIC_VECTOR_RESCHEDULE 0x43u"):
    if token not in (root / "kernel/include/apic.h").read_text():
        raise SystemExit(f"IDT/APIC vector contract mismatch: {token}")
# Vector 0x42 uses the generated no-error entry; 0x43 has a dedicated
# scheduler-aware entry so its interrupted frame can be context-switched.
for token in ("global isr%1", "ISR_NO_ERROR 66", "global isr67",
              "call thread_schedule_interrupt_deferred",
              "call thread_switch_completion_stack_top",
              "call thread_finish_switch"):
    if token not in idt:
        raise SystemExit(f"missing assembly IPI entry/scheduler handoff: {token}")

ipi_entry = idt.find(".isr_ipi_dispatch:")
exception_fallback = idt.find(".isr_exception_dispatch:")
ipi_call = idt.find("call pros_smp_ipi_dispatch", ipi_entry)
if ipi_entry < 0 or exception_fallback < 0 or ipi_call < 0 or ipi_entry > exception_fallback:
    raise SystemExit("assembly IPI routing must precede the general exception fallback")
if "cmp qword [rbx + 120], 66" not in idt or "cmp qword [rbx + 120], 67" not in idt:
    raise SystemExit("reserved APIC vectors must branch to the dedicated IPI entry")
if "call pros_smp_ipi_dispatch" not in idt:
    raise SystemExit("reserved IPI vectors must enter the SMP receive dispatcher")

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
for forbidden in ("thread_schedule_interrupt(", "thread_schedule(", "thread_wake(",
                  "pros_apic_send_ipi("):
    if forbidden in local_dispatch or forbidden in dispatch:
        raise SystemExit(f"IPI receive path must not call {forbidden}")

for token in ("reschedule_pending", "target->apic_id",
              "PROS_APIC_VECTOR_RESCHEDULE", "pros_smp_ipi_registry_cpu("):
    if token not in send_one:
        raise SystemExit(f"remote reschedule send is missing target guard/state: {token}")
for token in ("online, __ATOMIC_ACQUIRE", "ipi_ready, __ATOMIC_ACQUIRE",
              "apic_id >= 0xFFu"):
    if token not in registry_cpu:
        raise SystemExit(f"reschedule CPU validator is missing: {token}")
for token in ("pros_smp_ipi_send_reschedule_local(", "sent_count_out"):
    if token not in send_all:
        raise SystemExit(f"reschedule peer fanout is missing: {token}")
for token in ("pros_apic_send_ipi(", "PROS_APIC_IPI_FIXED",
              "PROS_APIC_VECTOR_RESCHEDULE"):
    if token not in hardware_send:
        raise SystemExit(f"hardware reschedule sender is missing: {token}")
if "pros_smp_ipi_kick_online_cpus()" not in wake:
    raise SystemExit("thread wake must notify online IPI-ready peers")
if "pros_smp_ipi_kick_online_cpus()" not in runtime_reschedule:
    raise SystemExit("UEFI runtime test must send the real hardware reschedule IPI fanout")
for token in ("smp_ipi_entry_count", "smp_ipi_eoi_count",
              "reschedule_pending", "cpu->online", "cpu->ipi_ready",
              "delivery_retired", "remote_targets"):
    if token not in runtime_reschedule:
        raise SystemExit(f"runtime reschedule IPI proof is missing: {token}")
for token in ("KERNEL_SMP_RUNTIME_STRESS_ROUNDS",
              "for (uint32_t round = 0u;"):
    if token not in kernel or token not in runtime_reschedule:
        raise SystemExit(f"repeated reschedule stress contract is missing: {token}")
round_loop = runtime_reschedule.find("for (uint32_t round = 0u;")
round_snapshot = runtime_reschedule.find("entries_before[i] = __atomic_load_n", round_loop)
round_send = runtime_reschedule.find("pros_smp_ipi_kick_online_cpus()", round_loop)
if min(round_loop, round_snapshot, round_send) < 0 or not round_loop < round_snapshot < round_send:
    raise SystemExit("each reschedule stress round must snapshot counters before sending a fresh fanout")
for token in ("ProsenjitOS: SMP runtime reschedule IPI fanout + EOI passed; remote targets=",
              "kernel_smp_runtime_reschedule_ipi_verify()"):
    if token not in kernel:
        raise SystemExit(f"live reschedule IPI milestone is missing: {token}")
if "ipi_ready, __ATOMIC_ACQUIRE" not in dispatch:
    raise SystemExit("hardware dispatch must fail closed until per-CPU IPI readiness")
if "kernel_cpu_lapic_probe()" not in dispatch:
    raise SystemExit("hardware dispatch must require validated LAPIC mapping")

claim = handler.find("__atomic_compare_exchange_n(&cpu->tlb_ipi_busy, &expected, 3u")
invalidate = handler.find("invalidate(context, virtual_address)")
ack = handler.find("tlb_ipi_ack_generation, request")
release = handler.find("abandoned == request ? 2u : 1u")
if min(claim, invalidate, ack, release) < 0 or not (claim < invalidate < ack < release):
    raise SystemExit("TLB handler must retain exclusive ownership through ACK publication")
completion_invalidate = completion.find("completion->ops->invalidate_page(")
completion_eoi = completion.find("completion->ops->eoi(")
completion_count = completion.find("smp_ipi_eoi_count")
completion_ack_path = local_dispatch.find("pros_smp_ipi_invalidate_and_eoi")
if min(completion_invalidate, completion_eoi, completion_count,
       completion_ack_path) < 0 or not (
        completion_invalidate < completion_eoi < completion_count):
    raise SystemExit(
        "successful TLB completion must INVLPG, EOI, count EOI, then return to ACK publication")
if "busy == 3u" not in local_dispatch:
    raise SystemExit("duplicate TLB delivery must be suppressed while a handler owns the generation")
if "(state != 1u && state != 2u && state != 3u)" not in finish:
    raise SystemExit("TLB timeout must preserve an in-flight handler-owned generation")
if "if (state == 3u)" not in finish:
    raise SystemExit("TLB finish must not recycle a handler-owned generation before release")
if "state == 1u || state == 3u" not in finish:
    raise SystemExit("TLB timeout must publish abandonment during handler ownership")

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
reclaim_prepare = body(kernel, "static int kernel_smp_runtime_tlb_reclaim_prepare(")
runtime_reclaim = body(kernel, "static int kernel_smp_runtime_tlb_reclaim_verify(")
kernel_main = body(kernel, "void kernel_main(")
if "#define KERNEL_SMP_RUNTIME_STRESS_ROUNDS 4u" not in kernel:
    raise SystemExit("SMP runtime stress must require exactly four serialized rounds")
for token in ("address_space_map_user_page_owned(",
              "address_space_translate_user("):
    if token not in reclaim_prepare:
        raise SystemExit(f"TLB stress mapping preparation is missing: {token}")
for token in ("virtual_address", "address_space_unmap_user_page(",
              "tlb_ipi_request_generation", "tlb_ipi_ack_generation",
              "tlb_ipi_invalidation_count", "smp_ipi_eoi_count",
              "physical_page_is_allocated(physical_page) != 0",
              "round >= KERNEL_SMP_RUNTIME_STRESS_ROUNDS"):
    if token not in runtime_reclaim:
        raise SystemExit(f"per-round remote TLB reclaim proof is missing: {token}")
prep_loop = kernel_main.find("for (uint32_t round = 0u;")
prep_call = kernel_main.find("kernel_smp_runtime_tlb_reclaim_prepare(", prep_loop)
admit_call = kernel_main.find("kernel_ap_admit_ready_cpus(", prep_call)
verify_loop = kernel_main.find("for (uint32_t round = 0u;", admit_call)
verify_call = kernel_main.find("kernel_smp_runtime_tlb_reclaim_verify(", verify_loop)
if min(prep_loop, prep_call, admit_call, verify_loop, verify_call) < 0 or not (
        prep_loop < prep_call < admit_call < verify_loop < verify_call):
    raise SystemExit("four owned pages must be staged before AP admission and reclaimed only after admission")
if kernel_main.count("for (uint32_t round = 0u;") < 2:
    raise SystemExit("runtime orchestration must independently prepare and verify every TLB round")
if "reschedule_pending" not in local_h:
    raise SystemExit("CPU-local reschedule-pending state is missing")
if "registers[LAPIC_EOI / 4u] = 0u;" not in apic_hw:
    raise SystemExit("LAPIC EOI must write zero to the EOI register")
# Only the AP startup adapter may transmit hardware IPIs before AP runtime
# admission. Restrict those early commands to bounded physical-unicast INIT/SIPI.
init_adapter = body(kernel, "static int kernel_ap_startup_send_init(")
sipi_adapter = body(kernel, "static int kernel_ap_startup_send_sipi(")
startup = body(kernel, "static int kernel_ap_startup_all(")
entry = body(kernel, "void pros_ap_kernel_entry(")
if kernel.count("pros_apic_send_ipi(") != 2:
    raise SystemExit("only the bounded AP INIT/SIPI adapters may transmit hardware IPIs")
for token in ("probe != &boot_lapic_probe",
              "destination_apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT",
              "PROS_APIC_IPI_INIT"):
    if token not in init_adapter:
        raise SystemExit(f"AP INIT adapter missing physical-unicast guard: {token}")
for token in ("probe != &boot_lapic_probe",
              "destination_apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT",
              "startup_vector == 0u",
              "PROS_APIC_IPI_STARTUP"):
    if token not in sipi_adapter:
        raise SystemExit(f"AP SIPI adapter missing physical-unicast guard: {token}")
for token in ("pros_ap_startup_start_validated(",
              "kernel_ap_startup_send_init",
              "kernel_ap_startup_send_sipi"):
    if token not in startup:
        raise SystemExit(f"AP startup coordinator is missing bounded callback: {token}")
for token in ("cpu->online, __ATOMIC_ACQUIRE",
              "cpu->ipi_ready, __ATOMIC_ACQUIRE"):
    if token not in entry:
        raise SystemExit(f"AP C-entry validation is missing: {token}")
if "pros_cpu_runtime_mark_ready(" in entry or "PROS_AP_STARTUP_STATE_READY" in entry:
    raise SystemExit("AP C-entry must defer READY until bootstrap-stack timer validation")
if "pros_cpu_runtime_mark_online" in entry or "cpu->online, 1u" in entry:
    raise SystemExit("AP C-entry must not publish ONLINE")
periodic_timer = entry.find("pros_apic_lapic_timer_start_periodic(")
ipi_ready = entry.find("__atomic_store_n(&cpu->ipi_ready, 1u, __ATOMIC_RELEASE)")
stack_switch = entry.find("kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)")
if min(periodic_timer, ipi_ready, stack_switch) < 0 or not (
        periodic_timer < ipi_ready < stack_switch):
    raise SystemExit("AP IPI readiness must follow timer setup before bootstrap-stack handoff")

entry_startup = body(kernel, "void pros_ap_kernel_entry(")
ready_idle = body(kernel, "void kernel_ap_ready_idle_entry(")
bootstrap_handoff = body(kernel, "void kernel_ap_idle_on_bootstrap_stack(")
admit = body(kernel, "static int kernel_ap_admit_ready_cpus(")

# The first periodic timer/EOI is validated in AP C-entry before the
# final private bootstrap stack handoff.
for token in ("periodic_ticks_before", "periodic_eoi_before",
              "periodic_timer_delivered",
              "kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)"):
    if token not in entry_startup:
        raise SystemExit(f"AP C-entry periodic timer proof is missing: {token}")
entry_positions = [entry_startup.find(token) for token in (
    "periodic_ticks_before", "periodic_eoi_before",
    "periodic_timer_delivered",
    "kernel_ap_idle_on_bootstrap_stack(cpu, mailbox)")]
if not all(pos >= 0 for pos in entry_positions) or entry_positions != sorted(entry_positions):
    raise SystemExit("AP C-entry must prove periodic timer/EOI before final stack handoff")

# READY is published from the final stack after confirming the C-entry proof;
# do not wait for another pre-READY timer event against the BSP deadline.
for token in ("timer_local_tick_count, __ATOMIC_ACQUIRE) < 2u",
              "lapic_timer_eoi_count, __ATOMIC_ACQUIRE) < 2u",
              "pros_cpu_runtime_mark_ready(",
              "PROS_AP_STARTUP_STATE_READY",
              "kernel_ap_idle_wait_loop(cpu)"):
    if token not in ready_idle:
        raise SystemExit(f"bootstrap READY helper is missing: {token}")
if "periodic_ticks_before" in ready_idle or "periodic_timer_delivered" in ready_idle:
    raise SystemExit("bootstrap READY helper must not perform a second pre-READY timer wait")
ready_positions = [ready_idle.find(token) for token in (
    "timer_local_tick_count", "pros_cpu_runtime_mark_ready(",
    "PROS_AP_STARTUP_STATE_READY", "kernel_ap_idle_wait_loop(cpu)")]
if not all(pos >= 0 for pos in ready_positions) or ready_positions != sorted(ready_positions):
    raise SystemExit("runtime/mailbox READY must follow C-entry timer proof")

# The final bootstrap/idle stack must take a subsequent timer/EOI after the
# BSP publishes ONLINE; keep that independent of READY polling.
for token in ("pros_cpu_runtime_mark_online(",
              "__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)",
              "timer_ticks_before", "timer_eoi_before",
              "timer_progress", '"post-ONLINE-timer/EOI"'):
    if token not in admit:
        raise SystemExit(f"post-ONLINE final-stack timer/EOI gate is missing: {token}")
tick_snapshot = admit.find("timer_ticks_before[i] =")
eoi_snapshot = admit.find("timer_eoi_before[i] =")
online_publish = admit.find("__atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE)")
timer_wait = admit.find("timer_progress = 1u")
baseline_snapshot = admit.rfind(
    "pros_cpu_local_timer_stats_snapshot_retry(", 0, online_publish)
ordering = (baseline_snapshot < tick_snapshot < online_publish < timer_wait and
            baseline_snapshot < eoi_snapshot < online_publish < timer_wait)
if min(baseline_snapshot, online_publish, tick_snapshot, eoi_snapshot, timer_wait) < 0 or not ordering:
    raise SystemExit(
        "coherent timer baseline must precede ONLINE and final-stack timer/EOI must follow it; "
        f"indices baseline={baseline_snapshot} tick={tick_snapshot} eoi={eoi_snapshot} "
        f"online={online_publish} progress={timer_wait} admit_len={len(admit)}; "
        f"has_retry_api={'pros_cpu_local_timer_stats_snapshot_retry(' in admit}; "
        f"has_budget={'PROS_CPU_LOCAL_TIMER_STATS_BOOT_RETRIES' in admit}")

for token in ("call kernel_ap_ready_idle_entry", "movq %2, %%rsi",
              "movq %1, %%rdi", "movq %0, %%rsp"):
    if token not in bootstrap_handoff:
        raise SystemExit(f"bootstrap stack handoff missing: {token}")
outside_adapters = kernel.replace(init_adapter, "").replace(sipi_adapter, "")
if "pros_apic_send_ipi(" in outside_adapters:
    raise SystemExit("TLB/reschedule or other runtime IPI send is not yet admitted")

print("TLB/reschedule IPI IDT, dispatch, EOI and generation/quarantine contracts passed; four serialized fanout rounds and four per-page remote TLB reclaim rounds are required; C-entry timer proof precedes READY and final-stack timer/EOI is checked after ONLINE.")
PY

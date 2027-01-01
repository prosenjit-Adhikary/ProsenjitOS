#!/usr/bin/env python3
"""Run exact-artifact 2/4-vCPU UEFI SMP v1 acceptance (50 consecutive each)."""
from __future__ import annotations
import hashlib, os, re, shutil, signal, subprocess, sys, time
from pathlib import Path

RUNS = 50
TIMEOUT = 90
ERROR_RE = re.compile(r"ProsenjitOS: ERROR |ProsenjitOS: CPU exception vector|ProsenjitOS: exception error code|ProsenjitOS: triple fault")

def need(text: str, marker: str) -> None:
    if marker not in text:
        raise ValueError(f"missing mandatory marker: {marker}")

def check_log(vcpus: int, path: Path) -> None:
    text = path.read_text(errors="replace")
    ap_count = vcpus - 1
    cpus, aps = f"0x{vcpus:016X}", f"0x{ap_count:016X}"
    active = f"0x{(1 << vcpus) - 1:016X}"
    required = (
        f"ProsenjitOS: ACPI MADT parsed; CPUs={cpus}",
        "ProsenjitOS: APIC MSR access/fault-containment self-test passed",
        "ProsenjitOS: physical memory deep invariant self-test passed",
        "ProsenjitOS: paging deep invariant self-test passed",
        "ProsenjitOS: process lifecycle/parent/exit-wait test passed",
        "ProsenjitOS: process-exit IPC waiter cleanup regression passed",
        "ProsenjitOS: SMP execution-trust N-18b/c real multi-CPU winner-order race tests passed",
        "ProsenjitOS: IPC wait-queue block/wakeup test passed",
        "ProsenjitOS: IPC waiter cancellation and wake recovery regression passed",
        "ProsenjitOS: security runtime verification passed (process policy + kernel W^X/NX)",
        "ProsenjitOS: process lifecycle self-test passed",
        "ProsenjitOS: ProsenjitFS format/mount/allocation/journal/recovery self-test passed",
        f"ProsenjitOS: AP private IDT/GDT/TSS and bootstrap/IST stack preparation validated; candidates={aps}",
        "ProsenjitOS: BSP CPU-local registry and GDT/TSS descriptor preparation passed; APs remain offline",
        "ProsenjitOS: GS_BASE/KERNEL_GS_BASE, SWAPGS, NMI entry and FS/GS thread-state self-tests passed",
        f"ProsenjitOS: AP C-entry verified and READY; online/scheduler admission withheld; READY={aps}, ONLINE=0x0000000000000001",
        f"ProsenjitOS: AP periodic local timer runtime validation passed; ONLINE={cpus}",
        "ProsenjitOS: additional CPL3 process workers and private stacks published; count=0x0000000000000003",
        f"ProsenjitOS: AP scheduler admission states verified; process threads={aps}; idle CPUs=0x0000000000000000; kernel threads=0x0000000000000000",
        f"ProsenjitOS: SMP runtime reschedule IPI fanout + EOI passed; remote targets={aps}; rounds=0x0000000000000004",
        "ProsenjitOS: CPL3 syscall per-thread RSP0 and five-word frame validation passed",
        "ProsenjitOS: CPL3 user-visible handoff probe published; process-local counter=0",
        "ProsenjitOS: CPL3 spare process worker queued after AP admission; runnable worker reserve=0x0000000000000001",
        f"ProsenjitOS: SMP multi-CPU process/thread teardown and deferred stack reclamation passed; remote targets={aps}",
        "ProsenjitOS: SMP TLB stack-reap late-ACK timeout, EOI, frame quarantine and same-generation retry passed; CPU=",
        "ProsenjitOS: CPL3 user-mode and IPC syscall test passed",
    )
    for marker in required:
        need(text, marker)
    online_re = re.compile(r"ProsenjitOS: AP online/scheduler admission passed; CPU=(0x[0-9A-Fa-f]{16}); local timer ticks=(0x[0-9A-Fa-f]{16}); local EOI=(0x[0-9A-Fa-f]{16})")
    online = online_re.findall(text)
    if len(online) != ap_count or text.count("ProsenjitOS: AP bootstrap stack validated; top=") != ap_count:
        raise ValueError(f"AP ONLINE/timer/EOI/bootstrap-stack proof count mismatch: expected {ap_count}, got {len(online)}")
    by_cpu = {int(cpu, 16): (int(ticks, 16), int(eoi, 16)) for cpu, ticks, eoi in online}
    if set(by_cpu) != set(range(1, vcpus)):
        raise ValueError(f"AP ONLINE identities differ from expected CPUs 1..{vcpus - 1}: {sorted(by_cpu)}")
    for cpu, (ticks, eoi) in by_cpu.items():
        if ticks == 0 or ticks != eoi:
            raise ValueError(f"AP {cpu} local timer/EOI counters are zero or mismatched")
        ident = f"0x{cpu:016X}"
        for marker in (
            f"ProsenjitOS: AP final bootstrap stack entered; CPU={ident}",
            f"ProsenjitOS: AP runtime READY published; CPU={ident}",
            f"ProsenjitOS: AP mailbox READY published; CPU={ident}",
            f"ProsenjitOS: AP-local LAPIC one-shot and periodic timer setup passed; CPU={ident}",
            f"ProsenjitOS: AP periodic timer scheduled a CPL3 process thread; CPU={ident}; local ticks=",
        ):
            need(text, marker)
    tlb_re = re.compile(r"ProsenjitOS: SMP runtime TLB shootdown \+ ACK \+ owned-page reclaim passed; remote targets=(0x[0-9A-Fa-f]{16}); active mask=(0x[0-9A-Fa-f]{16}); round=(0x[0-9A-Fa-f]{16})/(0x[0-9A-Fa-f]{16})")
    tlb = tlb_re.findall(text)
    if len(tlb) != 4:
        raise ValueError(f"expected exactly four TLB ACK/reclaim rounds; found {len(tlb)}")
    expected_rounds = {f"0x{i:016X}" for i in range(1, 5)}
    seen_rounds = set()
    for remote, mask, round_no, total in tlb:
        if remote != aps or mask != active or total != "0x0000000000000004":
            raise ValueError(f"TLB round has wrong remote/active mask or round count: {(remote, mask, round_no, total)}")
        seen_rounds.add(round_no)
    if seen_rounds != expected_rounds:
        raise ValueError(f"TLB round sequence incomplete or duplicated: {sorted(seen_rounds)}")
    ipc_re = re.compile(r"ProsenjitOS: SMP cross-CPU blocked IPC wake/resume passed; receiver CPU=(0x[0-9A-Fa-f]{16}); sender CPU=(0x[0-9A-Fa-f]{16})")
    ipc = ipc_re.findall(text)
    if len(ipc) != 1:
        raise ValueError(f"expected exactly one cross-CPU IPC resume proof; found {len(ipc)}")
    receiver, sender = (int(value, 16) for value in ipc[0])
    if receiver >= vcpus or sender >= vcpus or receiver == sender:
        raise ValueError("blocked IPC receiver/sender must be distinct CPUs inside the admitted topology")
    handoff_re = re.compile(r"ProsenjitOS: CPL3 timer-driven user-to-user preemption passed; handoffs=0x([0-9A-Fa-f]{16}); process handoffs=0x([0-9A-Fa-f]{16})")
    handoffs = handoff_re.findall(text)
    if len(handoffs) != 1 or int(handoffs[0][0], 16) == 0 or int(handoffs[0][1], 16) == 0:
        raise ValueError("CPL3 preemption must report nonzero thread and process handoff counters")
    if ERROR_RE.search(text):
        raise ValueError("kernel fatal/error/exception/triple-fault marker present")

def digest(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()

def run_until_completion_marker(command: list[str], serial: Path,
                                timeout: int = TIMEOUT) -> str:
    """
    Run one disposable QEMU instance until the kernel emits its final
    completion marker. A hard timeout still fails a boot that never reaches
    that marker. The serial file remains open until QEMU is reaped.
    """
    marker = "ProsenjitOS: CPL3 user-mode and IPC syscall test passed"
    started = time.monotonic()
    stopped_after_marker = False
    timed_out = False

    def stop_process_group(process: subprocess.Popen[bytes]) -> None:
        try:
            os.killpg(process.pid, signal.SIGTERM)
        except ProcessLookupError:
            pass
        try:
            process.wait(timeout=2)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(process.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
            process.wait()

    with serial.open("wb") as output:
        process = subprocess.Popen(
            command,
            stdout=output,
            stderr=subprocess.STDOUT,
            start_new_session=True,
        )
        boot_error = ""
        while process.poll() is None:
            if serial.exists():
                try:
                    tail = serial.read_bytes()[-8192:].decode("utf-8", errors="replace")
                except OSError:
                    tail = ""
                if marker in tail:
                    stopped_after_marker = True
                    break
                error_match = ERROR_RE.search(tail)
                if error_match:
                    boot_error = tail[error_match.start():].splitlines()[0]
                    break
            if time.monotonic() - started >= timeout:
                timed_out = True
                break
            time.sleep(0.05)

        if stopped_after_marker or timed_out or boot_error:
            stop_process_group(process)
        else:
            process.wait()

    final_text = serial.read_text(errors="replace")
    if boot_error:
        raise RuntimeError(f"QEMU emitted an early kernel error: {boot_error}; serial={serial}")
    if timed_out and marker not in final_text:
        raise TimeoutError(
            f"QEMU did not emit final completion marker within {timeout}s; serial={serial}"
        )
    if marker not in final_text:
        raise RuntimeError(
            f"QEMU exited before final completion marker (exit={process.returncode}); serial={serial}"
        )
    if not stopped_after_marker and process.returncode != 0:
        raise RuntimeError(
            f"QEMU exited unexpectedly after completion marker (exit={process.returncode}); serial={serial}"
        )
    return "terminated-after-final-marker" if stopped_after_marker else f"exit-{process.returncode}"



def fixture(vcpus: int, path: Path) -> None:
    ap_count = vcpus - 1
    cpus, aps = f"0x{vcpus:016X}", f"0x{ap_count:016X}"
    active = f"0x{(1 << vcpus) - 1:016X}"
    lines = [
        f"ProsenjitOS: ACPI MADT parsed; CPUs={cpus}",
        "ProsenjitOS: APIC MSR access/fault-containment self-test passed",
        "ProsenjitOS: physical memory deep invariant self-test passed",
        "ProsenjitOS: paging deep invariant self-test passed",
        "ProsenjitOS: process lifecycle/parent/exit-wait test passed",
        "ProsenjitOS: process-exit IPC waiter cleanup regression passed",
        "ProsenjitOS: SMP execution-trust N-18b/c real multi-CPU winner-order race tests passed",
        "ProsenjitOS: IPC wait-queue block/wakeup test passed",
        "ProsenjitOS: IPC waiter cancellation and wake recovery regression passed",
        "ProsenjitOS: security runtime verification passed (process policy + kernel W^X/NX)",
        "ProsenjitOS: process lifecycle self-test passed",
        "ProsenjitOS: ProsenjitFS format/mount/allocation/journal/recovery self-test passed",
        f"ProsenjitOS: AP private IDT/GDT/TSS and bootstrap/IST stack preparation validated; candidates={aps}",
        "ProsenjitOS: BSP CPU-local registry and GDT/TSS descriptor preparation passed; APs remain offline",
        "ProsenjitOS: GS_BASE/KERNEL_GS_BASE, SWAPGS, NMI entry and FS/GS thread-state self-tests passed",
        f"ProsenjitOS: AP C-entry verified and READY; online/scheduler admission withheld; READY={aps}, ONLINE=0x0000000000000001",
        f"ProsenjitOS: AP periodic local timer runtime validation passed; ONLINE={cpus}",
        "ProsenjitOS: additional CPL3 process workers and private stacks published; count=0x0000000000000003",
        f"ProsenjitOS: AP scheduler admission states verified; process threads={aps}; idle CPUs=0x0000000000000000; kernel threads=0x0000000000000000",
        f"ProsenjitOS: SMP runtime reschedule IPI fanout + EOI passed; remote targets={aps}; rounds=0x0000000000000004",
        "ProsenjitOS: CPL3 syscall per-thread RSP0 and five-word frame validation passed",
        "ProsenjitOS: CPL3 user-visible handoff probe published; process-local counter=0",
        "ProsenjitOS: CPL3 spare process worker queued after AP admission; runnable worker reserve=0x0000000000000001",
        "ProsenjitOS: CPL3 timer-driven user-to-user preemption passed; handoffs=0x0000000000000001; process handoffs=0x0000000000000001",
        f"ProsenjitOS: SMP multi-CPU process/thread teardown and deferred stack reclamation passed; remote targets={aps}",
        "ProsenjitOS: SMP TLB stack-reap late-ACK timeout, EOI, frame quarantine and same-generation retry passed; CPU=0x0000000000000001",
        "ProsenjitOS: SMP cross-CPU blocked IPC wake/resume passed; receiver CPU=0x0000000000000000; sender CPU=0x0000000000000001",
        "ProsenjitOS: CPL3 user-mode and IPC syscall test passed",
    ]
    for cpu in range(1, vcpus):
        ident = f"0x{cpu:016X}"
        lines.extend((
            "ProsenjitOS: AP bootstrap stack validated; top=0x00000000003BD8C0",
            f"ProsenjitOS: AP final bootstrap stack entered; CPU={ident}",
            f"ProsenjitOS: AP runtime READY published; CPU={ident}",
            f"ProsenjitOS: AP mailbox READY published; CPU={ident}",
            f"ProsenjitOS: AP-local LAPIC one-shot and periodic timer setup passed; CPU={ident}",
            f"ProsenjitOS: AP online/scheduler admission passed; CPU={ident}; local timer ticks=0x0000000000000010; local EOI=0x0000000000000010",
            f"ProsenjitOS: AP periodic timer scheduled a CPL3 process thread; CPU={ident}; local ticks=0x0000000000000010",
        ))
    for round_no in range(1, 5):
        lines.append(f"ProsenjitOS: SMP runtime TLB shootdown + ACK + owned-page reclaim passed; remote targets={aps}; active mask={active}; round=0x{round_no:016X}/0x0000000000000004")
    path.write_text("\n".join(lines) + "\n")

def self_test() -> None:
    import tempfile
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        for vcpus in (2, 4):
            positive = root / f"{vcpus}cpu.log"
            fixture(vcpus, positive)
            check_log(vcpus, positive)
            bad_ipc = root / f"{vcpus}cpu-bad-ipc.log"
            bad_ipc.write_text(positive.read_text().replace("sender CPU=0x0000000000000001", "sender CPU=0x0000000000000000"))
            try:
                check_log(vcpus, bad_ipc)
            except ValueError:
                pass
            else:
                raise AssertionError("same-CPU IPC fixture was accepted")
            bad_tlb = root / f"{vcpus}cpu-bad-tlb.log"
            bad_tlb.write_text("\n".join(line for line in positive.read_text().splitlines() if "round=0x0000000000000004/0x0000000000000004" not in line))
            try:
                check_log(vcpus, bad_tlb)
            except ValueError:
                pass
            else:
                raise AssertionError("incomplete TLB ACK fixture was accepted")
            missing_late_ack = root / f"{vcpus}cpu-missing-late-ack.log"
            missing_late_ack.write_text(
                positive.read_text().replace(
                    "ProsenjitOS: SMP TLB stack-reap late-ACK timeout, EOI, frame quarantine and same-generation retry passed; CPU=0x0000000000000001",
                    ""
                )
            )
            try:
                check_log(vcpus, missing_late_ack)
            except ValueError:
                pass
            else:
                raise AssertionError("missing N-17 late-ACK retry marker was accepted")
    with tempfile.TemporaryDirectory() as directory:
        root = Path(directory)
        probe = root / "early-stop.serial.log"
        command = [
            sys.executable, "-c",
            "import sys,time; print('ProsenjitOS: CPL3 user-mode and IPC syscall test passed'); sys.stdout.flush(); time.sleep(5)",
        ]
        status = run_until_completion_marker(command, probe, timeout=2)
        if status != "terminated-after-final-marker":
            raise AssertionError(f"QEMU marker stop did not terminate early: {status}")
    print("SMP repeat harness self-test PASS: 2/4-vCPU markers, AP timer/EOI, cross-CPU IPC, CPL3 counters, four TLB rounds, and bounded early QEMU stop.")

def main() -> int:
    if sys.argv[1:] == ["--self-test"]:
        self_test()
        return 0
    if len(sys.argv) != 7:
        print(__doc__, file=sys.stderr)
        return 2
    iso, code, vars_template, out_dir = map(Path, sys.argv[1:5])
    expected_workflow_sha, expected_source_sha = sys.argv[5:7]
    actual_workflow_sha = subprocess.check_output(["git", "rev-parse", "HEAD"], text=True).strip()
    event = os.environ.get("GITHUB_EVENT_NAME", "")
    actual_source_sha = subprocess.check_output(["git", "rev-parse", "--verify", "HEAD^2"], text=True).strip() if event == "pull_request" else actual_workflow_sha
    if not re.fullmatch(r"[0-9a-fA-F]{40}", expected_workflow_sha) or actual_workflow_sha != expected_workflow_sha:
        raise SystemExit(f"workflow candidate SHA mismatch: actual={actual_workflow_sha}, expected={expected_workflow_sha}")
    if not re.fullmatch(r"[0-9a-fA-F]{40}", expected_source_sha) or actual_source_sha != expected_source_sha:
        raise SystemExit(f"PR/source SHA mismatch: actual={actual_source_sha}, expected={expected_source_sha}")
    for path, name in ((iso, "ISO"), (code, "OVMF_CODE"), (vars_template, "OVMF_VARS template")):
        if not path.is_file() or path.stat().st_size == 0:
            raise SystemExit(f"{name} is missing or empty: {path}")
    if out_dir.exists() and any(out_dir.iterdir()):
        raise SystemExit(f"refusing to reuse non-empty repeat-test output directory: {out_dir}")
    out_dir.mkdir(parents=True, exist_ok=True)
    iso_sha = digest(iso)
    rows = ["vcpus\trun\tqemu_exit\tresult\tcandidate_sha\tsource_sha\tiso_sha\tserial_sha\tdebug_sha"]
    summary = out_dir / "summary.tsv"
    for vcpus in (2, 4):
        for run in range(1, RUNS + 1):
            run_dir = out_dir / f"{vcpus}cpu"
            run_dir.mkdir(parents=True, exist_ok=True)
            vars_file = run_dir / f"OVMF_VARS_run_{run:02d}.fd"
            serial = run_dir / f"run_{run:02d}.serial.log"
            debug = run_dir / f"run_{run:02d}.debug.log"
            shutil.copyfile(vars_template, vars_file)
            command = [
                "qemu-system-x86_64",
                "-machine", "q35,accel=tcg", "-cpu", "max", "-m", "1536M",
                "-smp", str(vcpus),
                "-drive", f"if=pflash,format=raw,unit=0,file={code},readonly=on",
                "-drive", f"if=pflash,format=raw,unit=1,file={vars_file}",
                "-boot", "order=d", "-cdrom", str(iso), "-device", "qemu-xhci,id=usb",
                "-display", "none", "-serial", "stdio", "-no-reboot", "-no-shutdown",
                "-d", "guest_errors", "-D", str(debug),
            ]
            print(f"::group::SMP repeat {vcpus}-vCPU run {run}/50; candidate={actual_workflow_sha}; source={actual_source_sha}; ISO={iso_sha}", flush=True)
            try:
                qemu_status = run_until_completion_marker(command, serial, TIMEOUT)
            except (TimeoutError, RuntimeError) as error:
                print(serial.read_text(errors="replace"), flush=True)
                if debug.exists() and debug.stat().st_size:
                    print(f"QEMU guest-error debug log for {vcpus}-vCPU run {run}/50:", flush=True)
                    print(debug.read_text(errors="replace"), flush=True)
                raise SystemExit(f"QEMU acceptance failed: vcpus={vcpus} run={run}/50: {error}; debug={debug}") from error
            print(serial.read_text(errors="replace"), flush=True)
            if debug.exists() and debug.stat().st_size:
                print(f"QEMU guest-error debug log for {vcpus}-vCPU run {run}/50:", flush=True)
                print(debug.read_text(errors="replace"), flush=True)
            try:
                check_log(vcpus, serial)
            except ValueError as error:
                raise SystemExit(f"SMP marker validation failed: vcpus={vcpus} run={run}/50: {error}; serial={serial}; debug={debug}") from error
            if digest(iso) != iso_sha:
                raise SystemExit("the immutable ISO changed during repeated boot acceptance")
            serial_sha = digest(serial)
            debug_sha = digest(debug) if debug.exists() else hashlib.sha256(b"").hexdigest()
            rows.append(f"{vcpus}\t{run}\t{qemu_status}\tPASS\t{actual_workflow_sha}\t{actual_source_sha}\t{iso_sha}\t{serial_sha}\t{debug_sha}")
            summary.write_text("\n".join(rows) + "\n")
            print(f"SMP_REPEAT_PASS vcpus={vcpus} run={run}/50 qemu_exit={qemu_status} serial_sha={serial_sha} debug_sha={debug_sha}", flush=True)
            print("::endgroup::", flush=True)
        print(f"SMP_REPEAT_SERIES_PASS vcpus={vcpus} passed=50 failed=0 candidate={actual_workflow_sha}", flush=True)
    report = [
        "## SMP v1 repeated UEFI/OVMF acceptance", "",
        f"Workflow candidate SHA: {actual_workflow_sha}",
        f"PR/source SHA: {actual_source_sha}",
        f"Immutable ISO SHA-256: {iso_sha}",
        f"Per-run serial/debug logs: {out_dir} (runs 01–50 per CPU count)",
        "Result: **2-vCPU 50/50 PASS; 4-vCPU 50/50 PASS**", "",
        "| vCPUs | Consecutive boots | Result |", "|---:|---:|---|",
        "| 2 | 50/50 | PASS |", "| 4 | 50/50 | PASS |",
    ]
    summary_md = os.environ.get("GITHUB_STEP_SUMMARY")
    if summary_md:
        with open(summary_md, "a", encoding="utf-8") as stream:
            stream.write("\n".join(report) + "\n")
    print(f"SMP_V1_REPEAT_ACCEPTANCE_PASS candidate={actual_workflow_sha} source={actual_source_sha} iso_sha={iso_sha} 2-vcpu=50/50 4-vcpu=50/50")
    return 0

if __name__ == "__main__":
    raise SystemExit(main())

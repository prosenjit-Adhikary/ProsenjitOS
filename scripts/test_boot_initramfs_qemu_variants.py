#!/usr/bin/env python3
"""Boot every initramfs fixture and assert real /init rejection in QEMU."""

from pathlib import Path
import subprocess
import sys
import tempfile
import time


ROOT = Path(__file__).resolve().parent.parent
BUILD = ROOT / "build"
ISO_TREE = BUILD / "isodir"
FIXTURE_BUILDER = ROOT / "scripts" / "create_boot_test_initramfs.py"
VARIANTS = ("unknown-key", "missing-manifest", "malformed-manifest",
            "digest-mismatch")
ROOT_MOUNT_MARKER = (
    "ProsenjitOS: initramfs read-only VFS root mount and "
    "file/directory I/O passed"
)
INIT_QUARANTINE_MARKER = (
    "ProsenjitOS: initramfs /init negative admission fixture quarantined fail-closed"
)


def run(command: list[str], *, label: str) -> subprocess.CompletedProcess:
    result = subprocess.run(
        command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
        text=True, check=False,
    )
    if result.returncode != 0:
        raise RuntimeError(
            f"{label} failed with exit {result.returncode}:\n"
            f"{result.stdout[-12000:]}"
        )
    return result


def run_qemu_until_markers(
    command: list[str], *, serial_log: Path, markers: tuple[str, ...],
    timeout_seconds: float = 15.0,
) -> tuple[subprocess.CompletedProcess, str]:
    """Stop QEMU only after this invocation has emitted every required marker."""
    # Never let output from a previous invocation satisfy this boot's checks.
    serial_log.parent.mkdir(parents=True, exist_ok=True)
    serial_log.unlink(missing_ok=True)

    # A file-backed capture avoids blocking QEMU if its diagnostic stdout fills
    # an unread PIPE while the serial assertions are being polled.
    with tempfile.TemporaryFile(mode="w+t", encoding="utf-8") as qemu_output:
        process = subprocess.Popen(
            command, stdout=qemu_output, stderr=subprocess.STDOUT, text=True,
        )
        deadline = time.monotonic() + timeout_seconds

        def captured_output() -> str:
            qemu_output.flush()
            qemu_output.seek(0)
            return qemu_output.read()

        def stop_process() -> None:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=2)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()

        try:
            while time.monotonic() < deadline:
                # Require a file created by this QEMU process, not a stale log.
                if serial_log.is_file():
                    serial = serial_log.read_text(
                        encoding="utf-8", errors="replace",
                    )
                    if all(marker in serial for marker in markers):
                        stop_process()
                        return (
                            subprocess.CompletedProcess(
                                command, process.returncode, captured_output(),
                            ),
                            serial,
                        )

                if process.poll() is not None:
                    process.wait()
                    serial = (
                        serial_log.read_text(encoding="utf-8", errors="replace")
                        if serial_log.is_file() else ""
                    )
                    return (
                        subprocess.CompletedProcess(
                            command, process.returncode, captured_output(),
                        ),
                        serial,
                    )
                time.sleep(0.05)

            stop_process()
            serial = (
                serial_log.read_text(encoding="utf-8", errors="replace")
                if serial_log.is_file() else ""
            )
            raise RuntimeError(
                f"QEMU did not reach all boot markers within "
                f"{timeout_seconds:.1f}s; serial tail:\n{serial[-12000:]}\n"
                f"QEMU output:\n{captured_output()[-4000:]}"
            )
        finally:
            stop_process()


def main() -> int:
    kernel = ISO_TREE / "boot" / "prosenjit.elf"
    grub_cfg = ISO_TREE / "boot" / "grub" / "grub.cfg"
    if not kernel.is_file() or not grub_cfg.is_file():
        raise RuntimeError(
            "ISO staging tree is incomplete; build the boot ISO before "
            "running initramfs admission QEMU fixture tests"
        )

    variant_dir = BUILD / "initramfs-qemu-variants"
    variant_dir.mkdir(parents=True, exist_ok=True)

    for variant in VARIANTS:
        archive = ISO_TREE / "boot" / "initramfs.cpio"
        iso = variant_dir / f"{variant}.iso"
        serial_log = variant_dir / f"{variant}.serial.log"
        expected_entries = 3 if variant == "missing-manifest" else 4

        run(
            [sys.executable, str(FIXTURE_BUILDER), str(archive),
             "--variant", variant],
            label=f"{variant} fixture generation",
        )
        run(
            ["grub-mkrescue", "-o", str(iso), str(ISO_TREE)],
            label=f"{variant} ISO creation",
        )

        archive_marker = (
            "ProsenjitOS: GRUB initramfs CPIO newc archive validated; "
            f"entries = 0x{expected_entries:016x}"
        )
        required_markers = (
            "ProsenjitOS: x86-64 long mode active",
            "ProsenjitOS: GRUB initramfs module metadata accepted",
            archive_marker,
            ROOT_MOUNT_MARKER,
            INIT_QUARANTINE_MARKER,
        )
        # Do not burn the full timeout after successful boot assertions.
        qemu, serial = run_qemu_until_markers(
            [
                "qemu-system-x86_64",
                "-m", "1536M",
                "-boot", "order=d",
                "-cdrom", str(iso),
                "-display", "none",
                "-serial", f"file:{serial_log}",
                "-no-reboot",
                "-no-shutdown",
            ],
            serial_log=serial_log,
            markers=required_markers,
        )
        if qemu.returncode not in (0, -15):
            raise RuntimeError(
                f"{variant} QEMU exited unexpectedly ({qemu.returncode}):\n"
                f"{qemu.stdout[-12000:]}"
            )
        if not serial_log.is_file():
            raise RuntimeError(f"{variant} QEMU did not create serial output")

        for marker in required_markers:
            if marker not in serial:
                raise RuntimeError(
                    f"{variant} QEMU boot missed required marker: {marker}\n"
                    f"Serial tail:\n{serial[-12000:]}\n"
                    f"QEMU output:\n{qemu.stdout[-4000:]}"
                )

        print(
            f"PASS: {variant} initramfs QEMU boot; "
            f"CPIO entries={expected_entries}; root I/O and /init fail-closed quarantine passed"
        )

    print("All initramfs fixture QEMU boots passed; real /init negative admission and quarantine were exercised. Production trusted /init launch is not exercised.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError) as error:
        print(f"::error::{error}", file=sys.stderr)
        raise SystemExit(1)

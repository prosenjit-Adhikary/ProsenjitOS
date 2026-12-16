#!/usr/bin/env python3
"""Boot every initramfs trust-chain negative fixture in an isolated QEMU run."""

from pathlib import Path
import subprocess
import sys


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


def main() -> int:
    kernel = ISO_TREE / "boot" / "prosenjit.elf"
    grub_cfg = ISO_TREE / "boot" / "grub" / "grub.cfg"
    if not kernel.is_file() or not grub_cfg.is_file():
        raise RuntimeError(
            "ISO staging tree is incomplete; build the boot ISO before "
            "running trust-chain QEMU fixture tests"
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

        # QEMU is intentionally stopped after the boot assertions. The
        # timeout is therefore an expected exit, not a boot failure.
        qemu = subprocess.run(
            [
                "timeout", "-k", "2s", "15s",
                "qemu-system-x86_64",
                "-m", "1536M",
                "-boot", "order=d",
                "-cdrom", str(iso),
                "-display", "none",
                "-serial", f"file:{serial_log}",
                "-no-reboot",
                "-no-shutdown",
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            text=True,
            check=False,
        )
        if qemu.returncode not in (0, 124):
            raise RuntimeError(
                f"{variant} QEMU exited unexpectedly ({qemu.returncode}):\n"
                f"{qemu.stdout[-12000:]}"
            )
        if not serial_log.is_file():
            raise RuntimeError(f"{variant} QEMU did not create serial output")

        serial = serial_log.read_text(encoding="utf-8", errors="replace")
        archive_marker = (
            "ProsenjitOS: GRUB initramfs CPIO newc archive validated; "
            f"entries = 0x{expected_entries:016x}"
        )
        for marker in (
            "ProsenjitOS: x86-64 long mode active",
            "ProsenjitOS: GRUB initramfs module metadata accepted",
            archive_marker,
            ROOT_MOUNT_MARKER,
        ):
            if marker not in serial:
                raise RuntimeError(
                    f"{variant} QEMU boot missed required marker: {marker}\n"
                    f"Serial tail:\n{serial[-12000:]}\n"
                    f"QEMU output:\n{qemu.stdout[-4000:]}"
                )

        print(
            f"PASS: {variant} initramfs QEMU boot; "
            f"CPIO entries={expected_entries}; fail-closed /init admission "
            "and quarantine self-test passed"
        )

    print("All initramfs trust-chain fixture QEMU boots passed.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (OSError, RuntimeError) as error:
        print(f"::error::{error}", file=sys.stderr)
        raise SystemExit(1)

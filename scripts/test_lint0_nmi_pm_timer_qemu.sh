#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
TEST_DIR="$BUILD/lint0-nmi-pm-timer-test"
OBJECT_LIST="$BUILD/kernel-objects.list"

[[ -f "$BUILD/prosenjit.elf" && -f "$OBJECT_LIST" && -f "$BUILD/usb-msc-test.img" ]] || {
    echo "normal kernel build and ordered object list are required first" >&2
    exit 1
}

CFLAGS=(
    -m64 -march=x86-64 -mtune=generic -mno-bmi2
    -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
    -fno-pie -fno-stack-protector -mno-red-zone -mno-sse -mno-mmx
    -I"$ROOT/kernel/include" -I"$ROOT/include"
    -I"$ROOT/third_party/fatfs" -I"$ROOT/third_party/fatfs/include"
    -Wall -Wextra -Werror -O2
)

mkdir -p "$TEST_DIR/obj" "$TEST_DIR/isodir/boot/grub"
gcc "${CFLAGS[@]}" -DPROS_APIC_QEMU_TEST_FORCE_LINT0_NMI \
    -c "$ROOT/kernel/kernel.c" -o "$TEST_DIR/obj/kernel-lint0-nmi-test.o"

mapfile -t KERNEL_OBJECTS < "$OBJECT_LIST"
replaced_kernel=0
for i in "${!KERNEL_OBJECTS[@]}"; do
    if [[ "${KERNEL_OBJECTS[$i]}" == "$BUILD/obj/kernel.o" ]]; then
        KERNEL_OBJECTS[$i]="$TEST_DIR/obj/kernel-lint0-nmi-test.o"
        replaced_kernel=1
    fi
done
[[ "$replaced_kernel" == "1" ]] || {
    echo "ordered kernel object list did not contain kernel.o" >&2
    exit 1
}

ld -m elf_x86_64 -T "$ROOT/kernel/linker.ld" -nostdlib \
    -o "$TEST_DIR/prosenjit.elf" "${KERNEL_OBJECTS[@]}"
grub-file --is-x86-multiboot2 "$TEST_DIR/prosenjit.elf"
cp "$TEST_DIR/prosenjit.elf" "$TEST_DIR/isodir/boot/prosenjit.elf"
cp "$ROOT/boot/grub.cfg" "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-script-check "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-mkrescue -o "$TEST_DIR/lint0-nmi-pm-timer.iso" \
    "$TEST_DIR/isodir" >/dev/null

set +e
timeout -k 2s 40s qemu-system-x86_64 \
    -machine q35,accel=tcg -m 512M -smp 1 \
    -boot order=d -cdrom "$TEST_DIR/lint0-nmi-pm-timer.iso" \
    -device qemu-xhci,id=usb \
    -drive if=none,id=usb_msc_test,file="$BUILD/usb-msc-test.img",format=raw \
    -device usb-storage,bus=usb.0,drive=usb_msc_test \
    -display none -monitor none -serial "file:$TEST_DIR/serial.log" \
    -no-reboot -no-shutdown -d guest_errors \
    -D "$TEST_DIR/qemu-debug.log"
qemu_rc=$?
set -e

if [[ "$qemu_rc" != "124" && "$qemu_rc" != "0" ]]; then
    echo "LINT0-NMI PM timer QEMU exited unexpectedly: $qemu_rc" >&2
    tail -n 100 "$TEST_DIR/serial.log" >&2 || true
    tail -n 100 "$TEST_DIR/qemu-debug.log" >&2 || true
    exit 1
fi

require_log() {
    if ! grep -Fq "$1" "$TEST_DIR/serial.log"; then
        echo "LINT0-NMI PM timer QEMU marker missing: $1" >&2
        tail -n 160 "$TEST_DIR/serial.log" >&2 || true
        tail -n 100 "$TEST_DIR/qemu-debug.log" >&2 || true
        exit 1
    fi
}

require_log "QEMU test injected BSP LINT0 NMI reservation"
require_log "BSP LINT0 reserved for NMI; ExtINT withheld; FADT PM timer selected as independent LAPIC calibration reference"
require_log "LAPIC timer one-shot calibration started against FADT PM timer"
require_log "LAPIC timer calibration and diagnostic periodic interrupt/EOI test passed; reference source=ACPI PM timer"
require_log "LAPIC fixed-vector scheduler clock active; PIT IRQ0 masked; monotonic tick counter preserved"
require_log "BSP firmware LINT NMI routes enabled"
require_log "APIC RTC GSI interrupt delivery and exactly-once EOI round-trip passed"
require_log "CPL3 user-mode and IPC syscall test passed"

if grep -Fq "LINT0 ExtINT forwarding enabled" "$TEST_DIR/serial.log"; then
    echo "reserved BSP LINT0 was incorrectly configured for ExtINT" >&2
    exit 1
fi

echo "ProsenjitOS: reserved-LINT0 FADT PM timer scheduler handoff QEMU test passed"

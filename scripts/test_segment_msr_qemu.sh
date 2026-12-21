#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
TEST_DIR="$BUILD/segment-msr-qemu-test"
OBJECT_LIST="$BUILD/kernel-objects.list"

[[ -f "$BUILD/prosenjit.elf" && -f "$OBJECT_LIST" && -f "$BUILD/usb-msc-test.img" ]] || {
    echo "normal kernel build, ordered object list, and USB test image are required first" >&2
    exit 1
}

QEMU_ACCEL=tcg
MSR_EXPECT_GP=0
if [[ -c /dev/kvm && -r /dev/kvm && -w /dev/kvm ]]; then
    QEMU_ACCEL=kvm
    MSR_EXPECT_GP=1
fi
echo "Segment-MSR QEMU accelerator: $QEMU_ACCEL; expected hardware #GP: $MSR_EXPECT_GP"

CFLAGS=(
    -m64 -march=x86-64 -mtune=generic -mno-bmi2
    -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
    -fno-pie -fno-stack-protector -mno-red-zone -mno-sse -mno-mmx
    -I"$ROOT/kernel/include" -I"$ROOT/include"
    -I"$ROOT/third_party/fatfs" -I"$ROOT/third_party/fatfs/include"
    -Wall -Wextra -Werror -O2
)

mkdir -p "$TEST_DIR/obj" "$TEST_DIR/isodir/boot/grub"
gcc "${CFLAGS[@]}" -DPROS_X86_SEGMENT_MSR_QEMU_TEST -DPROS_X86_SEGMENT_MSR_EXPECT_GP="$MSR_EXPECT_GP" \
    -c "$ROOT/kernel/kernel.c" -o "$TEST_DIR/obj/kernel-segment-msr-test.o"

mapfile -t KERNEL_OBJECTS < "$OBJECT_LIST"
replaced_kernel=0
for i in "${!KERNEL_OBJECTS[@]}"; do
    if [[ "${KERNEL_OBJECTS[$i]}" == "$BUILD/obj/kernel.o" ]]; then
        KERNEL_OBJECTS[$i]="$TEST_DIR/obj/kernel-segment-msr-test.o"
        replaced_kernel=1
    fi
done
[[ "$replaced_kernel" == "1" ]] || {
    echo "ordered object list did not contain kernel.o" >&2
    exit 1
}

ld -m elf_x86_64 -T "$ROOT/kernel/linker.ld" -nostdlib \
    -o "$TEST_DIR/prosenjit-segment-msr.elf" "${KERNEL_OBJECTS[@]}"
grub-file --is-x86-multiboot2 "$TEST_DIR/prosenjit-segment-msr.elf"
cp "$TEST_DIR/prosenjit-segment-msr.elf" "$TEST_DIR/isodir/boot/prosenjit.elf"
cp "$ROOT/boot/grub.cfg" "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-script-check "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-mkrescue -o "$TEST_DIR/prosenjit-segment-msr.iso" \
    "$TEST_DIR/isodir" >/dev/null

qemu-system-x86_64 \
    -machine q35 -accel "$QEMU_ACCEL" -cpu qemu64 -m 512M -smp 1 \
    -boot order=d -cdrom "$TEST_DIR/prosenjit-segment-msr.iso" \
    -device qemu-xhci,id=usb \
    -drive if=none,id=usb_msc_test,file="$BUILD/usb-msc-test.img",format=raw \
    -device usb-storage,bus=usb.0,drive=usb_msc_test \
    -display none -monitor none -serial "file:$TEST_DIR/serial.log" \
    -no-reboot -no-shutdown -d int,guest_errors \
    -D "$TEST_DIR/qemu-debug.log" &
qemu_pid=$!
qemu_result="timeout"
for ((attempt = 0; attempt < 180; ++attempt)); do
    if grep -Fq "ProsenjitOS: privileged segment-MSR read/write and state-preservation QEMU test passed" "$TEST_DIR/serial.log" 2>/dev/null; then
        qemu_result="passed"
        kill "$qemu_pid" 2>/dev/null || true
        wait "$qemu_pid" 2>/dev/null || true
        break
    fi
    if grep -Fq "ERROR segment-MSR" "$TEST_DIR/serial.log" 2>/dev/null; then
        qemu_result="failed"
        kill "$qemu_pid" 2>/dev/null || true
        wait "$qemu_pid" 2>/dev/null || true
        break
    fi
    if ! kill -0 "$qemu_pid" 2>/dev/null; then
        wait "$qemu_pid" || qemu_result="exited"
        break
    fi
    sleep 0.5
done
if kill -0 "$qemu_pid" 2>/dev/null; then
    kill "$qemu_pid" 2>/dev/null || true
    wait "$qemu_pid" 2>/dev/null || true
fi
[[ "$qemu_result" == "passed" ]] || {
    echo "segment-MSR QEMU runtime test did not pass (result=$qemu_result)" >&2
    tail -n 200 "$TEST_DIR/serial.log" >&2 || true
    tail -n 160 "$TEST_DIR/qemu-debug.log" >&2 || true
    exit 1
}

require_log() {
    if ! grep -Fq "$1" "$TEST_DIR/serial.log"; then
        echo "segment-MSR QEMU marker missing: $1" >&2
        tail -n 200 "$TEST_DIR/serial.log" >&2 || true
        tail -n 160 "$TEST_DIR/qemu-debug.log" >&2 || true
        exit 1
    fi
}

require_log "ProsenjitOS: privileged segment-MSR read/write and state-preservation QEMU test passed"
echo "QEMU MSR fault-path report:"
grep -E "QEMU TCG ignores reserved|reserved RDMSR #GP recovery/output preservation passed|reserved WRMSR #GP recovery passed" "$TEST_DIR/serial.log" || true
if grep -Fq "ERROR segment-MSR" "$TEST_DIR/serial.log"; then
    echo "segment-MSR QEMU self-test reported a failure" >&2
    tail -n 200 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi

echo "ProsenjitOS: privileged segment-MSR QEMU runtime test passed"

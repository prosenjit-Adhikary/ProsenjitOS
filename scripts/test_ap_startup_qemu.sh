#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build"
TEST_DIR="$BUILD/ap-startup-qemu-test"
OBJECT_LIST="$BUILD/kernel-objects.list"

[[ -f "$BUILD/prosenjit.elf" && -f "$OBJECT_LIST" && -f "$BUILD/usb-msc-test.img" ]] || {
    echo "normal kernel build, ordered object list, and USB test image are required first" >&2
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
gcc "${CFLAGS[@]}" -DPROS_AP_STARTUP_QEMU_TEST \
    -c "$ROOT/kernel/kernel.c" -o "$TEST_DIR/obj/kernel-ap-startup-test.o"

mapfile -t KERNEL_OBJECTS < "$OBJECT_LIST"
replaced_kernel=0
for i in "${!KERNEL_OBJECTS[@]}"; do
    if [[ "${KERNEL_OBJECTS[$i]}" == "$BUILD/obj/kernel.o" ]]; then
        KERNEL_OBJECTS[$i]="$TEST_DIR/obj/kernel-ap-startup-test.o"
        replaced_kernel=1
    fi
done
[[ "$replaced_kernel" == "1" ]] || {
    echo "ordered object list did not contain kernel.o" >&2
    exit 1
}

ld -m elf_x86_64 -T "$ROOT/kernel/linker.ld" -nostdlib \
    -o "$TEST_DIR/prosenjit-ap-startup.elf" "${KERNEL_OBJECTS[@]}"
grub-file --is-x86-multiboot2 "$TEST_DIR/prosenjit-ap-startup.elf"
cp "$TEST_DIR/prosenjit-ap-startup.elf" "$TEST_DIR/isodir/boot/prosenjit.elf"
cp "$ROOT/boot/grub.cfg" "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-script-check "$TEST_DIR/isodir/boot/grub/grub.cfg"
grub-mkrescue -o "$TEST_DIR/prosenjit-ap-startup.iso" \
    "$TEST_DIR/isodir" >/dev/null

set +e
timeout -k 2s 90s qemu-system-x86_64 \
    -machine q35 -accel tcg,thread=multi -cpu qemu64 -m 512M -smp 4 \
    -boot order=d -cdrom "$TEST_DIR/prosenjit-ap-startup.iso" \
    -device qemu-xhci,id=usb \
    -drive if=none,id=usb_msc_test,file="$BUILD/usb-msc-test.img",format=raw \
    -device usb-storage,bus=usb.0,drive=usb_msc_test \
    -display none -monitor none -serial "file:$TEST_DIR/serial.log" \
    -no-reboot -no-shutdown -d int,guest_errors \
    -D "$TEST_DIR/qemu-debug.log"
qemu_rc=$?
set -e

if [[ "$qemu_rc" != "124" && "$qemu_rc" != "0" ]]; then
    echo "AP-startup QEMU exited unexpectedly: $qemu_rc" >&2
    tail -n 160 "$TEST_DIR/serial.log" >&2 || true
    tail -n 160 "$TEST_DIR/qemu-debug.log" >&2 || true
    exit 1
fi

require_log() {
    if ! grep -Fq "$1" "$TEST_DIR/serial.log"; then
        echo "AP-startup QEMU marker missing: $1" >&2
        tail -n 200 "$TEST_DIR/serial.log" >&2 || true
        tail -n 160 "$TEST_DIR/qemu-debug.log" >&2 || true
        exit 1
    fi
}

require_log "SIPI candidate reserved by low-memory PMM policy = "
require_log "SIPI trampoline copied; mailbox area zeroed; AP startup remains disabled"
require_log "ProsenjitOS: AP-QEMU concurrent directed NMI rendezvous passed; all AP callbacks overlapped; APs remain offline"
require_log "ProsenjitOS: AP-QEMU concurrent fixed SMP IPI rendezvous passed; all AP handlers overlapped; exactly-once EOI per AP; APs remain offline"
require_log "ProsenjitOS: AP-QEMU remote TLB invalidation and generation ACK passed; all APs remain offline"
require_log "ProsenjitOS: AP hardware INIT/SIPI, C-entry READY, concurrent NMI/IST, fixed SMP IPI and remote TLB ACK QEMU test passed; APs started=0x0000000000000003; all CPUs remain offline except BSP"
# AP C-entry sets debug stage 7 only after GS_BASE write/readback succeeds.
# The BSP emits one stage-9 transaction record and READY logical-ID record
# after each AP completes C-entry; these are the authoritative per-AP checks.
ap_ready_stage_count="$(grep -Fc 'AP-C-stage=0x0000000000000009' "$TEST_DIR/serial.log" || true)"
[[ "$ap_ready_stage_count" == "3" ]] || {
    echo "expected all three APs to reach C-entry READY after local GS initialization; found $ap_ready_stage_count" >&2
    tail -n 200 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
ap_ready_count="$(grep -Fc 'ProsenjitOS: AP-QEMU AP READY logical ID=' "$TEST_DIR/serial.log" || true)"
[[ "$ap_ready_count" == "3" ]] || {
    echo "expected BSP READY reports for all three AP logical IDs; found $ap_ready_count" >&2
    tail -n 200 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
# READY is not AP-online publication. Require real directed NMI delivery
# and the concurrent maskable fixed-IPI barrier while APs remain unschedulable.
ap_nmi_count="$(grep -Fc 'ProsenjitOS: AP-QEMU directed NMI/IST delivery verified logical ID=' "$TEST_DIR/serial.log" || true)"
[[ "$ap_nmi_count" == "3" ]] || {
    echo "expected one BSP-verified directed NMI/IST delivery per parked AP; found $ap_nmi_count" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
if grep -Fq "ERROR AP-QEMU concurrent directed NMI rendezvous failed" "$TEST_DIR/serial.log"; then
    echo "concurrent directed AP NMI rendezvous reported a failure" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi
if grep -Fq "ERROR AP-QEMU concurrent fixed SMP IPI rendezvous failed" "$TEST_DIR/serial.log"; then
    echo "concurrent fixed SMP IPI rendezvous reported a failure" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi
ap_ipi_count="$(grep -Fc 'ProsenjitOS: AP-QEMU fixed system IPI and local EOI verified logical ID=' "$TEST_DIR/serial.log" || true)"
[[ "$ap_ipi_count" == "3" ]] || {
    echo "expected fixed IPI handler and exactly-once local EOI verification on all three APs; found $ap_ipi_count" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
ap_tlb_count="$(grep -Fc 'ProsenjitOS: AP-QEMU remote TLB generation/ack and exactly-once EOI verified logical ID=' "$TEST_DIR/serial.log" || true)"
[[ "$ap_tlb_count" == "3" ]] || {
    echo "expected one remote TLB generation/ack confirmation per AP; found $ap_tlb_count" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
ap_timer_count="$(grep -Fc 'ProsenjitOS: AP-QEMU local LAPIC timer one-shot and exactly-once EOI verified logical ID=' "$TEST_DIR/serial.log" || true)"
[[ "$ap_timer_count" == "3" ]] || {
    echo "expected exactly one local LAPIC timer interrupt and EOI on each AP; found $ap_timer_count" >&2
    tail -n 260 "$TEST_DIR/serial.log" >&2 || true
    exit 1
}
require_log "ProsenjitOS: AP-QEMU private LAPIC timer delivery passed; APs remain offline and unscheduled"
if grep -Fq "ERROR AP-QEMU local LAPIC timer test failed" "$TEST_DIR/serial.log"; then
    echo "AP-local LAPIC one-shot timer test reported a failure" >&2
    tail -n 260 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi
if grep -Fq "ERROR AP-QEMU remote TLB shootdown failed" "$TEST_DIR/serial.log"; then
    echo "remote TLB shootdown reported a failure" >&2
    tail -n 240 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi
require_log "ProsenjitOS: CPL3 user-mode and IPC syscall test passed"

if grep -Fq "ERROR AP hardware startup QEMU test failed" "$TEST_DIR/serial.log"; then
    echo "AP-startup QEMU self-test reported a failure" >&2
    tail -n 200 "$TEST_DIR/serial.log" >&2 || true
    exit 1
fi

echo "ProsenjitOS: four-vCPU AP INIT/SIPI, C-entry READY, AP-local timer, concurrent NMI/IST, fixed IPI and remote TLB ACK QEMU test passed"

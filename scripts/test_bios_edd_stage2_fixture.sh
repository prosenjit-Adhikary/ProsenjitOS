#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD_DIR="$(mktemp -d "${TMPDIR:-/tmp}/prosenjitos-edd-fixture.XXXXXX")"
trap 'rm -rf "$BUILD_DIR"' EXIT

for tool in nasm qemu-system-x86_64 timeout; do
    command -v "$tool" >/dev/null 2>&1 || {
        echo "Missing required BIOS fixture tool: $tool" >&2
        exit 1
    }
done

cat >"$BUILD_DIR/boot.asm" <<'ASM'
BITS 16
ORG 0x7C00
start:
    cli
    xor ax, ax
    mov ds, ax
    mov es, ax
    mov ss, ax
    mov sp, 0x7C00
    sti
    mov [drive], dl
    mov bx, 0x8000
    mov byte [sector], 2
    mov byte [head], 0
    mov byte [cylinder], 0
    mov byte [remaining], 24
.read_next:
    mov ah, 0x02
    mov al, 1
    mov ch, [cylinder]
    mov cl, [sector]
    mov dh, [head]
    mov dl, [drive]
    int 0x13
    jc .boot_fail
    add bx, 512
    inc byte [sector]
    cmp byte [sector], 19
    jb .advance
    mov byte [sector], 1
    inc byte [head]
    cmp byte [head], 2
    jb .advance
    mov byte [head], 0
    inc byte [cylinder]
.advance:
    dec byte [remaining]
    jnz .read_next
    jmp 0x0000:0x8000
.boot_fail:
    mov dx, 0x00E9
    mov al, 'B'
    out dx, al
    mov al, 'O'
    out dx, al
    mov al, 'O'
    out dx, al
    mov al, 'T'
    out dx, al
    mov al, 'F'
    out dx, al
    mov al, 'A'
    out dx, al
    mov al, 'I'
    out dx, al
    mov al, 'L'
    out dx, al
    cli
    hlt
    jmp $
drive db 0
sector db 0
head db 0
cylinder db 0
remaining db 0
times 510-($-$$) db 0
dw 0xAA55
ASM

nasm -f bin "$BUILD_DIR/boot.asm" -o "$BUILD_DIR/boot.bin"
if [[ "$(stat -c%s "$BUILD_DIR/boot.bin")" -ne 512 ]]; then
    echo "EDD fixture boot sector is not exactly 512 bytes" >&2
    exit 1
fi

for case_id in 0 1 2 3 4 5 6 7 8 9 10 11 12 13 14 15 16 17 18 19 20 21 22 23; do
    nasm -O0 -f bin -DEDD_TEST_HARNESS=1 -DEDD_TEST_CASE="$case_id" \
        -dKERNEL_ENTRY_OFFSET=0 -dKERNEL_MEMORY_BYTES=0 \
        "$ROOT/boot/native_stage2.asm" -o "$BUILD_DIR/stage2-$case_id.bin"
    if [[ "$(stat -c%s "$BUILD_DIR/stage2-$case_id.bin")" -ne 12288 ]]; then
        echo "Stage-2 fixture $case_id is not exactly 24 sectors" >&2
        exit 1
    fi
    image="$BUILD_DIR/fixture-$case_id.img"
    log="$BUILD_DIR/fixture-$case_id.debug"
    truncate -s 1474560 "$image"
    dd if="$BUILD_DIR/boot.bin" of="$image" conv=notrunc status=none
    dd if="$BUILD_DIR/stage2-$case_id.bin" of="$image" bs=512 seek=1 conv=notrunc status=none

    set +e
    timeout 4s qemu-system-x86_64 \
        -machine pc -m 64M -device isa-debug-exit,iobase=0xf4,iosize=0x04 -drive "file=$image,format=raw,if=floppy" \
        -boot order=a -display none -serial none -monitor none \
        -debugcon "file:$log" -global isa-debugcon.iobase=0xE9 \
        -no-reboot >/dev/null 2>&1
    qemu_status=$?
    set -e
    if [[ "$qemu_status" -ne 33 ]]; then
        echo "QEMU exited unexpectedly for EDD fixture case $case_id: $qemu_status" >&2
        cat "$log" >&2 || true
        exit 1
    fi
    if ! grep -q "EDD_FIXTURE_PASS" "$log"; then
        echo "Stage-2 EDD fixture case $case_id failed before its success exit" >&2
        cat "$log" >&2 || true
        exit 1
    fi
    if grep -q "EDD_FIXTURE_FAIL\|BOOTFAIL" "$log"; then
        echo "Stage-2 EDD fixture case $case_id emitted a failure marker" >&2
        cat "$log" >&2 || true
        exit 1
    fi
    echo "Stage-2 EDD firmware fixture case $case_id passed."
done

echo "Native Stage-2 EDD INT 13h firmware fixture suite passed (24 cases)."

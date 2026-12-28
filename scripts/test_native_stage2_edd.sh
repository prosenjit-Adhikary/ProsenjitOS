#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE="$ROOT/boot/native_stage2.asm"

grep -Fq '%define BOOT_V1_SIZE   976' "$SOURCE"
grep -Fq '%define BOOT_V1_DEVICE_OFFSET 944' "$SOURCE"

ROUTINE="$(awk '/^collect_bios_edd:/ { active=1 } active { print } active && /^validate_load_ranges:/ { exit }' "$SOURCE")"
for expected in \
    'mov ah, 0x41' \
    'cmp bx, 0xAA55' \
    'test cx, 0x0001' \
    'cmp ah, 0x21' \
    'mov ah, 0x48' \
    'cmp word [edd_params], 0x001A' \
    'cmp ax, 512' \
    'cmp ax, 4096' \
    'mov eax, [edd_params + 16]' \
    'or eax, [edd_params + 20]' \
    'mov byte [edd_valid], 1'; do
    grep -Fq "$expected" <<<"$ROUTINE" || {
        echo "native BIOS EDD probe invariant missing: $expected" >&2
        exit 1
    }
done

PUBLISH="$(awk '/; Publish the validated 32-byte EDD 1.1 locator/ { active=1 } active { print } active && /^\.no_edd:/ { exit }' "$SOURCE")"
for expected in \
    'cmp byte [edd_valid], 1' \
    'mov dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET' \
    'mov dword [BOOT_V1_BUFFER + 96], 32' \
    'mov dword [BOOT_V1_BUFFER + 100], 2' \
    'mov dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 0], 0x31444542' \
    'mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 8], al' \
    'mov [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 20], eax'; do
    grep -Fq "$expected" <<<"$PUBLISH" || {
        echo "native BIOS EDD handoff invariant missing: $expected" >&2
        exit 1
    }
done

echo "ProsenjitOS: native Stage-2 EDD 1.1 probe and handoff source invariants passed"

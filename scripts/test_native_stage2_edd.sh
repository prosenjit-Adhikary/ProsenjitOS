#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SOURCE="$ROOT/boot/native_stage2.asm"

grep -Fq '%define BOOT_V1_SIZE   1008' "$SOURCE"
grep -Fq '%define BOOT_V1_DEVICE_OFFSET 944' "$SOURCE"
grep -Fq 'edd_params times 66 db 0' "$SOURCE"
grep -Fq 'edd_path_valid db 0' "$SOURCE"

ROUTINE="$(awk '/^collect_bios_edd:/ { active=1 } active { print } active && /^validate_load_ranges:/ { exit }' "$SOURCE")"
for expected in \
    'mov ah, 0x41' \
    'cmp bx, 0xAA55' \
    'test cx, 0x0001' \
    'cmp ah, 0x21' \
    'cmp byte [edd_version], 0x23' \
    'test word [edd_features], 0x0004' \
    'mov word [edd_params], 0x0042' \
    'mov ah, 0x48' \
    'cmp word [edd_params], 0x001A' \
    'cmp word [edd_params], 0x001E' \
    'call validate_edd30_path' \
    'cmp byte [edd_path_valid], 1' \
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

VALIDATOR="$(awk '/^validate_edd30_path:/ { active=1 } active { print } active && /^validate_load_ranges:/ { exit }' "$SOURCE")"
for expected in \
    'cmp word [edd_params + 30], 0xBEDD' \
    'cmp byte [edd_params + 32], 0x24' \
    'cmp byte [edd_params + 64], 0' \
    'cmp dword [edd_params + 36], 0x00494350' \
    'cmp byte [edd_params + 49], 31' \
    'cmp byte [edd_params + 50], 7' \
    'cmp dword [edd_params + 40], 0x00415441' \
    'cmp dword [edd_params + 40], 0x50415441' \
    'cmp dword [edd_params + 40], 0x49534353' \
    'mov byte [edd_path_valid], 1'; do
    grep -Fq "$expected" <<<"$VALIDATOR" || {
        echo "native BIOS EDD3 path validation invariant missing: $expected" >&2
        exit 1
    }
done

PUBLISH="$(awk '/; Prefer EDP3 only after full producer-side validation/ { active=1 } active { print } active && /^\.no_edd:/ { exit }' "$SOURCE")"
for expected in \
    'cmp byte [edd_valid], 1' \
    'mov dword [BOOT_V1_BUFFER + 92], BOOT_V1_DEVICE_OFFSET' \
    'mov dword [BOOT_V1_BUFFER + 96], 60' \
    'mov dword [BOOT_V1_BUFFER + 100], 3' \
    'mov dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 0], 0x33504445' \
    'mov word [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 4], 60' \
    'rep movsb' \
    '.publish_bed1:' \
    'mov dword [BOOT_V1_BUFFER + 96], 32' \
    'mov dword [BOOT_V1_BUFFER + 100], 2' \
    'mov dword [BOOT_V1_BUFFER + BOOT_V1_DEVICE_OFFSET + 0], 0x31444542'; do
    grep -Fq "$expected" <<<"$PUBLISH" || {
        echo "native BIOS EDD/EDP3 handoff invariant missing: $expected" >&2
        exit 1
    }
done

echo "ProsenjitOS: native Stage-2 EDD 1.1/2.3+ capability probe, path validation, and BED1/EDP3 handoff source invariants passed"

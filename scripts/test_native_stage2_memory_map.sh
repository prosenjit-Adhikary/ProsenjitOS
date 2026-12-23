#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOURCE="$ROOT/boot/native_stage2.asm"
[[ -f "$SOURCE" ]] || { echo "missing native Stage-2 source" >&2; exit 1; }

COLLECT_BLOCK="$(awk '/; E820 returns either a legacy 20-byte record/ { active=1 } active { print } active && /^\.record_valid:/ { exit }' "$SOURCE")"
for expected in \
    'cmp ecx, 20' \
    'cmp ecx, 24' \
    'test eax, 1' \
    'test eax, 6' \
    '.legacy20:' \
    'mov dword [di + 20], 1'; do
    grep -Fq "$expected" <<<"$COLLECT_BLOCK" || {
        echo "native E820 extended-attribute validation missing: $expected" >&2
        exit 1
    }
done

TYPE_BLOCK="$(awk '/; E820 extension attributes were validated during collection/ { active=1 } active { print } active && /^\.class_ready:/ { exit }' "$SOURCE")"
for expected in \
    'cmp dword [si + 16], 1' \
    'cmp dword [si + 16], 3' \
    'cmp dword [si + 16], 4' \
    'mov dword [map_type], 1' \
    'mov dword [map_type], 3' \
    'mov dword [map_type], 4' \
    'mov dword [map_type], 2'; do
    grep -Fq "$expected" <<<"$TYPE_BLOCK" || {
        echo "native E820 memory-type preservation missing: $expected" >&2
        exit 1
    }
done
if grep -Fq 'test dword [si + 20], 1' <<<"$TYPE_BLOCK"; then
    echo "native E820 classifier must not treat ACPI 6.6 reserved bit 0 as enabled" >&2
    exit 1
fi

echo "ProsenjitOS: native E820 attribute validation and ACPI memory-type classification checks passed"

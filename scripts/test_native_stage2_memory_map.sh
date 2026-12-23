#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SOURCE="$ROOT/boot/native_stage2.asm"
[[ -f "$SOURCE" ]] || { echo "missing native Stage-2 source" >&2; exit 1; }

CLASSIFIER="$(awk '/Preserve enabled usable, ACPI reclaim, and ACPI NVS classifications\./ { active=1 } active { print } active && /^\.class_ready:/ { exit }' "$SOURCE")"
for expected in \
    'cmp dword [si + 16], 1' \
    'cmp dword [si + 16], 3' \
    'cmp dword [si + 16], 4' \
    'mov dword [map_type], 1' \
    'mov dword [map_type], 3' \
    'mov dword [map_type], 4' \
    'mov dword [map_type], 2' \
    'test dword [si + 20], 1'; do
    grep -Fq "$expected" <<<"$CLASSIFIER" || {
        echo "native E820 memory-type preservation missing: $expected" >&2
        exit 1
    }
done

echo "ProsenjitOS: native E820 usable/ACPI-reclaim/ACPI-NVS classification checks passed"

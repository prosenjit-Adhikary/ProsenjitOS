#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
STAGE2="$ROOT/boot/native_stage2.asm"

require() {
    local needle="$1"
    if ! grep -Fq "$needle" "$STAGE2"; then
        echo "native Stage-2 ACPI RSDP invariant missing: $needle" >&2
        exit 1
    fi
}

require "call collect_acpi_rsdp"
require "collect_acpi_rsdp:"
require "cmp dword [es:di], 0x20445352"
require "cmp dword [es:di + 4], 0x20525450"
require ".legacy_checksum:"
require ".extended_checksum:"
require "rsdp_range_reserved:"
require "mov [BOOT_V1_BUFFER + 80], eax"
require "mov dword [BOOT_V1_BUFFER + 84], 0"
require "mov [BOOT_V1_BUFFER + 88], eax"
require "cmp dword [si + 16], 1"
require "test dword [si + 20], 1"

echo "Native Stage-2 BIOS ACPI RSDP scan and reserved-range handoff source tests passed."

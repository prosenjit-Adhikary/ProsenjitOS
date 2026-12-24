#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"
[[ -s "$KERNEL" ]] || {
    echo "missing kernel ACPI discovery call site" >&2
    exit 1
}

line_of() {
    local needle="$1"
    local matches
    matches="$(grep -nF "$needle" "$KERNEL" | cut -d: -f1 || true)"
    [[ -n "$matches" && "${matches//$'\n'/ }" != *" "* ]] || {
        echo "expected one kernel source anchor: $needle" >&2
        exit 1
    }
    printf '%s\n' "$matches"
}

# The ACPI reader creates temporary firmware aliases through paging_map_*().
# Those helpers require kernel_pml4, which is published by paging_init().
# Keep physical-memory initialization before paging and run discovery only
# after the final root and its own paging smoke-test have succeeded.
physical_init="$(grep -nF 'memory_init_status = physical_memory_init_from_boot_v1(' "$KERNEL" | cut -d: -f1)"
paging_init="$(line_of 'if (paging_init() != 0) {')"
paging_selftest="$(line_of 'if (paging_selftest() != 0) {')"
acpi_discover="$(line_of 'acpi_discover_boot_topology(&boot_v1_view);')"
heap_init="$(line_of 'if (heap_init() != 0) {')"

[[ -n "$physical_init" ]] || {
    echo "Boot Protocol v1 physical-memory initialization anchor missing" >&2
    exit 1
}
(( physical_init < paging_init &&
   paging_init < paging_selftest &&
   paging_selftest < acpi_discover &&
   acpi_discover < heap_init )) || {
    echo "ACPI firmware mapping must run after PMM + paging_init/selftest and before heap use" >&2
    exit 1
}

echo "ProsenjitOS: ACPI discovery executes after final paging root initialization"

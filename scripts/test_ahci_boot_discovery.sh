#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
KERNEL="$ROOT/kernel/kernel.c"

[[ -s "$KERNEL" ]] || {
    echo "missing kernel source for AHCI read-only inventory audit" >&2
    exit 1
}

grep -Fq '#include "ahci.h"' "$KERNEL" || {
    echo "kernel does not include the native AHCI probe contract" >&2
    exit 1
}
grep -Fq 'static struct pros_ahci_hba_info boot_ahci_hbas[PROS_PCI_MAX_DEVICES];' "$KERNEL" || {
    echo "kernel does not retain the bounded AHCI admission snapshot" >&2
    exit 1
}

probe="$(sed -n '/^static void kernel_probe_ahci_inventory(/,/^}/p' "$KERNEL")"
[[ -n "$probe" ]] || {
    echo "kernel AHCI inventory probe not found" >&2
    exit 1
}
for required in \
    'pros_ahci_is_controller(device)' \
    'pros_ahci_probe_pci(device, &info)' \
    'duplicate_bdf' \
    'boot_ahci_hbas[boot_ahci_hba_count++] = info' \
    'AHCI HBA read-only admission passed'; do
    grep -Fq "$required" <<<"$probe" || {
        echo "AHCI inventory path missing required invariant: $required" >&2
        exit 1
    }
done

if grep -Eq 'pci_config_write32|pci_enable_memory_space|pci_disable_bus_master|pci_get_bar[[:space:]]*\(|pros_dma_alloc|pros_xhci_' <<<"$probe"; then
    echo "AHCI inventory must not modify PCI state, size BARs, allocate DMA or enter xHCI" >&2
    exit 1
fi

scan_line="$(grep -nF 'if (pci_scan(pci_inventory, PROS_PCI_MAX_DEVICES, &pci_count)' "$KERNEL" | head -n1 | cut -d: -f1)"
probe_line="$(grep -nF 'kernel_probe_ahci_inventory(pci_inventory, pci_count);' "$KERNEL" | head -n1 | cut -d: -f1)"
[[ -n "$scan_line" && -n "$probe_line" ]] && (( probe_line > scan_line )) || {
    echo "AHCI probe must run only after the bounded PCI inventory succeeds" >&2
    exit 1
}

echo "ProsenjitOS: BSP AHCI read-only PCI inventory and no-takeover source audit passed"

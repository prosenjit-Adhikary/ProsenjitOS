#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PCI="$ROOT/kernel/pci.c"
PCI_H="$ROOT/kernel/include/pci.h"
XHCI="$ROOT/kernel/usb_xhci.c"
XHCI_H="$ROOT/kernel/include/usb_xhci.h"
KERNEL="$ROOT/kernel/kernel.c"

for source in "$PCI" "$PCI_H" "$XHCI" "$XHCI_H" "$KERNEL"; do
    [[ -s "$source" ]] || {
        echo "missing xHCI probe-order source: $source" >&2
        exit 1
    }
done

extract_function() {
    local source="$1"
    local function="$2"
    sed -n "/^int ${function}(/,/^}/p" "$source"
}

probe="$(extract_function "$XHCI" pros_xhci_probe)"
[[ -n "$probe" ]] || {
    echo "pros_xhci_probe() not found" >&2
    exit 1
}
for invariant in \
    'pci_disable_bus_master(device)' \
    'pci_read_bar_assignment(device, 0u, &assignment)' \
    'pci_map_mmio_bar_bootstrap_page(device, &assignment, &bootstrap)' \
    'xhci_parse_bootstrap_capabilities('; do
    grep -Fq "$invariant" <<<"$probe" || {
        echo "xHCI probe is missing safe bootstrap invariant: $invariant" >&2
        exit 1
    }
done
if grep -Eq 'pci_get_bar[[:space:]]*\(|pci_map_mmio_bar_resource[[:space:]]*\(|pci_map_mmio_bar[[:space:]]*\(' <<<"$probe"; then
    echo "xHCI probe must not destructively size or map a full BAR before halt" >&2
    exit 1
fi

probe_disable="$(grep -nF 'pci_disable_bus_master(device)' <<<"$probe" | head -n1 | cut -d: -f1)"
probe_snapshot="$(grep -nF 'pci_read_bar_assignment(device, 0u, &assignment)' <<<"$probe" | head -n1 | cut -d: -f1)"
probe_map="$(grep -nF 'pci_map_mmio_bar_bootstrap_page(device, &assignment, &bootstrap)' <<<"$probe" | head -n1 | cut -d: -f1)"
probe_parse="$(grep -nF 'xhci_parse_bootstrap_capabilities(' <<<"$probe" | head -n1 | cut -d: -f1)"
[[ -n "$probe_disable" && -n "$probe_snapshot" && -n "$probe_map" && -n "$probe_parse" ]] && \
    (( probe_disable < probe_snapshot && probe_snapshot < probe_map && probe_map < probe_parse )) || {
    echo "xHCI bootstrap probe order must be bus-master-off -> snapshot -> 4K map -> bounded parse" >&2
    exit 1
}

bootstrap_map="$(extract_function "$PCI" pci_map_mmio_bar_bootstrap_page)"
[[ -n "$bootstrap_map" ]] || {
    echo "pci_map_mmio_bar_bootstrap_page() not found" >&2
    exit 1
}
for invariant in \
    'PROS_PCI_USB_XHCI' \
    'assignment->bar_index != 0u' \
    'assignment->base > UINT64_MAX - 0x1000u' \
    'PCI_COMMAND_MASTER' \
    'pci_read_bar_assignment(device, 0u, &current)' \
    'pci_map_mmio_region(assignment->base, 0x1000u' \
    'pci_read_bar_assignment(device, 0u, &verify)'; do
    grep -Fq "$invariant" <<<"$bootstrap_map" || {
        echo "bounded xHCI bootstrap mapping is missing: $invariant" >&2
        exit 1
    }
done
grep -Fq 'pci_map_mmio_bar_bootstrap_page(' "$PCI_H" || {
    echo "PCI header does not publish the bootstrap mapping contract" >&2
    exit 1
}
grep -Fq 'pci_disable_bus_master(&device)' "$PCI" || {
    echo "PCI selftest does not exercise the mandatory pre-map bus-master clear" >&2
    exit 1
}
pci_test="$(sed -n '/^static int pci_bar_transaction_selftest/,/^int pci_get_bar/p' "$PCI")"
for result in -34 -35 -36 -37 -38 -39 -40 -41 -42; do
    grep -Fq "result = $result;" <<<"$pci_test" || {
        echo "PCI bootstrap-page selftest case $result is missing" >&2
        exit 1
    }
done

bootstrap_test="$(sed -n '/^static int xhci_bootstrap_capability_selftest/,/^}/p' "$XHCI")"
[[ -n "$bootstrap_test" ]] || {
    echo "xHCI bootstrap capability adversarial selftest is missing" >&2
    exit 1
}
for invariant in \
    '0x1000u' \
    'registers[4] = (0x0400u << 16)' \
    'registers[0] = (0x0100u << 16) | 0xFCu' \
    'PROS_USB_XHCI_EBOUNDS' \
    'PROS_USB_XHCI_EINVAL'; do
    grep -Fq "$invariant" <<<"$bootstrap_test" || {
        echo "xHCI bootstrap capability boundary case is missing: $invariant" >&2
        exit 1
    }
done
grep -Fq 'int bootstrap_rc = xhci_bootstrap_capability_selftest();' "$XHCI" || {
    echo "xHCI bootstrap adversarial selftest is not invoked" >&2
    exit 1
}
grep -Fq 'if (bootstrap_rc != PROS_USB_XHCI_OK)' "$XHCI" || {
    echo "xHCI bootstrap selftest failure code is not propagated" >&2
    exit 1
}

finalize="$(extract_function "$XHCI" pros_xhci_finalize_bar)"
[[ -n "$finalize" ]] || {
    echo "pros_xhci_finalize_bar() not found" >&2
    exit 1
}
for invariant in \
    'bootstrap_active' \
    'ownership_claimed' \
    'legacy_smi_disabled' \
    'reset_complete' \
    'pci_get_bar_quiesced(&controller->pci, 0u, &proof, &bar)' \
    'pci_map_mmio_bar_resource(&controller->pci, &bar, &mapped)' \
    'pros_xhci_parse_capabilities('; do
    grep -Fq "$invariant" <<<"$finalize" || {
        echo "post-halt BAR finalization is missing: $invariant" >&2
        exit 1
    }
done
[[ "$(grep -Fc 'pci_get_bar_quiesced(' <<<"$finalize")" -eq 1 ]] || {
    echo "xHCI full BAR must be sized exactly once after verified halt" >&2
    exit 1
}
final_unmap="$(grep -nF 'pci_unmap_mmio_bar(&controller->bar)' <<<"$finalize" | head -n1 | cut -d: -f1)"
final_size="$(grep -nF 'pci_get_bar_quiesced(&controller->pci, 0u, &proof, &bar)' <<<"$finalize" | head -n1 | cut -d: -f1)"
final_map="$(grep -nF 'pci_map_mmio_bar_resource(&controller->pci, &bar, &mapped)' <<<"$finalize" | head -n1 | cut -d: -f1)"
final_parse="$(grep -nF 'pros_xhci_parse_capabilities(' <<<"$finalize" | head -n1 | cut -d: -f1)"
[[ -n "$final_unmap" && -n "$final_size" && -n "$final_map" && -n "$final_parse" ]] && \
    (( final_unmap < final_size && final_size < final_map && final_map < final_parse )) || {
    echo "xHCI finalization order must be bootstrap unmap -> one size -> map snapshot -> full parse" >&2
    exit 1
}

kernel_lifecycle="$(sed -n '/Exercise the real PCI -> xHCI bootstrap-page probe/,/xHCI PCI probe summary/p' "$KERNEL")"
[[ -n "$kernel_lifecycle" ]] || {
    echo "kernel xHCI PCI lifecycle block not found" >&2
    exit 1
}
for invariant in \
    'pros_xhci_probe(' \
    'pros_xhci_claim_ownership(' \
    'pros_xhci_disable_legacy_smi(' \
    'pros_xhci_halt_reset(' \
    'pros_xhci_finalize_bar(&controller)' \
    'xHCI BAR sizing after halt and full resource mapping passed' \
    'pros_xhci_dma_resources_alloc(&controller, resources)'; do
    grep -Fq "$invariant" <<<"$kernel_lifecycle" || {
        echo "kernel xHCI lifecycle is missing: $invariant" >&2
        exit 1
    }
done
kernel_claim="$(grep -nF 'pros_xhci_claim_ownership(' <<<"$kernel_lifecycle" | head -n1 | cut -d: -f1)"
kernel_smi="$(grep -nF 'pros_xhci_disable_legacy_smi(' <<<"$kernel_lifecycle" | head -n1 | cut -d: -f1)"
kernel_halt="$(grep -nF 'pros_xhci_halt_reset(' <<<"$kernel_lifecycle" | head -n1 | cut -d: -f1)"
kernel_finalize="$(grep -nF 'pros_xhci_finalize_bar(&controller)' <<<"$kernel_lifecycle" | head -n1 | cut -d: -f1)"
kernel_dma="$(grep -nF 'pros_xhci_dma_resources_alloc(&controller, resources)' <<<"$kernel_lifecycle" | head -n1 | cut -d: -f1)"
[[ -n "$kernel_claim" && -n "$kernel_smi" && -n "$kernel_halt" && \
   -n "$kernel_finalize" && -n "$kernel_dma" ]] && \
    (( kernel_claim < kernel_smi && kernel_smi < kernel_halt && \
       kernel_halt < kernel_finalize && kernel_finalize < kernel_dma )) || {
    echo "kernel order must be ownership -> SMI off -> halt/reset -> BAR finalize -> DMA allocation" >&2
    exit 1
}

# Audit destructive BAR-sizing call sites across production kernel C sources.
# pci.c owns the transaction/wrapper and its fault-injection selftests;
# xHCI and NVMe are the only production callers and both require a verified
# halted-controller proof before destructive full-BAR sizing.
while IFS= read -r source; do
    case "$source" in
        "$ROOT/kernel/pci.c"|"$ROOT/kernel/usb_xhci.c"|"$ROOT/kernel/nvme_hw.c") ;;
        *)
            echo "unexpected pci_get_bar() caller outside the audited PCI/xHCI boundary: $source" >&2
            exit 1
            ;;
    esac
done < <(grep -RIlF --include='*.c' 'pci_get_bar_quiesced(' "$ROOT/kernel")

proof_guard="$(extract_function "$PCI" pci_get_bar_quiesced)"
for invariant in \
    'proof->bus != device->bus' \
    'proof->slot != device->slot' \
    'proof->function != device->function' \
    'proof->ownership_claimed != 1u' \
    'proof->bus_master_disabled != 1u' \
    'proof->device_halted != 1u' \
    'pci_get_bar_transaction(device, bar_index, bar)'; do
    grep -Fq "$invariant" <<<"$proof_guard" || {
        echo "public BAR sizing API does not enforce explicit quiescence proof: $invariant" >&2
        exit 1
    }
done
[[ "$(grep -Fc 'pci_get_bar_transaction(' "$PCI")" -eq 2 ]] || {
    echo "private BAR transaction must be reachable only through the proof-checking wrapper and its definition" >&2
    exit 1
}

xhci_sizing_calls="$(grep -Fc 'pci_get_bar_quiesced(' "$XHCI")"
[[ "$xhci_sizing_calls" -eq 1 ]] || {
    echo "xHCI must have exactly one sizing call, in its post-halt finalizer" >&2
    exit 1
}
# No unguarded compatibility sizing wrapper is exported or used.
if grep -RIlF --include='*.c' 'pci_map_mmio_bar(' "$ROOT/kernel"; then
    echo "unguarded pci_map_mmio_bar() compatibility wrapper remains" >&2
    exit 1
fi

echo "ProsenjitOS: destructive BAR caller audit passed (post-halt xHCI/NVMe finalization)"
echo "ProsenjitOS: xHCI bootstrap mapping, post-halt single BAR sizing, and lifecycle order passed"

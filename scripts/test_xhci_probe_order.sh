#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PCI="$ROOT/kernel/pci.c"
PCI_H="$ROOT/kernel/include/pci.h"
XHCI="$ROOT/kernel/usb_xhci.c"
XHCI_H="$ROOT/kernel/include/usb_xhci.h"
NVME="$ROOT/kernel/nvme_hw.c"
KERNEL="$ROOT/kernel/kernel.c"
WORKFLOW="$ROOT/.github/workflows/build.yml"

for source in "$PCI" "$PCI_H" "$XHCI" "$XHCI_H" "$NVME" "$KERNEL" "$WORKFLOW"; do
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

# NVMe follows the same quiesced-BAR safety contract, but maps only the
# controller register/doorbell window rather than an arbitrarily large BAR.
nvme_start="$(sed -n '/^int pros_nvme_controller_start(/,/^}/p' "$NVME")"
[[ -n "$nvme_start" ]] || {
    echo "pros_nvme_controller_start() not found" >&2
    exit 1
}
for invariant in \
    'pci_disable_bus_master(device)' \
    'pci_map_nvme_register_page(device, &assignment, &bootstrap)' \
    'pci_get_bar_quiesced(device, 0u, &proof, &bar)' \
    'pci_map_mmio_bar_range(device, 0u, &bar, 0u, 0x2000u, &mapped)' \
    'nvme_hw_write32(mmio, NVME_REG_CC, cc & ~NVME_CC_EN)'; do
    grep -Fq "$invariant" <<<"$nvme_start" || {
        echo "NVMe controller startup is missing quiesced mapping invariant: $invariant" >&2
        exit 1
    }
done
nvme_disable="$(grep -nF 'pci_disable_bus_master(device)' <<<"$nvme_start" | head -n1 | cut -d: -f1)"
nvme_bootstrap="$(grep -nF 'pci_map_nvme_register_page(device, &assignment, &bootstrap)' <<<"$nvme_start" | head -n1 | cut -d: -f1)"
nvme_unmap="$(grep -nF 'pci_unmap_mmio_bar(&bootstrap)' <<<"$nvme_start" | tail -n1 | cut -d: -f1)"
nvme_size="$(grep -nF 'pci_get_bar_quiesced(device, 0u, &proof, &bar)' <<<"$nvme_start" | head -n1 | cut -d: -f1)"
nvme_map="$(grep -nF 'pci_map_mmio_bar_range(device, 0u, &bar, 0u, 0x2000u, &mapped)' <<<"$nvme_start" | head -n1 | cut -d: -f1)"
[[ -n "$nvme_disable" && -n "$nvme_bootstrap" && -n "$nvme_unmap" && -n "$nvme_size" && -n "$nvme_map" ]] && \
    (( nvme_disable < nvme_bootstrap && nvme_bootstrap < nvme_unmap && nvme_unmap < nvme_size && nvme_size < nvme_map )) || {
    echo "NVMe order must be bus-master-off -> 4K bootstrap -> unmap -> halted BAR size -> bounded map" >&2
    exit 1
}
if grep -Fq 'pci_map_mmio_bar_resource(' <<<"$nvme_start"; then
    echo "NVMe must map only its required register/doorbell window, not the full BAR extent" >&2
    exit 1
fi
nvme_range="$(sed -n '/^int pci_map_mmio_bar_range(/,/^}/p' "$PCI")"
for invariant in \
    'offset > bar->size' \
    'length > bar->size - offset' \
    'pci_read_bar_assignment(device, bar_index, &current)' \
    'pci_enable_memory_space(device)' \
    'pci_read_bar_assignment(device, bar_index, &verify)'; do
    grep -Fq "$invariant" <<<"$nvme_range" || {
        echo "PCI BAR subrange mapper lacks validation: $invariant" >&2
        exit 1
    }
done
nvme_queues="$(sed -n '/^static int nvme_create_io_queues(/,/^}/p' "$NVME")"
set_features="$(grep -nF 'NVME_ADMIN_SET_FEATURES' <<<"$nvme_queues" | head -n1 | cut -d: -f1)"
create_cq="$(grep -nF 'NVME_ADMIN_CREATE_IO_CQ' <<<"$nvme_queues" | head -n1 | cut -d: -f1)"
create_sq="$(grep -nF 'NVME_ADMIN_CREATE_IO_SQ' <<<"$nvme_queues" | head -n1 | cut -d: -f1)"
[[ -n "$set_features" && -n "$create_cq" && -n "$create_sq" ]] && \
    (( set_features < create_cq && create_cq < create_sq )) || {
    echo "NVMe must negotiate Number of Queues before creating CQ then SQ" >&2
    exit 1
}
echo "ProsenjitOS: NVMe quiesced BAR mapping, bounded MMIO window, and queue negotiation contracts passed"

grep -Fq -- '-drive if=none,id=nvme0,file=build/nvme-probe-test.raw,format=raw,cache=none' "$WORKFLOW" || {
    echo "QEMU NVMe fixture disk is not attached as a raw drive" >&2
    exit 1
}
grep -Fq -- '-device nvme,drive=nvme0,serial=PROSNVME0001' "$WORKFLOW" || {
    echo "QEMU NVMe fixture controller is not attached" >&2
    exit 1
}
echo "ProsenjitOS: QEMU NVMe namespace/controller fixture attachment contract passed"

grep -Fq 'if (nsid <= last) return PROS_NVME_EIO;' "$NVME" || {
    echo "NVMe active namespace list does not reject duplicate/unordered NSIDs" >&2
    exit 1
}
grep -Fq 'scanned >= PROS_NVME_MAX_NAMESPACES' "$NVME" || {
    echo "NVMe active namespace scanning is not bounded by registry capacity" >&2
    exit 1
}
grep -Fq 'command.command_dword10 = NVME_FEATURE_NUMBER_OF_QUEUES;' "$NVME" || {
    echo "NVMe does not request the Number of Queues feature" >&2
    exit 1
}

# The runtime MMIO mapping must cover the CAP.DSTRD-derived QID 1 doorbells
# without mapping the entire BAR, and must revalidate CAP after any remap.
nvme_window="$(sed -n '/^int pros_nvme_register_window_size(/,/^}/p' "$ROOT/kernel/nvme.c")"
[[ -n "$nvme_window" ]] || {
    echo "NVMe CAP.DSTRD register-window sizing helper is missing" >&2
    exit 1
}
for invariant in \
    'pros_nvme_doorbell_offset(1u,1u,shift,&offset)' \
    'aligned=(end+4095u)&~4095ULL' \
    'aligned>bar_size'; do
    grep -Fq "$invariant" <<<"$nvme_window" || {
        echo "NVMe doorbell window sizing is missing bounds/alignment invariant: $invariant" >&2
        exit 1
    }
done
for invariant in \
    'pros_nvme_register_window_size(c->caps.doorbell_stride_shift,' \
    'required_window > c->bar.size' \
    'required_window, &mapped' \
    'nvme_hw_read64(mmio, NVME_REG_CAP) != probe.capabilities'; do
    grep -Fq "$invariant" <<<"$nvme_start" || {
        echo "NVMe dynamic doorbell remap is missing: $invariant" >&2
        exit 1
    }
done

# DMA ownership cleanup must not attempt free after a failed unpin, and a
# failed controller with retained descriptors must not be reset/reused.
nvme_dma_release_fn="$(sed -n '/^static int nvme_dma_release(/,/^}/p' "$NVME")"
unpin_line="$(grep -nF 'pros_dma_unpin(&c->dma_device, b)' <<<"$nvme_dma_release_fn" | head -n1 | cut -d: -f1)"
free_line="$(grep -nF 'pros_dma_free(b)' <<<"$nvme_dma_release_fn" | head -n1 | cut -d: -f1)"
[[ -n "$unpin_line" && -n "$free_line" ]] && (( unpin_line < free_line )) || {
    echo "NVMe DMA release must unpin before freeing" >&2
    exit 1
}
grep -Fq 'return PROS_NVME_EIO;' <<<"$nvme_dma_release_fn" || {
    echo "NVMe DMA release must stop immediately when unpin fails" >&2
    exit 1
}
grep -Fq 'if (c->initialized || c->failed) return PROS_NVME_ESTATE;' <<<"$nvme_start" || {
    echo "NVMe failed-controller state must reject in-place restart" >&2
    exit 1
}
grep -Fq 'static int nvme_release_all(' "$NVME" || {
    echo "NVMe cleanup must report release failures" >&2
    exit 1
}
# The host controller test injects DMA unpin/free failures and verifies that
# failed ownership transitions retain the allocation descriptor.
grep -Fq 'PROS_NVME_HOST_TEST' "$ROOT/Makefile" && \
grep -Fq 'PROS_NVME_HOST_TEST' "$ROOT/scripts/build.sh" && \
grep -Fq 'fake_free_calls != 0u' "$ROOT/tests/nvme_hw_test.c" && \
grep -Fq 'fake_free_result = PROS_DMA_ESTATE' "$ROOT/tests/nvme_hw_test.c" || {
    echo "NVMe DMA cleanup fault-injection regression is missing" >&2
    exit 1
}
grep -Fq 'c->failed_data = data;' "$NVME" && grep -Fq 'c->failed_prp = prp;' "$NVME" || {
    echo "NVMe failed DMA descriptors are not retained for safe recovery" >&2
    exit 1
}

echo "ProsenjitOS: NVMe namespace-list ordering/bounds and queue negotiation checks passed"

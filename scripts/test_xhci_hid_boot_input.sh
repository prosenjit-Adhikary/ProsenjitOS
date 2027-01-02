#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
XHCI="$ROOT/kernel/usb_xhci.c"
HEADER="$ROOT/kernel/include/usb_xhci.h"
KERNEL="$ROOT/kernel/kernel.c"
SYSCALL="$ROOT/kernel/syscall.c"

for file in "$XHCI" "$HEADER" "$KERNEL" "$SYSCALL"; do
    [[ -s "$file" ]] || {
        echo "missing xHCI live-HID source: $file" >&2
        exit 1
    }
done

for required in \
    'pros_xhci_configure_hid_interface' \
    'pros_xhci_configure_hid_endpoint' \
    'pros_xhci_poll_hid_input' \
    'xhci_hid_interrupt_in_unlocked' \
    'pros_usb_hid_decode_boot_keyboard' \
    'pros_usb_hid_decode_boot_mouse' \
    'xhci_hid_interval_selftest'; do
    grep -Fq "$required" "$XHCI" || {
        echo "xHCI live-HID implementation missing: $required" >&2
        exit 1
    }
done

for required in \
    'hid_in_ring_dma' \
    'hid_report_dma' \
    'hid_io_poisoned' \
    'hid_endpoint_configured'; do
    grep -Fq "$required" "$HEADER" || {
        echo "xHCI device slot lacks controller-owned HID state: $required" >&2
        exit 1
    }
done

grep -Fq 'xhci_release_unpublished_hid_dma(slot)' "$XHCI" || {
    echo "HID DMA is not included in controller-owned slot teardown" >&2
    exit 1
}
release="$(sed -n '/^int pros_xhci_dma_resources_release(/,/^}/p' "$XHCI")"
grep -Fq 'dma_quiesced' <<<"$release" || {
    echo "HID DMA release is not behind the controller quiescence proof" >&2
    exit 1
}
grep -Fq 'hid_io_poisoned = 1u' "$XHCI" || {
    echo "uncertain HID transfer ownership is not poisoned" >&2
    exit 1
}

poll="$(sed -n '/^static int xhci_hid_interrupt_in_unlocked(/,/^}/p' "$XHCI")"
if grep -Eq 'pros_usb_dma_free|pros_dma_free' <<<"$poll"; then
    echo "live HID polling must never free a possibly controller-owned buffer" >&2
    exit 1
fi
grep -Fq 'slot->hid_in_ring.outstanding_count == 0u' <<<"$poll" || {
    echo "HID polling must resume an outstanding interrupt TD instead of posting duplicates" >&2
    exit 1
}
grep -Fq 'next input read resumes waiting for this same completion' <<<"$poll" || {
    echo "A bounded HID poll timeout must retain a retryable in-flight TD" >&2
    exit 1
}

owner_bind="$(sed -n '/^static int xhci_bind_device_slot_owner(/,/^}/p' "$XHCI")"
grep -Fq 'slot->controller = controller;' <<<"$owner_bind" || {
    echo "HID-only device owner does not retain its controller" >&2
    exit 1
}
grep -Fq 'slot->resources = resources;' <<<"$owner_bind" || {
    echo "HID-only device owner does not retain its DMA resources" >&2
    exit 1
}
hid_interface="$(sed -n '/^static int pros_xhci_configure_hid_interface_unlocked(/,/^}/p' "$XHCI")"
grep -Fq 'xhci_bind_device_slot_owner(controller, resources,' <<<"$hid_interface" || {
    echo "HID interface setup does not bind controller/resource ownership" >&2
    exit 1
}

grep -Fq 'pros_xhci_configure_hid_interface' "$KERNEL" || {
    echo "kernel boot does not attempt boot-HID interface selection" >&2
    exit 1
}
grep -Fq 'pros_xhci_configure_hid_endpoint' "$KERNEL" || {
    echo "kernel boot does not configure the HID interrupt-IN endpoint" >&2
    exit 1
}
grep -Fq 'int kernel_usb_hid_poll(void)' "$KERNEL" || {
    echo "kernel input path has no xHCI HID poll bridge" >&2
    exit 1
}
grep -Fq '(void)kernel_usb_hid_poll();' "$SYSCALL" || {
    echo "privileged input-read syscall does not poll xHCI HID reports" >&2
    exit 1
}

input_case="$(sed -n '/case PROSENJIT_SYS_INPUT_READ:/,/case PROSENJIT_SYS_FILE_OPEN:/p' "$SYSCALL")"
validate_line="$(grep -nF 'address_space_validate_user_range' <<<"$input_case" | tail -n1 | cut -d: -f1)"
poll_line="$(grep -nF 'kernel_usb_hid_poll();' <<<"$input_case" | head -n1 | cut -d: -f1)"
[[ -n "$validate_line" && -n "$poll_line" ]] && (( poll_line > validate_line )) || {
    echo "USB HID polling must occur only after both user output ranges are validated" >&2
    exit 1
}

echo "ProsenjitOS: xHCI boot-HID configuration, interrupt-IN lifetime and input-queue source audit passed"

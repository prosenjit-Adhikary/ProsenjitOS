#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CLASSIFIER="$ROOT/scripts/classify_ci_changes.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

assert_value() {
  local output_file="$1" key="$2" expected="$3"
  if ! grep -Fxq "$key=$expected" "$output_file"; then
    echo "::error::Expected $key=$expected; got: $(grep -E "^$key=" "$output_file" || echo missing)" >&2
    return 1
  fi
}

run_case() {
  local name="$1" path="$2"
  shift 2
  local paths="$TMP/$name.paths" output="$TMP/$name.output"
  local -A expected=()
  local -a keys=(doc_check kernel_build desktop_tests security_service_tests timer_tests fs_diag iso_build iso_boot native_build native_boot ci_mapping_tests qemu_policy_tests)
  : > "$output"
  printf '%s\n' "$path" > "$paths"
  bash "$CLASSIFIER" "$paths" "$output"
  while (( $# >= 2 )); do
    expected["$1"]="$2"
    shift 2
  done
  # The policy couples the ProsenjitFS call/return diagnostic to every
  # selected ISO or native BIOS boot, regardless of which kernel file changed.
  if [[ "${expected[iso_boot]:-false}" == true ||
        "${expected[native_boot]:-false}" == true ]]; then
    expected[fs_diag]=true
  fi
  for key in "${keys[@]}"; do
    assert_value "$output" "$key" "${expected[$key]:-false}"
  done
}

run_case docs-only docs/UNIFIED-OS-ARCHITECTURE.md \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case pci-driver-model kernel/driver.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case kernel-runtime kernel/heap.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case shared-boot-protocol include/abi/boot.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case rootfs-lifecycle tests/rootfs_lifecycle_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case acpi-boot-tags tests/acpi_boot_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case acpi-root-tables tests/acpi_root_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case acpi-madt tests/acpi_madt_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case smp-ticket-lock tests/ticket_lock_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case smp-cpu-local tests/cpu_local_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case smp-cpu-arch tests/cpu_arch_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case kernel-iret-frame tests/kernel_iret_frame_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case user-iret-frame tests/user_iret_frame_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case user-segment-state tests/user_segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case segment-state-msr tests/segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case linker-layout kernel/linker.ld \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case shared-storage-header kernel/include/block.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case fatfs-vendor third_party/fatfs/option/ffunicode.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case native-image-formatter tools/mkprosenjitfs.c \
  kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag true

run_case usb-fixture-builder scripts/create_usb_dual_fs_image.py \
  kernel_build true iso_build true iso_boot true native_build false native_boot false

run_case build-orchestration scripts/build.sh \
  kernel_build true iso_build true native_build true iso_boot false native_boot false

run_case native-stage2-acpi-rsdp scripts/test_native_stage2_acpi_rsdp.sh \
  kernel_build true iso_build false iso_boot false native_build true native_boot true

run_case xhci-probe-order scripts/test_xhci_probe_order.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true ci_mapping_tests true

run_case shared-entry boot/entry.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true

run_case native-loader boot/native_stage2.asm \
  kernel_build true native_build true native_boot true iso_build false iso_boot false

run_case desktop-unit user/desktop/desktop_manager.c \
  desktop_tests true kernel_build false iso_boot false

run_case scheduler-abi kernel/include/ipc.h \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case pci-controller kernel/pci.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true


run_case qemu-timeout-policy scripts/test_qemu_boot_timeout.sh \
  qemu_policy_tests true kernel_build false iso_boot false

run_case workflow-change .github/workflows/build.yml \
  ci_mapping_tests true qemu_policy_tests true kernel_build true desktop_tests true security_service_tests true timer_tests true fs_diag true iso_build true iso_boot true native_build true native_boot true

echo "ProsenjitOS CI changed-path dependency mapping tests passed."

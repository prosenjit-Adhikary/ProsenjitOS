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
  local -a keys=(doc_check kernel_build desktop_tests security_service_tests timer_tests fs_diag iso_build iso_boot native_build native_boot ci_mapping_tests qemu_policy_tests boot_protocol_tests)
  : > "$output"
  printf '%s\n' "$path" > "$paths"
  bash "$CLASSIFIER" "$paths" "$output"
  while (( $# >= 2 )); do
    expected["$1"]="$2"
    shift 2
  done
  for key in "${keys[@]}"; do
    assert_value "$output" "$key" "${expected[$key]:-false}"
  done
}

run_case docs-only docs/UNIFIED-OS-ARCHITECTURE.md \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case kernel-runtime kernel/heap.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case process-execution kernel/process.c \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case shared-syscall-abi include/abi/syscall.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case linker-layout kernel/linker.ld \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case shared-storage-header kernel/include/block.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case fatfs-vendor third_party/fatfs/option/ffunicode.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag false

run_case native-image-formatter tools/mkprosenjitfs.c \
  kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag false

run_case usb-fixture-builder scripts/create_usb_dual_fs_image.py \
  kernel_build true iso_build true iso_boot true native_build false native_boot false

run_case build-orchestration scripts/build.sh \
  kernel_build true iso_build true native_build true iso_boot false native_boot false

run_case shared-entry boot/entry.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true

run_case native-loader boot/native_stage2.asm \
  kernel_build true native_build true native_boot true iso_build false iso_boot false

run_case desktop-unit user/desktop/desktop_manager.c \
  desktop_tests true kernel_build false iso_boot false

run_case scheduler-abi kernel/include/ipc.h \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case quarantine-ipc-runtime kernel/intent.c \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case usercopy-c-kernel kernel/usercopy.c \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case usercopy-assembly kernel/usercopy.asm \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case usercopy-header kernel/include/usercopy.h \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case scheduler-process kernel/process.c \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case scheduler-process-header kernel/include/process.h \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case scheduler-address-space kernel/address_space.c \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case scheduler-address-space-header kernel/include/address_space.h \
  timer_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case usercopy-frame-test scripts/test_usercopy_fault_recovery.sh \
  timer_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case scheduler-frame-test scripts/test_scheduler_frame_lifecycle.sh \
  timer_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case qemu-timeout-policy scripts/test_qemu_boot_timeout.sh \
  qemu_policy_tests true kernel_build false iso_boot false

run_case crash-record-runtime kernel/crash_record.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case crash-record-test-harness scripts/test_crash_record_two_boot.sh \
  kernel_build true iso_build false iso_boot false native_build true native_boot true

run_case boot-protocol-kernel kernel/boot_protocol.c \
  boot_protocol_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case boot-protocol-abi include/abi/boot.h \
  boot_protocol_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case boot-protocol-test tests/boot_protocol_test.c \
  boot_protocol_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case boot-protocol-test-script scripts/test_boot_protocol.sh \
  boot_protocol_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case makefile-test-target Makefile \
  boot_protocol_tests true kernel_build true iso_build true native_build true iso_boot false native_boot false

run_case workflow-change .github/workflows/build.yml \
  ci_mapping_tests true qemu_policy_tests true boot_protocol_tests true kernel_build true desktop_tests true security_service_tests true timer_tests true fs_diag true iso_build true iso_boot true native_build true native_boot true

echo "ProsenjitOS CI changed-path dependency mapping tests passed."

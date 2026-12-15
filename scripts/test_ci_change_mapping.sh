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
  for key in "${keys[@]}"; do
    assert_value "$output" "$key" "${expected[$key]:-false}"
  done
}

run_case docs-only docs/UNIFIED-OS-ARCHITECTURE.md \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case kernel-runtime kernel/heap.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false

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
  timer_tests true kernel_build true iso_build true iso_boot true

run_case windows-teb-runtime user/windows/teb.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-teb-host-regression tests/windows_teb_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-teb-runtime-abi include/abi/windows_runtime.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-teb-scheduler kernel/thread.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true

run_case windows-teb-pmm kernel/memory.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-teb-abi include/abi/windows_teb.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-peb-host-regression tests/windows_peb_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-peb-abi include/abi/windows_peb.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-peb-process kernel/process.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-peb-process-abi kernel/include/process.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case windows-teb-scheduler-abi kernel/include/thread.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true

run_case windows-teb-pmm-abi kernel/include/memory.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true

run_case cpl3-timer-kernel kernel/kernel.c \
  kernel_build true iso_build true iso_boot true timer_tests true native_build true native_boot true

run_case cpl3-timer-idt kernel/idt.asm \
  kernel_build true iso_build true iso_boot true timer_tests true native_build true native_boot true

run_case qemu-timeout-policy scripts/test_qemu_boot_timeout.sh \
  qemu_policy_tests true kernel_build false iso_boot false

run_case first-run-stack-alias-test tests/thread_first_run_stack_alias_test.c \
  timer_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case first-run-stack-alias-script scripts/test_thread_first_run_stack_alias.sh \
  timer_tests true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case workflow-change .github/workflows/build.yml \
  ci_mapping_tests true qemu_policy_tests true kernel_build true desktop_tests true security_service_tests true timer_tests true fs_diag true iso_build true iso_boot true native_build true native_boot true

echo "ProsenjitOS CI changed-path dependency mapping tests passed."

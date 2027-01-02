#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
CLASSIFIER="$ROOT/scripts/classify_ci_changes.sh"
TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT
declared_run_case_count="$(grep -c '^run_case ' "$0")"
run_case_invocations=0

assert_value() {
  local output_file="$1" key="$2" expected="$3"
  if ! grep -Fxq "$key=$expected" "$output_file"; then
    echo "::error::Expected $key=$expected; got: $(grep -E "^$key=" "$output_file" || echo missing)" >&2
    return 1
  fi
}

run_case() {
  run_case_invocations=$((run_case_invocations + 1))
  local name="$1" path="$2"
  shift 2
  local paths="$TMP/$name.paths" output="$TMP/$name.output"
  local -A expected=()
  local -a keys=(doc_check kernel_build desktop_tests framebuffer_tests security_service_tests pmm_tests paging_tests timer_tests fs_diag iso_build iso_boot native_build native_boot ci_mapping_tests qemu_policy_tests)
  : > "$output"
  printf '%s\n' "$path" > "$paths"
  bash "$CLASSIFIER" "$paths" "$output"
  while (( $# >= 2 )); do
    expected["$1"]="$2"
    shift 2
  done
  for key in "${keys[@]}"; do
    case "$key" in
      desktop_tests|framebuffer_tests|security_service_tests|ci_mapping_tests|qemu_policy_tests)
        # Mandatory baseline suites must remain selected even for unrelated paths.
        assert_value "$output" "$key" true
        ;;
      *)
        assert_value "$output" "$key" "${expected[$key]:-false}"
        ;;
    esac
  done
}

run_case docs-only docs/UNIFIED-OS-ARCHITECTURE.md \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case kernel-runtime kernel/heap.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case shared-kernel-entry kernel/kernel.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true pmm_tests true paging_tests true 

run_case cpu-feature-runtime kernel/cpu_features.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case cpu-topology-runtime kernel/cpu_topology.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true

run_case cpu-lifecycle-runtime kernel/cpu_runtime.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true

run_case cpu-topology-host-test tests/cpu_topology_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true

run_case cpu-lifecycle-host-test tests/cpu_runtime_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true

run_case pmm-concurrency-runtime kernel/memory.c \
  pmm_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case pmm-concurrency-host-test tests/pmm_concurrency_test.c \
  pmm_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case paging-tree-kernel kernel/paging.c \
  paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true

run_case paging-header kernel/include/paging.h \
  paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true

run_case address-space-root-snapshot kernel/address_space.c \
  doc_check true paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true pmm_tests true 

run_case address-space-header kernel/include/address_space.h \
  paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true

run_case process-cr3-residency kernel/process.c \
  doc_check true pmm_tests true paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true

run_case elf-process-constructor kernel/elf_loader.c \
  doc_check true paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true pmm_tests true 

run_case paging-contract-test scripts/test_paging_lock_contracts.sh \
  paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true timer_tests true

run_case cpu-local-host-test tests/cpu_local_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case cpu-local-identity-runtime kernel/cpu_local.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case cpu-local-abi kernel/include/cpu_local.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case smp-ipi-runtime kernel/smp_ipi.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case smp-ipi-host-test tests/smp_ipi_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case cpu-local-current-cpu-kernel-resolver kernel/kernel.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case cpu-arch-host-test tests/cpu_arch_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case segment-state-host-test tests/segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case user-segment-state-host-test tests/user_segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-segment-state-source kernel/segment_state.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-process-context kernel/process.c \
  doc_check true pmm_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true paging_tests true timer_tests true

run_case gs-segment-state-header kernel/include/user_segment_state.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-segment-state-api kernel/include/segment_state.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-kernel-cpu-api kernel/include/kernel_cpu.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-thread-state-header kernel/include/thread.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case gs-segment-state-assembly scripts/test_segment_state_assembly.sh \
  kernel_build false iso_build false iso_boot false native_build false native_boot false fs_diag false timer_tests true

run_case cpu-feature-host-test tests/cpu_features_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case apic-base-host-test tests/apic_base_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case lapic-ipi-policy kernel/apic.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case lapic-ipi-hardware kernel/apic_hw.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case lapic-ipi-abi kernel/include/apic.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case lapic-ipi-boot-admission kernel/kernel.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case lapic-ipi-host-test tests/apic_ipi_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case lapic-probe-contract scripts/test_lapic_mmio_probe_contract.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case acpi-madt-host-test tests/acpi_madt_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-root-host-test tests/acpi_root_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-memory-host-test tests/acpi_memory_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case grub-adapter-memory-types tests/grub_boot_adapter_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-multiboot2-rsdp-test tests/acpi_boot_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case linker-layout kernel/linker.ld \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case shared-storage-header kernel/include/block.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case fatfs-vendor third_party/fatfs/option/ffunicode.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case native-image-formatter tools/mkprosenjitfs.c \
  kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag true

run_case usb-fixture-builder scripts/create_usb_dual_fs_image.py \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case build-orchestration scripts/build.sh \
  kernel_build true iso_build true native_build true iso_boot false native_boot false

run_case shared-entry boot/entry.asm \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case ap-trampoline-entry boot/ap_trampoline.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case native-loader boot/native_stage2.asm \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-stage2-edd-fixture scripts/test_bios_edd_stage2_fixture.sh \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-stage2-edd-source-contract scripts/test_native_stage2_edd.sh \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case boot-protocol-wire-abi include/abi/boot.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case boot-protocol-parser kernel/boot_protocol.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 
run_case storage-root-selector-implementation kernel/storage.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case storage-root-selector-api kernel/include/storage.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-prosenjitfs-probe kernel/prosenjitfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-prosenjitfs-api include/prosenjitfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case storage-root-selector-host-test tests/storage_root_selector_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true


run_case rootfs-lifecycle-runtime kernel/rootfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-lifecycle-header kernel/include/rootfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true pmm_tests true paging_tests true timer_tests true

run_case vfs-mount-lifecycle kernel/vfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case vfs-mount-lifecycle-header kernel/include/vfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-process-namespace-vfs kernel/vfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-process-namespace-api kernel/include/vfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-process-namespace-syscall kernel/syscall.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-process-namespace-abi include/abi/syscall.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-cpl3-fixture boot/entry.asm \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-contract-script scripts/test_rootfs_architecture_contract.sh \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-stage2-acpi-memory-map-test scripts/test_native_stage2_memory_map.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case desktop-unit user/desktop/desktop_manager.c \
  desktop_tests true kernel_build false iso_boot false

run_case scheduler-abi kernel/include/ipc.h \
  timer_tests true paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case qemu-timeout-policy scripts/test_qemu_boot_timeout.sh \
  qemu_policy_tests true kernel_build false iso_boot false

run_case workflow-change .github/workflows/build.yml \
  doc_check true ci_mapping_tests true qemu_policy_tests true kernel_build true desktop_tests true framebuffer_tests true security_service_tests true pmm_tests true paging_tests true timer_tests true fs_diag true iso_build true iso_boot true native_build true native_boot true

run_case ticket-lock-host-test tests/ticket_lock_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case pci-lock-runtime kernel/pci.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case ticket-lock-kernel-header kernel/include/ticket_lock.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true
run_case scheduler-admission-header kernel/include/scheduler_cpu_admission.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true

run_case scheduler-admission-host-test tests/scheduler_cpu_admission_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true

run_case scheduler-runqueue-lock kernel/thread.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case scheduler-lock-contract scripts/test_smp_scheduler_lock_contract.sh \
  doc_check false kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true

run_case irq-state-architecture-contract kernel/include/irq_state.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case sync-architecture-contract-script scripts/test_sync_architecture_contracts.py \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case ap-trampoline-page-host-test tests/ap_trampoline_page_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-startup-mailbox-host-test tests/ap_startup_mailbox_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-trampoline-assembly boot/ap_trampoline.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-long-mode-transition-assembly boot/ap_long_mode_transition.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case cpu-arch-host-test tests/cpu_arch_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case segment-state-host-test tests/segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case user-segment-state-host-test tests/user_segment_state_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-segment-state-source kernel/segment_state.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-process-context kernel/process.c \
  doc_check true pmm_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true desktop_tests true security_service_tests true paging_tests true timer_tests true

run_case gs-segment-state-header kernel/include/user_segment_state.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-segment-state-api kernel/include/segment_state.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-kernel-cpu-api kernel/include/kernel_cpu.h \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true timer_tests true

run_case gs-thread-state-header kernel/include/thread.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case gs-segment-state-assembly scripts/test_segment_state_assembly.sh \
  kernel_build false iso_build false iso_boot false native_build false native_boot false fs_diag false timer_tests true

run_case cpu-feature-host-test tests/cpu_features_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case apic-base-host-test tests/apic_base_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-madt-host-test tests/acpi_madt_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-root-host-test tests/acpi_root_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-memory-host-test tests/acpi_memory_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case grub-adapter-memory-types tests/grub_boot_adapter_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case acpi-multiboot2-rsdp-test tests/acpi_boot_test.c \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case linker-layout kernel/linker.ld \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case shared-storage-header kernel/include/block.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case fatfs-vendor third_party/fatfs/option/ffunicode.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case native-image-formatter tools/mkprosenjitfs.c \
  kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag true

run_case usb-fixture-builder scripts/create_usb_dual_fs_image.py \
  kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case build-orchestration scripts/build.sh \
  kernel_build true iso_build true native_build true iso_boot false native_boot false

run_case shared-entry boot/entry.asm \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-loader boot/native_stage2.asm \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-stage2-edd-fixture scripts/test_bios_edd_stage2_fixture.sh \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-stage2-edd-source-contract scripts/test_native_stage2_edd.sh \
  doc_check true kernel_build true native_build true native_boot true iso_build true iso_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case boot-protocol-wire-abi include/abi/boot.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case boot-protocol-parser kernel/boot_protocol.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case storage-root-selector-implementation kernel/storage.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case storage-root-selector-api kernel/include/storage.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-prosenjitfs-probe kernel/prosenjitfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true 

run_case native-prosenjitfs-api include/prosenjitfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case storage-root-selector-host-test tests/storage_root_selector_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case rootfs-lifecycle-runtime kernel/rootfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true pmm_tests true paging_tests true timer_tests true pmm_tests true paging_tests true timer_tests true

run_case rootfs-lifecycle-header kernel/include/rootfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true pmm_tests true paging_tests true timer_tests true pmm_tests true paging_tests true timer_tests true

run_case vfs-mount-lifecycle kernel/vfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case vfs-mount-lifecycle-header kernel/include/vfs.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-stage2-acpi-memory-map-test scripts/test_native_stage2_memory_map.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case desktop-unit user/desktop/desktop_manager.c \
  desktop_tests true kernel_build false iso_boot false

run_case scheduler-abi kernel/include/ipc.h \
  timer_tests true paging_tests true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case qemu-timeout-policy scripts/test_qemu_boot_timeout.sh \
  qemu_policy_tests true kernel_build false iso_boot false

run_case workflow-change .github/workflows/build.yml \
  doc_check true ci_mapping_tests true qemu_policy_tests true kernel_build true desktop_tests true framebuffer_tests true security_service_tests true pmm_tests true paging_tests true timer_tests true fs_diag true iso_build true iso_boot true native_build true native_boot true

run_case ticket-lock-host-test tests/ticket_lock_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build false native_boot false fs_diag true

run_case object-reference-source kernel/object.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case object-reference-header kernel/include/object.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case object-reference-host-test tests/object_lifetime_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case rootfs-file-object-source kernel/file_object.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case rootfs-directory-object-source kernel/directory_object.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case rootfs-file-object-host-test tests/file_object_lifetime_test.c \
  kernel_build true native_build true native_boot true fs_diag true

run_case rootfs-directory-object-host-test tests/directory_object_lifetime_test.c \
  kernel_build true native_build true native_boot true fs_diag true

run_case process-registry-source kernel/process.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true paging_tests true desktop_tests true security_service_tests true pmm_tests true

run_case process-registry-header kernel/include/process.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case process-thread-admission kernel/thread.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case process-reap-host-test tests/process_reap_admission_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case ipc-channel-source kernel/ipc.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true paging_tests true

run_case ipc-channel-header kernel/include/ipc.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true paging_tests true

run_case ipc-syscall-source kernel/syscall.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case ipc-channel-host-test tests/ipc_lifetime_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true paging_tests true



run_case pci-lock-runtime kernel/pci.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case ticket-lock-kernel-header kernel/include/ticket_lock.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case irq-state-architecture-contract kernel/include/irq_state.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case sync-architecture-contract-script scripts/test_sync_architecture_contracts.py \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false

run_case tlb-shootdown-header kernel/include/tlb_shootdown.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case tlb-shootdown-source kernel/tlb_shootdown.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case tlb-shootdown-host-test tests/tlb_shootdown_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case tlb-shootdown-contract scripts/test_tlb_shootdown_contract.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case address-space-tlb-reclaim kernel/address_space.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true desktop_tests true security_service_tests true paging_tests true timer_tests true fs_diag true pmm_tests true 

run_case address-space-tlb-reclaim-header kernel/include/address_space.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true desktop_tests true security_service_tests true paging_tests true timer_tests true fs_diag true

run_case address-space-tlb-reclaim-contract scripts/test_address_space_tlb_reclaim_contract.sh \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case usercopy-cpu-local-header kernel/include/cpu_local.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case usercopy-cpu-local-layout kernel/cpu_local.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case ap-private-prepare-source kernel/ap_cpu_prepare.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-private-prepare-header kernel/include/ap_cpu_prepare.h \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-private-prepare-host-test tests/ap_cpu_prepare_test.c \
  kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true

run_case ap-private-prepare-kernel-integration kernel/kernel.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case ap-c-entry-kernel kernel/kernel.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true pmm_tests true paging_tests true 

run_case ap-private-gdt-tss-assembly kernel/idt.asm \
  kernel_build true iso_build true iso_boot true native_build true native_boot true timer_tests true fs_diag true

run_case ap-entry-contract-test tests/ap_entry_contract_test.sh \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true timer_tests true


run_case generic-dma-implementation kernel/dma.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case xhci-controller-runtime kernel/usb_xhci.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case xhci-controller-header kernel/include/usb_xhci.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case generic-dma-api kernel/include/dma.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case usb-generic-dma-bridge kernel/usb_dma.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case pci-bar-transaction kernel/pci.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case pci-bar-api kernel/include/pci.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case pci-resource-architecture docs/PCI-RESOURCE-ARCHITECTURE.md \
  doc_check true kernel_build false iso_build false iso_boot false native_build false native_boot false
run_case usb-descriptor-parser kernel/usb_desc.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case usb-descriptor-api kernel/include/usb_desc.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case usb-descriptor-host-test tests/usb_desc_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case netdev-registry-kernel kernel/netdev.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case netdev-registry-api kernel/include/netdev.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case netdev-registry-host-stress tests/netdev_concurrency_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case netdev-registry-test-script scripts/test_netdev_concurrency.sh \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true

run_case xhci-pci-bar-snapshot kernel/usb_xhci.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true


# Workflow contracts: keep the No-APIC matcher aligned with the current CPUID
# diagnostic, and ensure the native EDD fixture runs after earlier test failures.

run_case native-root-edd3-ata kernel/ata_pio.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-boot-protocol kernel/boot_protocol.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-manifest kernel/init_manifest.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-manifest-header kernel/include/init_manifest.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-trust-store kernel/init_trust_store.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-trust-store-header kernel/include/init_trust_store.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-elf-loader kernel/elf_loader.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-process-context kernel/process.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-vfs-context kernel/vfs.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-thread-teardown kernel/thread.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-address-space kernel/address_space.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-stage2 boot/native_stage2.asm \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-manifest-generator scripts/create_init_manifest.py \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-signed-init-installer tools/install_prosenjit_init.c \
  doc_check false kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag true

run_case native-root-signed-init-positive-test scripts/test_install_prosenjit_init_positive.sh \
  doc_check false kernel_build true iso_build false iso_boot false native_build true native_boot true fs_diag true

run_case native-root-ata-resolution-test tests/ata_edd_match_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-signature-test tests/init_manifest_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-trust-selftest tests/init_trust_store_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-process-reap-test tests/process_reap_admission_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-01 kernel/include/ata_pio.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-02 kernel/init.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-03 kernel/include/init.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-04 kernel/include/elf_loader.h \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-05 tests/boot_protocol_test.c \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

run_case native-root-extra-06 tests/test_create_init_manifest.py \
  doc_check true kernel_build true iso_build true iso_boot true native_build true native_boot true fs_diag true pmm_tests true paging_tests true timer_tests true

WORKFLOW="$ROOT/.github/workflows/build.yml"
grep -Fq "BSP CPUID MSR/PAE/APIC/LM/NX/x2APIC =" "$WORKFLOW"
grep -Fq "ERROR BSP missing required x86-64/SMP features; mask=0x0000000000000004" "$WORKFLOW"
grep -Fq 'grep -Fq "ProsenjitOS: early kernel entry" build/qemu-noapic-serial.log' "$WORKFLOW"
if grep -Fq 'if ! grep -Fq "ProsenjitOS: APIC MSR access/fault-containment self-test passed" build/qemu-noapic-serial.log' "$WORKFLOW"; then
  echo "No-APIC test must assert early fail-closed admission, not a post-admission APIC self-test" >&2
  exit 1
fi
grep -Fq "native_build == 'true' && steps.changes.outputs.native_boot == 'true' }}" "$WORKFLOW"
if grep -Fq 'if: ${{ success() && ((github.event_name == '\''pull_request'\'' && (github.event.pull_request.number == 954' "$WORKFLOW"; then
  echo "Repeated SMP acceptance must not be silently skipped after an earlier boot failure" >&2
  exit 1
fi
grep -Fq "steps.changes.outputs.iso_boot == 'true' && steps.build_artifacts.outcome == 'success'" "$WORKFLOW"
if grep -Fq "if: steps.changes.outputs.native_build == 'true' && steps.changes.outputs.native_boot == 'true'" "$WORKFLOW"; then
  echo "Stage-2 EDD fixture must not inherit the implicit success() condition" >&2
  exit 1
fi

python3 - "$WORKFLOW" <<'PY'
from pathlib import Path
import sys

workflow = Path(sys.argv[1]).read_text(encoding="utf-8")
steps = (
    "Supplemental eight-vCPU UEFI runtime validation",
    "Run SMP v1 50/50 repeated UEFI/OVMF acceptance",
)
for name in steps:
    marker = f"- name: {name}"
    start = workflow.find(marker)
    if start < 0:
        raise SystemExit(f"missing required SMP acceptance step: {name}")
    next_step = workflow.find("\\n      - name:", start + len(marker))
    block = workflow[start: next_step if next_step >= 0 else len(workflow)]
    condition = next((line for line in block.splitlines() if line.strip().startswith("if:")), "")
    required_prs = (1064, 1068, 1069, 1077) if name == "Run SMP v1 50/50 repeated UEFI/OVMF acceptance" else (1064, 1068, 1069)
    for pr_number in required_prs:
        if f"github.event.pull_request.number == {pr_number}" not in condition:
            raise SystemExit(f"PR #{pr_number} is not enrolled in required SMP acceptance step: {name}")
PY

if [[ "$run_case_invocations" -ne "$declared_run_case_count" ]]; then
  echo "::error::Executed $run_case_invocations of $declared_run_case_count declared CI path-mapping cases" >&2
  exit 1
fi
echo "ProsenjitOS CI changed-path dependency mapping tests passed ($run_case_invocations independent cases)."

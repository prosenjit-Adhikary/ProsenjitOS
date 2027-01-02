#!/usr/bin/env bash
set -euo pipefail

# Classify changed repository paths into the validation contracts that exercise
# them. Input is a newline-delimited path file; output is GitHub key=value data.
if [[ $# -ne 2 ]]; then
  echo "Usage: $0 <changed-paths-file> <github-output-file>" >&2
  exit 2
fi
changed_paths_file="$1"
output_file="$2"
if [[ ! -f "$changed_paths_file" ]]; then
  echo "Changed-path input does not exist: $changed_paths_file" >&2
  exit 2
fi

doc_check=false
kernel_build=false
# Lightweight host contract suites and CI policy checks are mandatory.
desktop_tests=true
framebuffer_tests=true
security_service_tests=true
pmm_tests=false
paging_tests=false
timer_tests=false
fs_diag=false

# Native root publication changes share kernel lifetime, mapping and interrupt
# boundaries. Keep the paging-lock, concurrent-PMM and timer/IRQ regression
# contracts in the validation matrix for every native-root lifecycle change.
iso_build=false
iso_boot=false
native_build=false
native_boot=false
ci_mapping_tests=true
qemu_policy_tests=true
full_matrix=false

while IFS= read -r path || [[ -n "$path" ]]; do
  # Process-rooted filesystem syscall changes need architecture contracts,
  # both boot paths, and the persistent-root acceptance fixture. Keep this
  # dependency explicit so a new ABI number cannot silently skip Native BIOS.
  case "$path" in
    kernel/syscall.c|kernel/include/syscall.h|include/abi/syscall.h|boot/entry.asm|kernel/kernel.c|scripts/test_rootfs_architecture_contract.sh)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      pmm_tests=true
      paging_tests=true
      timer_tests=true
      ;;
  esac

  case "$path" in
    kernel/rootfs.c|kernel/include/rootfs.h|kernel/storage.c|kernel/include/storage.h|kernel/init.c|kernel/include/init.h|kernel/vfs.c|kernel/include/vfs.h|tests/storage_root_selector_test.c)
      pmm_tests=true
      paging_tests=true
      timer_tests=true
      ;;
  esac

  [[ -n "$path" ]] || continue

  case "$path" in
    *.md|*.markdown|boot/native_*|include/abi/boot.h|kernel/boot_protocol.c|kernel/include/boot_protocol.h|kernel/rootfs.c|kernel/include/rootfs.h|kernel/vfs.c|kernel/include/vfs.h|kernel/storage.c|kernel/include/storage.h|kernel/prosenjitfs.c|include/prosenjitfs.h)
      # Boot and root-filesystem lifecycle changes must be checked against
      # their documented architecture even when no Markdown changed.
      doc_check=true
      ;;
  esac

  case "$path" in
    kernel/pci.c|kernel/include/pci.h)
      doc_check=true
      native_build=true
      native_boot=true
      ;;
  esac

  case "$path" in
    tests/acpi_madt_test.c|tests/acpi_root_test.c|tests/acpi_boot_test.c|tests/acpi_memory_test.c|tests/grub_boot_adapter_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
  esac

  # PMM metadata is consumed by every kernel memory-management path. Run
  # cross-thread allocator stress plus both boot integrations for its changes.
  case "$path" in
    kernel/memory.c|kernel/include/memory.h|tests/pmm_concurrency_test.c|scripts/test_pmm_concurrency.sh)
      pmm_tests=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # Shared kernel mappings and per-process page tables require serialization.
  # The source contract and both boot paths must remain in the regression matrix.
  case "$path" in
    kernel/paging.c|kernel/include/paging.h|kernel/address_space.c|kernel/include/address_space.h|kernel/process.c|kernel/elf_loader.c|scripts/test_paging_lock_contracts.sh)
      paging_tests=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      desktop_tests=true
      security_service_tests=true
      timer_tests=true
      ;;
  esac

  # Deferred TLB reclamation is a kernel safety boundary. Test-script changes
  # must select both boot paths and the IRQ/timer integration checks as well.
  case "$path" in
    scripts/test_address_space_tlb_reclaim_contract.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      ;;
  esac

  # CPU topology/lifecycle code is linked into the kernel and must be
  # exercised through both Multiboot2 and native Boot Protocol entry paths.
  # Host fixtures alone cannot validate the native loader/kernel handoff.
  case "$path" in
    kernel/cpu_topology.c|kernel/cpu_runtime.c|kernel/include/cpu_topology.h|kernel/include/cpu_runtime.h|tests/cpu_topology_test.c|tests/cpu_runtime_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      # SMP lifecycle changes must retain desktop/DML and SCC regressions too.
      desktop_tests=true
      security_service_tests=true
      ;;
  esac

# AP SIPI trampoline, page selection and startup mailbox code are built
  # and host-tested here, but the normal boot path still does not issue INIT/SIPI.
  case "$path" in
    kernel/ap_startup.c|kernel/include/ap_startup.h|kernel/ap_trampoline_page.c|kernel/include/ap_trampoline_page.h|kernel/ap_cpu_prepare.c|kernel/include/ap_cpu_prepare.h|tests/ap_startup_mailbox_test.c|tests/ap_trampoline_page_test.c|tests/ap_cpu_prepare_test.c|tests/ap_entry_contract_test.sh|kernel/kernel.c|kernel/idt.asm|boot/ap_trampoline.asm|boot/ap_long_mode_transition.asm)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      timer_tests=true
      ;;
  esac

  # The AP C-entry contract fixture pins documentation to the implemented
  # private-descriptor/GS startup boundary as well as its runtime build gates.
  case "$path" in
    tests/ap_entry_contract_test.sh)
      doc_check=true
      ;;
  esac

  # CPU-local registry and pure GDT/TSS descriptor preparation are compiled
  # into the kernel and covered by host tests; this slice does not execute
  # privileged GS/MSR operations or AP startup.
  case "$path" in
    tests/cpu_local_test.c|tests/cpu_arch_test.c|tests/segment_state_test.c|tests/user_segment_state_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      timer_tests=true
      ;;
  esac

  # CPU-local state and reserved IPI receive logic are kernel runtime changes.
  # Validate both boot protocols as well as the timer/interrupt entry contract;
  # host-only fixtures cannot exercise the privileged receive path.
  case "$path" in
    kernel/cpu_local.c|kernel/include/cpu_local.h|kernel/smp_ipi.c|tests/cpu_local_test.c|tests/smp_ipi_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      doc_check=true
      ;;
  esac

  # Usercopy fault recovery is a privileged GS-relative assembly path. Its
  # state, C helpers, offset ABI and boot order require both boot modes.
  case "$path" in
    kernel/usercopy.c|kernel/usercopy.asm|kernel/include/usercopy.h|kernel/include/cpu_local.h|kernel/include/cpu_local_offsets.h|kernel/include/cpu_local_offsets.inc|kernel/cpu_local.c|kernel/kernel.c|tests/usercopy_percpu_test.c|scripts/test_usercopy_percpu_contract.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      fs_diag=true
      ;;
  esac

  # CPU feature discovery reuses the boot-captured CPUID snapshot and is
  # shared by native BIOS and Multiboot2 kernel boots.
  case "$path" in
    kernel/cpu_features.c|kernel/include/cpu_features.h)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
    tests/cpu_features_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
    tests/apic_base_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
    kernel/apic.c|kernel/apic_hw.c|kernel/include/apic.h|kernel/kernel.c|tests/apic_ipi_test.c|scripts/test_lapic_mmio_probe_contract.sh|scripts/test_tlb_ipi_contract.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      timer_tests=true
      ;;
  esac

  # Changing the selector or any workflow can invalidate the test-selection
  # policy itself. Fail safe: run every implemented gate and test the selector.
  case "$path" in
    .github/workflows/*|.github/actions/*|scripts/classify_ci_changes.sh|scripts/test_ci_change_mapping.sh)
      full_matrix=true
      ci_mapping_tests=true
      qemu_policy_tests=true
      ;;
  esac

  # Object references and per-process handle tables are shared kernel state.
  # Exercise host contention and both boot protocols, including the in-kernel
  # object/handle invariant self-test.
  case "$path" in
    kernel/ipc.c|kernel/include/ipc.h|kernel/syscall.c|tests/ipc_lifetime_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      timer_tests=true
      paging_tests=true
      ;;
  esac

  case "$path" in
    kernel/process.c|kernel/include/process.h|kernel/thread.c|kernel/include/thread.h|kernel/include/scheduler_cpu_admission.h|tests/process_reap_admission_test.c|tests/scheduler_cpu_admission_test.c|scripts/test_smp_scheduler_lock_contract.sh)
      # Process reap tears down address spaces and returns their pages to PMM.
      # Keep allocator concurrency coverage in the process-lifetime regression set.
      pmm_tests=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      timer_tests=true
      ;;
  esac

  case "$path" in
    kernel/file_object.c|kernel/directory_object.c|kernel/include/file_object.h|kernel/include/directory_object.h|kernel/syscall.c|include/abi/syscall.h|tests/file_object_lifetime_test.c|tests/directory_object_lifetime_test.c|scripts/test_file_object_lifetime.sh|scripts/test_directory_object_lifetime.sh)
      kernel_build=true
      native_build=true
      native_boot=true
      ;;
  esac

  case "$path" in
    kernel/object.c|kernel/include/object.h|tests/object_lifetime_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      ;;
  esac

  # Boot framebuffer handoff, driver binding, mapping and pixel conversion
  # have a dedicated host contract suite; run it for every related source,
  # ABI, fixture, build target or test-script change.
  case "$path" in
    kernel/framebuffer.c|kernel/framebuffer_blit.c|kernel/display.c|kernel/include/framebuffer.h|kernel/include/display.h|include/abi/display.h|tests/framebuffer_test.c|tests/framebuffer_driver_test.c|scripts/test_framebuffer.sh|Makefile)
      framebuffer_tests=true
      ;;
  esac

  # xHCI/MSC DMA ownership is exercised by both boot protocols. A change to
  # controller teardown must run native BIOS QEMU as well as the ISO runtime.
  case "$path" in
    kernel/usb_xhci.c|kernel/include/usb_xhci.h|kernel/usb_msc.c|kernel/include/usb_msc.h)
      doc_check=true
      native_build=true
      native_boot=true
      ;;
  esac

  # Every kernel translation unit, kernel-private header, shared ABI header,
  # and vendored FatFs source/header is compiled into or consumed by the kernel.
  # The ISO QEMU integration boot exercises the broad kernel self-test suite.
  case "$path" in
    kernel/*|kernel/include/*|include/*|third_party/fatfs/*)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
  esac

  # GRUB configuration is an ISO boot contract; common entry/header code is
  # shared by GRUB and native BIOS and must be tested through both paths.
  case "$path" in
    scripts/test_bios_edd_stage2_fixture.sh|scripts/test_native_stage2_edd.sh)
      doc_check=true
      kernel_build=true
      native_build=true
      native_boot=true
      ;;
  esac

  case "$path" in
    boot/grub.cfg)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
    boot/entry.asm|boot/ap_trampoline.asm|boot/multiboot2_header.asm)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      ;;
    boot/native_*)
      kernel_build=true
      native_build=true
      native_boot=true
      ;;
  esac

  case "$path" in
    tests/storage_root_selector_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # Build orchestration changes validate both artifact builders, but do not
  # boot unchanged runtime/loader code.
  case "$path" in
    scripts/create_usb_dual_fs_image.py)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
    scripts/build.sh|Makefile)
      kernel_build=true
      iso_build=true
      native_build=true
      ;;
  esac

  # kernel_main() contains both Multiboot2 and native Boot Protocol dispatch.
  # Any edit to this shared entry point must boot both loaders, even when the
  # changed code is not a storage-specific path.
  case "$path" in
    kernel/kernel.c)
      native_build=true
      native_boot=true
      ;;
  esac

  # Native BIOS QEMU also verifies the real-disk, partition, VFS and filesystem
  # contracts. These are dependencies of the native persistent-mount path.
  case "$path" in
    kernel/linker.ld)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
    kernel/ata_pio.c|kernel/block.c|kernel/storage.c|kernel/partition.c|kernel/prosenjitfs.c|kernel/fatfs_*.c|kernel/vfs*.c|kernel/include/ata_pio.h|kernel/include/block.h|kernel/include/partition.h|kernel/include/prosenjitfs.h|kernel/include/storage.h|kernel/include/fatfs_*.h|kernel/include/vfs.h|include/prosenjitfs*.h|include/prosenjitfs_format.h|include/vfs_provider.h|third_party/fatfs/*)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # This objdump output is diagnostic only and is useful for the core block /
  # ATA / partition / ProsenjitFS call path, not for every filesystem provider.
  case "$path" in
    kernel/ata_pio.c|kernel/block.c|kernel/storage.c|kernel/partition.c|kernel/prosenjitfs.c|kernel/include/ata_pio.h|kernel/include/block.h|kernel/include/partition.h|kernel/include/prosenjitfs.h|kernel/include/storage.h|include/prosenjitfs*.h|include/prosenjitfs_format.h)
      fs_diag=true
      ;;
  esac

  # The native image formatter is built and consumed only by the native
  # disk-image path; it does not alter the ISO kernel/runtime contract.
  case "$path" in
    tools/mkprosenjitfs.c)
      kernel_build=true
      native_build=true
      native_boot=true
      ;;
  esac

  # Host-side tests are selected only for the code and fixtures they compile
  # or inspect. The timer/stack scripts also inspect scheduler, IPC, syscall,
  # interrupt-frame and boot-entry source contracts.
  case "$path" in
    user/desktop/*|tests/desktop_manager_test.c|scripts/desktop_complete.sh|scripts/test_desktop_manager.sh|include/abi/desktop.h|tests/desktop_abi_test.c|scripts/test_desktop_abi.sh)
      desktop_tests=true
      ;;
    user/security/*|tests/security_control_center_service_test.c|scripts/test_security_control_center_service.sh)
      security_service_tests=true
      ;;
    kernel/idt.asm|kernel/context_switch.asm|kernel/syscall.c|kernel/thread.c|kernel/ipc.c|kernel/kernel.c|kernel/paging.c|kernel/timer.c|kernel/segment_state.c|kernel/process.c|kernel/include/segment_state.h|kernel/include/user_segment_state.h|kernel/include/kernel_cpu.h|kernel/include/thread.h|kernel/include/ipc.h|kernel/include/timer.h|boot/entry.asm|scripts/test_timer_irq_assembly.sh|scripts/test_kernel_stack_guard.sh|scripts/test_segment_state_assembly.sh)
      timer_tests=true
      ;;
    scripts/test_native_stage2_memory_map.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      ;;
    scripts/test_qemu_boot_timeout.sh)
      qemu_policy_tests=true
      ;;
  esac
  # Multi-CPU TLB fanout changes require host state-machine, timer/IRQ and
  # both boot paths even while AP scheduling is deliberately gated.
  case "$path" in
    kernel/tlb_shootdown.c|kernel/include/tlb_shootdown.h|tests/tlb_shootdown_test.c|scripts/test_tlb_shootdown_contract.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      ;;
  esac

  # Shared synchronization primitives are architecture contracts even
  # when the change does not touch Markdown. Exercise their source contract.
  case "$path" in
    kernel/include/irq_state.h|kernel/include/ticket_lock.h|kernel/pci.c|tests/ticket_lock_test.c|scripts/test_sync_architecture_contracts.py)
      doc_check=true
      ;;
  esac

  # PCI config transactions also require the native BIOS hardware path.
  case "$path" in
    kernel/pci.c|kernel/include/irq_state.h|kernel/include/ticket_lock.h)
      native_build=true
      native_boot=true
      ;;
  esac

  case "$path" in
    tests/ticket_lock_test.c)
      kernel_build=true
      iso_build=true
      iso_boot=true
      ;;
  esac

  # Driver registry, broker and display lifetime changes require host
  # contention plus ISO and native BIOS kernel boot verification.
  case "$path" in
    kernel/driver.c|kernel/device_broker.c|kernel/display.c|kernel/include/driver.h|kernel/include/device_broker.h|tests/driver_registry_concurrency_test.c|scripts/test_driver_registry_concurrency.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      doc_check=true
      ;;
  esac

  # USB MSC/HID descriptor parsing is a boot-critical driver boundary.
  # Run its host regression plus ISO and native BIOS runtime gates.
  case "$path" in
    kernel/usb_desc.c|kernel/include/usb_desc.h|tests/usb_desc_test.c)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # Network-device metadata and callback lifetimes require host contention and both boot paths.
  case "$path" in
    kernel/netdev.c|kernel/include/netdev.h|tests/network_foundation_test.c|tests/netdev_concurrency_test.c|scripts/test_netdev_concurrency.sh)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # NVMe protocol-core and controller code is a storage boundary. Run
  # both boot-protocol builds and the native storage diagnostics.
  case "$path" in
    kernel/nvme.c|kernel/nvme_hw.c|kernel/include/nvme.h|tests/nvme_core_test.c|tests/nvme_hw_test.c|docs/NVME-DRIVER-IMPLEMENTATION.md|kernel/kernel.c)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      ;;
  esac

  # AHCI HBA admission is a PCI/MMIO storage boundary. Exercise its host
  # decoder and both boot protocols; the first slice performs no DMA or I/O.
  case "$path" in
    kernel/ahci.c|kernel/include/ahci.h|tests/ahci_probe_test.c|docs/AHCI-DRIVER-IMPLEMENTATION.md)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      ;;
  esac

  # xHCI PCI resource snapshots must be reused without a second BAR sizing transaction.
  case "$path" in
    kernel/usb_xhci.c|kernel/include/usb_xhci.h)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac

  # PS/2 and PIC routing changes require IRQ source contracts and both boot paths.
  case "$path" in
    kernel/input.c|kernel/include/input.h|kernel/pic.c|kernel/include/pic.h|kernel/idt.asm|kernel/kernel.c|scripts/test_timer_irq_assembly.sh)
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      timer_tests=true
      ;;
  esac

  # Generic DMA ownership, mask, and synchronization contracts are boot-tested
  # through both loader paths before any storage controller may consume them.
  case "$path" in
    kernel/dma.c|kernel/include/dma.h|kernel/usb_dma.c|kernel/include/usb_dma.h)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      ;;
  esac


  # Native-root boot depends on EDD3 identity, signed manifest admission,
  # ELF/process/VFS ownership and bootstrap scheduler teardown. Every change
  # to this boundary requires both ISO and Native BIOS acceptance plus memory
  # and lifecycle contracts; do not let a native-only change skip this path.
  case "$path" in
    boot/native_stage2.asm|kernel/ata_pio.c|kernel/include/ata_pio.h|kernel/boot_protocol.c|kernel/init.c|kernel/include/init.h|kernel/init_manifest.c|kernel/include/init_manifest.h|kernel/init_trust_store.c|kernel/include/init_trust_store.h|kernel/kernel.c|kernel/address_space.c|kernel/elf_loader.c|kernel/include/elf_loader.h|kernel/process.c|kernel/include/process.h|kernel/thread.c|kernel/include/thread.h|kernel/vfs.c|kernel/include/vfs.h|kernel/storage.c|kernel/prosenjitfs.c|scripts/create_init_manifest.py|scripts/test_bios_edd_stage2_fixture.sh|scripts/test_native_stage2_edd.sh|tests/ata_edd_match_test.c|tests/boot_protocol_test.c|tests/init_manifest_test.c|tests/init_trust_store_test.c|tests/process_reap_admission_test.c|tests/test_create_init_manifest.py)
      doc_check=true
      kernel_build=true
      iso_build=true
      iso_boot=true
      native_build=true
      native_boot=true
      fs_diag=true
      pmm_tests=true
      paging_tests=true
      timer_tests=true
      ;;
  esac

done < "$changed_paths_file"

# Every kernel boot integration run must exercise the ProsenjitFS block-init
# call/return diagnostic. The old narrow path list silently skipped this
# native-filesystem boundary for unrelated kernel/runtime changes.
if [[ "$iso_boot" == true || "$native_boot" == true ]]; then
  fs_diag=true
fi

if [[ "$full_matrix" == true ]]; then
  doc_check=true
  kernel_build=true
  desktop_tests=true
  framebuffer_tests=true
  security_service_tests=true
  pmm_tests=true
  paging_tests=true
  timer_tests=true
  fs_diag=true
  iso_build=true
  iso_boot=true
  native_build=true
  native_boot=true
fi

{
  echo "doc_check=$doc_check"
  echo "kernel_build=$kernel_build"
  echo "desktop_tests=$desktop_tests"
  echo "framebuffer_tests=$framebuffer_tests"
  echo "security_service_tests=$security_service_tests"
  echo "pmm_tests=$pmm_tests"
  echo "paging_tests=$paging_tests"
  echo "timer_tests=$timer_tests"
  echo "fs_diag=$fs_diag"
  echo "iso_build=$iso_build"
  echo "iso_boot=$iso_boot"
  echo "native_build=$native_build"
  echo "native_boot=$native_boot"
  echo "ci_mapping_tests=$ci_mapping_tests"
  echo "qemu_policy_tests=$qemu_policy_tests"
} >> "$output_file"

echo "Selected checks: docs=$doc_check; kernel build=$kernel_build; desktop=$desktop_tests; framebuffer=$framebuffer_tests; security-service=$security_service_tests; timer/IRQ=$timer_tests; filesystem diagnostics=$fs_diag; ISO build/boot=$iso_build/$iso_boot; native BIOS build/boot=$native_build/$native_boot; CI mapping=$ci_mapping_tests; QEMU timeout policy=$qemu_policy_tests"

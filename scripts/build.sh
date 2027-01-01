#!/usr/bin/env bash
set -euo pipefail
trap 'status=$?; printf "Build failed at line %s: %s (exit %s)\\n" "${BASH_LINENO[0]:-unknown}" "$BASH_COMMAND" "$status" >&2; exit "$status"' ERR

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
BUILD="$ROOT/build"
ISO="$BUILD/prosenjitOS.iso"

# Fail before deleting any previous build output when the host toolchain is
# incomplete. Keep this list aligned with every external command used below.
BUILD_ISO="${PROSENJITOS_BUILD_ISO:-1}"
BUILD_NATIVE_BIOS="${PROSENJITOS_BUILD_NATIVE_BIOS:-1}"
BUILD_UEFI="${PROSENJITOS_BUILD_UEFI:-1}"
TEST_BOOT="${PROSENJITOS_TEST_BOOT:-0}"
for value in "$BUILD_ISO" "$BUILD_NATIVE_BIOS" "$BUILD_UEFI" "$TEST_BOOT"; do
    if [[ "$value" != "0" && "$value" != "1" ]]; then
        echo "PROSENJITOS_BUILD_ISO, PROSENJITOS_BUILD_NATIVE_BIOS, PROSENJITOS_BUILD_UEFI and PROSENJITOS_TEST_BOOT must be 0 or 1" >&2
        exit 2
    fi
done

required_tools=(
    awk bash cat cmp cp dd gcc grep ld ln mkdir nasm nm objcopy python3 rm sha256sum stat truncate
)
if [[ "$BUILD_ISO" == "1" ]]; then
    required_tools+=(grub-file grub-mkrescue grub-script-check mcopy mformat xorriso)
fi
if [[ "$BUILD_NATIVE_BIOS" == "1" ]]; then
    required_tools+=(mkfifo)
fi
if [[ "$BUILD_UEFI" == "1" ]]; then
    required_tools+=(objdump readelf mcopy mmd mdir mformat)
fi
for tool in "${required_tools[@]}"; do
    if ! command -v "$tool" >/dev/null 2>&1; then
        echo "Missing required build tool: $tool" >&2
        exit 127
    fi
done

if [[ -z "$ROOT" || "$BUILD" != "$ROOT/build" || "$BUILD" == "/" ]]; then
    echo "Refusing unsafe build directory: $BUILD" >&2
    exit 2
fi

rm -rf -- "$BUILD"
mkdir -p "$BUILD/obj"

# Assemble, embed and link the real-mode SIPI trampoline plus the RX long-mode
# transition stub used by the validated AP C-entry handoff.
nasm -f bin "$ROOT/boot/ap_trampoline.asm" -o "$BUILD/ap_trampoline.bin"
nasm -f elf64 "$ROOT/boot/ap_long_mode_transition.asm" \
    -o "$BUILD/obj/ap_long_mode_transition.o"
(
    cd "$BUILD"
    ld -r -b binary ap_trampoline.bin -o obj/ap_trampoline_blob.o
)
objcopy --rename-section .data=.rodata,alloc,load,readonly,data,contents \
    "$BUILD/obj/ap_trampoline_blob.o"
AP_TRAMPOLINE_BYTES="$(stat -c '%s' "$BUILD/ap_trampoline.bin")"
if [[ "$AP_TRAMPOLINE_BYTES" -eq 0 || "$AP_TRAMPOLINE_BYTES" -gt 0xC00 ]]; then
    echo "AP trampoline image must be 1..3072 bytes; got $AP_TRAMPOLINE_BYTES" >&2
    exit 1
fi

# Exercise low-memory SIPI page admission without touching physical memory.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/ap_trampoline_page.c" "$ROOT/tests/ap_trampoline_page_test.c" \
    -o "$BUILD/ap_trampoline_page_test"
"$BUILD/ap_trampoline_page_test"

# Exercise the versioned AP mailbox/INIT-SIPI state machine using callback
# fakes; this never sends a hardware IPI or marks a CPU online.
gcc -std=c11 -Wall -Wextra -Werror -no-pie -I"$ROOT/kernel/include" \
    "$ROOT/kernel/ap_startup.c" "$ROOT/kernel/cpu_topology.c" \
    "$ROOT/kernel/cpu_runtime.c" "$ROOT/kernel/cpu_local.c" \
    "$ROOT/kernel/cpu_arch.c" "$ROOT/tests/ap_startup_mailbox_test.c" \
    -o "$BUILD/ap_startup_mailbox_test"
"$BUILD/ap_startup_mailbox_test"

# Validate private AP IDT/GDT/TSS plus isolated stacks without INIT/SIPI.
gcc -std=c11 -Wall -Wextra -Werror -no-pie -I"$ROOT/kernel/include" \
    "$ROOT/kernel/ap_cpu_prepare.c" "$ROOT/kernel/cpu_arch.c" \
    "$ROOT/kernel/cpu_topology.c" "$ROOT/kernel/cpu_runtime.c" \
    "$ROOT/kernel/cpu_local.c" "$ROOT/tests/ap_cpu_prepare_test.c" \
    -o "$BUILD/ap_cpu_prepare_test"
"$BUILD/ap_cpu_prepare_test"
bash "$ROOT/tests/ap_entry_contract_test.sh"

# The same freestanding parser is exercised by a native host-side adversarial test.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" \
    "$ROOT/kernel/boot_protocol.c" "$ROOT/tests/boot_protocol_test.c" \
    -o "$BUILD/boot_protocol_test"

# Decode the CPUID.01H:EDX feature snapshot already captured by boot/entry.asm.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_features.c" "$ROOT/tests/cpu_features_test.c" \
    -o "$BUILD/cpu_features_test"
"$BUILD/cpu_features_test"

# Exercise pure APIC topology/vector decoders without privileged instructions.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/kernel/acpi_madt.c" "$ROOT/kernel/apic.c" \
    "$ROOT/tests/apic_base_test.c" -o "$BUILD/apic_base_test"
"$BUILD/apic_base_test"

# ICR encoding and bounded send ordering are tested against a fake LAPIC backend.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/kernel/apic.c" "$ROOT/tests/apic_ipi_test.c" \
    -o "$BUILD/apic_ipi_test"
"$BUILD/apic_ipi_test"

bash "$ROOT/scripts/test_lapic_mmio_probe_contract.sh"
bash "$ROOT/scripts/test_apic_msr_fault_containment.sh"
gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/tests/apic_msr_probe_test.c" -o "$BUILD/apic_msr_probe_test"
"$BUILD/apic_msr_probe_test"

bash "$ROOT/scripts/test_native_stage2_memory_map.sh"
bash "$ROOT/scripts/test_native_stage2_edd.sh"

# Execute the IF=0 guard in ring 3; the MSR stubs prove no privileged helper
# is reached when a normal userspace caller has interrupts enabled.
gcc -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$ROOT/kernel/include" "$ROOT/kernel/apic.c" "$ROOT/kernel/apic_hw.c" \
    "$ROOT/tests/apic_msr_guard_test.c" -Wl,--gc-sections \
    -o "$BUILD/apic_msr_guard_test"
"$BUILD/apic_msr_guard_test"
"$BUILD/boot_protocol_test"

# Exercise EDD3 PCI BDF/channel/unit matching with live config-space snapshots.
gcc -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/ata_pio.c" "$ROOT/tests/ata_edd_match_test.c" \
    -Wl,--gc-sections -o "$BUILD/ata_edd_match_test"
"$BUILD/ata_edd_match_test"

# Exercise fail-closed native-root candidate policy with an isolated host probe.
gcc -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/block.c" "$ROOT/kernel/partition.c" \
    "$ROOT/kernel/storage.c" "$ROOT/tests/storage_root_selector_test.c" \
    -Wl,--gc-sections -o "$BUILD/storage_root_selector_test"
"$BUILD/storage_root_selector_test"

# Translate hostile Multiboot2 memory/module tags into the common Boot v1 ABI.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/boot_protocol.c" "$ROOT/kernel/grub_boot_adapter.c" \
    "$ROOT/tests/grub_boot_adapter_test.c" -o "$BUILD/grub_boot_adapter_test"

# Validate bounded framebuffer pixel conversion and destination pitch handling.
bash "$ROOT/scripts/test_framebuffer.sh"
"$BUILD/grub_boot_adapter_test"

# Validate bounded newc initramfs parsing and path/type rejection.
gcc -std=c11 -Wall -Wextra -Werror -pedantic \
    -I"$ROOT/kernel/include" \
    "$ROOT/kernel/initramfs.c" "$ROOT/tests/initramfs_test.c" \
    -o "$BUILD/initramfs_test"

# Exercise canonical init manifests, exact image binding, and the kernel-owned keyring.
gcc -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections \
    -I"$ROOT/kernel/include" \
    "$ROOT/kernel/init_manifest.c" "$ROOT/kernel/init_trust_store.c" \
    "$ROOT/kernel/security_file.c" "$ROOT/kernel/security_signature.c" \
    "$ROOT/kernel/sha512.c" "$ROOT/kernel/ed25519_field.c" \
    "$ROOT/kernel/ed25519_point.c" "$ROOT/kernel/ed25519_scalar.c" \
    "$ROOT/tests/init_manifest_test.c" -Wl,--gc-sections \
    -o "$BUILD/init_manifest_test"
gcc -std=c11 -Wall -Wextra -Werror -pedantic \
    -I"$ROOT/kernel/include" \
    "$ROOT/kernel/init_trust_store.c" "$ROOT/tests/init_trust_store_test.c" \
    -o "$BUILD/init_trust_store_test"
"$BUILD/init_trust_store_test"
"$BUILD/init_manifest_test"
python3 "$ROOT/tests/test_create_init_manifest.py"

# Enforce the global-root/VFS lifecycle architecture contract.
bash "$ROOT/scripts/test_rootfs_architecture_contract.sh"

# Exercise global root publication, pinned snapshots, and concurrent unpublish.
gcc -std=c11 -Wall -Wextra -Werror -pthread -DPROS_ROOTFS_HOST_TEST \
    -I"$ROOT/kernel/include" "$ROOT/kernel/rootfs.c" \
    "$ROOT/tests/rootfs_lifecycle_test.c" -o "$BUILD/rootfs_lifecycle_test"
"$BUILD/rootfs_lifecycle_test"
"$BUILD/initramfs_test"

# Validate bounded ACPI MADT decoding, RSDT/XSDT discovery and Multiboot2 RSDP extraction.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/kernel/acpi_madt.c" "$ROOT/tests/acpi_madt_test.c" \
    -o "$BUILD/acpi_madt_test"
"$BUILD/acpi_madt_test"

# Convert the validated MADT CPU records into a bounded startup candidate list.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_topology.c" "$ROOT/tests/cpu_topology_test.c" \
    -o "$BUILD/cpu_topology_test"
"$BUILD/cpu_topology_test"

# Exercise atomic CPU lifecycle transitions, including concurrent AP start claims.
gcc -std=c11 -Wall -Wextra -Werror -pthread -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_topology.c" "$ROOT/kernel/cpu_runtime.c" \
    "$ROOT/tests/cpu_runtime_test.c" -o "$BUILD/cpu_runtime_test"

# Validate per-CPU local records and xAPIC identity lookup without GS/MSR access.
gcc -std=c11 -Wall -Wextra -Werror -pthread -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_topology.c" "$ROOT/kernel/cpu_local.c" \
    "$ROOT/tests/cpu_local_test.c" -o "$BUILD/cpu_local_test"
bash "$ROOT/scripts/test_tlb_ipi_contract.sh"
bash "$ROOT/scripts/test_tlb_shootdown_contract.sh"
bash "$ROOT/scripts/test_address_space_tlb_reclaim_contract.sh"
"$BUILD/cpu_local_test"

# Validate current-CPU fault-state isolation with two independent CPU-local records.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/kernel/usercopy.c" "$ROOT/tests/usercopy_percpu_test.c" \
    -o "$BUILD/usercopy_percpu_test"
"$BUILD/usercopy_percpu_test"
bash "$ROOT/scripts/test_usercopy_percpu_contract.sh"

# Validate private GDT/TSS descriptor construction without LGDT/LTR or GS writes.
gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_arch.c" "$ROOT/tests/cpu_arch_test.c" \
    -o "$BUILD/cpu_arch_test"

# Validate per-thread FS/GS state and the segment MSR transition model.
gcc -std=c11 -Wall -Wextra -Werror -DPROS_SEGMENT_STATE_HOST_TEST \
    -I"$ROOT/kernel/include" "$ROOT/kernel/segment_state.c" \
    "$ROOT/tests/segment_state_test.c" -o "$BUILD/segment_state_test"
"$BUILD/segment_state_test"

gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/kernel/include" \
    "$ROOT/tests/user_segment_state_test.c" -o "$BUILD/user_segment_state_test"
"$BUILD/user_segment_state_test"
"$BUILD/cpu_arch_test"
"$BUILD/cpu_runtime_test"

gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/boot_protocol.c" "$ROOT/kernel/acpi_memory.c" \
    "$ROOT/kernel/acpi_root.c" "$ROOT/tests/acpi_root_test.c" \
    -o "$BUILD/acpi_root_test"
"$BUILD/acpi_root_test"

gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/acpi_memory.c" "$ROOT/tests/acpi_memory_test.c" \
    -o "$BUILD/acpi_memory_test"

"$BUILD/acpi_memory_test"

gcc -std=c11 -Wall -Wextra -Werror -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/boot_protocol.c" "$ROOT/kernel/acpi_boot.c" \
    "$ROOT/tests/acpi_boot_test.c" -o "$BUILD/acpi_boot_test"
"$BUILD/acpi_boot_test"

# Exercise the real PMM initializer against a parsed v1 handoff. The host
# fixture verifies that only usable pages are exposed and all firmware-owned
# ranges stay unavailable; unused kernel code is discarded at link time.
gcc -std=c11 -Wall -Wextra -Werror -DPROSENJIT_HOST_TEST \
    -ffunction-sections -fdata-sections -g -O1 \
    -fsanitize=address,undefined -fno-omit-frame-pointer \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/boot_protocol.c" "$ROOT/kernel/memory.c" \
    "$ROOT/tests/boot_v1_pmm_test.c" \
    -Wl,--gc-sections -Wl,--defsym=__kernel_start=0x100000 \
    -Wl,--defsym=__kernel_end=0x110000 \
    -o "$BUILD/boot_v1_pmm_test"
ASAN_OPTIONS="${ASAN_OPTIONS:-abort_on_error=1}" \
UBSAN_OPTIONS="${UBSAN_OPTIONS:-print_stacktrace=1:halt_on_error=1}" \
    "$BUILD/boot_v1_pmm_test"

# Native input decoder and bounded IRQ-to-consumer queue regression.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/input.c" "$ROOT/kernel/usb_hid.c" \
    "$ROOT/tests/input_test.c" -o "$BUILD/input_test"

# Host-side USB MSC/HID configuration-descriptor parser regression.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/kernel/usb_desc.c" "$ROOT/tests/usb_desc_test.c" \
    -o "$BUILD/usb_desc_test"

# Host-side regression tests for native Ethernet/ARP/IPv4 and network-device primitives.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -I"$ROOT/kernel/include" \
    "$ROOT/kernel/netdev.c" "$ROOT/kernel/netproto.c" \
    "$ROOT/tests/network_foundation_test.c" -o "$BUILD/network_foundation_test"
"$BUILD/network_foundation_test"
bash "$ROOT/scripts/test_netdev_concurrency.sh"
"$BUILD/input_test"
"$BUILD/usb_desc_test"

# Exercise the IRQ-safe FIFO ticket lock's IF restore, wraparound and
# contended mutual exclusion behavior with the production atomic primitive.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -pthread -I"$ROOT/kernel/include" \
    "$ROOT/tests/ticket_lock_test.c" -o "$BUILD/ticket_lock_test"

# Exercise reserved LAPIC IPI receive semantics without privileged MMIO/MSR.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -pthread -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_local.c" "$ROOT/kernel/smp_ipi.c" \
    "$ROOT/tests/smp_ipi_test.c" -o "$BUILD/smp_ipi_test"
"$BUILD/smp_ipi_test"

gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/kernel/cpu_local.c" "$ROOT/kernel/tlb_shootdown.c" \
    "$ROOT/tests/tlb_shootdown_test.c" -o "$BUILD/tlb_shootdown_test"
"$BUILD/tlb_shootdown_test"
bash "$ROOT/scripts/test_smp_ipi_assembly.sh"

"$BUILD/ticket_lock_test"

# Validate fail-closed BSP admission and scheduler lock integration.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -I"$ROOT/kernel/include" \
    "$ROOT/tests/scheduler_cpu_admission_test.c" -o "$BUILD/scheduler_cpu_admission_test"
"$BUILD/scheduler_cpu_admission_test"
bash "$ROOT/scripts/test_smp_scheduler_lock_contract.sh"

gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -pthread -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/object.c" "$ROOT/tests/object_lifetime_test.c" \
    -o "$BUILD/object_lifetime_test"
"$BUILD/object_lifetime_test"

# Process registry/reap admission gate: retained lookup, current-process
# ownership, thread-attach exclusion and deterministic claim-vs-lookup order.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -DPROS_PROCESS_TEST_HOOKS -DPROS_PROCESS_EXIT_QUIESCE_SPINS=200000u \
    -ffunction-sections -fdata-sections -pthread \
    -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/object.c" "$ROOT/kernel/process.c" \
    "$ROOT/tests/process_reap_admission_test.c" \
    -Wl,--gc-sections -o "$BUILD/process_reap_admission_test"
"$BUILD/process_reap_admission_test"

# Validate IPC operation pins and independent waiter ownership.
gcc -std=c11 -Wall -Wextra -Werror -pedantic -DPROSENJIT_HOST_TEST \
    -pthread -I"$ROOT/include" -I"$ROOT/kernel/include" \
    "$ROOT/kernel/object.c" "$ROOT/kernel/ipc.c" \
    "$ROOT/tests/ipc_lifetime_test.c" -o "$BUILD/ipc_lifetime_test"
"$BUILD/ipc_lifetime_test"

nasm -f elf64 "$ROOT/boot/multiboot2_header.asm" -o "$BUILD/obj/multiboot2_header.o"
nasm -f elf64 "$ROOT/boot/entry.asm" -o "$BUILD/obj/entry.o"
nasm -I"$ROOT/" -f elf64 "$ROOT/kernel/usercopy.asm" -o "$BUILD/obj/usercopy_asm.o"
nasm -f elf64 "$ROOT/kernel/idt.asm" -o "$BUILD/obj/idt.o"
nasm -f elf64 "$ROOT/kernel/context_switch.asm" -o "$BUILD/obj/context_switch.o"

CFLAGS=(-m64 -march=x86-64 -mtune=generic -mno-bmi2 -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-pie -fno-stack-protector -mno-red-zone -mno-sse -mno-mmx -I"$ROOT/kernel/include" -I"$ROOT/include" -I"$ROOT/third_party/fatfs" -I"$ROOT/third_party/fatfs/include" -Wall -Wextra -Werror -O2)

# Test images may continue through the embedded CPL3 acceptance harness when
# no persistent /init or native UEFI root controller is present. Production
# builds keep TEST_BOOT=0 and retain the mandatory fail-closed root policy.
if [[ "$TEST_BOOT" == "1" ]]; then
    CFLAGS+=(-DPROSENJIT_TEST_BOOT)
fi

gcc "${CFLAGS[@]}" -c "$ROOT/kernel/kernel.c" -o "$BUILD/obj/kernel.o"
# CI test images define PROSENJIT_TEST_BOOT to exercise the embedded acceptance
# harness. Also compile the production branch with that macro explicitly
# undefined so native signed-/init scheduler handoff cannot silently rot.
if [[ "$TEST_BOOT" == "1" ]]; then
    gcc "${CFLAGS[@]}" -U PROSENJIT_TEST_BOOT -c "$ROOT/kernel/kernel.c" \
        -o "$BUILD/obj/kernel-production-check.o"
fi
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/memory.c" -o "$BUILD/obj/memory.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/dma.c" -o "$BUILD/obj/dma.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/boot_protocol.c" -o "$BUILD/obj/boot_protocol.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/acpi_memory.c" -o "$BUILD/obj/acpi_memory.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/cpu_features.c" -o "$BUILD/obj/cpu_features.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/apic.c" -o "$BUILD/obj/apic.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/smp_ipi.c" -o "$BUILD/obj/smp_ipi.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/tlb_shootdown.c" -o "$BUILD/obj/tlb_shootdown.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/cpu_topology.c" -o "$BUILD/obj/cpu_topology.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/cpu_runtime.c" -o "$BUILD/obj/cpu_runtime.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/cpu_local.c" -o "$BUILD/obj/cpu_local.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/cpu_arch.c" -o "$BUILD/obj/cpu_arch.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ap_trampoline_page.c" -o "$BUILD/obj/ap_trampoline_page.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ap_startup.c" -o "$BUILD/obj/ap_startup.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ap_cpu_prepare.c" -o "$BUILD/obj/ap_cpu_prepare.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/segment_state.c" -o "$BUILD/obj/segment_state.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/apic_hw.c" -o "$BUILD/obj/apic_hw.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/grub_boot_adapter.c" -o "$BUILD/obj/grub_boot_adapter.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/initramfs.c" -o "$BUILD/obj/initramfs.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/acpi_madt.c" -o "$BUILD/obj/acpi_madt.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/acpi_root.c" -o "$BUILD/obj/acpi_root.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/acpi_boot.c" -o "$BUILD/obj/acpi_boot.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/paging.c" -o "$BUILD/obj/paging.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/heap.c" -o "$BUILD/obj/heap.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/address_space.c" -o "$BUILD/obj/address_space.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/elf_loader.c" -o "$BUILD/obj/elf_loader.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/syscall.c" -o "$BUILD/obj/syscall.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/object.c" -o "$BUILD/obj/object.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usercopy.c" -o "$BUILD/obj/usercopy.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ipc.c" -o "$BUILD/obj/ipc.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/process.c" -o "$BUILD/obj/process.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/init.c" -o "$BUILD/obj/init.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/init_manifest.c" -o "$BUILD/obj/init_manifest.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/init_trust_store.c" -o "$BUILD/obj/init_trust_store.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/service_manager.c" -o "$BUILD/obj/service_manager.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/thread.c" -o "$BUILD/obj/thread.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/timer.c" -o "$BUILD/obj/timer.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/intent.c" -o "$BUILD/obj/intent.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_file.c" -o "$BUILD/obj/security_file.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/sha512.c" -o "$BUILD/obj/sha512.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ed25519_field.c" -o "$BUILD/obj/ed25519_field.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ed25519_point.c" -o "$BUILD/obj/ed25519_point.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ed25519_scalar.c" -o "$BUILD/obj/ed25519_scalar.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_provider.c" -o "$BUILD/obj/security_provider.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_signature.c" -o "$BUILD/obj/security_signature.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_admission.c" -o "$BUILD/obj/security_admission.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_quarantine.c" -o "$BUILD/obj/security_quarantine.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_exec.c" -o "$BUILD/obj/security_exec.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_monitor.c" -o "$BUILD/obj/security_monitor.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/security_hardening.c" -o "$BUILD/obj/security_hardening.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/pic.c" -o "$BUILD/obj/pic.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/input.c" -o "$BUILD/obj/input.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_hid.c" -o "$BUILD/obj/usb_hid.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/block.c" -o "$BUILD/obj/block.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/fatfs_disk.c" -o "$BUILD/obj/fatfs_disk.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/fatfs_provider.c" -o "$BUILD/obj/fatfs_provider.o"
gcc "${CFLAGS[@]}" -c "$ROOT/third_party/fatfs/ff.c" -o "$BUILD/obj/fatfs_ff.o"
gcc "${CFLAGS[@]}" -c "$ROOT/third_party/fatfs/option/ffunicode.c" -o "$BUILD/obj/fatfs_unicode.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/vfs.c" -o "$BUILD/obj/vfs.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/vfs_provider.c" -o "$BUILD/obj/vfs_provider.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/prosenjitfs.c" -o "$BUILD/obj/prosenjitfs.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/partition.c" -o "$BUILD/obj/partition.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/storage.c" -o "$BUILD/obj/storage.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/rootfs.c" -o "$BUILD/obj/rootfs.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/fatfs_libc.c" -o "$BUILD/obj/fatfs_libc.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/pci.c" -o "$BUILD/obj/pci.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_msc.c" -o "$BUILD/obj/usb_msc.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_dma.c" -o "$BUILD/obj/usb_dma.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_xhci.c" -o "$BUILD/obj/usb_xhci.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_xhci_ring.c" -o "$BUILD/obj/usb_xhci_ring.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/usb_desc.c" -o "$BUILD/obj/usb_desc.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/driver.c" -o "$BUILD/obj/driver.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/health.c" -o "$BUILD/obj/health.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/crash_record.c" -o "$BUILD/obj/crash_record.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/log.c" -o "$BUILD/obj/log.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/log_persist.c" -o "$BUILD/obj/log_persist.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/driver_class.c" -o "$BUILD/obj/driver_class.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/network.c" -o "$BUILD/obj/network.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/netdev.c" -o "$BUILD/obj/netdev.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/netproto.c" -o "$BUILD/obj/netproto.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/driver_bundle.c" -o "$BUILD/obj/driver_bundle.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/device_broker.c" -o "$BUILD/obj/device_broker.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/display.c" -o "$BUILD/obj/display.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/framebuffer.c" -o "$BUILD/obj/framebuffer.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/framebuffer_blit.c" -o "$BUILD/obj/framebuffer_blit.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/driver_compat.c" -o "$BUILD/obj/driver_compat.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/nt_compat.c" -o "$BUILD/obj/nt_compat.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/pe_inspect.c" -o "$BUILD/obj/pe_inspect.o"
gcc "${CFLAGS[@]}" -c "$ROOT/kernel/ata_pio.c" -o "$BUILD/obj/ata_pio.o"

ld -m elf_x86_64 -T "$ROOT/kernel/linker.ld" -nostdlib -o "$BUILD/prosenjit.elf"   "$BUILD/obj/multiboot2_header.o" "$BUILD/obj/entry.o" "$BUILD/obj/idt.o"   "$BUILD/obj/context_switch.o" "$BUILD/obj/ap_long_mode_transition.o" "$BUILD/obj/ap_trampoline_blob.o" "$BUILD/obj/kernel.o" "$BUILD/obj/memory.o" "$BUILD/obj/dma.o" "$BUILD/obj/boot_protocol.o" "$BUILD/obj/acpi_memory.o" "$BUILD/obj/cpu_features.o" "$BUILD/obj/apic.o" "$BUILD/obj/smp_ipi.o" "$BUILD/obj/tlb_shootdown.o" "$BUILD/obj/cpu_topology.o" "$BUILD/obj/cpu_runtime.o" "$BUILD/obj/cpu_local.o" "$BUILD/obj/cpu_arch.o" "$BUILD/obj/ap_trampoline_page.o" "$BUILD/obj/ap_startup.o" "$BUILD/obj/ap_cpu_prepare.o" "$BUILD/obj/segment_state.o" "$BUILD/obj/apic_hw.o" "$BUILD/obj/grub_boot_adapter.o" "$BUILD/obj/initramfs.o" "$BUILD/obj/acpi_madt.o" "$BUILD/obj/acpi_root.o" "$BUILD/obj/acpi_boot.o"   "$BUILD/obj/paging.o" "$BUILD/obj/heap.o" "$BUILD/obj/address_space.o" "$BUILD/obj/elf_loader.o"   "$BUILD/obj/syscall.o" "$BUILD/obj/object.o" "$BUILD/obj/usercopy.o"   "$BUILD/obj/usercopy_asm.o" "$BUILD/obj/ipc.o" "$BUILD/obj/process.o" "$BUILD/obj/init.o" "$BUILD/obj/init_manifest.o" "$BUILD/obj/init_trust_store.o" "$BUILD/obj/service_manager.o"   "$BUILD/obj/thread.o" "$BUILD/obj/timer.o" "$BUILD/obj/intent.o"   "$BUILD/obj/security_file.o" "$BUILD/obj/sha512.o" "$BUILD/obj/ed25519_field.o" "$BUILD/obj/ed25519_point.o" "$BUILD/obj/ed25519_scalar.o" "$BUILD/obj/security_provider.o" "$BUILD/obj/security_signature.o" "$BUILD/obj/security_admission.o"   "$BUILD/obj/security_quarantine.o" "$BUILD/obj/security_exec.o" "$BUILD/obj/security_monitor.o" "$BUILD/obj/security_hardening.o" "$BUILD/obj/pic.o" "$BUILD/obj/input.o" "$BUILD/obj/usb_hid.o"   "$BUILD/obj/block.o" "$BUILD/obj/fatfs_disk.o" "$BUILD/obj/fatfs_provider.o" "$BUILD/obj/fatfs_ff.o" "$BUILD/obj/fatfs_unicode.o" "$BUILD/obj/vfs.o" "$BUILD/obj/vfs_provider.o" "$BUILD/obj/prosenjitfs.o" "$BUILD/obj/partition.o" "$BUILD/obj/storage.o" "$BUILD/obj/rootfs.o" "$BUILD/obj/fatfs_libc.o" "$BUILD/obj/pci.o" "$BUILD/obj/usb_msc.o" "$BUILD/obj/usb_dma.o" "$BUILD/obj/usb_xhci.o" "$BUILD/obj/usb_xhci_ring.o" "$BUILD/obj/usb_desc.o" "$BUILD/obj/driver.o" "$BUILD/obj/health.o" "$BUILD/obj/crash_record.o" "$BUILD/obj/log.o" "$BUILD/obj/log_persist.o" "$BUILD/obj/driver_class.o" "$BUILD/obj/network.o" "$BUILD/obj/netdev.o" "$BUILD/obj/netproto.o" "$BUILD/obj/driver_bundle.o" "$BUILD/obj/device_broker.o" "$BUILD/obj/display.o" "$BUILD/obj/framebuffer.o" "$BUILD/obj/framebuffer_blit.o" "$BUILD/obj/driver_compat.o" "$BUILD/obj/nt_compat.o" "$BUILD/obj/pe_inspect.o" "$BUILD/obj/ata_pio.o"

if [[ "$BUILD_UEFI" == "1" ]]; then
    # The EFI loader resolves this private kernel handoff entry from .symtab.
    # Require the assembly export to be STT_FUNC rather than relying on an
    # address-only STT_NOTYPE symbol that the loader intentionally rejects.
    if ! readelf --wide --symbols "$BUILD/prosenjit.elf" |
        awk '$4 == "FUNC" && $8 == "uefi_enter_legacy32" { found = 1 }
             END { exit !found }'; then
        echo "Kernel ELF is missing a typed uefi_enter_legacy32 function symbol" >&2
        exit 1
    fi
fi

# Build a relocatable PE32+ UEFI application. It uses only the UEFI ABI and
# freestanding code; no host libc or gnu-efi runtime is linked into the image.
if [[ "$BUILD_UEFI" == "1" ]]; then
    UEFI_CFLAGS=(-m64 -march=x86-64 -ffreestanding -fPIC -fno-builtin
        -fno-stack-protector -fno-asynchronous-unwind-tables -fno-unwind-tables
        -fno-ident -fshort-wchar -mno-red-zone -mno-sse -mno-mmx
        -I"$ROOT/include" -Wall -Wextra -Werror -O2)
    gcc "${UEFI_CFLAGS[@]}" -c "$ROOT/boot/uefi_loader.c" \
        -o "$BUILD/obj/uefi_loader.o"
    # Keep the preferred EFI image range away from the kernel's fixed
    # 1-MiB PT_LOAD region. The loader also checks LoadedImage.ImageBase at
    # runtime because firmware may relocate the application.
    ld -mi386pep --subsystem 10 --entry efi_main --image-base 0x20000000 \
        --enable-reloc-section -Bsymbolic \
        -o "$BUILD/BOOTX64.EFI" "$BUILD/obj/uefi_loader.o"
    python3 - "$BUILD/BOOTX64.EFI" "$BUILD/prosenjit.elf" <<'PY'
import pathlib
import struct
import sys

image = pathlib.Path(sys.argv[1]).read_bytes()
kernel = pathlib.Path(sys.argv[2]).read_bytes()
if len(image) < 0x100 or image[:2] != b"MZ":
    raise SystemExit("UEFI loader is not a DOS/PE image")
if len(kernel) < 64 or kernel[:4] != b"\x7fELF" or kernel[4] != 2 or kernel[5] != 1:
    raise SystemExit("UEFI kernel input is not a little-endian ELF64 image")
pe = struct.unpack_from("<I", image, 0x3C)[0]
if pe > len(image) - 24 or image[pe:pe + 4] != b"PE\0\0":
    raise SystemExit("UEFI loader has no valid PE signature")
machine, sections, _, _, _, optional_size, _ = struct.unpack_from(
    "<HHIIIHH", image, pe + 4
)
if machine != 0x8664 or optional_size < 112:
    raise SystemExit("UEFI loader is not PE32+ x86-64")
optional = pe + 24
if struct.unpack_from("<H", image, optional)[0] != 0x20B:
    raise SystemExit("UEFI loader optional header is not PE32+")
if struct.unpack_from("<H", image, optional + 68)[0] != 10:
    raise SystemExit("UEFI loader subsystem is not EFI application")
entry_rva = struct.unpack_from("<I", image, optional + 16)[0]
image_base = struct.unpack_from("<Q", image, optional + 24)[0]
image_size = struct.unpack_from("<I", image, optional + 56)[0]
if entry_rva == 0 or image_size == 0 or entry_rva >= image_size:
    raise SystemExit("UEFI loader entry RVA is missing or outside SizeOfImage")
early_limit = 0x40000000
if image_base == 0 or image_base >= early_limit or image_size > early_limit - image_base:
    raise SystemExit("UEFI loader preferred image range is outside the early physical window")
loader_page_start = image_base & ~0xFFF
loader_page_end = (image_base + image_size + 0xFFF) & ~0xFFF
if loader_page_end <= loader_page_start:
    raise SystemExit("UEFI loader preferred image page range is invalid")

# The kernel uses fixed physical PT_LOAD addresses beginning at 1 MiB.
# Ensure the PE's preferred range cannot occupy any of those pages.
kernel_phoff = struct.unpack_from("<Q", kernel, 32)[0]
kernel_phentsize = struct.unpack_from("<H", kernel, 54)[0]
kernel_phnum = struct.unpack_from("<H", kernel, 56)[0]
if kernel_phentsize != 56 or kernel_phnum == 0 or kernel_phnum > 128:
    raise SystemExit("UEFI kernel ELF program-header table is invalid")
if kernel_phoff > len(kernel) or kernel_phnum * kernel_phentsize > len(kernel) - kernel_phoff:
    raise SystemExit("UEFI kernel ELF program-header table is truncated")
for index in range(kernel_phnum):
    ph = struct.unpack_from("<IIQQQQQQ", kernel, kernel_phoff + index * kernel_phentsize)
    p_type, _, _, _, paddr, _, memsz, _ = ph
    if p_type != 1:
        continue
    if memsz == 0 or paddr >= early_limit or memsz > early_limit - paddr:
        raise SystemExit("UEFI kernel PT_LOAD range is malformed or outside early memory")
    segment_page_start = paddr & ~0xFFF
    segment_page_end = (paddr + memsz + 0xFFF) & ~0xFFF
    if segment_page_start < loader_page_end and loader_page_start < segment_page_end:
        raise SystemExit(
            "UEFI preferred image range overlaps fixed kernel PT_LOAD pages: "
            f"loader=[0x{loader_page_start:x},0x{loader_page_end:x}) "
            f"kernel=[0x{segment_page_start:x},0x{segment_page_end:x})"
        )

section_table = optional + optional_size
entry_is_executable = False
for index in range(sections):
    off = section_table + index * 40
    if off > len(image) - 40:
        raise SystemExit("UEFI loader section table is truncated")
    virtual_size, virtual_address, raw_size, raw_offset = struct.unpack_from(
        "<IIII", image, off + 8
    )
    characteristics = struct.unpack_from("<I", image, off + 36)[0]
    span = max(virtual_size, raw_size)
    if virtual_address <= entry_rva < virtual_address + span:
        if characteristics & 0x20000000:
            entry_is_executable = True
if not entry_is_executable:
    raise SystemExit("UEFI loader entry RVA is not inside an executable PE section")
reloc = struct.unpack_from("<II", image, optional + 112 + 5 * 8)
if not reloc[0] or not reloc[1]:
    raise SystemExit("UEFI loader has no base-relocation directory")
print(
    "Native PE32+ EFI application header, executable entry RVA "
    f"0x{entry_rva:x} (image base 0x{image_base:x}), and relocation "
    "directory verified."
)
PY
    gcc -std=c11 -Wall -Wextra -Werror -no-pie \
        -I"$ROOT/include" -I"$ROOT/kernel/include" \
        "$ROOT/tests/uefi_loader_contract_test.c" \
        -o "$BUILD/uefi_loader_contract_test"
    "$BUILD/uefi_loader_contract_test"
fi

# Keep a narrow diagnostic for the last known ISO #GP address. This does not
# affect the image; it makes the exact faulting symbol/instruction visible in
# CI whenever a boot regression reproduces.
if command -v nm >/dev/null 2>&1; then
    echo "===== Kernel symbols surrounding last reported #GP (0x1007c2) ====="
    nm -n "$BUILD/prosenjit.elf" | awk '
        $1 ~ /^[0-9a-fA-F]+$/ {
            address = strtonum("0x" $1)
            if (address >= 0x100000 && address <= 0x101000)
                print
        }' 2>/dev/null || true
fi
if command -v objdump >/dev/null 2>&1; then
    echo "===== Kernel instructions around last reported #GP (0x1007c2) ====="
    objdump -d --start-address=0x100790 --stop-address=0x100800 \
        "$BUILD/prosenjit.elf" || true
fi
if command -v addr2line >/dev/null 2>&1; then
    echo "===== Kernel source location for last reported #GP ====="
    addr2line -e "$BUILD/prosenjit.elf" -f -C 0x1007c2 || true
fi


# Verify the exact Multiboot2 header tag sequence independently of grub-file.
# The loader requires the memory map and optionally accepts module tags.
objcopy --dump-section .text="$BUILD/text-header-check.bin" "$BUILD/prosenjit.elf"
python3 - "$BUILD/text-header-check.bin" <<'PY'
import pathlib
import struct
import sys

section = pathlib.Path(sys.argv[1]).read_bytes()
if len(section) < 88:
    raise SystemExit(f"Linked .text section is too short to contain the Multiboot2 header: {len(section)}")
blob = section[:88]
magic, arch, header_length, checksum = struct.unpack_from("<4I", blob, 0)
if magic != 0xE85250D6 or arch != 0 or header_length != len(blob):
    raise SystemExit("Multiboot2 fixed header fields are invalid")
if (magic + arch + header_length + checksum) & 0xFFFFFFFF:
    raise SystemExit("Multiboot2 header checksum is invalid")
mmap = struct.unpack_from("<HHII", blob, 16)
if mmap != (1, 0, 12, 6):
    raise SystemExit("Multiboot2 header must require the memory-map tag type 6")
if blob[28:32] != bytes(4):
    raise SystemExit("Multiboot2 mmap-request alignment padding must be zero")
module = struct.unpack_from("<HHII", blob, 32)
if module != (1, 1, 12, 3):
    raise SystemExit("Multiboot2 header must optionally request module tag type 3")
if blob[44:48] != bytes(4):
    raise SystemExit("Multiboot2 module-request alignment padding must be zero")
framebuffer = struct.unpack_from("<HHII", blob, 48)
if framebuffer != (1, 1, 12, 8):
    raise SystemExit("Multiboot2 header must optionally request framebuffer information tag 8")
if blob[60:64] != bytes(4):
    raise SystemExit("Multiboot2 framebuffer-request alignment padding must be zero")
acpi = struct.unpack_from("<HHIII", blob, 64)
if acpi != (1, 1, 16, 14, 15):
    raise SystemExit("Multiboot2 header must optionally request ACPI RSDP tags 14 and 15")
end_type, end_flags, end_size = struct.unpack_from("<HHI", blob, 80)
if (end_type, end_flags, end_size) != (0, 0, 8):
    raise SystemExit("Multiboot2 end tag is missing or malformed")
print("Multiboot2 header verified: required mmap + optional module, framebuffer, ACPI RSDP requests + end tag")
PY


if [[ "$BUILD_ISO" == "1" ]]; then
    mkdir -p "$BUILD/isodir/boot/grub"
    python3 "$ROOT/scripts/create_boot_test_initramfs.py" "$BUILD/isodir/boot/initramfs.cpio"
    grub-script-check "$ROOT/boot/grub.cfg"
    grub-file --is-x86-multiboot2 "$BUILD/prosenjit.elf"
cp "$BUILD/prosenjit.elf" "$BUILD/isodir/boot/prosenjit.elf"
cp "$ROOT/boot/grub.cfg" "$BUILD/isodir/boot/grub/grub.cfg"
grub-mkrescue -o "$ISO" "$BUILD/isodir" >/dev/null

# Validate the produced ISO as an artifact, not merely the exit status of
# grub-mkrescue. Confirm a BIOS El Torito entry and byte-identical boot files.
if [[ ! -s "$ISO" ]]; then
    echo "GRUB ISO creation produced an empty or missing image: $ISO" >&2
    exit 1
fi
ISO_BYTES="$(stat -c%s "$ISO")"
if (( ISO_BYTES % 2048 != 0 )); then
    echo "ISO image size is not aligned to 2048-byte ISO9660 blocks: $ISO_BYTES" >&2
    exit 1
fi
mkdir -p "$BUILD/iso-verify"
if ! xorriso -indev "$ISO" -report_el_torito plain \
    >"$BUILD/iso-verify/el-torito-report.txt" 2>&1; then
    cat "$BUILD/iso-verify/el-torito-report.txt" >&2
    echo "Unable to inspect ISO El Torito boot catalog" >&2
    exit 1
fi
if ! grep -Eiq 'BIOS' "$BUILD/iso-verify/el-torito-report.txt"; then
    cat "$BUILD/iso-verify/el-torito-report.txt" >&2
    echo "ISO does not advertise a BIOS El Torito boot entry" >&2
    exit 1
fi
if ! xorriso -osirrox on -indev "$ISO" \
    -extract /boot/prosenjit.elf "$BUILD/iso-verify/prosenjit.elf" \
    -extract /boot/initramfs.cpio "$BUILD/iso-verify/initramfs.cpio" \
    -extract /boot/grub/grub.cfg "$BUILD/iso-verify/grub.cfg" \
    >"$BUILD/iso-verify/extract.log" 2>&1; then
    cat "$BUILD/iso-verify/extract.log" >&2
    echo "Unable to extract required kernel/GRUB files from ISO" >&2
    exit 1
fi
cmp -s "$BUILD/prosenjit.elf" "$BUILD/iso-verify/prosenjit.elf" || {
    echo "Kernel embedded in ISO differs from the linked kernel ELF" >&2
    exit 1
}
cmp -s "$BUILD/isodir/boot/initramfs.cpio" "$BUILD/iso-verify/initramfs.cpio" || {
    echo "Initramfs handoff fixture embedded in ISO differs from generated archive" >&2
    exit 1
}
cmp -s "$ROOT/boot/grub.cfg" "$BUILD/iso-verify/grub.cfg" || {
    echo "GRUB configuration embedded in ISO differs from source" >&2
    exit 1
}
grub-file --is-x86-multiboot2 "$BUILD/iso-verify/prosenjit.elf" || {
    echo "Kernel extracted from ISO is not a valid Multiboot2 image" >&2
    exit 1
}
echo "Validated bootable BIOS ISO: $ISO ($ISO_BYTES bytes)"

echo "Built: $ISO"
fi

if [[ "$BUILD_NATIVE_BIOS" == "1" ]]; then
# Native BIOS boot artifact. This path deliberately does not depend on GRUB,
# MBR partition parsing, or a filesystem: the stage-1/2 loader reads the
# kernel from a fixed LBA layout. Partition/filesystem discovery remains a
# later storage concern.
NATIVE_DISK="$BUILD/prosenjit-native-bios.img"
NATIVE_STAGE2_SECTORS=24
NATIVE_STAGE2_LOAD_ADDRESS=0x8000
NATIVE_KERNEL_LOAD_BUFFER=0x10000
NATIVE_KERNEL_LOAD_LIMIT=0x18000
NATIVE_STAGE2_LOAD_END=$((NATIVE_STAGE2_LOAD_ADDRESS + NATIVE_STAGE2_SECTORS * 512))
if (( NATIVE_STAGE2_LOAD_END > NATIVE_KERNEL_LOAD_BUFFER )); then
    echo "Native stage-two image overlaps the kernel bounce buffer" >&2
    exit 1
fi
NATIVE_KERNEL_LBA=$((1 + NATIVE_STAGE2_SECTORS))
NATIVE_PFS_START_LBA=2048
NATIVE_PFS_SECTORS=512
objcopy -O binary "$BUILD/prosenjit.elf" "$BUILD/prosenjit.bin"
KERNEL_BYTES="$(stat -c%s "$BUILD/prosenjit.bin")"
KERNEL_START_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "__kernel_start" { print $1; exit }')"
KERNEL_END_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "__kernel_end" { print $1; exit }')"
KERNEL_BSS_START_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "__kernel_bss_start" { print $1; exit }')"
KERNEL_BSS_END_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "__kernel_bss_end" { print $1; exit }')"
KERNEL_BSS_AFTER_GUARD_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "__kernel_bss_after_guard" { print $1; exit }')"
# Keep the native BSS poison/canary fixture bounded by the linker-reserved kernel image.
if [[ ! "$KERNEL_START_HEX" =~ ^[0-9A-Fa-f]+$ ||
      ! "$KERNEL_END_HEX" =~ ^[0-9A-Fa-f]+$ ||
      ! "$KERNEL_BSS_START_HEX" =~ ^[0-9A-Fa-f]+$ ||
      ! "$KERNEL_BSS_END_HEX" =~ ^[0-9A-Fa-f]+$ ||
      ! "$KERNEL_BSS_AFTER_GUARD_HEX" =~ ^[0-9A-Fa-f]+$ ]]; then
    echo "Unable to resolve linked kernel/BSS bounds for native BIOS validation" >&2
    exit 1
fi
KERNEL_START=$((16#$KERNEL_START_HEX))
KERNEL_END=$((16#$KERNEL_END_HEX))
KERNEL_BSS_START=$((16#$KERNEL_BSS_START_HEX))
KERNEL_BSS_END=$((16#$KERNEL_BSS_END_HEX))
KERNEL_BSS_AFTER_GUARD=$((16#$KERNEL_BSS_AFTER_GUARD_HEX))
KERNEL_MEMORY_BYTES=$((KERNEL_END - KERNEL_START))
if (( KERNEL_START != 0x100000 || KERNEL_END <= KERNEL_START ||
      KERNEL_END > 0xFFFFFFFF || KERNEL_MEMORY_BYTES < KERNEL_BYTES ||
      KERNEL_MEMORY_BYTES <= 0 || KERNEL_BSS_START <= KERNEL_START ||
      KERNEL_BSS_END <= KERNEL_BSS_START ||
      KERNEL_BSS_AFTER_GUARD != KERNEL_BSS_END ||
      KERNEL_BSS_AFTER_GUARD >= KERNEL_END )); then
    echo "Linked kernel memory extent is invalid for the native BIOS loader" >&2
    exit 1
fi

# The Multiboot2 header is not guaranteed to be immediately followed by
# _start: the linker must honor the input .text alignment. Resolve the
# actual linked entry symbol instead of assuming a fixed 24-byte offset.
KERNEL_ENTRY_HEX="$(nm -n "$BUILD/prosenjit.elf" | awk '$3 == "_start" { print $1; exit }')"
if [[ ! "$KERNEL_ENTRY_HEX" =~ ^[0-9A-Fa-f]+$ ]]; then
    echo "Unable to resolve the linked native kernel entry symbol (_start)" >&2
    exit 1
fi
NATIVE_KERNEL_ENTRY_OFFSET=$((16#$KERNEL_ENTRY_HEX - 0x100000))
if (( NATIVE_KERNEL_ENTRY_OFFSET < 0 || NATIVE_KERNEL_ENTRY_OFFSET >= KERNEL_BYTES )); then
    echo "Linked native kernel entry is outside the flat kernel image" >&2
    exit 1
fi
echo "Native kernel entry offset: $NATIVE_KERNEL_ENTRY_OFFSET"

if (( KERNEL_BYTES == 0 )); then
    echo "Native kernel flat image is empty" >&2
    exit 1
fi
NATIVE_KERNEL_SECTORS=$(( (KERNEL_BYTES + 511) / 512 ))
if (( NATIVE_KERNEL_SECTORS == 0 )); then
    echo "Native bootloader kernel sector count is invalid" >&2
    exit 1
fi
if (( NATIVE_KERNEL_LBA < 1 + NATIVE_STAGE2_SECTORS )); then
    echo "Native kernel LBA overlaps the reserved stage-1/stage-2 boot area" >&2
    exit 1
fi
if (( NATIVE_KERNEL_LBA + NATIVE_KERNEL_SECTORS > NATIVE_PFS_START_LBA )); then
    echo "Native kernel image overlaps the reserved ProsenjitFS partition" >&2
    exit 1
fi

nasm -f bin -dSTAGE2_SECTORS="$NATIVE_STAGE2_SECTORS" \
    -dPFS_START_LBA="$NATIVE_PFS_START_LBA" -dPFS_SECTORS="$NATIVE_PFS_SECTORS" \
    "$ROOT/boot/native_stage1.asm" -o "$BUILD/native_stage1.bin"
nasm -f bin -l "$BUILD/native_stage2.lst" \
    -dKERNEL_LBA="$NATIVE_KERNEL_LBA" -dKERNEL_SECTORS="$NATIVE_KERNEL_SECTORS" \
    -dKERNEL_MEMORY_BYTES="$KERNEL_MEMORY_BYTES" \
    -dKERNEL_BSS_START="$KERNEL_BSS_START" \
    -dKERNEL_BSS_END="$KERNEL_BSS_END" \
    -dKERNEL_ENTRY_OFFSET="$NATIVE_KERNEL_ENTRY_OFFSET" \
    "$ROOT/boot/native_stage2.asm" -o "$BUILD/native_stage2.bin"

echo "===== Native stage-2 assembled far-return listing ====="
grep -n -B 12 -A 55 "copy_chunk_pm" "$BUILD/native_stage2.lst"

# NASM's listing addresses are section-relative and show pre-relocation bytes.
# Verify both the 32->16-bit protected-mode jump and the 16-bit real-mode jump
# in the final flat binary, including the ORG-adjusted physical code offsets.
python3 - "$BUILD/native_stage2.bin" "$BUILD/native_stage2.lst" <<'PY'
import pathlib
import re
import struct
import sys

binary_path, listing_path = sys.argv[1:]
image = pathlib.Path(binary_path).read_bytes()
listing = pathlib.Path(listing_path).read_text()
pm16_jump = None
real_jump = None
for line in listing.splitlines():
    match = re.search(r"\b([0-9A-Fa-f]{8})\s+[0-9A-Fa-f]+\s+", line)
    if not match:
        continue
    offset = int(match.group(1), 16)
    if "db 0x66, 0xEA" in line:
        pm16_jump = offset
    elif line.rstrip().endswith("db 0xEA"):
        real_jump = offset
if pm16_jump is None or real_jump is None:
    raise SystemExit("Unable to locate both native protected/real-mode far jumps")
if pm16_jump + 6 > len(image) or real_jump + 5 > len(image):
    raise SystemExit("Native far-jump pointer extends beyond stage-2 image")

pm16_target = struct.unpack_from("<HH", image, pm16_jump + 2)
expected_pm16 = 0x8000 + pm16_jump + 6
real_target = struct.unpack_from("<HH", image, real_jump + 1)
expected_real = 0x8000 + real_jump + 5
print(f"Native PM32->PM16 far jump: {image[pm16_jump:pm16_jump + 6].hex(' ')}")
print(f"Native PM16->real far jump: {image[real_jump:real_jump + 5].hex(' ')}")
print(f"Native PM32->PM16 target: selector {pm16_target[1]:#06x}, offset {pm16_target[0]:#06x}; expected selector 0x0018, offset {expected_pm16:#06x}")
print(f"Native PM16->real target: selector {real_target[1]:#06x}, offset {real_target[0]:#06x}; expected selector 0x0000, offset {expected_real:#06x}")
if image[pm16_jump:pm16_jump + 2] != bytes((0x66, 0xEA)) or pm16_target != (expected_pm16, 0x18):
    raise SystemExit("Native PM32->PM16 far-jump encoding/target is invalid")
if image[real_jump] != 0xEA or real_target != (expected_real, 0):
    raise SystemExit("Native PM16->real far-jump encoding/target is invalid")
print("Native protected/real-mode far-jump binary validation passed.")
PY
if (( $(stat -c%s "$BUILD/native_stage1.bin") != 512 )); then
    echo "Native stage-1 is not exactly one boot sector" >&2
    exit 1
fi
NATIVE_STAGE2_BYTES="$(stat -c%s "$BUILD/native_stage2.bin")"
if (( NATIVE_STAGE2_BYTES != NATIVE_STAGE2_SECTORS * 512 )); then
    echo "Native stage-2 does not exactly fill its reserved boot area" >&2
    exit 1
fi

NATIVE_KERNEL_END=$((NATIVE_KERNEL_LBA + NATIVE_KERNEL_SECTORS))
NATIVE_PFS_END=$((NATIVE_PFS_START_LBA + NATIVE_PFS_SECTORS))
NATIVE_TOTAL_SECTORS=$((NATIVE_KERNEL_END > NATIVE_PFS_END ? NATIVE_KERNEL_END : NATIVE_PFS_END))
truncate -s $((NATIVE_TOTAL_SECTORS * 512)) "$NATIVE_DISK"
dd if="$BUILD/native_stage1.bin" of="$NATIVE_DISK" bs=512 seek=0 conv=notrunc status=none
dd if="$BUILD/native_stage2.bin" of="$NATIVE_DISK" bs=512 seek=1 conv=notrunc status=none
dd if="$BUILD/prosenjit.bin" of="$NATIVE_DISK" bs=512 seek="$NATIVE_KERNEL_LBA" conv=notrunc status=none

# Read the complete image back and verify the boot signature, exact stage
# placement, kernel payload, MBR partition descriptor, and image geometry.
python3 - "$NATIVE_DISK" "$BUILD/native_stage1.bin" "$BUILD/native_stage2.bin" \
    "$BUILD/prosenjit.bin" "$NATIVE_STAGE2_SECTORS" "$NATIVE_KERNEL_LBA" \
    "$NATIVE_PFS_START_LBA" "$NATIVE_PFS_SECTORS" "$NATIVE_TOTAL_SECTORS" <<'PY'
import pathlib
import struct
import sys

(image_path, stage1_path, stage2_path, kernel_path, stage2_sectors,
 kernel_lba, pfs_lba, pfs_sectors, total_sectors) = sys.argv[1:]
stage2_sectors = int(stage2_sectors)
kernel_lba = int(kernel_lba)
pfs_lba = int(pfs_lba)
pfs_sectors = int(pfs_sectors)
total_sectors = int(total_sectors)

image = pathlib.Path(image_path).read_bytes()
stage1 = pathlib.Path(stage1_path).read_bytes()
stage2 = pathlib.Path(stage2_path).read_bytes()
kernel = pathlib.Path(kernel_path).read_bytes()

def require(condition, message):
    if not condition:
        raise SystemExit("Native disk image verification failed: " + message)

require(len(image) == total_sectors * 512, "unexpected total image size")
require(len(image) % 512 == 0, "image is not sector aligned")
require(len(stage1) == 512, "stage-1 is not one sector")
require(image[:512] == stage1, "stage-1 readback mismatch")
require(image[510:512] == b"\x55\xaa", "missing BIOS boot signature")
require(len(stage2) == stage2_sectors * 512, "stage-2 size does not match configured sectors")
require(image[512:(1 + stage2_sectors) * 512] == stage2, "stage-2 readback mismatch")
kernel_start = kernel_lba * 512
kernel_end = kernel_start + len(kernel)
require(kernel_end <= len(image), "kernel payload exceeds image")
require(image[kernel_start:kernel_end] == kernel, "kernel payload readback mismatch")
require(kernel_lba + (len(kernel) + 511) // 512 <= pfs_lba,
        "kernel overlaps the ProsenjitFS partition")
partition = image[446:462]
require(partition[0] == 0x80, "PFS partition is not marked active")
require(partition[4] == 0xDA, "unexpected PFS partition type")
require(struct.unpack_from("<I", partition, 8)[0] == pfs_lba,
        "PFS partition start LBA mismatch")
require(struct.unpack_from("<I", partition, 12)[0] == pfs_sectors,
        "PFS partition size mismatch")
require(pfs_lba + pfs_sectors <= total_sectors,
        "PFS partition extends beyond the image")
print("Native BIOS disk image layout/readback verification passed.")
PY

# Format only this freshly-created disposable test image with the kernel's
# own ProsenjitFS formatter. The running OS never auto-formats real disks.
gcc -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
    -ffunction-sections -fdata-sections -fno-builtin \
    -I"$ROOT/kernel/include" -I"$ROOT/include" \
    "$ROOT/tools/mkprosenjitfs.c" "$ROOT/kernel/prosenjitfs.c" \
    "$ROOT/kernel/partition.c" -Wl,--gc-sections -o "$BUILD/mkprosenjitfs"
"$BUILD/mkprosenjitfs" "$NATIVE_DISK"

# Refuse special files and malformed regular files before any sector writes.
# These tests use /dev/null and disposable files created inside BUILD only.
NATIVE_DISK_SHA_BEFORE="$(sha256sum "$NATIVE_DISK" | awk '{print $1}')"
if "$BUILD/mkprosenjitfs" /dev/null >/dev/null 2>&1; then
    echo "Formatter unexpectedly accepted a non-regular target" >&2
    exit 1
fi
ln -s "$NATIVE_DISK" "$BUILD/native-disk-image-symlink.img"
if "$BUILD/mkprosenjitfs" "$BUILD/native-disk-image-symlink.img" >/dev/null 2>&1; then
    echo "Formatter unexpectedly followed a symlink target" >&2
    exit 1
fi
mkdir "$BUILD/native-disk-image-directory"
if "$BUILD/mkprosenjitfs" "$BUILD/native-disk-image-directory" >/dev/null 2>&1; then
    echo "Formatter unexpectedly accepted a directory target" >&2
    exit 1
fi
mkfifo "$BUILD/native-disk-image-fifo"
if "$BUILD/mkprosenjitfs" "$BUILD/native-disk-image-fifo" >/dev/null 2>&1; then
    echo "Formatter unexpectedly accepted a FIFO target" >&2
    exit 1
fi
# Regular-file type alone is insufficient: require the expected MBR/partition.
truncate -s "$(stat -c%s "$NATIVE_DISK")" "$BUILD/invalid-regular-disk.img"
INVALID_IMAGE_SHA_BEFORE="$(sha256sum "$BUILD/invalid-regular-disk.img" | awk '{print $1}')"
if "$BUILD/mkprosenjitfs" "$BUILD/invalid-regular-disk.img" >/dev/null 2>&1; then
    echo "Formatter unexpectedly accepted a regular file without the expected MBR" >&2
    exit 1
fi
INVALID_IMAGE_SHA_AFTER="$(sha256sum "$BUILD/invalid-regular-disk.img" | awk '{print $1}')"
if [[ "$INVALID_IMAGE_SHA_BEFORE" != "$INVALID_IMAGE_SHA_AFTER" ]]; then
    echo "Formatter modified a regular file rejected for invalid disk layout" >&2
    exit 1
fi

# Preserve the valid PFS entry but add a second partition that overlaps it.
cp "$NATIVE_DISK" "$BUILD/overlapping-partition-disk.img"
python3 - "$BUILD/overlapping-partition-disk.img" "$NATIVE_PFS_START_LBA" "$NATIVE_PFS_SECTORS" <<'PY'
import struct
import sys

path = sys.argv[1]
pfs_start = int(sys.argv[2])
pfs_sectors = int(sys.argv[3])
with open(path, "r+b") as image:
    mbr = bytearray(image.read(512))
    entry = 446 + 16
    mbr[entry] = 0x00
    mbr[entry + 4] = 0x83
    struct.pack_into("<II", mbr, entry + 8, pfs_start + 1,
                     pfs_sectors)
    image.seek(0)
    image.write(mbr)
PY
OVERLAP_SHA_BEFORE="$(sha256sum "$BUILD/overlapping-partition-disk.img" | awk '{print $1}')"
if "$BUILD/mkprosenjitfs" "$BUILD/overlapping-partition-disk.img" >/dev/null 2>&1; then
    echo "Formatter unexpectedly accepted an overlapping MBR partition" >&2
    exit 1
fi
OVERLAP_SHA_AFTER="$(sha256sum "$BUILD/overlapping-partition-disk.img" | awk '{print $1}')"
if [[ "$OVERLAP_SHA_BEFORE" != "$OVERLAP_SHA_AFTER" ]]; then
    echo "Formatter modified an image rejected for overlapping partitions" >&2
    exit 1
fi

# Exercise additional malformed MBR layouts independently. Every rejected
# regular-file fixture must remain byte-for-byte unchanged.
create_bad_mbr_fixture() {
    local name="$1"
    local mode="$2"
    local fixture="$BUILD/$name"
    cp "$NATIVE_DISK" "$fixture"
    python3 - "$fixture" "$mode" "$NATIVE_PFS_START_LBA" "$NATIVE_PFS_SECTORS" <<'PY'
import os
import struct
import sys

path, mode = sys.argv[1], sys.argv[2]
pfs_start, pfs_sectors = int(sys.argv[3]), int(sys.argv[4])
with open(path, "r+b") as image:
    mbr = bytearray(image.read(512))
    total_sectors = os.fstat(image.fileno()).st_size // 512

    def entry(index):
        return 446 + index * 16

    def set_partition(index, status, kind, start, count):
        off = entry(index)
        mbr[off] = status
        mbr[off + 4] = kind
        struct.pack_into("<II", mbr, off + 8, start, count)

    if mode == "duplicate-pfs":
        set_partition(1, 0, 0xDA, pfs_start, pfs_sectors)
    elif mode == "wrong-pfs-start":
        set_partition(0, 0, 0xDA, pfs_start + 1, pfs_sectors)
    elif mode == "wrong-pfs-size":
        set_partition(0, 0, 0xDA, pfs_start, pfs_sectors - 1)
    elif mode == "invalid-status":
        set_partition(1, 0x7F, 0x83, pfs_start + pfs_sectors + 8, 8)
    elif mode == "partition-out-of-image":
        set_partition(1, 0, 0x83, total_sectors - 1, 2)
    else:
        raise SystemExit("unknown malformed-MBR fixture mode: " + mode)

    image.seek(0)
    image.write(mbr)
PY
    local before after
    before="$(sha256sum "$fixture" | awk '{print $1}')"
    if "$BUILD/mkprosenjitfs" "$fixture" >/dev/null 2>&1; then
        echo "Formatter unexpectedly accepted malformed MBR fixture: $mode" >&2
        exit 1
    fi
    after="$(sha256sum "$fixture" | awk '{print $1}')"
    if [[ "$before" != "$after" ]]; then
        echo "Formatter modified rejected malformed MBR fixture: $mode" >&2
        exit 1
    fi
}

create_bad_mbr_fixture "duplicate-pfs-partition.img" "duplicate-pfs"
create_bad_mbr_fixture "wrong-pfs-start.img" "wrong-pfs-start"
create_bad_mbr_fixture "wrong-pfs-size.img" "wrong-pfs-size"
create_bad_mbr_fixture "invalid-mbr-status.img" "invalid-status"
create_bad_mbr_fixture "out-of-image-partition.img" "partition-out-of-image"

NATIVE_DISK_SHA_AFTER="$(sha256sum "$NATIVE_DISK" | awk '{print $1}')"
if [[ "$NATIVE_DISK_SHA_BEFORE" != "$NATIVE_DISK_SHA_AFTER" ]]; then
    echo "Formatter refusal tests unexpectedly modified the valid disk image" >&2
    exit 1
fi

echo "Built native BIOS disk: $NATIVE_DISK"
echo "Native kernel sectors: $NATIVE_KERNEL_SECTORS"
echo "Native ProsenjitFS partition: LBA $NATIVE_PFS_START_LBA + $NATIVE_PFS_SECTORS sectors"
fi

if [[ "$BUILD_UEFI" == "1" ]]; then
    # Standard GPT + EFI System Partition GUID for UEFI firmware fallback discovery.
    # The native BIOS test disk above deliberately remains MBR/0xDA.
    UEFI_DISK="$BUILD/prosenjit-native-uefi.img"
    UEFI_PFS_LBA=2048
    UEFI_PFS_SECTORS=512
    UEFI_ESP_LBA=4096
    UEFI_ESP_SECTORS=131072
    UEFI_TOTAL_SECTORS=$((UEFI_ESP_LBA + UEFI_ESP_SECTORS + 64))
    UEFI_BACKUP_HEADER_LBA=$((UEFI_TOTAL_SECTORS - 1))
    UEFI_BACKUP_ENTRIES_LBA=$((UEFI_BACKUP_HEADER_LBA - 32))
    UEFI_FIRST_USABLE_LBA=34
    UEFI_LAST_USABLE_LBA=$((UEFI_BACKUP_ENTRIES_LBA - 1))
    UEFI_ESP_OFFSET=$((UEFI_ESP_LBA * 512))
    truncate -s $((UEFI_TOTAL_SECTORS * 512)) "$UEFI_DISK"
    python3 - "$UEFI_DISK" "$UEFI_TOTAL_SECTORS" \
        "$UEFI_PFS_LBA" "$UEFI_PFS_SECTORS" "$UEFI_ESP_LBA" "$UEFI_ESP_SECTORS" \
        "$UEFI_BACKUP_HEADER_LBA" "$UEFI_BACKUP_ENTRIES_LBA" \
        "$UEFI_FIRST_USABLE_LBA" "$UEFI_LAST_USABLE_LBA" <<'PY'
import struct, sys, uuid, zlib
(path, total, pfs_lba, pfs_count, esp_lba, esp_count,
 backup_header_lba, backup_entries_lba, first_usable, last_usable) = sys.argv[1:]
total, pfs_lba, pfs_count, esp_lba, esp_count, backup_header_lba, \
 backup_entries_lba, first_usable, last_usable = map(int, (
    total, pfs_lba, pfs_count, esp_lba, esp_count, backup_header_lba,
    backup_entries_lba, first_usable, last_usable))
COUNT, SIZE = 128, 128
ARRAY_BYTES, ARRAY_SECTORS = COUNT * SIZE, 32
PFS_TYPE = uuid.UUID("2A5CE317-91C8-4D77-A1CE-63F02D8B4410")
ESP_TYPE = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B")
DISK_GUID = uuid.UUID("D5E52C1B-06A7-4581-8443-12FE8FB96FD7")
PFS_UNIQUE = uuid.UUID("6A3D7B21-4A9F-41C3-8B52-029AA1DCE772")
ESP_UNIQUE = uuid.UUID("8F5A6C10-2D34-4C7A-941E-A7F1B2C3D4E5")
if (backup_header_lba != total - 1 or backup_entries_lba != backup_header_lba - ARRAY_SECTORS or
    first_usable != 2 + ARRAY_SECTORS or last_usable != backup_entries_lba - 1 or
    pfs_lba < first_usable or pfs_lba + pfs_count - 1 > last_usable or
    esp_lba < first_usable or esp_lba + esp_count - 1 > last_usable or
    pfs_lba + pfs_count > esp_lba or esp_lba + esp_count > last_usable + 1):
    raise SystemExit("UEFI GPT image geometry is inconsistent")
def make_entry(kind, unique, first, count, name):
    if not count or first < first_usable or first + count - 1 > last_usable:
        raise SystemExit("GPT partition extent outside usable LBAs")
    e = bytearray(SIZE)
    e[:16], e[16:32] = kind.bytes_le, unique.bytes_le
    struct.pack_into("<QQQ", e, 32, first, first + count - 1, 0)
    encoded = name.encode("utf-16le")
    if len(encoded) > 72: raise SystemExit("GPT partition name too long")
    e[56:56+len(encoded)] = encoded
    return e
entries = bytearray(ARRAY_BYTES)
entries[:SIZE] = make_entry(PFS_TYPE, PFS_UNIQUE, pfs_lba, pfs_count, "ProsenjitFS")
entries[SIZE:2*SIZE] = make_entry(ESP_TYPE, ESP_UNIQUE, esp_lba, esp_count, "EFI System")
entries_crc = zlib.crc32(entries) & 0xFFFFFFFF
def make_header(current, alternate, entries_lba):
    h = bytearray(512)
    h[:8] = b"EFI PART"
    struct.pack_into("<IIII", h, 8, 0x00010000, 92, 0, 0)
    struct.pack_into("<QQQQ", h, 24, current, alternate, first_usable, last_usable)
    h[56:72] = DISK_GUID.bytes_le
    struct.pack_into("<QIII", h, 72, entries_lba, COUNT, SIZE, entries_crc)
    struct.pack_into("<I", h, 16, zlib.crc32(h[:92]) & 0xFFFFFFFF)
    return h
mbr = bytearray(512)
mbr[450] = 0xEE
struct.pack_into("<II", mbr, 454, 1, min(total - 1, 0xFFFFFFFF))
mbr[510:512] = b"\x55\xaa"
with open(path, "r+b") as f:
    f.seek(0); f.write(mbr)
    f.seek(512); f.write(make_header(1, backup_header_lba, 2))
    f.seek(2*512); f.write(entries)
    f.seek(backup_entries_lba*512); f.write(entries)
    f.seek(backup_header_lba*512); f.write(make_header(backup_header_lba, 1, backup_entries_lba))
print("Created protective MBR and primary/backup GPT with standard EFI System Partition GUID.")
PY

    if [[ ! -x "$BUILD/mkprosenjitfs" ]]; then
        gcc -std=c11 -D_POSIX_C_SOURCE=200809L -O2 -Wall -Wextra -Werror \
            -ffunction-sections -fdata-sections -fno-builtin \
            -I"$ROOT/kernel/include" -I"$ROOT/include" \
            "$ROOT/tools/mkprosenjitfs.c" "$ROOT/kernel/prosenjitfs.c" \
            "$ROOT/kernel/partition.c" -Wl,--gc-sections -o "$BUILD/mkprosenjitfs"
    fi
    "$BUILD/mkprosenjitfs" --gpt "$UEFI_DISK"

    mformat -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" -F ::
    mmd -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI
    mmd -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/BOOT
    mmd -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/PROSENJIT
    mcopy -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" "$BUILD/BOOTX64.EFI" \
        ::/EFI/BOOT/BOOTX64.EFI
    mcopy -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" "$BUILD/prosenjit.elf" \
        ::/EFI/PROSENJIT/KERNEL.ELF
    mdir -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/BOOT
    mdir -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/PROSENJIT
    mcopy -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/BOOT/BOOTX64.EFI \
        "$BUILD/uefi-bootx64-readback.efi"
    mcopy -i "$UEFI_DISK@@$UEFI_ESP_OFFSET" ::/EFI/PROSENJIT/KERNEL.ELF \
        "$BUILD/uefi-kernel-readback.elf"
    cmp -s "$BUILD/BOOTX64.EFI" "$BUILD/uefi-bootx64-readback.efi" || {
        echo "UEFI EFI application ESP readback mismatch" >&2
        exit 1
    }
    cmp -s "$BUILD/prosenjit.elf" "$BUILD/uefi-kernel-readback.elf" || {
        echo "UEFI kernel ELF ESP readback mismatch" >&2
        exit 1
    }
    python3 - "$UEFI_DISK" "$UEFI_TOTAL_SECTORS" \
        "$UEFI_PFS_LBA" "$UEFI_PFS_SECTORS" "$UEFI_ESP_LBA" "$UEFI_ESP_SECTORS" \
        "$UEFI_BACKUP_HEADER_LBA" "$UEFI_BACKUP_ENTRIES_LBA" \
        "$UEFI_FIRST_USABLE_LBA" "$UEFI_LAST_USABLE_LBA" <<'PY'
import pathlib, struct, sys, uuid, zlib
(path, total, pfs_lba, pfs_count, esp_lba, esp_count,
 backup_header_lba, backup_entries_lba, first_usable, last_usable) = sys.argv[1:]
total, pfs_lba, pfs_count, esp_lba, esp_count, backup_header_lba, \
 backup_entries_lba, first_usable, last_usable = map(int, (
    total, pfs_lba, pfs_count, esp_lba, esp_count, backup_header_lba,
    backup_entries_lba, first_usable, last_usable))
image = pathlib.Path(path).read_bytes()
if len(image) != total*512 or image[510:512] != b"\x55\xaa":
    raise SystemExit("UEFI GPT disk geometry/protective MBR signature mismatch")
mbr = image[:512]
protective = mbr[446:462]
if (protective[0] != 0 or protective[4] != 0xEE or
    struct.unpack_from("<II",protective,8) != (1,min(total-1,0xFFFFFFFF)) or
    any(mbr[462:510])):
    raise SystemExit("UEFI protective MBR is invalid")
COUNT, SIZE = 128, 128
ARRAY_BYTES = COUNT * SIZE
PFS = uuid.UUID("2A5CE317-91C8-4D77-A1CE-63F02D8B4410").bytes_le
ESP = uuid.UUID("C12A7328-F81F-11D2-BA4B-00A0C93EC93B").bytes_le
def read_header(lba):
    h=image[lba*512:(lba+1)*512]
    if h[:8] != b"EFI PART": raise SystemExit("GPT signature mismatch")
    revision, size, crc, reserved=struct.unpack_from("<IIII",h,8)
    if revision != 0x10000 or size != 92 or reserved:
        raise SystemExit("GPT header fields invalid")
    tmp=bytearray(h[:size]); struct.pack_into("<I",tmp,16,0)
    if zlib.crc32(tmp)&0xFFFFFFFF != crc: raise SystemExit("GPT header CRC invalid")
    current, alt, first, last=struct.unpack_from("<QQQQ",h,24)
    entries_lba, count, entry_size, entries_crc=struct.unpack_from("<QIII",h,72)
    if not any(h[56:72]) or count != COUNT or entry_size != SIZE:
        raise SystemExit("GPT disk GUID/entry geometry invalid")
    return current,alt,first,last,h[56:72],entries_lba,entries_crc
primary=read_header(1); backup=read_header(backup_header_lba)
if primary[:4] != (1,backup_header_lba,first_usable,last_usable) or \
   backup[:4] != (backup_header_lba,1,first_usable,last_usable) or \
   primary[4] != backup[4] or primary[5] != 2 or backup[5] != backup_entries_lba:
    raise SystemExit("GPT primary/backup header linkage invalid")
a=image[primary[5]*512:primary[5]*512+ARRAY_BYTES]
b=image[backup[5]*512:backup[5]*512+ARRAY_BYTES]
if a != b or zlib.crc32(a)&0xFFFFFFFF != primary[6] or zlib.crc32(b)&0xFFFFFFFF != backup[6]:
    raise SystemExit("GPT primary/backup array CRC or content mismatch")
parts=[]
for i in range(COUNT):
    e=a[i*SIZE:(i+1)*SIZE]
    if e[:16] == bytes(16):
        if any(e): raise SystemExit("GPT empty entry contains nonzero bytes")
        continue
    first,last=struct.unpack_from("<QQ",e,32)
    if first>last or first<first_usable or last>last_usable:
        raise SystemExit("GPT partition extent invalid")
    parts.append((e[:16],first,last,e[16:32]))
pfs=[x for x in parts if x[0]==PFS]; esp=[x for x in parts if x[0]==ESP]
if len(parts)!=2 or len(pfs)!=1 or len(esp)!=1 or \
   pfs[0][1:3]!=(pfs_lba,pfs_lba+pfs_count-1) or \
   esp[0][1:3]!=(esp_lba,esp_lba+esp_count-1) or \
   not any(pfs[0][3]) or not any(esp[0][3]) or pfs[0][3]==esp[0][3]:
    raise SystemExit("GPT ProsenjitFS/EFI System identity or geometry invalid")
print("UEFI GPT protective MBR, primary/backup headers, CRCs, ESP GUID and ProsenjitFS layout passed.")
PY
    echo "Built UEFI test disk with BootX64.EFI and KERNEL.ELF: $UEFI_DISK"
fi

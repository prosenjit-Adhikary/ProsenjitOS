BUILD_DIR := build
CC := gcc
LD := ld
AS := nasm

CFLAGS := -m64 -march=x86-64 -mtune=generic -mno-bmi2 -ffreestanding -fno-pie -fno-stack-protector -mno-red-zone -mno-sse -mno-mmx -Wall -Wextra -Werror -O2
LDFLAGS := -nostdlib -z max-page-size=0x1000

.PHONY: all iso clean run desktop-unit-test paint-unit-test desktop-abi-test desktop-tests security-service-test pmm-concurrency-test paging-lock-contract-test framebuffer-unit-test driver-registry-concurrency-test usb-descriptor-test usb-msc-test netdev-concurrency-test input-unit-test rootfs-lifecycle-test init-manifest-kernel-test init-manifest-tool-test rootfs-host-tests security-admission-reputation-test process-management-contract-test process-spawn-abi-contract-test application-publisher-trust-test ahci-unit-test

all: iso

iso:
	chmod +x scripts/build.sh
	./scripts/build.sh

clean:
	rm -rf $(BUILD_DIR)

run: iso
	qemu-system-x86_64 -cdrom $(BUILD_DIR)/prosenjitOS.iso

# Host-side unit tests for the userspace DML registry; does not boot the OS.
desktop-unit-test:
	bash scripts/test_desktop_manager.sh

# Host-side tests for the versioned shared desktop message contract.
desktop-abi-test:
	bash scripts/test_desktop_abi.sh

# Run all isolated desktop contract suites; neither target boots the OS.
desktop-tests: desktop-unit-test desktop-abi-test

# Host-side tests for the isolated Security Control Center dispatcher.
security-service-test:
	bash scripts/test_security_control_center_service.sh

# Host-side raster drawing, frontend-controller, and BMP regression tests.
paint-unit-test:
	bash scripts/test_paint_core.sh

# Host-side concurrent stress test for the physical page allocator.
pmm-concurrency-test:
	bash scripts/test_pmm_concurrency.sh

# Source-level contract check for shared kernel page-table serialization.
paging-lock-contract-test:
	bash scripts/test_paging_lock_contracts.sh

# Host-side framebuffer format conversion and bounds regression tests.
framebuffer-unit-test:
	bash scripts/test_framebuffer.sh

# Host pthread stress for SMP driver registry references and permission grants.
driver-registry-concurrency-test:
	bash scripts/test_driver_registry_concurrency.sh

# Host-side regression test for USB MSC/HID configuration descriptor parsing.
usb-descriptor-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -Ikernel/include \
		kernel/usb_desc.c tests/usb_desc_test.c -o $(BUILD_DIR)/usb_desc_test
	$(BUILD_DIR)/usb_desc_test

# Host-side USB Mass Storage Bulk-Only Transport recovery regression.
usb-msc-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -Ikernel/include -Iinclude \
		kernel/usb_msc.c kernel/block.c tests/usb_msc_test.c -o $(BUILD_DIR)/usb_msc_test
	$(BUILD_DIR)/usb_msc_test

# Host pthread stress for the SMP-safe network-device registry and callbacks.
netdev-concurrency-test:
	bash scripts/test_netdev_concurrency.sh

# Host-side Set-1 input queue and USB HID boot-report decoder regression tests.
input-unit-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -DPROSENJIT_HOST_TEST -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g -Ikernel/include -Iinclude kernel/input.c kernel/usb_hid.c tests/input_test.c -o $(BUILD_DIR)/input_test
	$(BUILD_DIR)/input_test

# Host pthread stress for global native-root publication, snapshots and drain/unmount.
rootfs-lifecycle-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -DPROS_ROOTFS_HOST_TEST -std=c11 -Wall -Wextra -Werror -pedantic -O2 -g -pthread -Ikernel/include kernel/rootfs.c tests/rootfs_lifecycle_test.c -o $(BUILD_DIR)/rootfs_lifecycle_test
	$(BUILD_DIR)/rootfs_lifecycle_test

# Kernel-side manifest parser and immutable trust-store tests use only public test vectors.
init-manifest-kernel-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -ffunction-sections -fdata-sections -Ikernel/include kernel/init_manifest.c kernel/init_trust_store.c kernel/security_file.c kernel/security_signature.c kernel/sha512.c kernel/ed25519_field.c kernel/ed25519_point.c kernel/ed25519_scalar.c tests/init_manifest_test.c -Wl,--gc-sections -o $(BUILD_DIR)/init_manifest_test
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -Ikernel/include kernel/init_trust_store.c tests/init_trust_store_test.c -o $(BUILD_DIR)/init_trust_store_test
	$(BUILD_DIR)/init_trust_store_test
	$(BUILD_DIR)/init_manifest_test

# Offline Ed25519 manifest signer tests use ephemeral test keys only; no owner key is needed.
init-manifest-tool-test:
	python3 tests/test_create_init_manifest.py

security-admission-reputation-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -Ikernel/include kernel/security_admission.c kernel/security_file.c tests/security_admission_reputation_test.c -o $(BUILD_DIR)/security_admission_reputation_test
	$(BUILD_DIR)/security_admission_reputation_test

# Source-level regression for native process spawn/wait/terminate/exit contracts.
process-management-contract-test:
	python3 -m py_compile scripts/test_process_spawn_cleanup_contract.py
	python3 scripts/test_process_spawn_cleanup_contract.py

# Host-executable boundary model plus source contract for hostile SPAWN requests.
process-spawn-abi-contract-test:
	python3 -m py_compile scripts/test_process_spawn_abi_contract.py
	python3 scripts/test_process_spawn_abi_contract.py

# Verify the application trust store contains only the owner-supplied publisher key.
application-publisher-trust-test:
	python3 -m py_compile tests/test_application_publisher_trust.py
	python3 tests/test_application_publisher_trust.py

# Focused native-root host regressions; the full build script also runs these suites.
rootfs-host-tests: rootfs-lifecycle-test init-manifest-kernel-test init-manifest-tool-test security-admission-reputation-test process-management-contract-test process-spawn-abi-contract-test application-publisher-trust-test
	bash scripts/test_rootfs_architecture_contract.sh
 
# Host-side AHCI HBA register and PCI identity validation.
ahci-unit-test:
	mkdir -p $(BUILD_DIR)
	$(CC) -std=c11 -Wall -Wextra -Werror -pedantic -ffunction-sections -fdata-sections -Ikernel/include kernel/ahci.c tests/ahci_probe_test.c -Wl,--gc-sections -o $(BUILD_DIR)/ahci_probe_test
	$(BUILD_DIR)/ahci_probe_test

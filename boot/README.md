# Boot subsystem

This directory contains the early boot path. The implemented boot target remains x86-64 BIOS: the native Stage-1/Stage-2 loader enters the existing 32-bit bootstrap, which establishes long mode before transferring control to the kernel.

The current UEFI work is deliberately staged. PR #1011 defines and validates a bounded, copied UEFI device-path locator in Boot Protocol v1. That locator is only a firmware-provided device hint; it is not a UEFI loader, a block-device identity, a partition selection, or proof that a root filesystem is mounted.

A complete UEFI path still requires a PE/COFF EFI application, safe firmware memory-map acquisition and `ExitBootServices()` retry handling, copied/normalized boot data, a dedicated 64-bit kernel entry, controller and GPT discovery, and QEMU/OVMF acceptance. Firmware protocol pointers must not survive `ExitBootServices()`.

The existing BIOS boot path must remain intact while UEFI is added as a separate entry path. The BIOS bootstrap's 32-bit entry contract must not be reused as an EFI application entry point.

## BIOS boot flow

1. Start in 16-bit real mode.
2. Load the kernel from disk.
3. Install descriptor tables and paging structures.
4. Enter 64-bit long mode.
5. Transfer control to the kernel entry point.

## UEFI boot flow — not yet implemented

1. Firmware loads a PE/COFF EFI application.
2. The loader validates loaded kernel segments and obtains a stable memory-map snapshot.
3. The loader copies all required firmware data, including the device-path hint, into a bounded Boot Protocol v1 handoff.
4. The loader retries `ExitBootServices()` when the memory-map key becomes stale.
5. A dedicated 64-bit entry consumes only copied handoff data and never dereferences boot-services pointers.
6. Kernel-side PCI/controller and GPT discovery resolve the actual native root block device.

Items in this UEFI flow are acceptance requirements, not claims of existing implementation.

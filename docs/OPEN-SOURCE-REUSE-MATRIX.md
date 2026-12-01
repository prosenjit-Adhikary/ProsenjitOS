# Open-source Reuse Matrix

**Audit date:** 2026-12-01  
**Repository baseline:** `main` at `495291ecf1f2eda34d507e1c8ed09af641e9bb86`  
**Scope:** lwIP, TinyUSB, and EDK II only. This is a source-inventory and reuse decision document, not an integration claim.

## Non-negotiable architecture constraints

- ProsenjitOS remains the only operating-system and kernel authority.
- Preserve the existing native Process/Thread, IPC/Object, capability/security, Driver Manager, device registry, scheduler, VMM, and kernel/object lifetime implementations. Do not replace these with another OS kernel or runtime.
- Reuse only functionality proven to be missing after checking current source, headers, callers, tests, and open PRs.
- Do not duplicate or replace the existing ProsenjitFS, FAT32/exFAT provider, xHCI controller/DMA/ring, USB Mass Storage BOT/SCSI, or native driver framework.
- Third-party code stays behind existing ProsenjitOS-owned interfaces. No upstream scheduler, RTOS, kernel, device controller, or firmware core is imported.
- Pin exact upstream commits and record per-file SPDX/license provenance, notices, local patches, configuration, and update procedure before source is added.
- Every integration is a separate feature branch/PR and must pass exact-head build, security, regression, and applicable runtime tests before merge.

## Repository inventory (main baseline)

The recursive Git tree contains 240 entries. Relevant existing implementation files include:

| Area | Existing ProsenjitOS files | Source-level finding |
|---|---|---|
| Network protocol/socket foundation | `kernel/network.c`, `kernel/include/network.h` | Custom bounded Ethernet/ARP/IPv4 parsing, IPv4 route/ARP caches, ICMP/TCP parsing/checksums and a limited TCP socket/state/retransmission model exist. The public header exposes IPv4-oriented fields and no IPv6 or UDP API. |
| Network device boundary | `kernel/include/network.h`, driver-class interfaces | A native driver boundary exists; the exact NIC transmit/receive adapter and its ownership/interrupt contract must be audited before wiring any protocol stack. |
| USB host controller | `kernel/usb_xhci.c`, `kernel/usb_xhci_ring.c`, `kernel/usb_dma.c`, matching headers | Native xHCI register, ring, event, recovery and DMA code exists. This is not a TinyUSB replacement target. |
| USB descriptors and storage | `kernel/usb_desc.c`, `kernel/usb_msc.c`, `kernel/include/usb_desc.h`, `kernel/include/usb_msc.h` | Descriptor validation/MSC interface selection and a BOT/SCSI MSC transport exist. Do not import a second MSC implementation or a second host controller. |
| USB lifecycle | `docs/USB-HOTPLUG-RUNTIME-GATES.md` | Boot-time enumeration exists, but long-lived port-event worker, disconnect event consumption, safe detach and DMA lifetime gates remain explicitly incomplete. |
| Boot protocol | `kernel/boot_protocol.c`, `include/abi/boot.h`, `tests/boot_protocol_test.c`, `tests/boot_v1_pmm_test.c` | A ProsenjitOS-owned normalized boot handoff/parser and host-side tests exist. Keep this ABI authoritative. |
| UEFI loader | `boot/`, `docs/BOOT.md`, `docs/BOOT-ARCHITECTURE.md`, `docs/REGRESSION-MATRIX.md` | The current boot sources are BIOS/Multiboot2. UEFI loader entry, EFI system/boot-services use, UEFI memory-map acquisition and ExitBootServices implementation are absent; docs explicitly mark UEFI as future work. |

### Existing verification caveats

- `pros_net_selftest()` is called during kernel boot. The repository's debug history contains a reported network self-test failure caused by a test-buffer capacity assertion mismatch; do not assume the networking foundation is currently green. Re-run the exact current-head workflow and inspect the latest log before any network integration.
- USB source-level functionality is not equivalent to physical-device support. The documented hotplug/disconnect/DMA teardown gates remain separate acceptance requirements.
- No UEFI firmware/QEMU runtime test can pass until an actual UEFI application/loader exists.
- The matrix itself does not claim any new build, QEMU, hardware, or runtime result.

## Reuse matrix

| Upstream | Relevant missing functionality | Existing overlap to exclude | Reuse decision | License / provenance gate |
|---|---|---|---|---|
| [lwIP](https://github.com/lwip-tcpip/lwip) | IPv6, UDP, DHCP/DHCPv6, DNS, IPv6 neighbour discovery/autoconfiguration, multicast and mature protocol edge-case handling are not exposed by the current native network API. TCP/IP completeness is a likely major gap. | Existing Ethernet framing, ARP, IPv4 parsing, IPv4 route/ARP cache, ICMP/TCP checksum/parser and TCP socket foundation. Do not compile a second IPv4/ARP/TCP implementation alongside these by default. | **Conditional — highest priority research candidate, not yet approved for vendoring.** First map lwIP's dependency graph and test a configuration that supplies only absent protocols (initially IPv6 and/or UDP/DHCP/DNS as technically separable) through a ProsenjitOS-owned netif/driver adapter. Keep native device discovery, driver manager, process/IPC and network permission policy. If lwIP's core cannot be split without duplicating existing IPv4/ARP/TCP behavior, stop and submit a design/PR for an explicit whole-stack migration decision rather than silently replacing native code. | Upstream identifies BSD 3-Clause licensing. Pin an exact upstream commit; verify the root license and every selected source/header file, retain notices, audit optional contrib/port files separately. No TLS/mbedTLS or other optional dependency is implied by this decision. |
| [TinyUSB](https://github.com/hathach/tinyusb) | USB host HID (keyboard/mouse/gamepad), CDC-ACM/serial and hub/class handling are useful gaps beyond the existing MSC path. Device-side USB classes (CDC/HID/MSC/audio/network etc.) may be useful for a future USB gadget/device-role feature, which is not established in the current xHCI host scope. | Native xHCI controller, DMA allocator, transfer/event rings, descriptor validation and MSC BOT/SCSI already exist. Do not import TinyUSB MCU HCD/DCD controller drivers, replace xHCI, or duplicate MSC. Do not assume TinyUSB provides an xHCI HCD implementation. | **Conditional — selective host-class candidate.** Audit current enumeration/endpoint ownership and TinyUSB host-core/HCD seams. If feasible, adapt the existing ProsenjitOS xHCI transfer layer to TinyUSB's HCD contract and enable only absent host classes (HID, CDC-ACM, hub as separately gated). Keep the ProsenjitOS controller and MSC path authoritative. Avoid importing device-role code until a real device-mode controller and requirement exist. | TinyUSB `src/` is MIT according to upstream documentation, but files under `lib/` and `hw/` may carry individual licenses. Pin exact commit and inventory every compiled file; retain MIT and all third-party notices. |
| [EDK II](https://github.com/tianocore/edk2) | UEFI application/loader build support, UEFI type/protocol/GUID definitions, firmware Boot Services interfaces, loaded-image and device-path protocols, GOP/serial/console access, memory-map acquisition and ExitBootServices handling. | Existing ProsenjitOS boot protocol ABI, memory-map validation/normalization, BIOS and GRUB handoff paths. EDK II's DXE core, UEFI firmware implementation, memory manager, scheduler, driver dispatcher and runtime services must not become ProsenjitOS kernel components. | **Approved in principle for selective UEFI-loader-only reuse; no source import yet.** Start with reviewed MdePkg UEFI definitions/protocol headers and only the minimum loader-side library/build pieces. Implement a small ProsenjitOS EFI application that translates firmware data into the existing normalized ProsenjitOS boot ABI, exits Boot Services safely, and transfers control to the existing kernel. Do not import the EDK II firmware/driver stack or make the kernel depend on UEFI Boot Services after ExitBootServices. Consider whether GNU-EFI is a smaller alternative before selecting build dependencies. | MdePkg files commonly declare BSD-2-Clause-Patent, but EDK II contains multiple component/file-level licenses. Review each copied file's SPDX header and package license; retain notices and patent text. Do not apply one blanket license assumption to the entire repository. |

## Integration boundaries and acceptance gates

### lwIP adapter gates

1. Inspect the complete `kernel/network.c` implementation, all callers, driver-class/NIC I/O callbacks, network self-test, build rules and security policy.
2. Resolve the existing network self-test failure on the exact branch head before changing protocol behavior.
3. Define a bounded, ownership-safe netif adapter: receive buffer lifetime, transmit completion, interrupt-to-task handoff, timer/tick delivery, locking/serialization, memory/pbuf allocation and teardown.
4. Keep sockets/network access behind ProsenjitOS capability and permission enforcement; do not expose lwIP's BSD socket API as an unchecked kernel-global interface.
5. Add protocol-specific tests (IPv6 parsing/ND, UDP, DHCP, DNS, malformed packets, checksum/bounds, resource exhaustion, teardown) plus existing IPv4/ARP/TCP regression tests.
6. If a clean non-duplicating configuration cannot be proven, defer integration rather than introducing two competing protocol authorities.

### TinyUSB adapter gates

1. Audit full host enumeration, xHCI endpoint/transfer ownership, descriptor parser, MSC path and hotplug lifetime.
2. Identify exact TinyUSB HCD/OSAL contracts and verify that a ProsenjitOS adapter can use the current xHCI engine without importing another controller driver.
3. Enable only one missing class at a time (HID first, then CDC-ACM, then hubs), each in a separate testable increment.
4. Keep interrupt/DMA callbacks bounded; defer class work to a safe task context; preserve device/endpoint reference pins and safe disconnect cancellation.
5. Add descriptor fuzz/bounds tests, enumeration tests, transfer timeout/error tests, detach/reconnect and DMA-after-disconnect tests. Keep MSC regression tests unchanged and passing.
6. Do not claim physical keyboard, serial, hub or gadget support from source compilation alone.

### EDK II / UEFI loader gates

1. Re-read `docs/BOOT-ARCHITECTURE.md`, `include/abi/boot.h`, `kernel/boot_protocol.c`, and both boot protocol host tests before implementation.
2. Audit EDK II MdePkg headers and build tools file-by-file; compare against existing ABI definitions and avoid duplicate public structures or conflicting packing/layout.
3. Build an EFI application for x86-64 that gathers GOP/console, loaded-image, ACPI configuration-table and memory-map data, normalizes it into the existing boot ABI, then calls ExitBootServices with correct map-key retry semantics.
4. After ExitBootServices, never call Boot Services. Keep runtime-services use out of scope until explicitly designed and threat-reviewed.
5. Add host tests for descriptor stride/version, malformed/overlapping ranges, physical-address bounds, map-key retry state machine, and handoff normalization; then run OVMF/QEMU boot tests and secure-boot/signature tests as separate later gates.
6. Preserve BIOS and GRUB boot paths and verify all three handoff paths converge on the same kernel contract.

## Recommended order

1. **EDK II MdePkg/UEFI-loader source audit** — the repository currently has no UEFI loader implementation, so there is a clean missing-functionality boundary and a well-defined existing boot ABI.
2. **lwIP dependency/configuration feasibility audit** — likely highest networking benefit, but current custom IPv4/ARP/TCP overlap and the recorded network self-test failure must be resolved first.
3. **TinyUSB host-class/HCD feasibility audit** — useful for HID/CDC/hubs, but only after confirming the existing xHCI/HCD and disconnect lifetime boundaries.

This order is an audit order, not a declaration that the UEFI implementation should block independent network/USB bug fixes.

## Status

- [x] Repository tree and current `main` baseline identified.
- [x] Relevant network, USB, boot, driver, architecture and contributor-guideline files inventoried.
- [x] Existing overlap and no-replacement constraints recorded.
- [x] Upstream project documentation and top-level license claims reviewed at a high level.
- [ ] Exact upstream commits pinned and per-file SPDX inventory completed.
- [ ] lwIP configuration/dependency graph tested against current native networking code.
- [ ] TinyUSB HCD adapter feasibility proven against current xHCI implementation.
- [ ] EDK II selected MdePkg headers/build components reviewed and UEFI loader build strategy selected.
- [ ] Integration PRs created and exact-head tests passed.

**Current classification:** source inventory + architecture/license screening complete at a preliminary level; implementation reuse approval remains conditional as stated per project. No third-party code has been added by this matrix.

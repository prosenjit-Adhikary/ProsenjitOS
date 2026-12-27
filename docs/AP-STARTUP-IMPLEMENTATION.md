# AP startup protocol and SIPI trampoline

Status: **xAPIC INIT/SIPI and AP C-entry are wired for validated firmware topology; APs stop at READY and remain offline/unscheduled**.

## Firmware and low-memory contract

- ACPI MADT CPU entries are converted to the bounded current CPU topology. This implementation accepts xAPIC IDs only; x2APIC is rejected by the existing topology policy.
- The page selector returns one 4-KiB SIPI page below 1 MiB only when the complete page is proven available by the supplied Boot v1 or Multiboot2 memory map and it does not overlap kernel, boot metadata, EBDA, or conventional-memory reservations.
- The flat real-mode trampoline is constrained to the first 0xC00 bytes of the selected page. The versioned startup mailbox occupies the page at offset 0xC00.
- The 32-bit-to-64-bit transition stub is linked into RX kernel text and is the only target used after the trampoline enables paging; the low SIPI page remains data-only/NX.

## Mailbox and protocol state

The mailbox validates its version/size, physical and virtual placement, target logical/APIC identity, CR3, C-entry address, checksum and reserved fields. State publication uses explicit atomic transitions:

`EMPTY -> PREPARED -> ENTERED -> READY`

Any failed pre-READY phase transitions to `FAILED`. READY means the AP has completed the trampoline/C-entry handoff; it is not equivalent to the CPU being published online, made schedulable, or admitted to the global run queues.

The callback-driven protocol helper validates the complete mailbox/topology/descriptor contract before invoking the supplied hardware callbacks. INIT/SIPI delays and retry behavior are bounded. The hardware wait callback uses the PC-compatible 1.193182-MHz PIT channel-2 one-shot independently of the channel-0 heartbeat and with IF=0; it restores speaker-control state on success/timeout and refuses to run while the speaker data gate is active. The protocol helper itself does not perform MMIO or privileged instructions.

## AP private architecture resources

Before AP startup, the BSP now reserves one private 4-KiB IDT image and separate bootstrap, NMI, double-fault and page-fault stacks for every validated xAPIC candidate. A host-tested preparation routine validates low-memory identity bounds, alignment, non-overlap, topology/runtime identity and the AP DISCOVERED/offline state before constructing that CPU's private GDT/TSS. The finished architecture and CPU-local records are validated before the IDT image is copied. ISO and native BIOS QEMU boot with two virtual CPUs and require this preparation milestone.

The BSP copies the bounded trampoline into one firmware-validated low-memory page, release-publishes a generation-tagged mailbox, and sends physical-destination unicast INIT/SIPI using bounded ICR transactions. The AP rechecks the mailbox, observed xAPIC identity, CR3 and its private descriptors; then it loads its GDT/TSS/IDT, initializes and verifies kernel GS_BASE, and masks all local-APIC delivery sources. Only after these checks does it publish runtime READY and the mailbox READY edge. It then executes CLI/HLT permanently. It does not set `ipi_ready`, set `online`, run the scheduler or change the process/thread registry.

## Deliberately not wired into normal boot

- AP startup is attempted only when ACPI/Boot-v1 topology, a usable low SIPI page, BSP LAPIC admission, and every AP private resource validate. Any failed preflight keeps the BSP boot path operational; a failed/ambiguous post-INIT attempt is not retried using the shared mailbox page.
- AP runtime state may reach READY, but `online=1` and `ipi_ready=1` remain false. AP fixed-IPI handlers, local APIC software delivery, timers and scheduler activation are not enabled.
- No cross-CPU thread/process lifetime reference, active-address-space tracking, remote TLB shootdown/acknowledgement or deferred page reclamation is provided by this protocol slice.

The next integration must add the verified fixed-IPI handler/EOI readiness handshake, per-CPU timer setup, AP-owned current-thread and process execution references, deferred stack release, address-space active-CPU tracking and remote TLB shootdown/late-ACK reclamation. Only after those independent lifetime and coherence gates pass may BSP admission publish AP online and the scheduler begin placing work on APs.


## Multi-vCPU fixture and startup timing policy

The checked-in SeaBIOS fixtures deliberately fail closed on ACPI table provenance: the GRUB fixture's RSDT is in a generic reserved E820 range, and native stage-2 supplies no RSDP. Their two-vCPU boot tests therefore accept the explicit no-AP-candidate skip outcome rather than fabricating topology or weakening firmware memory admission. The UEFI/OVMF two-vCPU fixture supplies a validated MADT AP candidate and exercises the real INIT/SIPI path. Startup delays use PIT channel 2 at the PC-compatible 1.193182-MHz input frequency; rounded-up divisor conversion is host-tested, and the hardware callback requires IF=0, bounded PIT OUT2 polling and an inactive speaker data gate. No virtual CPU-specific TSC frequency property is required.

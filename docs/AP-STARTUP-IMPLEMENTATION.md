# AP startup protocol and SIPI trampoline

Status: **AP private resources are pre-prepared and validated during normal boot; normal boot still does not start APs**.

## Firmware and low-memory contract

- ACPI MADT CPU entries are converted to the bounded current CPU topology. This implementation accepts xAPIC IDs only; x2APIC is rejected by the existing topology policy.
- The page selector returns one 4-KiB SIPI page below 1 MiB only when the complete page is proven available by the supplied Boot v1 or Multiboot2 memory map and it does not overlap kernel, boot metadata, EBDA, or conventional-memory reservations.
- The flat real-mode trampoline is constrained to the first 0xC00 bytes of the selected page. The versioned startup mailbox occupies the page at offset 0xC00.
- The 32-bit-to-64-bit transition stub is assembled separately as a kernel text artifact. It is not yet linked into a live AP C-entry path in this increment.

## Mailbox and protocol state

The mailbox validates its version/size, physical and virtual placement, target logical/APIC identity, CR3, C-entry address, checksum and reserved fields. State publication uses explicit atomic transitions:

`EMPTY -> PREPARED -> ENTERED -> READY`

Any failed pre-READY phase transitions to `FAILED`. READY means the AP has completed the trampoline/C-entry handoff; it is not equivalent to the CPU being published online, made schedulable, or admitted to the global run queues.

The callback-driven protocol helper validates the complete mailbox/topology/descriptor contract before invoking the supplied hardware callbacks. INIT/SIPI delays and retry behavior are bounded. The callback implementation is responsible for bounded ICR delivery-status polling; the helper itself does not perform MMIO or privileged instructions.

## AP private architecture resources

Before AP startup, the BSP now reserves one private 4-KiB IDT image and separate bootstrap, NMI, double-fault and page-fault stacks for every validated xAPIC candidate. A host-tested preparation routine validates low-memory identity bounds, alignment, non-overlap, topology/runtime identity and the AP DISCOVERED/offline state before constructing that CPU's private GDT/TSS. The finished architecture and CPU-local records are validated before the IDT image is copied. ISO and native BIOS QEMU boot with two virtual CPUs and require this preparation milestone.

This step performs memory preparation only. It does not execute LGDT/LTR/LIDT, load AP GS_BASE, configure AP local-controller delivery, send INIT/SIPI, change CPU runtime state, set `ipi_ready`, or publish AP online. APs remain parked in firmware startup state and are not schedulable.

## Deliberately not wired into normal boot

- No current kernel boot path calls `pros_ap_startup_start_validated()`.
- No production path sends INIT or SIPI in this increment.
- The trampoline binary is assembled, size-checked, embedded inertly in the kernel image, and not copied to low memory by the normal boot path.
- No AP reaches `online=1`; no AP timer, fixed IPI dispatcher, or AP scheduler is enabled.
- No cross-CPU thread/process lifetime reference, active-address-space tracking, remote TLB shootdown/acknowledgement or deferred page reclamation is provided by this protocol slice.

The next hardware integration must bind the APIC MMIO/ICR callbacks to the validated per-CPU candidate resolver, execute the long-mode trampoline into an AP C-entry, install and verify each AP's already-prepared GDT/TSS/IDT and GS state, configure local APIC interrupt delivery, and then test real INIT/SIPI entry in a multi-vCPU QEMU fixture while explicitly asserting every AP remains offline and unscheduled. Only after independent lifetime and TLB-coherence prerequisites may AP online publication and scheduler admission be enabled.

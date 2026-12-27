# AP startup protocol and SIPI trampoline

Status: **xAPIC INIT/SIPI, verified AP C-entry, periodic local timer/EOI and staged READY-to-ONLINE admission are wired for validated firmware topology. READY APs remain offline and unschedulable until the BSP's later all-AP admission pass.**

## Firmware and low-memory contract

- ACPI MADT CPU entries are converted to the bounded current CPU topology. This implementation accepts xAPIC IDs only; x2APIC is rejected by the existing topology policy.
- The page selector returns one 4-KiB SIPI page below 1 MiB only when the complete page is proven available by the supplied Boot v1 or Multiboot2 memory map and it does not overlap kernel, boot metadata, EBDA, or conventional-memory reservations. The paged kernel does not dereference BIOS Data Area addresses `0x40E`/`0x413`; it scans only below a conservative 512-KiB ceiling (below the minimum EBDA floor) and lets the validated firmware map/reservations decide page usability.
- The flat real-mode trampoline is constrained to the first 0xC00 bytes of the selected page. The versioned startup mailbox occupies the page at offset 0xC00.
- The 32-bit-to-64-bit transition stub is linked into RX kernel text and is the only target used after the trampoline enables paging; the low SIPI page remains data-only/NX. The PMM reserves the first MiB, so after page-table hardening the selected E820-usable SIPI page is explicitly mapped as one supervisor RW+NX identity page for the shared trampoline/mailbox handoff. It remains excluded from the PMM for the boot lifetime; the kernel does not unmap it while an AP may retain a cached translation.

## Mailbox and protocol state

The mailbox validates its version/size, physical and virtual placement, target logical/APIC identity, CR3, C-entry address, checksum and reserved fields. State publication uses explicit atomic transitions:

`EMPTY -> PREPARED -> ENTERED -> READY`

Any failed pre-READY phase transitions to `FAILED`. READY means the AP has completed the trampoline/C-entry handoff; it is not equivalent to the CPU being published online, made schedulable, or admitted to the global run queues.

The callback-driven protocol helper validates the complete mailbox/topology/descriptor contract before invoking the supplied hardware callbacks. INIT/SIPI delays and retry behavior are bounded. The hardware wait callback uses the PC-compatible 1.193182-MHz PIT channel-2 one-shot independently of the channel-0 heartbeat. The BSP enters the callback with IF=0; while waiting for OUT2, the callback temporarily enables interrupts and uses `sti; hlt; cli` so PIT IRQ0 wakes the coordinator instead of leaving it in a tight poll that starves the AP vCPU under emulation. It always returns with IF=0, restores speaker-control state on success/timeout, and refuses to disturb an active speaker data gate. The protocol helper itself does not perform MMIO or privileged instructions.

## AP private architecture resources

Before AP startup, the BSP now reserves one private 4-KiB IDT image and separate bootstrap, NMI, double-fault and page-fault stacks for every validated xAPIC candidate. A host-tested preparation routine validates low-memory identity bounds, alignment, non-overlap, topology/runtime identity and the AP DISCOVERED/offline state before constructing that CPU's private GDT/TSS. The finished architecture and CPU-local records are validated before the IDT image is copied. ISO and native BIOS QEMU boot with two virtual CPUs and require this preparation milestone.

The BSP copies the bounded trampoline into one firmware-validated low-memory page, release-publishes a generation-tagged mailbox, and sends physical-destination unicast INIT/SIPI using bounded ICR transactions. The AP rechecks the mailbox, observed xAPIC identity, CR3 and its private descriptors; then it loads its GDT/TSS/IDT and initializes and verifies kernel GS_BASE. It initializes its local APIC, verifies a one-shot timer/EOI delivery, starts the periodic local timer, and release-publishes `ipi_ready`. While still in C-entry and `online=0`, it verifies one real periodic timer interrupt with a matching EOI. It then switches to its private bootstrap stack, checks that the C-entry timer proof and interrupt-ready state remain valid, publishes runtime READY followed by mailbox READY, and parks using an interruptible `sti; hlt; cli` wait. It does not wait for another periodic tick before READY. After the BSP later publishes ONLINE, the admission pass requires a new local timer interrupt/EOI on the final bootstrap/idle stack before accepting scheduler admission. This separates AP initialization from ONLINE and avoids racing a second pre-READY timer wait against the BSP's bounded READY deadline.

## READY-to-ONLINE admission and remaining SMP gates

- AP startup is attempted only when validated ACPI/Boot-v1 topology, a trusted memory map, a usable low SIPI page, BSP LAPIC admission, and every AP private resource validate. A failed preflight leaves the BSP boot path operational; an ambiguous post-INIT attempt is not retried using the shared mailbox page.
- READY is distinct from ONLINE. A READY AP has verified its private descriptors and GS state, initialized its local APIC, passed a one-shot timer/EOI check and a periodic timer/EOI check in C-entry, and published `ipi_ready=1`. It remains `online=0` and parks on its bootstrap stack. The final bootstrap-stack periodic timer/EOI proof is performed after the BSP publishes ONLINE; the shared scheduler rejects the AP until that admission succeeds.
- The BSP admission pass runs only after the initial process and second CPL3 thread are prepared. It first preflights every AP, then advances all AP runtime records to ONLINE while every `online` bit is still clear, and only then release-publishes the CPU-local ONLINE bits. It verifies a subsequent local timer/EOI and observes a process-owned thread scheduled on each AP. This ordering prevents a later candidate-preflight or lifecycle failure from exposing an earlier AP to the scheduler.
- The scheduler gate requires the AP's ONLINE and IPI-ready state together with its validated private descriptor and stack state. Thread execution ownership, process references, deferred stack release and the remote-TLB reclamation chain remain separate invariants; the current boot fixture does not claim broad multi-CPU stress, hot-unplug, or exhaustive TLB-race validation.
- The implementation currently admits xAPIC candidates only; x2APIC remains rejected by the topology policy. The SeaBIOS fixtures fail closed when firmware topology provenance is unavailable, while the UEFI/OVMF two-vCPU fixture exercises the real AP startup and admission path.

The next SMP hardening work should focus on broader concurrent scheduling/lifetime stress, remote-TLB late-ACK and failure-path stress, and safe CPU stop/removal. These are separate from the verified boot-time READY-to-ONLINE handshake.


## Multi-vCPU fixture and startup timing policy

The checked-in SeaBIOS fixtures deliberately fail closed on ACPI table provenance: the GRUB fixture's RSDT is in a generic reserved E820 range, and native stage-2 supplies no RSDP. Their two-vCPU boot tests therefore accept the explicit no-AP-candidate skip outcome rather than fabricating topology or weakening firmware memory admission. The UEFI/OVMF two-vCPU fixture supplies a validated MADT AP candidate and exercises the real INIT/SIPI path. The AP proves one-shot and periodic timer/EOI delivery before READY; the final bootstrap-stack timer/EOI proof is performed after ONLINE publication by the BSP admission gate. The BSP READY coordinator now checks every 10 ms using an interruptible PIT channel-2 wait, with a 10-second kernel budget (1000 bounded polls). The wait yields the BSP with HLT between OUT2 checks so a slow emulated AP can finish its final-stack READY publication; it does not rely on a larger arbitrary spin count. INIT/SIPI minimum delays still use the PC-compatible 1.193182-MHz PIT input frequency; rounded-up divisor conversion is host-tested, and speaker-control state is restored on every wait path. No virtual CPU-specific TSC frequency property is required.

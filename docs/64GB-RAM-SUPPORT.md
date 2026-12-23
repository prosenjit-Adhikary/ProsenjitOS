# 64-GiB Physical RAM Support

**Implementation status (2026-12-02):** The core 64-GiB memory-management implementation is merged into main through PR #712 (PMM metadata and allocator extension) and PR #714 (RAM-only direct mapping and high-memory user-page mapping).

**Qualification status:** Synthetic firmware-map tests exercise ranges through the 64-GiB ceiling, including reserved holes, partial extents, fragmentation, exhaustion, reuse, and low-DMA bounds. QEMU boot tests also verify high-memory user-page allocation/mapping on the available runner configuration. A full boot on a machine or VM provisioned with 64 GiB of actual RAM has not yet been demonstrated, so hardware-capacity qualification remains open.

## Product requirement

ProsenjitOS must detect, manage, allocate, map, and let kernel and user processes use systems with up to at least **64 GiB of installed physical RAM**. The effective managed ceiling is the minimum of 64 GiB, the boot CPU's CPUID-reported physical-address width, and the validated firmware memory map.

A physical address below the ceiling is not automatically RAM. Reserved, disabled, unknown, MMIO, firmware-owned, and retained boot-object ranges must remain unavailable to the ordinary RAM allocator and direct map.

## Implemented architecture

### Firmware map and physical-width validation

- Use checked 64-bit interval arithmetic and the boot CPU's physical-address limit.
- Normalize usable and reserved ranges with reserved-wins behavior, independent of descriptor order.
- Reject overflowing or out-of-range descriptors rather than clipping them into allocatable memory.
- Keep holes and reserved ranges out of the PMM's managed-page bitmap and out of the ordinary RAM direct map.

### PMM capacity and metadata

- Extend PMM metadata and allocation tracking to the 64-GiB physical ceiling, subject to CPU and firmware limits.
- Preserve sparse-memory behavior: absent and reserved pages are not allocatable.
- Keep bounded bootstrap metadata allocation and transactional initialization checks.
- Preserve low-memory allocation for DMA-constrained devices; the USB DMA path remains bounded below 1 GiB.

### Kernel RAM mapping and user pages

- Map only PMM-managed RAM through the physical-equals-virtual direct-map region.
- Use NX write-back mappings for fully usable 2-MiB extents and 4-KiB leaves where partial extents require page-level exclusion.
- Keep the kernel image and VGA/device mappings separate; VGA is not classified as ordinary RAM.
- Activate high-memory allocation only after the live page-table root and required low-memory/VGA mappings have been validated.
- Require a validated direct-map translation before a high physical page is installed in a user address space.
- Retain W^X/NX and address-space ownership checks.

## Verified regression evidence

- Synthetic map reaches the 64-GiB boundary and includes reserved holes and partially usable extents.
- Allocation tests cover high pages, fragmentation, exhaustion, release/reuse, and low-DMA constraints.
- QEMU boot checks verify high-memory user-page allocation and mapping.
- Exact merged main commit for PR #712: f80753e1a0ac2dd59c897005fa1bd0f9e60231c2.
- Exact merged main commit for PR #714: 7bb921612a22a831d659875987a459d54be884aa.
- Build/boot and security-architecture workflows passed on the resulting main head.

## Remaining qualification gates

1. Boot and exercise the kernel on a 64-GiB QEMU guest or physical machine when runner/hardware resources permit.
2. Verify firmware-reported total, usable, reserved, and managed-page counts against the actual 64-GiB memory map.
3. Exercise real user allocations above 1 GiB under that 64-GiB configuration and verify release/reuse.
4. Retain regression coverage for low-memory DMA, sparse holes, reserved overlaps, and physical-width limits.

## Constraints and non-goals

- The 64-GiB ceiling is not a promise that every CPU or firmware map can expose 64 GiB as usable RAM.
- Do not infer usable memory from installed-capacity labels or a firmware total alone.
- Memory hot-plug, NUMA optimization, persistent memory, and capacities above 64 GiB are outside this initial target.
- A successful synthetic 64-GiB map test is not equivalent to a full boot on 64 GiB of physical memory.

# 64-GiB Physical RAM Support

**Status:** approved product requirement and implementation plan; not implemented yet.

## Product requirement

ProsenjitOS must be able to detect, manage, allocate, map, and let applications use systems with **up to at least 64 GiB of installed physical RAM**. The target is usable RAM, not merely a firmware-reported number. Kernel allocations, page tables, user address spaces, and ordinary application memory must be able to use pages above the current 1-GiB boundary.

The effective managed ceiling is the minimum of:
- 64 GiB (the initial product support target);
- the physical-address width supported by the boot CPU, as reported by CPUID;
- the validated firmware memory map and the ranges actually present/usable.

Do not assume that every physical address below the ceiling is RAM. Reserved, disabled, unknown, MMIO, firmware-owned, and retained boot-object ranges must remain unavailable to the PMM.

## Current verified limitation

The current implementation is **not 64-GiB capable**:
- `kernel/include/memory.h` defines `PROSENJIT_PHYS_LIMIT` as 1 GiB.
- `kernel/memory.c` sizes its page allocator bitmaps from that fixed limit and clips usable memory to it.
- The early x86-64 bootstrap page tables identity-map only physical 0..1 GiB.
- PMM page-table allocation and several kernel paths access physical pages through direct physical pointers. Increasing the PMM limit without first providing safe high-memory virtual access would cause invalid dereferences.
- The normal RAM mapping path and MMIO mapping path have different cacheability requirements. Device-style uncached MMIO mappings must never be used as a substitute for ordinary write-back RAM mappings.

These are explicit implementation gaps, not claims that 64-GiB support already exists.

## Required architecture

### 1. Firmware map and physical-width validation
- Preserve and validate the complete firmware physical memory map using checked 64-bit interval arithmetic.
- Detect MAXPHYADDR from the boot CPU and reject addresses that exceed the supported physical width.
- Normalize all descriptors before publishing allocator state. Only fully covered usable pages with no reserved/disabled/unknown overlap may become allocatable; reserved-wins behavior must be independent of descriptor order.
- Validate all boot objects and ownership reservations before admitting pages. A malformed map must fail without partially mutating allocator state.
- Keep the early boot parser safe: do not dereference an out-of-window handoff pointer before mapping or copying the complete object into an accessible region.

### 2. High-memory virtual access
- Design and reserve a dedicated kernel virtual direct-map/window region after auditing all existing PML4 ownership (heap, stacks, MMIO, firmware mappings, self-test ranges, and future module VA).
- Map ordinary RAM with the architecture's normal write-back cache policy and NX permissions as appropriate. Keep MMIO mappings separate with their device cache policy.
- Ensure page-table pages and allocator metadata above 1 GiB are accessed only through validated kernel virtual mappings; remove assumptions that a physical address is always a directly dereferenceable C pointer.
- Add checked map/unmap operations, ownership/lifetime rules, and TLB invalidation for the high-memory mapping layer.

### 3. PMM capacity and metadata
- Support sparse firmware maps up to the 64-GiB ceiling; gaps and non-usable regions must not consume allocatable-page state.
- Size allocator indexes using checked arithmetic and avoid a large unplanned static BSS expansion. Select and document a bounded bitmap/zone/extent design, including where its own metadata is stored and how that storage is reserved before allocator publication.
- Preserve page-type ownership (ordinary, user, page-table, DMA/pinned, reserved) and atomic batch-free semantics.
- Keep low-memory/DMA-constrained allocation available for devices that cannot address all RAM. High-memory pages must not be returned to a device unless its DMA mask/IOMMU mapping permits it.

### 4. Kernel and user address spaces
- Permit kernel page tables to map validated RAM pages throughout the supported physical range through the high-memory access layer.
- Permit user processes to receive ordinary pages above 1 GiB, subject to address-space ownership, capability, W^X/NX, and teardown checks.
- Ensure page-table creation, copy/zero, reclaim, swap-independent allocation, and address-space destruction work when backing pages reside above 1 GiB.
- Keep the physical-address ceiling separate from the virtual-address-space layout. 64 GiB of RAM does not require identity-mapping all physical RAM.

## Implementation order and exit gates

1. **Audit and design:** inventory every physical-address-to-pointer cast and every low-1-GiB assumption; publish the direct-map VA ownership layout and PMM metadata budget. No allocator-limit increase in this stage.
2. **Boot map safety:** validate physical width, full handoff accessibility, overflow, reserved-wins normalization, and boot-object reservations. Rejection must leave allocator state unchanged.
3. **High-memory mapping primitive:** implement normal-cache RAM mapping and safe page-table access above 1 GiB. Prove mapping rollback, alias rejection, and teardown.
4. **PMM extension:** add sparse/zone-aware management up to 64 GiB, with metadata self-reservation and low-memory allocation constraints. Keep the old 1-GiB path working during migration.
5. **Kernel consumers:** migrate page-table allocation, heap backing, firmware/ACPI RAM access, user-page allocation, and all consumers that assume physical addresses are directly dereferenceable.
6. **User-space verification:** allocate, zero, map, write/read, unmap, and reclaim pages above 1 GiB in a real user address space without weakening isolation.
7. **64-GiB regression:** run QEMU with 64 GiB where runner resources permit, plus deterministic host/synthetic memory-map tests that cover sparse ranges and boundary conditions. Verify reported total/free/managed pages and prove that pages above 1 GiB are actually allocated and used by a user process.

## Required regression matrix

- Physical-width boundaries: highest supported address, one-past-MAXPHYADDR, and a CPU reporting less than the target width.
- Firmware ranges: usable ranges below, across, and above 1 GiB; exact 64-GiB end; one byte/page beyond the configured ceiling; gaps; overlapping reserved/unknown/disabled descriptors; descriptor order permutations; zero length and 64-bit overflow.
- Boot handoff: full object below, straddling, and above the early mapped window; reject or safely map before dereference.
- PMM metadata: exact bitmap/index sizing, metadata reservation, allocation failure during initialization, no partial publication, no metadata self-allocation, and bounded BSS.
- Allocation: pages below and above 1 GiB, fragmented high memory, contiguous low-DMA allocation, exhaustion, free/reallocate, duplicate free, wrong page type, and batch rollback.
- Paging: normal write-back RAM attributes, NX/W^X, physical-width validation, alias prevention, partial-map rollback, high page-table pages, and safe unmap/TLB invalidation.
- User processes: a page above 1 GiB is mapped into CPL3, read/written, unmapped, and reclaimed; another process cannot access it.
- Device I/O: DMA masks and low-memory fallback; MMIO remains device-cacheable and is never mixed with ordinary RAM pages.
- CI/QEMU: retain all existing 1-GiB boot tests and add a 64-GiB boot/memory test when infrastructure can provision that RAM.

## Non-goals and constraints

- This target does not imply support for every CPU physical-address width, memory hot-plug, persistent memory, NUMA optimization, or more than 64 GiB in the first milestone.
- Do not simply change `PROSENJIT_PHYS_LIMIT` from 1 GiB to 64 GiB. The direct-map/accessibility and allocator-metadata prerequisites must land first.
- Do not claim support based only on firmware detection or a boot log. At least one high-memory page must be allocated, mapped, used, and reclaimed by a real kernel/user path.

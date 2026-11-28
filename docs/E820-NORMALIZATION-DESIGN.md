# Native BIOS E820 normalization design

Date: 2026-11-28  
Status: design checkpoint; E820 response hardening is implemented, but canonical normalization is not yet implemented.

## Scope

The current native BIOS stage-2 collector accepts at most 32 E820 records. The current producer requires firmware records to arrive sorted and non-overlapping, then emits them in source order. That is fail-closed for malformed ordering, but it is not a canonicalization algorithm and does not support firmware maps containing legitimate overlaps or out-of-order descriptors.

The next implementation must produce a canonical, sorted, disjoint Boot Protocol v1 memory map with reserved-wins semantics. The same ownership result must protect the BIOS bounce buffer and kernel load destination before any disk read/copy can touch them.

## Required semantics

1. Validate each accepted source descriptor before arithmetic:
   - Base and length are unsigned 64-bit values.
   - Length must be nonzero.
   - Compute exclusive end with checked 64-bit addition; reject overflow.
   - Reject malformed E820 response sizes and invalid extended attributes in the collector.
   - E820 type 1 is a usable candidate only when AddressRangeErrorLog bit 3 is clear.
   - Every other type, including unknown types, is non-usable/reserved.
2. Treat uncovered gaps as unavailable. Do not invent usable memory to fill gaps.
3. For every physical interval covered by one or more descriptors:
   - Emit type 1 only if every covering descriptor is a usable candidate.
   - If any covering descriptor is reserved/non-usable, emit reserved type 2.
4. Emit intervals in ascending base order, with no overlap.
5. Merge adjacent intervals only when their final v1 type is identical.
6. Reject all arithmetic overflow, malformed descriptors, output-capacity exhaustion, and ambiguous loader-object ownership. Never truncate the input or output map.
7. Apply the same reserved-wins decision to the kernel destination and bounce-buffer range before disk I/O. A single usable descriptor must never override an overlapping reserved descriptor.

## Bounded algorithm

Input is capped at 32 records, so there are at most 64 distinct interval boundaries (each record contributes base and exclusive end). The normalizer can avoid unbounded allocation and avoid trusting firmware order:

- Validate and retain the bounded 32-record source array.
- Repeatedly select the smallest boundary greater than the previous boundary by scanning all 64 candidate endpoints. This is a bounded O(N²) sweep and requires only a small set of 64-bit working registers/temporaries; no firmware-sized stack allocation is permitted.
- For each adjacent boundary pair, scan all 32 descriptors to determine whether the entire elementary interval is covered and whether every covering descriptor is usable. Skip uncovered gaps; classify any interval with at least one non-usable covering descriptor as reserved.
- Coalesce with the preceding output interval when contiguous and the final type matches.
- Check output capacity before every append. With 32 input records, there can be at most 63 elementary covered intervals before coalescing. Splitting one interval around the reserved Boot Protocol v1 handoff can add at most two records, so capacity planning must cover at least 65 records, subject to a checked ABI allocation-size calculation.

The implementation may choose an equivalent bounded sort-and-sweep, but it must preserve these exact semantics and limits. If the chosen assembly implementation cannot prove its endpoint/output bounds, keep rejecting non-canonical firmware input rather than weakening validation.

## Loader ownership and ordering

Normalization cannot be deferred until after the kernel has already been read into memory.

1. Collect and validate all E820 source entries.
2. Validate the complete bounded source map and establish canonical reserved-wins ownership.
3. Prove the complete BIOS bounce-buffer range is covered by canonical usable intervals.
4. Prove the complete sector-rounded kernel destination is covered by canonical usable intervals.
5. Only then read/copy kernel sectors.
6. Build the v1 handoff from the same canonical map, subtracting/reserving the handoff block and all live loader-owned objects.
7. Publish the handoff only after all capacity, arithmetic, coverage, and ownership checks pass.

The current hardened `validate_usable_range` first scans every descriptor and rejects any non-usable overlap, then advances a coverage frontier across adjacent type-1 records. It accepts complete coverage formed by multiple adjacent usable records and rejects gaps. This closes the reserved-overlap early-return defect for the current sorted/disjoint source-map contract. It does not yet accept unsorted or overlapping source records; canonical normalization must replace that source-map preflight and provide the same reserved-wins view to both load-range validation and handoff production.

## ABI and memory-capacity audit required before implementation

The first source-level ABI capacity audit found that the kernel consumer already has substantially more headroom than the current BIOS producer:

- `include/abi/boot.h` defines `PROSENJIT_BOOT_V1_MAX_SIZE` as 16 MiB and `PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES` as 4096.
- `kernel/boot_protocol.c` validates the mmap count before walking it, calculates `count * entry_size` in 64 bits, checks the result against `UINT32_MAX`, and validates the region against `total_size`. The overall block is bounded by the 16-MiB limit.
- `kernel/memory.c::physical_memory_init_from_boot_v1` independently enforces the 4096-entry cap and validates the complete borrowed map before mutating allocator state. It iterates the caller-owned map directly; this path does not allocate a second map-sized temporary array or a count-sized stack object. PMM currently manages only its existing 1-GiB bootstrap window.
- `tests/boot_protocol_test.c` allocates and accepts exactly 4096 mmap entries and rejects 4097. The PMM test now also constructs a sorted 4096-entry map, verifies the complete multi-entry reserved handoff coverage, initializes the real PMM adapter, exhausts allocations, and asserts that no reserved page is returned.
- The BIOS producer is the narrow bound: `BOOT_V1_SIZE=944` is exactly 128 bytes plus 34 24-byte entries, and `.emit_map_entry` caps output at 34. The source collector is capped at 32 records. A 65-entry canonical output requires 1688 bytes (128 + 65*24), well below the parser's 16-MiB maximum and 4096-entry cap.

Preliminary low-memory placement arithmetic also leaves room for that 65-entry block: `BOOT_V1_BUFFER=0x6000`, so a 1688-byte allocation ends at `0x6698`; the E820 collector/scratch area is based at `0x5000`, and stage-2 code is based at `0x8000`. This arithmetic is not a substitute for explicit producer bounds and runtime regression tests.

### Concrete stage-2 scratch placement audit

The current assembly constants and collector establish these exact extents:

- E820 count plus 32 complete 24-byte records: `0x5000..0x5304` (exclusive end).
- The existing terminal 33rd-record probe uses `DI=0x5400` and may write one 24-byte slot, `0x5400..0x5418`; this must remain isolated from any normalizer workspace.
- A 66-element array of 64-bit boundaries occupies 528 bytes. The terminal-probe slot at `0x5400..0x5418` is live only during collection; it must not be used until `collect_e820` has returned.
- A safer candidate is to stage all normalizer data inside the future handoff allocation, before its final contents are published. Reserve `0x6000..0x6210` (528 bytes) for boundaries and `0x6210..0x6828` (1560 bytes) for up to 65 canonical 24-byte records. The combined temporary extent is 2088 bytes.
- After successful normalization, compact the staged records from `0x6210` down to the final mmap location `0x6080`. Because destination is lower than source, copy records in ascending order. Only after compaction and all handoff checks should the final header and magic be written. On any failure, magic remains unpublished.
- The final 65-entry handoff extent is `0x6000..0x6698`; the temporary staging extent ends at `0x6828), still below stage-2 code at `0x8000). This avoids allocating the 528-byte array on the real-mode stack and avoids colliding with the collector's 33rd-record probe.

This remains a placement proposal, not permission to change the assembly yet. Before use, add assembly-time assertions for all calculated endpoints and prove no other loader object aliases `0x6000..0x6828) during normalization. Also prove the compaction direction and exact byte count with a 65-record regression. The real-mode stack starts at `SS:SP=0000:7C00`; keep normalizer scratch off-stack because BIOS/interrupt stack depth is not a reliable fixed bound.

Before raising the producer limit, implement the size/count as named constants, derive the allocation size with checked arithmetic, and add tests for exactly 65 output records, capacity exhaustion at 66, and no partial handoff publication. Extend the PMM test to cover a large sorted map (including its maximum accepted count) without changing the existing 1-GiB management policy. Audit the future GRUB Multiboot2 adapter and UEFI producer against the same documented ABI limits.

Do not increase the producer capacity in isolation. Keep one shared documented ABI maximum and checked calculations at both producer and consumer boundaries.

## Required regression matrix

- Sorted disjoint input remains byte-for-byte equivalent after canonicalization.
- Unsorted disjoint input produces sorted canonical output.
- Usable/usable overlap produces usable union.
- Usable/reserved overlap produces reserved for the overlap only.
- Reserved/reserved overlap remains reserved and does not duplicate output.
- Unknown E820 types and type-1 AddressRangeErrorLog entries win as reserved.
- Adjacent equal-type intervals coalesce; adjacent different-type intervals remain separate.
- Gaps remain absent/unavailable.
- Zero length, 64-bit end overflow, duplicate boundaries, and maximum 32-entry inputs are handled deterministically.
- Output capacity exhaustion fails without publishing a partial handoff.
- Bounce-buffer and kernel-load checks reject partial coverage, gaps, and any reserved overlap; accept complete canonical usable coverage even when multiple adjacent usable source entries combine.
- Handoff reservation splits canonical intervals correctly and is never emitted as usable.
- Invalid input leaves no partially published handoff or PMM-visible state.

## Current verified state

The implementation source checkpoint `fd95b464629d6b962d3a62cd77b3eae580989b42` contains the current E820 response validation, reserved-overlap guard, 4096-entry PMM regression, handoff-magic-last publication, and carry propagation from all four map-emission call sites.

At that exact implementation checkpoint:
- Build/Boot workflow run [46164016731](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46164016731): **PASS**. The required kernel/boot-artifact build and native BIOS QEMU boot-test passed.
- Security Architecture workflow run [46164016661](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46164016661): **PASS**.
- Conditional ISO, desktop, and other path-excluded checks were skipped, not passed.

The temporary startup handoff-publication self-test was removed before this tested head; it must not be described as part of the current implementation. The current regression coverage remains the response/attribute checks, reserved-overlap validation path, and the host-side 4096-entry PMM test.

This historical document-only checkpoint was refreshed in commit `c681c96f6b719f93fd6f9c4ec0f2c1a7019eae99`; later PR #653 commits supersede that checkpoint. PR #653 remains draft and unmerged. Canonical sorted/disjoint reserved-wins normalization and the 65-entry producer expansion are not implemented. The existing loader still rejects unsorted/overlapping source maps. Its low-memory range validator can combine adjacent usable descriptors, but it rejects any reserved overlap or uncovered gap. The next implementation must preserve the reserved-overlap guard and must not raise the producer capacity independently of the normalizer, checked handoff sizing, and 65/66-entry/no-partial-publication tests.

## Latest exact-head verification (2026-11-28)

The current PR #653 test head is `e583031da73b66be5b8eb57ff0d7146c9119e632`.

Exact-head GitHub Actions evidence:
- Build/Boot workflow run [46172831830](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46172831830): **PASS**, including kernel/boot-artifact build, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture workflow run [46172831807](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46172831807): **PASS**.

The test follow-up adds a late-failure regression: when a forced reservation crosses an uncovered firmware-map gap after earlier intervals have been staged, the function must return failure with `output_count=0` and leave the caller's output buffer byte-for-byte unchanged.

This verification does not change the integration boundary below: native BIOS stage-2 still uses its assembly source-map preflight and has not yet been connected to the C reference normalizer. Firmware input must still be sorted and non-overlapping. The 65-entry canonical BIOS producer and its runtime regression matrix remain pending. PR #653 remains open, Draft, and unmerged.

## C reference normalizer checkpoint

A bounded C reference implementation now exists in `boot/e820_normalize.c`, with its interface in `include/boot/e820_normalize.h`. The main build script compiles and runs `tests/e820_normalize_test.c`.

Implemented behavior:
- Accepts at most 32 source records and one forced-reserved interval (the loader-owned handoff).
- Validates nonzero lengths, checked 64-bit exclusive ends, and E820 extended-attribute bits.
- Sorts a fixed 66-boundary array and classifies each elementary interval.
- Emits only covered intervals; gaps remain absent.
- Uses reserved-wins classification for overlaps and forced reservations.
- Coalesces adjacent intervals of the same type.
- Caps output at 65 records; on error the reported output count remains zero.
- Regression cases cover unsorted input, adjacent usable coalescing, usable/reserved overlap, unknown types, AddressRangeErrorLog, gaps, handoff splitting, zero length, 64-bit overflow, 32-entry input, exact 65-entry output, insufficient output capacity, and excess forced-reservation input.

**Important integration boundary:** this is currently a host-tested C reference for C-based boot producers and future Multiboot2/UEFI adapters. The native BIOS stage-2 producer is still assembly and still requires sorted, non-overlapping firmware records; it does not yet call this C normalizer. Therefore native BIOS canonical normalization and its boot-time integration remain incomplete. The reference test must pass in exact-head Build/Boot CI before this checkpoint is considered validated.

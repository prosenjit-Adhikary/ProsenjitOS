# Native BIOS E820 normalization design

Date: 2026-11-28  
Status: native BIOS assembly normalizer integrated in PR #653; exact-head regression and QEMU verification are in progress.

## Scope

The native BIOS stage-2 collector accepts at most 32 E820 records. After collection and before load-range validation or disk I/O, the assembly producer now builds a bounded canonical map from unsorted and overlapping firmware records. It uses reserved-wins classification, omits gaps, coalesces adjacent equal-type intervals, and stages up to 65 output records before publishing the handoff.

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
- Collect at most 66 unique 64-bit endpoints (64 from the 32 source records plus two handoff endpoints), then perform a bounded in-place selection sort. Sweep each adjacent endpoint pair and scan all 32 descriptors. This is bounded O(N²) work and requires no firmware-sized stack allocation.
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

`validate_load_ranges` now validates the staged canonical map and `validate_usable_range` consumes that same map for both load destinations. It first rejects any reserved overlap, then advances a coverage frontier across adjacent usable intervals; gaps remain fatal. The normalizer is called after `collect_e820` and before either disk reads or protected-mode copies.

## ABI and memory-capacity audit required before implementation

The first source-level ABI capacity audit found that the kernel consumer already has substantially more headroom than the current BIOS producer:

- `include/abi/boot.h` defines `PROSENJIT_BOOT_V1_MAX_SIZE` as 16 MiB and `PROSENJIT_BOOT_V1_MAX_MMAP_ENTRIES` as 4096.
- `kernel/boot_protocol.c` validates the mmap count before walking it, calculates `count * entry_size` in 64 bits, checks the result against `UINT32_MAX`, and validates the region against `total_size`. The overall block is bounded by the 16-MiB limit.
- `kernel/memory.c::physical_memory_init_from_boot_v1` independently enforces the 4096-entry cap and validates the complete borrowed map before mutating allocator state. It iterates the caller-owned map directly; this path does not allocate a second map-sized temporary array or a count-sized stack object. PMM currently manages only its existing 1-GiB bootstrap window.
- `tests/boot_protocol_test.c` allocates and accepts exactly 4096 mmap entries and rejects 4097. The PMM test now also constructs a sorted 4096-entry map, verifies the complete multi-entry reserved handoff coverage, initializes the real PMM adapter, exhausts allocations, and asserts that no reserved page is returned.
- The BIOS producer now uses `BOOT_V1_SIZE=1688`, exactly 128 bytes plus 65 24-byte entries. The source collector remains capped at 32 records. The normalized map is staged at `0x6210..0x6828` and compacted to the final mmap area only after validation.

Preliminary low-memory placement arithmetic also leaves room for that 65-entry block: `BOOT_V1_BUFFER=0x6000`, so a 1688-byte allocation ends at `0x6698`; the E820 collector/scratch area is based at `0x5000`, and stage-2 code is based at `0x8000`. The assembly now declares the workspace and asserts that the source, probe, boundary array, normalized staging area, and stage-2 load region do not overlap. A startup assembly regression fixture exercises unsorted inputs, usable/reserved overlap, gap omission, handoff splitting, unknown types, AddressRangeErrorLog, and coalescing. A separate negative assertion verifies that a reserved descriptor above 4 GiB cannot falsely satisfy low-memory handoff coverage.

### Concrete stage-2 scratch placement audit

The current assembly constants and collector establish these exact extents:

- E820 count plus 32 complete 24-byte records: `0x5000..0x5304` (exclusive end).
- The existing terminal 33rd-record probe uses `DI=0x5400` and may write one 24-byte slot, `0x5400..0x5418`; this must remain isolated from any normalizer workspace.
- A 66-element array of 64-bit boundaries occupies 528 bytes at `0x6000..0x6210`.
- The terminal-probe slot at `0x5400..0x5418` is live only during collection. The alternate 65-record output bank is placed at `0x5420..0x5A38` (1560 bytes), after the probe and before the boundary array.
- The primary 65-record output bank is staged at `0x6210..0x6828`, inside the future handoff allocation. The two output banks allow the normalizer to write only to the inactive bank. On success, the active pointer switches to that bank; on failure, the previously active pointer, count, and records remain unchanged.
- After successful normalization, `build_boot_v1_info` compacts whichever bank is active into the final mmap location `0x6080`. The primary bank overlaps the destination, but destination is lower than source, so ascending copy is safe; the alternate bank is entirely outside the handoff allocation.
- The final 65-entry handoff extent is `0x6000..0x6698`. Both output banks, the boundary array, and the terminal probe remain below stage-2 code at `0x8000`. This avoids allocating the 528-byte boundary array on the real-mode stack.

This is now the implemented placement. Assembly-time assertions cover both output-bank endpoints, the probe separation, the boundary workspace, and the stage-2 load boundary. The real-mode stack starts at `SS:SP=0000:7C00`; keep normalizer scratch off-stack because BIOS/interrupt stack depth is not a reliable fixed bound.

The producer limit is now 65 records. The native assembly startup fixture constructs 32 input records plus the two forced handoff endpoints (66 unique boundaries), verifies all 65 normalized outputs including the final record, and checks the complete 65-entry handoff compaction. The negative high-address handoff test verifies that failed coverage leaves the handoff magic unpublished. Extend the PMM test to cover a large sorted map (including its maximum accepted count) without changing the existing 1-GiB management policy. Audit the future GRUB Multiboot2 adapter and UEFI producer against the same documented ABI limits.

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

This historical document-only checkpoint was refreshed in commit `c681c96f6b719f93fd6f9c4ec0f2c1a7019eae99`; later PR #653 commits supersede that checkpoint. PR #653 remains draft and unmerged. That historical checkpoint predates the native assembly normalizer. Current PR #653 changes supersede it: BIOS stage-2 now canonicalizes unsorted/overlapping records before load-range validation, expands the handoff to 65 entries, and publishes the magic only after map and handoff coverage checks. Exact-head Build/Boot evidence for the latest commit is tracked below.

## Latest exact-head verification (2026-11-28)

The current PR #653 test head is `e583031da73b66be5b8eb57ff0d7146c9119e632`.

Exact-head GitHub Actions evidence:
- Build/Boot workflow run [46172831830](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46172831830): **PASS**, including kernel/boot-artifact build, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture workflow run [46172831807](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46172831807): **PASS**.

The test follow-up adds a late-failure regression: when a forced reservation crosses an uncovered firmware-map gap after earlier intervals have been staged, the function must return failure with `output_count=0` and leave the caller's output buffer byte-for-byte unchanged.

This historical verification predates the assembly integration below. The BIOS producer uses its own real-mode assembly canonicalizer; the C normalizer remains a separately tested reference implementation. PR #653 remains open, Draft, and unmerged.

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

**Integration boundary:** the C normalizer remains a host-tested reference for C-based boot producers and future Multiboot2/UEFI adapters. Native BIOS stage-2 now has a separate assembly implementation of the same bounded reserved-wins algorithm; it does not call the C function. The native assembly path is exercised by startup regression fixtures and the native BIOS QEMU workflow.


## Native BIOS assembly integration (2026-11-29)

Commit `2beb569baec8116cb56e5a289dbf77cb2ba9ffa5` introduced the first native BIOS assembly canonicalizer. Commit `62736dbd90a4fc65b38d924ca302f6e2af9121ed` fixed the startup self-test's active source-map count selection. Commit `56239d33839ee57349bdae4b548b801ffa20d43c` added an assembly fixture covering unsorted descriptors, usable/reserved overlap, coalescing, gaps, unknown types, AddressRangeErrorLog, and forced handoff splitting. Commits `7dda908842c6e4137161cda1f9cb2b72b41405dd` and `ebcc93207506ce5dc4648eb3b7ff5386a3f5bbae` hardened handoff coverage so a descriptor based above 4 GiB cannot be mistaken for coverage of the low-memory handoff block, and added a negative no-magic-publication regression.

The current exact-head CI is being run against `ebcc93207506ce5dc4648eb3b7ff5386a3f5bbae`. Do not mark this checkpoint complete until Build/Boot and Security Architecture finish successfully on that exact head. The preceding commit `62736dbd90a4fc65b38d924ca302f6e2af9121ed` passed assembly/build, ISO QEMU, and native BIOS QEMU; the subsequent commits add assembly normalization fixtures and handoff coverage hardening and therefore require their own exact-head evidence.


## Latest exact-head verification (2026-11-29)

Implementation/test head `0f46b44edc160313e762a0fd277d3268abc68478` adds the maximum-size native assembly fixture: 32 source descriptors produce exactly 66 unique endpoints and 65 normalized records; the test checks the first and last records, publishes the full 1688-byte handoff, and verifies the final record after overlapping compaction. The same startup self-test also checks that a descriptor based above 4 GiB cannot falsely satisfy low-memory handoff coverage and that failure leaves the handoff magic zero.

Exact-head GitHub Actions evidence:
- Build/Boot workflow run [46177029026](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46177029026): **PASS**, including kernel/boot-artifact build, ISO QEMU boot, and native BIOS QEMU boot.
- Security Architecture workflow run [46177029037](https://github.com/prosenjit-Adhikary/ProsenjitOS/actions/runs/46177029037): **PASS**.

The PR remains open, Draft, and unmerged. The C normalizer remains a separate reference implementation for C-based producers; native BIOS normalization is performed by the bounded real-mode assembly implementation.


## Active-map failure atomicity follow-up (2026-11-29)

A source audit found that retaining `active_map_ptr` and `active_map_count` was not sufficient to preserve the active map: a subsequent normalization attempt could overwrite the same output storage before failing. The BIOS assembly normalizer now alternates between two bounded 65-entry output banks:

- Alternate bank: `0x5420..0x5A38`, after the terminal overflow-probe slot and before the boundary array.
- Primary bank: `0x6210..0x6828`, inside the future handoff allocation.
- The normalizer selects the bank that is not currently active and publishes its pointer/count only after the complete sweep succeeds.
- Startup regression now checks the active record contents (not only pointer/count) after zero-length, 64-bit overflow, and late forced-handoff-gap failures.

Both bank ranges are covered by assembly-time non-overlap assertions. Exact-head Build/Boot and Security Architecture checks are required for this follow-up before it is considered validated.

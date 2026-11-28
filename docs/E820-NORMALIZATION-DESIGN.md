# Native BIOS E820 normalization design

Date: 2026-11-28  
Status: design checkpoint; implementation not yet started.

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

The current validate_usable_range checks whether one type-1 record covers the requested range. It must be replaced or made to consume the canonical reserved-wins view; merely adding a second overlap scan after a successful single-record match is insufficient unless all arithmetic and full-coverage conditions are proven.

## ABI and memory-capacity audit required before implementation

The current stage-2 output allocation reserves room for 34 map records (32 source records plus a two-record handoff split). The kernel v1 parser and PMM adapter also enforce bounded counts and allocation sizes. Before raising the output limit, audit and update together:

- BOOT_V1_SIZE, header total-size fields, map count and map byte-length calculations.
- The kernel v1 parser's maximum record count, offset/length overflow checks, and fixed allocation-size assumptions.
- PMM candidate-map/temporary-storage bounds and any BSS or stack budget.
- Tests and fixtures that assume 34 records or 16-MiB maximum handoff size.
- Every producer/consumer of the v1 ABI, including the future GRUB Multiboot2 adapter and UEFI producer contract.

Do not increase the producer capacity in isolation. Prefer a shared documented ABI maximum and checked calculations at both producer and consumer boundaries.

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

PR #653 exact head 06f025940327e85df008721514cbe7a7f3e322b0 passed the selected Build/Boot workflow, including kernel/required boot-artifact build and native BIOS QEMU boot test, and passed Security Architecture. The QEMU native BIOS step and overall Build/Boot run both concluded success. This validates the current E820 response/attribute hardening; it does not implement or validate the normalization design above.

PR #653 remains draft and unmerged. The normalization algorithm, expanded ABI capacity audit, and its regression matrix are future work and must be implemented as a separate reviewed checkpoint.

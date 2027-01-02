# Native NVMe driver implementation

## Current slice: protocol-core validation

This change adds a freestanding, hardware-independent NVMe core module. It
currently provides:

- CAP decoding for MQES, CQR, AMS, timeout, doorbell stride, NSSRS, CSS, BPS,
  MPSMIN and MPSMAX, with rejection of unsupported page-size ranges.
- Identify Controller validation for NVM command-set support, SQ/CQ entry sizes, namespace count, optional command flags, SGL support and MDTS-derived transfer limits.\n- Namespace Identify geometry validation, including NSZE/NCAP/NUSE ordering,
  zero-based LBA format selection, and logical-block-size decoding.
- A checked PRP transfer-page planner for controller page sizes from 4 KiB to
  128 MiB, including unaligned PRP1 offsets and arithmetic-overflow rejection.
- Checked SQ/CQ doorbell offset calculation using CAP.DSTRD.

The current namespace admission slice deliberately accepts metadata-free LBA
formats only. Metadata-bearing namespaces must remain unavailable until the
driver implements metadata transfer semantics rather than silently discarding
metadata.

## Not yet implemented

This is not a hardware NVMe driver and does not claim storage I/O support.
There is PCI class 01/08/02 inventory discovery only; no full BAR extent admission,
MMIO ownership, controller reset/enable sequence, Admin queue, Identify
Controller command, Set Features, I/O queue creation, PRP-list allocation or
chaining, interrupt/poll completion path, DMA pin/unpin lifecycle, read/write/
flush command submission, timeout recovery, block-device registration, or
ProsenjitFS root selection.

The existing DMA backend currently exposes a physically contiguous identity
mapped allocation in the bootstrap 1-GiB aperture and has no IOMMU/IOVA. The
NVMe driver must not enable bus mastering or publish queue addresses until a
controller-specific DMA policy and quiesce/rollback path safely fit that
contract or the DMA subsystem is extended. No artificial transfer-size cap is
introduced by this protocol-core layer.

## Required next stages

1. Add full-length, live-revalidated PCI BAR admission and controller ownership; use the PCI inventory snapshot without re-enumerating config space unnecessarily.
2. Establish reset, ready, timeout and CAP/CC page-size invariants.
3. Allocate, pin, initialize and synchronize Admin SQ/CQ; issue Identify
   Controller and enumerate active namespaces.
4. Build PRP lists with correct list-page chaining and allocation lifetime.
5. Create I/O SQ/CQ, submit read/write/flush, validate completions and recover
   from timeout/controller failure without freeing DMA still visible to device.
6. Register stable block devices and integrate root selection without
   bypassing existing rootfs lifetime rules.
7. Validate QEMU NVMe and physical controller paths, including multi-vCPU
   stress, teardown, Security Architecture and exact-head Build/Boot.

## Tests

`make nvme-unit-test` and the full `scripts/build.sh` run the pure protocol
core regression suite. These tests do not emulate MMIO, DMA, controller
commands, or disk I/O; QEMU storage acceptance remains a required later gate.

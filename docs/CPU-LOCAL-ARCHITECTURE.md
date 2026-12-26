# CPU-Local Storage and Per-CPU Descriptor Preparation

This current-main slice ports the bounded CPU-local registry and pure x86-64 GDT/TSS descriptor builder into the dependency chain after CPU topology/lifecycle (#885).

## Canonical ownership

- `cpu_local.*` owns the cache-line-aligned per-CPU record and validated registry lookup.
- `cpu_arch.*` owns memory-resident private GDT/TSS descriptor construction and validation.
- `cpu_topology.*` and `cpu_runtime.*` remain the topology and lifecycle policy owners.
- The older SMP source branch is a reference only; this PR ports these modules onto the current-main chain rather than merging the divergent branch.

## Guarantees in this slice

- Registry initialization validates the complete topology before mutating storage.
- Each record has a self pointer, stable logical/topology index, APIC ID and processor UID.
- BSP is the only online record; AP records remain offline.
- Registry validation rejects duplicate identities, invalid online state, malformed per-CPU metadata, and inconsistent IPI/TLB diagnostic state.
- GDT/TSS preparation validates aligned, disjoint storage and distinct canonical RSP0/IST stack tops.
- TSS descriptor construction validates selector, base, limit, reserved bits, and available/busy descriptor type.
- `pros_cpu_arch_set_rsp0()` updates only the in-memory TSS and CPU-local metadata after all validation succeeds.

## Explicit non-claims

This module does not execute LGDT or LTR, write IA32_GS_BASE/IA32_KERNEL_GS_BASE/IA32_FS_BASE, execute SWAPGS, install an IDT, or integrate the per-CPU TSS with the live scheduler. It does not start APs or make scheduler, process, IPC, allocator, or address-space operations SMP-safe. The current production scheduler still uses a global current-thread pointer. Those changes require a separate, coordinated entry/exit and context-switch implementation with NMI-safe tests.

## Validation

- `tests/cpu_local_test.c` exercises topology-backed registry initialization, self-pointer and identity validation, offline AP admission, lookup failure atomicity, and per-record state isolation.
- `tests/cpu_arch_test.c` exercises descriptor construction, descriptor decode/validation, RSP0 metadata rollback, malformed/reserved fields, and storage overlap/alignment rejection.
- The build links both modules into the kernel and runs the host tests. CI selects the ProsenjitFS diagnostic and ISO QEMU boot for these changes.
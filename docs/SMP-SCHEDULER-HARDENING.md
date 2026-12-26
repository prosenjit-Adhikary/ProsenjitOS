# SMP Scheduler Hardening Boundary

Updated: 2026-12-26

## Current ownership model

The current kernel scheduler still uses one global run queue, one global current-thread pointer, and one global thread registry. The process subsystem also uses a global process list/current-process pointer and process-owned handle tables. The IRQ-safe ticket lock protects queue links and selected queue/state transitions only; it is not yet a cross-CPU ownership protocol for these global objects.

## Fail-closed scheduler admission

The BSP-only admission predicate requires:
- a non-null CPU-local record with a matching self pointer;
- a logical CPU ID below the 64-bit residency-mask limit;
- a topology index matching the logical CPU ID;
- immutable BSP identity; and
- acquire-observed online publication.

Operations that use the global scheduler/current-thread/thread registry, process list/current-process pointer, or process handle tables are rejected on AP execution. The interrupt scheduler returns the interrupted frame unchanged on a non-admitted CPU and does not dequeue or switch a thread there. The BSP continues using the existing process and scheduler path.

A host test covers null, offline, AP, malformed self pointer, inconsistent topology index, out-of-range logical ID, invalid BSP flag, and valid BSP admission. Build and changed-path policy also require the kernel, ISO QEMU, Native BIOS QEMU, and timer/IRQ validation when this boundary changes.

## What this does not implement

This fence is not AP scheduler support and must not be interpreted as SMP completion. APs remain offline. Before AP scheduler admission, the kernel still needs per-CPU run queues and current-thread state, process registry synchronization, explicit CPU execution references, process/thread/object/IPC lifetime references, migration and teardown rules, remote TLB shootdown integration, safe reclamation, and repeated multi-vCPU stress tests.

Do not remove this fence or publish APs as schedulable until those mechanisms have independent tests and exact-head integration validation.

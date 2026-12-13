#ifndef PROSENJIT_CPU_ARCH_H
#define PROSENJIT_CPU_ARCH_H

#include <stdint.h>
#include "cpu_local.h"

#define PROS_CPU_ARCH_OK 0
#define PROS_CPU_ARCH_EINVAL -1
#define PROS_CPU_ARCH_EADDRESS -2
#define PROS_CPU_ARCH_EFORMAT -3
#define PROS_CPU_ARCH_GDT_ENTRIES 7u
#define PROS_CPU_ARCH_TSS_SELECTOR 0x28u
#define PROS_CPU_ARCH_TSS_BYTES 104u

struct pros_x86_tss64 {
    uint32_t reserved0;
    uint64_t rsp0, rsp1, rsp2;
    uint64_t reserved1;
    uint64_t ist1, ist2, ist3, ist4, ist5, ist6, ist7;
    uint64_t reserved2;
    uint16_t reserved3;
    uint16_t iomap_base;
} __attribute__((packed));

struct pros_cpu_arch_state {
    uint64_t gdt[PROS_CPU_ARCH_GDT_ENTRIES];
    struct pros_x86_tss64 tss;
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct pros_x86_tss64) == PROS_CPU_ARCH_TSS_BYTES,
               "x86-64 TSS must be exactly 104 bytes");
_Static_assert(__builtin_offsetof(struct pros_x86_tss64, rsp0) == 4u,
               "TSS RSP0 offset changed");
_Static_assert(__builtin_offsetof(struct pros_x86_tss64, ist1) == 36u,
               "TSS IST1 offset changed");
_Static_assert(__builtin_offsetof(struct pros_x86_tss64, iomap_base) == 102u,
               "TSS I/O bitmap offset changed");
_Static_assert(__alignof__(struct pros_cpu_arch_state) >= 64u,
               "per-CPU architecture state must be cache-line aligned");
_Static_assert(sizeof(struct pros_cpu_arch_state) % 64u == 0u,
               "per-CPU architecture state stride must preserve cache-line alignment");

/* Prepare memory-resident private GDT/TSS state. Does not execute LGDT/LTR,
 * load GS_BASE, or publish this CPU online. */
int pros_cpu_arch_prepare(struct pros_cpu_arch_state *state,
                          struct pros_cpu_local *cpu,
                          uint64_t rsp0, uint64_t ist1,
                          uint64_t ist2, uint64_t ist3);
int pros_cpu_arch_validate(const struct pros_cpu_arch_state *state,
                           const struct pros_cpu_local *cpu);
/*
 * Resolve a CPU's state only within caller-owned, bounded storage. The array
 * must be the trusted storage backing this registry; this prevents a damaged
 * arch_state field from being dereferenced as an arbitrary kernel pointer.
 */
struct pros_cpu_arch_state *pros_cpu_arch_state_for_cpu(
    struct pros_cpu_local *cpu,
    struct pros_cpu_arch_state *state_storage,
    uint32_t state_count);
/*
 * Update a prepared CPU's RSP0 metadata; does not execute privileged code.
 * Caller must serialize this CPU's scheduler transition and disable maskable
 * interrupts. This is not an SMP synchronization primitive.
 */
int pros_cpu_arch_set_rsp0(struct pros_cpu_arch_state *state,
                           struct pros_cpu_local *cpu,
                           uint64_t rsp0);

#endif

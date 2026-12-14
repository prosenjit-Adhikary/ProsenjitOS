#include "cpu_arch.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "cpu_arch_test:%d: %s\\n", __LINE__, #x); return 1; \
} } while (0)

int main(void)
{
    struct pros_cpu_arch_state state;
    struct pros_cpu_arch_state other_state;
    struct pros_cpu_local cpu;
    uint8_t misaligned_state_storage[sizeof(struct pros_cpu_arch_state) + 64u]
        __attribute__((aligned(64)));
    uint8_t misaligned_cpu_storage[sizeof(struct pros_cpu_local) + 64u]
        __attribute__((aligned(64)));
    uint8_t overlapping_storage[sizeof(struct pros_cpu_arch_state) +
                                sizeof(struct pros_cpu_local) + 64u]
        __attribute__((aligned(64)));
    uint8_t overlap_snapshot[sizeof(overlapping_storage)];
    memset(&state, 0xA5, sizeof(state));
    memset(&cpu, 0, sizeof(cpu));
    cpu.logical_id = 0u;
    cpu.topology_index = 0u;
    cpu.is_bsp = 1u;
    cpu.self = (uint64_t)(uintptr_t)&cpu;

    /* Current boot GDT/TSS and bootstrap stacks live in low identity space. */
    const uint64_t rsp0 = 0x0000000000101000ULL;
    const uint64_t ist1 = 0x0000000000102000ULL;
    const uint64_t ist2 = 0x0000000000103000ULL;
    const uint64_t ist3 = 0x0000000000104000ULL;

    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0, ist1, ist2, ist3) ==
          PROS_CPU_ARCH_OK);
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_OK);
    /* Segment descriptors start with Accessed=1, avoiding CPU writes when
     * CS/DS/ES/SS are reloaded from the private GDT. */
    CHECK(((state.gdt[1] >> 40) & 0xFFu) == 0x9Bu);
    CHECK(((state.gdt[2] >> 40) & 0xFFu) == 0x93u);
    CHECK(((state.gdt[3] >> 40) & 0xFFu) == 0xFBu);
    CHECK(((state.gdt[4] >> 40) & 0xFFu) == 0xF3u);

    /* LTR changes an available 64-bit TSS descriptor to busy (type 0xB). */
    {
        const uint64_t access_mask = 0xFFULL << 40;
        const uint64_t available = state.gdt[5];
        state.gdt[5] = (available & ~access_mask) | (0x8BULL << 40);
        CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_OK);
        state.gdt[5] = available;
    }
    CHECK(cpu.arch_state == (uint64_t)(uintptr_t)&state);
    struct pros_cpu_arch_state state_storage[2] __attribute__((aligned(64)));
    struct pros_cpu_local lookup_saved_cpu = cpu;
    memset(state_storage, 0, sizeof(state_storage));
    /* Prepare in-place: the TSS descriptor embeds this state's own address. */
    cpu.arch_state = 0u;
    CHECK(pros_cpu_arch_prepare(&state_storage[0], &cpu,
                                rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_OK);
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) ==
          &state_storage[0]);
    memset(&other_state, 0, sizeof(other_state));
    CHECK(pros_cpu_arch_validate(&other_state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    cpu.arch_state = (uint64_t)(uintptr_t)&other_state;
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) == NULL);
    /* An aligned but arbitrary address must be rejected before dereference. */
    cpu.arch_state = 0x0000000000001000ULL;
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) == NULL);
    cpu.arch_state = (uint64_t)(uintptr_t)&state_storage[1];
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) == NULL);
    cpu.arch_state = (uint64_t)(uintptr_t)&state_storage[0];
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 0u) == NULL);
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage,
                                      PROS_CPU_TOPOLOGY_MAX_CPUS + 1u) == NULL);
    CHECK(pros_cpu_arch_state_for_cpu(
              &cpu, (struct pros_cpu_arch_state *)(void *)
                        ((uint8_t *)state_storage + 1u), 2u) == NULL);
    CHECK(pros_cpu_arch_state_for_cpu(
              (struct pros_cpu_local *)(void *)(misaligned_cpu_storage + 1u),
              state_storage, 2u) == NULL);
    CHECK(pros_cpu_arch_state_for_cpu(
              &cpu, (struct pros_cpu_arch_state *)(void *)&cpu, 1u) == NULL);
    cpu.logical_id = 1u;
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) == NULL);
    cpu.logical_id = 0u;
    cpu.topology_index = 1u;
    CHECK(pros_cpu_arch_state_for_cpu(&cpu, state_storage, 2u) == NULL);
    /* Continue descriptor tests against the original object. */
    cpu = lookup_saved_cpu;
    CHECK(state.tss.rsp0 == rsp0);
    CHECK(state.tss.ist1 == ist1 && state.tss.ist2 == ist2 &&
          state.tss.ist3 == ist3);
    /* A prepared CPU can update its RSP0 metadata as a paired operation. */
    CHECK(pros_cpu_arch_set_rsp0(&state, &cpu, 0x0000000000105000ULL) ==
          PROS_CPU_ARCH_OK);
    CHECK(state.tss.rsp0 == 0x0000000000105000ULL &&
          cpu.kernel_stack_top == 0x0000000000105000ULL);
    struct pros_cpu_arch_state rsp0_saved_state = state;
    struct pros_cpu_local rsp0_saved_cpu = cpu;
    CHECK(pros_cpu_arch_set_rsp0(&state, &cpu, 0x0000000000105008ULL) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_set_rsp0(&state, &cpu, ist1) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(memcmp(&state, &rsp0_saved_state, sizeof(state)) == 0);
    CHECK(memcmp(&cpu, &rsp0_saved_cpu, sizeof(cpu)) == 0);
    /* Restore the original bootstrap stack for the remaining descriptor tests. */
    CHECK(pros_cpu_arch_set_rsp0(&state, &cpu, rsp0) == PROS_CPU_ARCH_OK);
    CHECK(pros_cpu_arch_set_rsp0(0, &cpu, rsp0) == PROS_CPU_ARCH_EINVAL);
    CHECK(pros_cpu_arch_set_rsp0(&state, 0, rsp0) == PROS_CPU_ARCH_EINVAL);
    CHECK(state.tss.iomap_base == PROS_CPU_ARCH_TSS_BYTES);
    CHECK(cpu.gdt_limit == sizeof(state.gdt) - 1u);
    CHECK(cpu.tss_selector == PROS_CPU_ARCH_TSS_SELECTOR);

    /* Reject misaligned descriptor/CPU-local storage before dereferencing. */
    CHECK(pros_cpu_arch_prepare(
              (struct pros_cpu_arch_state *)(void *)(misaligned_state_storage + 1u),
              &cpu, rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_prepare(
              &state,
              (struct pros_cpu_local *)(void *)(misaligned_cpu_storage + 1u),
              rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_validate(
              (const struct pros_cpu_arch_state *)(const void *)(misaligned_state_storage + 1u),
              &cpu) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_validate(
              &state,
              (const struct pros_cpu_local *)(const void *)(misaligned_cpu_storage + 1u))
          == PROS_CPU_ARCH_EADDRESS);

    /* GDT/TSS state and its CPU-local owner must be disjoint objects. */
    CHECK(pros_cpu_arch_prepare(
              &state, (struct pros_cpu_local *)(void *)&state,
              rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_validate(
              &state, (const struct pros_cpu_local *)(const void *)&state)
          == PROS_CPU_ARCH_EADDRESS);
    /* Also reject partial overlap when both object starts are aligned. */
    memset(overlapping_storage, 0x5A, sizeof(overlapping_storage));
    memcpy(overlap_snapshot, overlapping_storage, sizeof(overlapping_storage));
    CHECK(pros_cpu_arch_prepare(
              (struct pros_cpu_arch_state *)(void *)overlapping_storage,
              (struct pros_cpu_local *)(void *)(overlapping_storage + 64u),
              rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_validate(
              (const struct pros_cpu_arch_state *)(const void *)overlapping_storage,
              (const struct pros_cpu_local *)(const void *)(overlapping_storage + 64u))
          == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_prepare(
              (struct pros_cpu_arch_state *)(void *)(overlapping_storage + 64u),
              (struct pros_cpu_local *)(void *)overlapping_storage,
              rsp0, ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_validate(
              (const struct pros_cpu_arch_state *)(const void *)(overlapping_storage + 64u),
              (const struct pros_cpu_local *)(const void *)overlapping_storage)
          == PROS_CPU_ARCH_EADDRESS);
    CHECK(memcmp(overlapping_storage, overlap_snapshot,
                 sizeof(overlapping_storage)) == 0);

    struct pros_cpu_arch_state saved_state = state;
    struct pros_cpu_local saved_cpu = cpu;
    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0, ist1, 0x1000u, ist3) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(memcmp(&state, &saved_state, sizeof(state)) == 0);
    CHECK(memcmp(&cpu, &saved_cpu, sizeof(cpu)) == 0);
    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0 + 8u, ist1, ist2, ist3) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_prepare(&state, &cpu, 0x40000000ULL, ist1, ist2, ist3) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_prepare(&state, &cpu, 0x0000800000000000ULL,
                                ist1, ist2, ist3) == PROS_CPU_ARCH_EADDRESS);
    CHECK(memcmp(&state, &saved_state, sizeof(state)) == 0);
    CHECK(memcmp(&cpu, &saved_cpu, sizeof(cpu)) == 0);
    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0, ist1, ist1, ist3) ==
          PROS_CPU_ARCH_EADDRESS);
    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0, ist1, ist2, ist3) ==
          PROS_CPU_ARCH_OK);

    state.gdt[6] ^= 1u;
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    state = saved_state;
    state.gdt[5] |= 1ULL << 52; /* Reserved TSS descriptor bit. */
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    state = saved_state;
    state.gdt[6] |= 1ULL << 32; /* Reserved upper half of descriptor extension. */
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    state = saved_state;
    state.tss.reserved2 = 1u;
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    state = saved_state;
    cpu.tss_selector ^= 8u;
    CHECK(pros_cpu_arch_validate(&state, &cpu) == PROS_CPU_ARCH_EFORMAT);
    cpu = saved_cpu;
    cpu.self ^= 64u;
    CHECK(pros_cpu_arch_prepare(&state, &cpu, rsp0, ist1, ist2, ist3) ==
          PROS_CPU_ARCH_EINVAL);

    puts("CPU per-core GDT/TSS descriptor preparation tests passed.");
    return 0;
}

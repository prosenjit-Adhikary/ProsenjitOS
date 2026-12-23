#include "cpu_arch.h"

/* Pre-set the architectural accessed bit. Loading CS/DS/ES/SS otherwise
 * makes the CPU write these descriptors during the first private-GDT switch,
 * which would mutate the just-installed GDT behind the software validator. */
#define X86_GDT_KERNEL_CODE 0x00AF9B000000FFFFULL
#define X86_GDT_KERNEL_DATA 0x00CF93000000FFFFULL
#define X86_GDT_USER_CODE   0x00AFFB000000FFFFULL
#define X86_GDT_USER_DATA   0x00CFF3000000FFFFULL

static int cpu_arch_canonical_address(uint64_t address)
{
    /*
     * The boot image and bootstrap stacks currently use the low canonical
     * identity map; reserved MMIO/firmware windows use the high canonical
     * range. Accept both architectural ranges, but never non-canonical VAs.
     * Mapping and supervisor permissions are validated by the caller.
     */
    const uint64_t upper = address >> 48;
    const uint64_t sign = (address >> 47) & 1u;
    return address != 0u && upper == (sign ? 0xFFFFu : 0u);
}

static int cpu_arch_storage_disjoint(
    const struct pros_cpu_arch_state *state,
    const struct pros_cpu_local *cpu)
{
    const uintptr_t state_base = (uintptr_t)state;
    const uintptr_t cpu_base = (uintptr_t)cpu;
    const uintptr_t state_size = sizeof(*state);
    const uintptr_t cpu_size = sizeof(*cpu);

    /* Subtraction-based bounds avoid overflow in end-address calculations. */
    if (state_base <= cpu_base)
        return cpu_base - state_base >= state_size;
    return state_base - cpu_base >= cpu_size;
}

static int cpu_arch_stack_valid(uint64_t address)
{
    if (!cpu_arch_canonical_address(address) || (address & 0xFULL) != 0u)
        return 0;

    /*
     * Before the kernel installs a dedicated virtual stack arena, low-half
     * stacks must stay inside the bootstrap identity map: [1 MiB, 1 GiB).
     * High-half stacks are accepted only in the canonical kernel range;
     * their actual supervisor mapping remains the installer's responsibility.
     */
    if ((address >> 47) == 0u)
        return address >= 0x00100000ULL && address < 0x40000000ULL;
    return 1;
}

static uint64_t cpu_arch_tss_descriptor_low(uint64_t base)
{
    const uint64_t limit = PROS_CPU_ARCH_TSS_BYTES - 1u;
    return (limit & 0xFFFFu) |
           ((base & 0xFFFFFFu) << 16) |
           (0x89ULL << 40) |
           ((limit & 0xF0000u) << 32) |
           ((base & 0xFF000000ULL) << 32);
}

int pros_cpu_arch_prepare(struct pros_cpu_arch_state *state,
                          struct pros_cpu_local *cpu,
                          uint64_t rsp0, uint64_t ist1,
                          uint64_t ist2, uint64_t ist3)
{
    if (!state || !cpu)
        return PROS_CPU_ARCH_EINVAL;
    /* Descriptor state and CPU-local records are cache-line objects. Reject
     * misaligned storage before dereferencing either caller-supplied pointer. */
    if (((uintptr_t)state & 63u) != 0u ||
        ((uintptr_t)cpu & 63u) != 0u ||
        !cpu_arch_storage_disjoint(state, cpu))
        return PROS_CPU_ARCH_EADDRESS;
    if (cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id != cpu->topology_index || cpu->is_bsp > 1u ||
        (cpu->arch_state != 0u &&
         cpu->arch_state != (uint64_t)(uintptr_t)state))
        return PROS_CPU_ARCH_EINVAL;

    if (!cpu_arch_stack_valid(rsp0) || !cpu_arch_stack_valid(ist1) ||
        !cpu_arch_stack_valid(ist2) || !cpu_arch_stack_valid(ist3))
        return PROS_CPU_ARCH_EADDRESS;
    /* Dedicated privilege and exception stacks must never alias. */
    if (rsp0 == ist1 || rsp0 == ist2 || rsp0 == ist3 ||
        ist1 == ist2 || ist1 == ist3 || ist2 == ist3)
        return PROS_CPU_ARCH_EADDRESS;

    /* Build in a temporary: invalid input never leaves a partial GDT/TSS. */
    struct pros_cpu_arch_state next = {0};
    next.gdt[1] = X86_GDT_KERNEL_CODE;
    next.gdt[2] = X86_GDT_KERNEL_DATA;
    next.gdt[3] = X86_GDT_USER_CODE;
    next.gdt[4] = X86_GDT_USER_DATA;
    next.tss.rsp0 = rsp0;
    next.tss.ist1 = ist1;
    next.tss.ist2 = ist2;
    next.tss.ist3 = ist3;
    next.tss.iomap_base = PROS_CPU_ARCH_TSS_BYTES;

    const uint64_t tss_base = (uint64_t)(uintptr_t)&state->tss;
    next.gdt[5] = cpu_arch_tss_descriptor_low(tss_base);
    next.gdt[6] = tss_base >> 32;
    *state = next;

    cpu->kernel_stack_top = rsp0;
    cpu->ist1_stack_top = ist1;
    cpu->ist2_stack_top = ist2;
    cpu->ist3_stack_top = ist3;
    cpu->gdt_base = (uint64_t)(uintptr_t)state->gdt;
    cpu->gdt_limit = (uint16_t)(sizeof(state->gdt) - 1u);
    cpu->tss_selector = PROS_CPU_ARCH_TSS_SELECTOR;
    cpu->arch_state = (uint64_t)(uintptr_t)state;

    return pros_cpu_arch_validate(state, cpu);
}

int pros_cpu_arch_validate(const struct pros_cpu_arch_state *state,
                           const struct pros_cpu_local *cpu)
{
    if (!state || !cpu)
        return PROS_CPU_ARCH_EINVAL;
    if (((uintptr_t)state & 63u) != 0u ||
        ((uintptr_t)cpu & 63u) != 0u ||
        !cpu_arch_storage_disjoint(state, cpu))
        return PROS_CPU_ARCH_EADDRESS;
    if (cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id != cpu->topology_index || cpu->is_bsp > 1u)
        return PROS_CPU_ARCH_EINVAL;

    if (cpu->arch_state != (uint64_t)(uintptr_t)state)
        return PROS_CPU_ARCH_EFORMAT;

    if (state->gdt[0] != 0u ||
        state->gdt[1] != X86_GDT_KERNEL_CODE ||
        state->gdt[2] != X86_GDT_KERNEL_DATA ||
        state->gdt[3] != X86_GDT_USER_CODE ||
        state->gdt[4] != X86_GDT_USER_DATA ||
        cpu->gdt_base != (uint64_t)(uintptr_t)state->gdt ||
        cpu->gdt_limit != sizeof(state->gdt) - 1u ||
        cpu->tss_selector != PROS_CPU_ARCH_TSS_SELECTOR ||
        cpu->kernel_stack_top != state->tss.rsp0 ||
        cpu->ist1_stack_top != state->tss.ist1 ||
        cpu->ist2_stack_top != state->tss.ist2 ||
        cpu->ist3_stack_top != state->tss.ist3 ||
        state->tss.iomap_base != PROS_CPU_ARCH_TSS_BYTES ||
        state->tss.reserved0 != 0u || state->tss.reserved1 != 0u ||
        state->tss.reserved2 != 0u || state->tss.reserved3 != 0u ||
        state->tss.rsp1 != 0u || state->tss.rsp2 != 0u ||
        state->tss.ist4 != 0u || state->tss.ist5 != 0u ||
        state->tss.ist6 != 0u || state->tss.ist7 != 0u)
        return PROS_CPU_ARCH_EFORMAT;

    if (!cpu_arch_stack_valid(state->tss.rsp0) ||
        !cpu_arch_stack_valid(state->tss.ist1) ||
        !cpu_arch_stack_valid(state->tss.ist2) ||
        !cpu_arch_stack_valid(state->tss.ist3) ||
        state->tss.rsp0 == state->tss.ist1 ||
        state->tss.rsp0 == state->tss.ist2 ||
        state->tss.rsp0 == state->tss.ist3 ||
        state->tss.ist1 == state->tss.ist2 ||
        state->tss.ist1 == state->tss.ist3 ||
        state->tss.ist2 == state->tss.ist3)
        return PROS_CPU_ARCH_EADDRESS;

    const uint64_t base = (uint64_t)(uintptr_t)&state->tss;
    const uint64_t descriptor = state->gdt[5];
    const uint64_t decoded_base =
        ((descriptor >> 16) & 0xFFFFFFu) |
        ((descriptor >> 32) & 0xFF000000u) |
        (state->gdt[6] << 32);
    const uint32_t limit = (uint32_t)(descriptor & 0xFFFFu) |
                           (uint32_t)((descriptor >> 32) & 0xF0000u);
    const uint8_t access = (uint8_t)(descriptor >> 40);

    /* Bits 52..55 are reserved in a 64-bit TSS descriptor. */
    if ((descriptor & 0x00F0000000000000ULL) != 0u ||
        (state->gdt[6] & 0xFFFFFFFF00000000ULL) != 0u ||
        decoded_base != base || limit != PROS_CPU_ARCH_TSS_BYTES - 1u ||
        (access != 0x89u && access != 0x8Bu))
        return PROS_CPU_ARCH_EFORMAT;
    return PROS_CPU_ARCH_OK;
}

struct pros_cpu_arch_state *pros_cpu_arch_state_for_cpu(
    struct pros_cpu_local *cpu,
    struct pros_cpu_arch_state *state_storage,
    uint32_t state_count)
{
    if (!cpu || !state_storage || state_count == 0u ||
        state_count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        ((uintptr_t)cpu & 63u) != 0u ||
        ((uintptr_t)state_storage & 63u) != 0u ||
        cpu->self != (uint64_t)(uintptr_t)cpu ||
        cpu->logical_id >= state_count ||
        cpu->topology_index != cpu->logical_id)
        return 0;

    /* Bound the complete array before deriving or dereferencing an element. */
    const uintptr_t base = (uintptr_t)state_storage;
    const uintptr_t bytes =
        (uintptr_t)state_count * sizeof(struct pros_cpu_arch_state);
    if (base > UINTPTR_MAX - bytes)
        return 0;
    const uintptr_t cpu_base = (uintptr_t)cpu;
    if (base <= cpu_base) {
        if (cpu_base - base < bytes)
            return 0;
    } else if (base - cpu_base < sizeof(*cpu)) {
        return 0;
    }

    struct pros_cpu_arch_state *expected =
        &state_storage[cpu->logical_id];
    if (cpu->arch_state != (uint64_t)(uintptr_t)expected)
        return 0;

    return pros_cpu_arch_validate(expected, cpu) == PROS_CPU_ARCH_OK
        ? expected : 0;
}

/*
 * Update one prepared CPU's privilege-entry stack without touching hardware.
 * The caller must own this CPU's scheduler transition and exclude maskable
 * interrupts while changing RSP0. The future privileged installer must also
 * ensure the new stack is mapped supervisor-writable before publishing it to
 * a live TSS. This routine does not provide cross-CPU synchronization.
 */
int pros_cpu_arch_set_rsp0(struct pros_cpu_arch_state *state,
                           struct pros_cpu_local *cpu,
                           uint64_t rsp0)
{
    if (!state || !cpu)
        return PROS_CPU_ARCH_EINVAL;

    int current_rc = pros_cpu_arch_validate(state, cpu);
    if (current_rc != PROS_CPU_ARCH_OK)
        return current_rc;

    if (!cpu_arch_stack_valid(rsp0) ||
        rsp0 == state->tss.ist1 || rsp0 == state->tss.ist2 ||
        rsp0 == state->tss.ist3)
        return PROS_CPU_ARCH_EADDRESS;

    /* All failure checks precede the paired metadata update. */
    state->tss.rsp0 = rsp0;
    cpu->kernel_stack_top = rsp0;
    return pros_cpu_arch_validate(state, cpu);
}

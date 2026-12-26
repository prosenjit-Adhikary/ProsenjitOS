#include "ap_cpu_prepare.h"

#include <stddef.h>
#include <stdint.h>

static int ap_cpu_range_valid(const void *pointer, size_t bytes,
                              size_t alignment)
{
    const uintptr_t start = (uintptr_t)pointer;
    if (!pointer || bytes == 0u || (start & (alignment - 1u)) != 0u ||
        start > UINTPTR_MAX - bytes)
        return 0;
    return start >= PROS_AP_CPU_PREPARE_LOW_BASE &&
           start + bytes <= PROS_AP_CPU_PREPARE_LOW_LIMIT;
}

static int ap_cpu_ranges_overlap(const void *a, size_t a_bytes,
                                 const void *b, size_t b_bytes)
{
    const uintptr_t a_start = (uintptr_t)a;
    const uintptr_t b_start = (uintptr_t)b;
    return a_start < b_start + b_bytes && b_start < a_start + a_bytes;
}

static int ap_cpu_disjoint_from(const void *range, size_t range_bytes,
                                const void *other, size_t other_bytes)
{
    return !ap_cpu_ranges_overlap(range, range_bytes, other, other_bytes);
}

static void ap_cpu_copy_idt(void *destination, const void *source,
                            size_t bytes)
{
    uint8_t *dst = (uint8_t *)destination;
    const uint8_t *src = (const uint8_t *)source;
    for (size_t i = 0u; i < bytes; ++i)
        dst[i] = src[i];
}

static int ap_cpu_validate_resource_ranges(
    const struct pros_ap_cpu_arch_resources *resources,
    const struct pros_cpu_runtime *runtime,
    const struct pros_cpu_local_registry *registry,
    const struct pros_cpu_arch_state *arch_storage,
    size_t arch_storage_bytes,
    const struct pros_cpu_local *cpu)
{
    const size_t stack_sizes[4] = {
        PROS_AP_CPU_BOOTSTRAP_STACK_BYTES,
        PROS_AP_CPU_IST_STACK_BYTES,
        PROS_AP_CPU_IST_STACK_BYTES,
        PROS_AP_CPU_IST_STACK_BYTES
    };
    const void *stacks[4] = {
        resources->bootstrap_stack, resources->ist1_stack,
        resources->ist2_stack, resources->ist3_stack
    };

    if (!resources->idt_source || !resources->idt_image ||
        resources->idt_source_bytes != PROS_AP_CPU_IDT_BYTES ||
        resources->idt_image_bytes != PROS_AP_CPU_IDT_BYTES ||
        !ap_cpu_range_valid(resources->idt_source,
                            PROS_AP_CPU_IDT_BYTES, PROS_AP_CPU_IDT_BYTES) ||
        !ap_cpu_range_valid(resources->idt_image,
                            PROS_AP_CPU_IDT_BYTES, PROS_AP_CPU_IDT_BYTES) ||
        ap_cpu_ranges_overlap(resources->idt_source, PROS_AP_CPU_IDT_BYTES,
                              resources->idt_image, PROS_AP_CPU_IDT_BYTES))
        return PROS_AP_CPU_PREPARE_ERANGE;

    if (!ap_cpu_disjoint_from(resources->idt_image, PROS_AP_CPU_IDT_BYTES,
                              cpu, sizeof(*cpu)) ||
        !ap_cpu_disjoint_from(resources->idt_image, PROS_AP_CPU_IDT_BYTES,
                              arch_storage, arch_storage_bytes) ||
        !ap_cpu_disjoint_from(resources->idt_image, PROS_AP_CPU_IDT_BYTES,
                              runtime, sizeof(*runtime)) ||
        !ap_cpu_disjoint_from(resources->idt_image, PROS_AP_CPU_IDT_BYTES,
                              registry, sizeof(*registry)) ||
        !ap_cpu_disjoint_from(resources->idt_source, PROS_AP_CPU_IDT_BYTES,
                              cpu, sizeof(*cpu)) ||
        !ap_cpu_disjoint_from(resources->idt_source, PROS_AP_CPU_IDT_BYTES,
                              arch_storage, arch_storage_bytes) ||
        !ap_cpu_disjoint_from(resources->idt_source, PROS_AP_CPU_IDT_BYTES,
                              runtime, sizeof(*runtime)) ||
        !ap_cpu_disjoint_from(resources->idt_source, PROS_AP_CPU_IDT_BYTES,
                              registry, sizeof(*registry)))
        return PROS_AP_CPU_PREPARE_EOVERLAP;

    for (uint32_t i = 0u; i < 4u; ++i) {
        if (!ap_cpu_range_valid(stacks[i], stack_sizes[i], 16u))
            return PROS_AP_CPU_PREPARE_ERANGE;
        if (ap_cpu_ranges_overlap(resources->idt_image,
                                  PROS_AP_CPU_IDT_BYTES,
                                  stacks[i], stack_sizes[i]) ||
            ap_cpu_ranges_overlap(resources->idt_source,
                                  PROS_AP_CPU_IDT_BYTES,
                                  stacks[i], stack_sizes[i]) ||
            !ap_cpu_disjoint_from(stacks[i], stack_sizes[i],
                                  cpu, sizeof(*cpu)) ||
            !ap_cpu_disjoint_from(stacks[i], stack_sizes[i],
                                  arch_storage, arch_storage_bytes) ||
            !ap_cpu_disjoint_from(stacks[i], stack_sizes[i],
                                  runtime, sizeof(*runtime)) ||
            !ap_cpu_disjoint_from(stacks[i], stack_sizes[i],
                                  registry, sizeof(*registry)))
            return PROS_AP_CPU_PREPARE_EOVERLAP;

        for (uint32_t j = 0u; j < i; ++j)
            if (ap_cpu_ranges_overlap(stacks[i], stack_sizes[i],
                                      stacks[j], stack_sizes[j]))
                return PROS_AP_CPU_PREPARE_EOVERLAP;
    }

    return PROS_AP_CPU_PREPARE_OK;
}

int pros_ap_cpu_prepare_arch(
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint32_t logical_id,
    const struct pros_ap_cpu_arch_resources *resources)
{
    struct pros_cpu_local *cpu;
    struct pros_cpu_arch_state *arch;
    struct pros_cpu_local old_cpu;
    struct pros_cpu_arch_state old_arch;
    size_t arch_storage_bytes;
    uintptr_t arch_storage_base;
    uint64_t bootstrap_top, ist1_top, ist2_top, ist3_top;
    int rc;

    if (!runtime || !local_registry || !arch_storage || !resources ||
        runtime->topology.count == 0u ||
        runtime->topology.count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        local_registry->count != runtime->topology.count ||
        local_registry->bsp_index != runtime->topology.bsp_index ||
        logical_id >= runtime->topology.count ||
        logical_id >= local_registry->count)
        return PROS_AP_CPU_PREPARE_EINVAL;

    if (logical_id == runtime->topology.bsp_index ||
        runtime->topology.cpus[logical_id].is_bsp != 0u)
        return PROS_AP_CPU_PREPARE_EBSP;

    if (runtime->topology.cpus[logical_id].x2apic != 0u)
        return PROS_AP_CPU_PREPARE_EUNSUPPORTED;

    if (pros_cpu_runtime_state(runtime, logical_id) != PROS_CPU_DISCOVERED)
        return PROS_AP_CPU_PREPARE_ESTATE;
    if (pros_cpu_local_validate(local_registry) != PROS_CPU_LOCAL_OK)
        return PROS_AP_CPU_PREPARE_EFORMAT;

    cpu = &local_registry->cpus[logical_id];
    if (cpu->logical_id != logical_id ||
        cpu->topology_index != logical_id ||
        cpu->apic_id != runtime->topology.cpus[logical_id].apic_id ||
        cpu->processor_uid != runtime->topology.cpus[logical_id].processor_uid ||
        cpu->is_bsp != 0u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u ||
        cpu->arch_state != 0u || cpu->kernel_stack_top != 0u ||
        cpu->bootstrap_stack_top != 0u || cpu->ist1_stack_top != 0u ||
        cpu->ist2_stack_top != 0u || cpu->ist3_stack_top != 0u ||
        cpu->gdt_base != 0u || cpu->gdt_limit != 0u ||
        cpu->tss_selector != 0u || cpu->idt_base != 0u ||
        cpu->idt_limit != 0u)
        return PROS_AP_CPU_PREPARE_ESTATE;

    arch_storage_base = (uintptr_t)arch_storage;
    arch_storage_bytes = (size_t)local_registry->count *
                         sizeof(struct pros_cpu_arch_state);
    if ((arch_storage_base & 63u) != 0u ||
        arch_storage_base > UINTPTR_MAX - arch_storage_bytes ||
        !ap_cpu_disjoint_from(arch_storage, arch_storage_bytes,
                              runtime, sizeof(*runtime)) ||
        !ap_cpu_disjoint_from(arch_storage, arch_storage_bytes,
                              local_registry, sizeof(*local_registry)))
        return PROS_AP_CPU_PREPARE_EARCH;

    /* Index only after validating the trusted, bounded storage array. The
     * resolver helper is intentionally for already-prepared CPU records. */
    arch = &arch_storage[logical_id];

    rc = ap_cpu_validate_resource_ranges(resources, runtime,
                                         local_registry, arch_storage,
                                         arch_storage_bytes, cpu);
    if (rc != PROS_AP_CPU_PREPARE_OK)
        return rc;

    bootstrap_top = (uint64_t)(uintptr_t)resources->bootstrap_stack +
                    PROS_AP_CPU_BOOTSTRAP_STACK_BYTES;
    ist1_top = (uint64_t)(uintptr_t)resources->ist1_stack +
               PROS_AP_CPU_IST_STACK_BYTES;
    ist2_top = (uint64_t)(uintptr_t)resources->ist2_stack +
               PROS_AP_CPU_IST_STACK_BYTES;
    ist3_top = (uint64_t)(uintptr_t)resources->ist3_stack +
               PROS_AP_CPU_IST_STACK_BYTES;

    old_cpu = *cpu;
    old_arch = *arch;

    rc = pros_cpu_arch_prepare(arch, cpu, bootstrap_top,
                              ist1_top, ist2_top, ist3_top);
    if (rc != PROS_CPU_ARCH_OK) {
        *cpu = old_cpu;
        *arch = old_arch;
        return PROS_AP_CPU_PREPARE_EARCH;
    }

    cpu->bootstrap_stack_top = bootstrap_top;
    cpu->idt_base = (uint64_t)(uintptr_t)resources->idt_image;
    cpu->idt_limit = PROS_AP_CPU_IDT_BYTES - 1u;

    if (pros_cpu_arch_validate(arch, cpu) != PROS_CPU_ARCH_OK ||
        pros_cpu_local_validate(local_registry) != PROS_CPU_LOCAL_OK ||
        pros_cpu_runtime_state(runtime, logical_id) != PROS_CPU_DISCOVERED ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        __atomic_load_n(&cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u) {
        *cpu = old_cpu;
        *arch = old_arch;
        return PROS_AP_CPU_PREPARE_EARCH;
    }

    ap_cpu_copy_idt(resources->idt_image, resources->idt_source,
                    PROS_AP_CPU_IDT_BYTES);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return PROS_AP_CPU_PREPARE_OK;
}

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "ap_cpu_prepare.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "ap_cpu_prepare_test:%d: %s\n", __LINE__, #condition); \
        return 1; \
    } \
} while (0)

static struct pros_cpu_runtime runtime;
static struct pros_cpu_local_registry registry __attribute__((aligned(64)));
static struct pros_cpu_arch_state arch[PROS_CPU_TOPOLOGY_MAX_CPUS]
    __attribute__((aligned(64)));
static uint8_t idt_source[PROS_AP_CPU_IDT_BYTES]
    __attribute__((aligned(PROS_AP_CPU_IDT_BYTES)));
static uint8_t idt_image[PROS_AP_CPU_IDT_BYTES]
    __attribute__((aligned(PROS_AP_CPU_IDT_BYTES)));
static uint8_t bootstrap_stack[PROS_AP_CPU_BOOTSTRAP_STACK_BYTES]
    __attribute__((aligned(16)));
static uint8_t ist1_stack[PROS_AP_CPU_IST_STACK_BYTES]
    __attribute__((aligned(16)));
static uint8_t ist2_stack[PROS_AP_CPU_IST_STACK_BYTES]
    __attribute__((aligned(16)));
static uint8_t ist3_stack[PROS_AP_CPU_IST_STACK_BYTES]
    __attribute__((aligned(16)));

static int setup(uint8_t x2apic)
{
    struct pros_cpu_topology topology = {0};
    memset(&runtime, 0, sizeof(runtime));
    memset(&registry, 0, sizeof(registry));
    memset(arch, 0, sizeof(arch));
    memset(idt_source, 0, sizeof(idt_source));
    memset(idt_image, 0, sizeof(idt_image));
    memset(bootstrap_stack, 0xA5, sizeof(bootstrap_stack));
    memset(ist1_stack, 0xB6, sizeof(ist1_stack));
    memset(ist2_stack, 0xC7, sizeof(ist2_stack));
    memset(ist3_stack, 0xD8, sizeof(ist3_stack));

    for (uint32_t i = 0u; i < sizeof(idt_source); ++i)
        idt_source[i] = (uint8_t)((i * 37u) ^ (i >> 3));

    topology.count = 2u;
    topology.bsp_index = 0u;
    topology.cpus[0].processor_uid = 0u;
    topology.cpus[0].apic_id = 1u;
    topology.cpus[0].x2apic = 0u;
    topology.cpus[0].is_bsp = 1u;
    topology.cpus[1].processor_uid = 7u;
    topology.cpus[1].apic_id = 2u;
    topology.cpus[1].x2apic = x2apic;
    topology.cpus[1].is_bsp = 0u;

    if (pros_cpu_runtime_init(&runtime, &topology) != PROS_CPU_RUNTIME_OK ||
        pros_cpu_local_init(&registry, &topology) != PROS_CPU_LOCAL_OK)
        return -1;
    return 0;
}

static struct pros_ap_cpu_arch_resources resources(void)
{
    struct pros_ap_cpu_arch_resources r = {
        .idt_source = idt_source,
        .idt_source_bytes = sizeof(idt_source),
        .idt_image = idt_image,
        .idt_image_bytes = sizeof(idt_image),
        .bootstrap_stack = bootstrap_stack,
        .ist1_stack = ist1_stack,
        .ist2_stack = ist2_stack,
        .ist3_stack = ist3_stack
    };
    return r;
}

int main(void)
{
    struct pros_ap_cpu_arch_resources r;
    CHECK(pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_BASE + PROS_AP_CPU_BOOTSTRAP_STACK_BYTES));
    CHECK(pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_LIMIT - 16u));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_BASE));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_BASE +
        PROS_AP_CPU_BOOTSTRAP_STACK_BYTES - 16u));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_LIMIT));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_LIMIT + 16u));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        PROS_AP_CPU_PREPARE_LOW_BASE +
        PROS_AP_CPU_BOOTSTRAP_STACK_BYTES + 1u));
    CHECK(!pros_ap_cpu_bootstrap_stack_top_valid(
        0xFFFF800000000000ULL));
    struct pros_cpu_local before_cpu;
    struct pros_cpu_arch_state before_arch;

    CHECK(setup(0u) == 0);
    r = resources();
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_OK);
    CHECK(memcmp(idt_image, idt_source, sizeof(idt_image)) == 0);
    CHECK(pros_cpu_arch_validate(&arch[1], &registry.cpus[1]) ==
          PROS_CPU_ARCH_OK);
    CHECK(pros_cpu_local_validate(&registry) == PROS_CPU_LOCAL_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_DISCOVERED);
    CHECK(__atomic_load_n(&registry.cpus[1].online, __ATOMIC_ACQUIRE) == 0u);
    CHECK(__atomic_load_n(&registry.cpus[1].ipi_ready, __ATOMIC_ACQUIRE) == 0u);
    CHECK(pros_cpu_runtime_online_count(&runtime) == 1u);
    CHECK(registry.cpus[1].kernel_stack_top ==
          (uint64_t)(uintptr_t)(bootstrap_stack + sizeof(bootstrap_stack)));
    CHECK(registry.cpus[1].idt_base == (uint64_t)(uintptr_t)idt_image);
    CHECK(registry.cpus[1].idt_limit == 4095u);
    CHECK(arch[1].tss.rsp0 == registry.cpus[1].bootstrap_stack_top);
    CHECK(arch[1].tss.ist1 == registry.cpus[1].ist1_stack_top);
    CHECK(arch[1].tss.ist2 == registry.cpus[1].ist2_stack_top);
    CHECK(arch[1].tss.ist3 == registry.cpus[1].ist3_stack_top);
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_ESTATE);

    CHECK(setup(0u) == 0);
    r = resources();
    before_cpu = registry.cpus[1];
    before_arch = arch[1];
    r.ist2_stack = r.ist1_stack;
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_EOVERLAP);
    CHECK(memcmp(&before_cpu, &registry.cpus[1], sizeof(before_cpu)) == 0);
    CHECK(memcmp(&before_arch, &arch[1], sizeof(before_arch)) == 0);

    CHECK(setup(0u) == 0);
    r = resources();
    r.idt_image_bytes--;
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_ERANGE);
    CHECK(registry.cpus[1].arch_state == 0u);

    CHECK(setup(0u) == 0);
    r = resources();
    r.idt_image = idt_image + 1u;
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_ERANGE);

    CHECK(setup(0u) == 0);
    r = resources();
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 0u, &r) ==
          PROS_AP_CPU_PREPARE_EBSP);

    CHECK(setup(1u) == 0);
    r = resources();
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_EUNSUPPORTED);

    CHECK(setup(0u) == 0);
    r = resources();
    __atomic_store_n(&runtime.states[1], PROS_CPU_STARTING, __ATOMIC_RELEASE);
    CHECK(pros_ap_cpu_prepare_arch(&runtime, &registry, arch, 1u, &r) ==
          PROS_AP_CPU_PREPARE_ESTATE);

    puts("ap_cpu_prepare_test: PASS (private IDT/GDT/TSS/stacks; AP remains offline)");
    return 0;
}

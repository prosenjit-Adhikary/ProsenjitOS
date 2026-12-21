#include "ap_startup.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static struct pros_ap_startup_mailbox mailbox __attribute__((aligned(64)));
static struct pros_cpu_topology topology;
static struct pros_cpu_runtime runtime;

static int validate_mailbox(const struct pros_ap_startup_mailbox *candidate,
                            uint64_t physical, uint64_t page)
{
    return pros_ap_startup_mailbox_validate(candidate, physical, page,
                                             &runtime);
}

static int topology_valid(void)
{
    memset(&topology, 0, sizeof(topology));
    topology.count = 2u;
    topology.bsp_index = 0u;
    topology.cpus[0].processor_uid = 10u;
    topology.cpus[0].apic_id = 0u;
    topology.cpus[0].is_bsp = 1u;
    topology.cpus[1].processor_uid = 11u;
    topology.cpus[1].apic_id = 2u;
    topology.cpus[1].is_bsp = 0u;
    runtime.topology.cpus[1].x2apic = 0u;
    if (pros_cpu_runtime_init(&runtime, &topology) != PROS_CPU_RUNTIME_OK)
        return -1;
    return pros_cpu_runtime_begin_start(&runtime, 1u);
}

static void mailbox_valid(void)
{
    memset(&mailbox, 0, sizeof(mailbox));
    mailbox.magic = PROS_AP_STARTUP_MAILBOX_MAGIC;
    mailbox.version = PROS_AP_STARTUP_MAILBOX_VERSION;
    mailbox.size = sizeof(mailbox);
    mailbox.state = PROS_AP_STARTUP_STATE_PREPARED;
    mailbox.target_apic_id = 2u;
    mailbox.logical_id = 1u;
    mailbox.generation = 1u;
    mailbox.cr3 = 0x600000u;
    mailbox.entry = 0x200000u;
    mailbox.stack_top = 0x300000u;
    mailbox.gdt_base = 0x400000u;
    mailbox.gdt_limit = PROS_AP_STARTUP_GDT_LIMIT;
    mailbox.tss_selector = PROS_AP_STARTUP_TSS_SELECTOR;
    mailbox.idt_base = 0x500000u;
    mailbox.idt_limit = PROS_AP_STARTUP_IDT_LIMIT;
}

int main(void)
{
    const uint64_t page = 0x18000u;
    const uint64_t physical = page + PROS_AP_STARTUP_MAILBOX_OFFSET;

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_OK);
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_PREPARED,
              PROS_AP_STARTUP_STATE_ENTERED) == PROS_AP_STARTUP_OK);
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_ENTERED,
              PROS_AP_STARTUP_STATE_READY) == PROS_AP_STARTUP_OK);
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_ENTERED,
              PROS_AP_STARTUP_STATE_READY) == PROS_AP_STARTUP_ESTATE);
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_READY,
              PROS_AP_STARTUP_STATE_FAILED) == PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_PREPARED,
              PROS_AP_STARTUP_STATE_READY) == PROS_AP_STARTUP_EFORMAT);
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_PREPARED,
              PROS_AP_STARTUP_STATE_FAILED) == PROS_AP_STARTUP_OK);
    mailbox_valid();

    CHECK(validate_mailbox(0, physical, page) ==
          PROS_AP_STARTUP_EINVAL);
    {
        uint8_t unaligned_storage[sizeof(mailbox) + 64u]
            __attribute__((aligned(64)));
        const struct pros_ap_startup_mailbox *unaligned =
            (const struct pros_ap_startup_mailbox *)(unaligned_storage + 1u);
        CHECK(validate_mailbox(unaligned, physical, page) ==
              PROS_AP_STARTUP_EINVAL);
    }
    CHECK(validate_mailbox(&mailbox, physical, 0x17000u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(validate_mailbox(&mailbox, physical, 0x100000u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(validate_mailbox(&mailbox, physical + 64u, page) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(validate_mailbox(&mailbox, physical, page + 1u) ==
          PROS_AP_STARTUP_ERANGE);

    mailbox.state = PROS_AP_STARTUP_STATE_EMPTY;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ESTATE);
    mailbox_valid();
    CHECK(pros_cpu_runtime_mark_failed(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ESTATE);
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    mailbox.version++;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.flags = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved0 = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved1 = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.reserved2 = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    mailbox_valid();
    mailbox.target_apic_id = 0xFFu;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.logical_id = PROS_CPU_TOPOLOGY_MAX_CPUS;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.generation = 0u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.target_apic_id = 3u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    runtime.topology.cpus[1].x2apic = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    runtime.topology.cpus[1].x2apic = 0u;
    mailbox_valid();
    mailbox.logical_id = runtime.topology.bsp_index;
    mailbox.target_apic_id = runtime.topology.cpus[0].apic_id;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    runtime.topology.bsp_index = runtime.topology.count;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);

    mailbox_valid();
    mailbox.cr3 |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.cr3 = 0x0010000000000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.entry = 0x0000800000000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.entry = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.stack_top |= 8u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.stack_top = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.gdt_base |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.gdt_base = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.idt_base |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.idt_base = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);

    mailbox_valid();
    mailbox.gdt_limit--;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.tss_selector = 0x30u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.idt_limit--;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    mailbox_valid();
    mailbox.reserved3[3] = 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

    puts("ap_startup_mailbox_test: PASS");
    return 0;
}

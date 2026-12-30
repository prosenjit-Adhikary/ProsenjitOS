#include "ap_startup.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static struct pros_ap_startup_mailbox mailbox __attribute__((aligned(64)));
static struct pros_cpu_topology topology;
static struct pros_cpu_runtime runtime;
static struct pros_cpu_local_registry local_registry __attribute__((aligned(64)));
static struct pros_cpu_arch_state arch_storage[PROS_CPU_TOPOLOGY_MAX_CPUS]
    __attribute__((aligned(64)));
static uint64_t expected_entry = 0x200000u;

struct startup_trace {
    struct pros_ap_startup_mailbox *mailbox;
    uint32_t init_values[2];
    uint32_t init_count;
    uint32_t sipi_vectors[2];
    uint32_t sipi_count;
    uint32_t waits[PROS_AP_STARTUP_MAX_READY_POLLS];
    uint32_t wait_count;
    uint8_t enter_on_first_sipi_wait;
    uint8_t fail_wait;
    uint8_t fail_init_assert;
    uint32_t enter_on_wait_number;
    uint32_t ready_on_wait_number;
    uint8_t ready_without_runtime;
    uint8_t odd_timer_sequence_on_ready;
    uint32_t fail_wait_on_number;
};

static int trace_send_init(void *opaque, uint32_t apic_id, uint8_t asserted)
{
    struct startup_trace *trace = opaque;
    if (!trace || apic_id != 2u || asserted > 1u ||
        trace->init_count >= 2u)
        return -1;
    trace->init_values[trace->init_count++] = asserted;
    if (asserted && trace->fail_init_assert)
        return -1;
    return 0;
}

static int trace_send_sipi(void *opaque, uint32_t apic_id, uint8_t vector)
{
    struct startup_trace *trace = opaque;
    if (!trace || apic_id != 2u || vector != 0x18u ||
        trace->sipi_count >= 2u)
        return -1;
    trace->sipi_vectors[trace->sipi_count++] = vector;
    return 0;
}

static int trace_wait(void *opaque, uint32_t microseconds)
{
    struct startup_trace *trace = opaque;
    if (!trace || trace->wait_count >= PROS_AP_STARTUP_MAX_READY_POLLS)
        return -1;
    trace->waits[trace->wait_count++] = microseconds;
    if (trace->ready_on_wait_number != 0u &&
        trace->wait_count == trace->ready_on_wait_number) {
        if (trace->mailbox->logical_id >= local_registry.count)
            return -1;
        if (!trace->ready_without_runtime)
            (void)pros_cpu_runtime_mark_ready(
                &runtime, trace->mailbox->logical_id,
                trace->mailbox->target_apic_id);
        /* A READY AP has completed private interrupt/timer setup. */
        if (trace->odd_timer_sequence_on_ready)
            __atomic_store_n(
                &local_registry.cpus[trace->mailbox->logical_id].timer_stats_sequence,
                1u, __ATOMIC_RELEASE);
        __atomic_store_n(
            &local_registry.cpus[trace->mailbox->logical_id].ipi_ready,
            1u, __ATOMIC_RELEASE);
        __atomic_store_n(&trace->mailbox->state,
                         PROS_AP_STARTUP_STATE_READY, __ATOMIC_RELEASE);
    }
    if (trace->fail_wait ||
        (trace->fail_wait_on_number != 0u &&
         trace->wait_count == trace->fail_wait_on_number))
        return -1;
    if ((trace->enter_on_first_sipi_wait && trace->wait_count == 3u) ||
        (trace->enter_on_wait_number != 0u &&
         trace->wait_count == trace->enter_on_wait_number))
        __atomic_store_n(&trace->mailbox->state,
                         PROS_AP_STARTUP_STATE_ENTERED, __ATOMIC_RELEASE);
    return 0;
}

static int validate_mailbox(const struct pros_ap_startup_mailbox *candidate,
                            uint64_t physical, uint64_t page)
{
    return pros_ap_startup_mailbox_validate(candidate, physical, page,
        &runtime, &local_registry, arch_storage, expected_entry);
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
    if (pros_cpu_runtime_init(&runtime, &topology) != PROS_CPU_RUNTIME_OK ||
        pros_cpu_local_init(&local_registry, &topology) != PROS_CPU_LOCAL_OK)
        return -1;

    if (pros_cpu_arch_prepare(&arch_storage[0], &local_registry.cpus[0],
            0x310000u, 0x320000u, 0x330000u, 0x340000u) != PROS_CPU_ARCH_OK ||
        pros_cpu_arch_prepare(&arch_storage[1], &local_registry.cpus[1],
            0x410000u, 0x420000u, 0x430000u, 0x440000u) != PROS_CPU_ARCH_OK)
        return -1;

    for (uint32_t i = 0u; i < topology.count; ++i) {
        local_registry.cpus[i].bootstrap_stack_top =
            local_registry.cpus[i].kernel_stack_top;
        local_registry.cpus[i].idt_base = 0x800000u + (uint64_t)i * 0x1000u;
        local_registry.cpus[i].idt_limit = 4095u;
    }
    if (pros_cpu_local_validate(&local_registry) != PROS_CPU_LOCAL_OK)
        return -1;

    return PROS_CPU_RUNTIME_OK;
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
    mailbox.stack_top = local_registry.cpus[1].bootstrap_stack_top;
    mailbox.gdt_base = local_registry.cpus[1].gdt_base;
    mailbox.gdt_limit = local_registry.cpus[1].gdt_limit;
    mailbox.tss_selector = local_registry.cpus[1].tss_selector;
    mailbox.idt_base = local_registry.cpus[1].idt_base;
    mailbox.idt_limit = local_registry.cpus[1].idt_limit;
}

int main(void)
{
    const uint64_t page = 0x18000u;
    CHECK(pros_ap_startup_pit_count(0u) == 0u);
    CHECK(pros_ap_startup_pit_count(1u) == 2u);
    CHECK(pros_ap_startup_pit_count(200u) == 239u);
    CHECK(pros_ap_startup_pit_count(10000u) == 11932u);
    CHECK(pros_ap_startup_pit_count(10001u) == 0u);
    const uint64_t physical = page + PROS_AP_STARTUP_MAILBOX_OFFSET;
    static uint8_t page_bytes[PROS_AP_STARTUP_PAGE_BYTES]
        __attribute__((aligned(4096)));
    static const uint8_t trampoline_image[
        PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + sizeof(uint32_t)] = {
        0xFAu, 0xFCu, 0x90u, 0xF4u, 0xEBu, 0xFDu
    };
    const uint64_t transition_entry = 0x00123450u;
    const uint64_t kernel_text_start = 0x00100000u;
    const uint64_t kernel_text_end = 0x00180000u;

    /* Page preparation is all-or-nothing and always clears the mailbox area. */
    memset(page_bytes, 0xA5, sizeof(page_bytes));
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image,
              sizeof(trampoline_image), transition_entry, kernel_text_start, kernel_text_end) == PROS_AP_STARTUP_OK);
    CHECK(memcmp(page_bytes, trampoline_image, 6u) == 0);
    CHECK(page_bytes[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 0u] == 0x50u);
    CHECK(page_bytes[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 1u] == 0x34u);
    CHECK(page_bytes[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 2u] == 0x12u);
    CHECK(page_bytes[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 3u] == 0x00u);
    for (uint32_t i = sizeof(trampoline_image);
         i < sizeof(page_bytes); ++i)
        CHECK(page_bytes[i] == 0u);
    CHECK(page_bytes[PROS_AP_STARTUP_MAILBOX_OFFSET] == 0u);

    memset(page_bytes, 0xA5, sizeof(page_bytes));
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, 0x100000u, trampoline_image,
              sizeof(trampoline_image), transition_entry, kernel_text_start, kernel_text_end) == PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page + 1u, trampoline_image,
              sizeof(trampoline_image), transition_entry, kernel_text_start, kernel_text_end) == PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes + 1u, page, trampoline_image,
              sizeof(trampoline_image), transition_entry, kernel_text_start, kernel_text_end) == PROS_AP_STARTUP_ERANGE);
    CHECK(page_bytes[0] == 0xA5u &&
          page_bytes[sizeof(page_bytes) - 1u] == 0xA5u);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, page_bytes + 16u, 32u, transition_entry, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_EINVAL);
    CHECK(page_bytes[0] == 0xA5u);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, 0u, transition_entry, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_EINVAL);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image,
              PROS_AP_STARTUP_MAILBOX_OFFSET + 1u, transition_entry, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_EINVAL);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, 6u,
              transition_entry, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_EINVAL);

    /* A transition target must be aligned and contained in linked RX text. */
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, sizeof(trampoline_image),
              0x00123451u, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, sizeof(trampoline_image),
              0x00190000u, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, sizeof(trampoline_image),
              0x100123450ULL, kernel_text_start, kernel_text_end) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, sizeof(trampoline_image),
              transition_entry, kernel_text_end, kernel_text_start) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_ap_startup_trampoline_page_prepare(
              page_bytes, page, trampoline_image, sizeof(trampoline_image),
              transition_entry, kernel_text_start, 0x40001000u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(page_bytes[0] == 0xA5u &&
          page_bytes[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET] == 0xA5u &&
          page_bytes[sizeof(page_bytes) - 1u] == 0xA5u);

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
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
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);

    mailbox_valid();
    mailbox.cr3 |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.cr3 = 0x0010000000000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.cr3 = 0x100000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.entry = 0x0000800000000000ULL;
    expected_entry = mailbox.entry;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    mailbox_valid();
    mailbox.entry = 0x40000000ULL;
    expected_entry = mailbox.entry;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_ERANGE);
    expected_entry = 0x200000u;
    mailbox_valid();
    mailbox.stack_top |= 8u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.stack_top = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.gdt_base |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.gdt_base = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.idt_base |= 1u;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);
    mailbox_valid();
    mailbox.idt_base = 0x40000000ULL;
    CHECK(validate_mailbox(&mailbox, physical, page) ==
          PROS_AP_STARTUP_EFORMAT);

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

    /* The complete INIT/deassert/SIPI timing sequence is host-testable. */
    {
        struct startup_trace trace = {0};
        mailbox_valid();
        mailbox.flags = 1u;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_EFORMAT);
        mailbox_valid();
        mailbox.reserved3[2] = 1u;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_EFORMAT);
        mailbox_valid();
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_OK);
        CHECK(trace.init_count == 2u &&
              trace.init_values[0] == 1u && trace.init_values[1] == 0u);
        CHECK(trace.wait_count == 3u &&
              trace.waits[0] == 10000u &&
              trace.waits[1] == 200u && trace.waits[2] == 200u);
        CHECK(trace.sipi_count == 2u &&
              trace.sipi_vectors[0] == 0x18u &&
              trace.sipi_vectors[1] == 0x18u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.enter_on_first_sipi_wait = 1u;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_OK);
        CHECK(trace.sipi_count == 1u &&
              mailbox.state == PROS_AP_STARTUP_STATE_ENTERED);

        /* A separate bounded poll confirms the AP reaches C entry. */
        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.enter_on_wait_number = 2u;
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 4u) == PROS_AP_STARTUP_OK);
        CHECK(trace.wait_count == 2u &&
              mailbox.state == PROS_AP_STARTUP_STATE_ENTERED);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 3u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.wait_count == 3u);
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 0u) ==
              PROS_AP_STARTUP_ERANGE);
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 10001u) ==
              PROS_AP_STARTUP_ERANGE);

        /* READY wait is stronger: it waits for descriptor/LAPIC setup. */
        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = 2u;
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace, 4u) == PROS_AP_STARTUP_OK);
        CHECK(trace.wait_count == 2u &&
              trace.waits[0] == PROS_AP_STARTUP_READY_WAIT_INTERVAL_US &&
              trace.waits[1] == PROS_AP_STARTUP_READY_WAIT_INTERVAL_US &&
              mailbox.state == PROS_AP_STARTUP_STATE_READY);
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace, 0u) ==
              PROS_AP_STARTUP_ERANGE);
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace, 10001u) ==
              PROS_AP_STARTUP_ERANGE);

        /* The full supported budget is accepted for slow AP timer startup. */
        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = PROS_AP_STARTUP_MAX_READY_POLLS;
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace,
                  PROS_AP_STARTUP_MAX_READY_POLLS) == PROS_AP_STARTUP_OK);
        CHECK(trace.wait_count == PROS_AP_STARTUP_MAX_READY_POLLS &&
              mailbox.state == PROS_AP_STARTUP_STATE_READY);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace, 3u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.wait_count == 3u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        mailbox.state = PROS_AP_STARTUP_STATE_ENTERED;
        trace.mailbox = &mailbox;
        trace.fail_wait = 1u;
        CHECK(pros_ap_startup_wait_for_ready(
                  &mailbox, trace_wait, &trace, 2u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.wait_count == 1u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        mailbox.state = PROS_AP_STARTUP_STATE_READY;
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 1u) == PROS_AP_STARTUP_OK);
        CHECK(trace.wait_count == 0u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        mailbox.state = PROS_AP_STARTUP_STATE_FAILED;
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_wait_for_entry(
                  &mailbox, trace_wait, &trace, 3u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.wait_count == 0u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.fail_init_assert = 1u;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.init_count == 2u &&
              trace.init_values[0] == 1u && trace.init_values[1] == 0u);
        CHECK(trace.wait_count == 0u && trace.sipi_count == 0u);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.fail_wait = 1u;
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.init_count == 2u &&
              trace.init_values[0] == 1u && trace.init_values[1] == 0u &&
              trace.sipi_count == 0u);

        mailbox_valid();
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page + 1u,
                  trace_send_init, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_ERANGE);
        CHECK(pros_ap_startup_issue_ipis(&mailbox, page,
                  0, trace_send_sipi, trace_wait, &trace) ==
              PROS_AP_STARTUP_EINVAL);
    }

    /* BSP-side preparation must validate before publishing PREPARED. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    memset(&mailbox, 0, sizeof(mailbox));
    CHECK(pros_ap_startup_mailbox_prepare(
              &mailbox, physical, page, &runtime, &local_registry,
              arch_storage, 1u, 0x600000u, expected_entry, 7u) ==
          PROS_AP_STARTUP_OK);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_STARTING);
    CHECK(mailbox.state == PROS_AP_STARTUP_STATE_PREPARED);
    CHECK(mailbox.target_apic_id == 2u && mailbox.logical_id == 1u);
    CHECK(mailbox.generation == 7u);
    CHECK(validate_mailbox(&mailbox, physical, page) == PROS_AP_STARTUP_OK);
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_issue_ipis_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace) == PROS_AP_STARTUP_OK);
        CHECK(trace.init_count == 2u && trace.sipi_count == 2u);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_PREPARED);

        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = 4u;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 4u) ==
              PROS_AP_STARTUP_OK);
        CHECK(trace.init_count == 2u && trace.sipi_count == 2u &&
              trace.wait_count == 4u);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_READY);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_READY);
        CHECK(__atomic_load_n(&local_registry.cpus[1].ipi_ready,
                              __ATOMIC_ACQUIRE) == 1u);
        CHECK(__atomic_load_n(&local_registry.cpus[1].online,
                              __ATOMIC_ACQUIRE) == 0u);

        CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
        CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) ==
              PROS_CPU_RUNTIME_OK);
        memset(&trace, 0, sizeof(trace));
        mailbox_valid();
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_issue_ipis_validated(
                  &mailbox, physical + 64u, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace) == PROS_AP_STARTUP_ERANGE);
        CHECK(trace.init_count == 0u && trace.sipi_count == 0u);

        memset(&trace, 0, sizeof(trace));
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_issue_ipis_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry + 0x1000u, trace_send_init,
                  trace_send_sipi, trace_wait, &trace) == PROS_AP_STARTUP_EFORMAT);
        CHECK(trace.init_count == 0u && trace.sipi_count == 0u);
    }
    CHECK(pros_ap_startup_fail(&mailbox, &runtime) == PROS_AP_STARTUP_OK);
    CHECK(mailbox.state == PROS_AP_STARTUP_STATE_FAILED);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_FAILED);
    CHECK(pros_ap_startup_fail(&mailbox, &runtime) == PROS_AP_STARTUP_OK);
    CHECK(pros_ap_startup_mailbox_prepare(
              &mailbox, physical, page, &runtime, &local_registry,
              arch_storage, 1u, 0x600000u, expected_entry, 8u) ==
          PROS_AP_STARTUP_ESTATE);

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    CHECK(pros_ap_startup_mailbox_transition(
              &mailbox, PROS_AP_STARTUP_STATE_PREPARED,
              PROS_AP_STARTUP_STATE_ENTERED) == PROS_AP_STARTUP_OK);
    CHECK(pros_ap_startup_fail(&mailbox, &runtime) == PROS_AP_STARTUP_OK);
    CHECK(mailbox.state == PROS_AP_STARTUP_STATE_FAILED);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_FAILED);

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    mailbox.target_apic_id = 3u;
    CHECK(pros_ap_startup_fail(&mailbox, &runtime) ==
          PROS_AP_STARTUP_EFORMAT);
    CHECK(mailbox.state == PROS_AP_STARTUP_STATE_PREPARED);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_STARTING);

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    mailbox.state = PROS_AP_STARTUP_STATE_READY;
    CHECK(pros_ap_startup_fail(&mailbox, &runtime) == PROS_AP_STARTUP_ESTATE);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_STARTING);

    /* Combined transaction must fail both mailbox and lifecycle on timeout. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 2u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_FAILED);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_FAILED);
    }

    /* READY wins a race with a final timer callback reporting failure. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = 4u;
        trace.fail_wait_on_number = 4u;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 2u) ==
              PROS_AP_STARTUP_OK);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_READY);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_READY);
        CHECK(__atomic_load_n(&local_registry.cpus[1].ipi_ready,
                              __ATOMIC_ACQUIRE) == 1u);
        CHECK(__atomic_load_n(&local_registry.cpus[1].online,
                              __ATOMIC_ACQUIRE) == 0u);
    }

    /*
     * A READY publication may win while the AP timer ISR owns its seqlock.
     * The BSP must resolve immutable identity rather than reject READY due
     * to a transient odd timer sequence.
     */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = 4u;
        trace.fail_wait_on_number = 4u;
        trace.odd_timer_sequence_on_ready = 1u;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 2u) ==
              PROS_AP_STARTUP_OK);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_READY);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_READY);
        CHECK(__atomic_load_n(&local_registry.cpus[1].ipi_ready,
                              __ATOMIC_ACQUIRE) == 1u);
        CHECK(__atomic_load_n(&local_registry.cpus[1].online,
                              __ATOMIC_ACQUIRE) == 0u);
        CHECK(__atomic_load_n(
                  &local_registry.cpus[1].timer_stats_sequence,
                  __ATOMIC_ACQUIRE) == 1u);
        __atomic_store_n(&local_registry.cpus[1].timer_stats_sequence,
                         0u, __ATOMIC_RELEASE);
    }

    /* A mailbox READY edge without runtime READY must never be accepted. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        trace.ready_on_wait_number = 4u;
        trace.fail_wait_on_number = 4u;
        trace.ready_without_runtime = 1u;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 2u) !=
              PROS_AP_STARTUP_OK);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_READY);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_STARTING);
    }

    /* IPI callback failure also deasserts INIT and marks the AP failed. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        trace.fail_init_assert = 1u;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 2u) ==
              PROS_AP_STARTUP_ESTATE);
        CHECK(trace.init_count == 2u &&
              trace.init_values[0] == 1u && trace.init_values[1] == 0u);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_FAILED);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_FAILED);
    }

    /* Invalid ready-poll bounds are rejected before any IPI is sent. */
    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    CHECK(pros_cpu_runtime_begin_start(&runtime, 1u) == PROS_CPU_RUNTIME_OK);
    mailbox_valid();
    {
        struct startup_trace trace = {0};
        trace.mailbox = &mailbox;
        CHECK(pros_ap_startup_start_validated(
                  &mailbox, physical, page, &runtime, &local_registry,
                  arch_storage, expected_entry, trace_send_init,
                  trace_send_sipi, trace_wait, &trace, 0u) ==
              PROS_AP_STARTUP_ERANGE);
        CHECK(trace.init_count == 0u && trace.sipi_count == 0u);
        CHECK(mailbox.state == PROS_AP_STARTUP_STATE_FAILED);
        CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_FAILED);
    }

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    memset(&mailbox, 0, sizeof(mailbox));
    CHECK(pros_ap_startup_mailbox_prepare(
              &mailbox, physical, page, &runtime, &local_registry,
              arch_storage, 1u, 0x100000000ULL, expected_entry, 9u) ==
          PROS_AP_STARTUP_ERANGE);
    CHECK(pros_cpu_runtime_state(&runtime, 1u) == PROS_CPU_DISCOVERED);
    CHECK(mailbox.magic == 0u &&
          mailbox.state == PROS_AP_STARTUP_STATE_EMPTY);

    CHECK(topology_valid() == PROS_CPU_RUNTIME_OK);
    runtime.topology.count = PROS_CPU_TOPOLOGY_MAX_CPUS + 1u;
    memset(&mailbox, 0, sizeof(mailbox));
    CHECK(pros_ap_startup_mailbox_prepare(
              &mailbox, physical, page, &runtime, &local_registry,
              arch_storage, 1u, 0x600000u, expected_entry, 10u) ==
          PROS_AP_STARTUP_EFORMAT);
    CHECK(mailbox.magic == 0u &&
          mailbox.state == PROS_AP_STARTUP_STATE_EMPTY);

    puts("ap_startup_mailbox_test: PASS");
    return 0;
}

#include "ap_startup.h"

#include <stddef.h>

#define X86_AP_STARTUP_CR3_MASK 0x00000000FFFFF000ULL

static uint32_t ap_read_u32(const uint8_t *bytes)
{
    return (uint32_t)bytes[0] | ((uint32_t)bytes[1] << 8) |
           ((uint32_t)bytes[2] << 16) | ((uint32_t)bytes[3] << 24);
}

static void ap_write_u16(uint8_t *bytes, uint16_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
}

static void ap_write_u32(uint8_t *bytes, uint32_t value)
{
    bytes[0] = (uint8_t)value;
    bytes[1] = (uint8_t)(value >> 8);
    bytes[2] = (uint8_t)(value >> 16);
    bytes[3] = (uint8_t)(value >> 24);
}

int pros_ap_startup_trampoline_page_prepare(
    void *page, uint64_t page_physical,
    const uint8_t *image, uint32_t image_bytes,
    uint64_t transition_entry,
    uint64_t kernel_text_start, uint64_t kernel_text_end)
{
    uintptr_t page_address = (uintptr_t)page;
    uintptr_t image_address = (uintptr_t)image;
    uintptr_t page_end;
    uintptr_t image_end;
    uint32_t halt_offset;
    uint64_t halt_linear;

    if (!page || !image || image_bytes == 0u ||
        image_bytes < PROS_AP_STARTUP_HALT16_OFFSET_SLOT + sizeof(uint32_t) ||
        image_bytes > PROS_AP_STARTUP_MAILBOX_OFFSET)
        return PROS_AP_STARTUP_EINVAL;

    /* The 32-bit bridge may jump only to an aligned address inside linked RX
     * kernel text. Validate the complete contract before touching low memory. */
    if (transition_entry > UINT32_MAX ||
        kernel_text_start < PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        kernel_text_start >= kernel_text_end ||
        kernel_text_end > PROS_AP_STARTUP_IDENTITY_MAP_LIMIT ||
        transition_entry < kernel_text_start ||
        transition_entry >= kernel_text_end ||
        (transition_entry & 0xFu) != 0u)
        return PROS_AP_STARTUP_ERANGE;


    if ((page_address & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u ||
        (page_physical & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u ||
        page_physical < 0x18000u ||
        page_physical >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        page_physical > UINT64_MAX - PROS_AP_STARTUP_PAGE_BYTES ||
        page_physical + PROS_AP_STARTUP_PAGE_BYTES >
            PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        page_address > UINTPTR_MAX - PROS_AP_STARTUP_PAGE_BYTES ||
        image_address > UINTPTR_MAX - image_bytes)
        return PROS_AP_STARTUP_ERANGE;

    page_end = page_address + PROS_AP_STARTUP_PAGE_BYTES;
    image_end = image_address + image_bytes;
    if (image_address < page_end && page_address < image_end)
        return PROS_AP_STARTUP_EINVAL;

    halt_offset = ap_read_u32(image + PROS_AP_STARTUP_HALT16_OFFSET_SLOT);
    if (halt_offset >= PROS_AP_STARTUP_FAR_POINTER_OFFSET ||
        halt_offset > PROS_AP_STARTUP_FAR_POINTER_OFFSET - 4u ||
        image[halt_offset + 0u] != 0xFAu ||
        image[halt_offset + 1u] != 0xF4u ||
        image[halt_offset + 2u] != 0xEBu ||
        image[halt_offset + 3u] != 0xFDu)
        return PROS_AP_STARTUP_EFORMAT;
    halt_linear = page_physical + halt_offset;
    if (halt_linear >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        (page_physical >> 4) > UINT16_MAX)
        return PROS_AP_STARTUP_ERANGE;

    /* All validation precedes writes: failures leave the selected page intact. */
    for (uint32_t i = 0u; i < PROS_AP_STARTUP_PAGE_BYTES; ++i)
        ((uint8_t *)page)[i] = 0u;
    for (uint32_t i = 0u; i < image_bytes; ++i)
        ((uint8_t *)page)[i] = image[i];

    /* The real-mode bridge reads this 32-bit RX-stub pointer after the
     * protected-mode handoff. Store it little-endian at the fixed ABI slot. */
    ((uint8_t *)page)[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 0u] =
        (uint8_t)(transition_entry & 0xFFu);
    ((uint8_t *)page)[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 1u] =
        (uint8_t)((transition_entry >> 8) & 0xFFu);
    ((uint8_t *)page)[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 2u] =
        (uint8_t)((transition_entry >> 16) & 0xFFu);
    ((uint8_t *)page)[PROS_AP_STARTUP_TRANSITION_ENTRY_OFFSET + 3u] =
        (uint8_t)((transition_entry >> 24) & 0xFFu);

    /*
     * Prebuild fail-closed IDTs in the SIPI page before sending INIT/SIPI.
     * The real-mode IVT uses the page's CS segment; the protected-mode IDT
     * uses a flat selector-0x08 gate to the same CLI/HLT loop.
     */
    ap_write_u16((uint8_t *)page + PROS_AP_STARTUP_REAL_IDTR_OFFSET,
                 (uint16_t)(PROS_AP_STARTUP_REAL_IDT_ENTRIES * 4u - 1u));
    ap_write_u32((uint8_t *)page + PROS_AP_STARTUP_REAL_IDTR_OFFSET + 2u,
                 (uint32_t)(page_physical + PROS_AP_STARTUP_REAL_IDT_OFFSET));
    ap_write_u16((uint8_t *)page + PROS_AP_STARTUP_PM32_IDTR_OFFSET,
                 (uint16_t)(PROS_AP_STARTUP_PM32_IDT_ENTRIES * 8u - 1u));
    ap_write_u32((uint8_t *)page + PROS_AP_STARTUP_PM32_IDTR_OFFSET + 2u,
                 (uint32_t)(page_physical + PROS_AP_STARTUP_PM32_IDT_OFFSET));

    for (uint32_t i = 0u; i < PROS_AP_STARTUP_REAL_IDT_ENTRIES; ++i) {
        uint8_t *entry = (uint8_t *)page +
            PROS_AP_STARTUP_REAL_IDT_OFFSET + i * 4u;
        ap_write_u16(entry, (uint16_t)halt_offset);
        ap_write_u16(entry + 2u, (uint16_t)(page_physical >> 4));
    }
    for (uint32_t i = 0u; i < PROS_AP_STARTUP_PM32_IDT_ENTRIES; ++i) {
        uint8_t *gate = (uint8_t *)page +
            PROS_AP_STARTUP_PM32_IDT_OFFSET + i * 8u;
        ap_write_u16(gate, (uint16_t)halt_linear);
        ap_write_u16(gate + 2u, 0x08u);
        gate[4] = 0u;
        gate[5] = 0x8Eu;
        ap_write_u16(gate + 6u, (uint16_t)(halt_linear >> 16));
    }

    /* Publish the completed code, IDTs, RX target and zero mailbox before any IPI. */
    __atomic_thread_fence(__ATOMIC_RELEASE);
    return PROS_AP_STARTUP_OK;
}

static int ap_startup_identity_address(uint64_t address)
{
    const uint64_t upper = address >> 48;
    const uint64_t sign = (address >> 47) & 1u;
    return address >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT &&
           address < PROS_AP_STARTUP_IDENTITY_MAP_LIMIT &&
           upper == (sign ? 0xFFFFu : 0u);
}

static int ap_startup_mailbox_extension_valid(
    const struct pros_ap_startup_mailbox *mailbox)
{
    return mailbox && mailbox->cpu_local_base != 0u &&
           (mailbox->cpu_local_base & 63u) == 0u &&
           mailbox->lapic_physical_base != 0u &&
           (mailbox->lapic_physical_base & 0xFFFu) == 0u &&
           (mailbox->lapic_physical_base & ~0x000FFFFFFFFFF000ULL) == 0u &&
           mailbox->reserved3[0] == 0u && mailbox->reserved3[1] == 0u;
}
int pros_ap_startup_mailbox_prepare(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint32_t logical_id, uint64_t cr3, uint64_t lapic_physical_base,
    uint64_t entry, uint64_t generation)
{
    struct pros_cpu_local *cpu;
    struct pros_cpu_arch_state *arch;
    struct pros_ap_startup_mailbox next = {0};
    uint64_t expected_mailbox;

    if (!mailbox || !runtime || !local_registry || !arch_storage ||
        ((uintptr_t)mailbox & 63u) != 0u || generation == 0u)
        return PROS_AP_STARTUP_EINVAL;

    if (trampoline_page > UINT64_MAX - PROS_AP_STARTUP_MAILBOX_OFFSET)
        return PROS_AP_STARTUP_ERANGE;
    expected_mailbox = trampoline_page + PROS_AP_STARTUP_MAILBOX_OFFSET;
    if (mailbox_physical != expected_mailbox ||
        (trampoline_page & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u ||
        trampoline_page < 0x18000u ||
        trampoline_page >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT ||
        mailbox_physical > UINT64_MAX - PROS_AP_STARTUP_MAILBOX_BYTES ||
        mailbox_physical + PROS_AP_STARTUP_MAILBOX_BYTES >
            trampoline_page + PROS_AP_STARTUP_PAGE_BYTES)
        return PROS_AP_STARTUP_ERANGE;

    if (mailbox->magic != 0u ||
        __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) !=
            PROS_AP_STARTUP_STATE_EMPTY)
        return PROS_AP_STARTUP_ESTATE;

    /* Validate all bounded registry metadata before indexing either array. */
    if (runtime->topology.count == 0u ||
        runtime->topology.count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        runtime->topology.bsp_index >= runtime->topology.count ||
        local_registry->count != runtime->topology.count ||
        local_registry->bsp_index != runtime->topology.bsp_index ||
        pros_cpu_local_validate(local_registry) != PROS_CPU_LOCAL_OK)
        return PROS_AP_STARTUP_EFORMAT;

    if (logical_id >= runtime->topology.count)
        return PROS_AP_STARTUP_ERANGE;
    /* This also revalidates duplicate APIC IDs/UIDs and BSP identity. */
    if (pros_cpu_runtime_state(runtime, logical_id) != PROS_CPU_DISCOVERED)
        return PROS_AP_STARTUP_ESTATE;
    if (logical_id == runtime->topology.bsp_index ||
        runtime->topology.cpus[logical_id].is_bsp != 0u ||
        runtime->topology.cpus[logical_id].x2apic != 0u ||
        runtime->topology.cpus[logical_id].apic_id >=
            PROS_AP_STARTUP_XAPIC_ID_LIMIT)
        return PROS_AP_STARTUP_ERANGE;

    cpu = pros_cpu_local_by_id(local_registry, logical_id);
    if (!cpu || cpu->is_bsp != 0u ||
        __atomic_load_n(&cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        pros_cpu_runtime_state(runtime, logical_id) != PROS_CPU_DISCOVERED)
        return PROS_AP_STARTUP_ESTATE;
    arch = pros_cpu_arch_state_for_cpu(cpu, arch_storage,
                                       local_registry->count);
    if (!arch || pros_cpu_arch_validate(arch, cpu) != PROS_CPU_ARCH_OK)
        return PROS_AP_STARTUP_EFORMAT;

    if (lapic_physical_base == 0u ||
        (lapic_physical_base & 0xFFFu) != 0u ||
        (lapic_physical_base & ~0x000FFFFFFFFFF000ULL) != 0u ||
        cpu->self == 0u || cpu->self != (uint64_t)(uintptr_t)cpu ||
        (cpu->self & 63u) != 0u ||
        cr3 == 0u || (cr3 & 0xFFFu) != 0u ||
        (cr3 & ~X86_AP_STARTUP_CR3_MASK) != 0u ||
        !ap_startup_identity_address(entry) ||
        !ap_startup_identity_address(cpu->bootstrap_stack_top) ||
        (cpu->bootstrap_stack_top & 0xFu) != 0u ||
        !ap_startup_identity_address(cpu->gdt_base) ||
        (cpu->gdt_base & 7u) != 0u ||
        !ap_startup_identity_address(cpu->idt_base) ||
        (cpu->idt_base & 0xFFFu) != 0u)
        return PROS_AP_STARTUP_ERANGE;

    next.magic = PROS_AP_STARTUP_MAILBOX_MAGIC;
    next.version = PROS_AP_STARTUP_MAILBOX_VERSION;
    next.size = sizeof(next);
    next.flags = 0u;
    next.target_apic_id = runtime->topology.cpus[logical_id].apic_id;
    next.logical_id = logical_id;
    next.generation = generation;
    next.cr3 = cr3;
    next.entry = entry;
    next.stack_top = cpu->bootstrap_stack_top;
    next.gdt_base = cpu->gdt_base;
    next.gdt_limit = cpu->gdt_limit;
    next.tss_selector = cpu->tss_selector;
    next.idt_base = cpu->idt_base;
    next.idt_limit = cpu->idt_limit;
    next.cpu_local_base = cpu->self;
    next.lapic_physical_base = lapic_physical_base;

    if (pros_cpu_runtime_begin_start(runtime, logical_id) !=
        PROS_CPU_RUNTIME_OK)
        return PROS_AP_STARTUP_ESTATE;

    /* Publish all immutable fields first; state is the release marker. */
    *mailbox = next;
    __atomic_store_n(&mailbox->state, PROS_AP_STARTUP_STATE_PREPARED,
                     __ATOMIC_RELEASE);

    if (pros_ap_startup_mailbox_validate(
            mailbox, mailbox_physical, trampoline_page, runtime,
            local_registry, arch_storage, entry) != PROS_AP_STARTUP_OK) {
        uint32_t expected = PROS_AP_STARTUP_STATE_PREPARED;
        (void)__atomic_compare_exchange_n(
            &mailbox->state, &expected, PROS_AP_STARTUP_STATE_FAILED, 0,
            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        (void)pros_cpu_runtime_mark_failed(runtime, logical_id);
        return PROS_AP_STARTUP_EFORMAT;
    }

    return PROS_AP_STARTUP_OK;
}

int pros_ap_startup_mailbox_transition(
    struct pros_ap_startup_mailbox *mailbox,
    uint32_t expected_state, uint32_t desired_state)
{
    uint32_t expected = expected_state;
    int allowed = (expected_state == PROS_AP_STARTUP_STATE_PREPARED &&
                   (desired_state == PROS_AP_STARTUP_STATE_ENTERED ||
                    desired_state == PROS_AP_STARTUP_STATE_FAILED)) ||
                  (expected_state == PROS_AP_STARTUP_STATE_ENTERED &&
                   (desired_state == PROS_AP_STARTUP_STATE_READY ||
                    desired_state == PROS_AP_STARTUP_STATE_FAILED));

    if (!mailbox || ((uintptr_t)mailbox & 63u) != 0u)
        return PROS_AP_STARTUP_EINVAL;
    if (!allowed)
        return PROS_AP_STARTUP_EFORMAT;
    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) || mailbox->flags != 0u ||
        mailbox->reserved0 != 0u || mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u || !ap_startup_mailbox_extension_valid(mailbox))
        return PROS_AP_STARTUP_EFORMAT;

    if (!__atomic_compare_exchange_n(&mailbox->state, &expected,
                                     desired_state, 0,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return PROS_AP_STARTUP_ESTATE;
    return PROS_AP_STARTUP_OK;
}

int pros_ap_startup_mailbox_validate(
    const struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage,
    uint64_t expected_entry)
{
    uint64_t expected_mailbox;
    uint64_t page_end;
    struct pros_cpu_local *target_cpu;
    struct pros_cpu_arch_state *target_arch;

    if (!mailbox || !runtime || !local_registry || !arch_storage ||
        expected_entry == 0u)
        return PROS_AP_STARTUP_EINVAL;

    if (runtime->topology.count == 0u ||
        runtime->topology.count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        runtime->topology.bsp_index >= runtime->topology.count ||
        local_registry->count != runtime->topology.count ||
        local_registry->bsp_index != runtime->topology.bsp_index ||
        pros_cpu_local_validate(local_registry) != PROS_CPU_LOCAL_OK)
        return PROS_AP_STARTUP_EFORMAT;

    if ((uintptr_t)mailbox & 63u)
        return PROS_AP_STARTUP_EINVAL;

    if ((trampoline_page & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u ||
        trampoline_page < 0x18000u ||
        trampoline_page >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT)
        return PROS_AP_STARTUP_ERANGE;

    if (trampoline_page > UINT64_MAX - PROS_AP_STARTUP_PAGE_BYTES)
        return PROS_AP_STARTUP_ERANGE;
    page_end = trampoline_page + PROS_AP_STARTUP_PAGE_BYTES;

    if (trampoline_page > UINT64_MAX - PROS_AP_STARTUP_MAILBOX_OFFSET)
        return PROS_AP_STARTUP_ERANGE;
    expected_mailbox = trampoline_page + PROS_AP_STARTUP_MAILBOX_OFFSET;
    if (mailbox_physical != expected_mailbox ||
        mailbox_physical > page_end ||
        PROS_AP_STARTUP_MAILBOX_BYTES > page_end - mailbox_physical)
        return PROS_AP_STARTUP_ERANGE;

    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) ||
        mailbox->flags != 0u ||
        mailbox->reserved0 != 0u ||
        mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u ||
        !ap_startup_mailbox_extension_valid(mailbox))
        return PROS_AP_STARTUP_EFORMAT;

    if (__atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) !=
        PROS_AP_STARTUP_STATE_PREPARED)
        return PROS_AP_STARTUP_ESTATE;

    if (mailbox->target_apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT ||
        mailbox->logical_id >= runtime->topology.count ||
        mailbox->logical_id == runtime->topology.bsp_index ||
        runtime->topology.cpus[mailbox->logical_id].is_bsp != 0u ||
        runtime->topology.cpus[mailbox->logical_id].x2apic != 0u ||
        runtime->topology.cpus[mailbox->logical_id].apic_id !=
            mailbox->target_apic_id ||
        mailbox->generation == 0u)
        return PROS_AP_STARTUP_ERANGE;

    target_cpu = pros_cpu_local_by_id(local_registry, mailbox->logical_id);
    if (!target_cpu || target_cpu->is_bsp != 0u ||
        __atomic_load_n(&target_cpu->online, __ATOMIC_ACQUIRE) != 0u ||
        target_cpu->apic_id != mailbox->target_apic_id ||
        target_cpu->bootstrap_stack_top != mailbox->stack_top ||
        target_cpu->kernel_stack_top != mailbox->stack_top ||
        target_cpu->gdt_base != mailbox->gdt_base ||
        target_cpu->gdt_limit != mailbox->gdt_limit ||
        target_cpu->tss_selector != mailbox->tss_selector ||
        target_cpu->idt_base != mailbox->idt_base ||
        target_cpu->idt_limit != mailbox->idt_limit ||
        target_cpu->self != mailbox->cpu_local_base ||
        mailbox->entry != expected_entry)
        return PROS_AP_STARTUP_EFORMAT;

    target_arch = pros_cpu_arch_state_for_cpu(
        target_cpu, arch_storage, local_registry->count);
    if (!target_arch ||
        pros_cpu_arch_validate(target_arch, target_cpu) != PROS_CPU_ARCH_OK)
        return PROS_AP_STARTUP_EFORMAT;

    if (pros_cpu_runtime_state(runtime, mailbox->logical_id) !=
        PROS_CPU_STARTING)
        return PROS_AP_STARTUP_ESTATE;

    if (mailbox->cr3 == 0u ||
        (mailbox->cr3 & 0xFFFu) != 0u ||
        (mailbox->cr3 & ~X86_AP_STARTUP_CR3_MASK) != 0u ||
        !ap_startup_identity_address(mailbox->entry) ||
        !ap_startup_identity_address(mailbox->stack_top) ||
        (mailbox->stack_top & 0xFu) != 0u ||
        !ap_startup_identity_address(mailbox->gdt_base) ||
        (mailbox->gdt_base & 7u) != 0u ||
        !ap_startup_identity_address(mailbox->idt_base) ||
        (mailbox->idt_base & 0xFFFu) != 0u)
        return PROS_AP_STARTUP_ERANGE;

    if (mailbox->gdt_limit != PROS_AP_STARTUP_GDT_LIMIT ||
        mailbox->tss_selector != PROS_AP_STARTUP_TSS_SELECTOR ||
        mailbox->idt_limit != PROS_AP_STARTUP_IDT_LIMIT)
        return PROS_AP_STARTUP_EFORMAT;

    if (mailbox->gdt_base > UINT64_MAX - mailbox->gdt_limit ||
        mailbox->idt_base > UINT64_MAX - mailbox->idt_limit)
        return PROS_AP_STARTUP_ERANGE;

    return PROS_AP_STARTUP_OK;
}

/*
 * xAPIC INIT/SIPI timing contract: hold INIT asserted for at least 10 ms,
 * deassert it, wait 200 us before the first SIPI, then allow 200 us for the
 * AP to enter the trampoline before considering a second SIPI. The second
 * SIPI is suppressed as soon as the AP publishes ENTERED/READY.
 */
/*
 * Bound the interval between the second SIPI and the AP's first C-entry
 * publication. This is only a trampoline-entry handshake; READY does not
 * imply CPU-online publication, interrupt enablement, or scheduler safety.
 */
int pros_ap_startup_wait_for_entry(
    struct pros_ap_startup_mailbox *mailbox,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_polls)
{
    uint32_t state;

    if (!mailbox || !wait_us || ((uintptr_t)mailbox & 63u) != 0u)
        return PROS_AP_STARTUP_EINVAL;
    if (max_polls == 0u || max_polls > 1000u)
        return PROS_AP_STARTUP_ERANGE;
    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) || mailbox->flags != 0u ||
        mailbox->reserved0 != 0u || mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u || !ap_startup_mailbox_extension_valid(mailbox) || mailbox->generation == 0u)
        return PROS_AP_STARTUP_EFORMAT;

    for (uint32_t poll = 0u; poll < max_polls; ++poll) {
        state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
        if (state == PROS_AP_STARTUP_STATE_ENTERED ||
            state == PROS_AP_STARTUP_STATE_READY)
            return PROS_AP_STARTUP_OK;
        if (state != PROS_AP_STARTUP_STATE_PREPARED)
            return PROS_AP_STARTUP_ESTATE;
        if (wait_us(context, 200u) != 0)
            return PROS_AP_STARTUP_ESTATE;
    }

    state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
    if (state == PROS_AP_STARTUP_STATE_ENTERED ||
        state == PROS_AP_STARTUP_STATE_READY)
        return PROS_AP_STARTUP_OK;
    return PROS_AP_STARTUP_ESTATE;
}

/*
 * Refuse to emit any startup IPI unless the complete runtime/topology and
 * private descriptor contract still matches the published mailbox.
 */
int pros_ap_startup_issue_ipis_validated(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    const struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage, uint64_t expected_entry,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context)
{
    int rc;

    if (!send_init || !send_sipi || !wait_us)
        return PROS_AP_STARTUP_EINVAL;

    rc = pros_ap_startup_mailbox_validate(
        mailbox, mailbox_physical, trampoline_page, runtime,
        local_registry, arch_storage, expected_entry);
    if (rc != PROS_AP_STARTUP_OK)
        return rc;

    return pros_ap_startup_issue_ipis(
        mailbox, trampoline_page, send_init, send_sipi, wait_us, context);
}

int pros_ap_startup_issue_ipis(
    struct pros_ap_startup_mailbox *mailbox, uint64_t trampoline_page,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context)
{
    uint32_t state;
    uint32_t apic_id;
    uint8_t vector;
    int rc;

    if (!mailbox || !send_init || !send_sipi || !wait_us ||
        ((uintptr_t)mailbox & 63u) != 0u)
        return PROS_AP_STARTUP_EINVAL;
    if ((trampoline_page & (PROS_AP_STARTUP_PAGE_BYTES - 1u)) != 0u ||
        trampoline_page < 0x18000u ||
        trampoline_page >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT)
        return PROS_AP_STARTUP_ERANGE;
    vector = (uint8_t)(trampoline_page >> 12);
    if (vector == 0u)
        return PROS_AP_STARTUP_ERANGE;

    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) || mailbox->flags != 0u ||
        mailbox->reserved0 != 0u || mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u || !ap_startup_mailbox_extension_valid(mailbox))
        return PROS_AP_STARTUP_EFORMAT;
    state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
    if (state != PROS_AP_STARTUP_STATE_PREPARED)
        return PROS_AP_STARTUP_ESTATE;
    apic_id = mailbox->target_apic_id;
    if (apic_id >= PROS_AP_STARTUP_XAPIC_ID_LIMIT ||
        mailbox->generation == 0u)
        return PROS_AP_STARTUP_ERANGE;

    rc = send_init(context, apic_id, 1u);
    if (rc != 0) {
        /* The callback may have failed after the ICR write; deassert safely. */
        (void)send_init(context, apic_id, 0u);
        return PROS_AP_STARTUP_ESTATE;
    }
    rc = wait_us(context, 10000u);
    if (rc != 0) {
        /* Never leave a possibly accepted INIT assertion active on timeout. */
        (void)send_init(context, apic_id, 0u);
        return PROS_AP_STARTUP_ESTATE;
    }
    rc = send_init(context, apic_id, 0u);
    if (rc != 0)
        return PROS_AP_STARTUP_ESTATE;
    rc = wait_us(context, 200u);
    if (rc != 0)
        return PROS_AP_STARTUP_ESTATE;

    state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
    if (state != PROS_AP_STARTUP_STATE_PREPARED)
        return state == PROS_AP_STARTUP_STATE_ENTERED ||
               state == PROS_AP_STARTUP_STATE_READY ?
               PROS_AP_STARTUP_OK : PROS_AP_STARTUP_ESTATE;

    rc = send_sipi(context, apic_id, vector);
    if (rc != 0)
        return PROS_AP_STARTUP_ESTATE;
    rc = wait_us(context, 200u);
    if (rc != 0)
        return PROS_AP_STARTUP_ESTATE;

    state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
    if (state == PROS_AP_STARTUP_STATE_ENTERED ||
        state == PROS_AP_STARTUP_STATE_READY)
        return PROS_AP_STARTUP_OK;
    if (state != PROS_AP_STARTUP_STATE_PREPARED)
        return PROS_AP_STARTUP_ESTATE;

    rc = send_sipi(context, apic_id, vector);
    if (rc != 0)
        return PROS_AP_STARTUP_ESTATE;
    return PROS_AP_STARTUP_OK;
}


int pros_ap_startup_wait_for_ready(
    struct pros_ap_startup_mailbox *mailbox,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_polls)
{
    uint32_t state;

    if (!mailbox || !wait_us || ((uintptr_t)mailbox & 63u) != 0u)
        return PROS_AP_STARTUP_EINVAL;
    if (max_polls == 0u || max_polls > 1000u)
        return PROS_AP_STARTUP_ERANGE;
    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) || mailbox->flags != 0u ||
        mailbox->reserved0 != 0u || mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u || !ap_startup_mailbox_extension_valid(mailbox) || mailbox->generation == 0u)
        return PROS_AP_STARTUP_EFORMAT;

    for (uint32_t poll = 0u; poll < max_polls; ++poll) {
        state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
        if (state == PROS_AP_STARTUP_STATE_READY)
            return PROS_AP_STARTUP_OK;
        if (state != PROS_AP_STARTUP_STATE_PREPARED &&
            state != PROS_AP_STARTUP_STATE_ENTERED)
            return PROS_AP_STARTUP_ESTATE;
        if (wait_us(context, 200u) != 0)
            return PROS_AP_STARTUP_ESTATE;
    }

    state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
    return state == PROS_AP_STARTUP_STATE_READY ?
        PROS_AP_STARTUP_OK : PROS_AP_STARTUP_ESTATE;
}

int pros_ap_startup_fail(
    struct pros_ap_startup_mailbox *mailbox,
    struct pros_cpu_runtime *runtime)
{
    uint32_t logical_id;
    uint32_t runtime_state;
    uint32_t state;

    if (!mailbox || !runtime || ((uintptr_t)mailbox & 63u) != 0u)
        return PROS_AP_STARTUP_EINVAL;
    if (mailbox->magic != PROS_AP_STARTUP_MAILBOX_MAGIC ||
        mailbox->version != PROS_AP_STARTUP_MAILBOX_VERSION ||
        mailbox->size != sizeof(*mailbox) || mailbox->flags != 0u ||
        mailbox->reserved0 != 0u || mailbox->reserved1 != 0u ||
        mailbox->reserved2 != 0u || !ap_startup_mailbox_extension_valid(mailbox) || mailbox->generation == 0u)
        return PROS_AP_STARTUP_EFORMAT;

    if (runtime->topology.count == 0u ||
        runtime->topology.count > PROS_CPU_TOPOLOGY_MAX_CPUS ||
        runtime->topology.bsp_index >= runtime->topology.count)
        return PROS_AP_STARTUP_EFORMAT;
    logical_id = mailbox->logical_id;
    if (logical_id >= runtime->topology.count ||
        logical_id == runtime->topology.bsp_index)
        return PROS_AP_STARTUP_ERANGE;

    runtime_state = pros_cpu_runtime_state(runtime, logical_id);
    if (runtime_state == UINT32_MAX ||
        runtime->topology.cpus[logical_id].is_bsp != 0u ||
        runtime->topology.cpus[logical_id].x2apic != 0u ||
        runtime->topology.cpus[logical_id].apic_id >=
            PROS_AP_STARTUP_XAPIC_ID_LIMIT ||
        runtime->topology.cpus[logical_id].apic_id !=
            mailbox->target_apic_id)
        return PROS_AP_STARTUP_EFORMAT;
    if (runtime_state != PROS_CPU_STARTING &&
        runtime_state != PROS_CPU_FAILED)
        return PROS_AP_STARTUP_ESTATE;

    for (;;) {
        state = __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE);
        if (state == PROS_AP_STARTUP_STATE_FAILED)
            break;
        if (state != PROS_AP_STARTUP_STATE_PREPARED &&
            state != PROS_AP_STARTUP_STATE_ENTERED)
            return PROS_AP_STARTUP_ESTATE;

        {
            uint32_t expected = state;
            if (__atomic_compare_exchange_n(
                    &mailbox->state, &expected,
                    PROS_AP_STARTUP_STATE_FAILED, 0,
                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                break;
            if (expected != PROS_AP_STARTUP_STATE_PREPARED &&
                expected != PROS_AP_STARTUP_STATE_ENTERED &&
                expected != PROS_AP_STARTUP_STATE_FAILED)
                return PROS_AP_STARTUP_ESTATE;
        }
    }

    if (runtime_state == PROS_CPU_FAILED)
        return PROS_AP_STARTUP_OK;
    if (pros_cpu_runtime_mark_failed(runtime, logical_id) ==
        PROS_CPU_RUNTIME_OK)
        return PROS_AP_STARTUP_OK;
    /* Another fail path may have won the lifecycle CAS concurrently. */
    return pros_cpu_runtime_state(runtime, logical_id) == PROS_CPU_FAILED ?
        PROS_AP_STARTUP_OK : PROS_AP_STARTUP_ESTATE;
}


int pros_ap_startup_start_validated(
    struct pros_ap_startup_mailbox *mailbox,
    uint64_t mailbox_physical, uint64_t trampoline_page,
    struct pros_cpu_runtime *runtime,
    struct pros_cpu_local_registry *local_registry,
    struct pros_cpu_arch_state *arch_storage, uint64_t expected_entry,
    pros_ap_startup_send_init_fn send_init,
    pros_ap_startup_send_sipi_fn send_sipi,
    pros_ap_startup_wait_us_fn wait_us, void *context,
    uint32_t max_ready_polls)
{
    int rc;

    if (!runtime)
        return PROS_AP_STARTUP_EINVAL;
    if (max_ready_polls == 0u || max_ready_polls > 1000u) {
        (void)pros_ap_startup_fail(mailbox, runtime);
        return PROS_AP_STARTUP_ERANGE;
    }

    rc = pros_ap_startup_issue_ipis_validated(
        mailbox, mailbox_physical, trampoline_page, runtime,
        local_registry, arch_storage, expected_entry,
        send_init, send_sipi, wait_us, context);
    if (rc != PROS_AP_STARTUP_OK) {
        if (mailbox && ((uintptr_t)mailbox & 63u) == 0u &&
            __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) ==
                PROS_AP_STARTUP_STATE_READY &&
            mailbox->logical_id < runtime->topology.count &&
            pros_cpu_runtime_state(runtime, mailbox->logical_id) ==
                PROS_CPU_READY) {
            struct pros_cpu_local *ready_cpu =
                pros_cpu_local_by_id(local_registry, mailbox->logical_id);
            if (ready_cpu &&
                __atomic_load_n(&ready_cpu->online, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&ready_cpu->ipi_ready, __ATOMIC_ACQUIRE) == 0u)
                return PROS_AP_STARTUP_OK;
        }
        (void)pros_ap_startup_fail(mailbox, runtime);
        return rc;
    }

    rc = pros_ap_startup_wait_for_ready(
        mailbox, wait_us, context, max_ready_polls);
    if (rc != PROS_AP_STARTUP_OK) {
        if (mailbox && ((uintptr_t)mailbox & 63u) == 0u &&
            __atomic_load_n(&mailbox->state, __ATOMIC_ACQUIRE) ==
                PROS_AP_STARTUP_STATE_READY)
            return PROS_AP_STARTUP_OK;
        (void)pros_ap_startup_fail(mailbox, runtime);
        return rc;
    }

    if (mailbox->logical_id >= runtime->topology.count ||
        pros_cpu_runtime_state(runtime, mailbox->logical_id) != PROS_CPU_READY) {
        if (mailbox->logical_id < runtime->topology.count) {
            struct pros_cpu_local *ready_cpu =
                pros_cpu_local_by_id(local_registry, mailbox->logical_id);
            if (ready_cpu &&
                __atomic_load_n(&ready_cpu->online, __ATOMIC_ACQUIRE) == 0u &&
                __atomic_load_n(&ready_cpu->ipi_ready, __ATOMIC_ACQUIRE) == 0u)
                (void)pros_cpu_runtime_mark_failed(runtime, mailbox->logical_id);
        }
        return PROS_AP_STARTUP_ESTATE;
    }
    {
        struct pros_cpu_local *ready_cpu =
            pros_cpu_local_by_id(local_registry, mailbox->logical_id);
        if (!ready_cpu ||
            __atomic_load_n(&ready_cpu->online, __ATOMIC_ACQUIRE) != 0u ||
            __atomic_load_n(&ready_cpu->ipi_ready, __ATOMIC_ACQUIRE) != 0u) {
            return PROS_AP_STARTUP_ESTATE;
        }
    }
    return PROS_AP_STARTUP_OK;
}

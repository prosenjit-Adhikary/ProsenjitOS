#include "ap_startup.h"

#include <stddef.h>

#define X86_PHYSICAL_ADDRESS_MASK 0x000FFFFFFFFFF000ULL

static int ap_startup_identity_address(uint64_t address)
{
    const uint64_t upper = address >> 48;
    const uint64_t sign = (address >> 47) & 1u;
    return address >= PROS_AP_STARTUP_LOW_MEMORY_LIMIT &&
           address < PROS_AP_STARTUP_IDENTITY_MAP_LIMIT &&
           upper == (sign ? 0xFFFFu : 0u);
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
        mailbox->size != sizeof(*mailbox))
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
        mailbox->reserved3[0] != 0u ||
        mailbox->reserved3[1] != 0u ||
        mailbox->reserved3[2] != 0u ||
        mailbox->reserved3[3] != 0u)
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
        mailbox->entry != expected_entry)
        return PROS_AP_STARTUP_EFORMAT;

    target_arch = pros_cpu_arch_state_for_cpu(
        target_cpu, arch_storage, local_registry->count);
    if (!target_arch ||
        pros_cpu_arch_validate(target_arch, target_cpu) != PROS_CPU_ARCH_OK)
        return PROS_AP_STARTUP_EFORMAT;

    if (pros_cpu_runtime_state(runtime, mailbox->logical_id) !=
        PROS_CPU_STARTING)
        return PROS_AP_STARTUP_ERANGE;

    if (pros_cpu_runtime_state(runtime, mailbox->logical_id) !=
        PROS_CPU_STARTING)
        return PROS_AP_STARTUP_ESTATE;

    if (mailbox->cr3 == 0u ||
        (mailbox->cr3 & 0xFFFu) != 0u ||
        (mailbox->cr3 & ~X86_PHYSICAL_ADDRESS_MASK) != 0u ||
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

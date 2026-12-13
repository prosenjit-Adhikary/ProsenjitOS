#include "apic.h"
#include "paging.h"

/* Implemented in the x86-64 IDT assembly module. It returns nonzero only
 * when the exact RDMSR instruction raised a recoverable #GP. */
extern int pros_apic_rdmsr_safe(uint64_t *value);

int pros_apic_read_base_msr(uint8_t has_msr, uint8_t has_apic,
                            uint64_t *value)
{
    uint64_t raw = 0u;

    if (!value)
        return PROS_APIC_EINVAL;
    if (!has_msr || !has_apic)
        return PROS_APIC_EUNSUPPORTED;
    if (pros_apic_rdmsr_safe(&raw) != 0)
        return PROS_APIC_EUNSUPPORTED;

    *value = raw;
    return PROS_APIC_OK;
}

int pros_apic_probe_ioapic(const struct pros_acpi_madt_ioapic *entry,
                           struct pros_apic_ioapic_probe *out)
{
    uint64_t flags;
    uint64_t mapped = 0u;
    uint32_t id_register;
    uint32_t version_register;

    if (!entry || !out)
        return PROS_APIC_EINVAL;
    out->virtual_address = 0u;
    out->version = 0u;
    out->redirection_count = 0u;
    if (entry->address == 0u || (entry->address & 0xFFFu) != 0u ||
        entry->id > 15u)
        return PROS_APIC_EINVAL;

    /* IOREGSEL/IOWIN is a shared selector/window pair. This probe is only
     * valid during single-BSP early boot while local interrupts are masked. */
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    if ((flags & (1ULL << 9)) != 0u)
        return PROS_APIC_EUNSUPPORTED;

    if (paging_map_mmio_region(entry->address, 0x1000u, &mapped) != 0)
        return PROS_APIC_ERANGE;

    {
        volatile uint32_t *registers = (volatile uint32_t *)(uintptr_t)mapped;
        __asm__ volatile ("" ::: "memory");
        registers[0] = 0u; /* IOREGSEL: IOAPIC ID register. */
        id_register = registers[4]; /* IOWIN at offset 0x10. */
        registers[0] = 1u; /* IOREGSEL: IOAPIC version register. */
        version_register = registers[4];
        __asm__ volatile ("" ::: "memory");
    }

    if ((id_register & 0xF0FFFFFFu) != 0u ||
        ((id_register >> 24) & 0x0Fu) != entry->id ||
        (version_register & 0xFF00FF00u) != 0u ||
        (version_register & 0xFFu) == 0u) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        return PROS_APIC_EFORMAT;
    }

    out->virtual_address = mapped;
    out->version = version_register;
    out->redirection_count = ((version_register >> 16) & 0xFFu) + 1u;
    if (out->redirection_count == 0u || out->redirection_count > 256u) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        out->virtual_address = 0u;
        out->version = 0u;
        out->redirection_count = 0u;
        return PROS_APIC_ERANGE;
    }
    return PROS_APIC_OK;
}

void pros_apic_unmap_ioapic(struct pros_apic_ioapic_probe *probe)
{
    if (!probe || probe->virtual_address == 0u)
        return;
    paging_unmap_mmio_region(probe->virtual_address, 0x1000u);
    probe->virtual_address = 0u;
    probe->version = 0u;
    probe->redirection_count = 0u;
}

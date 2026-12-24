#include "acpi.h"
#include "apic_irq.h"

static void clear_route(struct pros_acpi_gsi_route *route)
{
    route->gsi = 0u;
    route->pin = 0u;
    route->ioapic_index = 0u;
}

int pros_acpi_resolve_gsi(const struct pros_acpi_madt *madt,
                          const uint8_t *max_redirection_entries,
                          uint32_t entry_count, uint32_t gsi,
                          struct pros_acpi_gsi_route *out)
{
    uint32_t match = UINT32_MAX;
    uint32_t match_pin = 0u;
    uint32_t last[PROS_ACPI_MAX_IOAPICS];

    if (!out)
        return PROS_ACPI_IRQ_EINVAL;
    clear_route(out);
    if (!madt || !max_redirection_entries || madt->ioapic_count == 0u ||
        madt->ioapic_count > PROS_ACPI_MAX_IOAPICS ||
        entry_count != madt->ioapic_count)
        return PROS_ACPI_IRQ_EINVAL;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        const struct pros_acpi_ioapic *io = &madt->ioapics[i];
        uint32_t max_entry = max_redirection_entries[i];

        if (io->address == 0u || (io->address & 0xFFFu) != 0u ||
            max_entry > UINT32_MAX - io->gsi_base)
            return PROS_ACPI_IRQ_EFORMAT;
        last[i] = io->gsi_base + max_entry;

        for (uint32_t j = 0u; j < i; ++j) {
            const struct pros_acpi_ioapic *old = &madt->ioapics[j];
            if (io->id == old->id || io->address == old->address ||
                (io->gsi_base <= last[j] && old->gsi_base <= last[i]))
                return PROS_ACPI_IRQ_EFORMAT;
        }

        if (gsi >= io->gsi_base && gsi <= last[i]) {
            if (match != UINT32_MAX)
                return PROS_ACPI_IRQ_EFORMAT;
            match = i;
            match_pin = gsi - io->gsi_base;
        }
    }

    if (match == UINT32_MAX)
        return PROS_ACPI_GSI_ENOTFOUND;
    out->gsi = gsi;
    out->pin = (uint16_t)match_pin;
    out->ioapic_index = (uint8_t)match;
    return PROS_ACPI_IRQ_OK;
}

int pros_acpi_ioapic_build_redirection(uint8_t vector,
                                       uint8_t destination_apic_id,
                                       uint8_t active_low,
                                       uint8_t level_triggered,
                                       uint8_t masked,
                                       uint64_t *entry)
{
    uint32_t low;
    enum pros_apic_vector_kind vector_kind;
    uint8_t eoi_required;

    if (!entry)
        return PROS_ACPI_IOAPIC_EINVAL;
    *entry = 0u;
    if (vector < PROS_ACPI_IOAPIC_REDIR_VECTOR_MIN ||
        vector > PROS_ACPI_IOAPIC_REDIR_VECTOR_MAX ||
        active_low > 1u || level_triggered > 1u || masked > 1u ||
        pros_apic_vector_decode(vector, &vector_kind, &eoi_required) !=
            PROS_APIC_IRQ_OK ||
        vector_kind == PROS_APIC_VECTOR_TIMER_KIND ||
        vector_kind == PROS_APIC_VECTOR_KEYBOARD_KIND ||
        vector_kind == PROS_APIC_VECTOR_ERROR_KIND ||
        vector_kind == PROS_APIC_VECTOR_SPURIOUS_KIND)
        return PROS_ACPI_IOAPIC_EFORMAT;

    low = vector;
    if (active_low)
        low |= PROS_ACPI_IOAPIC_REDIR_POLARITY_LOW;
    if (level_triggered)
        low |= PROS_ACPI_IOAPIC_REDIR_TRIGGER_LEVEL;
    if (masked)
        low |= PROS_ACPI_IOAPIC_REDIR_MASKED;

    *entry = (uint64_t)low | ((uint64_t)destination_apic_id << 56);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_ioapic_decode_version(uint32_t version_register,
                                    uint8_t *max_redirection_entry)
{
    if (!max_redirection_entry)
        return PROS_ACPI_IOAPIC_EINVAL;
    *max_redirection_entry = 0u;
    if ((version_register & PROS_ACPI_IOAPIC_VERSION_RESERVED_MASK) != 0u ||
        (version_register & 0xFFu) == 0u)
        return PROS_ACPI_IOAPIC_EFORMAT;
    *max_redirection_entry = (uint8_t)((version_register >> 16) & 0xFFu);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_ioapic_read_version(
    const struct pros_acpi_ioapic *ioapic,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    uint32_t *version_register)
{
    volatile uint32_t *registers = 0;
    uint64_t lock_state;
    int rc;

    if (!version_register)
        return PROS_ACPI_IOAPIC_EINVAL;
    *version_register = 0u;
    if (!ioapic || !ops || !ops->is_reserved || !ops->map_uncached ||
        !ops->unmap || !ops->lock || !ops->unlock ||
        ioapic->address == 0u ||
        (ioapic->address & 0xFFFu) != 0u)
        return PROS_ACPI_IOAPIC_EINVAL;
    if (!ops->is_reserved(ops->context, ioapic->address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_IOAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, ioapic->address,
                           PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE,
                           &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_IOAPIC_EMAP;

    /* IOREGSEL/IOWIN is one shared transaction: serialize the selector and
     * data read with every other accessor using this controller. */
    lock_state = ops->lock(ops->context);
    registers[0] = PROS_ACPI_IOAPIC_REG_VERSION;
    __asm__ volatile ("" : : : "memory");
    *version_register = registers[4];
    __asm__ volatile ("" : : : "memory");
    ops->unlock(ops->context, lock_state);
    ops->unmap(ops->context, registers,
               PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE);
    return PROS_ACPI_IOAPIC_OK;
}

int pros_acpi_lapic_read_metadata(
    uint64_t physical_address,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    struct pros_acpi_lapic_metadata *metadata)
{
    volatile uint32_t *registers = 0;
    uint32_t id_register;
    uint32_t version_register;
    int rc;

    if (!metadata)
        return PROS_ACPI_LAPIC_EINVAL;
    metadata->apic_id = 0u;
    metadata->version = 0u;
    metadata->max_lvt = 0u;
    if (!ops || !ops->is_reserved || !ops->map_uncached || !ops->unmap ||
        physical_address == 0u || (physical_address & 0xFFFu) != 0u)
        return PROS_ACPI_LAPIC_EINVAL;
    if (!ops->is_reserved(ops->context, physical_address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_LAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, physical_address,
                           PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE,
                           &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_LAPIC_EMAP;

    __asm__ volatile ("" : : : "memory");
    id_register = registers[8];
    version_register = registers[12];
    __asm__ volatile ("" : : : "memory");
    ops->unmap(ops->context, registers,
               PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE);

    /*
     * Local APIC ID and Version registers have architecturally reserved bits.
     * Reject unexpected values rather than publishing partially trusted
     * firmware/MMIO metadata to later interrupt-routing code.
     */
    if ((id_register & 0x00FFFFFFu) != 0u ||
        (version_register & 0xFF00FF00u) != 0u)
        return PROS_ACPI_LAPIC_ERESERVED;
    if ((version_register & 0xFFu) == 0u)
        return PROS_ACPI_LAPIC_EFORMAT;

    if (((version_register >> 16) & 0xFFu) > PROS_ACPI_LAPIC_MAX_LVT)
        return PROS_ACPI_LAPIC_EFORMAT;

    metadata->apic_id = (uint8_t)(id_register >> 24);
    metadata->version = (uint8_t)(version_register & 0xFFu);
    metadata->max_lvt = (uint8_t)((version_register >> 16) & 0xFFu);
    return PROS_ACPI_LAPIC_OK;
}


#define PROS_IOAPIC_REG_VERSION 0x01u
#define PROS_IOAPIC_REG_REDIR_BASE 0x10u
#define PROS_IOAPIC_MAX_REDIR_PIN 119u
#define PROS_IOAPIC_REDIR_LOW_VERIFY_MASK 0x0001AFFFu
#define PROS_IOAPIC_REDIR_HIGH_VERIFY_MASK 0xFF000000u

static int ioapic_read_indirect(
    const struct pros_acpi_ioapic_mmio_ops *ops,
    volatile uint32_t *registers, uint8_t index, uint32_t *value)
{
    if (!ops || !ops->read_register || !value)
        return PROS_ACPI_IOAPIC_EINVAL;
    *value = 0u;
    if (ops->read_register(ops->context, registers, index, value) != 0)
        return PROS_ACPI_IOAPIC_EIO;
    return PROS_ACPI_IOAPIC_OK;
}

static int ioapic_write_indirect(
    const struct pros_acpi_ioapic_mmio_ops *ops,
    volatile uint32_t *registers, uint8_t index, uint32_t value)
{
    if (!ops || !ops->write_register)
        return PROS_ACPI_IOAPIC_EINVAL;
    return ops->write_register(ops->context, registers, index, value) == 0
        ? PROS_ACPI_IOAPIC_OK : PROS_ACPI_IOAPIC_EIO;
}

int pros_acpi_ioapic_program_redirection(
    const struct pros_acpi_madt *madt,
    const struct pros_acpi_gsi_route *route,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    uint8_t vector, uint8_t destination_apic_id,
    uint8_t active_low, uint8_t level_triggered, uint8_t masked)
{
    const struct pros_acpi_ioapic *ioapic;
    volatile uint32_t *registers = 0;
    uint64_t entry = 0u;
    uint32_t version = 0u, old_low = 0u, observed = 0u;
    uint32_t high = 0u, low = 0u;
    uint8_t max_entry = 0u, low_index, high_index;
    uint8_t touched = 0u, locked = 0u;
    uint64_t lock_state = 0u;
    int rc;

    if (!madt || !route || !ops || !ops->is_reserved ||
        !ops->map_uncached || !ops->unmap || !ops->read_register ||
        !ops->write_register || !ops->lock || !ops->unlock ||
        madt->ioapic_count == 0u ||
        madt->ioapic_count > PROS_ACPI_MAX_IOAPICS ||
        route->ioapic_index >= madt->ioapic_count ||
        route->pin > PROS_IOAPIC_MAX_REDIR_PIN || masked > 1u)
        return PROS_ACPI_IOAPIC_EINVAL;
    /* No APIC vector-handler/owner admission protocol exists in this stage.
     * Keep every IOAPIC source masked; a later SVR enable must not expose an
     * entry that was unmasked before a valid IDT handler was installed. */
    if (masked == 0u)
        return PROS_ACPI_IOAPIC_EUNSUPPORTED;

    /* Resolve the controller from the validated route index, not a second
     * caller-supplied pointer that could refer to a different GSI domain. */
    ioapic = &madt->ioapics[route->ioapic_index];
    if (ioapic->address == 0u || (ioapic->address & 0xFFFu) != 0u ||
        route->gsi < ioapic->gsi_base ||
        route->gsi - ioapic->gsi_base != route->pin)
        return PROS_ACPI_IOAPIC_EINVAL;

    rc = pros_acpi_ioapic_build_redirection(
        vector, destination_apic_id, active_low, level_triggered, 1u,
        &entry);
    if (rc != PROS_ACPI_IOAPIC_OK)
        return rc;

    if (!ops->is_reserved(ops->context, ioapic->address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_IOAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, ioapic->address,
                           PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE,
                           &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_IOAPIC_EMAP;

    lock_state = ops->lock(ops->context);
    locked = 1u;
    rc = ioapic_read_indirect(ops, registers, PROS_IOAPIC_REG_VERSION,
                              &version);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    rc = pros_acpi_ioapic_decode_version(version, &max_entry);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    if (max_entry > PROS_IOAPIC_MAX_REDIR_PIN ||
        route->pin > max_entry) {
        rc = PROS_ACPI_IOAPIC_EFORMAT;
        goto out;
    }

    low_index = (uint8_t)(PROS_IOAPIC_REG_REDIR_BASE +
                          (uint8_t)(route->pin * 2u));
    high_index = (uint8_t)(low_index + 1u);
    low = (uint32_t)entry;
    high = (uint32_t)(entry >> 32);

    /* First mask the existing input. Never switch a live source directly. */
    rc = ioapic_read_indirect(ops, registers, low_index, &old_low);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    touched = 1u;
    rc = ioapic_write_indirect(ops, registers, low_index,
                               old_low | PROS_ACPI_IOAPIC_REDIR_MASKED);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    rc = ioapic_read_indirect(ops, registers, low_index, &observed);
    if (rc != PROS_ACPI_IOAPIC_OK ||
        (observed & PROS_ACPI_IOAPIC_REDIR_MASKED) == 0u) {
        rc = PROS_ACPI_IOAPIC_EIO;
        goto out;
    }

    /* Install and verify destination before the new vector/polarity. */
    rc = ioapic_write_indirect(ops, registers, high_index, high);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    rc = ioapic_read_indirect(ops, registers, high_index, &observed);
    if (rc != PROS_ACPI_IOAPIC_OK ||
        (observed & PROS_IOAPIC_REDIR_HIGH_VERIFY_MASK) !=
            (high & PROS_IOAPIC_REDIR_HIGH_VERIFY_MASK)) {
        rc = PROS_ACPI_IOAPIC_EIO;
        goto out;
    }

    rc = ioapic_write_indirect(ops, registers, low_index, low);
    if (rc != PROS_ACPI_IOAPIC_OK)
        goto out;
    rc = ioapic_read_indirect(ops, registers, low_index, &observed);
    if (rc != PROS_ACPI_IOAPIC_OK ||
        (observed & PROS_IOAPIC_REDIR_LOW_VERIFY_MASK) !=
            (low & PROS_IOAPIC_REDIR_LOW_VERIFY_MASK)) {
        rc = PROS_ACPI_IOAPIC_EIO;
        goto out;
    }

    if (masked == 0u) {
        low &= ~PROS_ACPI_IOAPIC_REDIR_MASKED;
        rc = ioapic_write_indirect(ops, registers, low_index, low);
        if (rc != PROS_ACPI_IOAPIC_OK)
            goto out;
        rc = ioapic_read_indirect(ops, registers, low_index, &observed);
        if (rc != PROS_ACPI_IOAPIC_OK ||
            (observed & PROS_IOAPIC_REDIR_LOW_VERIFY_MASK) !=
                (low & PROS_IOAPIC_REDIR_LOW_VERIFY_MASK)) {
            rc = PROS_ACPI_IOAPIC_EIO;
            goto out;
        }
    }

    rc = PROS_ACPI_IOAPIC_OK;
out:
    /*
     * Any failure after touching the entry must leave it masked. If hardware
     * refuses the mask write, retain the original error but never report
     * success; the caller must treat this controller route as unsafe.
     */
    if (rc != PROS_ACPI_IOAPIC_OK && touched)
        (void)ioapic_write_indirect(
            ops, registers, low_index,
            (uint32_t)entry | PROS_ACPI_IOAPIC_REDIR_MASKED);
    if (locked)
        ops->unlock(ops->context, lock_state);
    ops->unmap(ops->context, registers,
               PROS_ACPI_IOAPIC_REGISTER_WINDOW_SIZE);
    return rc;
}


#define PROS_LAPIC_REG_TPR 0x080u
#define PROS_LAPIC_REG_SVR 0x0F0u
#define PROS_LAPIC_REG_LVT_CMCI 0x2F0u
#define PROS_LAPIC_REG_LVT_TIMER 0x320u
#define PROS_LAPIC_REG_LVT_THERMAL 0x330u
#define PROS_LAPIC_REG_LVT_PERFORMANCE 0x340u
#define PROS_LAPIC_REG_LVT_LINT0 0x350u
#define PROS_LAPIC_REG_LVT_LINT1 0x360u
#define PROS_LAPIC_REG_LVT_ERROR 0x370u
#define PROS_LAPIC_SVR_VECTOR_MASK 0xFFu
#define PROS_LAPIC_SVR_SOFTWARE_ENABLE (1u << 8)
#define PROS_LAPIC_LVT_MASKED (1u << 16)

static int lapic_write_verify(volatile uint32_t *registers,
                              uint32_t offset, uint32_t value,
                              uint32_t verify_mask)
{
    uint32_t observed;
    registers[offset / sizeof(uint32_t)] = value;
    __asm__ volatile ("mfence" ::: "memory");
    observed = registers[offset / sizeof(uint32_t)];
    __asm__ volatile ("mfence" ::: "memory");
    return (observed & verify_mask) == (value & verify_mask)
        ? PROS_ACPI_LAPIC_OK : PROS_ACPI_LAPIC_EIO;
}

int pros_acpi_lapic_prepare_disabled(
    uint64_t physical_address,
    const struct pros_acpi_ioapic_mmio_ops *ops,
    const struct pros_acpi_lapic_metadata *metadata)
{
    static const uint32_t lvt_offsets[7] = {
        PROS_LAPIC_REG_LVT_TIMER,
        PROS_LAPIC_REG_LVT_THERMAL,
        PROS_LAPIC_REG_LVT_PERFORMANCE,
        PROS_LAPIC_REG_LVT_LINT0,
        PROS_LAPIC_REG_LVT_LINT1,
        PROS_LAPIC_REG_LVT_ERROR,
        PROS_LAPIC_REG_LVT_CMCI
    };
    volatile uint32_t *registers = 0;
    uint32_t svr;
    int rc;

    if (!ops || !ops->is_reserved || !ops->map_uncached || !ops->unmap ||
        !metadata || physical_address == 0u ||
        (physical_address & 0xFFFu) != 0u)
        return PROS_ACPI_LAPIC_EINVAL;
    /* Architectural xAPIC currently defines at most seven LVT entries. */
    if (metadata->max_lvt > 6u)
        return PROS_ACPI_LAPIC_EFORMAT;
    if (!ops->is_reserved(ops->context, physical_address,
                          PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE))
        return PROS_ACPI_LAPIC_ERESERVED;

    rc = ops->map_uncached(ops->context, physical_address,
                           PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE, &registers);
    if (rc != 0 || !registers)
        return PROS_ACPI_LAPIC_EMAP;

    /* Disable local APIC delivery before touching any individual LVT. */
    svr = registers[PROS_LAPIC_REG_SVR / sizeof(uint32_t)];
    svr = (svr & ~(PROS_LAPIC_SVR_VECTOR_MASK |
                   PROS_LAPIC_SVR_SOFTWARE_ENABLE)) | 0xFFu;
    rc = lapic_write_verify(registers, PROS_LAPIC_REG_SVR, svr,
                            PROS_LAPIC_SVR_VECTOR_MASK |
                            PROS_LAPIC_SVR_SOFTWARE_ENABLE);
    if (rc != PROS_ACPI_LAPIC_OK)
        goto out;

    for (uint32_t i = 0u; i <= metadata->max_lvt; ++i) {
        uint32_t old_value =
            registers[lvt_offsets[i] / sizeof(uint32_t)];
        rc = lapic_write_verify(registers, lvt_offsets[i],
                                old_value | PROS_LAPIC_LVT_MASKED,
                                PROS_LAPIC_LVT_MASKED);
        if (rc != PROS_ACPI_LAPIC_OK)
            goto out;
    }

    rc = lapic_write_verify(registers, PROS_LAPIC_REG_TPR, 0u, 0xFFu);
out:
    ops->unmap(ops->context, registers,
               PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE);
    return rc;
}


int pros_acpi_lapic_write_eoi(volatile uint32_t *registers)
{
    if (!registers)
        return PROS_ACPI_LAPIC_EINVAL;

    /* xAPIC EOI is a write-only register. Do not attempt a readback. */
    __asm__ volatile ("" : : : "memory");
    registers[PROS_ACPI_LAPIC_REG_EOI / sizeof(uint32_t)] = 0u;
    __asm__ volatile ("" : : : "memory");
    return PROS_ACPI_LAPIC_OK;
}

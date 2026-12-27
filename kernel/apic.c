#include "apic.h"

#define APIC_PAGE_SIZE 4096ULL
#define APIC_IOAPIC_WINDOW_SIZE APIC_PAGE_SIZE

static int range_valid(uint64_t base, uint64_t length, uint64_t limit)
{
    return base != 0u && length != 0u && base < limit &&
           length <= limit - base;
}

int pros_apic_decode_base_msr(uint64_t value, uint8_t has_msr,
                              uint8_t has_apic, uint8_t physical_address_bits,
                              struct pros_apic_base_info *out)
{
    struct pros_apic_base_info decoded;
    uint64_t physical_limit;

    if (!out)
        return PROS_APIC_EINVAL;
    if (!has_msr || !has_apic)
        return PROS_APIC_EUNSUPPORTED;
    if (physical_address_bits < 32u || physical_address_bits > 52u)
        return PROS_APIC_EFORMAT;

    physical_limit = 1ULL << physical_address_bits;
    /* IA32_APIC_BASE exposes bits 12..MAXAPICADDR-1. The compile-time mask
     * covers the architectural maximum; trim it to this CPU's reported width
     * so bits above MAXPHYADDR are rejected as reserved, not as an address
     * range overflow. */
    uint64_t address_mask =
        PROS_APIC_BASE_ADDRESS_MASK & (physical_limit - APIC_PAGE_SIZE);
    uint64_t valid_mask = address_mask | PROS_APIC_BASE_ENABLE |
                          PROS_APIC_BASE_X2APIC | PROS_APIC_BASE_BSP;
    if ((value & ~valid_mask) != 0u)
        return PROS_APIC_EFORMAT;
    decoded.physical_base = value & address_mask;
    decoded.globally_enabled =
        (value & PROS_APIC_BASE_ENABLE) != 0u;
    decoded.x2apic_enabled =
        (value & PROS_APIC_BASE_X2APIC) != 0u;
    decoded.is_bsp = (value & PROS_APIC_BASE_BSP) != 0u;

    if (decoded.physical_base == 0u ||
        (decoded.physical_base & (APIC_PAGE_SIZE - 1u)) != 0u ||
        !range_valid(decoded.physical_base, APIC_PAGE_SIZE, physical_limit))
        return PROS_APIC_ERANGE;

    *out = decoded;
    return PROS_APIC_OK;
}

int pros_apic_validate_madt_topology(const struct pros_acpi_madt_info *madt,
                                     uint8_t physical_address_bits)
{
    uint64_t physical_limit;

    if (!madt)
        return PROS_APIC_EINVAL;
    if (physical_address_bits < 32u || physical_address_bits > 52u)
        return PROS_APIC_EFORMAT;
    physical_limit = 1ULL << physical_address_bits;

    if (madt->local_apic_address == 0u ||
        (madt->local_apic_address & (APIC_PAGE_SIZE - 1u)) != 0u ||
        !range_valid(madt->local_apic_address, APIC_PAGE_SIZE,
                     physical_limit))
        return PROS_APIC_ERANGE;

    if (madt->ioapic_count > PROS_ACPI_MADT_MAX_IOAPICS ||
        madt->iso_count > PROS_ACPI_MADT_MAX_ISO ||
        madt->cpu_count > PROS_ACPI_MADT_MAX_CPUS)
        return PROS_APIC_EFORMAT;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        uint64_t address = madt->ioapics[i].address;
        if (madt->ioapics[i].id > 15u)
            return PROS_APIC_EFORMAT;
        if (address == 0u || (address & (APIC_PAGE_SIZE - 1u)) != 0u ||
            !range_valid(address, APIC_IOAPIC_WINDOW_SIZE, physical_limit))
            return PROS_APIC_ERANGE;
        for (uint32_t j = 0u; j < i; ++j)
            if (madt->ioapics[i].id == madt->ioapics[j].id ||
                madt->ioapics[i].gsi_base == madt->ioapics[j].gsi_base)
                return PROS_APIC_EFORMAT;
        if (address < madt->local_apic_address + APIC_PAGE_SIZE &&
            madt->local_apic_address < address + APIC_IOAPIC_WINDOW_SIZE)
            return PROS_APIC_EOVERLAP;
        for (uint32_t j = 0u; j < i; ++j) {
            uint64_t previous = madt->ioapics[j].address;
            if (address < previous + APIC_IOAPIC_WINDOW_SIZE &&
                previous < address + APIC_IOAPIC_WINDOW_SIZE)
                return PROS_APIC_EOVERLAP;
        }
    }

    for (uint32_t i = 0u; i < madt->iso_count; ++i) {
        uint16_t flags = madt->isos[i].flags;
        uint16_t polarity = flags & 0x3u;
        uint16_t trigger = (flags >> 2) & 0x3u;
        if (madt->isos[i].bus != 0u || madt->isos[i].source >= 16u ||
            polarity == 2u || trigger == 2u || (flags & 0xFFF0u) != 0u)
            return PROS_APIC_EFORMAT;
        for (uint32_t j = 0u; j < i; ++j)
            if (madt->isos[i].source == madt->isos[j].source)
                return PROS_APIC_EFORMAT;
    }

    return PROS_APIC_OK;
}

int pros_apic_resolve_isa_irq(const struct pros_acpi_madt_info *madt,
                              uint8_t source_irq,
                              struct pros_apic_isa_route *out)
{
    uint32_t gsi;
    uint16_t flags = 0u; /* ISA conforming defaults: high polarity, edge. */

    if (!madt || !out || source_irq >= 16u ||
        madt->iso_count > PROS_ACPI_MADT_MAX_ISO)
        return PROS_APIC_EINVAL;

    /* Validate the complete override table before resolving any one entry. */
    for (uint32_t i = 0u; i < madt->iso_count; ++i) {
        const struct pros_acpi_madt_iso *iso = &madt->isos[i];
        uint16_t polarity = iso->flags & 0x3u;
        uint16_t trigger = (iso->flags >> 2) & 0x3u;
        if (iso->bus != 0u || iso->source >= 16u ||
            polarity == 2u || trigger == 2u ||
            (iso->flags & 0xFFF0u) != 0u)
            return PROS_APIC_EFORMAT;
        for (uint32_t j = 0u; j < i; ++j)
            if (madt->isos[j].source == iso->source)
                return PROS_APIC_EFORMAT;
    }

    gsi = source_irq;
    for (uint32_t i = 0u; i < madt->iso_count; ++i) {
        if (madt->isos[i].source == source_irq) {
            gsi = madt->isos[i].gsi;
            flags = madt->isos[i].flags;
            break;
        }
    }

    {
        uint16_t polarity = flags & 0x3u;
        uint16_t trigger = (flags >> 2) & 0x3u;
        struct pros_apic_isa_route route;
        route.gsi = gsi;
        route.active_low = (uint8_t)(polarity == 3u);
        route.level_triggered = (uint8_t)(trigger == 3u);
        *out = route;
    }
    return PROS_APIC_OK;
}

int pros_apic_gsi_to_ioapic_pin(const struct pros_acpi_madt_ioapic *ioapic,
                                uint32_t redirection_count, uint32_t gsi,
                                uint32_t *pin_out)
{
    uint64_t end;
    uint64_t pin;

    if (!ioapic || !pin_out || redirection_count == 0u ||
        redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS)
        return PROS_APIC_EINVAL;

    end = (uint64_t)ioapic->gsi_base + redirection_count;
    if (end > (uint64_t)UINT32_MAX + 1ULL)
        return PROS_APIC_ERANGE;
    if (gsi < ioapic->gsi_base || (uint64_t)gsi >= end)
        return PROS_APIC_ENOTFOUND;

    pin = (uint64_t)gsi - ioapic->gsi_base;
    if (pin >= redirection_count)
        return PROS_APIC_ENOTFOUND;
    *pin_out = (uint32_t)pin;
    return PROS_APIC_OK;
}


int pros_apic_decode_lapic_registers(uint32_t id_register,
                                     uint32_t version_register,
                                     struct pros_apic_lapic_info *out)
{
    struct pros_apic_lapic_info decoded;

    if (!out)
        return PROS_APIC_EINVAL;
    /* ID[23:0] and VERSION[31:24,15:8] are reserved in xAPIC mode. */
    if ((id_register & 0x00FFFFFFu) != 0u ||
        (version_register & 0xFF00FF00u) != 0u)
        return PROS_APIC_EFORMAT;

    decoded.apic_id = (uint8_t)(id_register >> 24);
    decoded.version = (uint8_t)(version_register & 0xFFu);
    decoded.max_lvt_entry = (uint8_t)((version_register >> 16) & 0xFFu);
    if (decoded.version == 0u)
        return PROS_APIC_EUNSUPPORTED;

    *out = decoded;
    return PROS_APIC_OK;
}

int pros_apic_validate_ioapic_gsi_ranges(
    const struct pros_acpi_madt_info *madt,
    const uint32_t *redirection_counts)
{
    if (!madt || !redirection_counts ||
        madt->ioapic_count > PROS_ACPI_MADT_MAX_IOAPICS ||
        madt->iso_count > PROS_ACPI_MADT_MAX_ISO)
        return PROS_APIC_EINVAL;

    for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
        uint64_t start_i = madt->ioapics[i].gsi_base;
        uint64_t count_i = redirection_counts[i];
        uint64_t end_i;

        if (count_i == 0u || count_i > PROS_APIC_IOAPIC_MAX_REDIRECTIONS)
            return PROS_APIC_EFORMAT;
        end_i = start_i + count_i;
        if (end_i > (uint64_t)UINT32_MAX + 1ULL)
            return PROS_APIC_ERANGE;

        for (uint32_t j = 0u; j < i; ++j) {
            uint64_t start_j = madt->ioapics[j].gsi_base;
            uint64_t end_j = start_j + redirection_counts[j];
            if (start_i < end_j && start_j < end_i)
                return PROS_APIC_EOVERLAP;
        }
    }

    for (uint32_t iso = 0u; iso < madt->iso_count; ++iso) {
        uint32_t owners = 0u;
        uint64_t gsi = madt->isos[iso].gsi;
        for (uint32_t i = 0u; i < madt->ioapic_count; ++i) {
            uint64_t start = madt->ioapics[i].gsi_base;
            uint64_t end = start + redirection_counts[i];
            if (gsi >= start && gsi < end)
                ++owners;
        }
        if (owners != 1u)
            return PROS_APIC_ENOTFOUND;
    }

    return PROS_APIC_OK;
}

static int apic_vector_is_external(uint8_t vector)
{
    return vector >= PROS_APIC_VECTOR_FIRST_EXTERNAL &&
           vector <= PROS_APIC_VECTOR_LAST_EXTERNAL &&
           vector != PROS_APIC_VECTOR_LAPIC_TIMER &&
           vector != PROS_APIC_VECTOR_KEYBOARD &&
           vector != PROS_APIC_VECTOR_TLB_SHOOTDOWN &&
           vector != PROS_APIC_VECTOR_RESCHEDULE &&
           vector != PROS_APIC_VECTOR_SYSCALL;
}

void pros_apic_vector_registry_init(struct pros_apic_vector_registry *registry)
{
    if (!registry)
        return;
    for (uint32_t i = 0u; i < 256u; ++i) {
        struct pros_apic_vector_slot *slot = &registry->slots[i];
        slot->owner = (uint8_t)((i < PROS_APIC_VECTOR_FIRST_EXTERNAL ||
                                i == PROS_APIC_VECTOR_LAPIC_TIMER ||
                                i == PROS_APIC_VECTOR_KEYBOARD ||
                                i == PROS_APIC_VECTOR_TLB_SHOOTDOWN ||
                                i == PROS_APIC_VECTOR_RESCHEDULE ||
                                i == PROS_APIC_VECTOR_SYSCALL ||
                                i > PROS_APIC_VECTOR_LAST_EXTERNAL) ?
                                PROS_APIC_VECTOR_OWNER_RESERVED : 0u);
        slot->handler_registered = 0u;
        slot->route_active = 0u;
    }
}

int pros_apic_vector_allocate(struct pros_apic_vector_registry *registry,
                              uint8_t owner, uint8_t *vector_out)
{
    if (!registry || !vector_out || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;

    for (uint32_t vector = PROS_APIC_VECTOR_FIRST_EXTERNAL;
         vector <= PROS_APIC_VECTOR_LAST_EXTERNAL; ++vector) {
        struct pros_apic_vector_slot *slot = &registry->slots[vector];
        if (apic_vector_is_external((uint8_t)vector) && slot->owner == 0u) {
            slot->owner = owner;
            slot->handler_registered = 0u;
            slot->route_active = 0u;
            *vector_out = (uint8_t)vector;
            return PROS_APIC_OK;
        }
    }
    return PROS_APIC_ENOTFOUND;
}

int pros_apic_vector_register_handler(struct pros_apic_vector_registry *registry,
                                      uint8_t vector, uint8_t owner)
{
    if (!registry || !apic_vector_is_external(vector) || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;
    struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner || slot->route_active)
        return PROS_APIC_EINVAL;
    slot->handler_registered = 1u;
    return PROS_APIC_OK;
}

int pros_apic_vector_can_route(const struct pros_apic_vector_registry *registry,
                               uint8_t vector, uint8_t owner)
{
    if (!registry || !apic_vector_is_external(vector) || owner == 0u)
        return PROS_APIC_EINVAL;
    const struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner)
        return PROS_APIC_EINVAL;
    return slot->handler_registered ? PROS_APIC_OK : PROS_APIC_EBUSY;
}

int pros_apic_vector_activate(struct pros_apic_vector_registry *registry,
                              uint8_t vector, uint8_t owner)
{
    int rc = pros_apic_vector_can_route(registry, vector, owner);
    if (rc != PROS_APIC_OK)
        return rc;
    registry->slots[vector].route_active = 1u;
    return PROS_APIC_OK;
}

int pros_apic_vector_deactivate(struct pros_apic_vector_registry *registry,
                                uint8_t vector, uint8_t owner)
{
    if (!registry || !apic_vector_is_external(vector) || owner == 0u)
        return PROS_APIC_EINVAL;
    struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner || !slot->route_active)
        return PROS_APIC_EINVAL;
    slot->route_active = 0u;
    return PROS_APIC_OK;
}

int pros_apic_vector_release(struct pros_apic_vector_registry *registry,
                             uint8_t vector, uint8_t owner)
{
    if (!registry || !apic_vector_is_external(vector) || owner == 0u)
        return PROS_APIC_EINVAL;
    struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner)
        return PROS_APIC_EINVAL;
    if (slot->route_active)
        return PROS_APIC_EBUSY;
    slot->owner = 0u;
    slot->handler_registered = 0u;
    slot->route_active = 0u;
    return PROS_APIC_OK;
}

int pros_apic_build_masked_redirection(uint8_t vector,
                                       uint8_t destination_apic_id,
                                       uint8_t active_low,
                                       uint8_t level_triggered,
                                       uint64_t *entry_out)
{
    uint64_t entry;

    if (!entry_out || active_low > 1u || level_triggered > 1u ||
        vector < PROS_APIC_VECTOR_FIRST_EXTERNAL ||
        vector > PROS_APIC_VECTOR_LAST_EXTERNAL ||
        vector == PROS_APIC_VECTOR_LAPIC_TIMER ||
        vector == PROS_APIC_VECTOR_KEYBOARD ||
        vector == PROS_APIC_VECTOR_TLB_SHOOTDOWN ||
        vector == PROS_APIC_VECTOR_RESCHEDULE ||
        vector == PROS_APIC_VECTOR_SYSCALL)
        return PROS_APIC_EINVAL;

    entry = (uint64_t)vector | PROS_APIC_IOAPIC_REDIR_MASK |
            ((uint64_t)destination_apic_id << 56);
    if (active_low)
        entry |= 1ULL << 13;
    if (level_triggered)
        entry |= 1ULL << 15;
    *entry_out = entry;
    return PROS_APIC_OK;
}


int pros_apic_validate_base_msr_write(uint64_t current, uint64_t value)
{
    const uint64_t valid_mask = PROS_APIC_BASE_ADDRESS_MASK |
        PROS_APIC_BASE_ENABLE | PROS_APIC_BASE_X2APIC | PROS_APIC_BASE_BSP;

    if ((current & ~valid_mask) != 0u || (value & ~valid_mask) != 0u)
        return PROS_APIC_EFORMAT;
    if ((current & PROS_APIC_BASE_X2APIC) != 0u ||
        (value & PROS_APIC_BASE_X2APIC) != 0u)
        return PROS_APIC_EUNSUPPORTED;
    if ((current & PROS_APIC_BASE_ADDRESS_MASK) == 0u ||
        (current & PROS_APIC_BASE_ADDRESS_MASK) !=
        (value & PROS_APIC_BASE_ADDRESS_MASK) ||
        (current & PROS_APIC_BASE_BSP) !=
        (value & PROS_APIC_BASE_BSP))
        return PROS_APIC_EINVAL;

    /* The only permitted IA32_APIC_BASE transition is global enable/disable. */
    if (((current ^ value) & ~PROS_APIC_BASE_ENABLE) != 0u)
        return PROS_APIC_EINVAL;
    return PROS_APIC_OK;
}


int pros_apic_validate_lapic_admission(
    const struct pros_apic_base_info *base,
    uint64_t madt_lapic_address,
    uint8_t expected_bsp_apic_id,
    const struct pros_apic_lapic_info *lapic)
{
    if (!base || !lapic)
        return PROS_APIC_EINVAL;
    if (!base->globally_enabled || base->x2apic_enabled || !base->is_bsp)
        return PROS_APIC_EUNSUPPORTED;
    if (base->physical_base == 0u ||
        (base->physical_base & 0xFFFu) != 0u)
        return PROS_APIC_ERANGE;
    if (madt_lapic_address != 0u &&
        (madt_lapic_address != base->physical_base ||
         (madt_lapic_address & 0xFFFu) != 0u))
        return PROS_APIC_EFORMAT;
    if (lapic->apic_id != expected_bsp_apic_id || lapic->version == 0u)
        return PROS_APIC_EFORMAT;
    return PROS_APIC_OK;
}

int pros_apic_encode_lapic_timer(uint8_t vector, uint32_t initial_count,
                                 uint32_t *lvt_value_out,
                                 uint32_t *divide_value_out)
{
    if (!lvt_value_out || !divide_value_out ||
        vector != PROS_APIC_VECTOR_LAPIC_TIMER || initial_count == 0u)
        return PROS_APIC_EINVAL;
    /* Divide-by-16, one-shot mode, unmasked, kernel-owned timer vector. */
    *lvt_value_out = (uint32_t)vector;
    *divide_value_out = 0x3u;
    return PROS_APIC_OK;
}

int pros_apic_encode_lapic_timer_periodic(
    uint8_t vector, uint32_t initial_count,
    uint32_t *lvt_value_out, uint32_t *divide_value_out)
{
    if (!lvt_value_out || !divide_value_out ||
        vector != PROS_APIC_VECTOR_LAPIC_TIMER || initial_count == 0u)
        return PROS_APIC_EINVAL;
    /* Divide-by-16, periodic mode, unmasked, kernel-owned timer vector. */
    *lvt_value_out = (uint32_t)vector | (1u << 17);
    *divide_value_out = 0x3u;
    return PROS_APIC_OK;
}

int pros_apic_encode_icr_low(uint8_t delivery_mode, uint8_t vector,
                             uint8_t level_assert, uint8_t trigger_level,
                             uint32_t *low_out)
{
    uint32_t low;

    if (!low_out || level_assert > 1u || trigger_level > 1u)
        return PROS_APIC_EINVAL;

    switch (delivery_mode) {
    case PROS_APIC_IPI_FIXED:
        /* Only the two future kernel-owned SMP vectors may use fixed IPI. */
        if ((vector != PROS_APIC_VECTOR_TLB_SHOOTDOWN &&
             vector != PROS_APIC_VECTOR_RESCHEDULE) ||
            level_assert != 1u || trigger_level != 0u)
            return PROS_APIC_EINVAL;
        break;
    case PROS_APIC_IPI_INIT:
        /* INIT is level-triggered; vector is architecturally ignored/zero. */
        if (vector != 0u || trigger_level != 1u)
            return PROS_APIC_EINVAL;
        break;
    case PROS_APIC_IPI_STARTUP:
        /* SIPI uses an 8-bit startup page vector and edge/assert delivery. */
        if (vector == 0u || level_assert != 1u || trigger_level != 0u)
            return PROS_APIC_EINVAL;
        break;
    default:
        return PROS_APIC_EUNSUPPORTED;
    }

    low = (uint32_t)vector | ((uint32_t)delivery_mode << 8) |
          ((uint32_t)level_assert << 14) |
          ((uint32_t)trigger_level << 15);
    *low_out = low;
    return PROS_APIC_OK;
}

static int apic_wait_icr_idle(const struct pros_apic_ipi_io *io,
                              uint32_t poll_limit)
{
    for (uint32_t i = 0u; i < poll_limit; ++i) {
        if ((io->read32(io->context, PROS_APIC_ICR_LOW_OFFSET) &
             PROS_APIC_ICR_DELIVERY_STATUS) == 0u)
            return PROS_APIC_OK;
        if (io->pause)
            io->pause(io->context);
    }
    return PROS_APIC_EBUSY;
}

int pros_apic_send_ipi_with_ops(
    const struct pros_apic_ipi_io *io, uint8_t destination_apic_id,
    uint8_t delivery_mode, uint8_t vector, uint8_t level_assert,
    uint8_t trigger_level, uint32_t poll_limit)
{
    uint32_t low;
    int rc;

    if (!io || !io->read32 || !io->write32 || poll_limit == 0u ||
        destination_apic_id == 0xFFu)
        return PROS_APIC_EINVAL;

    rc = pros_apic_encode_icr_low(delivery_mode, vector, level_assert,
                                  trigger_level, &low);
    if (rc != PROS_APIC_OK)
        return rc;

    /* Never overwrite an in-flight ICR transaction. A pre-send timeout
     * guarantees no ICR writes have occurred. */
    rc = apic_wait_icr_idle(io, poll_limit);
    if (rc != PROS_APIC_OK)
        return rc;

    /* xAPIC requires destination high dword before the command low dword. */
    io->write32(io->context, PROS_APIC_ICR_HIGH_OFFSET,
                (uint32_t)destination_apic_id << 24);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    io->write32(io->context, PROS_APIC_ICR_LOW_OFFSET, low);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);

    /* A post-send timeout is ambiguous: hardware may still deliver the IPI.
     * Callers must quarantine the target/resource and must not blindly retry. */
    rc = apic_wait_icr_idle(io, poll_limit);
    return rc == PROS_APIC_OK ? PROS_APIC_OK : PROS_APIC_EAMBIGUOUS;
}

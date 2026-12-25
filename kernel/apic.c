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
    if ((value & ~(PROS_APIC_BASE_ADDRESS_MASK | PROS_APIC_BASE_ENABLE |
                   PROS_APIC_BASE_X2APIC | PROS_APIC_BASE_BSP)) != 0u)
        return PROS_APIC_EFORMAT;
    decoded.physical_base = value & PROS_APIC_BASE_ADDRESS_MASK;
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
        madt->nmi_count > PROS_ACPI_MADT_MAX_NMIS ||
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
           vector != PROS_APIC_VECTOR_SYSCALL;
}

/* Only these vectors may be assigned to devices and routed by IOAPIC. */
static int apic_vector_is_allocatable(uint8_t vector)
{
    return apic_vector_is_external(vector) &&
           vector >= PROS_APIC_VECTOR_DEVICE_FIRST &&
           vector <= PROS_APIC_VECTOR_DEVICE_LAST &&
           vector != PROS_APIC_VECTOR_ERROR;
}

void pros_apic_vector_registry_init(struct pros_apic_vector_registry *registry)
{
    if (!registry)
        return;
    for (uint32_t i = 0u; i < 256u; ++i) {
        struct pros_apic_vector_slot *slot = &registry->slots[i];
        slot->owner = apic_vector_is_allocatable((uint8_t)i) ? 0u :
                      PROS_APIC_VECTOR_OWNER_RESERVED;
        slot->handler_registered = 0u;
        slot->route_active = 0u;
    }
    /* The scheduler timer has a dedicated local-LVT owner and entry ABI. */
    registry->slots[PROS_APIC_VECTOR_TIMER].owner =
        PROS_APIC_VECTOR_OWNER_LAPIC_TIMER;
}

int pros_apic_vector_allocate(struct pros_apic_vector_registry *registry,
                              uint8_t owner, uint8_t *vector_out)
{
    if (!registry || !vector_out || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;

    for (uint32_t vector = PROS_APIC_VECTOR_DEVICE_FIRST;
         vector <= PROS_APIC_VECTOR_DEVICE_LAST; ++vector) {
        struct pros_apic_vector_slot *slot = &registry->slots[vector];
        if (apic_vector_is_allocatable((uint8_t)vector) && slot->owner == 0u) {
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
    if (!registry || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;
    struct pros_apic_vector_slot *slot = &registry->slots[vector];

    /* The BSP scheduler owns exactly one fixed local timer callback. */
    if (vector == PROS_APIC_VECTOR_TIMER) {
        if (owner != PROS_APIC_VECTOR_OWNER_LAPIC_TIMER ||
            slot->owner != PROS_APIC_VECTOR_OWNER_LAPIC_TIMER ||
            slot->route_active || slot->handler_registered)
            return PROS_APIC_EINVAL;
        slot->handler_registered = 1u;
        return PROS_APIC_OK;
    }

    if (!apic_vector_is_allocatable(vector) ||
        slot->owner != owner || slot->route_active)
        return PROS_APIC_EINVAL;
    slot->handler_registered = 1u;
    return PROS_APIC_OK;
}

int pros_apic_vector_can_route(const struct pros_apic_vector_registry *registry,
                               uint8_t vector, uint8_t owner)
{
    if (!registry || !apic_vector_is_external(vector) || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;
    const struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner)
        return PROS_APIC_EINVAL;
    if (vector == PROS_APIC_VECTOR_TIMER)
        return PROS_APIC_EBUSY;
    if (!apic_vector_is_allocatable(vector))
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
    if (!registry || !apic_vector_is_allocatable(vector) || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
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
    if (!registry || !apic_vector_is_external(vector) || owner == 0u ||
        owner == PROS_APIC_VECTOR_OWNER_RESERVED)
        return PROS_APIC_EINVAL;
    /* The fixed scheduler LVT has a permanent owner, never a device release. */
    if (vector == PROS_APIC_VECTOR_TIMER)
        return PROS_APIC_EBUSY;
    if (!apic_vector_is_allocatable(vector))
        return PROS_APIC_EINVAL;
    struct pros_apic_vector_slot *slot = &registry->slots[vector];
    if (slot->owner != owner)
        return PROS_APIC_EINVAL;
    /*
     * Software deactivation is not proof that the source is masked, all CPUs
     * drained ISR/IRR, or the old handler is quiescent. Until a hardware-backed
     * retirement token exists, a handler-registered vector is never recycled.
     */
    if (slot->route_active || slot->handler_registered)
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

    if (!entry_out)
        return PROS_APIC_EINVAL;
    *entry_out = 0u;
    if (active_low > 1u || level_triggered > 1u ||
        !apic_vector_is_allocatable(vector))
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


/* Pure LAPIC timer helpers shared by hardware setup and host regression tests. */
int pros_apic_encode_lapic_timer_lvt(uint8_t vector, uint8_t periodic,
                                     uint8_t masked, uint32_t *value_out)
{
    uint32_t value;

    /* The scheduler-aware timer stub owns only the fixed LAPIC timer vector. */
    if (!value_out || periodic > 1u || masked > 1u ||
        vector != PROS_APIC_VECTOR_TIMER)
        return PROS_APIC_EINVAL;

    value = (uint32_t)vector;
    if (periodic)
        value |= 1u << 17;
    if (masked)
        value |= 1u << 16;
    *value_out = value;
    return PROS_APIC_OK;
}

int pros_apic_encode_lapic_nmi_lvt(uint16_t madt_flags, uint8_t masked,
                                   uint32_t *value_out)
{
    const uint16_t polarity = madt_flags & 0x3u;
    const uint16_t trigger = (madt_flags >> 2) & 0x3u;
    uint32_t value = 4u << 8; /* APIC delivery mode NMI. */
    if (!value_out || masked > 1u || polarity == 2u || trigger == 2u ||
        (madt_flags & 0xFFF0u) != 0u)
        return PROS_APIC_EINVAL;
    /* ACPI conforming values retain the local-APIC LINT defaults: active
     * high and edge-triggered. Only explicit active-low/level bits are set. */
    if (polarity == 3u) value |= 1u << 13;
    if (trigger == 3u) value |= 1u << 15;
    if (masked) value |= 1u << 16;
    *value_out = value;
    return PROS_APIC_OK;
}

int pros_apic_calculate_lapic_timer_count(uint32_t elapsed_counts,
                                          uint32_t reference_ticks,
                                          uint32_t reference_hz,
                                          uint32_t target_hz,
                                          uint32_t *count_out)
{
    uint64_t numerator;
    uint64_t denominator;
    uint64_t result;

    if (!count_out || elapsed_counts == 0u || reference_ticks == 0u ||
        reference_hz == 0u || target_hz == 0u ||
        reference_hz > 10000000u || target_hz > 1000000u)
        return PROS_APIC_EINVAL;

    /* elapsed_counts / (reference_ticks / reference_hz) gives the
     * LAPIC decrement rate; divide that by target_hz for one period. */
    numerator = (uint64_t)elapsed_counts * (uint64_t)reference_hz;
    denominator = (uint64_t)reference_ticks * (uint64_t)target_hz;
    if (denominator == 0u)
        return PROS_APIC_EINVAL;

    /* Round to nearest so calibration does not systematically run slow. */
    result = (numerator + denominator / 2u) / denominator;
    if (result == 0u || result > UINT32_MAX)
        return PROS_APIC_ERANGE;

    *count_out = (uint32_t)result;
    return PROS_APIC_OK;
}

/* Pure ICR encoders live in this hardware-independent module so host
 * regression tests can exercise INIT/SIPI encoding without linking MMIO,
 * MSR, or privileged-instruction backends. */
int pros_apic_encode_icr_init(uint32_t destination_apic_id,
                              uint8_t asserted,
                              uint32_t *icr_high, uint32_t *icr_low)
{
    uint32_t high, low;
    if (!icr_high || !icr_low || destination_apic_id >= 0xFFu ||
        asserted > 1u)
        return PROS_APIC_EINVAL;
    high = destination_apic_id << 24;
    low = (5u << 8) | (1u << 15) | (asserted ? (1u << 14) : 0u);
    *icr_high = high;
    *icr_low = low;
    return PROS_APIC_OK;
}

int pros_apic_encode_icr_startup(uint32_t destination_apic_id,
                                 uint8_t startup_vector,
                                 uint32_t *icr_high, uint32_t *icr_low)
{
    uint32_t high, low;
    if (!icr_high || !icr_low || destination_apic_id >= 0xFFu ||
        startup_vector == 0u)
        return PROS_APIC_EINVAL;
    high = destination_apic_id << 24;
    low = (6u << 8) | startup_vector;
    *icr_high = high;
    *icr_low = low;
    return PROS_APIC_OK;
}

int pros_apic_encode_icr_nmi(uint32_t destination_apic_id,
                             uint32_t *icr_high, uint32_t *icr_low)
{
    uint32_t high, low;
    if (!icr_high || !icr_low || destination_apic_id >= 0xFFu)
        return PROS_APIC_EINVAL;
    high = destination_apic_id << 24;
    low = 4u << 8; /* Fixed physical destination, edge-triggered NMI. */
    *icr_high = high;
    *icr_low = low;
    return PROS_APIC_OK;
}

int pros_apic_encode_icr_smp_ipi(uint32_t destination_apic_id,
                                 uint32_t *icr_high, uint32_t *icr_low)
{
    if (!icr_high || !icr_low || destination_apic_id >= 0xFFu)
        return PROS_APIC_EINVAL;
    *icr_high = destination_apic_id << 24;
    /* Fixed delivery mode (000b), physical destination, edge-triggered. */
    *icr_low = PROS_APIC_VECTOR_SMP_IPI;
    return PROS_APIC_OK;
}

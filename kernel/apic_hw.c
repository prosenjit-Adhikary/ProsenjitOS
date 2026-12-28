#include "apic.h"
#include "paging.h"

/* Implemented in the x86-64 IDT assembly module. It returns nonzero only
 * when the exact RDMSR instruction raised a recoverable #GP. */
extern int pros_apic_rdmsr_safe(uint32_t msr, uint64_t *value);
extern int pros_apic_wrmsr_safe(uint32_t msr, uint64_t value);

#define APIC_IF_FLAG (1ULL << 9)
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_ESR 0x280u
#define LAPIC_LVT_CMCI 0x2F0u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_INITIAL_COUNT 0x380u
#define LAPIC_DIVIDE_CONFIG 0x3E0u
#define LAPIC_LVT_THERMAL 0x330u
#define LAPIC_LVT_PERF 0x340u
#define LAPIC_LVT_LINT0 0x350u
#define LAPIC_LVT_LINT1 0x360u
#define LAPIC_LVT_ERROR 0x370u
#define LAPIC_SVR 0x0F0u
#define LAPIC_LVT_MASK (1u << 16)
#define IOAPIC_REGSEL 0u
#define IOAPIC_IOWIN 4u
#define IOAPIC_REDIR_BASE 0x10u
#define IOAPIC_REDIR_MASK (1u << 16)

/*
 * IOREGSEL and IOWIN form one shared hardware transaction. IF=0 prevents
 * same-CPU interrupt re-entry; this atomic lock also serializes callers on
 * different CPUs if/when AP execution is introduced. It does not by itself
 * make the higher-level BSP-only route registry SMP-enabled.
 */
static volatile uint32_t ioapic_register_lock;

static void ioapic_register_lock_acquire(void)
{
    while (__atomic_exchange_n(&ioapic_register_lock, 1u,
                               __ATOMIC_ACQUIRE) != 0u)
        __asm__ volatile ("pause" ::: "memory");
}

static void ioapic_register_lock_release(void)
{
    __atomic_store_n(&ioapic_register_lock, 0u, __ATOMIC_RELEASE);
}

static int interrupts_disabled(void)
{
    uint64_t flags;
    __asm__ volatile ("pushfq; popq %0" : "=r"(flags));
    return (flags & APIC_IF_FLAG) == 0u;
}

static uint32_t ioapic_read_register(volatile uint32_t *registers,
                                     uint8_t index)
{
    registers[IOAPIC_REGSEL] = index;
    __asm__ volatile ("" ::: "memory");
    return registers[IOAPIC_IOWIN];
}

static void ioapic_write_register(volatile uint32_t *registers,
                                  uint8_t index, uint32_t value)
{
    registers[IOAPIC_REGSEL] = index;
    __asm__ volatile ("" ::: "memory");
    registers[IOAPIC_IOWIN] = value;
    __asm__ volatile ("" ::: "memory");
}

int pros_apic_read_base_msr(uint8_t has_msr, uint8_t has_apic,
                            uint64_t *value)
{
    uint64_t raw = 0u;

    if (!value)
        return PROS_APIC_EINVAL;
    if (!has_msr || !has_apic)
        return PROS_APIC_EUNSUPPORTED;
    if (pros_apic_rdmsr_safe(0x1Bu, &raw) != 0)
        return PROS_APIC_EUNSUPPORTED;

    *value = raw;
    return PROS_APIC_OK;
}

static volatile uint32_t lapic_icr_transaction_lock;

static int lapic_icr_lock_acquire(void)
{
    for (uint32_t i = 0u; i < PROS_APIC_ICR_POLL_LIMIT; ++i) {
        uint32_t expected = 0u;
        if (__atomic_compare_exchange_n(&lapic_icr_transaction_lock,
                                        &expected, 1u, 0,
                                        __ATOMIC_ACQUIRE, __ATOMIC_RELAXED))
            return PROS_APIC_OK;
        __asm__ volatile ("pause" ::: "memory");
    }
    return PROS_APIC_EBUSY;
}

static void lapic_icr_lock_release(void)
{
    __atomic_store_n(&lapic_icr_transaction_lock, 0u, __ATOMIC_RELEASE);
}

static uint32_t lapic_ipi_read32(void *context, uint32_t offset)
{
    volatile uint32_t *registers = (volatile uint32_t *)context;
    return registers[offset / sizeof(uint32_t)];
}

static void lapic_ipi_write32(void *context, uint32_t offset, uint32_t value)
{
    volatile uint32_t *registers = (volatile uint32_t *)context;
    registers[offset / sizeof(uint32_t)] = value;
    __asm__ volatile ("" ::: "memory");
}

static void lapic_ipi_pause(void *context)
{
    (void)context;
    __asm__ volatile ("pause" ::: "memory");
}

int pros_apic_probe_lapic(uint8_t has_msr, uint8_t has_apic,
                          uint8_t physical_address_bits,
                          uint8_t expected_bsp_apic_id,
                          uint64_t madt_lapic_address,
                          struct pros_apic_lapic_probe *out)
{
    struct pros_apic_base_info base;
    struct pros_apic_lapic_info info;
    uint64_t raw_base = 0u;
    uint64_t mapped = 0u;
    volatile uint32_t *registers;
    int rc;

    if (!out)
        return PROS_APIC_EINVAL;
    out->physical_address = 0u;
    out->virtual_address = 0u;
    out->info.apic_id = 0u;
    out->info.version = 0u;
    out->info.max_lvt_entry = 0u;

    if (!interrupts_disabled())
        return PROS_APIC_EBUSY;

    rc = pros_apic_read_base_msr(has_msr, has_apic, &raw_base);
    if (rc != PROS_APIC_OK)
        return rc;
    rc = pros_apic_decode_base_msr(raw_base, has_msr, has_apic,
                                   physical_address_bits, &base);
    if (rc != PROS_APIC_OK)
        return rc;
    if (!base.globally_enabled || base.x2apic_enabled || !base.is_bsp)
        return PROS_APIC_EUNSUPPORTED;

    if (paging_map_mmio_region(base.physical_base, 0x1000u, &mapped) != 0 ||
        mapped == 0u)
        return PROS_APIC_ERANGE;

    registers = (volatile uint32_t *)(uintptr_t)mapped;
    __asm__ volatile ("mfence" ::: "memory");
    rc = pros_apic_decode_lapic_registers(
        registers[0x020u / 4u], registers[0x030u / 4u], &info);
    if (rc == PROS_APIC_OK)
        rc = pros_apic_validate_lapic_admission(
            &base, madt_lapic_address, expected_bsp_apic_id, &info);
    if (rc != PROS_APIC_OK) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        return rc;
    }

    out->physical_address = base.physical_base;
    out->virtual_address = mapped;
    out->info = info;
    return PROS_APIC_OK;
}

void pros_apic_unmap_lapic(struct pros_apic_lapic_probe *probe)
{
    if (!probe || probe->virtual_address == 0u)
        return;
    paging_unmap_mmio_region(probe->virtual_address, 0x1000u);
    probe->physical_address = 0u;
    probe->virtual_address = 0u;
    probe->info.apic_id = 0u;
    probe->info.version = 0u;
    probe->info.max_lvt_entry = 0u;
}

int pros_apic_send_ipi(const struct pros_apic_lapic_probe *probe,
                       uint8_t destination_apic_id, uint8_t delivery_mode,
                       uint8_t vector, uint8_t level_assert,
                       uint8_t trigger_level)
{
    struct pros_apic_ipi_io io;
    int rc;

    if (!probe || probe->physical_address == 0u ||
        (probe->physical_address & 0xFFFu) != 0u ||
        probe->virtual_address == 0u || probe->info.version == 0u)
        return PROS_APIC_EINVAL;
    if (!interrupts_disabled())
        return PROS_APIC_EBUSY;

    io.context = (void *)(uintptr_t)probe->virtual_address;
    io.read32 = lapic_ipi_read32;
    io.write32 = lapic_ipi_write32;
    io.pause = lapic_ipi_pause;

    /* ICR high/low is one shared hardware transaction. No NMI handler may
     * call this API; all normal callers enter with local maskable IRQs off. */
    rc = lapic_icr_lock_acquire();
    if (rc != PROS_APIC_OK)
        return rc;
    rc = pros_apic_send_ipi_with_ops(
        &io, destination_apic_id, delivery_mode, vector, level_assert,
        trigger_level, PROS_APIC_ICR_POLL_LIMIT);
    lapic_icr_lock_release();
    return rc;
}


int pros_apic_write_base_msr(uint64_t value)
{
    (void)value;

    /* IF=0 is necessary but not sufficient: this branch has no authoritative
     * AP-online/early-boot phase gate yet. BSP remains set after AP startup,
     * so checking IA32_APIC_BASE.BSP cannot prove that no AP is executing.
     * Keep hardware writes disabled until the SMP lifecycle publishes a
     * trustworthy pre-AP admission token. */
    if (!interrupts_disabled())
        return PROS_APIC_EBUSY;
    return PROS_APIC_EUNSUPPORTED;
}

void pros_apic_lapic_disable_delivery(volatile uint32_t *registers,
                                      uint8_t max_lvt_entry)
{
    if (!registers || !interrupts_disabled())
        return;

    registers[LAPIC_SVR / 4u] &= ~(1u << 8);
    registers[LAPIC_LVT_TIMER / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 1u)
        registers[LAPIC_LVT_THERMAL / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 2u)
        registers[LAPIC_LVT_PERF / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 3u)
        registers[LAPIC_LVT_LINT0 / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 4u)
        registers[LAPIC_LVT_LINT1 / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 5u)
        registers[LAPIC_LVT_ERROR / 4u] = LAPIC_LVT_MASK;
    if (max_lvt_entry >= 6u)
        registers[LAPIC_LVT_CMCI / 4u] = LAPIC_LVT_MASK;
    __asm__ volatile ("mfence" ::: "memory");
}

int pros_apic_lapic_timer_start_periodic(
    volatile uint32_t *registers, uint8_t max_lvt_entry,
    uint32_t initial_count)
{
    uint32_t svr, lvt_value, divide_value;
    int rc;

    if (!registers || max_lvt_entry < 1u || max_lvt_entry > 6u ||
        initial_count == 0u)
        return PROS_APIC_EINVAL;
    if (!interrupts_disabled())
        return PROS_APIC_EBUSY;

    rc = pros_apic_encode_lapic_timer_periodic(
        PROS_APIC_VECTOR_LAPIC_TIMER, initial_count,
        &lvt_value, &divide_value);
    if (rc != PROS_APIC_OK)
        return rc;

    svr = registers[LAPIC_SVR / 4u];
    if ((svr & (1u << 8)) != 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_MASK) == 0u)
        return PROS_APIC_EBUSY;

    registers[LAPIC_INITIAL_COUNT / 4u] = 0u;
    registers[LAPIC_DIVIDE_CONFIG / 4u] = divide_value;
    registers[LAPIC_LVT_TIMER / 4u] = lvt_value;
    registers[LAPIC_INITIAL_COUNT / 4u] = initial_count;
    __asm__ volatile ("mfence" ::: "memory");

    registers[LAPIC_SVR / 4u] = svr | (1u << 8);
    __asm__ volatile ("mfence" ::: "memory");

    if ((registers[LAPIC_SVR / 4u] & (1u << 8)) == 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_MASK) != 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & 0xFFu) !=
            PROS_APIC_VECTOR_LAPIC_TIMER ||
        (registers[LAPIC_LVT_TIMER / 4u] & (3u << 17)) != (1u << 17) ||
        (registers[LAPIC_DIVIDE_CONFIG / 4u] & 0xBu) != divide_value) {
        pros_apic_lapic_disable_delivery(registers, max_lvt_entry);
        return PROS_APIC_EBUSY;
    }
    return PROS_APIC_OK;
}

int pros_apic_lapic_timer_start(volatile uint32_t *registers,
                                uint8_t max_lvt_entry,
                                uint32_t initial_count)
{
    uint32_t svr, lvt_value, divide_value;
    int rc;

    if (!registers || max_lvt_entry < 1u || max_lvt_entry > 6u ||
        initial_count == 0u)
        return PROS_APIC_EINVAL;
    if (!interrupts_disabled())
        return PROS_APIC_EBUSY;

    rc = pros_apic_encode_lapic_timer(
        PROS_APIC_VECTOR_LAPIC_TIMER, initial_count,
        &lvt_value, &divide_value);
    if (rc != PROS_APIC_OK)
        return rc;

    svr = registers[LAPIC_SVR / 4u];
    /* This diagnostic is the only transition from disabled delivery. */
    if ((svr & (1u << 8)) != 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_MASK) == 0u)
        return PROS_APIC_EBUSY;

    registers[LAPIC_INITIAL_COUNT / 4u] = 0u;
    registers[LAPIC_DIVIDE_CONFIG / 4u] = divide_value;
    registers[LAPIC_LVT_TIMER / 4u] = lvt_value;
    registers[LAPIC_INITIAL_COUNT / 4u] = initial_count;
    __asm__ volatile ("mfence" ::: "memory");

    /* Preserve the configured spurious vector; only enable SW delivery. */
    registers[LAPIC_SVR / 4u] = svr | (1u << 8);
    __asm__ volatile ("mfence" ::: "memory");

    if ((registers[LAPIC_SVR / 4u] & (1u << 8)) == 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_MASK) != 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & 0xFFu) !=
            PROS_APIC_VECTOR_LAPIC_TIMER ||
        (registers[LAPIC_LVT_TIMER / 4u] & (3u << 17)) != 0u ||
        (registers[LAPIC_DIVIDE_CONFIG / 4u] & 0xBu) != divide_value) {
        pros_apic_lapic_disable_delivery(registers, max_lvt_entry);
        return PROS_APIC_EBUSY;
    }
    return PROS_APIC_OK;
}

int pros_apic_lapic_initialize(volatile uint32_t *registers,
                               uint8_t max_lvt_entry,
                               uint8_t spurious_vector,
                               uint8_t error_vector)
{
    uint32_t svr;

    if (!registers || !interrupts_disabled() ||
        spurious_vector != PROS_APIC_VECTOR_SPURIOUS ||
        error_vector != PROS_APIC_VECTOR_ERROR)
        return PROS_APIC_EINVAL;
    /* Disable software delivery first. On any later readback failure, the
     * legacy PIC/PIT remains usable and the LAPIC cannot inject interrupts. */
    svr = registers[LAPIC_SVR / 4u];
    registers[LAPIC_SVR / 4u] = svr & ~(1u << 8);
    __asm__ volatile ("mfence" ::: "memory");

    /* The supported register map currently covers architectural LVT 0..6.
     * Refuse unknown extended LVT layouts rather than leave an unmasked
     * source active with no registered handler. */
    if (max_lvt_entry < 5u || max_lvt_entry > 6u)
        return PROS_APIC_EUNSUPPORTED;

    registers[LAPIC_TPR / 4u] = 0u;
    registers[LAPIC_LVT_TIMER / 4u] = LAPIC_LVT_MASK;
    registers[LAPIC_LVT_THERMAL / 4u] = LAPIC_LVT_MASK;
    registers[LAPIC_LVT_PERF / 4u] = LAPIC_LVT_MASK;
    registers[LAPIC_LVT_LINT0 / 4u] = LAPIC_LVT_MASK;
    registers[LAPIC_LVT_LINT1 / 4u] = LAPIC_LVT_MASK;
    registers[LAPIC_LVT_ERROR / 4u] =
        LAPIC_LVT_MASK | (uint32_t)error_vector;
    if (max_lvt_entry >= 6u)
        registers[LAPIC_LVT_CMCI / 4u] = LAPIC_LVT_MASK;

    if (registers[LAPIC_TPR / 4u] != 0u ||
        (registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_MASK) == 0u ||
        (registers[LAPIC_LVT_THERMAL / 4u] & LAPIC_LVT_MASK) == 0u ||
        (registers[LAPIC_LVT_PERF / 4u] & LAPIC_LVT_MASK) == 0u ||
        (registers[LAPIC_LVT_LINT0 / 4u] & LAPIC_LVT_MASK) == 0u ||
        (registers[LAPIC_LVT_LINT1 / 4u] & LAPIC_LVT_MASK) == 0u ||
        (registers[LAPIC_LVT_ERROR / 4u] &
         (LAPIC_LVT_MASK | 0xFFu)) !=
        (LAPIC_LVT_MASK | (uint32_t)error_vector) ||
        (max_lvt_entry >= 6u &&
         (registers[LAPIC_LVT_CMCI / 4u] & LAPIC_LVT_MASK) == 0u))
        return PROS_APIC_EBUSY;

    /* Clear stale error status while software delivery remains disabled.
     * The kernel has not installed IDT handlers for the APIC spurious/error
     * vectors yet, so this stage must never set SVR.SW_ENABLE. */
    (void)registers[LAPIC_ESR / 4u];
    registers[LAPIC_ESR / 4u] = 0u;
    (void)registers[LAPIC_ESR / 4u];

    /* Program the future spurious vector but explicitly preserve SW_ENABLE=0. */
    svr = (svr & ~0x1FFu) | (uint32_t)spurious_vector;
    registers[LAPIC_SVR / 4u] = svr & ~(1u << 8);
    __asm__ volatile ("mfence" ::: "memory");
    svr = registers[LAPIC_SVR / 4u];
    if ((svr & (1u << 8)) != 0u ||
        (svr & 0xFFu) != (uint32_t)spurious_vector) {
        registers[LAPIC_SVR / 4u] = svr & ~(1u << 8);
        __asm__ volatile ("mfence" ::: "memory");
        return PROS_APIC_EBUSY;
    }
    return PROS_APIC_OK;
}

void pros_apic_lapic_eoi(volatile uint32_t *registers)
{
    if (!registers)
        return;
    __asm__ volatile ("" ::: "memory");
    registers[LAPIC_EOI / 4u] = 0u;
    __asm__ volatile ("mfence" ::: "memory");
}

uint32_t pros_apic_lapic_read_clear_esr(volatile uint32_t *registers)
{
    uint32_t status;
    if (!registers)
        return 0u;
    status = registers[LAPIC_ESR / 4u];
    registers[LAPIC_ESR / 4u] = 0u;
    (void)registers[LAPIC_ESR / 4u];
    __asm__ volatile ("mfence" ::: "memory");
    return status;
}

int pros_apic_ioapic_mask_all(struct pros_apic_ioapic_probe *probe)
{
    volatile uint32_t *registers;
    uint32_t failures = 0u;

    if (!probe || !probe->virtual_address ||
        probe->redirection_count == 0u ||
        probe->redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS ||
        !interrupts_disabled())
        return PROS_APIC_EINVAL;

    registers = (volatile uint32_t *)(uintptr_t)probe->virtual_address;
    ioapic_register_lock_acquire();
    for (uint32_t pin = 0u; pin < probe->redirection_count; ++pin) {
        uint8_t low_index = (uint8_t)(IOAPIC_REDIR_BASE + (pin * 2u));
        uint32_t low = ioapic_read_register(registers, low_index);
        ioapic_write_register(registers, low_index, low | IOAPIC_REDIR_MASK);
        if ((ioapic_read_register(registers, low_index) &
             IOAPIC_REDIR_MASK) == 0u)
            ++failures;
    }
    ioapic_register_lock_release();
    return failures == 0u ? PROS_APIC_OK : PROS_APIC_EBUSY;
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
        ioapic_register_lock_acquire();
        __asm__ volatile ("" ::: "memory");
        registers[0] = 0u; /* IOREGSEL: IOAPIC ID register. */
        id_register = registers[4]; /* IOWIN at offset 0x10. */
        registers[0] = 1u; /* IOREGSEL: IOAPIC version register. */
        version_register = registers[4];
        __asm__ volatile ("" ::: "memory");
        ioapic_register_lock_release();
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
    if (out->redirection_count == 0u || out->redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS) {
        paging_unmap_mmio_region(mapped, 0x1000u);
        out->virtual_address = 0u;
        out->version = 0u;
        out->redirection_count = 0u;
        return PROS_APIC_ERANGE;
    }
    return PROS_APIC_OK;
}


int pros_apic_ioapic_program_masked(
    struct pros_apic_ioapic_probe *probe, uint32_t pin, uint8_t vector,
    uint8_t destination_apic_id, uint8_t active_low, uint8_t level_triggered)
{
    volatile uint32_t *registers;
    uint64_t entry;
    uint32_t expected_low;
    uint32_t expected_high;
    uint32_t current_low;
    uint32_t read_low;
    uint32_t read_high;
    uint8_t low_index;
    uint8_t high_index;
    int rc;

    if (!probe || !probe->virtual_address ||
        pin >= probe->redirection_count ||
        probe->redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS ||
        !interrupts_disabled())
        return PROS_APIC_EINVAL;

    rc = pros_apic_build_masked_redirection(vector, destination_apic_id,
                                            active_low, level_triggered,
                                            &entry);
    if (rc != PROS_APIC_OK)
        return rc;

    low_index = (uint8_t)(IOAPIC_REDIR_BASE + pin * 2u);
    high_index = (uint8_t)(low_index + 1u);
    registers = (volatile uint32_t *)(uintptr_t)probe->virtual_address;

    /* First mask the existing route. Do not expose a partially programmed
     * destination/vector while the selector/window pair is being updated. */
    ioapic_register_lock_acquire();
    current_low = ioapic_read_register(registers, low_index);
    ioapic_write_register(registers, low_index,
                          current_low | IOAPIC_REDIR_MASK);
    if ((ioapic_read_register(registers, low_index) &
         IOAPIC_REDIR_MASK) == 0u) {
        ioapic_register_lock_release();
        return PROS_APIC_EBUSY;
    }

    expected_high = (uint32_t)(entry >> 32);
    expected_low = (uint32_t)entry;
    ioapic_write_register(registers, high_index, expected_high);
    ioapic_write_register(registers, low_index, expected_low);

    read_low = ioapic_read_register(registers, low_index);
    read_high = ioapic_read_register(registers, high_index);
    /* Verify fixed delivery + physical destination as well as vector,
     * polarity, trigger, mask, and the complete destination field. Ignore
     * only the architecturally read-only delivery-status/remote-IRR bits. */
    if ((read_low & 0x0001AFFFu) != expected_low ||
        (read_low & 0xFFFE0000u) != 0u ||
        read_high != expected_high) {
        /* Best-effort fail-closed rollback: keep the selected entry masked. */
        ioapic_write_register(registers, low_index,
                              read_low | IOAPIC_REDIR_MASK);
        ioapic_register_lock_release();
        return PROS_APIC_EBUSY;
    }
    ioapic_register_lock_release();
    return PROS_APIC_OK;
}


int pros_apic_ioapic_set_mask(struct pros_apic_ioapic_probe *probe,
                              uint32_t pin, uint8_t masked)
{
    volatile uint32_t *registers;
    uint8_t low_index;
    uint32_t low;
    uint32_t readback;

    if (masked > 1u)
        return PROS_APIC_EINVAL;
    /* No IDT-handler/route-owner admission token exists yet. Keep this
     * hardware API mask-only until route activation is tied to that registry. */
    if (!masked)
        return PROS_APIC_EUNSUPPORTED;
    if (!probe || !probe->virtual_address ||
        pin >= probe->redirection_count ||
        probe->redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS ||
        !interrupts_disabled())
        return PROS_APIC_EINVAL;

    low_index = (uint8_t)(IOAPIC_REDIR_BASE + pin * 2u);
    registers = (volatile uint32_t *)(uintptr_t)probe->virtual_address;
    ioapic_register_lock_acquire();
    low = ioapic_read_register(registers, low_index);
    low |= IOAPIC_REDIR_MASK;
    ioapic_write_register(registers, low_index, low);
    readback = ioapic_read_register(registers, low_index);
    ioapic_register_lock_release();
    if (((readback & IOAPIC_REDIR_MASK) != 0u) != (masked != 0u))
        return PROS_APIC_EBUSY;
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

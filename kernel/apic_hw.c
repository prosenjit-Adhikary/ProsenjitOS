#include "apic.h"
#include "paging.h"

/* Implemented in the x86-64 IDT assembly module. It returns nonzero only
 * when the exact RDMSR instruction raised a recoverable #GP. */
extern int pros_apic_rdmsr_safe(uint64_t *value);
extern int pros_apic_wrmsr_safe(uint64_t value);

#define APIC_IF_FLAG (1ULL << 9)
#define LAPIC_TPR 0x080u
#define LAPIC_EOI 0x0B0u
#define LAPIC_ESR 0x280u
#define LAPIC_LVT_CMCI 0x2F0u
#define LAPIC_LVT_TIMER 0x320u
#define LAPIC_TIMER_INITIAL_COUNT 0x380u
#define LAPIC_TIMER_CURRENT_COUNT 0x390u
#define LAPIC_TIMER_DIVIDE_CONFIG 0x3E0u
#define LAPIC_LVT_TIMER_PERIODIC (1u << 17)
#define LAPIC_LVT_TIMER_MASK (1u << 16)
#define LAPIC_LVT_DELIVERY_MODE_MASK (7u << 8)
#define LAPIC_LVT_DELIVERY_EXTINT (7u << 8)
#define LAPIC_LVT_THERMAL 0x330u
#define LAPIC_LVT_PERF 0x340u
#define LAPIC_LVT_LINT0 0x350u
#define LAPIC_LVT_LINT1 0x360u
#define LAPIC_ICR_LOW 0x300u
#define LAPIC_ICR_HIGH 0x310u
#define LAPIC_ICR_DELIVERY_STATUS (1u << 12)
#define LAPIC_ICR_DELIVERY_NMI (4u << 8)
#define LAPIC_ICR_SHORTHAND_SELF (1u << 18)
#define LAPIC_ICR_DELIVERY_INIT (5u << 8)
#define LAPIC_ICR_DELIVERY_STARTUP (6u << 8)
#define LAPIC_ICR_LEVEL_ASSERT (1u << 14)
#define LAPIC_ICR_TRIGGER_LEVEL (1u << 15)
#define LAPIC_ICR_DESTINATION_SHIFT 24u
#define LAPIC_ICR_COMMAND_READBACK_MASK ((7u << 8) | (1u << 14) | \
                                         (1u << 15) | 0xFFu)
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
    if (pros_apic_rdmsr_safe(&raw) != 0)
        return PROS_APIC_EUNSUPPORTED;

    *value = raw;
    return PROS_APIC_OK;
}


int pros_apic_write_base_msr(uint64_t value)
{
    uint64_t current = 0u;
    int rc;

    if (pros_apic_rdmsr_safe(&current) != 0)
        return PROS_APIC_EUNSUPPORTED;
    rc = pros_apic_validate_base_msr_write(current, value);
    if (rc != PROS_APIC_OK)
        return rc;
    return pros_apic_wrmsr_safe(value) == 0 ?
           PROS_APIC_OK : PROS_APIC_EUNSUPPORTED;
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

    /* Clear stale error status before software delivery is re-enabled. */
    (void)registers[LAPIC_ESR / 4u];
    registers[LAPIC_ESR / 4u] = 0u;
    (void)registers[LAPIC_ESR / 4u];

    __asm__ volatile ("mfence" ::: "memory");
    registers[LAPIC_SVR / 4u] = (1u << 8) | (uint32_t)spurious_vector;
    __asm__ volatile ("mfence" ::: "memory");
    svr = registers[LAPIC_SVR / 4u];
    if ((svr & ((1u << 8) | 0xFFu)) !=
        ((1u << 8) | (uint32_t)spurious_vector)) {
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

    if (!probe || !probe->virtual_address ||
        pin >= probe->redirection_count ||
        probe->redirection_count > PROS_APIC_IOAPIC_MAX_REDIRECTIONS ||
        masked > 1u || !interrupts_disabled())
        return PROS_APIC_EINVAL;

    low_index = (uint8_t)(IOAPIC_REDIR_BASE + pin * 2u);
    registers = (volatile uint32_t *)(uintptr_t)probe->virtual_address;
    ioapic_register_lock_acquire();
    low = ioapic_read_register(registers, low_index);
    if (masked)
        low |= IOAPIC_REDIR_MASK;
    else
        low &= ~IOAPIC_REDIR_MASK;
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


/*
 * Configure the BSP local timer in a fail-closed state. This function never
 * unmasks delivery: callers must first install the vector handler and then
 * explicitly call pros_apic_lapic_timer_set_mask(..., 0).
 */
int pros_apic_lapic_timer_configure(volatile uint32_t *registers,
                                    uint8_t vector, uint8_t periodic,
                                    uint8_t divide_encoding,
                                    uint32_t initial_count)
{
    uint32_t lvt = 0u;
    uint32_t divide_value;
    int rc;

    if (!registers || !interrupts_disabled() || initial_count == 0u ||
        divide_encoding > 7u)
        return PROS_APIC_EINVAL;

    rc = pros_apic_encode_lapic_timer_lvt(vector, periodic, 1u, &lvt);
    if (rc != PROS_APIC_OK)
        return rc;

    /* Intel DIVIDE_CONFIG encodings occupy bits 3 and 1:0, not bits 2:0. */
    divide_value = (uint32_t)(divide_encoding & 0x3u) |
                   ((uint32_t)(divide_encoding & 0x4u) << 1);

    registers[LAPIC_LVT_TIMER / 4u] = lvt;
    registers[LAPIC_TIMER_DIVIDE_CONFIG / 4u] = divide_value;
    registers[LAPIC_TIMER_INITIAL_COUNT / 4u] = initial_count;
    __asm__ volatile ("mfence" ::: "memory");

    if (registers[LAPIC_LVT_TIMER / 4u] != lvt ||
        (registers[LAPIC_TIMER_DIVIDE_CONFIG / 4u] & 0xBu) != divide_value ||
        registers[LAPIC_TIMER_INITIAL_COUNT / 4u] != initial_count) {
        /* Leave delivery masked and stop the counter after any bad readback. */
        registers[LAPIC_LVT_TIMER / 4u] |= LAPIC_LVT_TIMER_MASK;
        registers[LAPIC_TIMER_INITIAL_COUNT / 4u] = 0u;
        __asm__ volatile ("mfence" ::: "memory");
        return PROS_APIC_EBUSY;
    }

    return PROS_APIC_OK;
}

int pros_apic_lapic_timer_set_mask(volatile uint32_t *registers,
                                   uint8_t masked)
{
    uint32_t lvt;
    uint8_t vector;

    if (!registers || !interrupts_disabled() || masked > 1u)
        return PROS_APIC_EINVAL;

    lvt = registers[LAPIC_LVT_TIMER / 4u];
    vector = (uint8_t)(lvt & 0xFFu);
    if (pros_apic_encode_lapic_timer_lvt(vector, 0u, 0u, &lvt) !=
        PROS_APIC_OK)
        return PROS_APIC_EFORMAT;

    if (!masked && registers[LAPIC_TIMER_INITIAL_COUNT / 4u] == 0u)
        return PROS_APIC_EBUSY;

    lvt = registers[LAPIC_LVT_TIMER / 4u];
    if (masked)
        lvt |= LAPIC_LVT_TIMER_MASK;
    else
        lvt &= ~LAPIC_LVT_TIMER_MASK;
    registers[LAPIC_LVT_TIMER / 4u] = lvt;
    __asm__ volatile ("mfence" ::: "memory");

    if (((registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_TIMER_MASK) != 0u) !=
        (masked != 0u))
        return PROS_APIC_EBUSY;
    return PROS_APIC_OK;
}

int pros_apic_lapic_timer_stop(volatile uint32_t *registers)
{
    uint32_t lvt;

    if (!registers || !interrupts_disabled())
        return PROS_APIC_EINVAL;
    lvt = registers[LAPIC_LVT_TIMER / 4u] | LAPIC_LVT_TIMER_MASK;
    registers[LAPIC_LVT_TIMER / 4u] = lvt;
    registers[LAPIC_TIMER_INITIAL_COUNT / 4u] = 0u;
    __asm__ volatile ("mfence" ::: "memory");

    if ((registers[LAPIC_LVT_TIMER / 4u] & LAPIC_LVT_TIMER_MASK) == 0u ||
        registers[LAPIC_TIMER_INITIAL_COUNT / 4u] != 0u)
        return PROS_APIC_EBUSY;
    return PROS_APIC_OK;
}

uint32_t pros_apic_lapic_timer_current_count(volatile uint32_t *registers)
{
    if (!registers)
        return 0u;
    __asm__ volatile ("" ::: "memory");
    return registers[LAPIC_TIMER_CURRENT_COUNT / 4u];
}


int pros_apic_encode_icr_init(uint32_t destination_apic_id,
                              uint8_t asserted,
                              uint32_t *icr_high, uint32_t *icr_low)
{
    uint32_t high, low;
    if (!icr_high || !icr_low || destination_apic_id >= 0xFFu ||
        asserted > 1u)
        return PROS_APIC_EINVAL;
    high = destination_apic_id << LAPIC_ICR_DESTINATION_SHIFT;
    low = LAPIC_ICR_DELIVERY_INIT | LAPIC_ICR_TRIGGER_LEVEL |
          (asserted ? LAPIC_ICR_LEVEL_ASSERT : 0u);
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
    high = destination_apic_id << LAPIC_ICR_DESTINATION_SHIFT;
    low = LAPIC_ICR_DELIVERY_STARTUP | startup_vector;
    *icr_high = high;
    *icr_low = low;
    return PROS_APIC_OK;
}

static int lapic_wait_icr_idle(volatile uint32_t *registers,
                               uint32_t *spin_budget)
{
    if (!registers || !spin_budget)
        return 0;
    while (*spin_budget != 0u) {
        if ((registers[LAPIC_ICR_LOW / 4u] &
             LAPIC_ICR_DELIVERY_STATUS) == 0u)
            return 1;
        --*spin_budget;
        __asm__ volatile ("pause" ::: "memory");
    }
    return 0;
}

static int lapic_send_physical_icr(volatile uint32_t *registers,
                                   uint32_t destination_apic_id,
                                   uint32_t command,
                                   uint32_t spin_budget)
{
    uint32_t high, readback;
    uint32_t remaining = spin_budget;
    int command_matches;

    if (!registers || spin_budget == 0u || !interrupts_disabled() ||
        destination_apic_id >= 0xFFu)
        return PROS_APIC_EINVAL;
    if (!lapic_wait_icr_idle(registers, &remaining))
        return PROS_APIC_EBUSY;

    high = destination_apic_id << LAPIC_ICR_DESTINATION_SHIFT;
    registers[LAPIC_ICR_HIGH / 4u] = high;
    __asm__ volatile ("mfence" ::: "memory");
    registers[LAPIC_ICR_LOW / 4u] = command;
    __asm__ volatile ("mfence" ::: "memory");

    readback = registers[LAPIC_ICR_LOW / 4u];
    command_matches =
        (readback & LAPIC_ICR_COMMAND_READBACK_MASK) ==
        (command & LAPIC_ICR_COMMAND_READBACK_MASK);
    if (!lapic_wait_icr_idle(registers, &remaining))
        return PROS_APIC_EBUSY;
    if (registers[LAPIC_ICR_HIGH / 4u] != high || !command_matches)
        return PROS_APIC_EBUSY;
    return PROS_APIC_OK;
}

int pros_apic_lapic_send_init(volatile uint32_t *registers,
                              uint32_t destination_apic_id,
                              uint8_t asserted, uint32_t spin_budget)
{
    uint32_t high, low;
    int rc = pros_apic_encode_icr_init(destination_apic_id, asserted,
                                       &high, &low);
    (void)high;
    if (rc != PROS_APIC_OK)
        return rc;
    return lapic_send_physical_icr(registers, destination_apic_id,
                                   low, spin_budget);
}

int pros_apic_lapic_send_startup(volatile uint32_t *registers,
                                 uint32_t destination_apic_id,
                                 uint8_t startup_vector,
                                 uint32_t spin_budget)
{
    uint32_t high, low;
    int rc = pros_apic_encode_icr_startup(destination_apic_id,
                                          startup_vector, &high, &low);
    (void)high;
    if (rc != PROS_APIC_OK)
        return rc;
    return lapic_send_physical_icr(registers, destination_apic_id,
                                   low, spin_budget);
}

int pros_apic_lapic_send_nmi_self(volatile uint32_t *registers,
                                  uint32_t spin_budget)
{
    const uint32_t command = LAPIC_ICR_DELIVERY_NMI |
                             LAPIC_ICR_SHORTHAND_SELF;
    uint32_t readback;
    if (!registers || spin_budget == 0u || !interrupts_disabled())
        return PROS_APIC_EINVAL;
    if ((registers[LAPIC_ICR_LOW / 4u] & LAPIC_ICR_DELIVERY_STATUS) != 0u)
        return PROS_APIC_EBUSY;
    /* Self shorthand ignores the destination field; keep ICR high clear. */
    registers[LAPIC_ICR_HIGH / 4u] = 0u;
    __asm__ volatile ("mfence" ::: "memory");
    registers[LAPIC_ICR_LOW / 4u] = command;
    __asm__ volatile ("mfence" ::: "memory");
    readback = registers[LAPIC_ICR_LOW / 4u];
    if ((readback & ((7u << 8) | (3u << 18))) != command)
        return PROS_APIC_EBUSY;
    while (spin_budget-- != 0u) {
        if ((registers[LAPIC_ICR_LOW / 4u] &
             LAPIC_ICR_DELIVERY_STATUS) == 0u)
            return PROS_APIC_OK;
        __asm__ volatile ("pause" ::: "memory");
    }
    return PROS_APIC_EBUSY;
}

int pros_apic_lapic_lint_nmi_configure(volatile uint32_t *registers,
                                       uint8_t lint, uint16_t madt_flags,
                                       uint8_t masked)
{
    const uint32_t offset = lint == 0u ? LAPIC_LVT_LINT0 : LAPIC_LVT_LINT1;
    const uint32_t verify_mask = LAPIC_LVT_DELIVERY_MODE_MASK | (1u << 11) |
        LAPIC_LVT_MASK | 0xFFu | (1u << 13) | (1u << 15) | 0xFFFE0000u;
    uint32_t value, readback;
    int rc;
    if (!registers || lint > 1u || masked > 1u || !interrupts_disabled())
        return PROS_APIC_EINVAL;
    rc = pros_apic_encode_lapic_nmi_lvt(madt_flags, masked, &value);
    if (rc != PROS_APIC_OK)
        return rc;
    /* NMI is local, has no vector, and does not require an EOI. Reserved
     * writable bits are zero; read-only status bits 12 and 14 are ignored. */
    registers[offset / 4u] = value;
    __asm__ volatile ("mfence" ::: "memory");
    readback = registers[offset / 4u];
    if ((readback & verify_mask) != value) {
        registers[offset / 4u] = LAPIC_LVT_MASK;
        __asm__ volatile ("mfence" ::: "memory");
        return PROS_APIC_EBUSY;
    }
    return PROS_APIC_OK;
}

int pros_apic_lapic_lint0_set_extint(volatile uint32_t *registers)
{
    uint32_t value = LAPIC_LVT_DELIVERY_EXTINT;
    uint32_t readback;

    if (!registers || !interrupts_disabled())
        return PROS_APIC_EINVAL;

    /* ExtINT forwards the 8259 vector through LINT0. Preserve no stale NMI,
     * polarity, trigger, or mask configuration from firmware. */
    registers[LAPIC_LVT_LINT0 / 4u] = value;
    __asm__ volatile ("mfence" ::: "memory");
    readback = registers[LAPIC_LVT_LINT0 / 4u];

    if ((readback & (LAPIC_LVT_DELIVERY_MODE_MASK | LAPIC_LVT_MASK |
                     0xFFu | (1u << 13) | (1u << 15))) != value) {
        registers[LAPIC_LVT_LINT0 / 4u] = LAPIC_LVT_MASK;
        __asm__ volatile ("mfence" ::: "memory");
        return PROS_APIC_EBUSY;
    }
    return PROS_APIC_OK;
}

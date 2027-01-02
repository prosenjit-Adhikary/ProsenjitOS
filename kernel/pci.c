#include "pci.h"
#include "paging.h"
#include "ticket_lock.h"

#define PCI_CONFIG_ADDRESS 0xCF8u
#define PCI_CONFIG_DATA    0xCFCu
#define PCI_COMMAND_IO     0x0001u
#define PCI_COMMAND_MEMORY 0x0002u
#define PCI_COMMAND_MASTER 0x0004u

/*
 * The test backend is private to pci_selftest(). Production always uses
 * Configuration Mechanism #1; all backend calls occur while pci_config_lock
 * is held so address/data pairs and multi-register transactions stay atomic.
 */
struct pci_config_io_backend {
    int (*read32)(void *context, uint8_t bus, uint8_t slot,
                  uint8_t function, uint8_t offset, uint32_t *value);
    int (*write32)(void *context, uint8_t bus, uint8_t slot,
                   uint8_t function, uint8_t offset, uint32_t value);
    void *context;
};
static const struct pci_config_io_backend *pci_config_test_backend;
#ifdef PROSENJIT_HOST_TEST
static struct pci_config_io_backend pci_host_test_backend_storage;
#endif

/* Test-only MMIO mapping hook; NULL selects the real paging mapper. */
struct pci_test_mmio_map {
    uint64_t expected_physical;
    uint64_t expected_size;
    uint32_t calls;
};
static struct pci_test_mmio_map *pci_test_mmio_mapper;

static int pci_map_mmio_region(uint64_t physical, uint64_t size,
                               uint64_t *virtual_address)
{
    if (pci_test_mmio_mapper) {
        if (!virtual_address ||
            physical != pci_test_mmio_mapper->expected_physical ||
            size != pci_test_mmio_mapper->expected_size)
            return -1;
        ++pci_test_mmio_mapper->calls;
        *virtual_address = 0xFFFF800000010000ULL;
        return 0;
    }
    return paging_map_mmio_region(physical, size, virtual_address);
}

/* One byte per bus/slot, one bit per function: restoration uncertainty is sticky. */
static uint8_t pci_config_quarantined[256u][32u];

static int pci_config_function_is_quarantined(uint8_t bus, uint8_t slot,
                                               uint8_t function)
{
    uint8_t mask = __atomic_load_n(&pci_config_quarantined[bus][slot],
                                   __ATOMIC_ACQUIRE);
    return (mask & (uint8_t)(1u << function)) != 0u;
}

static void pci_config_quarantine_function(uint8_t bus, uint8_t slot,
                                            uint8_t function)
{
    __atomic_fetch_or(&pci_config_quarantined[bus][slot],
                      (uint8_t)(1u << function), __ATOMIC_RELEASE);
}

/* Only the in-kernel self-test may clear a synthetic BDF's quarantine bit. */
static void pci_config_clear_quarantine_for_test(uint8_t bus, uint8_t slot,
                                                  uint8_t function)
{
    __atomic_fetch_and(&pci_config_quarantined[bus][slot],
                       (uint8_t)~(1u << function), __ATOMIC_RELEASE);
}


static inline void pci_out32(uint16_t port, uint32_t value)
{
    __asm__ volatile ("outl %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint32_t pci_in32(uint16_t port)
{
    uint32_t value;
    __asm__ volatile ("inl %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static uint32_t pci_config_address(uint8_t bus, uint8_t slot,
                                   uint8_t function, uint8_t offset)
{
    return 0x80000000u |
           ((uint32_t)bus << 16) |
           ((uint32_t)(slot & 0x1Fu) << 11) |
           ((uint32_t)(function & 0x07u) << 8) |
           ((uint32_t)(offset & 0xFCu));
}

/*
 * Mechanism #1 shares one address/data register pair. The shared ticket lock
 * serializes local maskable-IRQ and cross-CPU access. Compound config-space
 * operations retain the lock across every raw access so address/data pairs,
 * BAR probe/restore and quarantine transitions stay atomic.
 */
static struct pros_ticket_lock pci_config_lock_state =
    PROS_TICKET_LOCK_INITIALIZER;

static uint64_t pci_config_lock(void)
{
    return pros_ticket_lock_acquire(&pci_config_lock_state);
}

static void pci_config_unlock(uint64_t flags)
{
    pros_ticket_lock_release(&pci_config_lock_state, flags);
}

#ifdef PROSENJIT_HOST_TEST
int pci_host_test_set_config_backend(
    const struct pros_pci_config_test_backend *backend)
{
    uint64_t flags = pci_config_lock();
    if (!backend) {
        pci_config_test_backend = 0;
        pci_config_unlock(flags);
        return PROS_PCI_OK;
    }
    if (!backend->read32 || !backend->write32) {
        pci_config_unlock(flags);
        return PROS_PCI_EINVAL;
    }
    pci_host_test_backend_storage.read32 = backend->read32;
    pci_host_test_backend_storage.write32 = backend->write32;
    pci_host_test_backend_storage.context = backend->context;
    pci_config_test_backend = &pci_host_test_backend_storage;
    pci_config_unlock(flags);
    return PROS_PCI_OK;
}
#endif
static int pci_config_read32_raw(uint8_t bus, uint8_t slot, uint8_t function,
                                 uint8_t offset, uint32_t *value)
{
    if (!value || slot >= 32u || function >= 8u || (offset & 3u) != 0u)
        return PROS_PCI_EINVAL;
    if (pci_config_test_backend)
        return pci_config_test_backend->read32(
            pci_config_test_backend->context, bus, slot, function, offset,
            value);
    pci_out32(PCI_CONFIG_ADDRESS,
              pci_config_address(bus, slot, function, offset));
    *value = pci_in32(PCI_CONFIG_DATA);
    return PROS_PCI_OK;
}

static int pci_config_write32_raw(uint8_t bus, uint8_t slot, uint8_t function,
                                  uint8_t offset, uint32_t value)
{
    if (slot >= 32u || function >= 8u || (offset & 3u) != 0u)
        return PROS_PCI_EINVAL;
    if (pci_config_test_backend)
        return pci_config_test_backend->write32(
            pci_config_test_backend->context, bus, slot, function, offset,
            value);
    pci_out32(PCI_CONFIG_ADDRESS,
              pci_config_address(bus, slot, function, offset));
    pci_out32(PCI_CONFIG_DATA, value);
    return PROS_PCI_OK;
}

int pci_config_read32(uint8_t bus, uint8_t slot, uint8_t function,
                      uint8_t offset, uint32_t *value)
{
    uint64_t flags;
    int rc;
    if (!value || slot >= 32u || function >= 8u || (offset & 3u) != 0u)
        return PROS_PCI_EINVAL;
    flags = pci_config_lock();
    if (pci_config_function_is_quarantined(bus, slot, function))
        rc = PROS_PCI_EQUARANTINED;
    else
        rc = pci_config_read32_raw(bus, slot, function, offset, value);
    pci_config_unlock(flags);
    return rc;
}

int pci_config_write32(uint8_t bus, uint8_t slot, uint8_t function,
                       uint8_t offset, uint32_t value)
{
    uint64_t flags;
    int rc;
    if (slot >= 32u || function >= 8u || (offset & 3u) != 0u)
        return PROS_PCI_EINVAL;
    flags = pci_config_lock();
    if (pci_config_function_is_quarantined(bus, slot, function))
        rc = PROS_PCI_EQUARANTINED;
    else
        rc = pci_config_write32_raw(bus, slot, function, offset, value);
    pci_config_unlock(flags);
    return rc;
}

static int pci_read16(uint8_t bus, uint8_t slot, uint8_t function,
                      uint8_t offset, uint16_t *value)
{
    uint32_t word;
    if (!value || (offset & 1u) != 0u)
        return PROS_PCI_EINVAL;
    if (pci_config_read32(bus, slot, function, (uint8_t)(offset & 0xFCu),
                          &word) != PROS_PCI_OK)
        return PROS_PCI_EINVAL;
    *value = (uint16_t)((word >> ((offset & 2u) * 8u)) & 0xFFFFu);
    return PROS_PCI_OK;
}

static int pci_validate_device(const struct pros_pci_device *device);

/*
 * Conventional capabilities occupy aligned offsets 0x40..0xFC. Keep a
 * visited bitmap so malformed firmware/device chains cannot loop forever.
 */
static int pci_capability_advance(uint8_t current, uint8_t next,
                                  uint64_t *visited, uint8_t *next_offset)
{
    uint64_t current_bit;
    if (!visited || !next_offset)
        return PROS_PCI_EINVAL;
    if (current < 0x40u || current > 0xFCu || (current & 3u) != 0u)
        return PROS_PCI_EIO;
    current_bit = 1ULL << (current >> 2);
    if (*visited & current_bit)
        return PROS_PCI_EIO;
    *visited |= current_bit;

    if (next == 0u) {
        *next_offset = 0u;
        return PROS_PCI_OK;
    }
    if (next < 0x40u || next > 0xFCu || (next & 3u) != 0u)
        return PROS_PCI_EIO;
    if (*visited & (1ULL << (next >> 2)))
        return PROS_PCI_EIO;
    *next_offset = next;
    return PROS_PCI_OK;
}

int pci_find_capability(const struct pros_pci_device *device,
                        uint8_t capability_id, uint8_t *offset)
{
    uint16_t status;
    uint32_t pointer_word;
    uint8_t current;
    uint64_t visited = 0u;
    int rc;

    if (!offset || capability_id == 0u)
        return PROS_PCI_EINVAL;
    *offset = 0u;
    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;
    if ((device->header_type & 0x7Fu) > 1u)
        return PROS_PCI_EUNSUPPORTED;
    if (pci_read16(device->bus, device->slot, device->function, 0x06u,
                   &status) != PROS_PCI_OK)
        return PROS_PCI_EIO;
    if ((status & 0x0010u) == 0u)
        return PROS_PCI_ENOCAP;
    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x34u, &pointer_word) != PROS_PCI_OK)
        return PROS_PCI_EIO;
    current = (uint8_t)(pointer_word & 0xFFu);

    while (current != 0u) {
        uint32_t capability_word;
        uint8_t next;
        /* Reject reserved/misaligned offsets before touching config space. */
        if (current < 0x40u || current > 0xFCu || (current & 3u) != 0u ||
            (visited & (1ULL << (current >> 2))) != 0u)
            return PROS_PCI_EIO;
        rc = pci_config_read32(device->bus, device->slot, device->function,
                               current, &capability_word);
        if (rc != PROS_PCI_OK)
            return PROS_PCI_EIO;
        if ((uint8_t)capability_word == capability_id) {
            uint8_t ignored;
            rc = pci_capability_advance(current,
                    (uint8_t)(capability_word >> 8), &visited, &ignored);
            if (rc != PROS_PCI_OK)
                return rc;
            *offset = current;
            return PROS_PCI_OK;
        }
        next = (uint8_t)(capability_word >> 8);
        rc = pci_capability_advance(current, next, &visited, &current);
        if (rc != PROS_PCI_OK)
            return rc;
    }
    return PROS_PCI_ENOCAP;
}


static void pci_decode_msi_control(uint16_t control,
                                     struct pros_pci_interrupt_caps *caps)
{
    caps->msi_present = 1u;
    caps->msi_enabled = (uint8_t)(control & 1u);
    caps->msi_64bit = (uint8_t)((control >> 7) & 1u);
    caps->msi_mask_capable = (uint8_t)((control >> 8) & 1u);
    caps->msi_max_vectors = (uint16_t)(1u << ((control >> 1) & 7u));
}

static int pci_decode_msix_registers(uint16_t control, uint32_t table,
                                     uint32_t pba,
                                     struct pros_pci_interrupt_caps *caps)
{
    uint8_t table_bir = (uint8_t)(table & 7u);
    uint8_t pba_bir = (uint8_t)(pba & 7u);
    if (!caps || table_bir >= 6u || pba_bir >= 6u)
        return PROS_PCI_EIO;
    caps->msix_present = 1u;
    caps->msix_enabled = (uint8_t)((control >> 15) & 1u);
    caps->msix_function_mask = (uint8_t)((control >> 14) & 1u);
    caps->msix_table_size = (uint16_t)((control & 0x07FFu) + 1u);
    caps->msix_table_bir = table_bir;
    caps->msix_table_offset = table & ~7u;
    caps->msix_pba_bir = pba_bir;
    caps->msix_pba_offset = pba & ~7u;
    return PROS_PCI_OK;
}

/*
 * Read-only discovery only. This routine never enables MSI/MSI-X, writes
 * message address/data, unmasks vectors, or changes PCI command bits.
 */
int pci_get_interrupt_capabilities(
    const struct pros_pci_device *device,
    struct pros_pci_interrupt_caps *caps)
{
    uint8_t offset;
    uint32_t word, table, pba;
    int found = 0;
    int rc;

    if (!caps)
        return PROS_PCI_EINVAL;
    caps->msi_present = 0u;
    caps->msi_enabled = 0u;
    caps->msi_64bit = 0u;
    caps->msi_mask_capable = 0u;
    caps->msi_max_vectors = 0u;
    caps->msix_present = 0u;
    caps->msix_enabled = 0u;
    caps->msix_function_mask = 0u;
    caps->msix_table_size = 0u;
    caps->msix_table_bir = 0u;
    caps->msix_table_offset = 0u;
    caps->msix_pba_bir = 0u;
    caps->msix_pba_offset = 0u;

    rc = pci_find_capability(device, 0x05u, &offset);
    if (rc == PROS_PCI_OK) {
        if (pci_config_read32(device->bus, device->slot, device->function,
                              offset, &word) != PROS_PCI_OK)
            return PROS_PCI_EIO;
        pci_decode_msi_control((uint16_t)(word >> 16), caps);
        found = 1;
    } else if (rc != PROS_PCI_ENOCAP) {
        return rc;
    }

    rc = pci_find_capability(device, 0x11u, &offset);
    if (rc == PROS_PCI_OK) {
        if (offset > 0xF4u ||
            pci_config_read32(device->bus, device->slot, device->function,
                              (uint8_t)(offset + 4u), &table) != PROS_PCI_OK ||
            pci_config_read32(device->bus, device->slot, device->function,
                              (uint8_t)(offset + 8u), &pba) != PROS_PCI_OK)
            return PROS_PCI_EIO;
        if (pci_config_read32(device->bus, device->slot, device->function,
                              offset, &word) != PROS_PCI_OK)
            return PROS_PCI_EIO;
        rc = pci_decode_msix_registers((uint16_t)(word >> 16), table, pba,
                                       caps);
        if (rc != PROS_PCI_OK)
            return rc;
        found = 1;
    } else if (rc != PROS_PCI_ENOCAP) {
        return rc;
    }

    return found ? PROS_PCI_OK : PROS_PCI_ENOCAP;
}

static uint16_t pci_command_update_bits(uint16_t command,
                                        uint16_t set_bits,
                                        uint16_t clear_bits)
{
    return (uint16_t)((command | set_bits) & (uint16_t)~clear_bits);
}

static int pci_update_command_bits(const struct pros_pci_device *device,
                                   uint16_t set_bits, uint16_t clear_bits)
{
    uint32_t command_word = 0u, verify_word = 0u;
    uint16_t command, updated;
    uint64_t flags;
    int rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;

    /*
     * Command-register read/modify/write must be atomic as a whole. Writing
     * only the low halfword also writes zero to the W1C status halfword.
     */
    flags = pci_config_lock();
    if (pci_config_function_is_quarantined(device->bus, device->slot,
                                            device->function)) {
        rc = PROS_PCI_EQUARANTINED;
        goto out;
    }
    rc = pci_config_read32_raw(device->bus, device->slot, device->function,
                               0x04u, &command_word);
    if (rc != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    command = (uint16_t)command_word;
    updated = pci_command_update_bits(command, set_bits, clear_bits);
    rc = pci_config_write32_raw(device->bus, device->slot, device->function,
                                0x04u, (uint32_t)updated);
    if (rc != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    rc = pci_config_read32_raw(device->bus, device->slot, device->function,
                               0x04u, &verify_word);
    if (rc != PROS_PCI_OK || (uint16_t)verify_word != updated)
        rc = PROS_PCI_EIO;
    else
        rc = PROS_PCI_OK;
out:
    pci_config_unlock(flags);
    return rc;
}

static int pci_validate_device(const struct pros_pci_device *device)
{
    uint32_t id;
    int rc;
    if (!device || device->slot >= 32u || device->function >= 8u)
        return PROS_PCI_EINVAL;
    rc = pci_config_read32(device->bus, device->slot, device->function,
                           0x00u, &id);
    if (rc != PROS_PCI_OK)
        return rc;
    if ((uint16_t)id == 0xFFFFu ||
        (uint16_t)id != device->vendor_id ||
        (uint16_t)(id >> 16) != device->device_id)
        return PROS_PCI_ENODEV;
    return PROS_PCI_OK;
}

static int pci_bar_decode(uint32_t original_low, uint32_t original_high,
                          uint32_t mask_low, uint32_t mask_high,
                          struct pros_pci_bar *bar)
{
    uint64_t mask;
    uint64_t size;

    if (!bar || original_low == 0u || original_low == 0xFFFFFFFFu)
        return PROS_PCI_EINVAL;

    bar->is_io = (uint8_t)(original_low & 1u);
    bar->is_64bit = 0u;
    bar->prefetchable = 0u;

    if (bar->is_io) {
        bar->base = (uint64_t)(original_low & ~3u);
        size = (uint64_t)(uint32_t)(~(mask_low & ~3u) + 1u);
    } else {
        uint32_t type = (original_low >> 1) & 3u;
        bar->prefetchable = (uint8_t)((original_low >> 3) & 1u);
        if (type == 0u) {
            bar->base = (uint64_t)(original_low & ~0xFu);
            size = (uint64_t)(uint32_t)(~(mask_low & ~0xFu) + 1u);
        } else if (type == 2u) {
            bar->is_64bit = 1u;
            bar->base = ((uint64_t)original_high << 32) |
                        (uint64_t)(original_low & ~0xFu);
            mask = ((uint64_t)mask_high << 32) |
                   (uint64_t)(mask_low & ~0xFu);
            size = ~mask + 1u;
        } else {
            return PROS_PCI_EUNSUPPORTED;
        }
    }

    if (size == 0u || (size & (size - 1u)) != 0u ||
        bar->base > UINT64_MAX - size ||
        (bar->base & (size - 1u)) != 0u)
        return PROS_PCI_EIO;
    /* PCI I/O BARs describe a 16-bit port range, never a truncated one. */
    if (bar->is_io &&
        (bar->base >= 0x10000u || size > 0x10000u - bar->base))
        return PROS_PCI_EIO;
    bar->size = size;
    return PROS_PCI_OK;
}

int pci_read_bar_assignment(
    const struct pros_pci_device *device, uint8_t bar_index,
    struct pros_pci_bar_assignment *assignment)
{
    struct pros_pci_bar_assignment result = {0};
    uint32_t id_word = 0u, header_word = 0u;
    uint32_t low = 0u, high = 0u, command_word = 0u;
    uint8_t header_type;
    uint8_t offset;
    uint64_t flags;
    int rc = PROS_PCI_EIO;

    if (!assignment)
        return PROS_PCI_EINVAL;
    *assignment = (struct pros_pci_bar_assignment){0};
    if (!device || device->slot >= 32u ||
        device->function >= 8u || bar_index >= 6u)
        return PROS_PCI_EINVAL;

    flags = pci_config_lock();
    if (pci_config_function_is_quarantined(device->bus, device->slot,
                                            device->function)) {
        rc = PROS_PCI_EQUARANTINED;
        goto out;
    }

    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x00u, &id_word) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    if ((uint16_t)id_word == 0xFFFFu ||
        (uint16_t)id_word != device->vendor_id ||
        (uint16_t)(id_word >> 16) != device->device_id) {
        rc = PROS_PCI_ENODEV;
        goto out;
    }

    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x0Cu, &header_word) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    header_type = (uint8_t)((header_word >> 16) & 0x7Fu);
    if (header_type > 1u) {
        rc = PROS_PCI_EUNSUPPORTED;
        goto out;
    }
    if (header_type == 1u && bar_index >= 2u) {
        rc = PROS_PCI_EINVAL;
        goto out;
    }

    offset = (uint8_t)(0x10u + bar_index * 4u);
    if (bar_index != 0u) {
        uint32_t previous_low = 0u;
        if (pci_config_read32_raw(device->bus, device->slot,
                device->function, (uint8_t)(offset - 4u),
                &previous_low) != PROS_PCI_OK) {
            rc = PROS_PCI_EIO;
            goto out;
        }
        if ((previous_low & 1u) == 0u &&
            ((previous_low >> 1) & 3u) == 2u) {
            rc = PROS_PCI_EINVAL;
            goto out;
        }
    }

    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              offset, &low) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    if (low == 0u || low == 0xFFFFFFFFu) {
        rc = PROS_PCI_ENOSPC;
        goto out;
    }

    result.bus = device->bus;
    result.slot = device->slot;
    result.function = device->function;
    result.vendor_id = device->vendor_id;
    result.device_id = device->device_id;
    result.bar_index = bar_index;

    if ((low & 1u) != 0u) {
        result.is_io = 1u;
        result.base = (uint64_t)(low & ~3u);
    } else {
        uint32_t type = (low >> 1) & 3u;
        result.prefetchable = (uint8_t)((low >> 3) & 1u);
        if (type == 0u) {
            result.base = (uint64_t)(low & ~0xFu);
        } else if (type == 2u) {
            if (bar_index >= 5u) {
                rc = PROS_PCI_EINVAL;
                goto out;
            }
            if (pci_config_read32_raw(device->bus, device->slot,
                    device->function, (uint8_t)(offset + 4u),
                    &high) != PROS_PCI_OK) {
                rc = PROS_PCI_EIO;
                goto out;
            }
            result.is_64bit = 1u;
            result.base = ((uint64_t)high << 32) |
                          (uint64_t)(low & ~0xFu);
        } else {
            rc = PROS_PCI_EUNSUPPORTED;
            goto out;
        }
    }

    if (result.base == 0u) {
        rc = PROS_PCI_ENOSPC;
        goto out;
    }
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x04u, &command_word) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    result.command = (uint16_t)command_word;
    *assignment = result;
    rc = PROS_PCI_OK;

out:
    pci_config_unlock(flags);
    return rc;
}

static int pci_get_bar_transaction(const struct pros_pci_device *device,
                                   uint8_t bar_index,
                                   struct pros_pci_bar *bar)
{
    uint32_t header_word = 0u, original_low = 0u, original_high = 0u;
    uint32_t mask_low = 0u, mask_high = 0u, command_word = 0u;
    uint32_t verify_word = 0u;
    uint16_t command = 0u;
    uint8_t offset, is_64bit = 0u, command_touched = 0u;
    uint8_t low_touched = 0u, high_touched = 0u;
    uint64_t flags;
    int rc, restore_rc = PROS_PCI_OK;

    if (!bar || bar_index >= 6u)
        return PROS_PCI_EINVAL;
    /* Never leave a stale caller-visible BAR resource on any failed probe. */
    bar->base = 0u;
    bar->size = 0u;
    bar->is_io = 0u;
    bar->is_64bit = 0u;
    bar->prefetchable = 0u;
    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;

    /* BAR sizing is one indivisible config-space transaction. */
    flags = pci_config_lock();
    if (pci_config_function_is_quarantined(device->bus, device->slot,
                                            device->function)) {
        rc = PROS_PCI_EQUARANTINED;
        goto out;
    }
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x0Cu, &header_word) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    if (((header_word >> 16) & 0x7Fu) > 1u) {
        rc = PROS_PCI_EUNSUPPORTED;
        goto out;
    }
    if (((header_word >> 16) & 0x7Fu) == 1u && bar_index >= 2u) {
        rc = PROS_PCI_EINVAL;
        goto out;
    }
    if (bar_index != 0u) {
        uint32_t previous_low;
        uint8_t previous_offset = (uint8_t)(0x10u + (bar_index - 1u) * 4u);
        if (pci_config_read32_raw(device->bus, device->slot, device->function,
                previous_offset, &previous_low) != PROS_PCI_OK) {
            rc = PROS_PCI_EIO;
            goto out;
        }
        if ((previous_low & 1u) == 0u && ((previous_low >> 1) & 3u) == 2u) {
            rc = PROS_PCI_EINVAL;
            goto out;
        }
    }

    offset = (uint8_t)(0x10u + bar_index * 4u);
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              offset, &original_low) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    if (original_low == 0u || original_low == 0xFFFFFFFFu) {
        rc = PROS_PCI_ENOSPC;
        goto out;
    }
    if ((original_low & 1u) == 0u && ((original_low >> 1) & 3u) == 2u) {
        if (bar_index >= 5u) {
            rc = PROS_PCI_EINVAL;
            goto out;
        }
        is_64bit = 1u;
        if (pci_config_read32_raw(device->bus, device->slot, device->function,
                (uint8_t)(offset + 4u), &original_high) != PROS_PCI_OK) {
            rc = PROS_PCI_EIO;
            goto out;
        }
    }
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x04u, &command_word) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto out;
    }
    command = (uint16_t)command_word;

    /*
     * A config write may reach the device even when the backend reports an
     * error. Mark the register touched before issuing it so rollback always
     * attempts restoration after an ambiguous completion.
     */
    command_touched = 1u;
    if (pci_config_write32_raw(device->bus, device->slot, device->function,
            0x04u, (uint32_t)(command & (uint16_t)~(PCI_COMMAND_IO |
                         PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER))) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto restore;
    }
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              0x04u, &verify_word) != PROS_PCI_OK ||
        ((uint16_t)verify_word & (PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
                                  PCI_COMMAND_MASTER)) != 0u) {
        rc = PROS_PCI_EIO;
        goto restore;
    }

    low_touched = 1u;
    if (pci_config_write32_raw(device->bus, device->slot, device->function,
                               offset, 0xFFFFFFFFu) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto restore;
    }
    if (is_64bit) {
        high_touched = 1u;
        if (pci_config_write32_raw(device->bus, device->slot, device->function,
                (uint8_t)(offset + 4u), 0xFFFFFFFFu) != PROS_PCI_OK) {
            rc = PROS_PCI_EIO;
            goto restore;
        }
    }
    if (pci_config_read32_raw(device->bus, device->slot, device->function,
                              offset, &mask_low) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto restore;
    }
    if (is_64bit && pci_config_read32_raw(device->bus, device->slot,
            device->function, (uint8_t)(offset + 4u), &mask_high) != PROS_PCI_OK) {
        rc = PROS_PCI_EIO;
        goto restore;
    }
    rc = PROS_PCI_OK;

restore:
    /*
     * Restore upper before lower for a 64-bit BAR, then the command word.
     * A failed write is not by itself proof that restoration failed: an
     * independent readback decides whether the original value is present.
     */
    if (high_touched)
        (void)pci_config_write32_raw(device->bus, device->slot, device->function,
                (uint8_t)(offset + 4u), original_high);
    if (low_touched)
        (void)pci_config_write32_raw(device->bus, device->slot, device->function,
                                     offset, original_low);
    if (command_touched)
        (void)pci_config_write32_raw(device->bus, device->slot, device->function,
                                     0x04u, (uint32_t)command);

    if (command_touched &&
        (pci_config_read32_raw(device->bus, device->slot, device->function,
                               0x04u, &verify_word) != PROS_PCI_OK ||
         (uint16_t)verify_word != command))
        restore_rc = PROS_PCI_EIO;
    if (low_touched &&
        (pci_config_read32_raw(device->bus, device->slot, device->function,
                               offset, &verify_word) != PROS_PCI_OK ||
         verify_word != original_low))
        restore_rc = PROS_PCI_EIO;
    if (high_touched &&
        (pci_config_read32_raw(device->bus, device->slot, device->function,
                (uint8_t)(offset + 4u), &verify_word) != PROS_PCI_OK ||
         verify_word != original_high))
        restore_rc = PROS_PCI_EIO;

    if (restore_rc != PROS_PCI_OK) {
        pci_config_quarantine_function(device->bus, device->slot,
                                       device->function);
        rc = PROS_PCI_EIO;
    } else if (rc == PROS_PCI_OK) {
        rc = pci_bar_decode(original_low, original_high, mask_low, mask_high,
                            bar);
    }
out:
    pci_config_unlock(flags);
    return rc;
}

int pci_get_bar_quiesced(const struct pros_pci_device *device,
                         uint8_t bar_index,
                         const struct pros_pci_quiesce_proof *proof,
                         struct pros_pci_bar *bar)
{
    if (bar) {
        bar->base = 0u;
        bar->size = 0u;
        bar->is_io = 0u;
        bar->is_64bit = 0u;
        bar->prefetchable = 0u;
    }
    if (!device || !proof || !bar || bar_index >= 6u ||
        proof->bus != device->bus || proof->slot != device->slot ||
        proof->function != device->function ||
        proof->ownership_claimed != 1u ||
        proof->bus_master_disabled != 1u ||
        proof->device_halted != 1u)
        return PROS_PCI_EINVAL;
    return pci_get_bar_transaction(device, bar_index, bar);
}

int pci_enable_memory_space(const struct pros_pci_device *device)
{
    return pci_update_command_bits(device, PCI_COMMAND_MEMORY, 0u);
}

int pci_enable_bus_master(const struct pros_pci_device *device)
{
    return pci_update_command_bits(device, PCI_COMMAND_MASTER, 0u);
}

int pci_disable_bus_master(const struct pros_pci_device *device)
{
    uint16_t command;
    int rc = pci_update_command_bits(device, 0u, PCI_COMMAND_MASTER);
    if (rc != PROS_PCI_OK)
        return rc;
    /* Do not report DMA isolation until the hardware bit reads back clear. */
    if (pci_read16(device->bus, device->slot, device->function, 0x04u,
                   &command) != PROS_PCI_OK)
        return PROS_PCI_EIO;
    return (command & PCI_COMMAND_MASTER) == 0u ?
           PROS_PCI_OK : PROS_PCI_EIO;
}

int pci_map_mmio_bar_resource(const struct pros_pci_device *device,
                              const struct pros_pci_bar *bar,
                              struct pros_pci_mmio_bar *mapped)
{
    uint64_t virtual_address = 0u;
    int rc;

    if (!mapped)
        return PROS_PCI_EINVAL;
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
    if (!device || !bar)
        return PROS_PCI_EINVAL;

    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;
    if (bar->is_io || bar->is_64bit > 1u || bar->prefetchable > 1u ||
        bar->base == 0u || bar->size == 0u ||
        (bar->size & (bar->size - 1u)) != 0u ||
        (bar->base & (bar->size - 1u)) != 0u ||
        bar->base > UINT64_MAX - bar->size)
        return PROS_PCI_EUNSUPPORTED;

    /* Map exactly the already validated snapshot; never re-size the BAR here. */
    if (pci_map_mmio_region(bar->base, bar->size, &virtual_address) != 0)
        return PROS_PCI_EIO;
    rc = pci_enable_memory_space(device);
    if (rc != PROS_PCI_OK) {
        paging_unmap_mmio_region(virtual_address, bar->size);
        return rc;
    }

    mapped->physical_address = bar->base;
    mapped->virtual_address = virtual_address;
    mapped->size = bar->size;
    return PROS_PCI_OK;
}

int pci_map_mmio_bar_range(const struct pros_pci_device *device,
                           uint8_t bar_index, const struct pros_pci_bar *bar,
                           uint64_t offset, uint64_t length,
                           struct pros_pci_mmio_bar *mapped)
{
    struct pros_pci_bar_assignment current = {0}, verify = {0};
    uint64_t physical, virtual_address = 0u;
    int rc;
    if (!mapped)
        return PROS_PCI_EINVAL;
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
    if (!device || !bar || length == 0u ||
        bar_index >= 6u || bar->is_io || bar->is_64bit > 1u ||
        bar->prefetchable > 1u || bar->base == 0u || bar->size == 0u ||
        (bar->size & (bar->size - 1u)) != 0u ||
        (bar->base & (bar->size - 1u)) != 0u ||
        bar->base > UINT64_MAX - bar->size ||
        (offset & 0xFFFu) != 0u || (length & 0xFFFu) != 0u ||
        offset > bar->size || length > bar->size - offset ||
        bar->base > UINT64_MAX - offset)
        return PROS_PCI_EINVAL;
    physical = bar->base + offset;
    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;
    rc = pci_read_bar_assignment(device, bar_index, &current);
    if (rc != PROS_PCI_OK || current.base != bar->base ||
        current.is_io != 0u || current.is_64bit != bar->is_64bit ||
        current.prefetchable != bar->prefetchable ||
        (current.command & PCI_COMMAND_MASTER) != 0u)
        return PROS_PCI_EIO;
    if (pci_map_mmio_region(physical, length, &virtual_address) != 0)
        return PROS_PCI_EIO;
    rc = pci_enable_memory_space(device);
    if (rc != PROS_PCI_OK) {
        paging_unmap_mmio_region(virtual_address, length);
        return rc;
    }
    rc = pci_read_bar_assignment(device, bar_index, &verify);
    if (rc != PROS_PCI_OK || verify.base != current.base ||
        verify.vendor_id != current.vendor_id ||
        verify.device_id != current.device_id ||
        verify.is_io != current.is_io ||
        verify.is_64bit != current.is_64bit ||
        verify.prefetchable != current.prefetchable ||
        (verify.command & PCI_COMMAND_MASTER) != 0u) {
        paging_unmap_mmio_region(virtual_address, length);
        return PROS_PCI_EIO;
    }
    mapped->physical_address = physical;
    mapped->virtual_address = virtual_address;
    mapped->size = length;
    return PROS_PCI_OK;
}

/*
 * AHCI 1.3 defines the Generic Host Control register prefix at ABAR offsets
 * 00h..2Bh. This bootstrap mapping exposes only that spec-defined prefix:
 * it is not a BAR-size estimate and must never be used for port registers.
 */
#define PCI_AHCI_CLASS 0x01u
#define PCI_AHCI_SUBCLASS 0x06u
#define PCI_AHCI_PROGIF 0x01u
#define PCI_AHCI_ABAR_INDEX 5u
#define PCI_AHCI_GLOBAL_REGISTERS_BYTES 0x2Cu
#define PCI_AHCI_ABAR_ALIGNMENT 0x400u

static int pci_ahci_live_identity_matches(
    const struct pros_pci_device *device)
{
    uint32_t id_word = 0u, class_word = 0u, header_word = 0u;
    if (!device || device->class_code != PCI_AHCI_CLASS ||
        device->subclass != PCI_AHCI_SUBCLASS ||
        device->prog_if != PCI_AHCI_PROGIF ||
        (device->header_type & 0x7Fu) != 0u)
        return 0;
    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x00u, &id_word) != PROS_PCI_OK ||
        pci_config_read32(device->bus, device->slot, device->function,
                          0x08u, &class_word) != PROS_PCI_OK ||
        pci_config_read32(device->bus, device->slot, device->function,
                          0x0Cu, &header_word) != PROS_PCI_OK)
        return 0;
    return (uint16_t)id_word == device->vendor_id &&
           (uint16_t)(id_word >> 16) == device->device_id &&
           (uint8_t)(class_word >> 24) == PCI_AHCI_CLASS &&
           (uint8_t)(class_word >> 16) == PCI_AHCI_SUBCLASS &&
           (uint8_t)(class_word >> 8) == PCI_AHCI_PROGIF &&
           ((header_word >> 16) & 0x7Fu) == 0u;
}

static int pci_ahci_assignment_matches(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *expected,
    const struct pros_pci_bar_assignment *actual)
{
    return device && expected && actual &&
           expected->bus == device->bus &&
           expected->slot == device->slot &&
           expected->function == device->function &&
           expected->vendor_id == device->vendor_id &&
           expected->device_id == device->device_id &&
           expected->bar_index == PCI_AHCI_ABAR_INDEX &&
           actual->bus == expected->bus &&
           actual->slot == expected->slot &&
           actual->function == expected->function &&
           actual->vendor_id == expected->vendor_id &&
           actual->device_id == expected->device_id &&
           actual->bar_index == expected->bar_index &&
           actual->base == expected->base &&
           actual->command == expected->command &&
           actual->is_io == expected->is_io &&
           actual->is_64bit == expected->is_64bit &&
           actual->prefetchable == expected->prefetchable;
}

int pci_map_ahci_global_registers(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment,
    struct pros_pci_mmio_bar *mapped)
{
    struct pros_pci_bar_assignment current = {0};
    struct pros_pci_bar_assignment verify = {0};
    uint64_t virtual_address = 0u;
    int rc;

    if (!mapped)
        return PROS_PCI_EINVAL;
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
    if (!device || !assignment)
        return PROS_PCI_EINVAL;

    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;
    if (assignment->bus != device->bus ||
        assignment->slot != device->slot ||
        assignment->function != device->function ||
        assignment->vendor_id != device->vendor_id ||
        assignment->device_id != device->device_id ||
        assignment->bar_index != PCI_AHCI_ABAR_INDEX ||
        assignment->is_io || assignment->is_64bit ||
        assignment->prefetchable ||
        assignment->base == 0u ||
        (assignment->base & (PCI_AHCI_ABAR_ALIGNMENT - 1u)) != 0u ||
        assignment->base > UINT64_MAX - PCI_AHCI_GLOBAL_REGISTERS_BYTES ||
        (assignment->command & PCI_COMMAND_MEMORY) == 0u ||
        (assignment->command & PCI_COMMAND_MASTER) != 0u ||
        !pci_ahci_live_identity_matches(device))
        return PROS_PCI_EIO;

    rc = pci_read_bar_assignment(device, PCI_AHCI_ABAR_INDEX, &current);
    if (rc != PROS_PCI_OK ||
        !pci_ahci_assignment_matches(device, assignment, &current))
        return PROS_PCI_EIO;

    /* Map only the AHCI-defined global-register prefix, not an assumed BAR. */
    if (pci_map_mmio_region(assignment->base,
                            PCI_AHCI_GLOBAL_REGISTERS_BYTES,
                            &virtual_address) != 0)
        return PROS_PCI_EIO;

    /* Revalidate after mapping; on any change, release the mapping immediately. */
    rc = pci_read_bar_assignment(device, PCI_AHCI_ABAR_INDEX, &verify);
    if (rc != PROS_PCI_OK ||
        !pci_ahci_assignment_matches(device, assignment, &verify) ||
        !pci_ahci_live_identity_matches(device)) {
        paging_unmap_mmio_region(virtual_address,
                                 PCI_AHCI_GLOBAL_REGISTERS_BYTES);
        return PROS_PCI_EIO;
    }

    mapped->physical_address = assignment->base;
    mapped->virtual_address = virtual_address;
    mapped->size = PCI_AHCI_GLOBAL_REGISTERS_BYTES;
    return PROS_PCI_OK;
}

int pci_map_nvme_register_page(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment,
    struct pros_pci_mmio_bar *mapped)
{
    struct pros_pci_bar_assignment current = {0};
    struct pros_pci_bar_assignment verify = {0};
    uint32_t live_class = 0u, live_header = 0u;
    uint64_t virtual_address = 0u;
    int rc;

    if (!mapped)
        return PROS_PCI_EINVAL;
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
    if (!device || !assignment ||
        device->class_code != 0x01u || device->subclass != 0x08u ||
        device->prog_if != 0x02u || (device->header_type & 0x7Fu) != 0u)
        return PROS_PCI_EUNSUPPORTED;
    rc = pci_validate_device(device);
    if (rc != PROS_PCI_OK)
        return rc;
    if (assignment->bus != device->bus ||
        assignment->slot != device->slot ||
        assignment->function != device->function ||
        assignment->vendor_id != device->vendor_id ||
        assignment->device_id != device->device_id ||
        assignment->bar_index != 0u || assignment->is_io ||
        assignment->is_64bit > 1u || assignment->prefetchable > 1u ||
        assignment->base == 0u ||
        (assignment->base & 0xFFFu) != 0u ||
        assignment->base > UINT64_MAX - 0x1000u ||
        (assignment->command & PCI_COMMAND_MASTER) != 0u)
        return PROS_PCI_EIO;

    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x08u, &live_class) != PROS_PCI_OK ||
        pci_config_read32(device->bus, device->slot, device->function,
                          0x0Cu, &live_header) != PROS_PCI_OK ||
        (uint8_t)(live_class >> 24) != 0x01u ||
        (uint8_t)(live_class >> 16) != 0x08u ||
        (uint8_t)(live_class >> 8) != 0x02u ||
        ((live_header >> 16) & 0x7Fu) != 0u)
        return PROS_PCI_EIO;

    rc = pci_read_bar_assignment(device, 0u, &current);
    if (rc != PROS_PCI_OK ||
        current.base != assignment->base ||
        current.command != assignment->command ||
        current.vendor_id != assignment->vendor_id ||
        current.device_id != assignment->device_id ||
        current.bus != assignment->bus || current.slot != assignment->slot ||
        current.function != assignment->function ||
        current.bar_index != assignment->bar_index ||
        current.is_io != assignment->is_io ||
        current.is_64bit != assignment->is_64bit ||
        current.prefetchable != assignment->prefetchable ||
        (current.command & PCI_COMMAND_MASTER) != 0u)
        return PROS_PCI_EIO;

    if (pci_map_mmio_region(assignment->base, 0x1000u,
                            &virtual_address) != 0)
        return PROS_PCI_EIO;
    rc = pci_enable_memory_space(device);
    if (rc != PROS_PCI_OK) {
        paging_unmap_mmio_region(virtual_address, 0x1000u);
        return rc;
    }
    rc = pci_read_bar_assignment(device, 0u, &verify);
    if (rc != PROS_PCI_OK ||
        verify.base != assignment->base ||
        verify.vendor_id != assignment->vendor_id ||
        verify.device_id != assignment->device_id ||
        verify.is_io != assignment->is_io ||
        verify.is_64bit != assignment->is_64bit ||
        verify.prefetchable != assignment->prefetchable ||
        (verify.command & PCI_COMMAND_MASTER) != 0u ||
        (verify.command & PCI_COMMAND_MEMORY) == 0u) {
        paging_unmap_mmio_region(virtual_address, 0x1000u);
        return PROS_PCI_EIO;
    }

    mapped->physical_address = assignment->base;
    mapped->virtual_address = virtual_address;
    mapped->size = 0x1000u;
    return PROS_PCI_OK;
}

int pci_map_mmio_bar_bootstrap_page(
    const struct pros_pci_device *device,
    const struct pros_pci_bar_assignment *assignment,
    struct pros_pci_mmio_bar *mapped)
{
    struct pros_pci_bar_assignment current = {0};
    struct pros_pci_bar_assignment verify = {0};
    uint64_t virtual_address = 0u;
    uint8_t controller_type = 0u;
    int rc;

    if (!mapped)
        return PROS_PCI_EINVAL;
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
    if (!device || !assignment)
        return PROS_PCI_EINVAL;

    rc = pci_usb_controller_type(device, &controller_type);
    if (rc != PROS_PCI_OK || controller_type != PROS_PCI_USB_XHCI)
        return PROS_PCI_EUNSUPPORTED;

    if (assignment->bus != device->bus ||
        assignment->slot != device->slot ||
        assignment->function != device->function ||
        assignment->vendor_id != device->vendor_id ||
        assignment->device_id != device->device_id ||
        assignment->bar_index != 0u || assignment->is_io ||
        assignment->is_64bit > 1u || assignment->prefetchable > 1u ||
        assignment->base == 0u ||
        (assignment->base & 0xFFFu) != 0u ||
        assignment->base > UINT64_MAX - 0x1000u ||
        (assignment->command & PCI_COMMAND_MASTER) != 0u)
        return PROS_PCI_EIO;

    /* Re-read only the programmed address/type; never write or size BAR0. */
    rc = pci_read_bar_assignment(device, 0u, &current);
    if (rc != PROS_PCI_OK)
        return rc;
    if (current.base != assignment->base ||
        current.vendor_id != assignment->vendor_id ||
        current.device_id != assignment->device_id ||
        current.bus != assignment->bus ||
        current.slot != assignment->slot ||
        current.function != assignment->function ||
        current.bar_index != assignment->bar_index ||
        current.is_io != assignment->is_io ||
        current.is_64bit != assignment->is_64bit ||
        current.prefetchable != assignment->prefetchable ||
        (current.command & PCI_COMMAND_MASTER) != 0u)
        return PROS_PCI_EIO;

    if (pci_map_mmio_region(assignment->base, 0x1000u,
                            &virtual_address) != 0)
        return PROS_PCI_EIO;

    rc = pci_enable_memory_space(device);
    if (rc != PROS_PCI_OK) {
        paging_unmap_mmio_region(virtual_address, 0x1000u);
        return rc;
    }

    /* Enabling decode must not have silently enabled DMA or moved BAR0. */
    rc = pci_read_bar_assignment(device, 0u, &verify);
    if (rc != PROS_PCI_OK ||
        verify.base != assignment->base ||
        verify.is_io != assignment->is_io ||
        verify.is_64bit != assignment->is_64bit ||
        verify.prefetchable != assignment->prefetchable ||
        (verify.command & PCI_COMMAND_MASTER) != 0u ||
        (verify.command & PCI_COMMAND_MEMORY) == 0u) {
        paging_unmap_mmio_region(virtual_address, 0x1000u);
        return PROS_PCI_EIO;
    }

    mapped->physical_address = assignment->base;
    mapped->virtual_address = virtual_address;
    mapped->size = 0x1000u;
    return PROS_PCI_OK;
}

void pci_unmap_mmio_bar(struct pros_pci_mmio_bar *mapped)
{
    if (!mapped || mapped->virtual_address == 0u || mapped->size == 0u)
        return;
    paging_unmap_mmio_region(mapped->virtual_address, mapped->size);
    mapped->physical_address = 0u;
    mapped->virtual_address = 0u;
    mapped->size = 0u;
}

int pci_enable_memory_and_bus_master(const struct pros_pci_device *device)
{
    return pci_update_command_bits(device,
                                   PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER,
                                   0u);
}

int pci_scan(struct pros_pci_device *devices, uint32_t capacity,
             uint32_t *count)
{
    uint32_t found = 0u;

    if (!devices || !count || capacity == 0u)
        return PROS_PCI_EINVAL;

    for (uint32_t bus = 0u; bus < 256u; ++bus) {
        for (uint32_t slot = 0u; slot < 32u; ++slot) {
            uint16_t vendor;
            if (pci_read16((uint8_t)bus, (uint8_t)slot, 0u, 0u, &vendor) !=
                    PROS_PCI_OK)
                return PROS_PCI_EINVAL;
            if (vendor == 0xFFFFu)
                continue;

            uint32_t header_word;
            if (pci_config_read32((uint8_t)bus, (uint8_t)slot, 0u, 0x0Cu,
                                  &header_word) != PROS_PCI_OK)
                return PROS_PCI_EINVAL;
            uint8_t header_type = (uint8_t)((header_word >> 16) & 0xFFu);
            uint32_t functions = (header_type & 0x80u) ? 8u : 1u;

            for (uint32_t function = 0u; function < functions; ++function) {
                uint32_t id;
                if (pci_config_read32((uint8_t)bus, (uint8_t)slot,
                                      (uint8_t)function, 0u, &id) !=
                        PROS_PCI_OK)
                    return PROS_PCI_EINVAL;
                if ((uint16_t)(id & 0xFFFFu) == 0xFFFFu)
                    continue;

                uint32_t class_word;
                if (pci_config_read32((uint8_t)bus, (uint8_t)slot,
                                      (uint8_t)function, 0x08u, &class_word) !=
                        PROS_PCI_OK)
                    return PROS_PCI_EINVAL;

                if (found >= capacity)
                    return PROS_PCI_EINVAL;

                devices[found].bus = (uint8_t)bus;
                devices[found].slot = (uint8_t)slot;
                devices[found].function = (uint8_t)function;
                devices[found].vendor_id = (uint16_t)(id & 0xFFFFu);
                devices[found].device_id = (uint16_t)(id >> 16);
                devices[found].class_code = (uint8_t)(class_word >> 24);
                devices[found].subclass = (uint8_t)(class_word >> 16);
                devices[found].prog_if = (uint8_t)(class_word >> 8);
                devices[found].header_type = header_type;
                ++found;
            }
        }
    }

    *count = found;
    return PROS_PCI_OK;
}

int pci_usb_controller_type(const struct pros_pci_device *device,
                            uint8_t *controller_type)
{
    if (!device || !controller_type)
        return PROS_PCI_EINVAL;
    if (device->class_code != 0x0Cu || device->subclass != 0x03u)
        return PROS_PCI_EUNSUPPORTED;

    switch (device->prog_if) {
    case 0x00u: *controller_type = PROS_PCI_USB_UHCI; return PROS_PCI_OK;
    case 0x10u: *controller_type = PROS_PCI_USB_OHCI; return PROS_PCI_OK;
    case 0x20u: *controller_type = PROS_PCI_USB_EHCI; return PROS_PCI_OK;
    case 0x30u: *controller_type = PROS_PCI_USB_XHCI; return PROS_PCI_OK;
    default: return PROS_PCI_EUNSUPPORTED;
    }
}

int pci_ide_interface_decode(
    const struct pros_pci_device *device,
    struct pros_pci_ide_interface *interface_info)
{
    struct pros_pci_ide_interface decoded = {0};
    if (!device || !interface_info)
        return PROS_PCI_EINVAL;
    if (device->class_code != PROS_PCI_IDE_CLASS ||
        device->subclass != PROS_PCI_IDE_SUBCLASS)
        return PROS_PCI_EUNSUPPORTED;
    /* ProgIF bits 4..6 are reserved; switchable bits are not permission. */
    if ((device->prog_if & 0x70u) != 0u)
        return PROS_PCI_EUNSUPPORTED;
    decoded.primary_native_mode = (uint8_t)(device->prog_if & 0x01u);
    decoded.primary_switchable = (uint8_t)((device->prog_if >> 1) & 0x01u);
    decoded.secondary_native_mode = (uint8_t)((device->prog_if >> 2) & 0x01u);
    decoded.secondary_switchable = (uint8_t)((device->prog_if >> 3) & 0x01u);
    decoded.bus_master_capable = (uint8_t)((device->prog_if >> 7) & 0x01u);
    *interface_info = decoded;
    return PROS_PCI_OK;
}

int pci_ide_channel_resources_decode(
    const struct pros_pci_ide_interface *interface_info, uint8_t primary,
    const struct pros_pci_bar_assignment *command_bar,
    const struct pros_pci_bar_assignment *control_bar,
    struct pros_pci_ide_channel_resources *resources)
{
    struct pros_pci_ide_channel_resources decoded = {0};
    uint8_t native_mode;
    uint8_t expected_command_bar = primary ? 0u : 2u;
    uint8_t expected_control_bar = primary ? 1u : 3u;
    if (!interface_info || !resources || primary > 1u)
        return PROS_PCI_EINVAL;
    native_mode = primary ? interface_info->primary_native_mode :
                            interface_info->secondary_native_mode;
    if (native_mode > 1u)
        return PROS_PCI_EINVAL;
    if (!native_mode) {
        /* Shared compatibility ports are claimed by discovery, not here. */
        decoded.command_port = primary ? 0x1F0u : 0x170u;
        decoded.control_port = primary ? 0x3F6u : 0x376u;
        decoded.native_mode = 0u;
        *resources = decoded;
        return PROS_PCI_OK;
    }
    if (!command_bar || !control_bar ||
        command_bar->bar_index != expected_command_bar ||
        control_bar->bar_index != expected_control_bar ||
        command_bar->bus != control_bar->bus ||
        command_bar->slot != control_bar->slot ||
        command_bar->function != control_bar->function ||
        command_bar->vendor_id != control_bar->vendor_id ||
        command_bar->device_id != control_bar->device_id ||
        command_bar->command != control_bar->command ||
        (command_bar->command & PCI_COMMAND_IO) == 0u ||
        (control_bar->command & PCI_COMMAND_IO) == 0u ||
        command_bar->is_io != 1u || control_bar->is_io != 1u ||
        command_bar->is_64bit || control_bar->is_64bit ||
        command_bar->base == 0u || control_bar->base == 0u ||
        command_bar->base > 0xFFF8u || control_bar->base > 0xFFFAu ||
        (command_bar->base & 3u) != 0u ||
        (control_bar->base & 3u) != 0u)
        return PROS_PCI_EUNSUPPORTED;
    /* IDE task-file command window is 8 ports; control window is 4 ports. */
    if (command_bar->base < control_bar->base + 4u &&
        control_bar->base < command_bar->base + 8u)
        return PROS_PCI_EUNSUPPORTED;
    decoded.command_port = (uint16_t)command_bar->base;
    decoded.control_port = (uint16_t)(control_bar->base + 2u);
    decoded.native_mode = 1u;
    *resources = decoded;
    return PROS_PCI_OK;
}

struct pci_test_config {
    uint32_t registers[64];
    uint32_t bar_masks[6];
    uint32_t operation_count;
    uint32_t fail_operation;
    uint32_t mismatch_operation;
    uint8_t operation_offset[64];
    uint8_t operation_write[64];
    uint32_t operation_value[64];
    uint8_t bar_probe[6];
    uint8_t fail_before_write;
    uint8_t failure_fired;
    uint8_t mismatch_fired;
};

static int pci_test_should_fail(struct pci_test_config *model)
{
    ++model->operation_count;
    if (!model->failure_fired && model->fail_operation != 0u &&
        model->operation_count == model->fail_operation) {
        model->failure_fired = 1u;
        return 1;
    }
    return 0;
}

static void pci_test_record_operation(struct pci_test_config *model,
                                      uint8_t offset, uint8_t is_write,
                                      uint32_t value)
{
    uint32_t index = model->operation_count - 1u;
    if (index >= 64u)
        return;
    model->operation_offset[index] = offset;
    model->operation_write[index] = is_write;
    model->operation_value[index] = value;
}

static int pci_test_config_read32(void *context, uint8_t bus, uint8_t slot,
                                  uint8_t function, uint8_t offset,
                                  uint32_t *value)
{
    struct pci_test_config *model = (struct pci_test_config *)context;
    uint32_t index;
    int fail;
    if (!model || !value || bus != 0xFEu || slot != 31u || function != 7u ||
        (offset & 3u) != 0u || offset > 0xFCu)
        return PROS_PCI_EINVAL;
    fail = pci_test_should_fail(model);
    if (fail) {
        pci_test_record_operation(model, offset, 0u, 0u);
        return PROS_PCI_EIO;
    }
    index = (uint32_t)offset >> 2;
    if (index >= 4u && index < 10u && model->bar_probe[index - 4u])
        *value = model->bar_masks[index - 4u];
    else
        *value = model->registers[index];
    /* Model a successful config read that returns a stale/wrong value. */
    if (!model->mismatch_fired && model->mismatch_operation != 0u &&
        model->operation_count == model->mismatch_operation) {
        *value ^= 1u;
        model->mismatch_fired = 1u;
    }
    pci_test_record_operation(model, offset, 0u, *value);
    return PROS_PCI_OK;
}

static int pci_test_config_write32(void *context, uint8_t bus, uint8_t slot,
                                   uint8_t function, uint8_t offset,
                                   uint32_t value)
{
    struct pci_test_config *model = (struct pci_test_config *)context;
    uint32_t index;
    int fail;
    if (!model || bus != 0xFEu || slot != 31u || function != 7u ||
        (offset & 3u) != 0u || offset > 0xFCu)
        return PROS_PCI_EINVAL;
    fail = pci_test_should_fail(model);
    pci_test_record_operation(model, offset, 1u, value);
    if (fail && model->fail_before_write)
        return PROS_PCI_EIO;
    index = (uint32_t)offset >> 2;
    if (index >= 4u && index < 10u) {
        uint32_t bar_index = index - 4u;
        if (value == 0xFFFFFFFFu)
            model->bar_probe[bar_index] = 1u;
        else {
            model->registers[index] = value;
            model->bar_probe[bar_index] = 0u;
        }
    } else if (offset == 0x04u) {
        /* PCI status is write-one-to-clear; a command-only write preserves it. */
        model->registers[index] =
            (model->registers[index] & 0xFFFF0000u) | (value & 0xFFFFu);
    } else {
        model->registers[index] = value;
    }
    /* Model a write that may have reached hardware despite returning EIO. */
    return fail ? PROS_PCI_EIO : PROS_PCI_OK;
}

static void pci_test_config_init(struct pci_test_config *model, uint8_t is_64bit,
                                 uint32_t fail_operation,
                                 uint8_t fail_before_write)
{
    for (uint32_t i = 0u; i < 64u; ++i)
        model->registers[i] = 0u;
    for (uint32_t i = 0u; i < 6u; ++i) {
        model->bar_masks[i] = 0u;
        model->bar_probe[i] = 0u;
    }
    model->registers[0] = 0x56781234u;
    model->registers[1] = 0xF900A5A7u;
    model->registers[3] = 0u; /* Type-0 header. */
    model->registers[4] = is_64bit ? 0x0000000Cu : 0xFEBF0008u;
    model->bar_masks[0] = is_64bit ? 0xFFFFE00Cu : 0xFFFFF008u;
    if (is_64bit) {
        model->registers[5] = 0x00000012u;
        model->bar_masks[1] = 0xFFFFFFFFu;
    }
    model->operation_count = 0u;
    model->fail_operation = fail_operation;
    model->mismatch_operation = 0u;
    model->fail_before_write = fail_before_write;
    model->failure_fired = 0u;
    model->mismatch_fired = 0u;
    for (uint32_t i = 0u; i < 64u; ++i) {
        model->operation_offset[i] = 0u;
        model->operation_write[i] = 0u;
        model->operation_value[i] = 0u;
    }
}

static int pci_test_config_is_restored(const struct pci_test_config *model,
                                       uint8_t is_64bit)
{
    if (model->registers[1] != 0xF900A5A7u ||
        model->registers[4] != (is_64bit ? 0x0000000Cu : 0xFEBF0008u) ||
        model->bar_probe[0] != 0u)
        return 0;
    if (is_64bit &&
        (model->registers[5] != 0x00000012u || model->bar_probe[1] != 0u))
        return 0;
    return 1;
}

static int pci_test_quarantine_blocks_access(
    const struct pros_pci_device *device, struct pci_test_config *model)
{
    struct pros_pci_bar bar = {0};
    struct pros_pci_quiesce_proof proof = {0};
    struct pros_pci_bar_assignment assignment = {0};
    struct pros_pci_mmio_bar mapped = {0};
    uint32_t ignored = 0u;
    uint32_t operations = model->operation_count;

    proof.bus = device->bus;
    proof.slot = device->slot;
    proof.function = device->function;
    proof.ownership_claimed = 1u;
    proof.bus_master_disabled = 1u;
    proof.device_halted = 1u;

    /* A failed BAR query must clear stale caller state before it validates BDF. */
    bar.base = 0x12345000u;
    bar.size = 0x1000u;
    bar.is_io = 1u;
    bar.is_64bit = 1u;
    bar.prefetchable = 1u;
    if (pci_get_bar_quiesced(device, 0u, &proof, &bar) != PROS_PCI_EQUARANTINED ||
        bar.base != 0u || bar.size != 0u || bar.is_io != 0u ||
        bar.is_64bit != 0u || bar.prefetchable != 0u)
        return 0;

    assignment.base = 0x12345000u;
    assignment.command = 0x0007u;
    if (pci_read_bar_assignment(device, 0u, &assignment) !=
            PROS_PCI_EQUARANTINED ||
        assignment.base != 0u || assignment.command != 0u ||
        assignment.vendor_id != 0u || assignment.device_id != 0u)
        return 0;

    if (pci_config_read32(device->bus, device->slot, device->function,
                          0x00u, &ignored) != PROS_PCI_EQUARANTINED ||
        pci_config_write32(device->bus, device->slot, device->function,
                           0x00u, 0u) != PROS_PCI_EQUARANTINED ||
        pci_enable_memory_space(device) != PROS_PCI_EQUARANTINED ||
        pci_map_mmio_bar_resource(device, &bar, &mapped) !=
            PROS_PCI_EQUARANTINED ||
        model->operation_count != operations)
        return 0;
    return 1;
}


static int pci_bar_transaction_selftest(void)
{
    struct pci_test_config model;
    struct pci_config_io_backend backend;
    struct pros_pci_device device = {0};
    struct pros_pci_bar bar;
    struct pros_pci_quiesce_proof proof = {0};
    struct pros_pci_mmio_bar mapped;
    uint32_t baseline_operations;
    int rc, result = PROS_PCI_OK;

    device.bus = 0xFEu;
    device.slot = 31u;
    device.function = 7u;
    device.vendor_id = 0x1234u;
    device.device_id = 0x5678u;
    device.class_code = 0x0Cu;
    device.subclass = 0x03u;
    device.prog_if = 0x30u;
    proof.bus = device.bus;
    proof.slot = device.slot;
    proof.function = device.function;
    proof.ownership_claimed = 1u;
    proof.bus_master_disabled = 1u;
    proof.device_halted = 1u;
    backend.read32 = pci_test_config_read32;
    backend.write32 = pci_test_config_write32;
    backend.context = &model;
    pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                          device.function);
    /* Install only in this early boot self-test; production remains Mechanism #1. */
    {
        uint64_t flags = pci_config_lock();
        pci_config_test_backend = &backend;
        pci_config_unlock(flags);
    }

    /* Reject a missing/mismatched quiescence proof before touching config space. */
    {
        uint8_t *proof_bits[] = {
            &proof.ownership_claimed,
            &proof.bus_master_disabled,
            &proof.device_halted
        };
        for (uint32_t i = 0u; i < 3u; ++i) {
            uint8_t saved = *proof_bits[i];
            pci_test_config_init(&model, 0u, 0u, 0u);
            *proof_bits[i] = 0u;
            bar.base = 0x12345000u;
            bar.size = 0x1000u;
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) !=
                    PROS_PCI_EINVAL ||
                bar.base != 0u || bar.size != 0u ||
                model.operation_count != 0u) {
                result = -43;
                goto out;
            }
            *proof_bits[i] = saved;
        }
        {
            uint8_t saved_bus = proof.bus;
            pci_test_config_init(&model, 0u, 0u, 0u);
            proof.bus ^= 1u;
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) !=
                    PROS_PCI_EINVAL || model.operation_count != 0u) {
                result = -44;
                goto out;
            }
            proof.bus = saved_bus;
        }
    }

    /* Read-only 32-bit assignment lookup: identity, header, BAR and command. */
    {
        struct pros_pci_bar_assignment assignment = {0};
        pci_test_config_init(&model, 0u, 0u, 0u);
        rc = pci_read_bar_assignment(&device, 0u, &assignment);
        if (rc != PROS_PCI_OK || assignment.base != 0xFEBF0000u ||
            assignment.command != 0xA5A7u ||
            assignment.vendor_id != device.vendor_id ||
            assignment.device_id != device.device_id ||
            assignment.bus != device.bus || assignment.slot != device.slot ||
            assignment.function != device.function || assignment.bar_index != 0u ||
            assignment.is_io || assignment.is_64bit ||
            !assignment.prefetchable || model.operation_count != 4u) {
            result = -18;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -19;
                goto out;
            }
        }

        /* Every failed read aborts and leaves no partial assignment visible. */
        for (uint32_t fail = 1u; fail <= 4u; ++fail) {
            pci_test_config_init(&model, 0u, fail, 0u);
            assignment.base = 0x12345000u;
            assignment.command = 0x0007u;
            rc = pci_read_bar_assignment(&device, 0u, &assignment);
            if (rc != PROS_PCI_EIO || assignment.base != 0u ||
                assignment.command != 0u || model.operation_count != fail) {
                result = -20;
                goto out;
            }
            for (uint32_t i = 0u; i < model.operation_count; ++i) {
                if (model.operation_write[i] != 0u) {
                    result = -21;
                    goto out;
                }
            }
        }

        /* Invalid API arguments also clear caller-visible stale state. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        assignment.base = 0x12345000u;
        assignment.command = 0x0007u;
        if (pci_read_bar_assignment(&device, 6u, &assignment) !=
                PROS_PCI_EINVAL || assignment.base != 0u ||
            assignment.command != 0u || model.operation_count != 0u) {
            result = -33;
            goto out;
        }

        /* Unassigned and reserved-type BARs fail closed without writes. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[4] = 0u;
        if (pci_read_bar_assignment(&device, 0u, &assignment) !=
                PROS_PCI_ENOSPC || model.operation_write[0] != 0u ||
            model.operation_write[1] != 0u || model.operation_write[2] != 0u) {
            result = -22;
            goto out;
        }
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[4] = 0xFEBF000Au; /* Reserved 32-bit memory type. */
        if (pci_read_bar_assignment(&device, 0u, &assignment) !=
                PROS_PCI_EUNSUPPORTED) {
            result = -23;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -24;
                goto out;
            }
        }
        /* I/O assignments are decoded as ports, never presented as MMIO. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[4] = 0x0000C001u;
        if (pci_read_bar_assignment(&device, 0u, &assignment) !=
                PROS_PCI_OK || !assignment.is_io ||
            assignment.base != 0xC000u || assignment.is_64bit ||
            assignment.prefetchable) {
            result = -25;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -26;
                goto out;
            }
        }
    }

    /*
     * xHCI bootstrap mapping is permitted only after bus mastering reads back
     * clear. It maps exactly one page from a read-only BAR assignment and
     * must not write/probe BAR0 while the controller is still running.
     */
    {
        struct pros_pci_bar_assignment assignment = {0};
        struct pci_test_mmio_map mapper = {0xFEBF0000u, 0x1000u, 0u};

        pci_test_config_init(&model, 0u, 0u, 0u);
        rc = pci_read_bar_assignment(&device, 0u, &assignment);
        if (rc != PROS_PCI_OK ||
            (assignment.command & PCI_COMMAND_MASTER) == 0u) {
            result = -34;
            goto out;
        }
        pci_test_mmio_mapper = &mapper;
        rc = pci_map_mmio_bar_bootstrap_page(&device, &assignment, &mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || mapper.calls != 0u ||
            mapped.physical_address != 0u ||
            mapped.virtual_address != 0u || mapped.size != 0u) {
            result = -35;
            goto out;
        }

        pci_test_config_init(&model, 0u, 0u, 0u);
        rc = pci_disable_bus_master(&device);
        if (rc != PROS_PCI_OK) {
            result = -36;
            goto out;
        }
        rc = pci_read_bar_assignment(&device, 0u, &assignment);
        if (rc != PROS_PCI_OK ||
            (assignment.command & PCI_COMMAND_MASTER) != 0u ||
            assignment.base != 0xFEBF0000u) {
            result = -37;
            goto out;
        }
        mapper.calls = 0u;
        pci_test_mmio_mapper = &mapper;
        rc = pci_map_mmio_bar_bootstrap_page(&device, &assignment, &mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_OK || mapper.calls != 1u ||
            mapped.physical_address != assignment.base ||
            mapped.virtual_address != 0xFFFF800000010000ULL ||
            mapped.size != 0x1000u) {
            result = -38;
            goto out;
        }
        {
            struct pros_pci_bar_assignment verify = {0};
            if (pci_read_bar_assignment(&device, 0u, &verify) != PROS_PCI_OK ||
                (verify.command & PCI_COMMAND_MASTER) != 0u ||
                (verify.command & PCI_COMMAND_MEMORY) == 0u) {
                result = -39;
                goto out;
            }
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u &&
                (model.operation_offset[i] == 0x10u ||
                 model.operation_offset[i] == 0x14u)) {
                result = -40;
                goto out;
            }
        }
        mapped.physical_address = 0u;
        mapped.virtual_address = 0u;
        mapped.size = 0u;

        /* A changed assignment invalidates the snapshot before any mapping. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        if (pci_disable_bus_master(&device) != PROS_PCI_OK ||
            pci_read_bar_assignment(&device, 0u, &assignment) != PROS_PCI_OK) {
            result = -41;
            goto out;
        }
        model.registers[4] = 0xFED00008u;
        mapper.calls = 0u;
        pci_test_mmio_mapper = &mapper;
        rc = pci_map_mmio_bar_bootstrap_page(&device, &assignment, &mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || mapper.calls != 0u ||
            mapped.virtual_address != 0u || mapped.size != 0u) {
            result = -42;
            goto out;
        }
    }

    /*
     * AHCI is allowed to map only the standard 00h..2Bh global-register
     * prefix. The assigned BAR remains an identity snapshot, not an extent.
     */
    {
        struct pros_pci_device ahci = device;
        struct pros_pci_bar_assignment assignment = {0};
        struct pros_pci_mmio_bar ahci_mapped = {0};
        struct pci_test_mmio_map ahci_mapper = {0xFEBF0400u, 0x2Cu, 0u};

        ahci.class_code = 0x01u;
        ahci.subclass = 0x06u;
        ahci.prog_if = 0x01u;
        ahci.header_type = 0u;
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A502u; /* Memory decode on, bus master off. */
        model.registers[2] = 0x01060100u; /* Exact PCI AHCI class tuple. */
        model.registers[9] = 0xFEBF0400u; /* BAR5, 0x400-aligned ABAR. */
        rc = pci_read_bar_assignment(&ahci, 5u, &assignment);
        if (rc != PROS_PCI_OK || assignment.base != ahci_mapper.expected_physical ||
            assignment.bar_index != 5u || assignment.command != 0xA502u) {
            result = -63;
            goto out;
        }
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_OK || ahci_mapper.calls != 1u ||
            ahci_mapped.physical_address != assignment.base ||
            ahci_mapped.virtual_address != 0xFFFF800000010000ULL ||
            ahci_mapped.size != 0x2Cu) {
            result = -64;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -65;
                goto out;
            }
        }

        /* Do not map when PCI memory decoding is disabled. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A500u;
        model.registers[2] = 0x01060100u;
        model.registers[9] = 0xFEBF0400u;
        if (pci_read_bar_assignment(&ahci, 5u, &assignment) != PROS_PCI_OK) {
            result = -66;
            goto out;
        }
        ahci_mapper.calls = 0u;
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || ahci_mapper.calls != 0u ||
            ahci_mapped.virtual_address != 0u || ahci_mapped.size != 0u) {
            result = -67;
            goto out;
        }

        /* Do not map when bus mastering is active. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A506u;
        model.registers[2] = 0x01060100u;
        model.registers[9] = 0xFEBF0400u;
        if (pci_read_bar_assignment(&ahci, 5u, &assignment) != PROS_PCI_OK) {
            result = -68;
            goto out;
        }
        ahci_mapper.calls = 0u;
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || ahci_mapper.calls != 0u) {
            result = -69;
            goto out;
        }

        /* Reject a stale BAR assignment before mapping any MMIO. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A502u;
        model.registers[2] = 0x01060100u;
        model.registers[9] = 0xFEBF0400u;
        if (pci_read_bar_assignment(&ahci, 5u, &assignment) != PROS_PCI_OK) {
            result = -70;
            goto out;
        }
        model.registers[9] = 0xFED00400u;
        ahci_mapper.calls = 0u;
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || ahci_mapper.calls != 0u ||
            ahci_mapped.virtual_address != 0u || ahci_mapped.size != 0u) {
            result = -71;
            goto out;
        }

        /* Exact class identity and the 0x400 ABAR alignment are mandatory. */
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A502u;
        model.registers[2] = 0x01040100u; /* Not AHCI. */
        model.registers[9] = 0xFEBF0400u;
        if (pci_read_bar_assignment(&ahci, 5u, &assignment) != PROS_PCI_OK) {
            result = -72;
            goto out;
        }
        ahci_mapper.calls = 0u;
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || ahci_mapper.calls != 0u) {
            result = -73;
            goto out;
        }
        pci_test_config_init(&model, 0u, 0u, 0u);
        model.registers[1] = 0xF900A502u;
        model.registers[2] = 0x01060100u;
        model.registers[9] = 0xFEBF0200u; /* Misaligned for AHCI ABAR. */
        if (pci_read_bar_assignment(&ahci, 5u, &assignment) != PROS_PCI_OK) {
            result = -74;
            goto out;
        }
        ahci_mapper.calls = 0u;
        pci_test_mmio_mapper = &ahci_mapper;
        rc = pci_map_ahci_global_registers(&ahci, &assignment, &ahci_mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_EIO || ahci_mapper.calls != 0u) {
            result = -75;
            goto out;
        }
    }

    /* Baseline 32-bit BAR transaction: 12 serialized config-space operations. */
    pci_test_config_init(&model, 0u, 0u, 0u);
    rc = pci_get_bar_quiesced(&device, 0u, &proof, &bar);
    if (rc != PROS_PCI_OK || bar.base != 0xFEBF0000u ||
        bar.size != 0x1000u || bar.is_io || bar.is_64bit ||
        !bar.prefetchable || !pci_test_config_is_restored(&model, 0u) ||
        model.operation_count != 12u) {
        result = -1;
        goto out;
    }
    baseline_operations = model.operation_count;

    /* Inject an ambiguous failure at every read/write in the 32-bit transaction. */
    for (uint32_t fail = 1u; fail <= baseline_operations; ++fail) {
        pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                              device.function);
        pci_test_config_init(&model, 0u, fail, 0u);
        rc = pci_get_bar_quiesced(&device, 0u, &proof, &bar);
        if ((fail == 9u || fail == 10u) ? rc != PROS_PCI_OK
                                        : rc != PROS_PCI_EIO) {
            result = -2;
            goto out;
        }
        if (!pci_test_config_is_restored(&model, 0u) &&
            !pci_config_function_is_quarantined(device.bus, device.slot,
                                                 device.function)) {
            result = -3;
            goto out;
        }
        if (pci_config_function_is_quarantined(device.bus, device.slot,
                                                device.function) &&
            !pci_test_quarantine_blocks_access(&device, &model)) {
            result = -4;
            goto out;
        }
    }

    /* Failed writes that do not reach the device: initial operations recover. */
    {
        const uint32_t fail_before_commit[] = {5u, 7u};
        for (uint32_t i = 0u;
             i < sizeof(fail_before_commit) / sizeof(fail_before_commit[0]);
             ++i) {
            pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                                  device.function);
            pci_test_config_init(&model, 0u, fail_before_commit[i], 1u);
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
                !pci_test_config_is_restored(&model, 0u) ||
                pci_config_function_is_quarantined(device.bus, device.slot,
                                                     device.function)) {
                result = -5;
                goto out;
            }
        }
    }

    /* Any failed 32-bit BAR/command restore write must quarantine the BDF. */
    for (uint32_t fail = 9u; fail <= 10u; ++fail) {
        pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                              device.function);
        pci_test_config_init(&model, 0u, fail, 1u);
        if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
            !pci_config_function_is_quarantined(device.bus, device.slot,
                                                 device.function) ||
            !pci_test_quarantine_blocks_access(&device, &model)) {
            result = -6;
            goto out;
        }
    }

    /* A successful read with a mismatching restore value is not a verified restore. */
    {
        const uint32_t mismatch_at[] = {11u, 12u};
        for (uint32_t i = 0u;
             i < sizeof(mismatch_at) / sizeof(mismatch_at[0]); ++i) {
            pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                                  device.function);
            pci_test_config_init(&model, 0u, 0u, 0u);
            model.mismatch_operation = mismatch_at[i];
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
                !model.mismatch_fired ||
                !pci_config_function_is_quarantined(device.bus, device.slot,
                                                     device.function) ||
                !pci_test_quarantine_blocks_access(&device, &model)) {
                result = -7;
                goto out;
            }
        }
    }

    /* Read-only 64-bit assignment includes the upper address dword. */
    {
        struct pros_pci_bar_assignment assignment = {0};
        pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                              device.function);
        pci_test_config_init(&model, 1u, 0u, 0u);
        rc = pci_read_bar_assignment(&device, 0u, &assignment);
        if (rc != PROS_PCI_OK || assignment.base != 0x1200000000ULL ||
            assignment.command != 0xA5A7u || !assignment.is_64bit ||
            assignment.is_io || !assignment.prefetchable ||
            model.operation_count != 5u) {
            result = -27;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -28;
                goto out;
            }
        }

        for (uint32_t fail = 1u; fail <= 5u; ++fail) {
            pci_test_config_init(&model, 1u, fail, 0u);
            assignment.base = 0x12345000u;
            assignment.command = 0x0007u;
            rc = pci_read_bar_assignment(&device, 0u, &assignment);
            if (rc != PROS_PCI_EIO || assignment.base != 0u ||
                assignment.command != 0u || model.operation_count != fail) {
                result = -29;
                goto out;
            }
            for (uint32_t i = 0u; i < model.operation_count; ++i) {
                if (model.operation_write[i] != 0u) {
                    result = -30;
                    goto out;
                }
            }
        }

        /* BAR1 is the upper half of BAR0 and cannot be queried independently. */
        pci_test_config_init(&model, 1u, 0u, 0u);
        if (pci_read_bar_assignment(&device, 1u, &assignment) !=
                PROS_PCI_EINVAL) {
            result = -31;
            goto out;
        }
        for (uint32_t i = 0u; i < model.operation_count; ++i) {
            if (model.operation_write[i] != 0u) {
                result = -32;
                goto out;
            }
        }
    }

    /* Baseline 64-bit BAR pair transaction: 17 config-space operations. */
    pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                          device.function);
    pci_test_config_init(&model, 1u, 0u, 0u);
    rc = pci_get_bar_quiesced(&device, 0u, &proof, &bar);
    if (rc != PROS_PCI_OK || bar.base != 0x1200000000ULL ||
        bar.size != 0x2000u || bar.is_io || !bar.is_64bit ||
        !bar.prefetchable || !pci_test_config_is_restored(&model, 1u) ||
        model.operation_count != 17u) {
        result = -8;
        goto out;
    }
    baseline_operations = model.operation_count;

    /* Inject an ambiguous read/write failure at every 64-bit transaction operation. */
    for (uint32_t fail = 1u; fail <= baseline_operations; ++fail) {
        pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                              device.function);
        pci_test_config_init(&model, 1u, fail, 0u);
        rc = pci_get_bar_quiesced(&device, 0u, &proof, &bar);
        if ((fail == 12u || fail == 13u || fail == 14u)
                ? rc != PROS_PCI_OK : rc != PROS_PCI_EIO) {
            result = -9;
            goto out;
        }
        if (!pci_test_config_is_restored(&model, 1u) &&
            !pci_config_function_is_quarantined(device.bus, device.slot,
                                                 device.function)) {
            result = -10;
            goto out;
        }
        if (pci_config_function_is_quarantined(device.bus, device.slot,
                                                device.function) &&
            !pci_test_quarantine_blocks_access(&device, &model)) {
            result = -11;
            goto out;
        }
    }

    /* Fault every 64-bit config write before it reaches the device. */
    {
        const uint32_t fail_before_commit[] = {6u, 8u, 9u};
        for (uint32_t i = 0u;
             i < sizeof(fail_before_commit) / sizeof(fail_before_commit[0]);
             ++i) {
            pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                                  device.function);
            pci_test_config_init(&model, 1u, fail_before_commit[i], 1u);
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
                !pci_test_config_is_restored(&model, 1u) ||
                pci_config_function_is_quarantined(device.bus, device.slot,
                                                     device.function)) {
                result = -12;
                goto out;
            }
        }
    }

    /* Each upper/lower BAR and command restore failure is fail-closed. */
    for (uint32_t fail = 12u; fail <= 14u; ++fail) {
        pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                              device.function);
        pci_test_config_init(&model, 1u, fail, 1u);
        if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
            !pci_config_function_is_quarantined(device.bus, device.slot,
                                                 device.function) ||
            !pci_test_quarantine_blocks_access(&device, &model)) {
            result = -13;
            goto out;
        }
    }

    /* Test successful-but-wrong command, low-BAR and high-BAR readbacks. */
    {
        const uint32_t mismatch_at[] = {15u, 16u, 17u};
        for (uint32_t i = 0u;
             i < sizeof(mismatch_at) / sizeof(mismatch_at[0]); ++i) {
            pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                                  device.function);
            pci_test_config_init(&model, 1u, 0u, 0u);
            model.mismatch_operation = mismatch_at[i];
            if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_EIO ||
                !model.mismatch_fired ||
                !pci_config_function_is_quarantined(device.bus, device.slot,
                                                     device.function) ||
                !pci_test_quarantine_blocks_access(&device, &model)) {
                result = -14;
                goto out;
            }
        }
    }

    /*
     * Prove mapping consumes the caller's one validated snapshot: the mapper
     * performs only device-ID/command accesses and never reads or writes BARs.
     */
    pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                          device.function);
    pci_test_config_init(&model, 0u, 0u, 0u);
    if (pci_get_bar_quiesced(&device, 0u, &proof, &bar) != PROS_PCI_OK) {
        result = -15;
        goto out;
    }
    {
        struct pci_test_mmio_map mapper = {bar.base, bar.size, 0u};
        static const uint8_t expected_offset[5] = {
            0x00u, 0x00u, 0x04u, 0x04u, 0x04u
        };
        static const uint8_t expected_write[5] = {
            0u, 0u, 0u, 1u, 0u
        };
        uint32_t before = model.operation_count;
        pci_test_mmio_mapper = &mapper;
        rc = pci_map_mmio_bar_resource(&device, &bar, &mapped);
        pci_test_mmio_mapper = 0;
        if (rc != PROS_PCI_OK || mapper.calls != 1u ||
            mapped.physical_address != bar.base ||
            mapped.virtual_address != 0xFFFF800000010000ULL ||
            mapped.size != bar.size || model.operation_count != before + 5u) {
            result = -16;
            goto out;
        }
        for (uint32_t i = 0u; i < 5u; ++i) {
            uint32_t trace = before + i;
            if (model.operation_offset[trace] != expected_offset[i] ||
                model.operation_write[trace] != expected_write[i]) {
                result = -17;
                goto out;
            }
        }
        mapped.physical_address = 0u;
        mapped.virtual_address = 0u;
        mapped.size = 0u;
    }

out:
    pci_test_mmio_mapper = 0;
    pci_config_clear_quarantine_for_test(device.bus, device.slot,
                                          device.function);
    {
        uint64_t flags = pci_config_lock();
        pci_config_test_backend = 0;
        pci_config_unlock(flags);
    }
    return result;
}

int pci_selftest(void)
{
    {
        struct pros_pci_device ide_device = {0};
        struct pros_pci_ide_interface interface_info = {0};
        struct pros_pci_ide_channel_resources ports = {0};
        struct pros_pci_bar_assignment command = {0}, control = {0};
        ide_device.class_code = PROS_PCI_IDE_CLASS;
        ide_device.subclass = PROS_PCI_IDE_SUBCLASS;
        ide_device.prog_if = 0x8Fu;
        if (pci_ide_interface_decode(&ide_device, &interface_info) !=
                PROS_PCI_OK || !interface_info.primary_native_mode ||
            !interface_info.primary_switchable ||
            !interface_info.secondary_native_mode ||
            !interface_info.secondary_switchable ||
            !interface_info.bus_master_capable)
            return -60;
        ide_device.prog_if = 0x10u;
        if (pci_ide_interface_decode(&ide_device, &interface_info) !=
                PROS_PCI_EUNSUPPORTED)
            return -61;
        ide_device.prog_if = 0u;
        if (pci_ide_interface_decode(&ide_device, &interface_info) !=
                PROS_PCI_OK ||
            pci_ide_channel_resources_decode(&interface_info, 1u, 0, 0,
                                             &ports) != PROS_PCI_OK ||
            ports.command_port != 0x1F0u || ports.control_port != 0x3F6u ||
            ports.native_mode ||
            pci_ide_channel_resources_decode(&interface_info, 0u, 0, 0,
                                             &ports) != PROS_PCI_OK ||
            ports.command_port != 0x170u || ports.control_port != 0x376u)
            return -62;
        interface_info.primary_native_mode = 1u;
        command.bus = control.bus = 2u;
        command.slot = control.slot = 3u;
        command.function = control.function = 1u;
        command.vendor_id = control.vendor_id = 0x1234u;
        command.device_id = control.device_id = 0x5678u;
        command.bar_index = 0u;
        control.bar_index = 1u;
        command.base = 0xC000u;
        control.base = 0xC008u;
        command.command = control.command = PCI_COMMAND_IO;
        command.is_io = control.is_io = 1u;
        if (pci_ide_channel_resources_decode(&interface_info, 1u, &command,
                &control, &ports) != PROS_PCI_OK ||
            ports.command_port != 0xC000u ||
            ports.control_port != 0xC00Au || !ports.native_mode)
            return -63;
        control.command = PCI_COMMAND_IO | PCI_COMMAND_MASTER;
        if (pci_ide_channel_resources_decode(&interface_info, 1u, &command,
                &control, &ports) != PROS_PCI_EUNSUPPORTED)
            return -64;
        control.command = PCI_COMMAND_IO;
        control.base = 0xFFFCu;
        if (pci_ide_channel_resources_decode(&interface_info, 1u, &command,
                &control, &ports) != PROS_PCI_EUNSUPPORTED)
            return -68;
        control.base = command.base + 4u;
        if (pci_ide_channel_resources_decode(&interface_info, 1u, &command,
                &control, &ports) != PROS_PCI_EUNSUPPORTED)
            return -65;
        control.base = 0xC008u;
        control.bar_index = 3u;
        if (pci_ide_channel_resources_decode(&interface_info, 1u, &command,
                &control, &ports) != PROS_PCI_EUNSUPPORTED)
            return -66;
        if (pci_ide_interface_decode(0, &interface_info) != PROS_PCI_EINVAL ||
            pci_ide_channel_resources_decode(&interface_info, 2u, 0, 0,
                                             &ports) != PROS_PCI_EINVAL)
            return -67;
    }
    struct pros_pci_bar bar;
    struct pros_pci_device usb;
    uint8_t controller_type = 0u;

    usb.class_code = 0x0Cu;
    usb.subclass = 0x03u;
    usb.prog_if = 0x30u;
    if (pci_usb_controller_type(&usb, &controller_type) != PROS_PCI_OK ||
        controller_type != PROS_PCI_USB_XHCI)
        return -6;
    usb.prog_if = 0x20u;
    if (pci_usb_controller_type(&usb, &controller_type) != PROS_PCI_OK ||
        controller_type != PROS_PCI_USB_EHCI)
        return -7;
    usb.prog_if = 0x10u;
    if (pci_usb_controller_type(&usb, &controller_type) != PROS_PCI_OK ||
        controller_type != PROS_PCI_USB_OHCI)
        return -8;
    usb.prog_if = 0x00u;
    if (pci_usb_controller_type(&usb, &controller_type) != PROS_PCI_OK ||
        controller_type != PROS_PCI_USB_UHCI)
        return -9;
    usb.prog_if = 0x40u;
    if (pci_usb_controller_type(&usb, &controller_type) !=
            PROS_PCI_EUNSUPPORTED)
        return -10;
    usb.class_code = 0x01u;
    if (pci_usb_controller_type(&usb, &controller_type) !=
            PROS_PCI_EUNSUPPORTED)
        return -11;
    if (pci_usb_controller_type(0, &controller_type) != PROS_PCI_EINVAL ||
        pci_usb_controller_type(&usb, 0) != PROS_PCI_EINVAL)
        return -12;
    if (pci_command_update_bits(PCI_COMMAND_IO | PCI_COMMAND_MEMORY,
            PCI_COMMAND_MASTER, 0u) !=
            (PCI_COMMAND_IO | PCI_COMMAND_MEMORY | PCI_COMMAND_MASTER) ||
        pci_command_update_bits(PCI_COMMAND_IO | PCI_COMMAND_MEMORY |
            PCI_COMMAND_MASTER, 0u, PCI_COMMAND_MASTER) !=
            (PCI_COMMAND_IO | PCI_COMMAND_MEMORY) ||
        pci_command_update_bits(0xA5A1u, 0u, PCI_COMMAND_MASTER) !=
            (uint16_t)(0xA5A1u & (uint16_t)~PCI_COMMAND_MASTER))
        return -15;
    {
        uint64_t visited = 0u;
        uint8_t next = 0u;
        if (pci_capability_advance(0x40u, 0x48u, &visited, &next) !=
                PROS_PCI_OK || next != 0x48u ||
            pci_capability_advance(0x48u, 0u, &visited, &next) !=
                PROS_PCI_OK || next != 0u ||
            pci_capability_advance(0x40u, 0u, &visited, &next) !=
                PROS_PCI_EIO)
            return -16;
        visited = 0u;
        if (pci_capability_advance(0x40u, 0x48u, &visited, &next) !=
                PROS_PCI_OK || next != 0x48u ||
            pci_capability_advance(0x48u, 0x40u, &visited, &next) !=
                PROS_PCI_EIO)
            return -17;
        visited = 0u;
        if (pci_capability_advance(0x41u, 0u, &visited, &next) !=
                PROS_PCI_EIO ||
            pci_capability_advance(0x40u, 0x3Cu, &visited, &next) !=
                PROS_PCI_EIO ||
            pci_capability_advance(0x40u, 0xFDu, &visited, &next) !=
                PROS_PCI_EIO)
            return -18;
    }
    {
        struct pros_pci_interrupt_caps caps;
        pci_decode_msi_control((uint16_t)(1u | (3u << 1) | (1u << 7) |
                                          (1u << 8)), &caps);
        if (!caps.msi_present || !caps.msi_enabled || !caps.msi_64bit ||
            !caps.msi_mask_capable || caps.msi_max_vectors != 8u)
            return -19;
        if (pci_decode_msix_registers((uint16_t)(1u << 15) |
                                      (1u << 14) | 0x0003u,
                                      0x00001202u, 0x00003404u,
                                      &caps) != PROS_PCI_OK ||
            !caps.msix_present || !caps.msix_enabled ||
            !caps.msix_function_mask || caps.msix_table_size != 4u ||
            caps.msix_table_bir != 2u ||
            caps.msix_table_offset != 0x1200u ||
            caps.msix_pba_bir != 4u ||
            caps.msix_pba_offset != 0x3400u)
            return -20;
        if (pci_decode_msix_registers(0u, 0x1006u, 0x2000u, &caps) !=
                PROS_PCI_EIO ||
            pci_decode_msix_registers(0u, 0x1000u, 0x2007u, &caps) !=
                PROS_PCI_EIO)
            return -21;
    }
    if (pci_config_address(2u, 3u, 1u, 0x14u) != 0x80021914u)
        return -1;
    if (pci_config_address(255u, 31u, 7u, 0xFCu) != 0x80FFFFFCu)
        return -1;

    if (pci_bar_decode(0xFEBF0008u, 0u, 0xFFFFF008u, 0u, &bar) !=
            PROS_PCI_OK ||
        bar.base != 0xFEBF0000u || bar.size != 0x1000u ||
        bar.is_io || bar.is_64bit || !bar.prefetchable)
        return -2;
    if (pci_bar_decode(0x0000000Cu, 0x00000012u,
                       0xFFFFE00Cu, 0xFFFFFFFFu, &bar) != PROS_PCI_OK ||
        bar.base != 0x1200000000ULL || bar.size != 0x2000u ||
        bar.is_io || !bar.is_64bit || !bar.prefetchable)
        return -3;
    if (pci_bar_decode(0x0000C001u, 0u, 0xFFFFFF01u, 0u, &bar) !=
            PROS_PCI_OK ||
        bar.base != 0xC000u || bar.size != 0x100u || !bar.is_io)
        return -4;
    if (pci_bar_decode(0x00000002u, 0u, 0xFFFFF002u, 0u, &bar) !=
            PROS_PCI_EUNSUPPORTED)
        return -5;
    /* Reject malformed aperture alignment and I/O ranges beyond 16-bit ports. */
    if (pci_bar_decode(0x0000C081u, 0u, 0xFFFFFF01u, 0u, &bar) !=
            PROS_PCI_EIO ||
        pci_bar_decode(0x0000FF01u, 0u, 0xFFFFFE01u, 0u, &bar) !=
            PROS_PCI_EIO ||
        pci_bar_decode(0xFEBF0808u, 0u, 0xFFFFF008u, 0u, &bar) !=
            PROS_PCI_EIO)
        return -23;
    if (pci_bar_transaction_selftest() != PROS_PCI_OK)
        return -22;
    return PROS_PCI_OK;
}

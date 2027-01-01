#include "ahci.h"
#include "memory.h"

#include <stddef.h>
#include <stdint.h>

#define AHCI_PCI_CLASS_STORAGE 0x01u
#define AHCI_PCI_SUBCLASS_SATA 0x06u
#define AHCI_PCI_PROGIF_AHCI   0x01u
#define AHCI_BAR_INDEX 5u

#define AHCI_REG_CAP       0x00u
#define AHCI_REG_GHC       0x04u
#define AHCI_REG_IS        0x08u
#define AHCI_REG_PI        0x0Cu
#define AHCI_REG_VS        0x10u
#define AHCI_REG_CAP2      0x24u
#define AHCI_REG_BOHC      0x28u
#define AHCI_REG_PORT_BASE 0x100u
#define AHCI_REG_PORT_SIZE 0x80u

#define AHCI_GHC_HR  (1u << 0)
#define AHCI_GHC_IE  (1u << 1)
#define AHCI_GHC_AE  (1u << 31)
#define AHCI_CAP2_BOH (1u << 0)
#define AHCI_BOHC_BOS (1u << 0)
#define AHCI_BOHC_OOS (1u << 1)
#define AHCI_BOHC_BB  (1u << 4)

#define AHCI_PX_CMD_ST  (1u << 0)
#define AHCI_PX_CMD_FRE (1u << 4)
#define AHCI_PX_CMD_FR  (1u << 14)
#define AHCI_PX_CMD_CR  (1u << 15)
#define AHCI_PX_IS_TFES (1u << 30)
#define AHCI_PX_TFD_ERR (1u << 0)
#define AHCI_PX_TFD_DRQ (1u << 3)
#define AHCI_PX_TFD_BSY (1u << 7)
#define AHCI_PX_TFD_DF  (1u << 5)

#define AHCI_SSTS_DET_MASK 0x0Fu
#define AHCI_SSTS_IPM_MASK 0x0F00u
#define AHCI_SSTS_DET_PRESENT 3u
#define AHCI_SSTS_IPM_ACTIVE  1u

#define AHCI_SIG_ATA 0x00000101u
#define AHCI_SIG_ATAPI 0xEB140101u
#define AHCI_SIG_PM 0x96690101u
#define AHCI_SIG_SEMB 0xC33C0101u

#define AHCI_FIS_TYPE_REG_H2D 0x27u
#define AHCI_FIS_COMMAND 0x80u
#define AHCI_ATA_CMD_IDENTIFY 0xECu
#define AHCI_ATA_CMD_READ_DMA 0xC8u
#define AHCI_ATA_CMD_WRITE_DMA 0xCAu
#define AHCI_ATA_CMD_READ_DMA_EXT 0x25u
#define AHCI_ATA_CMD_WRITE_DMA_EXT 0x35u
#define AHCI_ATA_CMD_FLUSH 0xE7u
#define AHCI_ATA_CMD_FLUSH_EXT 0xEAu

#define AHCI_DMA_DEVICE_TAG 0x4148434900000000ULL
#define AHCI_DMA_MASK 0xFFFFFFFFULL
#define AHCI_DMA_MAX_SEGMENT PROS_AHCI_TRANSFER_BYTES
#define AHCI_COMMAND_LIST_BYTES 1024u
#define AHCI_RECEIVED_FIS_BYTES 256u
#define AHCI_COMMAND_TABLE_BYTES 256u
#define AHCI_IDENTIFY_BYTES 512u
#define AHCI_WAIT_SPINS 10000000u

struct ahci_command_header {
    uint16_t flags;
    uint16_t prdt_length;
    uint32_t transferred_bytes;
    uint32_t command_table_base;
    uint32_t command_table_base_upper;
    uint32_t reserved[4];
} __attribute__((packed));

struct ahci_prdt_entry {
    uint32_t data_base;
    uint32_t data_base_upper;
    uint32_t reserved;
    uint32_t byte_count;
} __attribute__((packed));

struct ahci_command_table {
    uint8_t command_fis[64];
    uint8_t atapi_command[16];
    uint8_t reserved[48];
    struct ahci_prdt_entry prdt[1];
} __attribute__((packed));

struct ahci_fis_reg_h2d {
    uint8_t type;
    uint8_t flags;
    uint8_t command;
    uint8_t feature_low;
    uint8_t lba0;
    uint8_t lba1;
    uint8_t lba2;
    uint8_t device;
    uint8_t lba3;
    uint8_t lba4;
    uint8_t lba5;
    uint8_t feature_high;
    uint8_t count_low;
    uint8_t count_high;
    uint8_t icc;
    uint8_t control;
    uint8_t reserved[4];
} __attribute__((packed));

_Static_assert(sizeof(struct ahci_command_header) == 32u,
               "AHCI command header size");
_Static_assert(sizeof(struct ahci_prdt_entry) == 16u, "AHCI PRDT entry size");
_Static_assert(sizeof(struct ahci_fis_reg_h2d) == 20u, "AHCI H2D FIS size");
_Static_assert(offsetof(struct ahci_command_table, prdt) == 128u,
               "AHCI PRDT offset");

static uint16_t ahci_load_le16(const uint8_t *bytes)
{
    return (uint16_t)bytes[0] | (uint16_t)((uint16_t)bytes[1] << 8);
}

int pros_ahci_resolve_uefi_sata_path(
    const void *device_path, uint32_t device_path_size,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ahci_pci_config_read_fn read_config32, void *read_context,
    struct pros_ahci_location *location)
{
    const uint8_t *bytes = (const uint8_t *)device_path;
    const struct pros_pci_device *matched = 0;
    struct pros_ahci_location result = {0};
    uint32_t offset = 0u;
    uint32_t id_word = 0u, class_word = 0u;
    uint8_t device_number = 0u, function_number = 0u;
    uint8_t have_pci = 0u, have_sata = 0u, found_end = 0u;
    uint16_t port_number = 0u, multiplier = 0u, lun = 0u;

    if (!bytes || !location || !inventory || !read_config32 ||
        inventory_count == 0u || inventory_count > PROS_PCI_MAX_DEVICES ||
        device_path_size < 20u || device_path_size > 1024u)
        return PROS_AHCI_EINVAL;

    while (offset < device_path_size) {
        const uint8_t *node = bytes + offset;
        uint32_t remaining = device_path_size - offset;
        uint16_t node_length;

        if (remaining < 4u)
            return PROS_AHCI_EINVAL;
        node_length = ahci_load_le16(node + 2u);
        if (node_length < 4u || node_length > remaining)
            return PROS_AHCI_EINVAL;

        if (node[0] == 0x7Fu) {
            if (node[1] != 0xFFu || node_length != 4u ||
                offset + node_length != device_path_size)
                return node[1] == 0x01u ? PROS_AHCI_ENOTSUP :
                                          PROS_AHCI_EINVAL;
            found_end = 1u;
            offset += node_length;
            break;
        }

        if (node[0] == 0x01u && node[1] == 0x01u) {
            /* A single direct PCI node is supported; a bridge chain must be
             * represented and resolved before it can select an HBA safely. */
            if (node_length != 6u || have_pci || have_sata)
                return PROS_AHCI_ENOTSUP;
            function_number = node[4];
            device_number = node[5];
            if (function_number > 7u || device_number > 31u)
                return PROS_AHCI_EINVAL;
            have_pci = 1u;
        } else if (node[0] == 0x03u && node[1] == 0x12u) {
            /* SATA Messaging Device Path, fixed 10-byte node. */
            if (node_length != 10u || !have_pci || have_sata)
                return PROS_AHCI_EINVAL;
            port_number = ahci_load_le16(node + 4u);
            multiplier = ahci_load_le16(node + 6u);
            lun = ahci_load_le16(node + 8u);
            if (port_number == 0xFFFFu || port_number >= PROS_AHCI_MAX_PORTS)
                return PROS_AHCI_EINVAL;
            if (multiplier != 0xFFFFu || lun != 0u)
                return PROS_AHCI_ENOTSUP;
            have_sata = 1u;
        }

        offset += node_length;
    }

    if (!found_end || offset != device_path_size || !have_pci || !have_sata)
        return PROS_AHCI_EINVAL;

    /* UEFI PCI nodes carry only device/function. Require one match across the
     * entire enumerated inventory instead of guessing a bus or bridge path. */
    for (uint32_t i = 0u; i < inventory_count; ++i) {
        const struct pros_pci_device *candidate = &inventory[i];
        if (candidate->slot != device_number ||
            candidate->function != function_number)
            continue;
        if (matched)
            return PROS_AHCI_EIO;
        matched = candidate;
    }
    if (!matched)
        return PROS_AHCI_ENODEV;
    if (matched->slot >= 32u || matched->function >= 8u ||
        matched->class_code != AHCI_PCI_CLASS_STORAGE ||
        matched->subclass != AHCI_PCI_SUBCLASS_SATA ||
        matched->prog_if != AHCI_PCI_PROGIF_AHCI)
        return PROS_AHCI_ENOTSUP;

    if (read_config32(read_context, matched->bus, matched->slot,
                      matched->function, 0x00u, &id_word) != PROS_PCI_OK ||
        read_config32(read_context, matched->bus, matched->slot,
                      matched->function, 0x08u, &class_word) != PROS_PCI_OK)
        return PROS_AHCI_EIO;
    if ((uint16_t)id_word == 0xFFFFu ||
        (uint16_t)id_word != matched->vendor_id ||
        (uint16_t)(id_word >> 16) != matched->device_id)
        return PROS_AHCI_ENODEV;
    if ((uint8_t)(class_word >> 24) != AHCI_PCI_CLASS_STORAGE ||
        (uint8_t)(class_word >> 16) != AHCI_PCI_SUBCLASS_SATA ||
        (uint8_t)(class_word >> 8) != AHCI_PCI_PROGIF_AHCI)
        return PROS_AHCI_ENOTSUP;
    if ((uint8_t)(class_word >> 24) != matched->class_code ||
        (uint8_t)(class_word >> 16) != matched->subclass ||
        (uint8_t)(class_word >> 8) != matched->prog_if)
        return PROS_AHCI_EIO;

    result.bus = matched->bus;
    result.slot = matched->slot;
    result.function = matched->function;
    result.port = (uint8_t)port_number;
    *location = result;
    return PROS_AHCI_OK;
}

static void ahci_zero(void *address, uint64_t size)
{
    volatile uint8_t *bytes = (volatile uint8_t *)address;
    for (uint64_t i = 0u; i < size; ++i)
        bytes[i] = 0u;
}

static void ahci_copy(void *destination, const void *source, uint64_t size)
{
    uint8_t *dst = (uint8_t *)destination;
    const uint8_t *src = (const uint8_t *)source;
    for (uint64_t i = 0u; i < size; ++i)
        dst[i] = src[i];
}

static volatile uint32_t *ahci_port_registers(
    const struct pros_ahci_controller *controller, uint32_t port_number)
{
    uint64_t offset = AHCI_REG_PORT_BASE +
                      (uint64_t)port_number * AHCI_REG_PORT_SIZE;
    if (!controller || !controller->registers ||
        port_number >= controller->port_count ||
        offset + AHCI_REG_PORT_SIZE > controller->mapped_bar.size)
        return 0;
    return controller->registers + (uint32_t)(offset / sizeof(uint32_t));
}

static int ahci_wait_register(volatile uint32_t *reg,
                              uint32_t mask, uint32_t expected)
{
    if (!reg)
        return PROS_AHCI_EINVAL;
    for (uint32_t spin = 0u; spin < AHCI_WAIT_SPINS; ++spin) {
        if ((*reg & mask) == expected)
            return PROS_AHCI_OK;
        __asm__ volatile ("pause" ::: "memory");
    }
    return PROS_AHCI_ETIMEOUT;
}

static int ahci_os_handoff(struct pros_ahci_controller *controller)
{
    volatile uint32_t *cap2;
    volatile uint32_t *bohc;
    uint32_t value;

    cap2 = controller->registers + AHCI_REG_CAP2 / 4u;
    if ((*cap2 & AHCI_CAP2_BOH) == 0u)
        return PROS_AHCI_OK;
    bohc = controller->registers + AHCI_REG_BOHC / 4u;
    value = *bohc;
    *bohc = value | AHCI_BOHC_OOS;
    for (uint32_t spin = 0u; spin < AHCI_WAIT_SPINS; ++spin) {
        value = *bohc;
        if ((value & (AHCI_BOHC_BOS | AHCI_BOHC_BB)) == 0u)
            return PROS_AHCI_OK;
        __asm__ volatile ("pause" ::: "memory");
    }
    return PROS_AHCI_ETIMEOUT;
}

static int ahci_hba_reset(struct pros_ahci_controller *controller)
{
    volatile uint32_t *ghc;
    uint32_t value;
    int rc;

    rc = ahci_os_handoff(controller);
    if (rc != PROS_AHCI_OK)
        return rc;
    ghc = controller->registers + AHCI_REG_GHC / 4u;
    value = *ghc;
    *ghc = (value & ~AHCI_GHC_IE) | AHCI_GHC_HR;
    rc = ahci_wait_register(ghc, AHCI_GHC_HR, 0u);
    if (rc != PROS_AHCI_OK)
        return rc;
    /* AHCI Enable is restored only after the HBA reset has completed. */
    *ghc = (*ghc & ~AHCI_GHC_IE) | AHCI_GHC_AE;
    return PROS_AHCI_OK;
}

static int ahci_stop_port(volatile uint32_t *port)
{
    volatile uint32_t *cmd;
    int rc;
    if (!port)
        return PROS_AHCI_EINVAL;
    cmd = port + 0x18u / 4u;
    *cmd &= ~AHCI_PX_CMD_ST;
    rc = ahci_wait_register(cmd, AHCI_PX_CMD_CR, 0u);
    if (rc != PROS_AHCI_OK)
        return rc;
    *cmd &= ~AHCI_PX_CMD_FRE;
    rc = ahci_wait_register(cmd, AHCI_PX_CMD_FR, 0u);
    return rc;
}

static int ahci_dma_alloc_pinned(
    const struct pros_dma_device *device, uint64_t size,
    struct pros_dma_buffer *buffer)
{
    int rc = pros_dma_alloc(device, size, PROSENJIT_PAGE_SIZE, buffer);
    if (rc != PROS_DMA_OK)
        return rc == PROS_DMA_ENOMEM ? PROS_AHCI_ENOMEM : PROS_AHCI_EIO;
    rc = pros_dma_pin(device, buffer);
    if (rc != PROS_DMA_OK) {
        (void)pros_dma_free(buffer);
        return PROS_AHCI_EIO;
    }
    return PROS_AHCI_OK;
}

static int ahci_dma_release_one(const struct pros_dma_device *device,
                                struct pros_dma_buffer *buffer)
{
    int rc;
    if (!buffer || buffer->allocation_id == 0u)
        return PROS_AHCI_OK;
    if (buffer->pin_count != 0u) {
        rc = pros_dma_unpin(device, buffer);
        if (rc != PROS_DMA_OK)
            return PROS_AHCI_EIO;
    }
    rc = pros_dma_free(buffer);
    if (rc != PROS_DMA_OK) {
        if (buffer->pin_count == 0u)
            (void)pros_dma_pin(device, buffer);
        return PROS_AHCI_EIO;
    }
    return PROS_AHCI_OK;
}

static int ahci_port_release_dma(struct pros_ahci_port *port)
{
    int result = PROS_AHCI_OK;
    const struct pros_dma_device *device;
    if (!port || !port->controller)
        return PROS_AHCI_EINVAL;
    device = &port->controller->dma_device;
    if (ahci_dma_release_one(device, &port->data_buffer) != PROS_AHCI_OK)
        result = PROS_AHCI_EIO;
    if (ahci_dma_release_one(device, &port->command_table) != PROS_AHCI_OK)
        result = PROS_AHCI_EIO;
    if (ahci_dma_release_one(device, &port->received_fis) != PROS_AHCI_OK)
        result = PROS_AHCI_EIO;
    if (ahci_dma_release_one(device, &port->command_list) != PROS_AHCI_OK)
        result = PROS_AHCI_EIO;
    if (result == PROS_AHCI_OK)
        port->resources_live = 0u;
    return result;
}

static int ahci_port_allocate_dma(struct pros_ahci_port *port)
{
    const struct pros_dma_device *device = &port->controller->dma_device;
    port->resources_live = 1u;
    if (ahci_dma_alloc_pinned(device, AHCI_COMMAND_LIST_BYTES,
                              &port->command_list) != PROS_AHCI_OK)
        goto fail;
    if (ahci_dma_alloc_pinned(device, AHCI_RECEIVED_FIS_BYTES,
                              &port->received_fis) != PROS_AHCI_OK)
        goto fail;
    if (ahci_dma_alloc_pinned(device, AHCI_COMMAND_TABLE_BYTES,
                              &port->command_table) != PROS_AHCI_OK)
        goto fail;
    if (ahci_dma_alloc_pinned(device, PROS_AHCI_TRANSFER_BYTES,
                              &port->data_buffer) != PROS_AHCI_OK)
        goto fail;
    port->resources_live = 1u;
    return PROS_AHCI_OK;
fail:
    (void)ahci_port_release_dma(port);
    return PROS_AHCI_ENOMEM;
}

static void ahci_set_dma_address(volatile uint32_t *low,
                                 volatile uint32_t *high,
                                 uint64_t address)
{
    *low = (uint32_t)address;
    *high = (uint32_t)(address >> 32);
}

static int ahci_start_port(struct pros_ahci_port *port,
                           volatile uint32_t *registers)
{
    uint32_t command;
    uint64_t list_address, fis_address;
    volatile uint32_t *clb, *clbu, *fb, *fbu;

    if (!port || !registers || !port->resources_live)
        return PROS_AHCI_EINVAL;
    list_address = port->command_list.bus_address;
    fis_address = port->received_fis.bus_address;
    if ((list_address & 1023u) != 0u || (fis_address & 255u) != 0u ||
        list_address > UINT32_MAX || fis_address > UINT32_MAX)
        return PROS_AHCI_EINVAL;

    clb = registers + 0x00u / 4u;
    clbu = registers + 0x04u / 4u;
    fb = registers + 0x08u / 4u;
    fbu = registers + 0x0Cu / 4u;
    ahci_set_dma_address(clb, clbu, list_address);
    ahci_set_dma_address(fb, fbu, fis_address);

    {
        struct ahci_command_header *headers =
            (struct ahci_command_header *)port->command_list.virtual_address;
        ahci_zero(headers, AHCI_COMMAND_LIST_BYTES);
        headers[0].command_table_base =
            (uint32_t)port->command_table.bus_address;
        headers[0].command_table_base_upper =
            (uint32_t)(port->command_table.bus_address >> 32);
    }
    ahci_zero(port->received_fis.virtual_address, AHCI_RECEIVED_FIS_BYTES);
    ahci_zero(port->command_table.virtual_address, AHCI_COMMAND_TABLE_BYTES);
    ahci_zero(port->data_buffer.virtual_address, AHCI_IDENTIFY_BYTES);

    *(registers + 0x10u / 4u) = 0xFFFFFFFFu; /* PxIS: write-one-to-clear. */
    *(registers + 0x30u / 4u) = 0xFFFFFFFFu; /* PxSERR: write-one-to-clear. */
    command = *(registers + 0x18u / 4u);
    command &= ~(AHCI_PX_CMD_ST | AHCI_PX_CMD_FRE);
    command |= AHCI_PX_CMD_FRE;
    *(registers + 0x18u / 4u) = command;
    if (ahci_wait_register(registers + 0x18u / 4u,
                           AHCI_PX_CMD_FR, AHCI_PX_CMD_FR) != PROS_AHCI_OK)
        return PROS_AHCI_ETIMEOUT;
    command = *(registers + 0x18u / 4u) | AHCI_PX_CMD_ST;
    *(registers + 0x18u / 4u) = command;
    return ahci_wait_register(registers + 0x18u / 4u,
                              AHCI_PX_CMD_CR, AHCI_PX_CMD_CR);
}

static int ahci_command_lock(struct pros_ahci_port *port)
{
    uint32_t expected = 0u;
    return __atomic_compare_exchange_n(&port->io_lock, &expected, 1u, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED);
}

static void ahci_command_unlock(struct pros_ahci_port *port)
{
    __atomic_store_n(&port->io_lock, 0u, __ATOMIC_RELEASE);
}

static int ahci_execute_locked(struct pros_ahci_port *port,
                               uint8_t command, uint64_t lba,
                               uint16_t sector_count, uint8_t write,
                               uint32_t data_bytes)
{
    volatile uint32_t *registers;
    struct ahci_command_header *header;
    struct ahci_command_table *table;
    struct ahci_fis_reg_h2d *fis;
    volatile uint32_t *task_file;
    volatile uint32_t *interrupt_status;
    volatile uint32_t *command_issue;

    if (!port || port->faulted || !port->resources_live ||
        data_bytes > PROS_AHCI_TRANSFER_BYTES)
        return PROS_AHCI_ESTATE;
    registers = ahci_port_registers(port->controller, port->port_number);
    if (!registers)
        return PROS_AHCI_ESTATE;
    task_file = registers + 0x20u / 4u;
    interrupt_status = registers + 0x10u / 4u;
    command_issue = registers + 0x38u / 4u;

    if (ahci_wait_register(command_issue, 1u, 0u) != PROS_AHCI_OK ||
        ahci_wait_register(task_file, AHCI_PX_TFD_BSY | AHCI_PX_TFD_DRQ, 0u)
            != PROS_AHCI_OK) {
        port->faulted = 1u;
        return PROS_AHCI_ETIMEOUT;
    }

    header = (struct ahci_command_header *)port->command_list.virtual_address;
    table = (struct ahci_command_table *)port->command_table.virtual_address;
    ahci_zero(table, AHCI_COMMAND_TABLE_BYTES);
    header[0].flags = (uint16_t)(5u | (write ? (1u << 6) : 0u));
    header[0].prdt_length = data_bytes != 0u ? 1u : 0u;
    header[0].transferred_bytes = 0u;

    fis = (struct ahci_fis_reg_h2d *)table->command_fis;
    fis->type = AHCI_FIS_TYPE_REG_H2D;
    fis->flags = AHCI_FIS_COMMAND;
    fis->command = command;
    fis->device = 0x40u;
    if (port->lba48) {
        fis->lba0 = (uint8_t)lba;
        fis->lba1 = (uint8_t)(lba >> 8);
        fis->lba2 = (uint8_t)(lba >> 16);
        fis->lba3 = (uint8_t)(lba >> 24);
        fis->lba4 = (uint8_t)(lba >> 32);
        fis->lba5 = (uint8_t)(lba >> 40);
        fis->count_low = (uint8_t)sector_count;
        fis->count_high = (uint8_t)(sector_count >> 8);
    } else if (sector_count != 0u) {
        if (lba > 0x0FFFFFFFu ||
            (uint64_t)sector_count > 0x10000000ULL - lba)
            return PROS_AHCI_ENOTSUP;
        fis->lba0 = (uint8_t)lba;
        fis->lba1 = (uint8_t)(lba >> 8);
        fis->lba2 = (uint8_t)(lba >> 16);
        fis->device = (uint8_t)(0x40u | ((lba >> 24) & 0x0Fu));
        fis->count_low = (uint8_t)sector_count;
    }

    if (data_bytes != 0u) {
        if (data_bytes == 0u || data_bytes > PROS_AHCI_TRANSFER_BYTES ||
            port->data_buffer.bus_address > UINT32_MAX)
            return PROS_AHCI_EINVAL;
        table->prdt[0].data_base =
            (uint32_t)port->data_buffer.bus_address;
        table->prdt[0].data_base_upper =
            (uint32_t)(port->data_buffer.bus_address >> 32);
        table->prdt[0].reserved = 0u;
        table->prdt[0].byte_count = data_bytes - 1u;
    }

    *interrupt_status = 0xFFFFFFFFu;
    *(registers + 0x30u / 4u) = 0xFFFFFFFFu;
    __asm__ volatile ("mfence" ::: "memory");
    *command_issue = 1u;

    for (uint32_t spin = 0u; spin < AHCI_WAIT_SPINS; ++spin) {
        uint32_t ci = *command_issue;
        uint32_t is = *interrupt_status;
        uint32_t tfd = *task_file;
        if ((is & AHCI_PX_IS_TFES) != 0u ||
            (tfd & (AHCI_PX_TFD_ERR | AHCI_PX_TFD_DF)) != 0u) {
            port->faulted = 1u;
            *interrupt_status = 0xFFFFFFFFu;
            *(registers + 0x30u / 4u) = 0xFFFFFFFFu;
            return PROS_AHCI_EIO;
        }
        if ((ci & 1u) == 0u) {
            *interrupt_status = 0xFFFFFFFFu;
            *(registers + 0x30u / 4u) = 0xFFFFFFFFu;
            __asm__ volatile ("mfence" ::: "memory");
            return PROS_AHCI_OK;
        }
        __asm__ volatile ("pause" ::: "memory");
    }
    port->faulted = 1u;
    return PROS_AHCI_ETIMEOUT;
}

static int ahci_identify(struct pros_ahci_port *port,
                         uint16_t identify[256])
{
    int rc;
    if (!port || !identify || !port->resources_live)
        return PROS_AHCI_EINVAL;
    ahci_zero(port->data_buffer.virtual_address, AHCI_IDENTIFY_BYTES);
    rc = pros_dma_sync_for_device(&port->data_buffer, 0u,
                                  AHCI_IDENTIFY_BYTES,
                                  PROS_DMA_FROM_DEVICE);
    if (rc != PROS_DMA_OK)
        return PROS_AHCI_EIO;
    if (!ahci_command_lock(port))
        return PROS_AHCI_EBUSY;
    rc = ahci_execute_locked(port, AHCI_ATA_CMD_IDENTIFY, 0u, 0u, 0u,
                             AHCI_IDENTIFY_BYTES);
    ahci_command_unlock(port);
    if (rc != PROS_AHCI_OK)
        return rc;
    if (pros_dma_sync_for_cpu(&port->data_buffer, 0u,
                              AHCI_IDENTIFY_BYTES,
                              PROS_DMA_FROM_DEVICE) != PROS_DMA_OK)
        return PROS_AHCI_EIO;
    ahci_copy(identify, port->data_buffer.virtual_address,
              AHCI_IDENTIFY_BYTES);
    return PROS_AHCI_OK;
}

static int ahci_parse_identify(struct pros_ahci_port *port,
                               const uint16_t identify[256])
{
    uint64_t sectors = 0u;
    uint16_t word83, word82, word106;
    int lba48_valid;

    if (!port || !identify)
        return PROS_AHCI_EINVAL;
    /* AHCI SATA root selection accepts ATA disks only, not ATAPI or PMP. */
    if ((identify[0] & 0x8000u) != 0u ||
        (identify[49] & (1u << 9)) == 0u)
        return PROS_AHCI_ENOTSUP;

    word83 = identify[83];
    word82 = identify[82];
    word106 = identify[106];
    lba48_valid = (word83 & 0xC000u) == 0x4000u &&
                  (word83 & (1u << 10)) != 0u;
    if (lba48_valid) {
        sectors = (uint64_t)identify[100] |
                  ((uint64_t)identify[101] << 16) |
                  ((uint64_t)identify[102] << 32) |
                  ((uint64_t)identify[103] << 48);
        if (sectors == 0u || sectors > (1ULL << 48))
            return PROS_AHCI_ENOTSUP;
        port->lba48 = 1u;
        if ((word83 & (1u << 13)) != 0u)
            port->flush_command = AHCI_ATA_CMD_FLUSH_EXT;
        else if ((word82 & (1u << 12)) != 0u)
            port->flush_command = AHCI_ATA_CMD_FLUSH;
    } else {
        sectors = (uint32_t)identify[60] |
                  ((uint32_t)identify[61] << 16);
        if (sectors == 0u)
            return PROS_AHCI_ENOTSUP;
        port->lba48 = 0u;
        if ((word82 & (1u << 12)) != 0u)
            port->flush_command = AHCI_ATA_CMD_FLUSH;
    }

    /* Reject non-512-byte logical sectors until the partition parser supports
     * 4Kn metadata. Word 106 is meaningful only when its validity bits are 01. */
    if ((word106 & 0xC000u) == 0x4000u &&
        (word106 & (1u << 12)) != 0u) {
        uint32_t logical_words = (uint32_t)identify[117] |
                                 ((uint32_t)identify[118] << 16);
        if (logical_words != 256u)
            return PROS_AHCI_ENOTSUP;
    }
    port->sector_count = sectors;
    return PROS_AHCI_OK;
}

static int ahci_port_read(struct pros_block_device *device, uint64_t lba,
                          uint32_t count, void *buffer)
{
    struct pros_ahci_port *port =
        device ? (struct pros_ahci_port *)device->private_data : 0;
    uint8_t *destination = (uint8_t *)buffer;
    uint32_t remaining = count;

    if (!port || !buffer || !port->active || port->faulted)
        return PROS_BLOCK_EIO;
    if (!ahci_command_lock(port))
        return PROS_BLOCK_EIO;
    while (remaining != 0u) {
        uint32_t chunk = remaining > PROS_AHCI_TRANSFER_SECTORS
                       ? PROS_AHCI_TRANSFER_SECTORS : remaining;
        uint32_t bytes = chunk * 512u;
        uint8_t command;
        int rc;

        if (port->lba48)
            command = AHCI_ATA_CMD_READ_DMA_EXT;
        else
            command = AHCI_ATA_CMD_READ_DMA;
        if (pros_dma_sync_for_device(&port->data_buffer, 0u, bytes,
                                     PROS_DMA_FROM_DEVICE) != PROS_DMA_OK) {
            ahci_command_unlock(port);
            return PROS_BLOCK_EIO;
        }
        rc = ahci_execute_locked(port, command, lba, (uint16_t)chunk,
                                 0u, bytes);
        if (rc != PROS_AHCI_OK ||
            pros_dma_sync_for_cpu(&port->data_buffer, 0u, bytes,
                                  PROS_DMA_FROM_DEVICE) != PROS_DMA_OK) {
            ahci_command_unlock(port);
            return PROS_BLOCK_EIO;
        }
        ahci_copy(destination, port->data_buffer.virtual_address, bytes);
        destination += bytes;
        remaining -= chunk;
        if (remaining != 0u)
            lba += chunk;
    }
    ahci_command_unlock(port);
    return PROS_BLOCK_OK;
}

static int ahci_port_write(struct pros_block_device *device, uint64_t lba,
                           uint32_t count, const void *buffer)
{
    struct pros_ahci_port *port =
        device ? (struct pros_ahci_port *)device->private_data : 0;
    const uint8_t *source = (const uint8_t *)buffer;
    uint32_t remaining = count;

    if (!port || !buffer || !port->active || port->faulted)
        return PROS_BLOCK_EIO;
    if (!ahci_command_lock(port))
        return PROS_BLOCK_EIO;
    while (remaining != 0u) {
        uint32_t chunk = remaining > PROS_AHCI_TRANSFER_SECTORS
                       ? PROS_AHCI_TRANSFER_SECTORS : remaining;
        uint32_t bytes = chunk * 512u;
        uint8_t command = port->lba48 ? AHCI_ATA_CMD_WRITE_DMA_EXT
                                      : AHCI_ATA_CMD_WRITE_DMA;
        int rc;

        ahci_copy(port->data_buffer.virtual_address, source, bytes);
        if (pros_dma_sync_for_device(&port->data_buffer, 0u, bytes,
                                     PROS_DMA_TO_DEVICE) != PROS_DMA_OK) {
            ahci_command_unlock(port);
            return PROS_BLOCK_EIO;
        }
        rc = ahci_execute_locked(port, command, lba, (uint16_t)chunk,
                                 1u, bytes);
        if (rc != PROS_AHCI_OK ||
            pros_dma_sync_for_cpu(&port->data_buffer, 0u, bytes,
                                  PROS_DMA_TO_DEVICE) != PROS_DMA_OK) {
            ahci_command_unlock(port);
            return PROS_BLOCK_EIO;
        }
        source += bytes;
        remaining -= chunk;
        if (remaining != 0u)
            lba += chunk;
    }
    ahci_command_unlock(port);
    return PROS_BLOCK_OK;
}

static int ahci_port_flush(struct pros_block_device *device)
{
    struct pros_ahci_port *port =
        device ? (struct pros_ahci_port *)device->private_data : 0;
    int rc;
    if (!port || !port->active || port->faulted ||
        port->flush_command == 0u)
        return PROS_BLOCK_ENOTSUP;
    if (!ahci_command_lock(port))
        return PROS_BLOCK_EIO;
    rc = ahci_execute_locked(port, port->flush_command, 0u, 0u, 0u, 0u);
    ahci_command_unlock(port);
    return rc == PROS_AHCI_OK ? PROS_BLOCK_OK : PROS_BLOCK_EIO;
}

int pros_ahci_controller_init(
    struct pros_ahci_controller *controller,
    const struct pros_pci_device *device)
{
    struct pros_pci_device device_copy;
    struct pros_pci_bar bar;
    uint32_t cap, port_count, required_bytes;
    uint64_t dma_id;
    int rc;

    if (!controller || !device ||
        device->class_code != AHCI_PCI_CLASS_STORAGE ||
        device->subclass != AHCI_PCI_SUBCLASS_SATA ||
        device->prog_if != AHCI_PCI_PROGIF_AHCI)
        return PROS_AHCI_EINVAL;
    device_copy = *device;
    ahci_zero(controller, sizeof(*controller));
    controller->pci = device_copy;

    rc = pci_enable_memory_space(&controller->pci);
    if (rc != PROS_PCI_OK)
        return PROS_AHCI_EIO;
    rc = pci_get_bar(&controller->pci, AHCI_BAR_INDEX, &bar);
    if (rc != PROS_PCI_OK || bar.is_io || bar.prefetchable ||
        bar.base == 0u || bar.size < 0x100u)
        return PROS_AHCI_ENOTSUP;
    rc = pci_map_mmio_bar_resource(&controller->pci, &bar,
                                   &controller->mapped_bar);
    if (rc != PROS_PCI_OK)
        return PROS_AHCI_EIO;
    if (controller->mapped_bar.size < 0x100u) {
        pci_unmap_mmio_bar(&controller->mapped_bar);
        ahci_zero(controller, sizeof(*controller));
        return PROS_AHCI_EIO;
    }
    controller->registers =
        (volatile uint32_t *)(uintptr_t)controller->mapped_bar.virtual_address;
    cap = *(controller->registers + AHCI_REG_CAP / 4u);
    port_count = (cap & 0x1Fu) + 1u;
    required_bytes = AHCI_REG_PORT_BASE + port_count * AHCI_REG_PORT_SIZE;
    if (port_count == 0u || port_count > PROS_AHCI_MAX_PORTS ||
        controller->mapped_bar.size < required_bytes) {
        pci_unmap_mmio_bar(&controller->mapped_bar);
        ahci_zero(controller, sizeof(*controller));
        return PROS_AHCI_ENOTSUP;
    }
    controller->port_count = port_count;
    controller->implemented_ports =
        *(controller->registers + AHCI_REG_PI / 4u);

    dma_id = AHCI_DMA_DEVICE_TAG |
             ((uint64_t)device_copy.bus << 16) |
             ((uint64_t)device_copy.slot << 8) |
             (uint64_t)device_copy.function;
    controller->dma_device.device_id = dma_id;
    controller->dma_device.dma_mask = AHCI_DMA_MASK;
    controller->dma_device.segment_boundary_mask = 0u;
    controller->dma_device.max_segment_size = AHCI_DMA_MAX_SEGMENT;

    rc = ahci_hba_reset(controller);
    if (rc != PROS_AHCI_OK) {
        pci_unmap_mmio_bar(&controller->mapped_bar);
        ahci_zero(controller, sizeof(*controller));
        return rc;
    }
    rc = pci_enable_bus_master(&controller->pci);
    if (rc != PROS_PCI_OK) {
        pci_unmap_mmio_bar(&controller->mapped_bar);
        ahci_zero(controller, sizeof(*controller));
        return PROS_AHCI_EIO;
    }
    controller->ready = 1u;
    return PROS_AHCI_OK;
}

int pros_ahci_probe_port(struct pros_ahci_controller *controller,
                         uint8_t port_number,
                         struct pros_block_device **block_device)
{
    struct pros_ahci_port *port;
    volatile uint32_t *registers;
    uint32_t ssts, signature;
    uint16_t identify[256];
    int rc;

    if (!controller || !controller->ready || !block_device ||
        port_number >= controller->port_count ||
        port_number >= PROS_AHCI_MAX_PORTS)
        return PROS_AHCI_EINVAL;
    *block_device = 0;
    if ((controller->implemented_ports & (1u << port_number)) == 0u)
        return PROS_AHCI_ENODEV;
    port = &controller->ports[port_number];
    if (port->active || port->resources_live)
        return PROS_AHCI_EBUSY;
    registers = ahci_port_registers(controller, port_number);
    if (!registers)
        return PROS_AHCI_ESTATE;

    ssts = *(registers + 0x28u / 4u);
    signature = *(registers + 0x24u / 4u);
    if ((ssts & AHCI_SSTS_DET_MASK) != AHCI_SSTS_DET_PRESENT ||
        ((ssts & AHCI_SSTS_IPM_MASK) >> 8) != AHCI_SSTS_IPM_ACTIVE)
        return PROS_AHCI_ENODEV;
    if (signature != AHCI_SIG_ATA)
        return PROS_AHCI_ENOTSUP;

    port->controller = controller;
    port->port_number = port_number;
    rc = ahci_stop_port(registers);
    if (rc != PROS_AHCI_OK)
        return rc;
    rc = ahci_port_allocate_dma(port);
    if (rc != PROS_AHCI_OK)
        return rc;
    rc = ahci_start_port(port, registers);
    if (rc != PROS_AHCI_OK)
        goto fail_stop;

    rc = ahci_identify(port, identify);
    if (rc != PROS_AHCI_OK)
        goto fail_stop;
    rc = ahci_parse_identify(port, identify);
    if (rc != PROS_AHCI_OK)
        goto fail_stop;
    /* A writable native root must have a real ATA flush command. */
    if (port->flush_command == 0u) {
        rc = PROS_AHCI_ENOTSUP;
        goto fail_stop;
    }
    rc = block_device_init(&port->block, 512u, port->sector_count,
                           ahci_port_read, ahci_port_write, port);
    if (rc != PROS_BLOCK_OK)
        goto fail_stop;
    if (port->flush_command != 0u &&
        block_device_set_flush(&port->block, ahci_port_flush) != PROS_BLOCK_OK)
        goto fail_stop;

    port->active = 1u;
    port->faulted = 0u;
    *block_device = &port->block;
    return PROS_AHCI_OK;

fail_stop:
    if (ahci_stop_port(registers) != PROS_AHCI_OK) {
        port->faulted = 1u;
        return PROS_AHCI_EIO; /* Keep pinned DMA if the HBA may still own it. */
    }
    if (ahci_port_release_dma(port) != PROS_AHCI_OK) {
        port->faulted = 1u;
        return PROS_AHCI_EIO;
    }
    port->controller = 0;
    return rc;
}

int pros_ahci_discover_uefi_boot_device(
    const void *device_path, uint32_t device_path_size,
    const struct pros_pci_device *inventory, uint32_t inventory_count,
    pros_ahci_pci_config_read_fn read_config32, void *read_context,
    struct pros_ahci_controller *controller,
    struct pros_block_device **block_device)
{
    struct pros_ahci_location location;
    const struct pros_pci_device *matched = 0;
    struct pros_block_device *selected = 0;
    int rc;

    if (!controller || !block_device || !inventory)
        return PROS_AHCI_EINVAL;
    *block_device = 0;
    rc = pros_ahci_resolve_uefi_sata_path(
        device_path, device_path_size, inventory, inventory_count,
        read_config32, read_context, &location);
    if (rc != PROS_AHCI_OK)
        return rc;

    for (uint32_t i = 0u; i < inventory_count; ++i) {
        if (inventory[i].bus == location.bus &&
            inventory[i].slot == location.slot &&
            inventory[i].function == location.function) {
            if (matched)
                return PROS_AHCI_EIO;
            matched = &inventory[i];
        }
    }
    if (!matched)
        return PROS_AHCI_ENODEV;

    rc = pros_ahci_controller_init(controller, matched);
    if (rc != PROS_AHCI_OK)
        return rc;
    rc = pros_ahci_probe_port(controller, location.port, &selected);
    if (rc != PROS_AHCI_OK) {
        (void)pros_ahci_controller_shutdown(controller);
        return rc;
    }
    rc = block_device_register(selected);
    if (rc != PROS_BLOCK_OK) {
        (void)pros_ahci_controller_shutdown(controller);
        return rc == PROS_BLOCK_ENOSPC ? PROS_AHCI_ENOMEM :
                                         PROS_AHCI_EBUSY;
    }
    *block_device = selected;
    return PROS_AHCI_OK;
}

int pros_ahci_controller_shutdown(struct pros_ahci_controller *controller)
{
    if (!controller || !controller->ready)
        return PROS_AHCI_EINVAL;
    for (uint32_t i = 0u; i < controller->port_count; ++i) {
        struct pros_ahci_port *port = &controller->ports[i];
        volatile uint32_t *registers;
        if (!port->resources_live)
            continue;
        /* The caller promises the mounted root is detached and no I/O
         * is in flight. Stop the engine before releasing any DMA pin. */
        registers = ahci_port_registers(controller, i);
        if (!registers || ahci_stop_port(registers) != PROS_AHCI_OK)
            return PROS_AHCI_EIO;
        if (ahci_port_release_dma(port) != PROS_AHCI_OK)
            return PROS_AHCI_EIO;
        port->active = 0u;
        port->controller = 0;
    }
    if (pci_disable_bus_master(&controller->pci) != PROS_PCI_OK)
        return PROS_AHCI_EIO;
    pci_unmap_mmio_bar(&controller->mapped_bar);
    ahci_zero(controller, sizeof(*controller));
    return PROS_AHCI_OK;
}

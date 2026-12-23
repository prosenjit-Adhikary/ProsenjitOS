#include "ata_pio.h"
#include "pci.h"

#define ATA_PRIMARY_BASE 0x1F0u
#define ATA_PRIMARY_CTRL 0x3F6u

#define ATA_REG_DATA      0u
#define ATA_REG_ERROR     1u
#define ATA_REG_FEATURES  1u
#define ATA_REG_SECCOUNT0 2u
#define ATA_REG_LBA0      3u
#define ATA_REG_LBA1      4u
#define ATA_REG_LBA2      5u
#define ATA_REG_HDDEVSEL  6u
#define ATA_REG_STATUS    7u
#define ATA_REG_COMMAND   7u

#define ATA_CMD_IDENTIFY       0xECu
#define ATA_CMD_READ_PIO       0x20u
#define ATA_CMD_READ_PIO_EXT   0x24u
#define ATA_CMD_WRITE_PIO      0x30u
#define ATA_CMD_WRITE_PIO_EXT  0x34u
#define ATA_CMD_CACHE_FLUSH    0xE7u
#define ATA_CMD_CACHE_FLUSH_EXT 0xEAu

#define ATA_SR_ERR  0x01u
#define ATA_SR_DRQ  0x08u
#define ATA_SR_SRV  0x10u
#define ATA_SR_DF   0x20u
#define ATA_SR_RDY  0x40u
#define ATA_SR_BSY  0x80u

#define ATA_TIMEOUT 1000000u
static int ata_io_try_lock(struct pros_ata_pio *ata)
{
    return __atomic_exchange_n(&ata->io_lock, 1u, __ATOMIC_ACQUIRE) == 0u;
}
static void ata_io_unlock(struct pros_ata_pio *ata)
{
    __atomic_store_n(&ata->io_lock, 0u, __ATOMIC_RELEASE);
}
static int ata_lba48_identify_valid(const uint16_t identify[256])
{
    return identify && (identify[83] & 0xC000u) == 0x4000u &&
           (identify[83] & (1u << 10)) != 0u;
}
static int ata_status_absent_or_floating(uint8_t status)
{
    /* ATA specifies 0x00 for no device; 0xFF is a floating bus. */
    return status == 0u || status == 0xFFu;
}

/* Classify terminal status before testing DRQ. */
static int ata_drq_terminal_status(uint8_t status)
{
    if (ata_status_absent_or_floating(status))
        return PROS_ATA_ENODEV;
    if (status & (ATA_SR_ERR | ATA_SR_DF))
        return PROS_ATA_EIO;
    return PROS_ATA_OK;
}

static uint8_t ata_select_flush_command(const uint16_t identify[256],
                                        uint8_t lba48)
{
    uint16_t command_sets;
    if (!identify)
        return 0u;

    command_sets = identify[83];
    /* Word 83 is valid only when bits 15:14 are exactly 01b. */
    if ((command_sets & 0xC000u) != 0x4000u ||
        (command_sets & (1u << 12)) == 0u)
        return 0u;

    if (lba48 && (command_sets & (1u << 13)) != 0u)
        return ATA_CMD_CACHE_FLUSH_EXT;
    return ATA_CMD_CACHE_FLUSH;
}

static int ata_flush_policy_selftest(void)
{
    uint16_t identify[256] = {0};
    if (!ata_status_absent_or_floating(0u) ||
        !ata_status_absent_or_floating(0xFFu) ||
        ata_status_absent_or_floating(0x40u))
        return PROS_ATA_EIO;

    identify[83] = 0x5000u; /* Valid word 83 + mandatory FLUSH CACHE. */
    if (ata_select_flush_command(identify, 0u) != ATA_CMD_CACHE_FLUSH ||
        ata_select_flush_command(identify, 1u) != ATA_CMD_CACHE_FLUSH)
        return PROS_ATA_EIO;

    identify[83] = 0x7000u; /* FLUSH CACHE EXT is independently advertised. */
    if (ata_select_flush_command(identify, 1u) != ATA_CMD_CACHE_FLUSH_EXT ||
        ata_select_flush_command(identify, 0u) != ATA_CMD_CACHE_FLUSH)
        return PROS_ATA_EIO;

    identify[83] = 0x4000u; /* Valid word, but no flush capability. */
    if (ata_select_flush_command(identify, 1u) != 0u)
        return PROS_ATA_EIO;

    identify[83] = 0x3000u; /* Invalid word-83 validity bits. */
    if (ata_select_flush_command(identify, 1u) != 0u)
        return PROS_ATA_EIO;
    identify[83] = 0x0400u; /* Validity 00b with capability bit set. */
    if (ata_lba48_identify_valid(identify))
        return PROS_ATA_EIO;
    identify[83] = 0x8400u; /* Validity 10b. */
    if (ata_lba48_identify_valid(identify))
        return PROS_ATA_EIO;
    identify[83] = 0xC400u; /* Validity 11b. */
    if (ata_lba48_identify_valid(identify))
        return PROS_ATA_EIO;
    identify[83] = 0x4000u; /* Validity 01b, but capability absent. */
    if (ata_lba48_identify_valid(identify))
        return PROS_ATA_EIO;
    identify[83] = 0x4400u; /* Validity 01b plus LBA48 support. */
    if (!ata_lba48_identify_valid(identify))
        return PROS_ATA_EIO;

    return PROS_ATA_OK;
}

static inline void ata_native_out8(uint16_t port, uint8_t value)
{
    __asm__ volatile ("outb %0, %1" : : "a"(value), "Nd"(port));
}

static inline uint8_t ata_native_in8(uint16_t port)
{
    uint8_t value;
    __asm__ volatile ("inb %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline uint16_t ata_native_in16(uint16_t port)
{
    uint16_t value;
    __asm__ volatile ("inw %1, %0" : "=a"(value) : "Nd"(port));
    return value;
}

static inline void ata_native_out16(uint16_t port, uint16_t value)
{
    __asm__ volatile ("outw %0, %1" : : "a"(value), "Nd"(port));
}

static inline void ata_out8(const struct pros_ata_pio *ata, uint16_t port,
                            uint8_t value)
{
    if (ata && ata->io_ops && ata->io_ops->out8)
        ata->io_ops->out8(ata->io_context, port, value);
    else
        ata_native_out8(port, value);
}

static inline uint8_t ata_in8(const struct pros_ata_pio *ata, uint16_t port)
{
    if (ata && ata->io_ops && ata->io_ops->in8)
        return ata->io_ops->in8(ata->io_context, port);
    return ata_native_in8(port);
}

static inline uint16_t ata_in16(const struct pros_ata_pio *ata, uint16_t port)
{
    if (ata && ata->io_ops && ata->io_ops->in16)
        return ata->io_ops->in16(ata->io_context, port);
    return ata_native_in16(port);
}

static inline void ata_out16(struct pros_ata_pio *ata, uint16_t port,
                             uint16_t value)
{
    if (ata && ata->io_ops && ata->io_ops->out16)
        ata->io_ops->out16(ata->io_context, port, value);
    else
        ata_native_out16(port, value);
}

static void ata_delay400ns(const struct pros_ata_pio *ata)
{
    (void)ata_in8(ata, ata->ctrl_base);
    (void)ata_in8(ata, ata->ctrl_base);
    (void)ata_in8(ata, ata->ctrl_base);
    (void)ata_in8(ata, ata->ctrl_base);
}

static int ata_wait_not_busy(const struct pros_ata_pio *ata)
{
    for (uint32_t i = 0u; i < ATA_TIMEOUT; ++i) {
        uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
        /* A floating/absent device must not look like an idle successful one. */
        if (status == 0u || status == 0xFFu)
            return PROS_ATA_ENODEV;
        if ((status & ATA_SR_BSY) == 0u)
            return PROS_ATA_OK;
    }
    return PROS_ATA_ETIMEOUT;
}

static int ata_wait_drq(const struct pros_ata_pio *ata)
{
    for (uint32_t i = 0u; i < ATA_TIMEOUT; ++i) {
        uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
        int terminal_rc = ata_drq_terminal_status(status);
        if (terminal_rc != PROS_ATA_OK)
            return terminal_rc;
        if (status & ATA_SR_DRQ)
            return PROS_ATA_OK;
        if (status & ATA_SR_BSY)
            continue;
        if ((status & ATA_SR_RDY) == 0u)
            continue;
    }
    return PROS_ATA_ETIMEOUT;
}

static void ata_select(const struct pros_ata_pio *ata, uint32_t lba)
{
    ata_out8(ata, ata->io_base + ATA_REG_HDDEVSEL,
             (uint8_t)(0xE0u | (ata->drive ? 0x10u : 0u) |
                       ((lba >> 24) & 0x0Fu)));
    ata_delay400ns(ata);
}

static int ata_identify(struct pros_ata_pio *ata)
{
    uint16_t identify[256];
    uint8_t status;
    uint32_t lba28_sectors;
    uint64_t lba48_sectors;

    ata_out8(ata, ata->io_base + ATA_REG_HDDEVSEL,
             (uint8_t)(0xA0u | (ata->drive ? 0x10u : 0u)));
    ata_delay400ns(ata);
    ata_out8(ata, ata->io_base + ATA_REG_SECCOUNT0, 0u);
    ata_out8(ata, ata->io_base + ATA_REG_LBA0, 0u);
    ata_out8(ata, ata->io_base + ATA_REG_LBA1, 0u);
    ata_out8(ata, ata->io_base + ATA_REG_LBA2, 0u);
    ata_out8(ata, ata->io_base + ATA_REG_COMMAND, ATA_CMD_IDENTIFY);

    status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
    if (ata_status_absent_or_floating(status))
        return PROS_ATA_ENODEV;
    if (status & ATA_SR_ERR)
        return PROS_ATA_ENOTSUP;
    {
        int rc = ata_wait_drq(ata);
        if (rc != PROS_ATA_OK)
            return rc;
    }

    for (uint32_t i = 0u; i < 256u; ++i)
        identify[i] = ata_in16(ata, ata->io_base + ATA_REG_DATA);

    /* Word 0 bit 15 identifies non-ATA packet devices. */
    if (identify[0] & 0x8000u)
        return PROS_ATA_ENOTSUP;

    lba28_sectors = (uint32_t)identify[60] |
                    ((uint32_t)identify[61] << 16);
    lba48_sectors = (uint64_t)identify[100] |
                    ((uint64_t)identify[101] << 16) |
                    ((uint64_t)identify[102] << 32) |
                    ((uint64_t)identify[103] << 48);

    if (lba48_sectors != 0u && ata_lba48_identify_valid(identify)) {
        ata->lba48 = 1u;
        ata->block.sector_count = lba48_sectors;
    } else if (lba28_sectors != 0u) {
        ata->lba48 = 0u;
        ata->block.sector_count = lba28_sectors;
    } else {
        return PROS_ATA_ENOTSUP;
    }

    ata->flush_command = ata_select_flush_command(identify, ata->lba48);
    ata->block.sector_size = 512u;
    return PROS_ATA_OK;
}

static void ata_trace_record(struct pros_ata_pio *ata, uint64_t lba,
                              uint32_t count, uint8_t write)
{
    struct pros_ata_trace_event *event;
    if (!ata)
        return;
    event = &ata->trace[ata->trace_head];
    event->lba = lba;
    event->count = count;
    event->write = write;
    ata->trace_head = (ata->trace_head + 1u) % PROS_ATA_TRACE_DEPTH;
    if (ata->trace_count < PROS_ATA_TRACE_DEPTH)
        ++ata->trace_count;
}

void pros_ata_pio_trace_reset(struct pros_ata_pio *ata)
{
    if (!ata || !ata_io_try_lock(ata))
        return;
    ata->trace_count = 0u;
    ata->trace_head = 0u;
    ata_io_unlock(ata);
}

int pros_ata_pio_trace_find(const struct pros_ata_pio *ata, uint64_t lba,
                            uint8_t write, uint64_t *trace_lba,
                            uint32_t *trace_count)
{
    struct pros_ata_pio *mutable_ata = (struct pros_ata_pio *)(uintptr_t)ata;
    int found = PROS_ATA_ENOTSUP;
    if (!ata || !trace_lba || !trace_count)
        return PROS_ATA_EINVAL;
    /* Trace writers execute under io_lock; readers must share that lock. */
    if (!ata_io_try_lock(mutable_ata))
        return PROS_ATA_EIO;
    for (uint32_t n = 0u; n < ata->trace_count; ++n) {
        uint32_t index = (ata->trace_head + PROS_ATA_TRACE_DEPTH - 1u - n) %
                         PROS_ATA_TRACE_DEPTH;
        const struct pros_ata_trace_event *event = &ata->trace[index];
        if (event->write == write && lba >= event->lba &&
            lba - event->lba < event->count) {
            *trace_lba = event->lba;
            *trace_count = event->count;
            found = PROS_ATA_OK;
            break;
        }
    }
    ata_io_unlock(mutable_ata);
    return found;
}

static int ata_prepare(struct pros_ata_pio *ata, uint64_t lba,
                       uint32_t count, uint8_t command)
{
    if (!ata || count == 0u || count > 256u ||
        !block_device_lba_range_valid(&ata->block, lba, count))
        return PROS_ATA_EINVAL;

    if (!ata->lba48 && lba > 0x0FFFFFFFu)
        return PROS_ATA_ENOTSUP;

    /*
     * PCI discovery probes both master and slave devices. The last probe may
     * have left the channel selected to an absent slave, so reselect this
     * device before reading Status or the master can be mistaken for absent.
     */
    if (ata->lba48) {
        ata_out8(ata, ata->io_base + ATA_REG_HDDEVSEL,
                 (uint8_t)(0xE0u | (ata->drive ? 0x10u : 0u)));
        ata_delay400ns(ata);
    } else {
        ata_select(ata, (uint32_t)lba);
    }

    /* A prior command may still own the task file; wait after selecting us. */
    {
        int rc = ata_wait_not_busy(ata);
        if (rc != PROS_ATA_OK)
            return rc;
    }
    {
        uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
        int status_rc = ata_drq_terminal_status(status);
        if (status_rc != PROS_ATA_OK || (status & ATA_SR_DRQ))
            return status_rc == PROS_ATA_ENODEV ? status_rc : PROS_ATA_EIO;
    }

    if (ata->lba48) {
        ata_out8(ata, ata->io_base + ATA_REG_SECCOUNT0, (uint8_t)(count >> 8));
        ata_out8(ata, ata->io_base + ATA_REG_LBA0, (uint8_t)(lba >> 24));
        ata_out8(ata, ata->io_base + ATA_REG_LBA1, (uint8_t)(lba >> 32));
        ata_out8(ata, ata->io_base + ATA_REG_LBA2, (uint8_t)(lba >> 40));

        ata_out8(ata, ata->io_base + ATA_REG_SECCOUNT0, (uint8_t)(count & 0xFFu));
        ata_out8(ata, ata->io_base + ATA_REG_LBA0, (uint8_t)lba);
        ata_out8(ata, ata->io_base + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        ata_out8(ata, ata->io_base + ATA_REG_LBA2, (uint8_t)(lba >> 16));
    } else {
        ata_out8(ata, ata->io_base + ATA_REG_SECCOUNT0,
                 (uint8_t)(count == 256u ? 0u : count));
        ata_out8(ata, ata->io_base + ATA_REG_LBA0, (uint8_t)lba);
        ata_out8(ata, ata->io_base + ATA_REG_LBA1, (uint8_t)(lba >> 8));
        ata_out8(ata, ata->io_base + ATA_REG_LBA2, (uint8_t)(lba >> 16));
    }

    ata_out8(ata, ata->io_base + ATA_REG_COMMAND, command);
    return PROS_ATA_OK;
}

static int ata_read_unlocked(struct pros_block_device *device, uint64_t lba,
                     uint32_t count, void *buffer)
{
    struct pros_ata_pio *ata = (struct pros_ata_pio *)device->private_data;
    uint8_t *dst = (uint8_t *)buffer;
    uint32_t remaining = count;

    if (!ata || !buffer || device->sector_size != 512u)
        return PROS_BLOCK_EINVAL;

    ata->last_io_stage = 0u;
    ata->last_io_error = PROS_ATA_OK;
    ata->last_io_status = 0u;

    while (remaining != 0u) {
        uint32_t chunk = remaining > 256u ? 256u : remaining;
        ata_trace_record(ata, lba, chunk, 0u);
        int rc = ata_prepare(ata, lba, chunk,
                             ata->lba48 ? ATA_CMD_READ_PIO_EXT :
                                          ATA_CMD_READ_PIO);
        if (rc != PROS_ATA_OK) {
            ata->last_io_stage = 1u;
            ata->last_io_error = rc;
            ata->last_io_status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
            return PROS_BLOCK_EIO;
        }

        for (uint32_t s = 0u; s < chunk; ++s) {
            rc = ata_wait_drq(ata);
            if (rc != PROS_ATA_OK) {
                ata->last_io_stage = 2u;
                ata->last_io_error = rc;
                ata->last_io_status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
                return PROS_BLOCK_EIO;
            }
            for (uint32_t w = 0u; w < 256u; ++w)
                ((uint16_t *)(void *)dst)[w] =
                    ata_in16(ata, ata->io_base + ATA_REG_DATA);
            dst += 512u;
        }
        /* Each PIO command must finish before the next task-file command. */
        rc = ata_wait_not_busy(ata);
        if (rc != PROS_ATA_OK) {
            ata->last_io_stage = 3u;
            ata->last_io_error = rc;
            ata->last_io_status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
            return PROS_BLOCK_EIO;
        }
        {
            uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
            if (ata_drq_terminal_status(status) != PROS_ATA_OK ||
                (status & ATA_SR_DRQ)) {
                ata->last_io_stage = 4u;
                ata->last_io_error = ata_drq_terminal_status(status);
                ata->last_io_status = status;
                return PROS_BLOCK_EIO;
            }
        }
        /* Only advance when another chunk remains. A request ending at
         * sector_count is valid, but sector_count itself is not a valid LBA. */
        if (remaining > chunk) {
            uint64_t next_lba;
            if (block_device_lba_add(device, lba, chunk, &next_lba) !=
                    PROS_BLOCK_OK) {
                ata->last_io_stage = 5u;
                ata->last_io_error = PROS_ATA_EINVAL;
                return PROS_BLOCK_EIO;
            }
            lba = next_lba;
        }
        remaining -= chunk;
    }
    return PROS_BLOCK_OK;
}

static int ata_read(struct pros_block_device *device, uint64_t lba,
                    uint32_t count, void *buffer)
{
    struct pros_ata_pio *ata;
    int rc;
    if (!device || !device->private_data)
        return PROS_BLOCK_EINVAL;
    ata = (struct pros_ata_pio *)device->private_data;
    if (!ata_io_try_lock(ata))
        return PROS_BLOCK_EIO;
    rc = ata_read_unlocked(device, lba, count, buffer);
    ata_io_unlock(ata);
    return rc;
}

static int ata_write_unlocked(struct pros_block_device *device, uint64_t lba,
                      uint32_t count, const void *buffer)
{
    struct pros_ata_pio *ata = (struct pros_ata_pio *)device->private_data;
    const uint8_t *src = (const uint8_t *)buffer;
    uint32_t remaining = count;

    if (!ata || !buffer || device->sector_size != 512u)
        return PROS_BLOCK_EINVAL;

    while (remaining != 0u) {
        uint32_t chunk = remaining > 256u ? 256u : remaining;
        ata_trace_record(ata, lba, chunk, 1u);
        int rc = ata_prepare(ata, lba, chunk,
                             ata->lba48 ? ATA_CMD_WRITE_PIO_EXT :
                                          ATA_CMD_WRITE_PIO);
        if (rc != PROS_ATA_OK)
            return PROS_BLOCK_EIO;

        for (uint32_t s = 0u; s < chunk; ++s) {
            rc = ata_wait_drq(ata);
            if (rc != PROS_ATA_OK)
                return PROS_BLOCK_EIO;
            for (uint32_t w = 0u; w < 256u; ++w)
                ata_out16(ata, ata->io_base + ATA_REG_DATA,
                          ((const uint16_t *)(const void *)src)[w]);
            src += 512u;
        }

        /* Wait for the device to finish the PIO write before issuing the
         * next command. The final data word only completes the host transfer;
         * the device may still have BSY asserted while committing the sector. */
        rc = ata_wait_not_busy(ata);
        if (rc != PROS_ATA_OK)
            return PROS_BLOCK_EIO;
        {
            uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
            if (ata_drq_terminal_status(status) != PROS_ATA_OK ||
                (status & ATA_SR_DRQ))
                return PROS_BLOCK_EIO;
        }

        /* Do not calculate a one-past-end LBA after the final chunk:
         * sector_count is a valid exclusive end, not a valid sector index. */
        if (remaining > chunk) {
            uint64_t next_lba;
            if (block_device_lba_add(device, lba, chunk, &next_lba) !=
                    PROS_BLOCK_OK)
                return PROS_BLOCK_EIO;
            lba = next_lba;
        }
        remaining -= chunk;
    }

    return PROS_BLOCK_OK;
}

static int ata_write(struct pros_block_device *device, uint64_t lba,
                     uint32_t count, const void *buffer)
{
    struct pros_ata_pio *ata;
    int rc;
    if (!device || !device->private_data)
        return PROS_BLOCK_EINVAL;
    ata = (struct pros_ata_pio *)device->private_data;
    if (!ata_io_try_lock(ata))
        return PROS_BLOCK_EIO;
    rc = ata_write_unlocked(device, lba, count, buffer);
    ata_io_unlock(ata);
    return rc;
}

static int ata_flush_unlocked(struct pros_block_device *device)
{
    struct pros_ata_pio *ata = (struct pros_ata_pio *)device->private_data;
    if (!ata)
        return PROS_BLOCK_EINVAL;
    if (ata->flush_command == 0u)
        return PROS_BLOCK_ENOTSUP;

    /* Do not issue a new command while the device is still processing one. */
    if (ata_wait_not_busy(ata) != PROS_ATA_OK)
        return PROS_BLOCK_EIO;
    {
        uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
        if (ata_drq_terminal_status(status) != PROS_ATA_OK ||
            (status & ATA_SR_DRQ))
            return PROS_BLOCK_EIO;
    }

    ata_out8(ata, ata->io_base + ATA_REG_COMMAND, ata->flush_command);
    ata_delay400ns(ata);
    if (ata_wait_not_busy(ata) != PROS_ATA_OK)
        return PROS_BLOCK_EIO;
    /* A flush can complete with BSY clear but still report device failure. */
    {
        uint8_t status = ata_in8(ata, ata->io_base + ATA_REG_STATUS);
        if (ata_drq_terminal_status(status) != PROS_ATA_OK ||
            (status & ATA_SR_DRQ))
            return PROS_BLOCK_EIO;
    }
    return PROS_BLOCK_OK;
}

static int ata_flush(struct pros_block_device *device)
{
    struct pros_ata_pio *ata;
    int rc;
    if (!device || !device->private_data)
        return PROS_BLOCK_EINVAL;
    ata = (struct pros_ata_pio *)device->private_data;
    if (!ata_io_try_lock(ata))
        return PROS_BLOCK_EIO;
    rc = ata_flush_unlocked(device);
    ata_io_unlock(ata);
    return rc;
}

struct ata_fake_io {
    uint8_t status[8];
    uint32_t status_count;
    uint32_t status_index;
    uint32_t status_reads;
    uint32_t fail_status_at;
    uint32_t data_in_words;
    uint32_t data_out_words;
    uint32_t sector_count;
    uint32_t sectors_remaining;
    uint32_t command_count;
    uint8_t dynamic_status;
    uint8_t injected_error;
    uint8_t device_selected;
    uint8_t selected_device;
    uint8_t status_before_select;
    uint8_t last_command;
};

static void ata_fake_out8(void *context, uint16_t port, uint8_t value)
{
    struct ata_fake_io *fake = (struct ata_fake_io *)context;
    if (!fake)
        return;
    if (port == ATA_PRIMARY_BASE + ATA_REG_HDDEVSEL) {
        fake->device_selected = 1u;
        fake->selected_device = value;
    }
    if (port == ATA_PRIMARY_BASE + ATA_REG_COMMAND)
        fake->last_command = value;
    if (!fake->dynamic_status)
        return;
    if (port == ATA_PRIMARY_BASE + ATA_REG_SECCOUNT0) {
        fake->sector_count = value;
    } else if (port == ATA_PRIMARY_BASE + ATA_REG_COMMAND &&
               (value == ATA_CMD_READ_PIO || value == ATA_CMD_WRITE_PIO)) {
        fake->sectors_remaining = fake->sector_count == 0u
            ? 256u : fake->sector_count;
        ++fake->command_count;
    }
}

static uint8_t ata_fake_in8(void *context, uint16_t port)
{
    struct ata_fake_io *fake = (struct ata_fake_io *)context;
    if (port != ATA_PRIMARY_BASE + ATA_REG_STATUS)
        return ATA_SR_RDY;
    ++fake->status_reads;
    if (!fake->device_selected) {
        fake->status_before_select = 1u;
        return 0u;
    }
    if (fake->fail_status_at != 0u &&
        fake->status_reads >= fake->fail_status_at)
        fake->injected_error = 1u;
    /* ATA ERR/DF remains latched until a new command/reset; keep it sticky. */
    if (fake->injected_error)
        return ATA_SR_ERR;
    if (fake->dynamic_status) {
        if (fake->sectors_remaining != 0u) {
            --fake->sectors_remaining;
            return ATA_SR_DRQ | ATA_SR_RDY;
        }
        return ATA_SR_RDY;
    }
    if (fake->status_index < fake->status_count)
        return fake->status[fake->status_index++];
    return ATA_SR_RDY;
}

static uint16_t ata_fake_in16(void *context, uint16_t port)
{
    struct ata_fake_io *fake = (struct ata_fake_io *)context;
    (void)port;
    ++fake->data_in_words;
    return 0xA55Au;
}

static void ata_fake_out16(void *context, uint16_t port, uint16_t value)
{
    struct ata_fake_io *fake = (struct ata_fake_io *)context;
    (void)port;
    (void)value;
    ++fake->data_out_words;
}

static const struct pros_ata_io_ops ata_fake_ops = {
    .out8 = ata_fake_out8,
    .in8 = ata_fake_in8,
    .in16 = ata_fake_in16,
    .out16 = ata_fake_out16
};

/* The data phase can finish while the device still reports a terminal error.
 * Both read and write callbacks must reject that final completion status. */
static int ata_final_completion_fault_selftest(void)
{
    struct pros_ata_pio ata = {0};
    struct ata_fake_io fake = {
        .status = { ATA_SR_RDY, ATA_SR_RDY, ATA_SR_DRQ | ATA_SR_RDY,
                    ATA_SR_RDY, ATA_SR_ERR },
        .status_count = 5u
    };
    uint8_t buffer[512] __attribute__((aligned(2)));

    ata.io_base = ATA_PRIMARY_BASE;
    ata.ctrl_base = ATA_PRIMARY_CTRL;
    ata.io_ops = &ata_fake_ops;
    ata.io_context = &fake;
    if (block_device_init(&ata.block, 512u, 32u,
                          ata_read, ata_write, &ata) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    if (block_device_read(&ata.block, 4u, 1u, buffer) != PROS_BLOCK_EIO ||
        fake.data_in_words != 256u || fake.status_index != 5u)
        return PROS_ATA_EIO;

    fake.status_index = 0u;
    fake.data_out_words = 0u;
    if (block_device_write(&ata.block, 4u, 1u, buffer) != PROS_BLOCK_EIO ||
        fake.data_out_words != 256u || fake.status_index != 5u)
        return PROS_ATA_EIO;
    return PROS_ATA_OK;
}

/*
 * Sweep a sticky ATA ERR injection over every status poll reached by a
 * successful two-sector PIO command. The same matrix covers read and write.
 */
static int ata_status_poll_fault_sweep_selftest(void)
{
    struct pros_ata_pio ata = {0};
    struct ata_fake_io fake = { .dynamic_status = 1u };
    uint8_t buffer[1024] __attribute__((aligned(2)));
    uint32_t successful_status_reads;

    ata.io_base = ATA_PRIMARY_BASE;
    ata.ctrl_base = ATA_PRIMARY_CTRL;
    ata.io_ops = &ata_fake_ops;
    ata.io_context = &fake;
    if (block_device_init(&ata.block, 512u, 32u,
                          ata_read, ata_write, &ata) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    if (block_device_read(&ata.block, 4u, 2u, buffer) != PROS_BLOCK_OK ||
        fake.status_reads == 0u || fake.data_in_words != 512u)
        return PROS_ATA_EIO;
    successful_status_reads = fake.status_reads;

    for (uint32_t fail_at = 1u; fail_at <= successful_status_reads; ++fail_at) {
        fake = (struct ata_fake_io){
            .dynamic_status = 1u,
            .fail_status_at = fail_at
        };
        if (block_device_read(&ata.block, 4u, 2u, buffer) != PROS_BLOCK_EIO ||
            fake.status_reads < fail_at ||
            fake.data_in_words > 512u)
            return PROS_ATA_EIO;
    }

    for (uint32_t fail_at = 1u; fail_at <= successful_status_reads; ++fail_at) {
        fake = (struct ata_fake_io){
            .dynamic_status = 1u,
            .fail_status_at = fail_at
        };
        if (block_device_write(&ata.block, 4u, 2u, buffer) != PROS_BLOCK_EIO ||
            fake.status_reads < fail_at ||
            fake.data_out_words > 512u)
            return PROS_ATA_EIO;
    }

    return PROS_ATA_OK;
}

/* Exercise the real chunking loop at 257 sectors: one 256-sector command
 * followed by a one-sector command, for both read and write. */
static int ata_chunk_boundary_selftest(void)
{
    struct pros_ata_pio ata = {0};
    struct ata_fake_io fake = { .dynamic_status = 1u };
    static uint8_t buffer[257u * 512u] __attribute__((aligned(2)));
    const uint32_t expected_words = 257u * 256u;

    ata.io_base = ATA_PRIMARY_BASE;
    ata.ctrl_base = ATA_PRIMARY_CTRL;
    ata.io_ops = &ata_fake_ops;
    ata.io_context = &fake;
    if (block_device_init(&ata.block, 512u, 512u,
                          ata_read, ata_write, &ata) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    if (block_device_read(&ata.block, 10u, 257u, buffer) != PROS_BLOCK_OK ||
        fake.command_count != 2u || fake.data_in_words != expected_words ||
        fake.sectors_remaining != 0u)
        return PROS_ATA_EIO;

    fake.sector_count = 0u;
    fake.sectors_remaining = 0u;
    fake.command_count = 0u;
    fake.data_out_words = 0u;
    if (block_device_write(&ata.block, 10u, 257u, buffer) != PROS_BLOCK_OK ||
        fake.command_count != 2u || fake.data_out_words != expected_words ||
        fake.sectors_remaining != 0u)
        return PROS_ATA_EIO;
    return PROS_ATA_OK;
}

/* Exercise the real block read/write callbacks with an injected failure on
 * sector two. Sector one transfers fully; sector two must fail before data
 * transfer and the public block API must not report a partial success. */
static int ata_multi_sector_fault_selftest(void)
{
    struct pros_ata_pio ata = {0};
    struct ata_fake_io fake = {
        .status = { ATA_SR_RDY, ATA_SR_RDY,
                    ATA_SR_DRQ | ATA_SR_RDY, ATA_SR_ERR },
        .status_count = 4u
    };
    uint8_t buffer[1024] __attribute__((aligned(2)));

    ata.io_base = ATA_PRIMARY_BASE;
    ata.ctrl_base = ATA_PRIMARY_CTRL;
    ata.io_ops = &ata_fake_ops;
    ata.io_context = &fake;
    if (block_device_init(&ata.block, 512u, 32u,
                          ata_read, ata_write, &ata) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    if (block_device_read(&ata.block, 4u, 2u, buffer) != PROS_BLOCK_EIO ||
        fake.data_in_words != 256u || fake.status_index != 4u)
        return PROS_ATA_EIO;

    fake.status_index = 0u;
    fake.data_out_words = 0u;
    if (block_device_write(&ata.block, 4u, 2u, buffer) != PROS_BLOCK_EIO ||
        fake.data_out_words != 256u || fake.status_index != 4u)
        return PROS_ATA_EIO;

    return PROS_ATA_OK;
}

int pros_ata_pio_probe_at(struct pros_ata_pio *ata, uint16_t io_base,
                          uint16_t ctrl_base, uint8_t drive)
{
    int rc;
    if (!ata || drive > 1u || io_base == 0u || ctrl_base == 0u ||
        io_base > 0xFFF8u || ctrl_base > 0xFFFCu ||
        (io_base & 7u) != 0u)
        return PROS_ATA_EINVAL;

    /* Probe always selects native port I/O; injected ops are test-only. */
    ata->io_ops = 0;
    ata->io_context = 0;
    ata->io_base = io_base;
    ata->ctrl_base = ctrl_base;
    ata->drive = drive;
    ata->identity.valid = 0u;
    ata->identity.host_bus = PROS_ATA_IDENTITY_NONE;
    ata->identity.pci_bus = 0u;
    ata->identity.pci_slot = 0u;
    ata->identity.pci_function = 0u;
    ata->identity.channel = 0u;
    ata->identity.device = 0u;
    ata->lba48 = 0u;
    ata->flush_command = 0u;
    __atomic_store_n(&ata->io_lock, 0u, __ATOMIC_RELAXED);
    pros_ata_pio_trace_reset(ata);

    rc = block_device_init(&ata->block, 512u, 1u,
                           ata_read, ata_write, ata);
    if (rc != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    rc = ata_identify(ata);
    if (rc != PROS_ATA_OK)
        return rc;

    return block_device_set_flush(&ata->block, ata_flush) == PROS_BLOCK_OK
        ? PROS_ATA_OK : PROS_ATA_EIO;
}

int pros_ata_pio_probe(struct pros_ata_pio *ata)
{
    return pros_ata_pio_probe_at(ata, ATA_PRIMARY_BASE, ATA_PRIMARY_CTRL, 0u);
}

int pros_ata_pio_set_pci_identity(struct pros_ata_pio *ata, uint8_t bus,
                                  uint8_t slot, uint8_t function,
                                  uint8_t channel)
{
    if (!ata || slot >= 32u || function >= 8u || channel > 1u ||
        ata->drive > 1u || !ata->block.read || ata->block.sector_count == 0u)
        return PROS_ATA_EINVAL;

    ata->identity.valid = 1u;
    ata->identity.host_bus = PROS_ATA_IDENTITY_PCI;
    ata->identity.pci_bus = bus;
    ata->identity.pci_slot = slot;
    ata->identity.pci_function = function;
    ata->identity.channel = channel;
    ata->identity.device = ata->drive;
    return PROS_ATA_OK;
}

static void ata_pci_discovery_rollback(struct pros_ata_pio *ata_devices,
                                       uint32_t count)
{
    while (count != 0u) {
        --count;
        (void)block_device_unregister(&ata_devices[count].block);
        ata_devices[count].identity.valid = 0u;
    }
}

int pros_ata_pio_discover_pci(const struct pros_pci_device *pci_devices,
                              uint32_t pci_count,
                              struct pros_ata_pio *ata_devices,
                              uint32_t capacity, uint32_t *found)
{
    uint32_t discovered = 0u;

    if (!found || (!pci_devices && pci_count != 0u) ||
        (!ata_devices && capacity != 0u) || capacity == 0u ||
        capacity > PROS_ATA_MAX_DISCOVERED_DEVICES)
        return PROS_ATA_EINVAL;
    *found = 0u;

    for (uint32_t i = 0u; i < pci_count; ++i) {
        const struct pros_pci_device *device = &pci_devices[i];
        struct pros_pci_ide_interface ide;
        int rc;

        if (device->class_code != PROS_PCI_IDE_CLASS ||
            device->subclass != PROS_PCI_IDE_SUBCLASS)
            continue;
        if (pci_ide_interface_decode(device, &ide) != PROS_PCI_OK)
            continue;
        /* PIO discovery must not inherit firmware-enabled DMA authority. */
        if (pci_disable_bus_master(device) != PROS_PCI_OK ||
            pci_enable_io_space(device) != PROS_PCI_OK)
            continue;

        for (uint8_t channel = 0u; channel < 2u; ++channel) {
            struct pros_pci_bar command_bar = {0};
            struct pros_pci_bar control_bar = {0};
            struct pros_pci_ide_channel_resources resources;
            uint8_t primary = channel == 0u;
            uint8_t native_mode = primary ? ide.primary_native_mode
                                          : ide.secondary_native_mode;
            const struct pros_pci_bar *command = 0;
            const struct pros_pci_bar *control = 0;

            if (native_mode) {
                uint8_t bar_index = primary ? 0u : 2u;
                rc = pci_get_bar(device, bar_index, &command_bar);
                if (rc != PROS_PCI_OK)
                    continue;
                rc = pci_get_bar(device, (uint8_t)(bar_index + 1u),
                                 &control_bar);
                if (rc != PROS_PCI_OK)
                    continue;
                command = &command_bar;
                control = &control_bar;
            }

            rc = pci_ide_channel_resources_decode(&ide, primary, command,
                                                   control, &resources);
            if (rc != PROS_PCI_OK)
                continue;

            for (uint8_t drive = 0u; drive < 2u; ++drive) {
                struct pros_ata_pio *ata;
                if (discovered >= capacity) {
                    ata_pci_discovery_rollback(ata_devices, discovered);
                    return PROS_ATA_ENOSPC;
                }
                ata = &ata_devices[discovered];
                rc = pros_ata_pio_probe_at(ata, resources.command_port,
                                           resources.control_port, drive);
                if (rc != PROS_ATA_OK)
                    continue;
                rc = pros_ata_pio_set_pci_identity(
                    ata, device->bus, device->slot, device->function, channel);
                if (rc != PROS_ATA_OK) {
                    ata_pci_discovery_rollback(ata_devices, discovered);
                    return rc;
                }
                rc = block_device_register(&ata->block);
                if (rc != PROS_BLOCK_OK) {
                    ata_pci_discovery_rollback(ata_devices, discovered);
                    return rc == PROS_BLOCK_ENOSPC ? PROS_ATA_ENOSPC
                                                    : PROS_ATA_EIO;
                }
                ++discovered;
            }
        }
    }

    *found = discovered;
    return PROS_ATA_OK;
}


static int ata_device_select_before_status_selftest(void)
{
    struct pros_ata_pio ata = {0};
    struct ata_fake_io fake = { .dynamic_status = 1u };

    ata.io_base = ATA_PRIMARY_BASE;
    ata.ctrl_base = ATA_PRIMARY_CTRL;
    ata.drive = 0u;
    ata.lba48 = 1u;
    ata.io_ops = &ata_fake_ops;
    ata.io_context = &fake;
    if (block_device_init(&ata.block, 512u, 32u, ata_read, ata_write,
                          &ata) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    if (ata_prepare(&ata, 4u, 1u, ATA_CMD_READ_PIO_EXT) != PROS_ATA_OK ||
        !fake.device_selected || fake.status_before_select ||
        fake.selected_device != 0xE0u ||
        fake.last_command != ATA_CMD_READ_PIO_EXT ||
        fake.status_reads == 0u)
        return PROS_ATA_EIO;

    fake = (struct ata_fake_io){ .dynamic_status = 1u };
    ata.drive = 1u;
    ata.io_context = &fake;
    if (ata_prepare(&ata, 4u, 1u, ATA_CMD_READ_PIO_EXT) != PROS_ATA_OK ||
        !fake.device_selected || fake.status_before_select ||
        fake.selected_device != 0xF0u)
        return PROS_ATA_EIO;

    return PROS_ATA_OK;
}

int pros_ata_pio_selftest(void)
{
    struct pros_ata_pio ata;
    uint8_t sector[512];
    struct pros_ata_pio lock_probe = {0};
    uint64_t trace_lba = 0u;
    if (pros_ata_pio_probe_at(0, 0x1F0u, 0x3F6u, 0u) !=
            PROS_ATA_EINVAL ||
        pros_ata_pio_probe_at(&ata, 0x1F0u, 0x3F6u, 2u) !=
            PROS_ATA_EINVAL ||
        pros_ata_pio_probe_at(&ata, 0x1F1u, 0x3F6u, 0u) !=
            PROS_ATA_EINVAL ||
        pros_ata_pio_probe_at(&ata, 0u, 0x3F6u, 0u) !=
            PROS_ATA_EINVAL ||
        pros_ata_pio_probe_at(&ata, 0x1F0u, 0u, 0u) !=
            PROS_ATA_EINVAL)
        return PROS_ATA_EINVAL;
    uint32_t trace_count = 0u;

    if (!ata_io_try_lock(&lock_probe) || ata_io_try_lock(&lock_probe))
        return PROS_ATA_EIO;
    if (pros_ata_pio_trace_find(&lock_probe, 0u, 0u,
                                &trace_lba, &trace_count) != PROS_ATA_EIO) {
        ata_io_unlock(&lock_probe);
        return PROS_ATA_EIO;
    }
    ata_io_unlock(&lock_probe);
    if (!ata_io_try_lock(&lock_probe))
        return PROS_ATA_EIO;
    ata_io_unlock(&lock_probe);
    if (pros_ata_pio_trace_find(&lock_probe, 0u, 0u,
                                &trace_lba, &trace_count) != PROS_ATA_ENOTSUP)
        return PROS_ATA_EIO;

    if (ata_flush_policy_selftest() != PROS_ATA_OK ||
        ata_device_select_before_status_selftest() != PROS_ATA_OK ||
        ata_multi_sector_fault_selftest() != PROS_ATA_OK ||
        ata_final_completion_fault_selftest() != PROS_ATA_OK ||
        ata_chunk_boundary_selftest() != PROS_ATA_OK ||
        ata_status_poll_fault_sweep_selftest() != PROS_ATA_OK)
        return PROS_ATA_EIO;

    /* FS-11: terminal per-sector status classification. */
    if (ata_drq_terminal_status(0u) != PROS_ATA_ENODEV ||
        ata_drq_terminal_status(0xFFu) != PROS_ATA_ENODEV ||
        ata_drq_terminal_status(ATA_SR_ERR) != PROS_ATA_EIO ||
        ata_drq_terminal_status(ATA_SR_DF) != PROS_ATA_EIO ||
        ata_drq_terminal_status(ATA_SR_BSY) != PROS_ATA_OK ||
        ata_drq_terminal_status(ATA_SR_RDY) != PROS_ATA_OK ||
        ata_drq_terminal_status(ATA_SR_DRQ | ATA_SR_RDY) != PROS_ATA_OK)
        return PROS_ATA_EIO;

    int rc = pros_ata_pio_probe(&ata);
    if (rc != PROS_ATA_OK)
        return rc;

    if (pros_ata_pio_set_pci_identity(&ata, 0u, 1u, 1u, 0u) !=
            PROS_ATA_OK ||
        ata.identity.valid != 1u ||
        ata.identity.host_bus != PROS_ATA_IDENTITY_PCI ||
        ata.identity.pci_bus != 0u || ata.identity.pci_slot != 1u ||
        ata.identity.pci_function != 1u || ata.identity.channel != 0u ||
        ata.identity.device != 0u ||
        pros_ata_pio_set_pci_identity(&ata, 0u, 32u, 1u, 0u) !=
            PROS_ATA_EINVAL ||
        pros_ata_pio_set_pci_identity(&ata, 0u, 1u, 1u, 2u) !=
            PROS_ATA_EINVAL)
        return PROS_ATA_EIO;

    if (block_device_read(&ata.block, 0u, 1u, sector) != PROS_BLOCK_OK)
        return PROS_ATA_EIO;

    /* A real disk read must provide the conventional MBR signature or a
     * non-partitioned volume may be present. Do not guess a filesystem. */
    if ((sector[510] != 0x55u || sector[511] != 0xAAu) &&
        !(sector[0] == 0u && sector[1] == 0u))
        return PROS_ATA_EIO;

    return PROS_ATA_OK;
}

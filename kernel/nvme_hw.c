#include "nvme.h"
#include "memory.h"
#include <stddef.h>

#define NVME_REG_CAP       0x00u
#define NVME_REG_VS        0x08u
#define NVME_REG_INTMS     0x0Cu
#define NVME_REG_CC        0x14u
#define NVME_REG_CSTS      0x1Cu
#define NVME_REG_AQA       0x24u
#define NVME_REG_ASQ       0x28u
#define NVME_REG_ACQ       0x30u
#define NVME_REG_DOORBELL  0x1000u
#define NVME_CC_EN         (1u << 0)
#define NVME_CSTS_RDY      (1u << 0)
#define NVME_CSTS_CFS      (1u << 1)
#define NVME_CC_IOSQES     (6u << 16)
#define NVME_CC_IOCQES     (4u << 20)
#define NVME_ADMIN_IDENTIFY 0x06u
#define NVME_ADMIN_SET_FEATURES 0x09u
#define NVME_FEATURE_NUMBER_OF_QUEUES 0x07u
#define NVME_ADMIN_CREATE_IO_CQ 0x05u
#define NVME_ADMIN_CREATE_IO_SQ 0x01u
#define NVME_IO_FLUSH 0x00u
#define NVME_IO_WRITE 0x01u
#define NVME_IO_READ 0x02u
#define NVME_ADMIN_QID 0u
#define NVME_IO_QID 1u
#define NVME_DMA_MASK 0xFFFFFFFFULL
#define NVME_DMA_MAX_SEGMENT (1ULL << 30)

static uint32_t nvme_hw_read32(const volatile uint8_t *bar, uint32_t offset)
{
    uint32_t value = *(volatile const uint32_t *)(const volatile void *)(bar + offset);
    __asm__ volatile ("lfence" ::: "memory");
    return value;
}
static uint64_t nvme_hw_read64(const volatile uint8_t *bar, uint32_t offset)
{
    uint64_t value = *(volatile const uint64_t *)(const volatile void *)(bar + offset);
    __asm__ volatile ("lfence" ::: "memory");
    return value;
}
static void nvme_hw_write32(volatile uint8_t *bar, uint32_t offset, uint32_t value)
{
    __asm__ volatile ("sfence" ::: "memory");
    *(volatile uint32_t *)(volatile void *)(bar + offset) = value;
    __asm__ volatile ("sfence" ::: "memory");
}
static void nvme_hw_write64(volatile uint8_t *bar, uint32_t offset, uint64_t value)
{
    __asm__ volatile ("sfence" ::: "memory");
    *(volatile uint64_t *)(volatile void *)(bar + offset) = value;
    __asm__ volatile ("sfence" ::: "memory");
}
static uint32_t nvme_le32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static int nvme_dma_alloc_pinned(struct pros_nvme_controller *c, uint64_t bytes,
                                 struct pros_dma_buffer *b)
{
    int rc = pros_dma_alloc(&c->dma_device, bytes, PROSENJIT_PAGE_SIZE, b);
    if (rc != PROS_DMA_OK) return PROS_NVME_EIO;
    rc = pros_dma_pin(&c->dma_device, b);
    if (rc != PROS_DMA_OK) {
        (void)pros_dma_free(b);
        return PROS_NVME_EIO;
    }
    return PROS_NVME_OK;
}
static int nvme_dma_release(struct pros_nvme_controller *c,
                            struct pros_dma_buffer *b)
{
    int rc = PROS_DMA_OK;
    if (!b || !b->physical_address) return PROS_NVME_OK;
    if (b->pin_count && pros_dma_unpin(&c->dma_device, b) != PROS_DMA_OK)
        return PROS_NVME_EIO;
    rc = pros_dma_free(b);
    return rc == PROS_DMA_OK ? PROS_NVME_OK : PROS_NVME_EIO;
}
#ifdef PROS_NVME_HOST_TEST
int pros_nvme_test_dma_release(struct pros_nvme_controller *c,
                               struct pros_dma_buffer *b)
{
    return nvme_dma_release(c, b);
}
#endif
static int nvme_sync_device(struct pros_dma_buffer *b,
                            enum pros_dma_direction direction)
{
    return pros_dma_sync_for_device(b, 0u, b->size, direction) == PROS_DMA_OK ?
           PROS_NVME_OK : PROS_NVME_EIO;
}
static int nvme_sync_cpu(struct pros_dma_buffer *b,
                         uint64_t offset, uint64_t length,
                         enum pros_dma_direction direction)
{
    return pros_dma_sync_for_cpu(b, offset, length, direction) == PROS_DMA_OK ?
           PROS_NVME_OK : PROS_NVME_EIO;
}
static int nvme_doorbell(struct pros_nvme_controller *c, uint32_t qid,
                         uint8_t cq, uint32_t value)
{
    uint64_t offset = 0u;
    if (pros_nvme_doorbell_offset(qid, cq, c->caps.doorbell_stride_shift,
                                  &offset) != PROS_NVME_OK ||
        offset > c->bar.size || sizeof(uint32_t) > c->bar.size - offset ||
        offset > UINT32_MAX)
        return PROS_NVME_EOVERFLOW;
    nvme_hw_write32((volatile uint8_t *)(uintptr_t)c->bar.virtual_address,
                    (uint32_t)offset, value);
    return PROS_NVME_OK;
}
static int nvme_wait_ready(struct pros_nvme_controller *c, uint8_t ready)
{
    volatile uint8_t *bar = (volatile uint8_t *)(uintptr_t)c->bar.virtual_address;
    for (uint32_t i = 0u; i < PROS_NVME_CONTROLLER_POLL_BUDGET; ++i) {
        uint32_t status = nvme_hw_read32(bar, NVME_REG_CSTS);
        if (status & NVME_CSTS_CFS) return PROS_NVME_EIO;
        if (((status & NVME_CSTS_RDY) != 0u) == (ready != 0u))
            return PROS_NVME_OK;
        __asm__ volatile ("pause" ::: "memory");
    }
    return PROS_NVME_EAGAIN;
}
static int nvme_queue_allocate(struct pros_nvme_controller *c,
                               struct pros_nvme_queue *q, uint32_t qid,
                               uint16_t depth)
{
    if (!c || !q || depth < 2u) return PROS_NVME_EINVAL;
    *q = (struct pros_nvme_queue){0};
    if (nvme_dma_alloc_pinned(c, (uint64_t)depth * sizeof(struct pros_nvme_command),
                              &q->submission) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    if (nvme_dma_alloc_pinned(c, (uint64_t)depth * sizeof(struct pros_nvme_completion),
                              &q->completion) != PROS_NVME_OK) {
        if (nvme_dma_release(c, &q->submission) != PROS_NVME_OK)
            c->failed = 1u;
        return PROS_NVME_EIO;
    }
    q->depth = depth;
    q->queue_id = qid;
    q->phase = 1u;
    if (nvme_sync_device(&q->submission, PROS_DMA_TO_DEVICE) != PROS_NVME_OK ||
        nvme_sync_device(&q->completion, PROS_DMA_FROM_DEVICE) != PROS_NVME_OK) {
        int completion_rc = nvme_dma_release(c, &q->completion);
        int submission_rc = nvme_dma_release(c, &q->submission);
        if (completion_rc != PROS_NVME_OK || submission_rc != PROS_NVME_OK)
            c->failed = 1u;
        else
            *q = (struct pros_nvme_queue){0};
        return PROS_NVME_EIO;
    }
    return PROS_NVME_OK;
}
static int nvme_queue_release(struct pros_nvme_controller *c,
                              struct pros_nvme_queue *q)
{
    int rc = PROS_NVME_OK;
    if (nvme_dma_release(c, &q->completion) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &q->submission) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (rc == PROS_NVME_OK) *q = (struct pros_nvme_queue){0};
    return rc;
}
static int nvme_submit(struct pros_nvme_controller *c,
                       struct pros_nvme_queue *q,
                       const struct pros_nvme_command *command)
{
    struct pros_nvme_command *sq;
    struct pros_nvme_completion *cq;
    uint16_t cid, next_tail;
    uint8_t expected_phase;
    int rc;
    if (!c || !q || !command || c->failed || q->depth < 2u)
        return PROS_NVME_ESTATE;
    sq = (struct pros_nvme_command *)q->submission.virtual_address;
    cq = (struct pros_nvme_completion *)q->completion.virtual_address;
    next_tail = (uint16_t)((q->sq_tail + 1u) % q->depth);
    if (next_tail == q->sq_head) return PROS_NVME_EAGAIN;
    cid = q->next_command_id++;
    expected_phase = q->phase;
    sq[q->sq_tail] = *command;
    sq[q->sq_tail].command_dword0 =
        (sq[q->sq_tail].command_dword0 & 0x0000FFFFu) | ((uint32_t)cid << 16);
    if (pros_dma_sync_for_device(&q->submission,
            (uint64_t)q->sq_tail * sizeof(*sq), sizeof(*sq),
            PROS_DMA_TO_DEVICE) != PROS_DMA_OK)
        return PROS_NVME_EIO;
    q->sq_tail = next_tail;
    if (nvme_doorbell(c, q->queue_id, 0u, q->sq_tail) != PROS_NVME_OK) {
        c->failed = 1u;
        return PROS_NVME_EIO;
    }
    for (uint32_t poll = 0u; poll < PROS_NVME_CONTROLLER_POLL_BUDGET; ++poll) {
        struct pros_nvme_completion completion;
        if (nvme_sync_cpu(&q->completion,
                (uint64_t)q->cq_head * sizeof(*cq), sizeof(*cq),
                PROS_DMA_FROM_DEVICE) != PROS_NVME_OK) {
            c->failed = 1u;
            return PROS_NVME_EIO;
        }
        completion = cq[q->cq_head];
        if ((completion.status & 1u) != q->phase) {
            __asm__ volatile ("pause" ::: "memory");
            continue;
        }
        if (completion.command_id != cid || completion.submission_queue_id != q->queue_id ||
            completion.submission_queue_head >= q->depth) {
            c->failed = 1u;
            return PROS_NVME_EIO;
        }
        q->sq_head = completion.submission_queue_head;
        q->cq_head = (uint16_t)((q->cq_head + 1u) % q->depth);
        if (q->cq_head == 0u) q->phase ^= 1u;
        rc = nvme_doorbell(c, q->queue_id, 1u, q->cq_head);
        if (rc != PROS_NVME_OK) {
            c->failed = 1u;
            return rc;
        }
        return pros_nvme_completion_check(&completion, expected_phase);
    }
    /* The command may still own every DMA address it was given. Quarantine. */
    c->failed = 1u;
    return PROS_NVME_EAGAIN;
}
static int nvme_admin_command(struct pros_nvme_controller *c,
                              struct pros_nvme_command *command)
{
    return nvme_submit(c, &c->admin, command);
}
static int nvme_identify(struct pros_nvme_controller *c, uint32_t nsid,
                         uint8_t cns, struct pros_dma_buffer *buffer)
{
    struct pros_nvme_command command = {0};
    if (pros_nvme_build_identify_command(&command, 0u, nsid, cns,
            buffer->bus_address, 0u) != PROS_NVME_OK)
        return PROS_NVME_EINVAL;
    if (nvme_sync_device(buffer, PROS_DMA_FROM_DEVICE) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    if (nvme_admin_command(c, &command) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    return nvme_sync_cpu(buffer, 0u, 4096u, PROS_DMA_FROM_DEVICE);
}
static int nvme_create_io_queues(struct pros_nvme_controller *c)
{
    struct pros_nvme_command command = {0};
    uint32_t qsize = (uint32_t)c->io.depth - 1u;
    /* Request one I/O SQ and one I/O CQ (zero-based counts in CDW11). */
    command.command_dword0 = NVME_ADMIN_SET_FEATURES;
    command.command_dword10 = NVME_FEATURE_NUMBER_OF_QUEUES;
    command.command_dword11 = 0u;
    if (nvme_admin_command(c, &command) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    if (nvme_queue_allocate(c, &c->io, NVME_IO_QID, c->admin.depth) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    command.command_dword0 = NVME_ADMIN_CREATE_IO_CQ;
    command.data_pointer1 = c->io.completion.bus_address;
    command.command_dword10 = NVME_IO_QID | (qsize << 16);
    command.command_dword11 = 1u; /* physically contiguous; interrupts disabled */
    if (nvme_admin_command(c, &command) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    command = (struct pros_nvme_command){0};
    command.command_dword0 = NVME_ADMIN_CREATE_IO_SQ;
    command.data_pointer1 = c->io.submission.bus_address;
    command.command_dword10 = NVME_IO_QID | (qsize << 16);
    command.command_dword11 = 1u | (NVME_IO_QID << 16);
    if (nvme_admin_command(c, &command) != PROS_NVME_OK)
        return PROS_NVME_EIO;
    return PROS_NVME_OK;
}
static int nvme_block_read(struct pros_block_device *block, uint64_t lba, uint32_t count, void *buffer);
static int nvme_block_write(struct pros_block_device *block, uint64_t lba, uint32_t count, const void *buffer);
static int nvme_block_flush(struct pros_block_device *block);

static int nvme_register_namespaces(struct pros_nvme_controller *c)
{
    uint32_t cursor = 0u;
    uint32_t scanned = 0u;
    for (uint32_t page = 0u; page < c->identify.namespace_count; ++page) {
        uint32_t last = cursor;
        if (nvme_identify(c, cursor, 2u, &c->identify_list) != PROS_NVME_OK)
            return PROS_NVME_EIO;
        const uint8_t *list = (const uint8_t *)c->identify_list.virtual_address;
        uint32_t entries = 0u;
        for (; entries < 1024u; ++entries) {
            uint32_t nsid = nvme_le32(list + (uint64_t)entries * 4u);
            struct pros_nvme_namespace geometry;
            struct pros_nvme_namespace_device *slot;
            if (nsid == 0u) break;
            if (nsid <= last) return PROS_NVME_EIO;
            if (scanned >= PROS_NVME_MAX_NAMESPACES)
                return PROS_NVME_EOVERFLOW;
            ++scanned;
            last = nsid;
            if (c->namespace_count >= PROS_NVME_MAX_NAMESPACES)
                return PROS_NVME_EOVERFLOW;
            if (nvme_identify(c, nsid, 0u, &c->identify_namespace) != PROS_NVME_OK)
                return PROS_NVME_EIO;
            if (pros_nvme_validate_namespace(
                    (const uint8_t *)c->identify_namespace.virtual_address,
                    &geometry) != PROS_NVME_OK ||
                (c->max_transfer_bytes != 0u &&
                 c->max_transfer_bytes < geometry.logical_block_size))
                continue;
            slot = &c->namespaces[c->namespace_count];
            slot->controller = c;
            slot->namespace_id = nsid;
            if (block_device_init(&slot->block, geometry.logical_block_size,
                    geometry.size_lbas, nvme_block_read, nvme_block_write, slot) != PROS_BLOCK_OK)
                return PROS_NVME_EIO;
            /* Install callbacks after the namespace identity is stable. */
            slot->active = 1u;
            ++c->namespace_count;
        }
        if (entries < 1024u || last == cursor) break;
        cursor = last;
    }
    return c->namespace_count ? PROS_NVME_OK : PROS_NVME_ENODEV;
}
static int nvme_register_namespaces_with_callbacks(struct pros_nvme_controller *c)
{
    for (uint32_t i = 0u; i < c->namespace_count; ++i) {
        struct pros_nvme_namespace_device *ns = &c->namespaces[i];
        ns->block.read = nvme_block_read;
        ns->block.write = nvme_block_write;
        if (block_device_set_flush(&ns->block, nvme_block_flush) != PROS_BLOCK_OK ||
            block_device_register(&ns->block) != PROS_BLOCK_OK)
            return PROS_NVME_EIO;
    }
    c->registered = 1u;
    return PROS_NVME_OK;
}
static int nvme_controller_quiesce(struct pros_nvme_controller *c)
{
    volatile uint8_t *bar;
    uint32_t cc;
    if (!c || !c->bar.virtual_address || c->bar.size < 0x38u)
        return PROS_NVME_EINVAL;
    bar = (volatile uint8_t *)(uintptr_t)c->bar.virtual_address;
    cc = nvme_hw_read32(bar, NVME_REG_CC);
    nvme_hw_write32(bar, NVME_REG_CC, cc & ~NVME_CC_EN);
    /* Revoke PCI DMA permission before waiting for the controller to stop. */
    if (pci_disable_bus_master(&c->pci) != PROS_PCI_OK)
        return PROS_NVME_EIO;
    if (nvme_wait_ready(c, 0u) != PROS_NVME_OK)
        return PROS_NVME_EAGAIN;
    nvme_hw_write32(bar, NVME_REG_AQA, 0u);
    nvme_hw_write64(bar, NVME_REG_ASQ, 0u);
    nvme_hw_write64(bar, NVME_REG_ACQ, 0u);
    (void)nvme_hw_read32(bar, NVME_REG_CSTS);
    return PROS_NVME_OK;
}
static int nvme_release_all(struct pros_nvme_controller *c)
{
    int rc = PROS_NVME_OK;
    int registry_error = 0;
    for (uint32_t i = 0u; i < c->namespace_count; ++i) {
        if (c->namespaces[i].active) {
            int unregister_rc = block_device_unregister(&c->namespaces[i].block);
            if (unregister_rc == PROS_BLOCK_OK ||
                unregister_rc == PROS_BLOCK_ENOENT)
                c->namespaces[i].active = 0u;
            else {
                registry_error = 1;
                rc = PROS_NVME_EIO;
            }
        }
    }
    if (nvme_queue_release(c, &c->io) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_queue_release(c, &c->admin) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &c->failed_prp) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &c->failed_data) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &c->identify_list) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &c->identify_namespace) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (nvme_dma_release(c, &c->identify_controller) != PROS_NVME_OK) rc = PROS_NVME_EIO;
    if (!registry_error) {
        c->namespace_count = 0u;
        c->registered = 0u;
    }
    if (rc != PROS_NVME_OK) c->failed = 1u;
    return rc;
}
static void nvme_recover_failed_controller(struct pros_nvme_controller *c)
{
    if (!c || !c->failed)
        return;
    if (nvme_controller_quiesce(c) == PROS_NVME_OK) {
        (void)nvme_release_all(c);
        pci_unmap_mmio_bar(&c->bar);
        c->initialized = 0u;
    }
}
static int nvme_startup_fail(struct pros_nvme_controller *c, int error)
{
    c->failed = 1u;
    if (nvme_controller_quiesce(c) == PROS_NVME_OK) {
        (void)nvme_release_all(c);
        pci_unmap_mmio_bar(&c->bar);
        c->initialized = 0u;
    }
    return error;
}
int pros_nvme_controller_start(const struct pros_pci_device *device,
                               struct pros_nvme_controller *c)
{
    struct pros_nvme_pci_probe probe;
    struct pros_pci_bar_assignment assignment = {0}, verify = {0};
    struct pros_pci_mmio_bar bootstrap = {0};
    struct pros_pci_bar bar = {0};
    struct pros_pci_mmio_bar mapped = {0};
    struct pros_pci_quiesce_proof proof = {0};
    volatile uint8_t *mmio;
    uint64_t expected_bar;
    uint32_t cc, qdepth;
    int rc;
    if (!device || !c || !pros_nvme_is_controller(device))
        return PROS_NVME_EINVAL;
    if (c->initialized || c->failed) return PROS_NVME_ESTATE;
    *c = (struct pros_nvme_controller){0};
    c->pci = *device;
    c->dma_device.device_id = ((uint64_t)device->bus << 24) |
        ((uint64_t)device->slot << 16) | ((uint64_t)device->function << 8) | 0x4Eu;
    if (c->dma_device.device_id == 0u) c->dma_device.device_id = 0x4E01u;
    c->dma_device.dma_mask = NVME_DMA_MASK;
    c->dma_device.segment_boundary_mask = 0u;
    c->dma_device.max_segment_size = NVME_DMA_MAX_SEGMENT;

    rc = pci_disable_bus_master(device);
    if (rc != PROS_PCI_OK) return PROS_NVME_EIO;
    rc = pros_nvme_probe_pci(device, &probe);
    if (rc != PROS_NVME_OK) return rc;
    rc = pci_read_bar_assignment(device, 0u, &assignment);
    if (rc != PROS_PCI_OK || assignment.is_io || assignment.base == 0u)
        return PROS_NVME_EIO;
    expected_bar = assignment.base;
    rc = pci_map_nvme_register_page(device, &assignment, &bootstrap);
    if (rc != PROS_PCI_OK) return PROS_NVME_EIO;
    mmio = (volatile uint8_t *)(uintptr_t)bootstrap.virtual_address;
    cc = nvme_hw_read32(mmio, NVME_REG_CC);
    if (nvme_hw_read32(mmio, NVME_REG_CSTS) & NVME_CSTS_CFS) {
        pci_unmap_mmio_bar(&bootstrap);
        return PROS_NVME_EIO;
    }
    if (cc & NVME_CC_EN) {
        nvme_hw_write32(mmio, NVME_REG_CC, cc & ~NVME_CC_EN);
        for (uint32_t i = 0u; i < PROS_NVME_CONTROLLER_POLL_BUDGET; ++i) {
            uint32_t status = nvme_hw_read32(mmio, NVME_REG_CSTS);
            if (status & NVME_CSTS_CFS) {
                pci_unmap_mmio_bar(&bootstrap);
                return PROS_NVME_EIO;
            }
            if ((status & NVME_CSTS_RDY) == 0u) break;
            if (i + 1u == PROS_NVME_CONTROLLER_POLL_BUDGET) {
                pci_unmap_mmio_bar(&bootstrap);
                return PROS_NVME_EAGAIN;
            }
        }
    } else if (nvme_hw_read32(mmio, NVME_REG_CSTS) & NVME_CSTS_RDY) {
        pci_unmap_mmio_bar(&bootstrap);
        return PROS_NVME_ESTATE;
    }
    pci_unmap_mmio_bar(&bootstrap);

    proof.bus = device->bus; proof.slot = device->slot; proof.function = device->function;
    proof.ownership_claimed = 1u; proof.bus_master_disabled = 1u; proof.device_halted = 1u;
    rc = pci_get_bar_quiesced(device, 0u, &proof, &bar);
    if (rc != PROS_PCI_OK || bar.is_io || bar.base != expected_bar ||
        bar.size < 0x2000u ||
        bar.base > UINT64_MAX - bar.size)
        return PROS_NVME_EIO;
    rc = pci_map_mmio_bar_range(device, 0u, &bar, 0u, 0x2000u, &mapped);
    if (rc != PROS_PCI_OK) return PROS_NVME_EIO;
    if (pci_read_bar_assignment(device, 0u, &verify) != PROS_PCI_OK ||
        verify.base != expected_bar || verify.vendor_id != device->vendor_id ||
        verify.device_id != device->device_id || verify.is_io ||
        (verify.command & 4u)) {
        pci_unmap_mmio_bar(&mapped);
        return PROS_NVME_EIO;
    }
    c->bar = mapped;
    mmio = (volatile uint8_t *)(uintptr_t)c->bar.virtual_address;
    c->caps = probe.caps;
    if (nvme_hw_read64(mmio, NVME_REG_CAP) != probe.capabilities ||
        c->caps.min_page_shift != 12u ||
        (c->caps.command_sets & 1u) == 0u ||
        c->caps.max_queue_entries < 1u) {
        pci_unmap_mmio_bar(&c->bar);
        return PROS_NVME_EUNSUPPORTED;
    }
    {
        uint64_t required_window = 0u;
        if (pros_nvme_register_window_size(c->caps.doorbell_stride_shift,
                bar.size, &required_window) != PROS_NVME_OK) {
            pci_unmap_mmio_bar(&c->bar);
            return PROS_NVME_EOVERFLOW;
        }
        if (required_window > c->bar.size) {
            pci_unmap_mmio_bar(&c->bar);
            rc = pci_map_mmio_bar_range(device, 0u, &bar, 0u,
                                        required_window, &mapped);
            if (rc != PROS_PCI_OK)
                return PROS_NVME_EIO;
            c->bar = mapped;
            mmio = (volatile uint8_t *)(uintptr_t)c->bar.virtual_address;
            if (nvme_hw_read64(mmio, NVME_REG_CAP) != probe.capabilities) {
                pci_unmap_mmio_bar(&c->bar);
                return PROS_NVME_EIO;
            }
        }
    }
    qdepth = c->caps.max_queue_entries + 1u;
    if (qdepth > PROS_NVME_QUEUE_DEPTH) qdepth = PROS_NVME_QUEUE_DEPTH;
    if (qdepth < 2u) {
        pci_unmap_mmio_bar(&c->bar);
        return PROS_NVME_EUNSUPPORTED;
    }
    c->admin.depth = (uint16_t)qdepth;
    c->io.depth = (uint16_t)qdepth;
    if (nvme_queue_allocate(c, &c->admin, NVME_ADMIN_QID, (uint16_t)qdepth) != PROS_NVME_OK ||
        nvme_dma_alloc_pinned(c, 4096u, &c->identify_controller) != PROS_NVME_OK ||
        nvme_dma_alloc_pinned(c, 4096u, &c->identify_namespace) != PROS_NVME_OK ||
        nvme_dma_alloc_pinned(c, 4096u, &c->identify_list) != PROS_NVME_OK) {
        int cleanup_failed = 0;
        if (nvme_queue_release(c, &c->admin) != PROS_NVME_OK)
            cleanup_failed = 1;
        if (nvme_dma_release(c, &c->identify_list) != PROS_NVME_OK)
            cleanup_failed = 1;
        if (nvme_dma_release(c, &c->identify_namespace) != PROS_NVME_OK)
            cleanup_failed = 1;
        if (nvme_dma_release(c, &c->identify_controller) != PROS_NVME_OK)
            cleanup_failed = 1;
        if (cleanup_failed) c->failed = 1u;
        pci_unmap_mmio_bar(&c->bar);
        return PROS_NVME_EIO;
    }
    nvme_hw_write32(mmio, NVME_REG_INTMS, UINT32_MAX);
    nvme_hw_write32(mmio, NVME_REG_AQA, ((qdepth - 1u) << 16) | (qdepth - 1u));
    nvme_hw_write64(mmio, NVME_REG_ASQ, c->admin.submission.bus_address);
    nvme_hw_write64(mmio, NVME_REG_ACQ, c->admin.completion.bus_address);
    rc = pci_enable_bus_master(device);
    if (rc != PROS_PCI_OK) {
        nvme_hw_write64(mmio, NVME_REG_ASQ, 0u);
        nvme_hw_write64(mmio, NVME_REG_ACQ, 0u);
        (void)nvme_release_all(c);
        pci_unmap_mmio_bar(&c->bar);
        return PROS_NVME_EIO;
    }
    nvme_hw_write32(mmio, NVME_REG_CC, NVME_CC_EN | NVME_CC_IOSQES | NVME_CC_IOCQES);
    rc = nvme_wait_ready(c, 1u);
    if (rc != PROS_NVME_OK) {
        if (nvme_controller_quiesce(c) == PROS_NVME_OK) {
            (void)nvme_release_all(c);
            pci_unmap_mmio_bar(&c->bar);
            c->initialized = 0u;
        } else {
            c->failed = 1u;
        }
        return rc;
    }
    if (nvme_identify(c, 0u, 1u, &c->identify_controller) != PROS_NVME_OK ||
        pros_nvme_validate_controller(
            (const uint8_t *)c->identify_controller.virtual_address,
            &c->caps, &c->identify) != PROS_NVME_OK)
        return nvme_startup_fail(c, PROS_NVME_EIO);
    if (c->identify.maximum_transfer_bytes == 0u ||
        c->identify.maximum_transfer_bytes > PROS_NVME_IO_CHUNK_BYTES)
        c->max_transfer_bytes = PROS_NVME_IO_CHUNK_BYTES;
    else
        c->max_transfer_bytes = (uint32_t)c->identify.maximum_transfer_bytes;
    /* Identify namespace list and each active namespace before exposing disks. */
    if (nvme_register_namespaces(c) != PROS_NVME_OK)
        return nvme_startup_fail(c, PROS_NVME_ENODEV);
    /* Install the actual block callbacks only after every namespace is validated. */
    for (uint32_t i = 0u; i < c->namespace_count; ++i) {
        c->namespaces[i].block.read = nvme_block_read;
        c->namespaces[i].block.write = nvme_block_write;
    }
    if (nvme_create_io_queues(c) != PROS_NVME_OK)
        return nvme_startup_fail(c, PROS_NVME_EIO);
    if (nvme_register_namespaces_with_callbacks(c) != PROS_NVME_OK)
        return nvme_startup_fail(c, PROS_NVME_EIO);
    c->initialized = 1u;
    return PROS_NVME_OK;
}
static int nvme_io_transfer(struct pros_nvme_namespace_device *ns,
                            uint64_t lba, uint32_t count, void *buffer,
                            uint8_t opcode)
{
    struct pros_nvme_controller *c;
    uint32_t remaining = count;
    uint64_t current_lba = lba;
    uint64_t irq_flags;
    if (!ns || !ns->active || !buffer || count == 0u || !ns->controller)
        return PROS_BLOCK_EINVAL;
    c = ns->controller;
    if (!c->initialized || c->failed) return PROS_BLOCK_EIO;
    if (!block_device_lba_range_valid(&ns->block, lba, count))
        return PROS_BLOCK_EINVAL;
    irq_flags = pros_ticket_lock_acquire(&c->io_lock);
    while (remaining) {
        struct pros_dma_buffer data = {0}, prp = {0};
        struct pros_nvme_command command = {0};
        uint32_t blocks = remaining;
        uint64_t bytes_this, pages, prp2 = 0u, list_pages = 0u;
        uint32_t list_page_count = 0u;
        int rc;
        uint32_t max_blocks = c->max_transfer_bytes / ns->block.sector_size;
        if (max_blocks == 0u) max_blocks = 1u;
        if (blocks > max_blocks) blocks = max_blocks;
        if (blocks > 65536u) blocks = 65536u;
        bytes_this = (uint64_t)blocks * ns->block.sector_size;
        rc = nvme_dma_alloc_pinned(c, bytes_this, &data);
        if (rc != PROS_NVME_OK) { rc = PROS_BLOCK_EIO; goto io_cleanup; }
        pages = data.page_count;
        if (pages > 2u) {
            if (pros_nvme_prp_list_page_count((uint32_t)pages, 4096u,
                                               &list_page_count) != PROS_NVME_OK) {
                rc = PROS_BLOCK_EIO; goto io_cleanup;
            }
            list_pages = (uint64_t)list_page_count * 4096u;
            if (nvme_dma_alloc_pinned(c, list_pages, &prp) != PROS_NVME_OK) {
                rc = PROS_BLOCK_EIO; goto io_cleanup;
            }
            if (pros_nvme_build_prp_list(data.bus_address, (uint32_t)pages,
                    4096u, prp.bus_address, (uint64_t *)prp.virtual_address,
                    (uint32_t)(prp.size / sizeof(uint64_t)), &list_page_count) != PROS_NVME_OK ||
                nvme_sync_device(&prp, PROS_DMA_TO_DEVICE) != PROS_NVME_OK) {
                rc = PROS_BLOCK_EIO; goto io_cleanup;
            }
            prp2 = prp.bus_address;
        } else if (pages == 2u) {
            prp2 = data.bus_address + 4096u;
        }
        if (opcode == NVME_IO_WRITE) {
            const uint8_t *src = (const uint8_t *)buffer +
                (uint64_t)(count - remaining) * ns->block.sector_size;
            for (uint64_t i = 0u; i < bytes_this; ++i)
                ((uint8_t *)data.virtual_address)[i] = src[i];
        }
        if (nvme_sync_device(&data, opcode == NVME_IO_WRITE ?
                PROS_DMA_TO_DEVICE : PROS_DMA_FROM_DEVICE) != PROS_NVME_OK) {
            rc = PROS_BLOCK_EIO; goto io_cleanup;
        }
        if (pros_nvme_build_io_command(&command, c->io.next_command_id,
                opcode, ns->namespace_id, current_lba, blocks, 4096u,
                data.bus_address, prp2) != PROS_NVME_OK) {
            rc = PROS_BLOCK_EIO; goto io_cleanup;
        }
        rc = nvme_submit(c, &c->io, &command);
        if (rc != PROS_NVME_OK) {
            if (c->failed) {
                c->failed_data = data;
                c->failed_prp = prp;
                data = (struct pros_dma_buffer){0};
                prp = (struct pros_dma_buffer){0};
                nvme_recover_failed_controller(c);
            }
            rc = PROS_BLOCK_EIO;
            goto io_cleanup;
        }
        if (opcode == NVME_IO_READ) {
            if (nvme_sync_cpu(&data, 0u, bytes_this, PROS_DMA_FROM_DEVICE) != PROS_NVME_OK) {
                c->failed = 1u;
                c->failed_data = data;
                c->failed_prp = prp;
                data = (struct pros_dma_buffer){0};
                prp = (struct pros_dma_buffer){0};
                nvme_recover_failed_controller(c);
                rc = PROS_BLOCK_EIO;
                goto io_cleanup;
            }
            uint8_t *dst = (uint8_t *)buffer +
                (uint64_t)(count - remaining) * ns->block.sector_size;
            for (uint64_t i = 0u; i < bytes_this; ++i)
                dst[i] = ((const uint8_t *)data.virtual_address)[i];
        }
        rc = PROS_BLOCK_OK;
io_cleanup:
        if (data.physical_address && nvme_dma_release(c, &data) != PROS_NVME_OK) {
            if (!c->failed_data.physical_address) {
                c->failed_data = data;
                data = (struct pros_dma_buffer){0};
            }
            c->failed = 1u;
            rc = PROS_BLOCK_EIO;
        }
        if (prp.physical_address && nvme_dma_release(c, &prp) != PROS_NVME_OK) {
            if (!c->failed_prp.physical_address) {
                c->failed_prp = prp;
                prp = (struct pros_dma_buffer){0};
            }
            c->failed = 1u;
            rc = PROS_BLOCK_EIO;
        }
        if (c->failed && c->bar.virtual_address)
            nvme_recover_failed_controller(c);
        if (rc != PROS_BLOCK_OK) break;
        remaining -= blocks;
        current_lba += blocks;
        continue;
io_done:
        break;
    }
    pros_ticket_lock_release(&c->io_lock, irq_flags);
    return remaining == 0u ? PROS_BLOCK_OK : PROS_BLOCK_EIO;
}
static int nvme_block_read(struct pros_block_device *block, uint64_t lba,
                           uint32_t count, void *buffer)
{
    struct pros_nvme_namespace_device *ns =
        block ? (struct pros_nvme_namespace_device *)block->private_data : 0;
    return nvme_io_transfer(ns, lba, count, buffer, NVME_IO_READ);
}
static int nvme_block_write(struct pros_block_device *block, uint64_t lba,
                            uint32_t count, const void *buffer)
{
    struct pros_nvme_namespace_device *ns =
        block ? (struct pros_nvme_namespace_device *)block->private_data : 0;
    return nvme_io_transfer(ns, lba, count, (void *)buffer, NVME_IO_WRITE);
}
static int nvme_block_flush(struct pros_block_device *block)
{
    struct pros_nvme_namespace_device *ns =
        block ? (struct pros_nvme_namespace_device *)block->private_data : 0;
    struct pros_nvme_controller *c;
    struct pros_nvme_command command = {0};
    uint64_t irq_flags;
    if (!ns || !ns->active || !ns->controller) return PROS_BLOCK_EINVAL;
    c = ns->controller;
    if (!c->initialized || c->failed) return PROS_BLOCK_EIO;
    if (pros_nvme_build_io_command(&command, c->io.next_command_id,
            NVME_IO_FLUSH, ns->namespace_id, 0u, 0u, 4096u, 0u, 0u) != PROS_NVME_OK)
        return PROS_BLOCK_EIO;
    irq_flags = pros_ticket_lock_acquire(&c->io_lock);
    int rc = nvme_submit(c, &c->io, &command);
    if (rc != PROS_NVME_OK && c->failed)
        nvme_recover_failed_controller(c);
    pros_ticket_lock_release(&c->io_lock, irq_flags);
    return rc == PROS_NVME_OK ? PROS_BLOCK_OK : PROS_BLOCK_EIO;
}
int pros_nvme_storage_selftest(struct pros_nvme_controller *c)
{
    static uint8_t original[65536], pattern[65536], observed[65536];
    struct pros_nvme_namespace_device *ns;
    uint32_t size;
    int rc = PROS_BLOCK_EIO;
    if (!c || !c->initialized || c->failed || c->namespace_count == 0u)
        return PROS_NVME_ESTATE;
    ns = &c->namespaces[0];
    if (!ns->active || ns->block.sector_size == 0u ||
        ns->block.sector_size > sizeof(original) || ns->block.sector_count == 0u)
        return PROS_NVME_EUNSUPPORTED;
    size = ns->block.sector_size;
    if (block_device_read(&ns->block, 0u, 1u, original) != PROS_BLOCK_OK)
        return PROS_NVME_EIO;
    for (uint32_t i = 0u; i < size; ++i)
        pattern[i] = (uint8_t)(0xA5u ^ (uint8_t)i ^ (uint8_t)(i >> 8));
    if (block_device_write(&ns->block, 0u, 1u, pattern) != PROS_BLOCK_OK)
        goto restore;
    if (block_device_flush(&ns->block) != PROS_BLOCK_OK)
        goto restore;
    if (block_device_read(&ns->block, 0u, 1u, observed) != PROS_BLOCK_OK)
        goto restore;
    for (uint32_t i = 0u; i < size; ++i)
        if (observed[i] != pattern[i])
            goto restore;
    rc = PROS_NVME_OK;
restore:
    if (block_device_write(&ns->block, 0u, 1u, original) != PROS_BLOCK_OK)
        return PROS_NVME_EIO;
    if (block_device_flush(&ns->block) != PROS_BLOCK_OK)
        return PROS_NVME_EIO;
    if (block_device_read(&ns->block, 0u, 1u, observed) != PROS_BLOCK_OK)
        return PROS_NVME_EIO;
    for (uint32_t i = 0u; i < size; ++i)
        if (observed[i] != original[i])
            return PROS_NVME_EIO;
    return rc;
}

int pros_nvme_controller_selftest(void)
{
    uint64_t offset = 0u;
    if (pros_nvme_doorbell_offset(0u, 0u, 0u, &offset) != PROS_NVME_OK ||
        offset != 0x1000u ||
        pros_nvme_doorbell_offset(1u, 1u, 0u, &offset) != PROS_NVME_OK ||
        offset != 0x100Cu ||
        pros_nvme_doorbell_offset(1u, 1u, 2u, &offset) != PROS_NVME_OK ||
        offset != 0x1030u)
        return PROS_NVME_EIO;
    return PROS_NVME_OK;
}

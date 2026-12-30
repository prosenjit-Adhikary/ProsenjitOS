#include "iommu_vtd.h"
#include "iommu.h"
#include "memory.h"
#include "paging.h"
#include "pci.h"
#include "ticket_lock.h"

#define VTD_MMIO_BYTES          0x10000u
#define VTD_PHYS_LIMIT          (1ULL << 30)
#define VTD_MAX_DOMAINS         PROS_IOMMU_MAX_DOMAINS
#define VTD_MAX_PT_PAGES        256u
#define VTD_MAX_MAPPINGS        PROS_IOMMU_MAX_MAPPINGS
#define VTD_ADDR_MASK           0x000FFFFFFFFFF000ULL

#define VTD_REG_VER             0x000u
#define VTD_REG_CAP             0x008u
#define VTD_REG_ECAP            0x010u
#define VTD_REG_GCMD            0x018u
#define VTD_REG_GSTS            0x01Cu
#define VTD_REG_RTADDR          0x020u
#define VTD_REG_CCMD            0x028u

#define VTD_GCMD_TE             (1u << 31)
#define VTD_GCMD_SRTP           (1u << 30)
#define VTD_GCMD_WBF            (1u << 27)
#define VTD_GSTS_TES            (1u << 31)
#define VTD_GSTS_RTPS           (1u << 30)
#define VTD_GSTS_QIES           (1u << 26)
#define VTD_GSTS_IRES           (1u << 25)
#define VTD_GSTS_WBFS           (1u << 27)
#define VTD_CCMD_ICC            (1ULL << 63)
#define VTD_CCMD_CIRG_GLOBAL    (1ULL << 61)
#define VTD_IOTLB_IVT           (1ULL << 63)
#define VTD_IOTLB_IIRG_GLOBAL   (1ULL << 60)
#define VTD_IOTLB_DR            (1ULL << 49)
#define VTD_IOTLB_DW            (1ULL << 48)
#define VTD_CAP_DWD             (1ULL << 54)
#define VTD_CAP_ESRTPS          (1ULL << 63)
#define VTD_CAP_DRD             (1ULL << 55)
#define VTD_CAP_RWBF            (1ULL << 4)
#define VTD_CAP_SAGAW_SHIFT     8u
#define VTD_CAP_MGAW_SHIFT      16u
#define VTD_ECAP_IRO_SHIFT      8u
#define VTD_VER_MAJOR_SHIFT     4u
#define VTD_PTE_READ            (1ULL << 0)
#define VTD_PTE_WRITE           (1ULL << 1)
#define VTD_PTE_PRESENT         (VTD_PTE_READ | VTD_PTE_WRITE)
#define VTD_POLL_LIMIT          1000000u
#define VTD_IDENTITY_PREFIX     0x5043u

struct vtd_root_entry {
    uint64_t low;
    uint64_t high;
};

struct vtd_context_entry {
    uint64_t low;
    uint64_t high;
};

struct vtd_mapping {
    uint64_t iova;
    uint64_t physical;
    uint64_t length;
    uint8_t active;
    uint8_t pending_invalidation;
};

struct vtd_domain {
    uint64_t device_id;
    uint64_t root_phys;
    uint64_t pt_pages[VTD_MAX_PT_PAGES];
    struct vtd_mapping mappings[VTD_MAX_MAPPINGS];
    uint16_t domain_id;
    uint16_t pt_page_count;
    uint8_t active;
    uint8_t poisoned;
};

static struct pros_ticket_lock vtd_lock = PROS_TICKET_LOCK_INITIALIZER;
static struct pros_dmar_info vtd_dmar;
static volatile uint8_t *vtd_regs;
static uint64_t vtd_mmio_va;
static uint64_t vtd_root_phys;
static struct vtd_root_entry *vtd_root;
static struct vtd_context_entry *vtd_context[256];
static struct vtd_domain vtd_domains[VTD_MAX_DOMAINS];
static uint64_t vtd_cap;
static uint32_t vtd_iotlb_offset;
static uint8_t vtd_enabled;
static uint8_t vtd_poisoned;
static uint8_t vtd_version_major;
static uint32_t vtd_domain_capacity;

static uint32_t vtd_read32(uint32_t offset)
{
    volatile uint32_t *reg =
        (volatile uint32_t *)(uintptr_t)(vtd_regs + offset);
    return *reg;
}

static uint64_t vtd_read64(uint32_t offset)
{
    volatile uint64_t *reg =
        (volatile uint64_t *)(uintptr_t)(vtd_regs + offset);
    return *reg;
}

static void vtd_write32(uint32_t offset, uint32_t value)
{
    volatile uint32_t *reg =
        (volatile uint32_t *)(uintptr_t)(vtd_regs + offset);
    *reg = value;
    __asm__ volatile ("mfence" ::: "memory");
}

static void vtd_write64(uint32_t offset, uint64_t value)
{
    volatile uint64_t *reg =
        (volatile uint64_t *)(uintptr_t)(vtd_regs + offset);
    *reg = value;
    __asm__ volatile ("mfence" ::: "memory");
}

static int vtd_wait32(uint32_t offset, uint32_t mask, uint32_t expected)
{
    for (uint32_t i = 0u; i < VTD_POLL_LIMIT; ++i) {
        if ((vtd_read32(offset) & mask) == expected)
            return 0;
        __asm__ volatile ("pause" ::: "memory");
    }
    return -1;
}

static int vtd_wait64_clear(uint32_t offset, uint64_t mask)
{
    for (uint32_t i = 0u; i < VTD_POLL_LIMIT; ++i) {
        if ((vtd_read64(offset) & mask) == 0u)
            return 0;
        __asm__ volatile ("pause" ::: "memory");
    }
    return -1;
}

static void vtd_zero_page(uint64_t physical)
{
    volatile uint64_t *words = (volatile uint64_t *)(uintptr_t)physical;
    for (uint32_t i = 0u; i < 512u; ++i)
        words[i] = 0u;
}

static uint64_t vtd_alloc_page(void)
{
    uint64_t physical = physical_page_alloc_contiguous_below(
        1u, 1u, VTD_PHYS_LIMIT);
    if (physical != 0u)
        vtd_zero_page(physical);
    return physical;
}

static uint64_t vtd_alloc_domain_page(struct vtd_domain *domain)
{
    uint64_t physical;
    if (!domain || domain->pt_page_count >= VTD_MAX_PT_PAGES)
        return 0u;
    physical = vtd_alloc_page();
    if (physical == 0u)
        return 0u;
    domain->pt_pages[domain->pt_page_count++] = physical;
    return physical;
}

static uint32_t vtd_gcmd_status(void)
{
    /* Intel specifies this mask to preserve level bits and clear one-shots. */
    return vtd_read32(VTD_REG_GSTS) & 0x96FFFFFFu;
}

static int vtd_disable_translation(void)
{
    if ((vtd_read32(VTD_REG_GSTS) & VTD_GSTS_TES) == 0u)
        return 0;
    vtd_write32(VTD_REG_GCMD, vtd_gcmd_status() & ~VTD_GCMD_TE);
    return vtd_wait32(VTD_REG_GSTS, VTD_GSTS_TES, 0u);
}

static int vtd_disable_all_units(const struct pros_dmar_info *dmar)
{
    struct pros_pci_device devices[PROS_PCI_MAX_DEVICES];
    uint32_t device_count = 0u;
    if (!dmar || dmar->unit_count == 0u)
        return -1;
    if (pci_scan(devices, PROS_PCI_MAX_DEVICES, &device_count) != PROS_PCI_OK)
        return -1;
    for (uint32_t i = 0u; i < device_count; ++i)
        if (pci_disable_bus_master(&devices[i]) != PROS_PCI_OK)
            return -1;

    for (uint32_t i = 0u; i < dmar->unit_count; ++i) {
        uint64_t va = 0u;
        if (paging_map_mmio_region(dmar->units[i].register_base,
                                   VTD_MMIO_BYTES, &va) != 0)
            return -1;
        vtd_regs = (volatile uint8_t *)(uintptr_t)va;
        if (vtd_disable_translation() != 0)
            return -1;
        paging_unmap_mmio_region(va, VTD_MMIO_BYTES);
        vtd_regs = 0;
    }
    return 0;
}

static int vtd_flush_write_buffer(void)
{
    uint32_t command;
    if ((vtd_cap & VTD_CAP_RWBF) == 0u)
        return 0;
    command = vtd_gcmd_status() | VTD_GCMD_WBF;
    vtd_write32(VTD_REG_GCMD, command);
    return vtd_wait32(VTD_REG_GSTS, VTD_GSTS_WBFS, 0u);
}

static int vtd_invalidate_iotlb(void)
{
    uint32_t command_offset = vtd_iotlb_offset + 8u;
    if (vtd_flush_write_buffer() != 0 ||
        command_offset > VTD_MMIO_BYTES - sizeof(uint64_t))
        return -1;
    {
        uint64_t command = VTD_IOTLB_IVT | VTD_IOTLB_IIRG_GLOBAL;
        if (vtd_cap & VTD_CAP_DRD) command |= VTD_IOTLB_DR;
        if (vtd_cap & VTD_CAP_DWD) command |= VTD_IOTLB_DW;
        vtd_write64(command_offset, command);
    }
    return vtd_wait64_clear(command_offset, VTD_IOTLB_IVT);
}

static int vtd_invalidate_context_and_iotlb(void)
{
    if (vtd_flush_write_buffer() != 0)
        return -1;
    vtd_write64(VTD_REG_CCMD, VTD_CCMD_ICC | VTD_CCMD_CIRG_GLOBAL);
    if (vtd_wait64_clear(VTD_REG_CCMD, VTD_CCMD_ICC) != 0)
        return -1;
    return vtd_invalidate_iotlb();
}

static uint32_t vtd_bdf(uint64_t device_id)
{
    return (uint32_t)(device_id & 0xFFFFu);
}

static int vtd_device_id_valid(uint64_t device_id)
{
    uint32_t bdf = vtd_bdf(device_id);
    uint8_t bus = (uint8_t)(bdf >> 8);
    uint8_t slot = (uint8_t)((bdf >> 3) & 0x1Fu);
    uint8_t function = (uint8_t)(bdf & 7u);
    uint32_t id_reg = 0u, class_reg = 0u;
    uint16_t vendor, device;
    if ((uint16_t)(device_id >> 48) != VTD_IDENTITY_PREFIX)
        return 0;
    if (pci_config_read32(bus, slot, function, 0u, &id_reg) != PROS_PCI_OK ||
        pci_config_read32(bus, slot, function, 8u, &class_reg) != PROS_PCI_OK)
        return 0;
    vendor = (uint16_t)(id_reg & 0xFFFFu);
    device = (uint16_t)(id_reg >> 16);
    if (vendor == 0xFFFFu || vendor != (uint16_t)(device_id >> 32) ||
        device != (uint16_t)(device_id >> 16))
        return 0;
    /*
     * Admit only standard PCI classes for which the kernel's DMA contract
     * defines a controller-owned requester domain. xHCI is the currently
     * active consumer; AHCI and NVMe identities are reserved for their
     * forthcoming native block drivers and still cannot bus-master until
     * they explicitly map buffers through this backend.
     */
    {
        uint8_t class_code = (uint8_t)(class_reg >> 24);
        uint8_t subclass = (uint8_t)(class_reg >> 16);
        uint8_t prog_if = (uint8_t)(class_reg >> 8);
        int xhci = class_code == 0x0Cu && subclass == 0x03u &&
                   prog_if == 0x30u;
        int ahci = class_code == 0x01u && subclass == 0x06u &&
                   prog_if == 0x01u;
        int nvme = class_code == 0x01u && subclass == 0x08u &&
                   prog_if == 0x02u;
        return xhci || ahci || nvme;
    }
}

static struct vtd_domain *vtd_find_domain(uint64_t device_id)
{
    for (uint32_t i = 0u; i < VTD_MAX_DOMAINS; ++i) {
        if (vtd_domains[i].active &&
            vtd_domains[i].device_id == device_id)
            return &vtd_domains[i];
    }
    return 0;
}

static struct vtd_domain *vtd_free_domain(void)
{
    for (uint32_t i = 0u; i < vtd_domain_capacity; ++i) {
        if (!vtd_domains[i].active && !vtd_domains[i].poisoned)
            return &vtd_domains[i];
    }
    return 0;
}

static int vtd_attach(void *context, uint64_t device_id)
{
    struct vtd_domain *domain;
    struct vtd_context_entry *entry;
    uint32_t bdf, bus, slot, function, context_index;
    uint64_t flags, context_low, context_high;
    (void)context;

    if (!vtd_enabled || vtd_poisoned || !vtd_device_id_valid(device_id))
        return -1;
    flags = pros_ticket_lock_acquire(&vtd_lock);
    if (vtd_find_domain(device_id)) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return 0;
    }
    domain = vtd_free_domain();
    if (!domain) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    bdf = vtd_bdf(device_id);
    bus = (bdf >> 8) & 0xFFu;
    slot = (bdf >> 3) & 0x1Fu;
    function = bdf & 7u;
    context_index = slot * 8u + function;

    if (!vtd_context[bus]) {
        uint64_t context_phys = vtd_alloc_page();
        if (!context_phys) {
            pros_ticket_lock_release(&vtd_lock, flags);
            return -1;
        }
        vtd_context[bus] = (struct vtd_context_entry *)(uintptr_t)context_phys;
        vtd_root[bus].low = context_phys | 1u;
        vtd_root[bus].high = 0u;
    }
    entry = &vtd_context[bus][context_index];
    if ((entry->low & 1u) != 0u) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }

    *domain = (struct vtd_domain){0};
    domain->device_id = device_id;
    domain->domain_id = (uint16_t)((domain - vtd_domains) + 1u);
    domain->root_phys = vtd_alloc_domain_page(domain);
    if (!domain->root_phys) {
        domain->poisoned = 1u;
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    if (pros_iommu_vtd_context_entry_encode(domain->root_phys,
            domain->domain_id, &context_low, &context_high) != 0) {
        domain->poisoned = 1u;
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    /* Publish all non-present fields first; set P only after both words. */
    entry->high = context_high;
    entry->low = context_low & ~PROS_IOMMU_VTD_CONTEXT_PRESENT;
    __asm__ volatile ("mfence" ::: "memory");
    entry->low = context_low;
    __asm__ volatile ("mfence" ::: "memory");
    if (vtd_invalidate_context_and_iotlb() != 0) {
        entry->low = 0u; /* Clear P before changing the rest of the entry. */
        __asm__ volatile ("mfence" ::: "memory");
        entry->high = 0u;
        domain->poisoned = 1u;
        (void)vtd_invalidate_context_and_iotlb();
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    domain->active = 1u;
    pros_ticket_lock_release(&vtd_lock, flags);
    return 0;
}

static uint64_t *vtd_get_pte(struct vtd_domain *domain, uint64_t iova,
                             int create)
{
    uint64_t *table;
    const uint32_t indexes[4] = {
        (uint32_t)((iova >> 39) & 0x1FFu),
        (uint32_t)((iova >> 30) & 0x1FFu),
        (uint32_t)((iova >> 21) & 0x1FFu),
        (uint32_t)((iova >> 12) & 0x1FFu)
    };
    if (!domain || iova >= PROS_IOMMU_IOVA_MAX)
        return 0;
    table = (uint64_t *)(uintptr_t)domain->root_phys;
    for (uint32_t level = 0u; level < 3u; ++level) {
        uint64_t entry = table[indexes[level]];
        if ((entry & VTD_PTE_PRESENT) != VTD_PTE_PRESENT) {
            uint64_t next;
            if (!create)
                return 0;
            next = vtd_alloc_domain_page(domain);
            if (!next)
                return 0;
            table[indexes[level]] = next | VTD_PTE_PRESENT;
            entry = table[indexes[level]];
        }
        table = (uint64_t *)(uintptr_t)(entry & VTD_ADDR_MASK);
    }
    return &table[indexes[3]];
}

static int vtd_map(void *context, uint64_t device_id, uint64_t iova,
                   uint64_t physical, uint64_t length, uint32_t permissions)
{
    struct vtd_domain *domain;
    uint64_t flags;
    uint32_t mapping_slot = VTD_MAX_MAPPINGS;
    uint64_t pte_flags = 0u;
    (void)context;
    if (!vtd_enabled || vtd_poisoned || !length ||
        (iova & 0xFFFu) || (physical & 0xFFFu) || (length & 0xFFFu) ||
        iova >= PROS_IOMMU_IOVA_MAX ||
        length > PROS_IOMMU_IOVA_MAX - iova ||
        physical > VTD_ADDR_MASK ||
        length - 1u > VTD_ADDR_MASK - physical)
        return -1;
    if (permissions & PROS_IOMMU_READ) pte_flags |= VTD_PTE_READ;
    if (permissions & PROS_IOMMU_WRITE) pte_flags |= VTD_PTE_WRITE;
    if (!pte_flags)
        return -1;

    flags = pros_ticket_lock_acquire(&vtd_lock);
    domain = vtd_find_domain(device_id);
    if (!domain || domain->poisoned) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    for (uint32_t i = 0u; i < VTD_MAX_MAPPINGS; ++i) {
        if (!domain->mappings[i].active) {
            mapping_slot = i;
            break;
        }
    }
    if (mapping_slot == VTD_MAX_MAPPINGS) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }

    for (uint64_t offset = 0u; offset < length; offset += 4096u) {
        uint64_t *pte = vtd_get_pte(domain, iova + offset, 1);
        if (!pte || (*pte & VTD_PTE_PRESENT) != 0u) {
            int rollback_failed = 0;
            int unexpected_collision =
                (pte != 0 && (*pte & VTD_PTE_PRESENT) != 0u);
            for (uint64_t undo = 0u; undo < offset; undo += 4096u) {
                uint64_t *old = vtd_get_pte(domain, iova + undo, 0);
                if (old)
                    *old = 0u;
                else
                    rollback_failed = 1;
            }
            if (offset != 0u && vtd_invalidate_iotlb() != 0)
                rollback_failed = 1;
            if (rollback_failed || unexpected_collision) {
                domain->poisoned = 1u;
                vtd_poisoned = 1u;
            }
            pros_ticket_lock_release(&vtd_lock, flags);
            return rollback_failed ? PROS_IOMMU_EQUARANTINED : -1;
        }
        *pte = ((physical + offset) & VTD_ADDR_MASK) | pte_flags;
    }
    domain->mappings[mapping_slot].iova = iova;
    domain->mappings[mapping_slot].physical = physical;
    domain->mappings[mapping_slot].length = length;
    domain->mappings[mapping_slot].pending_invalidation = 0u;
    domain->mappings[mapping_slot].active = 1u;
    __asm__ volatile ("mfence" ::: "memory");
    pros_ticket_lock_release(&vtd_lock, flags);
    return 0;
}

static int vtd_unmap(void *context, uint64_t device_id, uint64_t iova,
                     uint64_t physical, uint64_t length)
{
    struct vtd_domain *domain;
    struct vtd_mapping *mapping = 0;
    uint64_t flags;
    (void)context;
    flags = pros_ticket_lock_acquire(&vtd_lock);
    domain = vtd_find_domain(device_id);
    if (!domain || domain->poisoned) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    for (uint32_t i = 0u; i < VTD_MAX_MAPPINGS; ++i) {
        struct vtd_mapping *candidate = &domain->mappings[i];
        if (candidate->active && candidate->iova == iova) {
            mapping = candidate;
            break;
        }
    }
    if (!mapping || mapping->physical != physical ||
        mapping->length != length) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    if (!mapping->pending_invalidation) {
        for (uint64_t offset = 0u; offset < length; offset += 4096u) {
            uint64_t *pte = vtd_get_pte(domain, iova + offset, 0);
            if (!pte || (*pte & VTD_PTE_PRESENT) == 0u ||
                (*pte & VTD_ADDR_MASK) != ((physical + offset) & VTD_ADDR_MASK)) {
                domain->poisoned = 1u;
                vtd_poisoned = 1u;
                pros_ticket_lock_release(&vtd_lock, flags);
                return -1;
            }
        }
        for (uint64_t offset = 0u; offset < length; offset += 4096u) {
            uint64_t *pte = vtd_get_pte(domain, iova + offset, 0);
            *pte = 0u;
        }
        mapping->pending_invalidation = 1u;
        __asm__ volatile ("mfence" ::: "memory");
    }
    if (vtd_invalidate_iotlb() != 0) {
        pros_ticket_lock_release(&vtd_lock, flags);
        return -1;
    }
    *mapping = (struct vtd_mapping){0};
    pros_ticket_lock_release(&vtd_lock, flags);
    return 0;
}

static int vtd_backend_enable(void *context)
{
    struct pros_pci_device devices[PROS_PCI_MAX_DEVICES];
    uint32_t device_count = 0u;
    uint64_t cap, ecap, version;
    uint64_t flags;
    int rc;
    (void)context;

    if (vtd_dmar.unit_count != 1u || vtd_dmar.rmrr_count != 0u ||
        !vtd_dmar.units[0].include_all || vtd_dmar.units[0].segment != 0u)
        return -1;
    rc = pci_scan(devices, PROS_PCI_MAX_DEVICES, &device_count);
    if (rc != PROS_PCI_OK)
        return -1;
    /* All requester bus-master bits are cleared before translation is enabled. */
    for (uint32_t i = 0u; i < device_count; ++i) {
        if (pci_disable_bus_master(&devices[i]) != PROS_PCI_OK)
            return -1;
    }

    rc = paging_map_mmio_region(vtd_dmar.units[0].register_base,
                                VTD_MMIO_BYTES, &vtd_mmio_va);
    if (rc != 0)
        return -1;
    vtd_regs = (volatile uint8_t *)(uintptr_t)vtd_mmio_va;
    version = vtd_read32(VTD_REG_VER);
    vtd_version_major = (uint8_t)((version >> VTD_VER_MAJOR_SHIFT) & 0xFu);
    cap = vtd_read64(VTD_REG_CAP);
    ecap = vtd_read64(VTD_REG_ECAP);
    if ((vtd_read32(VTD_REG_GSTS) &
         (VTD_GSTS_QIES | VTD_GSTS_IRES)) != 0u) {
        if (vtd_disable_translation() != 0)
            return -1;
        paging_unmap_mmio_region(vtd_mmio_va, VTD_MMIO_BYTES);
        vtd_regs = 0;
        vtd_mmio_va = 0u;
        return PROS_IOMMU_ENOTSUP;
    }
    if (vtd_version_major == 0u || vtd_version_major > 5u ||
        (vtd_version_major == 1u &&
         (cap & (VTD_CAP_DRD | VTD_CAP_DWD)) !=
             (VTD_CAP_DRD | VTD_CAP_DWD)) ||
        (((cap >> VTD_CAP_SAGAW_SHIFT) & 0x1Fu) & (1u << 2)) == 0u ||
        ((cap >> VTD_CAP_MGAW_SHIFT) & 0x3Fu) < 47u ||
        (cap & (1ULL << 7)) != 0u) {
        if (vtd_disable_translation() != 0)
            return -1;
        paging_unmap_mmio_region(vtd_mmio_va, VTD_MMIO_BYTES);
        vtd_regs = 0;
        vtd_mmio_va = 0u;
        return PROS_IOMMU_ENOTSUP;
    }
    {
        uint32_t nd = (uint32_t)(cap & 7u);
        uint32_t supported_domains;
        if (nd == 7u) {
            if (vtd_disable_translation() != 0)
                return -1;
            paging_unmap_mmio_region(vtd_mmio_va, VTD_MMIO_BYTES);
            vtd_regs = 0;
            vtd_mmio_va = 0u;
            return PROS_IOMMU_ENOTSUP;
        }
        supported_domains = 1u << (4u + 2u * nd);
        /* DID zero is reserved; cap software domains to the hardware width. */
        vtd_domain_capacity = supported_domains - 1u;
        if (vtd_domain_capacity > VTD_MAX_DOMAINS)
            vtd_domain_capacity = VTD_MAX_DOMAINS;
        if (vtd_domain_capacity == 0u)
            return PROS_IOMMU_ENOTSUP;
    }
    vtd_cap = cap;
    vtd_iotlb_offset = (uint32_t)((ecap >> VTD_ECAP_IRO_SHIFT) & 0x3FFu) * 16u;
    if (vtd_iotlb_offset > VTD_MMIO_BYTES - 16u) {
        paging_unmap_mmio_region(vtd_mmio_va, VTD_MMIO_BYTES);
        vtd_regs = 0;
        vtd_mmio_va = 0u;
        return -1;
    }

    if (vtd_disable_translation() != 0)
        return -1;

    vtd_root_phys = vtd_alloc_page();
    if (!vtd_root_phys) {
        paging_unmap_mmio_region(vtd_mmio_va, VTD_MMIO_BYTES);
        vtd_regs = 0;
        vtd_mmio_va = 0u;
        return -1;
    }
    vtd_root = (struct vtd_root_entry *)(uintptr_t)vtd_root_phys;

    vtd_write64(VTD_REG_RTADDR, vtd_root_phys & VTD_ADDR_MASK);
    {
        uint32_t old_status = vtd_read32(VTD_REG_GSTS);
        uint32_t command = vtd_gcmd_status() | VTD_GCMD_SRTP;
        vtd_write32(VTD_REG_GCMD, command);
        if ((old_status & VTD_GSTS_RTPS) != 0u &&
            vtd_wait32(VTD_REG_GSTS, VTD_GSTS_RTPS, 0u) != 0)
            return -1;
        if (vtd_wait32(VTD_REG_GSTS, VTD_GSTS_RTPS,
                       VTD_GSTS_RTPS) != 0)
            return -1;
    }
    /* Legacy implementations require software invalidation after SRTP. */
    if ((vtd_cap & VTD_CAP_ESRTPS) == 0u &&
        vtd_invalidate_context_and_iotlb() != 0)
        return -1;
    vtd_write32(VTD_REG_GCMD, vtd_gcmd_status() | VTD_GCMD_TE);
    if (vtd_wait32(VTD_REG_GSTS, VTD_GSTS_TES, VTD_GSTS_TES) != 0) {
        vtd_write32(VTD_REG_GCMD, vtd_gcmd_status() & ~VTD_GCMD_TE);
        if (vtd_wait32(VTD_REG_GSTS, VTD_GSTS_TES, 0u) != 0)
            vtd_poisoned = 1u;
        return -1;
    }

    flags = pros_ticket_lock_acquire(&vtd_lock);
    vtd_enabled = 1u;
    vtd_poisoned = 0u;
    pros_ticket_lock_release(&vtd_lock, flags);
    return 0;
}

static const struct pros_iommu_backend vtd_backend = {
    "Intel VT-d",
    vtd_backend_enable,
    vtd_attach,
    vtd_map,
    vtd_unmap,
    0
};

int pros_iommu_vtd_init(const struct pros_dmar_info *dmar)
{
    if (!dmar)
        return PROS_IOMMU_EINVAL;
    if (dmar->unit_count != 1u || dmar->rmrr_count != 0u ||
        !dmar->units[0].include_all || dmar->units[0].segment != 0u) {
        return vtd_disable_all_units(dmar) == 0 ?
            PROS_IOMMU_ENOTSUP : PROS_IOMMU_EIO;
    }
    vtd_dmar = *dmar;
    return pros_iommu_register_backend(&vtd_backend);
}

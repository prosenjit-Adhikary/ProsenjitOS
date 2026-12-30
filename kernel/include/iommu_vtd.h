#ifndef PROSENJIT_IOMMU_VTD_H
#define PROSENJIT_IOMMU_VTD_H

#include "acpi_dmar.h"

#define PROS_IOMMU_VTD_CONTEXT_PRESENT 1ULL
#define PROS_IOMMU_VTD_CONTEXT_AW_48 2ULL
#define PROS_IOMMU_VTD_CONTEXT_ADDRESS_MASK 0x000FFFFFFFFFF000ULL

/* Encode the legacy 128-bit VT-d context entry (low/high 64-bit words). */
static inline int pros_iommu_vtd_context_entry_encode(
    uint64_t second_level_root, uint16_t domain_id,
    uint64_t *low_word, uint64_t *high_word)
{
    if (!low_word || !high_word || second_level_root == 0u ||
        (second_level_root & 0xFFFu) != 0u ||
        (second_level_root & ~PROS_IOMMU_VTD_CONTEXT_ADDRESS_MASK) != 0u ||
        domain_id == 0u)
        return -1;
    /* TT=00 selects second-level paging; AW=010 selects four-level/48-bit. */
    *low_word = (second_level_root & PROS_IOMMU_VTD_CONTEXT_ADDRESS_MASK) |
                PROS_IOMMU_VTD_CONTEXT_PRESENT;
    *high_word = ((uint64_t)domain_id << 8) |
                  PROS_IOMMU_VTD_CONTEXT_AW_48;
    return 0;
}

/* Enable the supported Intel VT-d legacy-mode subset, or fail closed. */
int pros_iommu_vtd_init(const struct pros_dmar_info *dmar);

#endif

#include "iommu_vtd.h"
#include <stdio.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; } } while (0)

int main(void)
{
    uint64_t low = 0u, high = 0u;
    const uint64_t root = 0x12345000u;
    const uint16_t did = 0x1234u;
    CHECK(pros_iommu_vtd_context_entry_encode(root, did, &low, &high) == 0);
    CHECK((low & 1u) == 1u);
    CHECK(((low >> 2) & 3u) == 0u);
    CHECK((low & PROS_IOMMU_VTD_CONTEXT_ADDRESS_MASK) == root);
    CHECK((high & 7u) == PROS_IOMMU_VTD_CONTEXT_AW_48);
    CHECK(((high >> 8) & 0xFFFFu) == did);
    CHECK((high & 0xF8u) == 0u);
    CHECK(pros_iommu_vtd_context_entry_encode(0u, did, &low, &high) != 0);
    CHECK(pros_iommu_vtd_context_entry_encode(root + 1u, did, &low, &high) != 0);
    CHECK(pros_iommu_vtd_context_entry_encode(root, 0u, &low, &high) != 0);
    CHECK(pros_iommu_vtd_context_entry_encode(root, did, 0, &high) != 0);
    puts("Intel VT-d context-entry encoding tests passed");
    return 0;
}

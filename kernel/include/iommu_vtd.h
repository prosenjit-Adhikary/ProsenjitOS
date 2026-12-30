#ifndef PROSENJIT_IOMMU_VTD_H
#define PROSENJIT_IOMMU_VTD_H

#include "acpi_dmar.h"

/* Enable the supported Intel VT-d legacy-mode subset, or fail closed. */
int pros_iommu_vtd_init(const struct pros_dmar_info *dmar);

#endif

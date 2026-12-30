#include "pci.h"
#include <stdio.h>

int main(void)
{
    struct pros_pci_device a = {
        .bus = 0u, .slot = 20u, .function = 0u,
        .vendor_id = 0x8086u, .device_id = 0x1E31u
    };
    struct pros_pci_device b = a;
    uint64_t ia = pros_pci_dma_identity(&a);
    uint64_t ib;
    if ((ia >> 48) != 0x5043u) {
        fprintf(stderr, "PCI requester identity lacks the generic PCI tag\\n");
        return 1;
    }
    if (!pros_pci_dma_class_supported(0x0Cu, 0x03u, 0x30u) ||
        !pros_pci_dma_class_supported(0x01u, 0x06u, 0x01u) ||
        !pros_pci_dma_class_supported(0x01u, 0x08u, 0x02u) ||
        pros_pci_dma_class_supported(0x01u, 0x01u, 0x00u) ||
        pros_pci_dma_class_supported(0x02u, 0x00u, 0x00u)) {
        fprintf(stderr, "PCI DMA class admission policy mismatch\\n");
        return 5;
    }
    b.function = 1u;
    ib = pros_pci_dma_identity(&b);
    if (ia == 0u || ib == 0u || ia == ib) {
        fprintf(stderr, "PCI DMA requester identity collision\n");
        return 1;
    }
    b = a;
    b.bus = 1u;
    if (pros_pci_dma_identity(&b) == ia)
        return 2;
    b = a;
    b.slot = 31u;
    if (pros_pci_dma_identity(&b) == ia)
        return 3;
    b = a;
    b.function = 8u;
    if (pros_pci_dma_identity(&b) != 0u)
        return 4;
    puts("PCI DMA requester identity tests passed");
    return 0;
}

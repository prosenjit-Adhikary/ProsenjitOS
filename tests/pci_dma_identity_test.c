#include "pci.h"
#include <stdio.h>

int main(void)
{
    struct pros_pci_device a = {
        .bus = 0u, .slot = 20u, .function = 0u,
        .vendor_id = 0x8086u, .device_id = 0x1E31u
    };
    struct pros_pci_device b = a;
    struct pros_pci_device nvme = a;
    struct pros_pci_device ahci = a;
    uint64_t ia = pros_pci_dma_identity(&a);
    uint64_t ib;
    b.function = 1u;
    ib = pros_pci_dma_identity(&b);
    /* Requester identity is independent of PCI class: NVMe and AHCI
     * controllers use the same generic BDF/vendor/device encoding. */
    nvme.class_code = 0x01u;
    nvme.subclass = 0x08u;
    nvme.prog_if = 0x02u;
    ahci.class_code = 0x01u;
    ahci.subclass = 0x06u;
    ahci.prog_if = 0x01u;
    if (pros_pci_dma_identity(&nvme) != ia ||
        pros_pci_dma_identity(&ahci) != ia)
        return 5;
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
    puts("Generic PCI DMA requester identity tests passed");
    return 0;
}

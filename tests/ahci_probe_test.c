#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "ahci.h"

static void test_exact_pci_match(void)
{
    struct pros_pci_device d = {
        .bus = 0u, .slot = 1u, .function = 0u,
        .class_code = 0x01u, .subclass = 0x06u, .prog_if = 0x01u,
        .header_type = 0u
    };
    assert(pros_ahci_is_controller(&d));
    d.prog_if = 0x00u;
    assert(!pros_ahci_is_controller(&d));
    d.prog_if = 0x01u;
    d.subclass = 0x04u;
    assert(!pros_ahci_is_controller(&d));
    d.subclass = 0x06u;
    d.class_code = 0x02u;
    assert(!pros_ahci_is_controller(&d));
    d.class_code = 0x01u;
    d.header_type = 1u;
    assert(!pros_ahci_is_controller(&d));
    d.header_type = 0u;
    d.slot = 32u;
    assert(!pros_ahci_is_controller(&d));
}

static void test_pci_command_prerequisites(void)
{
    assert(pros_ahci_validate_pci_command(0u) ==
           PROS_AHCI_EMEMORY_DISABLED);
    assert(pros_ahci_validate_pci_command(0x0002u) == PROS_AHCI_OK);
    assert(pros_ahci_validate_pci_command(0x0003u) == PROS_AHCI_OK);
    assert(pros_ahci_validate_pci_command(0x0006u) == PROS_AHCI_EDMA_ACTIVE);
    assert(pros_ahci_validate_pci_command(0x0007u) == PROS_AHCI_EDMA_ACTIVE);
}

static void test_live_pci_identity_revalidation(void)
{
    struct pros_pci_device d = {
        .bus = 0u, .slot = 1u, .function = 0u,
        .class_code = 0x01u, .subclass = 0x06u, .prog_if = 0x01u,
        .header_type = 0u
    };
    uint32_t class_word = 0x01060100u;
    uint32_t header_word = 0u;
    assert(pros_ahci_validate_live_identity(&d, class_word,
                                             header_word) == PROS_AHCI_OK);
    assert(pros_ahci_validate_live_identity(&d, 0x01040100u,
                                             header_word) == PROS_AHCI_ENODEV);
    assert(pros_ahci_validate_live_identity(&d, 0x01060000u,
                                             header_word) == PROS_AHCI_ENODEV);
    assert(pros_ahci_validate_live_identity(&d, 0x02000000u,
                                             header_word) == PROS_AHCI_ENODEV);
    assert(pros_ahci_validate_live_identity(&d, class_word,
                                             0x00010000u) == PROS_AHCI_ENODEV);
    d.prog_if = 0u;
    assert(pros_ahci_validate_live_identity(&d, class_word,
                                             header_word) == PROS_AHCI_ENODEV);
}

static void test_valid_hba_decode(void)
{
    struct pros_ahci_hba_info info;
    uint32_t cap = 0xC0000000u | (31u << 8) | 3u;
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 0x0000000Bu,
                                0x00010300u, 0u, &info) == PROS_AHCI_OK);
    assert(info.port_count == 3u);
    assert(info.command_slots == 32u);
    assert(info.supports_64bit_dma == 1u);
    assert(info.supports_ncq == 1u);
    assert(info.implemented_ports == 0x0Bu);
    assert(info.version == 0x00010300u);

    /* PI=all ones is valid when CAP.NP advertises all 32 ports. */
    assert(pros_ahci_decode_hba(0x80001F1Fu, 0x80000000u,
                                UINT32_MAX, 0x00010000u, 0u,
                                &info) == PROS_AHCI_OK);
    assert(info.port_count == 32u && info.implemented_ports == UINT32_MAX);
}

static void test_rejects_invalid_register_snapshots(void)
{
    struct pros_ahci_hba_info info;
    uint32_t cap = (7u << 8) | 3u;
    assert(pros_ahci_decode_hba(cap, 0u, 1u, 0x00010000u, 0u,
                                &info) == PROS_AHCI_EIO);
    /* GHC.HR set means a controller reset is still in progress. */
    assert(pros_ahci_decode_hba(cap, 0x80000001u, 1u, 0x00010000u, 0u,
                                &info) == PROS_AHCI_ESTATE);
    assert(info.abar_physical == 0u && info.implemented_ports == 0u);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 0u, 0x00010000u, 0u,
                                &info) == PROS_AHCI_OK);
    assert(info.port_count == 0u && info.implemented_ports == 0u);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 0x10u, 0x00010000u, 0u,
                                &info) == PROS_AHCI_EIO);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 1u, 0u, 0u,
                                &info) == PROS_AHCI_EUNSUPPORTED);
    assert(pros_ahci_decode_hba(UINT32_MAX, 0x80000000u, 1u,
                                0x00010000u, 0u, &info) == PROS_AHCI_EIO);
    assert(pros_ahci_decode_hba(0u, 0x80000000u, 1u,
                                0x00010000u, 0u, &info) == PROS_AHCI_OK);
    assert(info.port_count == 1u && info.command_slots == 1u);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 1u,
                                UINT32_MAX, 0u, &info) == PROS_AHCI_EIO);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 1u,
                                0x00010000u, 0u, 0) == PROS_AHCI_EINVAL);
    assert(pros_ahci_decode_hba(cap, 0x80000000u, 1u,
                                0x00010000u, UINT32_MAX,
                                &info) == PROS_AHCI_EIO);
    assert(info.capabilities == 0u && info.capabilities2 == 0u &&
           info.version == 0u && info.implemented_ports == 0u);
}

int main(void)
{
    test_exact_pci_match();
    test_pci_command_prerequisites();
    test_live_pci_identity_revalidation();
    test_valid_hba_decode();
    test_rejects_invalid_register_snapshots();
    puts("AHCI read-only HBA discovery tests passed");
    return 0;
}

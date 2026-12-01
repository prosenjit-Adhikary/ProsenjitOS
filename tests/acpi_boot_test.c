#include "acpi_boot.h"

#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); return 1; \
} } while (0)

static void put32(uint8_t *p, uint32_t v)
{
    p[0]=(uint8_t)v; p[1]=(uint8_t)(v>>8);
    p[2]=(uint8_t)(v>>16); p[3]=(uint8_t)(v>>24);
}

static void put64(uint8_t *p, uint64_t v)
{
    put32(p, (uint32_t)v);
    put32(p + 4u, (uint32_t)(v >> 32));
}

static void make_mmap_info(uint8_t *info)
{
    memset(info, 0, 128u);
    put32(info, 104u);
    put32(info + 8u, 6u);
    put32(info + 12u, 88u);
    put32(info + 16u, 24u);
    put32(info + 20u, 0u);
    put64(info + 24u, 0x100000u);
    put64(info + 32u, 0x10000u);
    put32(info + 40u, 1u);
    put64(info + 48u, 0x110000u);
    put64(info + 56u, 0x10000u);
    put32(info + 64u, 2u);
    put64(info + 72u, 0x120000u);
    put64(info + 80u, 0x10000u);
    put32(info + 88u, 2u);
    put32(info + 96u, 0u);
    put32(info + 100u, 8u);
}

static void checksum(uint8_t *p, size_t n, size_t offset)
{
    uint8_t sum=0u; p[offset]=0u;
    for(size_t i=0u;i<n;++i) sum=(uint8_t)(sum+p[i]);
    p[offset]=(uint8_t)(0u-sum);
}

static void make_rsdp2(uint8_t *p)
{
    memset(p,0,36u); memcpy(p,"RSD PTR ",8u);
    memcpy(p+9u,"PROSEN",6u); p[15]=2u;
    put32(p+20u,36u);
    checksum(p,20u,8u); checksum(p,36u,32u);
}

static void make_rsdp0(uint8_t *p)
{
    memset(p,0,20u); memcpy(p,"RSD PTR ",8u);
    memcpy(p+9u,"PROSEN",6u); p[15]=0u;
    checksum(p,20u,8u);
}

int main(void)
{
    uint8_t info[256]={0}, rsdp2[36], rsdp0[20], output[64];
    size_t output_size=0u;
    make_rsdp2(rsdp2); make_rsdp0(rsdp0);

    /* New ACPI tag is selected and copied only after complete validation. */
    put32(info,64u);
    put32(info+8u,15u); put32(info+12u,44u);
    memcpy(info+16u,rsdp2,36u);
    put32(info+56u,0u); put32(info+60u,8u);
    memset(output,0xA5,sizeof(output));
    CHECK(pros_acpi_rsdp_from_multiboot2(info,64u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_OK);
    CHECK(output_size==36u && memcmp(output,rsdp2,36u)==0);

    /* A missing mandatory Multiboot2 end tag is rejected. */
    put32(info,56u);
    CHECK(pros_acpi_rsdp_from_multiboot2(info,56u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_EFORMAT);

    /* Old RSDP tag remains supported for ACPI revision zero. */
    memset(info,0,sizeof(info)); put32(info,48u);
    put32(info+8u,14u); put32(info+12u,28u);
    memcpy(info+16u,rsdp0,20u);
    put32(info+40u,0u); put32(info+44u,8u);
    CHECK(pros_acpi_rsdp_from_multiboot2(info,48u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_OK);
    CHECK(output_size==20u && memcmp(output,rsdp0,20u)==0);

    /* If both are present, the validated extended tag takes precedence. */
    memset(info,0,sizeof(info)); put32(info,96u);
    put32(info+8u,14u); put32(info+12u,28u);
    memcpy(info+16u,rsdp0,20u);
    put32(info+40u,15u); put32(info+44u,44u);
    memcpy(info+48u,rsdp2,36u);
    put32(info+88u,0u); put32(info+92u,8u);
    CHECK(pros_acpi_rsdp_from_multiboot2(info,96u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_OK);
    CHECK(output_size==36u && memcmp(output,rsdp2,36u)==0);

    /* Corrupt checksum and malformed tag bounds fail without modifying output. */
    memset(output,0x5A,sizeof(output)); output_size=777u;
    info[16u+9u]^=1u;
    CHECK(pros_acpi_rsdp_from_multiboot2(info,96u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_ECHECKSUM);
    CHECK(output[0]==0x5Au && output_size==777u);
    info[16u+9u]^=1u;
    put32(info+44u,0xFFFFFFFFu);
    CHECK(pros_acpi_rsdp_from_multiboot2(info,96u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_EFORMAT);

    /* Duplicate new tags are rejected rather than ambiguously selected. */
    memset(info,0,sizeof(info)); put32(info,112u);
    put32(info+8u,15u); put32(info+12u,44u); memcpy(info+16u,rsdp2,36u);
    put32(info+56u,15u); put32(info+60u,44u); memcpy(info+64u,rsdp2,36u);
    put32(info+104u,0u); put32(info+108u,8u);
    CHECK(pros_acpi_rsdp_from_multiboot2(info,112u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_EFORMAT);

    CHECK(pros_acpi_rsdp_from_multiboot2(info,112u,output,sizeof(output),0)
          ==PROS_ACPI_MB2_EINVAL);
    /* Reserved physical intervals must be fully covered by type != 1. */
    make_mmap_info(info);
    CHECK(pros_acpi_multiboot2_range_reserved(info, 104u,
                                               0x110000u, 0x20000u));
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x100000u, 0x1000u));

    /* High-memory ACPI mappings exclude generic reserved/MMIO type 2. */
    put32(info + 64u, 3u);
    put32(info + 88u, 4u);
    CHECK(pros_acpi_multiboot2_range_acpi_ram(info, 104u,
                                               0x110000u, 0x20000u));
    put32(info + 64u, 2u);
    CHECK(!pros_acpi_multiboot2_range_acpi_ram(info, 104u,
                                                0x110000u, 0x20000u));
    make_mmap_info(info);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x10FFF0u, 0x20u));
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x20001u));
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                UINT64_MAX - 3u, 8u));
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0u));

    /* Unrelated bad RAM does not block a separately reserved table range. */
    put32(info + 40u, 5u);
    CHECK(pros_acpi_multiboot2_range_reserved(info, 104u,
                                               0x110000u, 0x20000u));
    make_mmap_info(info);

    /* Bad-RAM and unknown memory types are not safe ACPI table backing. */
    put32(info + 64u, 5u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x1000u));
    put32(info + 64u, 6u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x1000u));
    make_mmap_info(info);

    /* Invalid version, overlapping descriptors, and missing maps fail closed. */
    put32(info + 20u, 1u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x1000u));
    put32(info + 20u, 0u);
    put64(info + 72u, 0x11F000u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x20000u));
    make_mmap_info(info);
    put32(info + 8u, 99u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 104u,
                                                0x110000u, 0x1000u));

    /* Duplicate memory-map tags are ambiguous and must be rejected. */
    make_mmap_info(info);
    memmove(info + 96u, info + 8u, 88u);
    put32(info + 184u, 0u);
    put32(info + 188u, 8u);
    put32(info, 192u);
    CHECK(!pros_acpi_multiboot2_range_reserved(info, 192u,
                                                0x110000u, 0x1000u));

    puts("ProsenjitOS: Multiboot2 ACPI RSDP and memory-map tests passed");
    return 0;
}

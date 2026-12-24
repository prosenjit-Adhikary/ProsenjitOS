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
    uint8_t info[128]={0}, rsdp2[36], rsdp0[20], output[64];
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
    /* A well-formed handoff with no ACPI tag is explicitly optional. */
    memset(info,0,sizeof(info)); put32(info,16u);
    put32(info+8u,0u); put32(info+12u,8u);
    memset(output,0x3Cu,sizeof(output)); output_size=333u;
    CHECK(pros_acpi_rsdp_from_multiboot2(info,16u,output,sizeof(output),
                                         &output_size)==PROS_ACPI_MB2_ENOTFOUND);
    CHECK(output[0]==0x3Cu && output_size==333u);

    puts("ProsenjitOS: Multiboot2 ACPI RSDP tests passed");
    return 0;
}

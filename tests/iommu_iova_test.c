#include "iommu.h"
#include <stdio.h>
#include <string.h>

struct fake_backend {
    uint32_t enables, attaches, maps, unmaps;
    uint32_t fail_map, fail_unmap, quarantine_map;
    int enable_result;
    uint64_t last_iova, last_physical, last_device;
};
static int fake_enable(void *ctx){struct fake_backend*f=ctx;f->enables++;return f->enable_result;}
static int fake_attach(void *ctx,uint64_t id){struct fake_backend*f=ctx;f->attaches++;f->last_device=id;return 0;}
static int fake_map(void *ctx,uint64_t id,uint64_t iova,uint64_t phys,uint64_t len,uint32_t flags){
    struct fake_backend*f=ctx;(void)len;(void)flags;f->maps++;f->last_device=id;f->last_iova=iova;f->last_physical=phys;
    if(f->quarantine_map){f->quarantine_map=0;return PROS_IOMMU_EQUARANTINED;}
    if(f->fail_map){f->fail_map=0;return -1;}return 0;
}
static int fake_unmap(void *ctx,uint64_t id,uint64_t iova,uint64_t phys,uint64_t len){
    struct fake_backend*f=ctx;(void)len;f->unmaps++;f->last_device=id;f->last_iova=iova;f->last_physical=phys;
    if(f->fail_unmap){f->fail_unmap=0;return -1;}return 0;
}
#define CHECK(x) do{if(!(x)){fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x);return 1;}}while(0)
int main(void){
    struct fake_backend f={0}, unsupported={0};
    struct pros_iommu_backend b={"fake-test",fake_enable,fake_attach,fake_map,fake_unmap,&f};
    struct pros_iommu_backend ub={"unsupported-test",fake_enable,fake_attach,fake_map,fake_unmap,&unsupported};
    uint64_t a=0,bus_b=0,bus_c=0,retry=0,quarantined=0,after_quarantine=0;
    CHECK(!pros_iommu_isolation_active());
    CHECK(pros_iommu_map(1,0x200000,4096,4096,PROS_IOMMU_READ|PROS_IOMMU_WRITE,&a)==PROS_IOMMU_ENOTSUP);
    unsupported.enable_result=PROS_IOMMU_ENOTSUP;
    CHECK(pros_iommu_register_backend(&ub)==PROS_IOMMU_ENOTSUP);
    CHECK(!pros_iommu_isolation_active()&&unsupported.enables==1u);
    CHECK(pros_iommu_register_backend(&b)==PROS_IOMMU_OK);
    CHECK(pros_iommu_isolation_active()&&f.enables==1);
    CHECK(pros_iommu_backend_name()[0]=='f');
    CHECK(pros_iommu_map(0x1001,0x200001,4096,4096,3,&a)==PROS_IOMMU_EINVAL);
    CHECK(pros_iommu_map(0x1000,0x200000,4096,4096,3,&a)==PROS_IOMMU_OK);
    CHECK(a>=PROS_IOMMU_IOVA_MIN&&a!=0x200000&&f.attaches==1&&f.maps==1);
    CHECK(pros_iommu_map(0x1000,0x300000,8192,8192,3,&bus_b)==PROS_IOMMU_OK);
    CHECK(bus_b!=a&&(bus_b&8191u)==0u);
    CHECK(pros_iommu_map(0x2000,0x400000,4096,4096,3,&bus_c)==PROS_IOMMU_OK);
    CHECK(bus_c==a&&f.attaches==2); /* independent requester IOVA spaces */
    f.fail_map=1;
    CHECK(pros_iommu_map(0x1000,0x500000,4096,4096,3,&retry)==PROS_IOMMU_EIO);
    CHECK(pros_iommu_unmap(0x1000,a,0x200000,4096)==PROS_IOMMU_OK);
    CHECK(pros_iommu_map(0x1000,0x500000,4096,4096,3,&retry)==PROS_IOMMU_OK);
    CHECK(retry==a);
    f.fail_unmap=1;
    CHECK(pros_iommu_unmap(0x1000,retry,0x500000,4096)==PROS_IOMMU_EIO);
    CHECK(pros_iommu_map(0x1000,0x600000,4096,4096,3,&bus_b)==PROS_IOMMU_OK);
    CHECK(bus_b!=retry);
    CHECK(pros_iommu_unmap(0x1000,retry,0x500000,4096)==PROS_IOMMU_OK);
    CHECK(pros_iommu_unmap(0x1000,retry,0x500000,4096)==PROS_IOMMU_ESTATE);
    f.quarantine_map=1u;
    CHECK(pros_iommu_map(0x1000,0x700000,4096,4096,3,&quarantined)==PROS_IOMMU_EQUARANTINED);
    CHECK(quarantined!=0u);
    CHECK(pros_iommu_unmap(0x1000,quarantined,0x700000,4096)==PROS_IOMMU_ESTATE);
    CHECK(pros_iommu_map(0x1000,0x800000,4096,4096,3,&after_quarantine)==PROS_IOMMU_OK);
    CHECK(after_quarantine!=quarantined);
    CHECK(pros_iommu_domain_count()==2u);
    puts("IOMMU IOVA allocator tests passed");return 0;
}

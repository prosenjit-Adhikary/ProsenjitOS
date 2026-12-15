#include "initramfs.h"
#include <stdio.h>
#include <stdint.h>
#include <string.h>

#define CAP 4096u
#define HDR 110u
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); return 1; } } while (0)

static uint8_t archive[CAP];
static struct pros_initramfs_entry entries[PROS_INITRAMFS_MAX_ENTRIES];
static struct pros_initramfs_view view;

static void hex32(uint8_t *p, uint32_t v) {
    static const char h[]="0123456789abcdef";
    for (uint32_t i=0;i<8u;i++) p[i]=(uint8_t)h[(v>>(28u-i*4u))&15u];
}
static uint32_t a4(uint32_t v) { return (v+3u)&~3u; }
static uint32_t add(uint32_t p,uint32_t ino,uint32_t mode,uint32_t links,
                    const char *name,const uint8_t *data,uint32_t len,
                    uint32_t rdev) {
    uint32_t nl=(uint32_t)strlen(name)+1u;
    uint32_t f[13]={ino,mode,0,0,links,0,len,0,0,rdev,0,nl,0};
    memcpy(archive+p,"070701",6);
    for(uint32_t i=0;i<13u;i++) hex32(archive+p+6u+i*8u,f[i]);
    p+=HDR; memcpy(archive+p,name,nl-1u); archive[p+nl-1u]=0;
    p=a4(p+nl); if(len&&data)memcpy(archive+p,data,len);
    return a4(p+len);
}
static uint32_t valid(void) {
    static const uint8_t payload[]="ProsenjitOS initramfs parser test\n";
    memset(archive,0,sizeof(archive));
    uint32_t p=add(0,1,0040755u,2,"etc",0,0,0);
    p=add(p,2,0100644u,1,"etc/prosenjitos-boot-handoff.txt",
          payload,sizeof(payload)-1u,0);
    return add(p,3,0,1,"TRAILER!!!",0,0,0);
}
static int parse(uint32_t size,uint32_t cap) {
    memset(entries,0,sizeof(entries)); memset(&view,0,sizeof(view));
    return pros_initramfs_parse(archive,size,entries,cap,&view);
}
int main(void) {
    static const uint8_t payload[]="ProsenjitOS initramfs parser test\n";
    const struct pros_initramfs_entry *e=0;
    uint32_t n=valid();
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_OK);
    CHECK(view.archive==archive && view.archive_size==n && view.entry_count==2u);
    CHECK(entries[0].type==PROS_INITRAMFS_DIRECTORY);
    CHECK(entries[1].type==PROS_INITRAMFS_FILE);
    CHECK(entries[1].size==sizeof(payload)-1u);
    CHECK(memcmp(entries[1].data,payload,sizeof(payload)-1u)==0);
    CHECK(pros_initramfs_find(&view,"/etc",&e)==PROS_INITRAMFS_OK && e==&entries[0]);
    CHECK(pros_initramfs_find(&view,"/etc/prosenjitos-boot-handoff.txt",&e)==PROS_INITRAMFS_OK && e==&entries[1]);
    CHECK(pros_initramfs_find(&view,"/absent",&e)==PROS_INITRAMFS_ENOENT && e==0);
    CHECK(pros_initramfs_find(&view,"/../etc",&e)==PROS_INITRAMFS_EINVAL);
    CHECK(pros_initramfs_find(&view,"etc",&e)==PROS_INITRAMFS_EINVAL);

    n=valid(); archive[0]='x';
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    CHECK(view.archive==0 && view.entry_count==0u);
    n=valid(); archive[6]='g';
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    n=valid(); archive[HDR+3u]='x';
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    n=valid(); archive[114u]=1u;
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);

    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"/etc/evil",payload,sizeof(payload)-1u,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"etc/../evil",payload,sizeof(payload)-1u,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"etc//evil",payload,sizeof(payload)-1u,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"etc\\evil",payload,sizeof(payload)-1u,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);

    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"dup",payload,1,0);
    n=add(n,2,0100644u,1,"dup",payload,1,0);
    n=add(n,3,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,2,"hardlink",payload,1,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0120777u,1,"symlink",payload,1,0);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    memset(archive,0,sizeof(archive));
    n=add(0,1,0100644u,1,"rdev",payload,1,1);
    n=add(n,2,0,1,"TRAILER!!!",0,0,0);
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);

    n=valid();
    {
        uint32_t second=a4(HDR+4u);
        hex32(archive+second+6u+6u*8u,0xFFFFFFFFu);
    }
    CHECK(parse(n,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EBOUNDS);
    n=valid();
    CHECK(parse(n-(HDR+11u),PROS_INITRAMFS_MAX_ENTRIES)!=PROS_INITRAMFS_OK);
    n=valid(); archive[n]=0;
    CHECK(parse(n+4u,PROS_INITRAMFS_MAX_ENTRIES)==PROS_INITRAMFS_EFORMAT);
    n=valid();
    CHECK(parse(n,1u)==PROS_INITRAMFS_ENOSPC);
    CHECK(pros_initramfs_parse(archive,PROS_INITRAMFS_MAX_ARCHIVE_SIZE+1u,
          entries,PROS_INITRAMFS_MAX_ENTRIES,&view)==PROS_INITRAMFS_EOVERFLOW);
    CHECK(pros_initramfs_parse(0,0,entries,PROS_INITRAMFS_MAX_ENTRIES,&view)==PROS_INITRAMFS_EINVAL);
    puts("newc initramfs parser tests passed");
    return 0;
}

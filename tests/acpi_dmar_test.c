#include "acpi_dmar.h"
#include <stdio.h>
#include <string.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr,"FAIL %s:%d: %s\n",__FILE__,__LINE__,#x); return 1; } } while (0)
static void put16(unsigned char *p, unsigned v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);}
static void put32(unsigned char *p, unsigned v){p[0]=(unsigned char)v;p[1]=(unsigned char)(v>>8);p[2]=(unsigned char)(v>>16);p[3]=(unsigned char)(v>>24);}
static void put64(unsigned char *p, unsigned long long v){put32(p,(unsigned)v);put32(p+4,(unsigned)(v>>32));}
static void sum(unsigned char *p,size_t n){unsigned char s=0;p[9]=0;for(size_t i=0;i<n;i++)s=(unsigned char)(s+p[i]);p[9]=(unsigned char)(0u-s);}
static size_t fixture(unsigned char *p){
 /* ACPI header (36) + DMAR fixed header (12) + one 24-byte DRHD. */
 memset(p,0,128);memcpy(p,"DMAR",4);put32(p+4,72);p[8]=1;memcpy(p+10,"PROSENJIT",9);p[36]=47;p[37]=3;
 put16(p+48,0);put16(p+50,24);p[52]=1;put16(p+54,0);put64(p+56,0xFED90000ULL);
 p[64]=1;p[65]=8;p[68]=1;p[69]=1;p[70]=1;p[71]=0; /* endpoint scope, bus 1, device 1 function 0 */
 sum(p,72);return 72;
}
struct mem { unsigned char *p; size_t n; };
static int read_mem(void *ctx,uint64_t phys,size_t n,const uint8_t **out){
 struct mem *m=(struct mem*)ctx;if(phys!=0x1000||n>m->n)return -1;*out=m->p;return 0;
}
int main(void){
 unsigned char table[128];struct pros_dmar_info info, sentinel;size_t n=fixture(table);
 memset(&info,0xA5,sizeof(info));
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_OK);
 CHECK(info.host_address_width==47&&info.interrupt_remapping==1&&info.x2apic_opt_out==1);
 CHECK(info.unit_count==1&&info.units[0].register_base==0xFED90000ULL);
 CHECK(info.units[0].include_all==1&&info.scope_count==1);
 /* The parser retains multiple scoped DRHDs without flattening their scopes. */
 n=fixture(table);table[52]=0u;put32(table+4,96u);
 put16(table+72,0u);put16(table+74,24u);table[76]=1u;
 put16(table+78,0u);put64(table+80,0xFEDA0000ULL);
 table[88]=1u;table[89]=8u;table[92]=2u;table[93]=2u;table[94]=3u;
 sum(table,96u);
 CHECK(pros_acpi_dmar_parse(table,96u,&info)==PROS_DMAR_OK);
 CHECK(info.unit_count==2u&&info.units[0].include_all==0u&&
       info.units[1].include_all==1u&&info.units[1].register_base==0xFEDA0000ULL);
 n=fixture(table);
 CHECK(info.scopes[0].type==1&&info.scopes[0].start_bus==1&&info.scopes[0].path_count==1);
 sentinel=info;
 table[63]^=1;
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_ECHECKSUM);
 CHECK(memcmp(&info,&sentinel,sizeof(info))==0);
 n=fixture(table);put16(table+50,3);sum(table,n);
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_EFORMAT);
 n=fixture(table);put64(table+56,0xFED90001ULL);sum(table,n);
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_EFORMAT);
 n=fixture(table);put32(table+4,0xFFFFFFFFu);
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_EFORMAT);
 n=fixture(table);table[66]=1;sum(table,n);
 CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_EFORMAT);
 n=fixture(table);put32(table+4,88);put16(table+50,40);table[65]=24;
 for(size_t i=0;i<9u;i++){table[70u+i*2u]=1u;table[71u+i*2u]=0u;}
 sum(table,88u);
 CHECK(pros_acpi_dmar_parse(table,88u,&info)==PROS_DMAR_EFORMAT);
 /* All ten reserved bytes in the specification's 48-byte DMAR header reject. */
 for(size_t reserved=38u;reserved<48u;reserved++){
  n=fixture(table);table[reserved]=1u;sum(table,n);
  CHECK(pros_acpi_dmar_parse(table,n,&info)==PROS_DMAR_EFORMAT);
 }
 /* Parse a scoped RMRR and preserve its inclusive page-aligned bounds. */
 n=fixture(table);put32(table+4,104u);
 put16(table+72,1u);put16(table+74,32u);put16(table+78,0u);
 put64(table+80,0x00100000ULL);put64(table+88,0x00100FFFULL);
 table[96]=1u;table[97]=8u;table[100]=1u;table[101]=1u;table[102]=1u;
 sum(table,104u);
 CHECK(pros_acpi_dmar_parse(table,104u,&info)==PROS_DMAR_OK);
 CHECK(info.rmrr_count==1u&&info.rmrr[0].base==0x00100000ULL&&
       info.rmrr[0].limit==0x00100FFFULL&&info.rmrr[0].scope_count==1u);
 n=fixture(table);struct mem m={table,n};const unsigned char *mapped=0;
 CHECK(pros_acpi_dmar_discover(0x1000,read_mem,&m,&info)==PROS_DMAR_OK);
 CHECK(pros_acpi_dmar_discover(0,read_mem,&m,&info)==PROS_DMAR_EINVAL);
 (void)mapped;
 puts("ACPI DMAR parser tests passed");return 0;
}

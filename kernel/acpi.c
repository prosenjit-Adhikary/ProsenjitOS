#include "acpi.h"
#define MADT_FIXED 44u
#define MADT_MAX (1024u * 1024u)
static uint32_t rd32(const uint8_t *p){return (uint32_t)p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}
static uint64_t rd64(const uint8_t *p){return (uint64_t)rd32(p)|((uint64_t)rd32(p+4)<<32);}
static int sum_ok(const uint8_t *p,size_t n){uint8_t s=0;for(size_t i=0;i<n;i++)s=(uint8_t)(s+p[i]);return s==0;}
static int add_cpu(struct pros_acpi_madt *m,uint32_t id){
 for(uint32_t i=0;i<m->cpu_count;i++)if(m->cpu_apic_ids[i]==id)return -1;
 if(m->cpu_count==PROS_ACPI_MAX_CPUS)return -1;
 m->cpu_apic_ids[m->cpu_count++]=id;return 0;
}
int pros_acpi_parse_madt(const void *table,size_t available,struct pros_acpi_madt *out){
 const uint8_t *b=(const uint8_t *)table;struct pros_acpi_madt m={0};uint32_t n;size_t off;
 if(!b||!out||available<MADT_FIXED||available>MADT_MAX)return -1;
 if(b[0]!='A'||b[1]!='P'||b[2]!='I'||b[3]!='C')return -2;
 n=rd32(b+4);if(n!=available||n<MADT_FIXED||!sum_ok(b,n))return -3;
 m.lapic_address=rd32(b+36);m.flags=rd32(b+40);
 if(!m.lapic_address||(m.lapic_address&0xfffu))return -4;
 for(off=MADT_FIXED;off<n;){
  const uint8_t *e=b+off;uint8_t t,l;
  if (n - off < 2u) return -5;
  t = e[0];
  l = e[1];
  if (l < 2u || l > n - off) return -5;
  if(t==0u){if(l!=8u)return -6;if((rd32(e+4)&3u)&&add_cpu(&m,e[3]))return -7;}
  else if(t==1u){
   if(l!=12u||m.ioapic_count==PROS_ACPI_MAX_IOAPICS)return -8;
   for(uint32_t i=0;i<m.ioapic_count;i++)if(m.ioapics[i].id==e[2])return -8;
   m.ioapics[m.ioapic_count].id=e[2];m.ioapics[m.ioapic_count].address=rd32(e+4);
   m.ioapics[m.ioapic_count].gsi_base=rd32(e+8);
   if(!m.ioapics[m.ioapic_count].address||(m.ioapics[m.ioapic_count].address&0xfffu))return -8;
   m.ioapic_count++;
  }else if(t==5u){if(l!=12u)return -9;m.lapic_address=rd64(e+4);if(!m.lapic_address||(m.lapic_address&0xfffu))return -9;}
  else if(t==9u){if(l!=16u)return -10;if((rd32(e+8)&3u)&&add_cpu(&m,rd32(e+4)))return -11;}
  /* Unknown records are safely skipped only after validating their length. */
  off+=l;
 }
 if (off != n || !m.cpu_count) return -12;
 *out = m;
 return 0;
}

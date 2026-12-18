#include "acpi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct mock { uint32_t regs[16]; unsigned reserved_calls,map_calls,unmap_calls; uint64_t expected_map,expected_unmap; int reserved,fail_map; };
static void req(int ok,const char *s){if(!ok){fprintf(stderr,"IOAPIC MMIO test: %s\n",s);exit(1);}}
static int reserve(void *p,uint64_t a,uint64_t n){struct mock*m=p;(void)a;req(n==PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE,"reserved check did not cover complete MMIO page");m->reserved_calls++;return m->reserved;}
static int map(void*p,uint64_t a,uint64_t n,volatile uint32_t **r){struct mock*m=p;(void)a;req(m->expected_map==0||n==m->expected_map,"wrong mapped register window");m->map_calls++;if(m->fail_map)return -1;*r=m->regs;return 0;}
static void unmap(void*p,volatile uint32_t*r,uint64_t n){struct mock*m=p;m->unmap_calls++;req(r==m->regs&&(m->expected_unmap==0||n==m->expected_unmap),"wrong unmap");}
int main(void){
 struct pros_acpi_ioapic io={.id=1,.address=0xFEC00000u,.gsi_base=0};
 struct mock m; struct pros_acpi_ioapic_mmio_ops o; uint32_t v;
 memset(&m,0,sizeof(m));memset(&o,0,sizeof(o));m.reserved=1;m.expected_map=0x20;m.expected_unmap=0x20;m.regs[4]=0x00170011u;
 o.context=&m;o.is_reserved=reserve;o.map_uncached=map;o.unmap=unmap;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==0&&v==0x00170011u,"valid read");
 req(m.regs[0]==1&&m.reserved_calls==1&&m.map_calls==1&&m.unmap_calls==1,"selector/lifetime");
 memset(&m,0,sizeof(m));o.context=&m;v=99;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_ERESERVED&&v==0,"unreserved rejected");
 req(!m.map_calls&&!m.unmap_calls,"unreserved mapped");
 memset(&m,0,sizeof(m));m.reserved=1;m.fail_map=1;o.context=&m;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_EMAP&&!m.unmap_calls,"map failure");
 io.address|=1u;memset(&m,0,sizeof(m));o.context=&m;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_EINVAL&&!m.reserved_calls,"unaligned address");
 io.address=0xFEC00000u;
 req(pros_acpi_ioapic_read_version(&io,NULL,&v)==PROS_ACPI_IOAPIC_EINVAL,"null ops");
 req(pros_acpi_ioapic_read_version(&io,&o,NULL)==PROS_ACPI_IOAPIC_EINVAL,"null output");

 {
  struct pros_acpi_lapic_metadata meta;
  memset(&m,0,sizeof(m));m.reserved=1;
  m.expected_map=PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE;
  m.expected_unmap=PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE;
  m.regs[8]=0x01000000u;m.regs[12]=0x00140014u;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==PROS_ACPI_LAPIC_OK,
      "valid LAPIC metadata read");
  req(meta.apic_id==1u&&meta.version==0x14u&&meta.max_lvt==0x14u,
      "LAPIC metadata decoded incorrectly");
  req(m.reserved_calls==1u&&m.map_calls==1u&&m.unmap_calls==1u,
      "LAPIC mapping lifetime");

  /* Reserved LAPIC ID bits must be rejected and outputs remain cleared. */
  memset(&m,0,sizeof(m));m.reserved=1;m.regs[8]=0x01000001u;
  o.context=&m;meta.apic_id=0xAAu;meta.version=0xAAu;meta.max_lvt=0xAAu;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_ERESERVED,"reserved LAPIC ID bits accepted");
  req(meta.apic_id==0u&&meta.version==0u&&meta.max_lvt==0u&&
      m.unmap_calls==1u,"reserved LAPIC ID result/lifetime");

  /* Version register reserved bits are checked independently. */
  memset(&m,0,sizeof(m));m.reserved=1;m.regs[8]=0x01000000u;
  m.regs[12]=0x00140115u;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_ERESERVED,"reserved LAPIC version bits accepted");
  req(meta.apic_id==0u&&meta.version==0u&&meta.max_lvt==0u&&
      m.unmap_calls==1u,"reserved LAPIC version result/lifetime");

  memset(&m,0,sizeof(m));o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_ERESERVED,"unreserved LAPIC rejected");
  req(m.map_calls==0u&&m.unmap_calls==0u,"unreserved LAPIC mapped");
  memset(&m,0,sizeof(m));m.reserved=1;m.fail_map=1;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_EMAP&&m.unmap_calls==0u,"LAPIC map failure");
  req(pros_acpi_lapic_read_metadata(0xFEE00001u,&o,&meta)==
      PROS_ACPI_LAPIC_EINVAL,"unaligned LAPIC rejected");
 }
 puts("ACPI IOAPIC/LAPIC safe metadata tests passed");return 0;
}

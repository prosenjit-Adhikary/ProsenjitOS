#include "acpi.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct mock { uint32_t regs[256]; unsigned reserved_calls,map_calls,unmap_calls,write_calls,lock_calls,unlock_calls; uint8_t write_index[16]; uint32_t write_value[16]; uint64_t expected_map,expected_unmap; int reserved,fail_map,fail_write; };
static void req(int ok,const char *s){if(!ok){fprintf(stderr,"IOAPIC MMIO test: %s\n",s);exit(1);}}
static int reserve(void *p,uint64_t a,uint64_t n){struct mock*m=p;(void)a;req(n==PROS_ACPI_IOAPIC_MMIO_PAGE_SIZE,"reserved check did not cover complete MMIO page");m->reserved_calls++;return m->reserved;}
static int map(void*p,uint64_t a,uint64_t n,volatile uint32_t **r){struct mock*m=p;(void)a;req(m->expected_map==0||n==m->expected_map,"wrong mapped register window");m->map_calls++;if(m->fail_map)return -1;*r=m->regs;return 0;}
static void unmap(void*p,volatile uint32_t*r,uint64_t n){struct mock*m=p;m->unmap_calls++;req(r==m->regs&&(m->expected_unmap==0||n==m->expected_unmap),"wrong unmap");}
static int read_reg(void*p,volatile uint32_t*r,uint8_t index,uint32_t*v){struct mock*m=p;req(r==m->regs&&v!=NULL,"bad indirect read");*v=m->regs[index];return 0;}
static int write_reg(void*p,volatile uint32_t*r,uint8_t index,uint32_t v){struct mock*m=p;req(r==m->regs,"bad indirect write");m->write_calls++;if(m->write_calls<=16u){m->write_index[m->write_calls-1u]=index;m->write_value[m->write_calls-1u]=v;}if(m->fail_write==(int)m->write_calls)return -1;m->regs[index]=v;return 0;}
static uint64_t lock_reg(void*p){struct mock*m=p;m->lock_calls++;return 0xA55Au;}
static void unlock_reg(void*p,uint64_t state){struct mock*m=p;req(state==0xA55Au,"lock state not preserved");m->unlock_calls++;}


int main(void){
 struct pros_acpi_ioapic io={.id=1,.address=0xFEC00000u,.gsi_base=0};
 struct mock m; struct pros_acpi_ioapic_mmio_ops o; uint32_t v;
 memset(&m,0,sizeof(m));memset(&o,0,sizeof(o));m.reserved=1;m.expected_map=0x20;m.expected_unmap=0x20;m.regs[4]=0x00170011u;
 o.context=&m;o.is_reserved=reserve;o.map_uncached=map;o.unmap=unmap;o.lock=lock_reg;o.unlock=unlock_reg;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==0&&v==0x00170011u,"valid read");
 req(m.regs[0]==1&&m.reserved_calls==1&&m.map_calls==1&&m.unmap_calls==1,"selector/lifetime");
 req(m.lock_calls==1&&m.unlock_calls==1,"IOAPIC version selector/data read was not serialized");
 memset(&m,0,sizeof(m));o.context=&m;v=99;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_ERESERVED&&v==0,"unreserved rejected");
 req(!m.map_calls&&!m.unmap_calls,"unreserved mapped");
 memset(&m,0,sizeof(m));m.reserved=1;m.fail_map=1;o.context=&m;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_EMAP&&!m.unmap_calls&&!m.lock_calls,"map failure");
 io.address|=1u;memset(&m,0,sizeof(m));o.context=&m;
 req(pros_acpi_ioapic_read_version(&io,&o,&v)==PROS_ACPI_IOAPIC_EINVAL&&!m.reserved_calls,"unaligned address");
 io.address=0xFEC00000u;
 req(pros_acpi_ioapic_read_version(&io,NULL,&v)==PROS_ACPI_IOAPIC_EINVAL,"null ops");
 req(pros_acpi_ioapic_read_version(&io,&o,NULL)==PROS_ACPI_IOAPIC_EINVAL,"null output");
 {
  struct pros_acpi_ioapic_mmio_ops unlocked=o;
  memset(&m,0,sizeof(m));m.reserved=1;unlocked.context=&m;
  unlocked.lock=NULL;
  req(pros_acpi_ioapic_read_version(&io,&unlocked,&v)==
      PROS_ACPI_IOAPIC_EINVAL&&m.map_calls==0u,
      "IOAPIC version read accepted missing transaction lock");
  unlocked=o;unlocked.context=&m;unlocked.unlock=NULL;
  req(pros_acpi_ioapic_read_version(&io,&unlocked,&v)==
      PROS_ACPI_IOAPIC_EINVAL&&m.map_calls==0u,
      "IOAPIC version read accepted missing unlock callback");
 }

 {
  struct pros_acpi_lapic_metadata meta;
  memset(&m,0,sizeof(m));m.reserved=1;
  m.expected_map=PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE;
  m.expected_unmap=PROS_ACPI_LAPIC_REGISTER_WINDOW_SIZE;
  m.regs[8]=0x01000000u;m.regs[12]=0x00050014u;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==PROS_ACPI_LAPIC_OK,
      "valid LAPIC metadata read");
  req(meta.apic_id==1u&&meta.version==0x14u&&meta.max_lvt==5u,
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

  /* A zero LAPIC version byte is not valid hardware metadata. */
  memset(&m,0,sizeof(m));m.reserved=1;m.regs[8]=0x01000000u;
  m.regs[12]=0x00050000u;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_EFORMAT,"zero LAPIC version accepted");
  req(meta.apic_id==0u&&meta.version==0u&&meta.max_lvt==0u&&
      m.unmap_calls==1u,"zero LAPIC version result/lifetime");

  /* Max-LVT is a separate field; reject values outside the supported xAPIC map. */
  memset(&m,0,sizeof(m));m.reserved=1;m.regs[8]=0x01000000u;
  m.regs[12]=0x00140014u;o.context=&m;
  req(pros_acpi_lapic_read_metadata(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_EFORMAT,"unsupported LAPIC max-LVT value accepted");
  req(meta.apic_id==0u&&meta.version==0u&&meta.max_lvt==0u&&
      m.unmap_calls==1u,"unsupported max-LVT result/lifetime");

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

 {
  struct pros_acpi_madt route_madt;
  struct pros_acpi_gsi_route route={.gsi=5u,.pin=5u,.ioapic_index=0u};
  memset(&route_madt,0,sizeof(route_madt));route_madt.ioapic_count=1u;
  route_madt.ioapics[0]=io;
  memset(&m,0,sizeof(m));m.reserved=1;m.expected_map=0x20u;m.expected_unmap=0x20u;
  m.regs[1]=0x00170011u;m.regs[0x1Au]=0x55u;
  o.context=&m;o.read_register=read_reg;o.write_register=write_reg;o.lock=lock_reg;o.unlock=unlock_reg;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,1u,0u,1u)==
      PROS_ACPI_IOAPIC_OK,"masked-first IOAPIC route programming failed");
  req(m.regs[0x1Au]==0x00012042u&&m.regs[0x1Bu]==0x02000000u,
      "masked route low/high dwords incorrect");
  req(m.write_calls==3u&&m.write_index[0]==0x1Au&&
      m.write_index[1]==0x1Bu&&m.write_index[2]==0x1Au,
      "route was not masked before destination/vector programming");
  req(m.unmap_calls==1u&&m.lock_calls==1u&&m.unlock_calls==1u,"successful route mapping/lock lifetime");

  memset(&m,0,sizeof(m));m.reserved=1;m.regs[1]=0x00170011u;
  o.context=&m;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x51u,0xA5u,1u,1u,0u)==
      PROS_ACPI_IOAPIC_EUNSUPPORTED,"unmask without handler admission was not rejected");
  req(m.map_calls==0u&&m.write_calls==0u&&m.lock_calls==0u,
      "rejected unmask touched IOAPIC hardware");

  memset(&m,0,sizeof(m));m.reserved=1;m.regs[1]=0x00170011u;
  m.fail_write=2;o.context=&m;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,0u,0u,1u)==
      PROS_ACPI_IOAPIC_EIO,"destination write failure not reported");
  req((m.regs[0x1Au]&PROS_ACPI_IOAPIC_REDIR_MASKED)!=0u&&
      m.unmap_calls==1u&&m.lock_calls==1u&&m.unlock_calls==1u,"failed route was not left masked/unmapped");

  memset(&m,0,sizeof(m));m.reserved=1;m.regs[1]=0x00170011u;
  o.context=&m;route.pin=24u;route.gsi=24u;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,0u,0u,1u)==
      PROS_ACPI_IOAPIC_EFORMAT,"out-of-range IOAPIC pin accepted");
  req(m.map_calls==1u&&m.unmap_calls==1u,"out-of-range route mapping lifetime");
  route.pin=5u;route.gsi=6u;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,0u,0u,1u)==
      PROS_ACPI_IOAPIC_EINVAL,"mismatched GSI/pin accepted");
  req(m.map_calls==1u,"invalid route mapped hardware");

  memset(&m,0,sizeof(m));m.reserved=1;m.regs[1]=0x01000011u;
  o.context=&m;route.gsi=5u;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,0u,0u,1u)==
      PROS_ACPI_IOAPIC_EFORMAT,"reserved IOAPIC version bits accepted");
  req(m.write_calls==0u&&m.unmap_calls==1u,
      "malformed IOAPIC version changed routing state");

  memset(&m,0,sizeof(m));m.reserved=1;m.regs[1]=0x00170000u;
  o.context=&m;
  req(pros_acpi_ioapic_program_redirection(&route_madt,&route,&o,0x42u,2u,0u,0u,1u)==
      PROS_ACPI_IOAPIC_EFORMAT,"zero IOAPIC version accepted");
  req(m.write_calls==0u&&m.unmap_calls==1u,
      "zero-version IOAPIC changed routing state");
 }

 {
  struct pros_acpi_lapic_metadata meta={.apic_id=1u,.version=0x14u,.max_lvt=5u};
  const uint32_t lvt_offsets[]={0x320u,0x330u,0x340u,0x350u,0x360u,0x370u};
  memset(&m,0,sizeof(m));m.reserved=1;
  m.expected_map=PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE;
  m.expected_unmap=PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE;
  m.regs[0xF0u/4u]=0x00000123u;
  m.regs[0x80u/4u]=0x55u;
  for(unsigned i=0u;i<6u;i++)m.regs[lvt_offsets[i]/4u]=0x42u+i;
  o.context=&m;
  req(pros_acpi_lapic_prepare_disabled(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_OK,"LAPIC disabled preparation failed");
  req((m.regs[0xF0u/4u]&0x1FFu)==0xFFu,
      "LAPIC SVR did not select spurious vector and remain software-disabled");
  req(m.regs[0x80u/4u]==0u,"LAPIC task priority was not cleared");
  for(unsigned i=0u;i<6u;i++)
   req((m.regs[lvt_offsets[i]/4u]&(1u<<16))!=0u,
       "implemented LAPIC LVT was not masked");
  req(m.map_calls==1u&&m.unmap_calls==1u,
      "LAPIC preparation mapping lifetime");

  memset(&m,0,sizeof(m));m.reserved=1;o.context=&m;meta.max_lvt=6u;
  m.expected_map=PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE;
  m.expected_unmap=PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE;
  m.regs[0x2F0u/4u]=0x77u;
  req(pros_acpi_lapic_prepare_disabled(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_OK&&
      (m.regs[0x2F0u/4u]&(1u<<16))!=0u,
      "LAPIC CMCI LVT was not masked when implemented");

  memset(&m,0,sizeof(m));o.context=&m;meta.max_lvt=7u;
  req(pros_acpi_lapic_prepare_disabled(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_EFORMAT&&m.map_calls==0u,
      "unsupported LAPIC LVT count reached MMIO");

  meta.max_lvt=5u;memset(&m,0,sizeof(m));m.reserved=0;o.context=&m;
  req(pros_acpi_lapic_prepare_disabled(0xFEE00000u,&o,&meta)==
      PROS_ACPI_LAPIC_ERESERVED&&m.map_calls==0u,
      "unreserved LAPIC preparation mapped MMIO");
 }
 {
  uint32_t lapic_registers[PROS_ACPI_LAPIC_MMIO_WINDOW_SIZE/sizeof(uint32_t)];
  memset(lapic_registers,0xA5,sizeof(lapic_registers));
  req(pros_acpi_lapic_write_eoi(lapic_registers)==PROS_ACPI_LAPIC_OK,
      "LAPIC EOI write failed");
  req(lapic_registers[PROS_ACPI_LAPIC_REG_EOI/sizeof(uint32_t)]==0u,
      "LAPIC EOI register did not receive zero");
  req(lapic_registers[0x80u/sizeof(uint32_t)]==0xA5A5A5A5u &&
      lapic_registers[0xF0u/sizeof(uint32_t)]==0xA5A5A5A5u,
      "LAPIC EOI touched unrelated registers");
  req(pros_acpi_lapic_write_eoi(NULL)==PROS_ACPI_LAPIC_EINVAL,
      "null LAPIC mapping accepted for EOI");
 }
 puts("ACPI IOAPIC/LAPIC safe metadata tests passed");return 0;
}

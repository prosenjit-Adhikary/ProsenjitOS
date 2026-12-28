#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "scheduler_cpu_admission.h"
#define CHECK(c) do { if (!(c)) { \
 fprintf(stderr,"scheduler_cpu_admission_test:%d: %s\n",__LINE__,#c); return 1; } } while (0)
int main(void)
{
 struct pros_cpu_local cpu;
 CHECK(!pros_scheduler_cpu_admitted(0));
 memset(&cpu,0,sizeof(cpu));
 cpu.self=(uint64_t)(uintptr_t)&cpu; cpu.logical_id=0u;
 cpu.topology_index=0u; cpu.is_bsp=1u;
 __atomic_store_n(&cpu.online,0u,__ATOMIC_RELEASE);
 CHECK(!pros_scheduler_cpu_admitted(&cpu));
 __atomic_store_n(&cpu.online,1u,__ATOMIC_RELEASE);
 CHECK(pros_scheduler_cpu_admitted(&cpu));
 cpu.is_bsp=0u;
 __atomic_store_n(&cpu.online,1u,__ATOMIC_RELEASE);
 CHECK(!pros_scheduler_cpu_admitted(&cpu)); /* AP still lacks IPI readiness. */
 __atomic_store_n(&cpu.ipi_ready,1u,__ATOMIC_RELEASE);
 cpu.arch_state=0x1000u;
 cpu.idt_base=0x2000u; cpu.idt_limit=4095u;
 cpu.gdt_base=0x3000u; cpu.gdt_limit=63u; cpu.tss_selector=0x28u;
 cpu.kernel_stack_top=0xFFFF800000004000ULL;
 cpu.bootstrap_stack_top=0xFFFF800000008000ULL;
 CHECK(pros_scheduler_cpu_admitted(&cpu));
 cpu.idt_limit=0u; CHECK(!pros_scheduler_cpu_admitted(&cpu)); cpu.idt_limit=4095u;
 cpu.ipi_ready=0u; CHECK(!pros_scheduler_cpu_admitted(&cpu)); cpu.ipi_ready=1u;
 cpu.online=0u; CHECK(!pros_scheduler_cpu_admitted(&cpu)); cpu.online=1u;
 cpu.is_bsp=1u; cpu.ipi_ready=0u; cpu.arch_state=0u;
 cpu.idt_base=0u; cpu.idt_limit=0u; cpu.gdt_base=0u; cpu.tss_selector=0u;
 cpu.kernel_stack_top=0u; cpu.bootstrap_stack_top=0u;
 CHECK(pros_scheduler_cpu_admitted(&cpu));
 cpu.self=0u; CHECK(!pros_scheduler_cpu_admitted(&cpu));
 cpu.self=(uint64_t)(uintptr_t)&cpu; cpu.topology_index=1u;
 CHECK(!pros_scheduler_cpu_admitted(&cpu));
 cpu.topology_index=0u; cpu.logical_id=64u;
 CHECK(!pros_scheduler_cpu_admitted(&cpu));
 cpu.logical_id=0u; cpu.is_bsp=2u;
 CHECK(!pros_scheduler_cpu_admitted(&cpu));
 puts("scheduler_cpu_admission_test: PASS"); return 0;
}

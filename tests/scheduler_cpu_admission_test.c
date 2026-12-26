#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "scheduler_cpu_admission.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "scheduler_cpu_admission_test:%d: %s\n", \
                __LINE__, #condition); \
        return 1; \
    } \
} while (0)

int main(void)
{
    struct pros_cpu_local cpu;

    CHECK(!pros_scheduler_cpu_admitted(0));
    memset(&cpu, 0, sizeof(cpu));
    cpu.self = (uint64_t)(uintptr_t)&cpu;
    cpu.logical_id = 0u;
    cpu.topology_index = 0u;
    cpu.is_bsp = 1u;
    __atomic_store_n(&cpu.online, 0u, __ATOMIC_RELEASE);
    CHECK(!pros_scheduler_cpu_admitted(&cpu));

    __atomic_store_n(&cpu.online, 1u, __ATOMIC_RELEASE);
    CHECK(pros_scheduler_cpu_admitted(&cpu));

    /* AP records never enter the current global scheduler implementation. */
    cpu.is_bsp = 0u;
    CHECK(!pros_scheduler_cpu_admitted(&cpu));
    cpu.is_bsp = 1u;

    /* A corrupt identity tuple must not acquire scheduler ownership. */
    cpu.self = 0u;
    CHECK(!pros_scheduler_cpu_admitted(&cpu));
    cpu.self = (uint64_t)(uintptr_t)&cpu;
    cpu.topology_index = 1u;
    CHECK(!pros_scheduler_cpu_admitted(&cpu));
    cpu.topology_index = 0u;
    cpu.logical_id = 64u;
    CHECK(!pros_scheduler_cpu_admitted(&cpu));
    cpu.logical_id = 0u;
    cpu.is_bsp = 2u;
    CHECK(!pros_scheduler_cpu_admitted(&cpu));

    puts("scheduler_cpu_admission_test: PASS (BSP-only global scheduler fence)");
    return 0;
}

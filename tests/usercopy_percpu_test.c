#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "usercopy.h"
#include "cpu_local.h"
#include "address_space.h"

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "usercopy_percpu_test:%d: %s\n", \
                __LINE__, #condition); \
        return 1; \
    } \
} while (0)

static struct pros_cpu_local *selected_cpu;
static uint32_t pin_calls;
static uint32_t unpin_calls;
static uint32_t copy_from_calls;
static uint32_t copy_to_calls;
static int fail_next_pin;
static int copy_result;

struct pros_cpu_local *kernel_cpu_current_local(void)
{
    return selected_cpu;
}

int address_space_pin_user_range(struct pros_address_space *space,
                                 uint64_t address, uint64_t size,
                                 int write_access,
                                 struct pros_user_range_pin *pin)
{
    (void)address;
    (void)size;
    (void)write_access;
    ++pin_calls;
    if (!space || !pin || fail_next_pin) {
        fail_next_pin = 0;
        return -1;
    }
    pin->space = space;
    pin->active = 1u;
    return 0;
}

int address_space_unpin_user_range(struct pros_user_range_pin *pin)
{
    if (!pin || pin->active != 1u || !pin->space)
        return -1;
    pin->space = 0;
    pin->active = 0u;
    ++unpin_calls;
    return 0;
}

int copy_from_user_asm(void *destination, const void *source, uint64_t size)
{
    (void)destination;
    (void)source;
    (void)size;
    ++copy_from_calls;
    return copy_result;
}

int copy_to_user_asm(void *destination, const void *source, uint64_t size)
{
    (void)destination;
    (void)source;
    (void)size;
    ++copy_to_calls;
    return copy_result;
}

static void init_cpu(struct pros_cpu_local *cpu, uint32_t id, uint32_t is_bsp)
{
    memset(cpu, 0, sizeof(*cpu));
    cpu->self = (uint64_t)(uintptr_t)cpu;
    cpu->logical_id = id;
    cpu->topology_index = id;
    cpu->is_bsp = is_bsp;
    __atomic_store_n(&cpu->online, 1u, __ATOMIC_RELEASE);
}

int main(void)
{
    struct pros_cpu_local cpu0, cpu1;
    struct pros_address_space space;
    uint8_t buffer[16] = {0};

    memset(&space, 0, sizeof(space));
    init_cpu(&cpu0, 0u, 1u);
    init_cpu(&cpu1, 1u, 0u);

    __atomic_store_n(&cpu0.usercopy_fault_active, 7u, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu0.usercopy_fault_rip, 0x1111u, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu1.usercopy_fault_active, 9u, __ATOMIC_RELAXED);
    __atomic_store_n(&cpu1.usercopy_fault_rip, 0x2222u, __ATOMIC_RELAXED);

    selected_cpu = &cpu0;
    CHECK(percpu_init() == 0);
    CHECK(usercopy_fault_active() == 0u);
    CHECK(usercopy_fault_rip() == 0u);
    CHECK(__atomic_load_n(&cpu1.usercopy_fault_active, __ATOMIC_ACQUIRE) == 9u);
    CHECK(__atomic_load_n(&cpu1.usercopy_fault_rip, __ATOMIC_ACQUIRE) == 0x2222u);

    __atomic_store_n(&cpu0.usercopy_fault_active, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&cpu0.usercopy_fault_rip, 0xA0A0u, __ATOMIC_RELEASE);
    CHECK(usercopy_fault_active() == 1u);
    CHECK(usercopy_fault_rip() == 0xA0A0u);

    selected_cpu = &cpu1;
    CHECK(usercopy_fault_active() == 9u);
    CHECK(usercopy_fault_rip() == 0x2222u);
    usercopy_fault_clear();
    CHECK(usercopy_fault_active() == 0u);
    CHECK(usercopy_fault_rip() == 0u);
    CHECK(__atomic_load_n(&cpu0.usercopy_fault_active, __ATOMIC_ACQUIRE) == 1u);
    CHECK(__atomic_load_n(&cpu0.usercopy_fault_rip, __ATOMIC_ACQUIRE) == 0xA0A0u);

    selected_cpu = 0;
    CHECK(copy_from_user(&space, buffer, 0x80000000u, sizeof(buffer)) == -1);
    CHECK(copy_to_user(&space, 0x80000000u, buffer, sizeof(buffer)) == -1);
    CHECK(copy_from_calls == 0u && copy_to_calls == 0u);

    selected_cpu = &cpu0;
    CHECK(copy_from_user(&space, buffer, 0x80000000u, sizeof(buffer)) == 0);
    CHECK(copy_to_user(&space, 0x80000000u, buffer, sizeof(buffer)) == 0);
    CHECK(copy_from_calls == 1u && copy_to_calls == 1u);
    CHECK(pin_calls == 2u && unpin_calls == 2u);

    /* A failed pin must not touch user memory or attempt an unpin. */
    fail_next_pin = 1;
    CHECK(copy_from_user(&space, buffer, 0x80000000u, sizeof(buffer)) == -1);
    CHECK(copy_from_calls == 1u && unpin_calls == 2u);

    /* A faulting assembly copy must still retire its address-space pin. */
    copy_result = -1;
    CHECK(copy_to_user(&space, 0x80000000u, buffer, sizeof(buffer)) == -1);
    CHECK(copy_to_calls == 2u && pin_calls == 4u && unpin_calls == 3u);

    selected_cpu = 0;
    CHECK(percpu_init() == -1);
    CHECK(usercopy_fault_active() == 0u);
    CHECK(usercopy_fault_rip() == 0u);
    selected_cpu = &cpu1;
    __atomic_store_n(&cpu1.online, 0u, __ATOMIC_RELEASE);
    CHECK(percpu_init() == -1);
    CHECK(copy_from_user(&space, buffer, 0x80000000u, sizeof(buffer)) == -1);
    __atomic_store_n(&cpu1.online, 1u, __ATOMIC_RELEASE);
    cpu1.self = 0u;
    CHECK(percpu_init() == -1);

    puts("usercopy_percpu_test: PASS (isolated CPU-local fault state and fail-closed GS admission)");
    return 0;
}

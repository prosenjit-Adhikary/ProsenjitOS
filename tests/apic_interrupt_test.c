#include "apic_interrupt.h"
#include <stdio.h>
#include <stdlib.h>

#define CHECK(x) do { if (!(x)) { \
    fprintf(stderr, "APIC interrupt test failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #x); \
    exit(1); \
} } while (0)

static uint64_t *expected_timer_frame;
static uint32_t timer_callback_count;

static void test_timer_callback(uint64_t *frame)
{
    CHECK(frame == expected_timer_frame);
    ++timer_callback_count;
}

int main(void)
{
    volatile uint32_t lapic_registers[256] __attribute__((aligned(16))) = {0};
    struct pros_apic_interrupt_controller controller = {0};
    struct pros_apic_interrupt_controller uninitialized = {0};
    uint64_t frame[20] = {0};

    CHECK(pros_apic_interrupt_controller_init(0, lapic_registers,
                                               test_timer_callback) ==
          PROS_APIC_EINVAL);
    CHECK(pros_apic_interrupt_controller_init(&controller, 0,
                                               test_timer_callback) ==
          PROS_APIC_EINVAL);
    CHECK(pros_apic_interrupt_controller_init(&controller, lapic_registers,
                                               0) == PROS_APIC_EINVAL);
    CHECK(pros_apic_interrupt_controller_init(
              &controller,
              (volatile uint32_t *)((uintptr_t)lapic_registers + 1u),
              test_timer_callback) == PROS_APIC_EINVAL);
    CHECK(pros_apic_interrupt_dispatch(&uninitialized, frame) ==
          PROS_APIC_EINVAL);

    CHECK(pros_apic_interrupt_controller_init(&controller, lapic_registers,
                                               test_timer_callback) ==
          PROS_APIC_OK);

    /* Timer callback receives the GPR frame; the dispatcher owns one EOI. */
    frame[0] = PROS_APIC_VECTOR_LAPIC_TIMER;
    frame[1] = 0u;
    expected_timer_frame = &frame[2];
    lapic_registers[0x0B0u / 4u] = 0xA5A5u;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_OK);
    CHECK(timer_callback_count == 1u);
    CHECK(controller.timer_interrupts == 1u);
    CHECK(controller.eoi_count == 1u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0u);

    /* APIC error delivery clears ESR and sends exactly one EOI. */
    frame[0] = PROS_APIC_VECTOR_ERROR;
    lapic_registers[0x280u / 4u] = 0x12345678u;
    lapic_registers[0x0B0u / 4u] = 0xA5A5u;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_OK);
    CHECK(controller.error_interrupts == 1u);
    CHECK(controller.eoi_count == 2u);
    CHECK(lapic_registers[0x280u / 4u] == 0u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0u);

    /* Spurious vectors must never write EOI or change the EOI counter. */
    frame[0] = PROS_APIC_VECTOR_SPURIOUS;
    lapic_registers[0x0B0u / 4u] = 0x55AAu;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_OK);
    CHECK(controller.spurious_interrupts == 1u);
    CHECK(controller.eoi_count == 2u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0x55AAu);

    /* Unexpected but valid external vectors are retired exactly once. */
    frame[0] = 0x42u;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_OK);
    CHECK(controller.unexpected_interrupts == 1u);
    CHECK(controller.eoi_count == 3u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0u);

    /* System/PIC/exception vectors are rejected without touching LAPIC EOI. */
    frame[0] = 0x20u;
    lapic_registers[0x0B0u / 4u] = 0xAA55u;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_EINVAL);
    CHECK(controller.eoi_count == 3u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0xAA55u);

    frame[0] = 0xE0u;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_EINVAL);
    CHECK(controller.eoi_count == 3u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0xAA55u);

    /* The syscall vector is reserved and cannot be accepted as an APIC IRQ. */
    frame[0] = PROS_APIC_VECTOR_SYSCALL;
    CHECK(pros_apic_interrupt_dispatch(&controller, frame) == PROS_APIC_EINVAL);
    CHECK(controller.eoi_count == 3u);
    CHECK(lapic_registers[0x0B0u / 4u] == 0xAA55u);

    puts("APIC timer/error/spurious dispatch and exactly-once EOI tests passed.");
    return 0;
}

#include <stdint.h>
#include <stdio.h>
#include "apic_irq.h"

static int expect(uint8_t vector, enum pros_apic_vector_kind expected,
                  uint8_t eoi, const char *name)
{
    enum pros_apic_vector_kind kind = PROS_APIC_VECTOR_INVALID;
    uint8_t required = 0xFFu;
    int rc = pros_apic_vector_decode(vector, &kind, &required);
    if (rc != PROS_APIC_IRQ_OK || kind != expected || required != eoi) {
        fprintf(stderr, "APIC vector policy: %s failed (vector=0x%02x rc=%d kind=%d eoi=%u)\n",
                name, vector, rc, (int)kind, required);
        return 1;
    }
    return 0;
}

static int expect_invalid(uint8_t vector)
{
    enum pros_apic_vector_kind kind = PROS_APIC_VECTOR_DEVICE_KIND;
    uint8_t required = 0xFFu;
    int rc = pros_apic_vector_decode(vector, &kind, &required);
    if (rc != PROS_APIC_IRQ_EINVAL ||
        kind != PROS_APIC_VECTOR_INVALID || required != 0u) {
        fprintf(stderr, "APIC vector policy: reserved vector 0x%02x accepted\n",
                vector);
        return 1;
    }
    return 0;
}

int main(void)
{
    int failures = 0;
    failures += expect(PROS_APIC_VECTOR_TIMER,
                       PROS_APIC_VECTOR_TIMER_KIND, 1u, "timer EOI");
    failures += expect(PROS_APIC_VECTOR_KEYBOARD,
                       PROS_APIC_VECTOR_KEYBOARD_KIND, 1u, "keyboard EOI");
    failures += expect(PROS_APIC_VECTOR_ERROR,
                       PROS_APIC_VECTOR_ERROR_KIND, 1u, "error EOI");
    failures += expect(PROS_APIC_VECTOR_SPURIOUS,
                       PROS_APIC_VECTOR_SPURIOUS_KIND, 0u,
                       "spurious interrupt has no EOI");
    failures += expect(0x42u, PROS_APIC_VECTOR_DEVICE_KIND, 1u,
                       "first device vector");
    failures += expect(0x7Eu, PROS_APIC_VECTOR_DEVICE_KIND, 1u,
                       "last device vector");

    /* Exhaustively reject exceptions, legacy PIC vectors, syscall and
     * every unallocated vector outside the explicitly owned APIC window. */
    for (uint32_t vector = 0u; vector <= 0xFFu; ++vector) {
        enum pros_apic_vector_kind kind;
        uint8_t eoi;
        int owned = (vector >= 0x40u && vector <= 0x7Eu) ||
                    vector == PROS_APIC_VECTOR_SPURIOUS;
        if (!owned)
            failures += expect_invalid((uint8_t)vector);
        else if (pros_apic_vector_decode((uint8_t)vector, &kind, &eoi) !=
                 PROS_APIC_IRQ_OK)
            ++failures;
    }

    failures += pros_apic_vector_decode(PROS_APIC_VECTOR_TIMER, 0, 0) !=
                PROS_APIC_IRQ_EINVAL;
    if (failures != 0)
        return 1;
    puts("ProsenjitOS: APIC vector ownership and EOI policy tests passed");
    return 0;
}

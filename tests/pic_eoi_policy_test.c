#include <stdint.h>
#include <stdio.h>
#include "pic.h"

static int expect(enum pic_eoi_action got, enum pic_eoi_action want,
                  const char *name)
{
    if (got == want)
        return 0;
    fprintf(stderr, "PIC EOI policy: %s: got %d expected %d\n",
            name, (int)got, (int)want);
    return 1;
}

int main(void)
{
    int failures = 0;

    failures += expect(pic_spurious_eoi_action(7u, 0x00u),
                       PIC_EOI_ACTION_NONE, "spurious IRQ7");
    failures += expect(pic_spurious_eoi_action(7u, 0x80u),
                       PIC_EOI_ACTION_FULL, "real IRQ7");
    failures += expect(pic_spurious_eoi_action(15u, 0x00u),
                       PIC_EOI_ACTION_MASTER_ONLY, "spurious IRQ15");
    failures += expect(pic_spurious_eoi_action(15u, 0x80u),
                       PIC_EOI_ACTION_FULL, "real IRQ15");
    failures += expect(pic_spurious_eoi_action(8u, 0x00u),
                       PIC_EOI_ACTION_FULL, "real slave IRQ8");
    failures += expect(pic_spurious_eoi_action(14u, 0x00u),
                       PIC_EOI_ACTION_FULL, "real slave IRQ14");
    failures += expect(pic_spurious_eoi_action(0u, 0x00u),
                       PIC_EOI_ACTION_FULL, "master IRQ0");
    failures += expect(pic_spurious_eoi_action(16u, 0xFFu),
                       PIC_EOI_ACTION_INVALID, "out-of-range IRQ");
    if (failures != 0)
        return 1;
    puts("ProsenjitOS: PIC spurious IRQ7/IRQ15 EOI policy tests passed");
    return 0;
}

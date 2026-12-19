#ifndef PROSENJIT_PIC_H
#define PROSENJIT_PIC_H

#include <stdint.h>
int pic_init_for_timer(void);
int pic_enable_irq(uint8_t irq);
int pic_disable_irq(uint8_t irq);
/* Mask both 8259 controllers. Caller must have local interrupts disabled. */
void pic_mask_all(void);
void pic_eoi_master(void);
enum pic_eoi_action {
    PIC_EOI_ACTION_INVALID = -1,
    PIC_EOI_ACTION_FULL = 0,
    PIC_EOI_ACTION_NONE = 1,
    PIC_EOI_ACTION_MASTER_ONLY = 2
};

/* Pure policy helper, shared with host regression tests. */
static inline enum pic_eoi_action pic_spurious_eoi_action(uint8_t irq,
                                                           uint8_t isr)
{
    if (irq >= 16u)
        return PIC_EOI_ACTION_INVALID;
    if (irq == 7u && (isr & 0x80u) == 0u)
        return PIC_EOI_ACTION_NONE;
    if (irq == 15u && (isr & 0x80u) == 0u)
        return PIC_EOI_ACTION_MASTER_ONLY;
    return PIC_EOI_ACTION_FULL;
}

/* Acknowledge an IRQ; automatically applies 8259 spurious IRQ7/IRQ15 rules.
 * Returns 0 for a real IRQ, 1 for a handled spurious IRQ, and -1 if invalid. */
int pic_eoi_irq(uint8_t irq);
#endif

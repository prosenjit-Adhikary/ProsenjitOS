#ifndef PROSENJIT_PIC_H
#define PROSENJIT_PIC_H

#include <stdint.h>
int pic_init_for_timer(void);
void pic_eoi_master(void);
/* Read/change only the selected PIC line. IRQ2 cascade state is deliberately
 * independent and must be saved/restored separately for slave IRQ handoff. */
int pic_get_irq_mask(uint8_t irq, uint8_t *masked_out);
int pic_set_irq_mask(uint8_t irq, uint8_t masked);
#endif

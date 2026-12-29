#ifndef PROSENJIT_PIC_H
#define PROSENJIT_PIC_H

#include <stdint.h>
int pic_init_for_timer(void);
int pic_enable_irq(uint8_t irq);
int pic_disable_irq(uint8_t irq);
void pic_eoi_master(void);
#endif

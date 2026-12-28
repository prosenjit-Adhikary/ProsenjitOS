#ifndef PROSENJIT_FATFS_PROVIDER_H
#define PROSENJIT_FATFS_PROVIDER_H

#include <stdint.h>

int pros_fatfs_provider_init(void);
int pros_fatfs_provider_selftest(void);
void pros_fatfs_provider_reset_diagnostics(void);
void pros_fatfs_provider_get_diagnostics(uint32_t *site, int *result);

#endif

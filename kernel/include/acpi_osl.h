#ifndef PROSENJIT_ACPI_OSL_H
#define PROSENJIT_ACPI_OSL_H

/* Returns 0 on pass, 1 when firmware supplied no RSDP, negative on failure. */
int pros_acpi_osl_selftest(void);

#endif

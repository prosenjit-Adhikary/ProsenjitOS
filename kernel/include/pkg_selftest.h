#ifndef PROSENJIT_PKG_SELFTEST_H
#define PROSENJIT_PKG_SELFTEST_H

#include <stdint.h>

/*
 * Package store acceptance on a RAM-backed ProsenjitFS (test boot only).
 * Returns 0, or the source line of the first failed check.
 */
int pros_pkg_selftest(uint32_t *fault_points);

#endif

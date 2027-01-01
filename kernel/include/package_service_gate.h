#ifndef PROSENJIT_PACKAGE_SERVICE_GATE_H
#define PROSENJIT_PACKAGE_SERVICE_GATE_H

#include <stdint.h>

struct pros_pkg_service_gate {
    volatile uint32_t busy;
};

enum {
    PROS_PKG_SERVICE_GATE_OK = 0,
    PROS_PKG_SERVICE_GATE_EBUSY = 1,
    PROS_PKG_SERVICE_GATE_EINVAL = -1
};

/* Non-blocking admission: fail fast rather than spinning on shared workspace. */
static inline int pros_pkg_service_gate_try_enter(
    struct pros_pkg_service_gate *gate)
{
    uint32_t expected = 0u;

    if (!gate)
        return PROS_PKG_SERVICE_GATE_EINVAL;
    return __atomic_compare_exchange_n(&gate->busy, &expected, 1u, 0,
                                       __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)
        ? PROS_PKG_SERVICE_GATE_OK : PROS_PKG_SERVICE_GATE_EBUSY;
}

static inline void pros_pkg_service_gate_leave(
    struct pros_pkg_service_gate *gate)
{
    if (gate)
        __atomic_store_n(&gate->busy, 0u, __ATOMIC_RELEASE);
}

#endif

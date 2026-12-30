#include "init_trust_store.h"

#include <stdint.h>
#include <stdio.h>

int main(void)
{
    int result = pros_init_trust_store_selftest();
    if (result != 0) {
        fprintf(stderr, "init trust-store selftest failed: %d\n", result);
        return 1;
    }
    puts("Init trust-store tests passed (one immutable owner key; unknown keys fail closed).");
    return 0;
}

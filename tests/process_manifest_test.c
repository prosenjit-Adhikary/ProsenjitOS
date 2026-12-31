#include <stdio.h>
#include "process_manifest.h"

int main(void)
{
    int rc = pros_process_manifest_selftest();
    if (rc != 0) {
        (void)fprintf(stderr, "process manifest selftest failed: %d\n", rc);
        return 1;
    }
    puts("process image manifest tests passed");
    return 0;
}

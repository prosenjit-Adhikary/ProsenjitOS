#include "nvme.h"
#include <stdio.h>
int main(void)
{
    if (pros_nvme_controller_selftest() != PROS_NVME_OK) {
        fputs("NVMe controller register/queue geometry tests failed\\n", stderr);
        return 1;
    }
    puts("NVMe controller register/queue geometry tests passed");
    return 0;
}

#include "nvme.h"
#include <stdio.h>
int main(void)
{
    if (pros_nvme_controller_selftest() != PROS_NVME_OK) {
        fputs("NVMe doorbell register offset tests failed\\n", stderr);
        return 1;
    }
    puts("NVMe doorbell register offset tests passed");
    return 0;
}

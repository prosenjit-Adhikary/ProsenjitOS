#include "nvme.h"
#include <stdio.h>
#include <string.h>

static int fake_unpin_result;
static int fake_free_result;
static unsigned fake_free_calls;

int pros_dma_unpin(const struct pros_dma_device *device,
                   struct pros_dma_buffer *buffer)
{
    (void)device;
    if (fake_unpin_result == PROS_DMA_OK)
        buffer->pin_count = 0u;
    return fake_unpin_result;
}

int pros_dma_free(struct pros_dma_buffer *buffer)
{
    ++fake_free_calls;
    if (fake_free_result == PROS_DMA_OK)
        memset(buffer, 0, sizeof(*buffer));
    return fake_free_result;
}

int main(void)
{
    struct pros_nvme_controller controller = {0};
    struct pros_dma_buffer buffer;

    if (pros_nvme_controller_selftest() != PROS_NVME_OK) {
        fputs("NVMe doorbell register offset tests failed\\n", stderr);
        return 1;
    }

    buffer = (struct pros_dma_buffer){.physical_address = 0x1000u, .pin_count = 1u};
    fake_unpin_result = PROS_DMA_ESTATE;
    fake_free_result = PROS_DMA_OK;
    fake_free_calls = 0u;
    if (pros_nvme_test_dma_release(&controller, &buffer) != PROS_NVME_EIO ||
        fake_free_calls != 0u || buffer.physical_address != 0x1000u ||
        buffer.pin_count != 1u) {
        fputs("NVMe DMA unpin-failure quarantine test failed\\n", stderr);
        return 1;
    }

    buffer = (struct pros_dma_buffer){.physical_address = 0x2000u, .pin_count = 1u};
    fake_unpin_result = PROS_DMA_OK;
    fake_free_result = PROS_DMA_OK;
    fake_free_calls = 0u;
    if (pros_nvme_test_dma_release(&controller, &buffer) != PROS_NVME_OK ||
        fake_free_calls != 1u || buffer.physical_address != 0u) {
        fputs("NVMe DMA normal-release test failed\\n", stderr);
        return 1;
    }

    buffer = (struct pros_dma_buffer){.physical_address = 0x3000u, .pin_count = 1u};
    fake_unpin_result = PROS_DMA_OK;
    fake_free_result = PROS_DMA_ESTATE;
    fake_free_calls = 0u;
    if (pros_nvme_test_dma_release(&controller, &buffer) != PROS_NVME_EIO ||
        fake_free_calls != 1u || buffer.physical_address != 0x3000u ||
        buffer.pin_count != 0u) {
        fputs("NVMe DMA free-failure retention test failed\\n", stderr);
        return 1;
    }

    puts("NVMe doorbell and DMA ownership regression tests passed");
    return 0;
}

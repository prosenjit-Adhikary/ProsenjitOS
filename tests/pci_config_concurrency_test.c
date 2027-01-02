#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include "pci.h"

struct test_context {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_t calls[8];
    unsigned call_count;
    int first_entered;
    int release_first;
    atomic_int second_started;
};

static int test_read32(void *opaque, uint8_t bus, uint8_t slot,
                       uint8_t function, uint8_t offset, uint32_t *value)
{
    struct test_context *ctx = opaque;
    pthread_mutex_lock(&ctx->mutex);
    if (ctx->call_count < 8u)
        ctx->calls[ctx->call_count] = pthread_self();
    ++ctx->call_count;
    if (ctx->call_count == 1u) {
        ctx->first_entered = 1;
        pthread_cond_broadcast(&ctx->condition);
        while (!ctx->release_first)
            pthread_cond_wait(&ctx->condition, &ctx->mutex);
    }
    pthread_mutex_unlock(&ctx->mutex);

    (void)bus; (void)slot; (void)function;
    switch (offset) {
    case 0x00u: *value = 0x56781234u; break;
    case 0x04u: *value = 0x00000002u; break;
    case 0x0Cu: *value = 0u; break;
    case 0x10u: *value = 0xFEBF0008u; break;
    default: *value = 0u; break;
    }
    return PROS_PCI_OK;
}

static int test_write32(void *opaque, uint8_t bus, uint8_t slot,
                        uint8_t function, uint8_t offset, uint32_t value)
{
    (void)opaque; (void)bus; (void)slot; (void)function;
    (void)offset; (void)value;
    return PROS_PCI_OK;
}

static struct pros_pci_device device = {
    .bus = 0xFEu, .slot = 3u, .function = 1u,
    .vendor_id = 0x1234u, .device_id = 0x5678u,
    .header_type = 0u
};
static struct test_context context;
static int first_rc;
static int second_rc;

static void *bar_reader(void *unused)
{
    struct pros_pci_bar_assignment assignment;
    (void)unused;
    first_rc = pci_read_bar_assignment(&device, 0u, &assignment);
    if (first_rc != PROS_PCI_OK || assignment.base != 0xFEBF0000u)
        first_rc = PROS_PCI_EIO;
    return 0;
}

static void *single_reader(void *unused)
{
    uint32_t value = 0u;
    (void)unused;
    atomic_store_explicit(&context.second_started, 1, memory_order_release);
    second_rc = pci_config_read32(device.bus, device.slot, device.function,
                                  0x04u, &value);
    if (second_rc == PROS_PCI_OK && value != 0x00000002u)
        second_rc = PROS_PCI_EIO;
    return 0;
}

int main(void)
{
    struct pros_pci_config_test_backend backend = {
        .read32 = test_read32, .write32 = test_write32, .context = &context
    };
    pthread_t first, second;
    struct timespec delay = {.tv_sec = 0, .tv_nsec = 30000000L};

    pthread_mutex_init(&context.mutex, 0);
    pthread_cond_init(&context.condition, 0);
    atomic_init(&context.second_started, 0);
    if (pci_host_test_set_config_backend(&backend) != PROS_PCI_OK)
        return 1;
    if (pthread_create(&first, 0, bar_reader, 0) != 0)
        return 2;

    pthread_mutex_lock(&context.mutex);
    while (!context.first_entered)
        pthread_cond_wait(&context.condition, &context.mutex);
    pthread_mutex_unlock(&context.mutex);

    if (pthread_create(&second, 0, single_reader, 0) != 0)
        return 3;
    while (!atomic_load_explicit(&context.second_started, memory_order_acquire)) {
        /* Wait until the second CPU has entered its config-read path. */
    }
    nanosleep(&delay, 0);

    pthread_mutex_lock(&context.mutex);
    context.release_first = 1;
    pthread_cond_broadcast(&context.condition);
    pthread_mutex_unlock(&context.mutex);

    pthread_join(first, 0);
    pthread_join(second, 0);
    if (first_rc != PROS_PCI_OK || second_rc != PROS_PCI_OK ||
        context.call_count != 5u)
        return 4;

    /* Four BAR snapshot reads must remain contiguous ahead of reader B. */
    for (unsigned i = 0; i < 4u; ++i) {
        if (!pthread_equal(context.calls[i], first))
            return 5;
    }
    if (!pthread_equal(context.calls[4], second))
        return 6;

    pci_host_test_set_config_backend(0);
    pthread_cond_destroy(&context.condition);
    pthread_mutex_destroy(&context.mutex);
    puts("PCI config-space BAR transaction serialization passed");
    return 0;
}

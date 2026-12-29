#define _POSIX_C_SOURCE 200809L
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>

#include "driver.h"
#include "device_broker.h"
#include "health.h"

int pros_health_record(uint32_t severity, uint32_t category,
                       uint32_t source, uint32_t code, uint64_t value)
{
    (void)severity; (void)category; (void)source; (void)code; (void)value;
    return PROS_HEALTH_OK;
}

int pros_health_record_network(uint32_t source, uint32_t code, uint64_t value)
{
    (void)source; (void)code; (void)value;
    return PROS_HEALTH_OK;
}

static pthread_mutex_t callback_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t callback_cond = PTHREAD_COND_INITIALIZER;
static int callback_entered;
static int callback_release;
static atomic_uint stress_failures;
static int bus_cookie;

static int blocking_probe(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;

    /* Re-entry must fail closed, not deadlock on a lock held across callbacks. */
    if (pros_driver_unregister(0) != PROS_DRIVER_EBUSY)
        return PROS_DRIVER_EIO;

    pthread_mutex_lock(&callback_mutex);
    callback_entered = 1;
    pthread_cond_broadcast(&callback_cond);
    while (!callback_release)
        pthread_cond_wait(&callback_cond, &callback_mutex);
    pthread_mutex_unlock(&callback_mutex);

    device->driver_data = device->bus_data;
    return PROS_DRIVER_OK;
}

static int normal_remove(struct pros_driver_device *device)
{
    if (!device)
        return PROS_DRIVER_EINVAL;
    device->driver_data = 0;
    return PROS_DRIVER_OK;
}

static const struct pros_driver_id test_ids[] = {
    { PROS_DRIVER_BUS_VIRTUAL, 0xFA11u, 0xBACC, 0x03u, 0u, 0u }
};
static const struct pros_driver_ops test_ops = {
    .probe = blocking_probe,
    .remove = normal_remove,
    .suspend = 0,
    .resume = 0
};
static const struct pros_driver test_driver = {
    .name = "smp-registry-stress",
    .version = "1.0.0",
    .abi_version = PROS_DRIVER_ABI_VERSION,
    .flags = PROS_DRIVER_FLAG_NATIVE,
    .origin = PROS_DRIVER_ORIGIN_NATIVE,
    .ids = test_ids,
    .id_count = 1u,
    .ops = &test_ops,
    .dependency_count = 0u
};

struct bind_arg {
    uint32_t device_id;
    int result;
};

static void *bind_thread(void *opaque)
{
    struct bind_arg *arg = opaque;
    arg->result = pros_driver_bind(arg->device_id);
    return 0;
}

#define PIN_THREADS 8u
#define PIN_ITERATIONS 1000u

struct pin_arg {
    uint32_t device_id;
    uint32_t process_id;
    pthread_mutex_t *mutex;
    pthread_cond_t *condition;
    unsigned *held_count;
    int *release;
};

static void *pin_stress_thread(void *opaque)
{
    struct pin_arg *arg = opaque;
    fprintf(stderr, "worker %u: acquiring initial pin\\n", arg->process_id);
    const struct pros_driver_device *held =
        pros_device_get_ref(arg->device_id);
    if (!held) {
        atomic_fetch_add(&stress_failures, 1u);
        pthread_mutex_lock(arg->mutex);
        ++*arg->held_count;
        pthread_cond_broadcast(arg->condition);
        pthread_mutex_unlock(arg->mutex);
        return 0;
    }

    pthread_mutex_lock(arg->mutex);
    ++*arg->held_count;
    pthread_cond_broadcast(arg->condition);
    while (!*arg->release)
        pthread_cond_wait(arg->condition, arg->mutex);
    pthread_mutex_unlock(arg->mutex);
    fprintf(stderr, "worker %u: initial pin held, starting stress\\n", arg->process_id);

    for (uint32_t i = 0u; i < PIN_ITERATIONS; ++i) {
        const struct pros_driver_device *device =
            pros_device_get_ref(arg->device_id);
        if (!device || pros_device_put(arg->device_id, device) != PROS_DRIVER_OK) {
            atomic_fetch_add(&stress_failures, 1u);
            break;
        }

        const struct pros_driver *driver =
            pros_driver_find_ref(&test_ids[0], PROS_DEVICE_CLASS_DISPLAY);
        if (!driver || pros_driver_put_ref(driver) != PROS_DRIVER_OK) {
            atomic_fetch_add(&stress_failures, 1u);
            break;
        }

        if (i == 0u)
            fprintf(stderr, "worker %u: first registry ref cycle passed\\n", arg->process_id);
        if (pros_device_grant(arg->device_id, arg->process_id,
                              PROS_DEVICE_PERMISSION_READ) != PROS_DRIVER_OK ||
            pros_device_check(arg->device_id, arg->process_id,
                              PROS_DEVICE_PERMISSION_READ) != PROS_DRIVER_OK ||
            pros_device_revoke(arg->device_id, arg->process_id) != PROS_DRIVER_OK) {
            atomic_fetch_add(&stress_failures, 1u);
            break;
        }
    }

    fprintf(stderr, "worker %u: stress complete\\n", arg->process_id);
    if (pros_device_put(arg->device_id, held) != PROS_DRIVER_OK)
        atomic_fetch_add(&stress_failures, 1u);
    return 0;
}

int main(void)
{
    struct pros_driver_device device = {
        .id = 0u,
        .bus = PROS_DRIVER_BUS_VIRTUAL,
        .class_id = PROS_DEVICE_CLASS_DISPLAY,
        .state = PROS_DEVICE_DISCOVERED,
        .hwid = { PROS_DRIVER_BUS_VIRTUAL, 0xFA11u, 0xBACC, 0x03u, 0u, 0u },
        .name = "smp-registry-stress-device",
        .driver = 0,
        .driver_data = 0,
        .bus_data = &bus_cookie
    };
    struct bind_arg bind = {0u, PROS_DRIVER_EIO};
    pthread_t binder;
    pthread_t workers[PIN_THREADS];
    pthread_mutex_t pin_mutex = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t pin_condition = PTHREAD_COND_INITIALIZER;
    struct pin_arg args[PIN_THREADS];
    unsigned held_count = 0u;
    int release_pins = 0;

    fputs("driver registry concurrency: starting existing selftest\\n", stderr);
    if (pros_driver_selftest() != PROS_DRIVER_OK) {
        fputs("existing driver lifecycle self-test failed\n", stderr);
        return 1;
    }
    fputs("driver registry concurrency: existing selftest passed\\n", stderr);
    if (pros_driver_manager_init() != PROS_DRIVER_OK ||
        pros_device_broker_init() != PROS_DRIVER_OK ||
        pros_driver_register(&test_driver) != PROS_DRIVER_OK ||
        pros_device_register(&device) != PROS_DRIVER_OK || device.id == 0u) {
        fputs("driver registry setup failed\n", stderr);
        return 2;
    }
    fprintf(stderr, "driver registry concurrency: setup passed, device=%u\\n", device.id);
    bind.device_id = device.id;
    if (pthread_create(&binder, 0, bind_thread, &bind) != 0) {
        fputs("could not start blocked probe thread\n", stderr);
        return 3;
    }

    fputs("driver registry concurrency: waiting for blocked probe\\n", stderr);
    pthread_mutex_lock(&callback_mutex);
    while (!callback_entered)
        pthread_cond_wait(&callback_cond, &callback_mutex);
    pthread_mutex_unlock(&callback_mutex);
    fputs("driver registry concurrency: probe callback blocked as expected\\n", stderr);

    if (pros_driver_bind(device.id) != PROS_DRIVER_EBUSY ||
        pros_driver_manager_init() != PROS_DRIVER_EBUSY ||
        pros_device_unregister(device.id) != PROS_DRIVER_EBUSY ||
        pros_driver_unregister(&test_driver) != PROS_DRIVER_EBUSY ||
        pros_device_get_ref(device.id) != 0) {
        fputs("in-flight probe reservation was not enforced\n", stderr);
        return 4;
    }

    fputs("driver registry concurrency: reservation assertions passed\\n", stderr);
    pthread_mutex_lock(&callback_mutex);
    callback_release = 1;
    pthread_cond_broadcast(&callback_cond);
    pthread_mutex_unlock(&callback_mutex);
    if (pthread_join(binder, 0) != 0 || bind.result != PROS_DRIVER_OK) {
        fputs("reserved probe did not commit successfully\n", stderr);
        return 5;
    }

    fputs("driver registry concurrency: probe committed\\n", stderr);
    for (uint32_t i = 0u; i < PIN_THREADS; ++i) {
        args[i].device_id = device.id;
        args[i].process_id = 1000u + i;
        args[i].mutex = &pin_mutex;
        args[i].condition = &pin_condition;
        args[i].held_count = &held_count;
        args[i].release = &release_pins;
        if (pthread_create(&workers[i], 0, pin_stress_thread, &args[i]) != 0) {
            fputs("could not start device pin stress worker\n", stderr);
            return 6;
        }
    }

    pthread_mutex_lock(&pin_mutex);
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
        pthread_mutex_unlock(&pin_mutex);
        fputs("could not read clock for bounded worker barrier\\n", stderr);
        return 7;
    }
    deadline.tv_sec += 10;
    int wait_rc = 0;
    while (held_count != PIN_THREADS && wait_rc == 0)
        wait_rc = pthread_cond_timedwait(&pin_condition, &pin_mutex, &deadline);
    unsigned observed_held = held_count;
    pthread_mutex_unlock(&pin_mutex);
    fprintf(stderr, "driver registry concurrency: workers acquired %u/%u pins\\n",
            observed_held, PIN_THREADS);
    if (observed_held != PIN_THREADS || atomic_load(&stress_failures) != 0u) {
        fprintf(stderr,
                "device pin workers did not all acquire references: held=%u expected=%u failures=%u wait_rc=%d\\n",
                observed_held, PIN_THREADS, atomic_load(&stress_failures), wait_rc);
        return 8;
    }

    fputs("driver registry concurrency: initial pin barrier complete\\n", stderr);
    if (pros_driver_unbind(device.id) != PROS_DRIVER_EBUSY ||
        pros_device_unregister(device.id) != PROS_DRIVER_EBUSY) {
        fputs("device teardown ignored outstanding registry pins\n", stderr);
        return 7;
    }

    pthread_mutex_lock(&pin_mutex);
    release_pins = 1;
    pthread_cond_broadcast(&pin_condition);
    pthread_mutex_unlock(&pin_mutex);

    fputs("driver registry concurrency: released pins, joining workers\\n", stderr);
    for (uint32_t i = 0u; i < PIN_THREADS; ++i)
        if (pthread_join(workers[i], 0) != 0)
            return 8;
    fputs("driver registry concurrency: all workers joined\\n", stderr);

    if (atomic_load(&stress_failures) != 0u) {
        fprintf(stderr, "concurrent registry/broker failures: %u\n",
                atomic_load(&stress_failures));
        return 9;
    }

    fputs("driver registry concurrency: worker stress passed\\n", stderr);
    if (pros_driver_unbind(device.id) != PROS_DRIVER_OK ||
        pros_device_unregister(device.id) != PROS_DRIVER_OK) {
        fputs("device teardown failed after all pins were released\n", stderr);
        return 10;
    }

    {
        const struct pros_driver *pinned =
            pros_driver_find_ref(&test_ids[0], PROS_DEVICE_CLASS_DISPLAY);
        if (!pinned || pros_driver_unregister(&test_driver) != PROS_DRIVER_EBUSY ||
            pros_driver_put_ref(pinned) != PROS_DRIVER_OK ||
            pros_driver_put_ref(pinned) != PROS_DRIVER_EINVAL ||
            pros_driver_unregister(&test_driver) != PROS_DRIVER_OK) {
            fputs("driver reference pin/teardown contract failed\n", stderr);
            return 11;
        }
    }

    puts("SMP driver registry and device broker concurrency tests passed");
    return 0;
}

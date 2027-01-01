#define _GNU_SOURCE
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "init_manifest.h"
#include "process.h"
#include "object.h"
#include "heap.h"
#include "security_file.h"

#define RACE_ROUNDS 1000u

struct race_context {
    struct pros_init_authorization authorization;
    struct pros_process process;
    uint8_t source[96];
    _Atomic uint32_t ready;
    _Atomic uint32_t start;
    _Atomic uint32_t successes;
    _Atomic uint32_t failures;
    _Atomic uint32_t releases;
};

struct race_worker {
    struct race_context *context;
    uint32_t cpu;
};

int process_authorization_retain(struct pros_process *process)
{
    return process ? 0 : -1;
}

int object_release(struct pros_object *object)
{
    (void)object;
    return 0;
}

void *kmalloc(uint64_t size)
{
    return malloc((size_t)size);
}

void kfree(void *address)
{
    free(address);
}

uint64_t process_allowed_capabilities(const struct pros_process *process)
{
    return process ? process->capability_policy : 0u;
}

uint64_t process_allowed_syscalls(const struct pros_process *process)
{
    return process ? process->syscall_policy : 0u;
}

uint64_t process_allowed_delegable_capabilities(const struct pros_process *process)
{
    return process ? process->delegable_capability_policy : 0u;
}

uint64_t process_allowed_delegable_syscalls(const struct pros_process *process)
{
    return process ? process->delegable_syscall_policy : 0u;
}

static void *consume_worker(void *opaque)
{
    struct race_worker *worker = (struct race_worker *)opaque;
    struct race_context *context = worker->context;
    const uint8_t *verified_image = 0;
    uint64_t verified_length = 0u;

    (void)worker->cpu;
    atomic_fetch_add_explicit(&context->ready, 1u, memory_order_release);
    while (atomic_load_explicit(&context->start, memory_order_acquire) == 0u)
        sched_yield();

    int consumed = pros_init_authorization_consume(
        &context->authorization, &context->process,
        context->source, sizeof(context->source),
        PROS_INIT_MANIFEST_PURPOSE_INIT_IMAGE,
        &verified_image, &verified_length);
    if (consumed == 1) {
        if (!verified_image || verified_length != sizeof(context->source))
            atomic_fetch_add_explicit(&context->failures, 1u,
                                      memory_order_relaxed);
        else
            atomic_fetch_add_explicit(&context->successes, 1u,
                                      memory_order_relaxed);
        kfree((void *)verified_image);
        (void)object_release(&context->process.object);
    } else if (consumed == 0 && verified_image == 0 && verified_length == 0u) {
        atomic_fetch_add_explicit(&context->failures, 1u, memory_order_relaxed);
    } else {
        atomic_fetch_add_explicit(&context->failures, 1u, memory_order_relaxed);
    }
    return 0;
}

static int choose_two_cpus(uint32_t *cpu0, uint32_t *cpu1)
{
    cpu_set_t available;
    if (sched_getaffinity(0, sizeof(available), &available) != 0)
        return -1;
    uint32_t found = 0u;
    for (uint32_t cpu = 0u; cpu < CPU_SETSIZE; ++cpu) {
        if (!CPU_ISSET((int)cpu, &available))
            continue;
        if (found == 0u)
            *cpu0 = cpu;
        else if (found == 1u) {
            *cpu1 = cpu;
            return 0;
        }
        ++found;
    }
    return -1;
}

int main(void)
{
    uint32_t cpu0 = 0u, cpu1 = 0u;
    if (choose_two_cpus(&cpu0, &cpu1) != 0) {
        fputs("N-18 race test requires two available CPUs\n", stderr);
        return 2;
    }

    for (uint32_t round = 0u; round < RACE_ROUNDS; ++round) {
        struct race_context context;
        memset(&context, 0, sizeof(context));
        context.process.capability_policy = 0x03u;
        context.process.delegable_capability_policy = 0x05u;
        context.process.syscall_policy = 0x09u;
        context.process.delegable_syscall_policy = 0x3Du;
        atomic_init(&context.process.execution_authority_valid, 1u);
        atomic_init(&context.ready, 0u);
        atomic_init(&context.start, 0u);
        atomic_init(&context.successes, 0u);
        atomic_init(&context.failures, 0u);
        atomic_init(&context.releases, 0u);
        for (uint32_t i = 0u; i < sizeof(context.source); ++i)
            context.source[i] = (uint8_t)(i + round);
        uint8_t *snapshot = (uint8_t *)kmalloc(sizeof(context.source));
        if (!snapshot)
            return 3;
        memcpy(snapshot, context.source, sizeof(context.source));

        if (pros_init_manifest_test_issue_snapshot(
                &context.authorization, &context.process,
                context.source, snapshot, sizeof(context.source)) != 0) {
            kfree(snapshot);
            return 4;
        }

        struct race_worker workers[2] = {
            { .context = &context, .cpu = cpu0 },
            { .context = &context, .cpu = cpu1 },
        };
        pthread_attr_t attrs[2];
        pthread_t threads[2];
        cpu_set_t sets[2];
        CPU_ZERO(&sets[0]);
        CPU_ZERO(&sets[1]);
        CPU_SET((int)cpu0, &sets[0]);
        CPU_SET((int)cpu1, &sets[1]);

        if (pthread_attr_init(&attrs[0]) != 0 ||
            pthread_attr_init(&attrs[1]) != 0 ||
            pthread_attr_setaffinity_np(&attrs[0], sizeof(cpu_set_t), &sets[0]) != 0 ||
            pthread_attr_setaffinity_np(&attrs[1], sizeof(cpu_set_t), &sets[1]) != 0)
            return 5;
        int create0 = pthread_create(&threads[0], &attrs[0],
                                     consume_worker, &workers[0]);
        int create1 = create0 == 0
            ? pthread_create(&threads[1], &attrs[1], consume_worker, &workers[1])
            : -1;
        pthread_attr_destroy(&attrs[0]);
        pthread_attr_destroy(&attrs[1]);
        if (create0 != 0)
            return 6;
        if (create1 != 0) {
            atomic_store_explicit(&context.start, 1u, memory_order_release);
            (void)pthread_join(threads[0], 0);
            return 6;
        }

        while (atomic_load_explicit(&context.ready, memory_order_acquire) != 2u)
            sched_yield();
        atomic_store_explicit(&context.start, 1u, memory_order_release);
        if (pthread_join(threads[0], 0) != 0 ||
            pthread_join(threads[1], 0) != 0)
            return 7;

        uint32_t successes = atomic_load_explicit(&context.successes,
                                                  memory_order_acquire);
        uint32_t failures = atomic_load_explicit(&context.failures,
                                                 memory_order_acquire);
        if (successes != 1u || failures != 1u ||
            atomic_load_explicit(&context.authorization.id,
                                 memory_order_acquire) != 0u) {
            fprintf(stderr,
                    "N-18 round %u: successes=%u failures=%u token=%llu\n",
                    round, successes, failures,
                    (unsigned long long)context.authorization.id);
            return 8;
        }
    }

    printf("One-shot authorization consume race passed: %u rounds on CPUs %u and %u\n",
           RACE_ROUNDS, cpu0, cpu1);
    return 0;
}

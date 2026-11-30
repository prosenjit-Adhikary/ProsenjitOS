#include "boot/e820_normalize.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static struct e820_normalize_output out[E820_NORMALIZE_MAX_OUTPUT];
static size_t count;

static void run(const struct e820_normalize_input *in, size_t n,
                const struct e820_normalize_range *reserved, size_t rn)
{
    memset(out, 0xA5, sizeof(out));
    count = 999;
    assert(e820_normalize_map(in, n, reserved, rn, out,
                              E820_NORMALIZE_MAX_OUTPUT, &count) == 0);
}

static void expect(size_t i, uint64_t base, uint64_t length, uint32_t type)
{
    assert(i < count);
    assert(out[i].base == base);
    assert(out[i].length == length);
    assert(out[i].type == type);
}


static uint32_t random_state = 0x6D2B79F5u;

static uint32_t next_random(void)
{
    random_state = random_state * 1664525u + 1013904223u;
    return random_state;
}

/* Deterministic adversarial overlap fuzzing against a byte-granularity oracle.
 * Small integer ranges make every endpoint and overlap directly checkable. */
static void run_randomized_oracle_tests(void)
{
    struct e820_normalize_input input[E820_NORMALIZE_MAX_INPUT];
    struct e820_normalize_output actual[E820_NORMALIZE_MAX_OUTPUT];
    size_t iteration;

    for (iteration = 0; iteration < 3000; ++iteration) {
        const size_t n = 1u + (next_random() % E820_NORMALIZE_MAX_INPUT);
        size_t i, j, produced = 0;
        uint64_t previous_end = 0;

        for (i = 0; i < n; ++i) {
            const uint32_t kind = next_random() % 5u;
            input[i].base = next_random() % 64u;
            input[i].length = 1u + (next_random() % 16u);
            input[i].type = kind == 0u ? 1u :
                            kind == 1u ? 2u :
                            kind == 2u ? 3u :
                            kind == 3u ? 99u : 1u;
            input[i].attributes = (next_random() & 1u) ? 1u : 9u;
        }

        assert(e820_normalize_map(input, n, NULL, 0, actual,
                                  E820_NORMALIZE_MAX_OUTPUT, &produced) == 0);
        assert(produced <= E820_NORMALIZE_MAX_OUTPUT);
        for (i = 0; i < produced; ++i) {
            assert(actual[i].length != 0u);
            assert(actual[i].type == E820_NORMALIZE_USABLE ||
                   actual[i].type == E820_NORMALIZE_RESERVED);
            assert(actual[i].base >= previous_end);
            if (i != 0u) {
                assert(actual[i].base != previous_end ||
                       actual[i].type != actual[i - 1u].type);
            }
            previous_end = actual[i].base + actual[i].length;
            assert(previous_end <= 128u);
        }

        for (uint64_t address = 0; address < 128u; ++address) {
            int covered = 0, expected_type = E820_NORMALIZE_USABLE;
            int actual_type = 0;
            for (j = 0; j < n; ++j) {
                if (input[j].base <= address &&
                    address < input[j].base + input[j].length) {
                    covered = 1;
                    if (input[j].type != 1u ||
                        (input[j].attributes & 8u) != 0u)
                        expected_type = E820_NORMALIZE_RESERVED;
                }
            }
            for (i = 0; i < produced; ++i) {
                if (actual[i].base <= address &&
                    address < actual[i].base + actual[i].length) {
                    assert(actual_type == 0);
                    actual_type = (int)actual[i].type;
                }
            }
            assert(actual_type == (covered ? expected_type : 0));
        }
    }
}

int main(void)
{
    const struct e820_normalize_input unsorted[] = {
        {0x3000, 0x1000, 1, 1}, {0x1000, 0x1000, 1, 1}
    };
    const struct e820_normalize_input usable_overlap[] = {
        {0x1000, 0x2000, 1, 1}, {0x2000, 0x2000, 1, 1}
    };
    const struct e820_normalize_input usable_adjacent[] = {
        {0x1000, 0x1000, 1, 1}, {0x2000, 0x1000, 1, 1}
    };
    const struct e820_normalize_input different_adjacent[] = {
        {0x1000, 0x1000, 1, 1}, {0x2000, 0x1000, 2, 1}
    };
    const struct e820_normalize_input reserved_overlap[] = {
        {0x1000, 0x3000, 1, 1}, {0x2000, 0x1000, 2, 1}
    };
    const struct e820_normalize_input reserved_reserved[] = {
        {0x1000, 0x2000, 2, 1}, {0x1800, 0x2000, 3, 1}
    };
    const struct e820_normalize_input duplicate[] = {
        {0x4000, 0x1000, 1, 1}, {0x4000, 0x1000, 1, 1}
    };
    const struct e820_normalize_input unknown[] = {
        {0x1000, 0x1000, 99, 1}, {0x3000, 0x1000, 1, 1}
    };
    const struct e820_normalize_input error_log[] = {
        {0x1000, 0x1000, 1, 9}
    };
    const struct e820_normalize_input gap[] = {
        {0x1000, 0x1000, 1, 1}, {0x3000, 0x1000, 1, 1}
    };
    const struct e820_normalize_range handoff[] = {{0x1800, 0x1000}};
    const struct e820_normalize_input full[] = {{0x1000, 0x4000, 1, 1}};
    const struct e820_normalize_input zero[] = {{0x1000, 0, 1, 1}};
    const struct e820_normalize_input overflow[] = {
        {UINT64_MAX - 7, 8, 1, 1}
    };
    const struct e820_normalize_input bad_attributes[] = {
        {0x1000, 0x1000, 2, 0}
    };
    const struct e820_normalize_input top_of_address_space[] = {
        {UINT64_MAX - 1u, 1u, 1u, 1u}
    };
    const struct e820_normalize_input reserved_only[] = {
        {0x1000, 0x2000, 2, 1}
    };
    const struct e820_normalize_range zero_forced[] = {{0x1800, 0}};
    const struct e820_normalize_range overflow_forced[] = {
        {UINT64_MAX - 3u, 4u}
    };
    const struct e820_normalize_range forced_inside_reserved[] = {
        {0x1800, 0x800}
    };
    const struct e820_normalize_range crosses_gap[] = {{0x1800, 0x1800}};
    struct e820_normalize_input max_input[E820_NORMALIZE_MAX_INPUT];
    struct e820_normalize_input fragmented[E820_NORMALIZE_MAX_INPUT];
    struct e820_normalize_range many_forced[2];
    struct e820_normalize_output tiny[E820_NORMALIZE_MAX_OUTPUT - 1];
    unsigned char tiny_before[sizeof(tiny)];
    size_t i;

    run(unsorted, 2, NULL, 0);
    assert(count == 2);
    expect(0, 0x1000, 0x1000, 1);
    expect(1, 0x3000, 0x1000, 1);

    run(usable_overlap, 2, NULL, 0);
    assert(count == 1);
    expect(0, 0x1000, 0x3000, 1);

    run(usable_adjacent, 2, NULL, 0);
    assert(count == 1);
    expect(0, 0x1000, 0x2000, 1);

    run(different_adjacent, 2, NULL, 0);
    assert(count == 2);
    expect(0, 0x1000, 0x1000, 1);
    expect(1, 0x2000, 0x1000, 2);

    run(reserved_overlap, 2, NULL, 0);
    assert(count == 3);
    expect(0, 0x1000, 0x1000, 1);
    expect(1, 0x2000, 0x1000, 2);
    expect(2, 0x3000, 0x1000, 1);

    run(reserved_reserved, 2, NULL, 0);
    assert(count == 1);
    expect(0, 0x1000, 0x2800, 2);

    run(duplicate, 2, NULL, 0);
    assert(count == 1);
    expect(0, 0x4000, 0x1000, 1);

    run(unknown, 2, NULL, 0);
    assert(count == 2);
    expect(0, 0x1000, 0x1000, 2);
    expect(1, 0x3000, 0x1000, 1);

    run(error_log, 1, NULL, 0);
    assert(count == 1);
    expect(0, 0x1000, 0x1000, 2);

    run(gap, 2, NULL, 0);
    assert(count == 2);
    expect(0, 0x1000, 0x1000, 1);
    expect(1, 0x3000, 0x1000, 1);

    run(full, 1, handoff, 1);
    assert(count == 3);
    expect(0, 0x1000, 0x800, 1);
    expect(1, 0x1800, 0x1000, 2);
    expect(2, 0x2800, 0x2800, 1);

    count = 77;
    assert(e820_normalize_map(zero, 1, NULL, 0, out,
                             E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);
    assert(e820_normalize_map(overflow, 1, NULL, 0, out,
                             E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);
    assert(e820_normalize_map(bad_attributes, 1, NULL, 0, out,
                             E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);
    run(top_of_address_space, 1, NULL, 0);
    assert(count == 1);
    expect(0, UINT64_MAX - 1u, 1u, E820_NORMALIZE_USABLE);
    assert(e820_normalize_map(full, 1, zero_forced, 1, out,
                             E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);
    assert(e820_normalize_map(top_of_address_space, 1, overflow_forced, 1, out,
                             E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);
    run(reserved_only, 1, forced_inside_reserved, 1);
    assert(count == 1);
    expect(0, 0x1000, 0x2000, E820_NORMALIZE_RESERVED);
    /* A forced reservation crossing an uncovered gap fails after the
     * sweep has already staged earlier intervals. The caller's output must
     * remain byte-for-byte unchanged on this late failure as well. */
    memset(out, 0x3C, sizeof(out));
    {
        unsigned char out_before[sizeof(out)];
        memcpy(out_before, out, sizeof(out));
        assert(e820_normalize_map(gap, 2, crosses_gap, 1, out,
                                  E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
        assert(count == 0);
        assert(memcmp(out, out_before, sizeof(out)) == 0);
    }
    memset(tiny, 0x5A, sizeof(tiny));
    memcpy(tiny_before, tiny, sizeof(tiny));
    assert(e820_normalize_map(full, 1, handoff, 1, tiny, 1, &count) == -2);
    assert(count == 0);
    assert(memcmp(tiny, tiny_before, sizeof(tiny)) == 0);

    /* 31 disjoint reserved firmware ranges plus one forced handoff split
     * produce the exact 65-entry upper bound: 32 reserved + 33 usable. */
    fragmented[0] = (struct e820_normalize_input){0, 100, 1, 1};
    for (i = 1; i < E820_NORMALIZE_MAX_INPUT; ++i)
        fragmented[i] = (struct e820_normalize_input){
            (uint64_t)(2 + (i - 1) * 3), 1, 2, 1
        };
    many_forced[0] = (struct e820_normalize_range){95, 1};
    run(fragmented, E820_NORMALIZE_MAX_INPUT, many_forced, 1);
    assert(count == E820_NORMALIZE_MAX_OUTPUT);
    expect(0, 0, 2, 1);
    expect(1, 2, 1, 2);
    expect(2, 3, 2, 1);
    expect(63, 95, 1, 2);
    expect(64, 96, 4, 1);
    memset(tiny, 0xA6, sizeof(tiny));
    memcpy(tiny_before, tiny, sizeof(tiny));
    assert(e820_normalize_map(fragmented, E820_NORMALIZE_MAX_INPUT,
                              many_forced, 1, tiny,
                              E820_NORMALIZE_MAX_OUTPUT - 1, &count) == -2);
    assert(count == 0);
    assert(memcmp(tiny, tiny_before, sizeof(tiny)) == 0);
    many_forced[1] = (struct e820_normalize_range){98, 1};
    assert(e820_normalize_map(fragmented, E820_NORMALIZE_MAX_INPUT,
                              many_forced, 2, out,
                              E820_NORMALIZE_MAX_OUTPUT, &count) == -1);
    assert(count == 0);

    for (i = 0; i < E820_NORMALIZE_MAX_INPUT; ++i)
        max_input[i] = (struct e820_normalize_input){
            (uint64_t)(i * 0x2000u), 0x1000, 1, 1
        };
    run(max_input, E820_NORMALIZE_MAX_INPUT, NULL, 0);
    assert(count == E820_NORMALIZE_MAX_INPUT);

    assert(e820_normalize_map(max_input, E820_NORMALIZE_MAX_INPUT + 1,
                              NULL, 0, out, E820_NORMALIZE_MAX_OUTPUT,
                              &count) == -1);
    assert(count == 0);

    run_randomized_oracle_tests();

    puts("E820 reserved-wins normalization tests passed");
    return 0;
}

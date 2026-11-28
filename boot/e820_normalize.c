#include "boot/e820_normalize.h"

#include <string.h>

#define E820_BOUNDARY_CAPACITY (2u * E820_NORMALIZE_MAX_INPUT + 2u * E820_NORMALIZE_MAX_FORCED_RESERVED)

static int add_boundary(uint64_t *boundaries, size_t *count, size_t capacity,
                        uint64_t value)
{
    size_t i;
    for (i = 0; i < *count; ++i) {
        if (boundaries[i] == value)
            return 0;
    }
    if (*count >= capacity)
        return -1;
    boundaries[(*count)++] = value;
    return 0;
}

static int valid_attributes(uint32_t attributes)
{
    return (attributes & 1u) != 0u &&
           (attributes & 6u) == 0u &&
           (attributes & 0xfffffff0u) == 0u;
}

static uint32_t classify_input(const struct e820_normalize_input *entry)
{
    if (entry->type != E820_NORMALIZE_USABLE ||
        (entry->attributes & 8u) != 0u)
        return E820_NORMALIZE_RESERVED;
    return E820_NORMALIZE_USABLE;
}

int e820_normalize_map(const struct e820_normalize_input *input,
                       size_t input_count,
                       const struct e820_normalize_range *forced_reserved,
                       size_t forced_reserved_count,
                       struct e820_normalize_output *output,
                       size_t output_capacity,
                       size_t *output_count)
{
    uint64_t boundaries[E820_BOUNDARY_CAPACITY];
    uint64_t ends[E820_NORMALIZE_MAX_INPUT];
    uint64_t forced_ends[E820_NORMALIZE_MAX_FORCED_RESERVED];
    struct e820_normalize_output staged[E820_NORMALIZE_MAX_OUTPUT];
    size_t boundary_count = 0, i, j, produced = 0;
    uint64_t cursor, next;

    if (output_count == NULL)
        return -1;
    *output_count = 0;
    if (input == NULL || output == NULL || input_count == 0 ||
        input_count > E820_NORMALIZE_MAX_INPUT ||
        (forced_reserved_count != 0 && forced_reserved == NULL) ||
        forced_reserved_count > E820_NORMALIZE_MAX_FORCED_RESERVED)
        return -1;

    for (i = 0; i < input_count; ++i) {
        if (input[i].length == 0 ||
            UINT64_MAX - input[i].base < input[i].length ||
            !valid_attributes(input[i].attributes))
            return -1;
        ends[i] = input[i].base + input[i].length;
        if (add_boundary(boundaries, &boundary_count, E820_BOUNDARY_CAPACITY,
                         input[i].base) != 0 ||
            add_boundary(boundaries, &boundary_count, E820_BOUNDARY_CAPACITY,
                         ends[i]) != 0)
            return -1;
    }
    for (i = 0; i < forced_reserved_count; ++i) {
        if (forced_reserved[i].length == 0 ||
            UINT64_MAX - forced_reserved[i].base < forced_reserved[i].length)
            return -1;
        forced_ends[i] = forced_reserved[i].base + forced_reserved[i].length;
        if (add_boundary(boundaries, &boundary_count, E820_BOUNDARY_CAPACITY,
                         forced_reserved[i].base) != 0 ||
            add_boundary(boundaries, &boundary_count, E820_BOUNDARY_CAPACITY,
                         forced_ends[i]) != 0)
            return -1;
    }

    /* Bounded selection sort: no dynamic allocation and no unbounded work. */
    for (i = 0; i < boundary_count; ++i) {
        size_t smallest = i;
        for (j = i + 1; j < boundary_count; ++j)
            if (boundaries[j] < boundaries[smallest])
                smallest = j;
        if (smallest != i) {
            uint64_t tmp = boundaries[i];
            boundaries[i] = boundaries[smallest];
            boundaries[smallest] = tmp;
        }
    }

    cursor = boundaries[0];
    for (i = 1; i < boundary_count; ++i) {
        int covered = 0, all_usable = 1, forced = 0;
        uint32_t type;
        next = boundaries[i];
        if (next == cursor)
            continue;

        for (j = 0; j < input_count; ++j) {
            if (input[j].base < next && ends[j] > cursor) {
                covered = 1;
                if (classify_input(&input[j]) != E820_NORMALIZE_USABLE)
                    all_usable = 0;
            }
        }
        for (j = 0; j < forced_reserved_count; ++j) {
            if (forced_reserved[j].base < next && forced_ends[j] > cursor) {
                forced = 1;
                break;
            }
        }
        /* A forced reservation must itself be covered by firmware memory
         * descriptors; silently omitting a handoff gap would publish a lie. */
        if (forced && !covered)
            return -1;
        if (!covered) {
            cursor = next;
            continue;
        }
        type = (!forced && all_usable) ? E820_NORMALIZE_USABLE
                                       : E820_NORMALIZE_RESERVED;

        if (produced != 0 &&
            staged[produced - 1].type == type &&
            staged[produced - 1].base + staged[produced - 1].length == cursor) {
            staged[produced - 1].length += next - cursor;
        } else {
            if (produced >= output_capacity ||
                produced >= E820_NORMALIZE_MAX_OUTPUT)
                return -2;
            staged[produced].base = cursor;
            staged[produced].length = next - cursor;
            staged[produced].type = type;
            staged[produced].reserved = 0;
            ++produced;
        }
        cursor = next;
    }

    if (produced != 0)
        memcpy(output, staged, produced * sizeof(staged[0]));
    *output_count = produced;
    return 0;
}

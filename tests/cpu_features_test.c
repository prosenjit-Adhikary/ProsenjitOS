#include "cpu_features.h"

#include <stdio.h>
#include <string.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "cpu_features_test:%d: %s\\n", __LINE__, #expr); \
        return 1; \
    } \
} while (0)

int main(void)
{
    struct pros_cpu_features features;
    const struct pros_cpu_features zero = {0u, 0u, 0u};

    memset(&features, 0xA5, sizeof(features));
    CHECK(pros_cpu_features_decode_leaf1_edx(
              (1u << 5) | (1u << 6) | (1u << 9), &features) == 0);
    CHECK(features.has_msr == 1u);
    CHECK(features.has_pae == 1u);
    CHECK(features.has_apic == 1u);

    CHECK(pros_cpu_features_decode_leaf1_edx(0u, &features) == 0);
    CHECK(features.has_msr == 0u);
    CHECK(features.has_pae == 0u);
    CHECK(features.has_apic == 0u);

    CHECK(pros_cpu_features_decode_leaf1_edx(1u << 9, &features) == 0);
    CHECK(features.has_msr == 0u);
    CHECK(features.has_pae == 0u);
    CHECK(features.has_apic == 1u);

    CHECK(pros_cpu_features_decode_leaf1_edx(1u << 5, &features) == 0);
    CHECK(features.has_msr == 1u);
    CHECK(features.has_pae == 0u);
    CHECK(features.has_apic == 0u);

    features = zero;
    CHECK(pros_cpu_features_decode_leaf1_edx(0xFFFFFFFFu, &features) == 0);
    CHECK(features.has_msr == 1u && features.has_pae == 1u &&
          features.has_apic == 1u);
    CHECK(pros_cpu_features_decode_leaf1_edx(0u, 0) == -1);

    puts("CPU feature decode tests passed.");
    return 0;
}

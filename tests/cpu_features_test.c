#include "cpu_features.h"
#include <stdio.h>
#include <string.h>
#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "cpu_features_test:%d: %s\n", __LINE__, #expr); return 1; } } while (0)
#define MSR (1u << 5)
#define PAE (1u << 6)
#define APIC (1u << 9)
#define X2APIC (1u << 21)
#define NX (1u << 20)
#define LM (1u << 29)
int main(void)
{
    struct pros_cpu_features f;
    const uint32_t required = MSR | PAE | APIC, ext_required = NX | LM;
    memset(&f, 0xA5, sizeof(f));
    CHECK(pros_cpu_features_decode(1u, X2APIC, required, 0x80000001u, ext_required, &f) == 0);
    CHECK(f.has_msr && f.has_pae && f.has_apic && f.has_long_mode && f.has_nx && f.has_x2apic);
    CHECK(pros_cpu_features_required_missing(&f) == 0u);
    /* x2APIC support is optional for the current xAPIC backend. */
    CHECK(pros_cpu_features_decode(1u, 0u, required, 0x80000001u, ext_required, &f) == 0);
    CHECK(!f.has_x2apic && pros_cpu_features_required_missing(&f) == 0u);
    /* Missing standard or extended leaves cannot manufacture capabilities. */
    CHECK(pros_cpu_features_decode(0u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x80000001u, ext_required, &f) == 0);
    CHECK(!f.has_msr && !f.has_pae && !f.has_apic);
    CHECK(pros_cpu_features_required_missing(&f) == (PROS_CPU_REQUIRED_MSR | PROS_CPU_REQUIRED_PAE | PROS_CPU_REQUIRED_APIC));
    CHECK(pros_cpu_features_decode(1u, 0u, required, 0x80000000u, 0xFFFFFFFFu, &f) == 0);
    CHECK(!f.has_long_mode && !f.has_nx);
    CHECK(pros_cpu_features_required_missing(&f) == (PROS_CPU_REQUIRED_LONG_MODE | PROS_CPU_REQUIRED_NX));
    CHECK(pros_cpu_features_decode(1u, 0u, PAE | APIC, 0x80000001u, ext_required, &f) == 0);
    CHECK(pros_cpu_features_required_missing(&f) == PROS_CPU_REQUIRED_MSR);
    CHECK(pros_cpu_features_decode(1u, 0u, MSR | APIC, 0x80000001u, ext_required, &f) == 0);
    CHECK(pros_cpu_features_required_missing(&f) == PROS_CPU_REQUIRED_PAE);
    CHECK(pros_cpu_features_decode(1u, 0u, MSR | PAE, 0x80000001u, ext_required, &f) == 0);
    CHECK(pros_cpu_features_required_missing(&f) == PROS_CPU_REQUIRED_APIC);
    CHECK(pros_cpu_features_decode(1u, 0u, required, 0x80000001u, LM, &f) == 0);
    CHECK(pros_cpu_features_required_missing(&f) == PROS_CPU_REQUIRED_NX);
    CHECK(pros_cpu_features_decode(1u, 0u, required, 0x80000001u, NX, &f) == 0);
    CHECK(pros_cpu_features_required_missing(&f) == PROS_CPU_REQUIRED_LONG_MODE);
    CHECK(pros_cpu_features_decode(1u, 0u, required, 0x80000001u, ext_required, 0) == -1);
    CHECK(pros_cpu_features_required_missing(0) == PROS_CPU_REQUIRED_FEATURES);
    {
        struct pros_cpu_hybrid_info h;
        CHECK(pros_cpu_hybrid_info_decode(0x1Au, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            1u << 15, (PROS_CPU_CORE_TYPE_INTEL_CORE << 24) | 0x00123456u, &h) == 0);
        CHECK(h.is_hybrid == 1u && h.core_type_valid == 1u);
        CHECK(h.core_type == PROS_CPU_CORE_TYPE_INTEL_CORE &&
              h.native_model_id == 0x00123456u);
        CHECK(pros_cpu_hybrid_info_decode(0x1Au, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            1u << 15, (PROS_CPU_CORE_TYPE_INTEL_ATOM << 24) | 0x0000ABCDu, &h) == 0);
        CHECK(h.is_hybrid == 1u && h.core_type == PROS_CPU_CORE_TYPE_INTEL_ATOM &&
              h.native_model_id == 0x0000ABCDu);
        CHECK(pros_cpu_hybrid_info_decode(6u, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            0xFFFFFFFFu, 0xFFFFFFFFu, &h) == 0);
        CHECK(h.is_hybrid == 0u && h.core_type_valid == 0u);
        CHECK(pros_cpu_hybrid_info_decode(7u, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            1u << 15, 0xFFFFFFFFu, &h) == 0);
        CHECK(h.is_hybrid == 1u && h.core_type_valid == 0u);
        CHECK(pros_cpu_hybrid_info_decode(0x1Au, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            0u, (PROS_CPU_CORE_TYPE_INTEL_CORE << 24) | 0x55u, &h) == 0);
        CHECK(h.is_hybrid == 0u && h.core_type_valid == 1u);
        CHECK(pros_cpu_hybrid_info_decode(0x1Au, 0x756e6547u, 0x49656e69u, 0x6c65746eu,
            0u, 0u, 0) == -1);
        /* AMD vendor must not be classified from Intel-specific CPUID leaves. */
        CHECK(pros_cpu_hybrid_info_decode(0x1Au, 0x68747541u, 0x69746e65u,
            0x444D4163u, 1u << 15,
            (PROS_CPU_CORE_TYPE_INTEL_CORE << 24) | 0x1234u, &h) == 0);
        CHECK(h.is_hybrid == 0u && h.core_type_valid == 0u &&
              h.core_type == 0u && h.native_model_id == 0u);
    }
    puts("CPU feature and hybrid topology tests passed.");
    return 0;
}

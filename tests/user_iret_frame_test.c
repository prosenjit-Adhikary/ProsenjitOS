#include <stdint.h>
#include <stdio.h>
#include "user_iret_frame.h"

#define USER_CS 0x1Bu
#define USER_SS 0x23u
#define USER_RFLAGS 0x202u
#define USER_TOP 0x00007FFFFFFFFFFFULL
#define USER_LIMIT 0x0000800000000000ULL

static int expect(int condition, const char *name) {
    if (!condition) {
        fprintf(stderr, "FAIL: %s\n", name);
        return 1;
    }
    return 0;
}

int main(void) {
    int failures = 0;
    failures += expect(pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS, 0x700000u, USER_SS),
        "ordinary user frame");
    failures += expect(pros_user_iret_frame_valid(
        USER_TOP, USER_CS, USER_RFLAGS, USER_TOP, USER_SS),
        "highest lower-half canonical addresses");

    failures += expect(!pros_user_iret_frame_valid(
        0u, USER_CS, USER_RFLAGS, 0x700000u, USER_SS),
        "null user RIP rejected");
    failures += expect(!pros_user_iret_frame_valid(
        USER_LIMIT, USER_CS, USER_RFLAGS, 0x700000u, USER_SS),
        "first noncanonical user RIP rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0xFFFF800000000000ULL, USER_CS, USER_RFLAGS, 0x700000u, USER_SS),
        "kernel-half RIP rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS, 0u, USER_SS),
        "null user RSP rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS, USER_LIMIT, USER_SS),
        "first noncanonical user RSP rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, 0x08u, USER_RFLAGS, 0x700000u, USER_SS),
        "kernel CS rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS, 0x700000u, 0x10u),
        "kernel SS rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, 0x200u, 0x700000u, USER_SS),
        "RFLAGS reserved bit 1 requirement");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS | (1ULL << 12),
        0x700000u, USER_SS),
        "IOPL rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS | (1ULL << 14),
        0x700000u, USER_SS),
        "NT rejected");
    failures += expect(!pros_user_iret_frame_valid(
        0x1000u, USER_CS, USER_RFLAGS | (1ULL << 17),
        0x700000u, USER_SS),
        "VM rejected");

    if (failures != 0) return 1;
    puts("user IRET frame validation tests passed");
    return 0;
}

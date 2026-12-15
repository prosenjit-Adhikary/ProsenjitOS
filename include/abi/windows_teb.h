#ifndef PROSENJIT_ABI_WINDOWS_TEB_H
#define PROSENJIT_ABI_WINDOWS_TEB_H

/*
 * ProsenjitOS Windows x64 TEB compatibility prefix.
 *
 * This is an intentionally small, version-independent prefix for the
 * documented NT_TIB/CLIENT_ID fields and the stable LastErrorValue offset.
 * It is NOT a declaration of the complete, version-specific Windows TEB.
 * The native user-mode runtime owns allocation and GS-base installation.
 */
#include <stddef.h>
#include <stdint.h>

#define PROS_WIN_TEB_TLS_SLOT_COUNT 64u
#define PROS_WIN_TEB_PAGE_SIZE 4096u
#define PROS_WIN_TEB_PAGE_COUNT 2u
#define PROS_WIN_TEB_MAPPING_SIZE (PROS_WIN_TEB_PAGE_SIZE * PROS_WIN_TEB_PAGE_COUNT)
#define PROS_WIN_TEB_USER_LIMIT 0x0000800000000000ULL

struct pros_win64_nt_tib {
    uint64_t exception_list;
    uint64_t stack_base;
    uint64_t stack_limit;
    uint64_t subsystem_tib;
    uint64_t fiber_data;
    uint64_t arbitrary_user_pointer;
    uint64_t self;
};

struct pros_win64_client_id {
    uint64_t process_id;
    uint64_t thread_id;
};

/*
 * Fields through last_error_value preserve the Windows x64 TEB prefix:
 * NT_TIB at 0x00, ClientId at 0x40, TLS pointer at 0x58,
 * PEB pointer at 0x60 and LastErrorValue at 0x68.
 *
 * The reserved gap preserves the documented x64 TlsSlots offset (0x1480).
 * This remains a bounded compatibility layout, not the complete TEB.
 */
struct pros_win64_teb {
    struct pros_win64_nt_tib tib;                 /* 0x00 */
    uint64_t environment_pointer;                /* 0x38 */
    struct pros_win64_client_id client_id;        /* 0x40 */
    uint64_t active_rpc_handle;                   /* 0x50 */
    uint64_t thread_local_storage_pointer;        /* 0x58 */
    uint64_t process_environment_block;           /* 0x60 */
    uint32_t last_error_value;                    /* 0x68 */
    uint32_t reserved_after_last_error;           /* 0x6C */
    uint8_t reserved_to_tls_slots[0x1480u - 0x70u];
    uint64_t tls_slots[PROS_WIN_TEB_TLS_SLOT_COUNT]; /* 0x1480 */
};

_Static_assert(sizeof(struct pros_win64_nt_tib) == 0x38,
               "Windows x64 NT_TIB prefix size changed");
_Static_assert(offsetof(struct pros_win64_nt_tib, self) == 0x30,
               "Windows x64 NT_TIB.Self offset changed");
_Static_assert(offsetof(struct pros_win64_teb, client_id) == 0x40,
               "Windows x64 TEB.ClientId offset changed");
_Static_assert(offsetof(struct pros_win64_teb, thread_local_storage_pointer) == 0x58,
               "Windows x64 TEB TLS pointer offset changed");
_Static_assert(offsetof(struct pros_win64_teb, process_environment_block) == 0x60,
               "Windows x64 TEB PEB pointer offset changed");
_Static_assert(offsetof(struct pros_win64_teb, last_error_value) == 0x68,
               "Windows x64 TEB LastErrorValue offset changed");
_Static_assert(offsetof(struct pros_win64_teb, tls_slots) == 0x1480,
               "Windows x64 TEB.TlsSlots offset changed");
_Static_assert(sizeof(struct pros_win64_teb) <= PROS_WIN_TEB_MAPPING_SIZE,
               "Windows x64 TEB compatibility layout must fit its mapped pages");

int pros_win_teb_validate(uint64_t teb_user_address,
                          uint64_t stack_base,
                          uint64_t stack_limit,
                          uint64_t process_id,
                          uint64_t thread_id);
int pros_win_teb_initialize(struct pros_win64_teb *teb,
                            uint64_t teb_user_address,
                            uint64_t stack_base,
                            uint64_t stack_limit,
                            uint64_t process_id,
                            uint64_t thread_id);
int pros_win_teb_set_peb(struct pros_win64_teb *teb, uint64_t peb_user_address);
int pros_win_teb_set_last_error(struct pros_win64_teb *teb, uint32_t value);
int pros_win_teb_get_last_error(const struct pros_win64_teb *teb,
                                uint32_t *value_out);
int pros_win_teb_set_tls_slot(struct pros_win64_teb *teb,
                              uint32_t index, uint64_t value);
int pros_win_teb_get_tls_slot(const struct pros_win64_teb *teb,
                              uint32_t index, uint64_t *value_out);

#endif

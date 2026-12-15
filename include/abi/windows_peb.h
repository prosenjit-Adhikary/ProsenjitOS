#ifndef PROSENJIT_ABI_WINDOWS_PEB_H
#define PROSENJIT_ABI_WINDOWS_PEB_H

#include <stddef.h>
#include <stdint.h>
#include "windows_process_parameters.h"

/*
 * Bounded Windows x64 PEB compatibility prefix.
 * This is not a complete/version-specific Windows PEB declaration.
 */
#define PROS_WIN_PEB_PAGE_SIZE 4096u
#define PROS_WIN_PEB_USER_LIMIT 0x0000800000000000ULL

struct pros_win_list_entry {
    uint64_t flink;
    uint64_t blink;
};

/* Bounded x64 PEB_LDR_DATA prefix through ShutdownThreadId. */
struct pros_win64_peb_ldr_data {
    uint32_t length;                         /* 0x00 */
    uint8_t initialized;                     /* 0x04 */
    uint8_t reserved_05[3];
    uint64_t ss_handle;                      /* 0x08 */
    struct pros_win_list_entry in_load_order_module_list; /* 0x10 */
    struct pros_win_list_entry in_memory_order_module_list; /* 0x20 */
    struct pros_win_list_entry in_initialization_order_module_list; /* 0x30 */
    uint64_t entry_in_progress;              /* 0x40 */
    uint8_t shutdown_in_progress;            /* 0x48 */
    uint8_t reserved_49[7];
    uint64_t shutdown_thread_id;             /* 0x50 */
};

/* Bounded x64 LDR_DATA_TABLE_ENTRY prefix for a single executable image. */
struct pros_win64_ldr_data_table_entry {
    struct pros_win_list_entry in_load_order_links; /* 0x00 */
    struct pros_win_list_entry in_memory_order_links; /* 0x10 */
    struct pros_win_list_entry in_initialization_order_links; /* 0x20 */
    uint64_t dll_base;                       /* 0x30 */
    uint64_t entry_point;                    /* 0x38 */
    uint32_t size_of_image;                  /* 0x40 */
    uint32_t reserved_44;
    struct pros_win_unicode_string full_dll_name; /* 0x48 */
    struct pros_win_unicode_string base_dll_name; /* 0x58 */
    uint32_t flags;                          /* 0x68 */
    uint16_t load_count;                     /* 0x6C */
    uint16_t tls_index;                      /* 0x6E */
};

#define PROS_WIN_PEB_LDR_DATA_SIZE 0x58u
#define PROS_WIN_LDR_DATA_TABLE_ENTRY_PREFIX_SIZE 0x70u
#define PROS_WIN_PEB_LDR_USER_VA 0x0000008000003000ULL

struct pros_win_ldr_data_input {
    uint64_t image_base;
    uint64_t entry_point;
    uint64_t image_size;
    const uint16_t *full_image_path;
    uint16_t full_image_path_bytes;
};

/* Build a normalized loader database in a single user page. */
/* Build a normalized loader database for one or more staged modules. */
int pros_win_ldr_data_build_many(void *mapping, uint64_t user_base,
                                 const struct pros_win_ldr_data_input *inputs,
                                 uint32_t module_count);
int pros_win_ldr_data_build(void *mapping, uint64_t user_base,
                            const struct pros_win_ldr_data_input *input);

struct pros_win64_peb {
    uint8_t inherited_address_space;              /* 0x00 */
    uint8_t read_image_file_exec_options;         /* 0x01 */
    uint8_t being_debugged;                       /* 0x02 */
    uint8_t bit_field;                            /* 0x03 */
    uint32_t reserved_04;                         /* 0x04 */
    uint64_t mutant;                              /* 0x08 */
    uint64_t image_base_address;                  /* 0x10 */
    uint64_t ldr;                                 /* 0x18 */
    uint64_t process_parameters;                  /* 0x20 */
    uint64_t subsystem_data;                      /* 0x28 */
    uint64_t process_heap;                        /* 0x30 */
    uint64_t fast_peb_lock;                       /* 0x38 */
    uint64_t atl_thunk_slist_ptr;                 /* 0x40 */
    uint64_t ifeo_key;                            /* 0x48 */
    uint32_t cross_process_flags;                 /* 0x50 */
    uint32_t reserved_54;                         /* 0x54 */
    uint64_t kernel_callback_table;               /* 0x58 */
    uint32_t system_reserved;                     /* 0x60 */
    uint32_t atl_thunk_slist_ptr32;               /* 0x64 */
    uint64_t api_set_map;                         /* 0x68 */
    uint32_t tls_expansion_counter;               /* 0x70 */
    uint32_t reserved_74;                         /* 0x74 */
    uint64_t tls_bitmap;                          /* 0x78 */
    uint32_t tls_bitmap_bits[2];                  /* 0x80 */
    uint64_t read_only_shared_memory_base;        /* 0x88 */
    uint64_t hotpatch_information;                /* 0x90 */
    uint64_t read_only_static_server_data;        /* 0x98 */
    uint64_t ansi_code_page_data;                 /* 0xA0 */
    uint64_t oem_code_page_data;                  /* 0xA8 */
    uint64_t unicode_case_table_data;             /* 0xB0 */
    uint32_t number_of_processors;                /* 0xB8 */
    uint32_t nt_global_flag;                      /* 0xBC */
    int64_t critical_section_timeout;             /* 0xC0 */
};

_Static_assert(sizeof(struct pros_win_list_entry) == 0x10,
               "Windows x64 LIST_ENTRY size changed");
_Static_assert(offsetof(struct pros_win64_peb_ldr_data,
                        in_load_order_module_list) == 0x10,
               "Windows x64 PEB_LDR_DATA.InLoadOrderModuleList offset changed");
_Static_assert(offsetof(struct pros_win64_peb_ldr_data,
                        in_memory_order_module_list) == 0x20,
               "Windows x64 PEB_LDR_DATA.InMemoryOrderModuleList offset changed");
_Static_assert(offsetof(struct pros_win64_peb_ldr_data,
                        in_initialization_order_module_list) == 0x30,
               "Windows x64 PEB_LDR_DATA.InInitializationOrderModuleList offset changed");
_Static_assert(sizeof(struct pros_win64_peb_ldr_data) == PROS_WIN_PEB_LDR_DATA_SIZE,
               "Windows x64 PEB_LDR_DATA prefix size changed");
_Static_assert(offsetof(struct pros_win64_ldr_data_table_entry, dll_base) == 0x30,
               "Windows x64 LDR_DATA_TABLE_ENTRY.DllBase offset changed");
_Static_assert(offsetof(struct pros_win64_ldr_data_table_entry, full_dll_name) == 0x48,
               "Windows x64 LDR_DATA_TABLE_ENTRY.FullDllName offset changed");
_Static_assert(offsetof(struct pros_win64_ldr_data_table_entry, base_dll_name) == 0x58,
               "Windows x64 LDR_DATA_TABLE_ENTRY.BaseDllName offset changed");
_Static_assert(sizeof(struct pros_win64_ldr_data_table_entry) ==
                   PROS_WIN_LDR_DATA_TABLE_ENTRY_PREFIX_SIZE,
               "Windows x64 LDR_DATA_TABLE_ENTRY prefix size changed");

_Static_assert(offsetof(struct pros_win64_peb, image_base_address) == 0x10,
               "Windows x64 PEB.ImageBaseAddress offset changed");
_Static_assert(offsetof(struct pros_win64_peb, ldr) == 0x18,
               "Windows x64 PEB.Ldr offset changed");
_Static_assert(offsetof(struct pros_win64_peb, process_parameters) == 0x20,
               "Windows x64 PEB.ProcessParameters offset changed");
_Static_assert(offsetof(struct pros_win64_peb, process_heap) == 0x30,
               "Windows x64 PEB.ProcessHeap offset changed");
_Static_assert(offsetof(struct pros_win64_peb, tls_bitmap) == 0x78,
               "Windows x64 PEB.TlsBitmap offset changed");
_Static_assert(offsetof(struct pros_win64_peb, tls_bitmap_bits) == 0x80,
               "Windows x64 PEB.TlsBitmapBits offset changed");
_Static_assert(offsetof(struct pros_win64_peb, number_of_processors) == 0xB8,
               "Windows x64 PEB.NumberOfProcessors offset changed");
_Static_assert(sizeof(struct pros_win64_peb) == 0xC8,
               "Windows x64 PEB compatibility prefix size changed");
_Static_assert(sizeof(struct pros_win64_peb) <= PROS_WIN_PEB_PAGE_SIZE,
               "Windows x64 PEB prefix must fit one page");

int pros_win_peb_validate_user_address(uint64_t peb_user_address);
int pros_win_peb_initialize(struct pros_win64_peb *peb,
                            uint64_t peb_user_address,
                            uint64_t image_base,
                            uint64_t ldr,
                            uint64_t process_parameters,
                            uint64_t process_heap,
                            uint32_t processor_count);

#endif

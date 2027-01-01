#ifndef PROSENJIT_EFI_TYPES_H
#define PROSENJIT_EFI_TYPES_H

#include <stdint.h>
#include <stddef.h>

#if defined(__clang__) || defined(__GNUC__)
#define EFIAPI __attribute__((ms_abi))
#define EFI_SYSV __attribute__((sysv_abi))
#else
#error "UEFI x64 requires an explicit Microsoft x64 ABI implementation"
#endif

typedef uint64_t EFI_STATUS;
typedef void *EFI_HANDLE;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_VIRTUAL_ADDRESS;
typedef uint16_t CHAR16;
typedef uint8_t BOOLEAN;
typedef uint64_t UINTN;
typedef int64_t INTN;

#define EFI_ERROR_BIT (1ULL << 63)
#define EFIERR(n) (EFI_ERROR_BIT | (uint64_t)(n))
#define EFI_SUCCESS 0u
#define EFI_LOAD_ERROR EFIERR(1)
#define EFI_INVALID_PARAMETER EFIERR(2)
#define EFI_UNSUPPORTED EFIERR(3)
#define EFI_BAD_BUFFER_SIZE EFIERR(4)
#define EFI_BUFFER_TOO_SMALL EFIERR(5)
#define EFI_NOT_READY EFIERR(6)
#define EFI_DEVICE_ERROR EFIERR(7)
#define EFI_WRITE_PROTECTED EFIERR(8)
#define EFI_OUT_OF_RESOURCES EFIERR(9)
#define EFI_NOT_FOUND EFIERR(14)
#define EFI_ABORTED EFIERR(21)
#define EFI_ERROR(status) (((status) & EFI_ERROR_BIT) != 0u)

#define EFI_ALLOCATE_ANY_PAGES 0u
#define EFI_ALLOCATE_MAX_ADDRESS 1u
#define EFI_ALLOCATE_ADDRESS 2u
#define EFI_LOADER_CODE 1u
#define EFI_LOADER_DATA 2u
#define EFI_FILE_MODE_READ 1u

struct EFI_GUID {
    uint32_t data1;
    uint16_t data2;
    uint16_t data3;
    uint8_t data4[8];
};

struct EFI_TABLE_HEADER {
    uint64_t signature;
    uint32_t revision;
    uint32_t header_size;
    uint32_t crc32;
    uint32_t reserved;
};

struct EFI_CONFIGURATION_TABLE {
    struct EFI_GUID vendor_guid;
    void *vendor_table;
};

struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *reset)(void *, BOOLEAN);
    EFI_STATUS (EFIAPI *output_string)(void *, CHAR16 *);
};

struct EFI_SYSTEM_TABLE {
    struct EFI_TABLE_HEADER header;
    CHAR16 *firmware_vendor;
    uint32_t firmware_revision;
    EFI_HANDLE console_in_handle;
    void *con_in;
    EFI_HANDLE console_out_handle;
    struct EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *con_out;
    EFI_HANDLE standard_error_handle;
    void *std_err;
    void *runtime_services;
    struct EFI_BOOT_SERVICES *boot_services;
    UINTN number_of_table_entries;
    struct EFI_CONFIGURATION_TABLE *configuration_table;
};

struct EFI_MEMORY_DESCRIPTOR {
    uint32_t type;
    uint32_t pad;
    uint64_t physical_start;
    uint64_t virtual_start;
    uint64_t number_of_pages;
    uint64_t attribute;
};

struct EFI_FILE_PROTOCOL;
struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t revision;
    EFI_STATUS (EFIAPI *open_volume)(
        struct EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *, struct EFI_FILE_PROTOCOL **);
};

struct EFI_FILE_PROTOCOL {
    uint64_t revision;
    EFI_STATUS (EFIAPI *open)(
        struct EFI_FILE_PROTOCOL *, struct EFI_FILE_PROTOCOL **, CHAR16 *,
        uint64_t, uint64_t);
    EFI_STATUS (EFIAPI *close)(struct EFI_FILE_PROTOCOL *);
    EFI_STATUS (EFIAPI *delete_file)(struct EFI_FILE_PROTOCOL *);
    EFI_STATUS (EFIAPI *read)(struct EFI_FILE_PROTOCOL *, UINTN *, void *);
    EFI_STATUS (EFIAPI *write)(struct EFI_FILE_PROTOCOL *, UINTN *, const void *);
    EFI_STATUS (EFIAPI *get_position)(struct EFI_FILE_PROTOCOL *, uint64_t *);
    EFI_STATUS (EFIAPI *set_position)(struct EFI_FILE_PROTOCOL *, uint64_t);
    EFI_STATUS (EFIAPI *get_info)(struct EFI_FILE_PROTOCOL *,
                                  struct EFI_GUID *, UINTN *, void *);
    EFI_STATUS (EFIAPI *set_info)(struct EFI_FILE_PROTOCOL *,
                                  struct EFI_GUID *, UINTN, void *);
    EFI_STATUS (EFIAPI *flush)(struct EFI_FILE_PROTOCOL *);
};

struct EFI_FILE_INFO_PREFIX {
    uint64_t size;
    uint64_t file_size;
    uint64_t physical_size;
};

struct EFI_LOADED_IMAGE_PROTOCOL {
    uint32_t revision;
    EFI_HANDLE parent_handle;
    struct EFI_SYSTEM_TABLE *system_table;
    EFI_HANDLE device_handle;
    void *file_path;
    void *reserved;
    uint32_t load_options_size;
    void *load_options;
    void *image_base;
    uint64_t image_size;
    uint32_t image_code_type;
    uint32_t image_data_type;
    EFI_STATUS (EFIAPI *unload)(EFI_HANDLE);
};

struct EFI_GRAPHICS_OUTPUT_MODE_INFORMATION {
    uint32_t version;
    uint32_t horizontal_resolution;
    uint32_t vertical_resolution;
    uint32_t pixel_format;
    uint32_t pixel_information[4];
    uint32_t pixels_per_scan_line;
};

struct EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE {
    uint32_t max_mode;
    uint32_t mode;
    struct EFI_GRAPHICS_OUTPUT_MODE_INFORMATION *info;
    UINTN size_of_info;
    EFI_PHYSICAL_ADDRESS frame_buffer_base;
    UINTN frame_buffer_size;
};

struct EFI_GRAPHICS_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *query_mode)(void *, uint32_t,
                                   UINTN *, struct EFI_GRAPHICS_OUTPUT_MODE_INFORMATION **);
    EFI_STATUS (EFIAPI *set_mode)(void *, uint32_t);
    void *blt;
    struct EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE *mode;
};

typedef EFI_STATUS (EFIAPI *EFI_ALLOCATE_PAGES)(
    uint32_t, uint32_t, UINTN, EFI_PHYSICAL_ADDRESS *);
typedef EFI_STATUS (EFIAPI *EFI_FREE_PAGES)(EFI_PHYSICAL_ADDRESS, UINTN);
typedef EFI_STATUS (EFIAPI *EFI_GET_MEMORY_MAP)(
    UINTN *, struct EFI_MEMORY_DESCRIPTOR *, UINTN *, UINTN *, uint32_t *);
typedef EFI_STATUS (EFIAPI *EFI_ALLOCATE_POOL)(uint32_t, UINTN, void **);
typedef EFI_STATUS (EFIAPI *EFI_FREE_POOL)(void *);
typedef EFI_STATUS (EFIAPI *EFI_HANDLE_PROTOCOL)(
    EFI_HANDLE, struct EFI_GUID *, void **);
typedef EFI_STATUS (EFIAPI *EFI_LOCATE_PROTOCOL)(
    struct EFI_GUID *, void *, void **);
typedef EFI_STATUS (EFIAPI *EFI_EXIT_BOOT_SERVICES)(EFI_HANDLE, UINTN);

struct EFI_BOOT_SERVICES {
    struct EFI_TABLE_HEADER header;
    void *raise_tpl;
    void *restore_tpl;
    EFI_ALLOCATE_PAGES allocate_pages;
    EFI_FREE_PAGES free_pages;
    EFI_GET_MEMORY_MAP get_memory_map;
    EFI_ALLOCATE_POOL allocate_pool;
    EFI_FREE_POOL free_pool;
    void *create_event;
    void *set_timer;
    void *wait_for_event;
    void *signal_event;
    void *close_event;
    void *check_event;
    void *install_protocol_interface;
    void *reinstall_protocol_interface;
    void *uninstall_protocol_interface;
    EFI_HANDLE_PROTOCOL handle_protocol;
    void *reserved;
    void *register_protocol_notify;
    void *locate_handle;
    void *locate_device_path;
    void *install_configuration_table;
    void *load_image;
    void *start_image;
    void *exit;
    void *unload_image;
    EFI_EXIT_BOOT_SERVICES exit_boot_services;
    void *get_next_monotonic_count;
    void *stall;
    void *set_watchdog_timer;
    void *connect_controller;
    void *disconnect_controller;
    void *open_protocol;
    void *close_protocol;
    void *open_protocol_information;
    void *protocols_per_handle;
    void *locate_handle_buffer;
    EFI_LOCATE_PROTOCOL locate_protocol;
    void *install_multiple_protocol_interfaces;
    void *uninstall_multiple_protocol_interfaces;
    void *calculate_crc32;
    void *copy_mem;
    void *set_mem;
    void *create_event_ex;
};

struct EFI_DEVICE_PATH_PROTOCOL {
    uint8_t type;
    uint8_t subtype;
    uint8_t length[2];
};

struct EFI_ACPI_2_0_ROOT_SYSTEM_DESCRIPTION_POINTER {
    char signature[8];
    uint8_t checksum;
    char oem_id[6];
    uint8_t revision;
    uint32_t rsdt_address;
    uint32_t length;
    uint64_t xsdt_address;
    uint8_t extended_checksum;
    uint8_t reserved[3];
};

#define EFI_MEMORY_DESCRIPTOR_VERSION 1u
#define EFI_MEMORY_RUNTIME_ATTRIBUTE (1ULL << 63)

#endif

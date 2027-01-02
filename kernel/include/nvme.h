#ifndef PROSENJIT_NVME_H
#define PROSENJIT_NVME_H
#include <stdint.h>
#include "pci.h"
#include "dma.h"
#include "block.h"
#include "ticket_lock.h"
#define PROS_NVME_OK 0
#define PROS_NVME_EINVAL -1
#define PROS_NVME_EUNSUPPORTED -2
#define PROS_NVME_EOVERFLOW -3
#define PROS_NVME_EIO -4
#define PROS_NVME_EAGAIN -5
#define PROS_NVME_ESTATE -6
#define PROS_NVME_ENODEV -7
#define PROS_NVME_MAX_PAGE_SIZE (1u << 27)
struct pros_nvme_caps {
 uint16_t max_queue_entries;
 uint8_t timeout_500ms, doorbell_stride_shift, min_page_shift, max_page_shift;
 uint8_t command_sets, arbitration_mechanisms, contiguous_queues_required;
 uint8_t subsystem_reset_supported, boot_partition_supported;
};
struct pros_nvme_pci_probe {
 struct pros_pci_device pci;
 uint64_t bar0_physical;
 uint64_t capabilities;
 uint32_t version, controller_config, controller_status;
 struct pros_nvme_caps caps;
 uint8_t ready, enabled;
};
struct pros_nvme_controller_info {
 uint16_t vendor_id, subsystem_vendor_id;
 uint32_t version, namespace_count, optional_admin_commands, optional_nvm_commands, sgl_support;
 uint64_t maximum_transfer_bytes; /* zero means no MDTS limit */
 uint8_t mdts, sq_entry_min, sq_entry_max, cq_entry_min, cq_entry_max;
 uint8_t volatile_write_cache;
};
struct pros_nvme_namespace {
 uint64_t size_lbas, capacity_lbas, utilization_lbas;
 uint32_t logical_block_size;
 uint16_t metadata_size;
 uint8_t lba_format_index, metadata_extended, protection_information;
};
struct pros_nvme_command {
 uint32_t command_dword0, namespace_id;
 uint64_t reserved, metadata_pointer, data_pointer1, data_pointer2;
 uint32_t command_dword10, command_dword11, command_dword12, command_dword13, command_dword14, command_dword15;
};
struct pros_nvme_completion {
 uint32_t result, reserved;
 uint16_t submission_queue_head, submission_queue_id, command_id, status;
};
struct pros_nvme_prp_plan {
 uint64_t first_page_offset;
 uint32_t data_page_count, prp_list_entries;
 uint64_t transfer_bytes;
};
#define PROS_NVME_QUEUE_DEPTH 64u
#define PROS_NVME_MAX_NAMESPACES 16u
#define PROS_NVME_IO_CHUNK_BYTES (1024u * 1024u)
#define PROS_NVME_CONTROLLER_POLL_BUDGET 10000000u
struct pros_nvme_queue {
 struct pros_dma_buffer submission,completion;
 uint16_t depth,sq_tail,sq_head,cq_head,next_command_id;
 uint8_t phase;
 uint32_t queue_id;
};
struct pros_nvme_controller;
struct pros_nvme_namespace_device {
 struct pros_nvme_controller *controller;
 struct pros_block_device block;
 uint32_t namespace_id;
 uint8_t active;
};
/* Zero-initialize before first start; failed/quarantined controllers cannot be restarted in place. */
struct pros_nvme_controller {
 struct pros_pci_device pci;
 struct pros_pci_mmio_bar bar;
 struct pros_nvme_caps caps;
 struct pros_nvme_controller_info identify;
 struct pros_nvme_queue admin,io;
 struct pros_dma_device dma_device;
 struct pros_dma_buffer identify_controller,identify_namespace,identify_list;
 struct pros_dma_buffer failed_data,failed_prp;
 struct pros_nvme_namespace_device namespaces[PROS_NVME_MAX_NAMESPACES];
 struct pros_ticket_lock io_lock;
 uint32_t namespace_count;
 uint32_t max_transfer_bytes;
 uint8_t initialized,failed,registered;
};
#define PROS_NVME_PCI_CLASS 0x01u
#define PROS_NVME_PCI_SUBCLASS 0x08u
#define PROS_NVME_PCI_PROGIF 0x02u
#define PROS_NVME_MAX_CONTROLLERS 16u
int pros_nvme_is_controller(const struct pros_pci_device *device);
int pros_nvme_probe_pci(const struct pros_pci_device *device,
                        struct pros_nvme_pci_probe *probe);
int pros_nvme_validate_live_identity(const struct pros_pci_device *device,
                                     uint32_t live_id_word,
                                     uint32_t live_class_word,
                                     uint32_t live_header_word);
int pros_nvme_discover(const struct pros_pci_device *inventory,
                       uint32_t inventory_count,
                       struct pros_pci_device *controllers,
                       uint32_t controller_capacity,
                       uint32_t *controller_count);
int pros_nvme_decode_capabilities(uint64_t cap, struct pros_nvme_caps *out);
int pros_nvme_validate_controller(const uint8_t identify[4096], const struct pros_nvme_caps *caps, struct pros_nvme_controller_info *out);
int pros_nvme_validate_namespace(const uint8_t identify[4096], struct pros_nvme_namespace *out);
int pros_nvme_build_identify_command(struct pros_nvme_command *command, uint16_t command_id, uint32_t namespace_id, uint8_t cns, uint64_t prp1, uint64_t prp2);
int pros_nvme_completion_check(const struct pros_nvme_completion *completion, uint8_t expected_phase);
int pros_nvme_plan_prps(uint64_t data_address, uint64_t byte_count, uint32_t controller_page_size, struct pros_nvme_prp_plan *out);
int pros_nvme_prp_list_page_count(uint32_t data_page_count,
                                  uint32_t controller_page_size,
                                  uint32_t *list_page_count);
int pros_nvme_build_prp_list(uint64_t data_address,
                             uint32_t data_page_count,
                             uint32_t controller_page_size,
                             uint64_t list_bus_address,
                             uint64_t *list_entries,
                             uint32_t list_entry_capacity,
                             uint32_t *list_page_count);
int pros_nvme_build_io_command(struct pros_nvme_command *command,
                               uint16_t command_id, uint8_t opcode,
                               uint32_t namespace_id, uint64_t starting_lba,
                               uint32_t block_count, uint32_t controller_page_size,
                               uint64_t prp1, uint64_t prp2);
int pros_nvme_doorbell_offset(uint32_t queue_id, uint8_t completion_queue, uint8_t stride_shift, uint64_t *offset);
int pros_nvme_register_window_size(uint8_t doorbell_stride_shift,
                                   uint64_t bar_size,uint64_t *window_size);
int pros_nvme_controller_start(const struct pros_pci_device *device,
                               struct pros_nvme_controller *controller);
int pros_nvme_storage_selftest(struct pros_nvme_controller *controller);
int pros_nvme_controller_selftest(void);
#ifdef PROS_NVME_HOST_TEST
int pros_nvme_test_dma_release(struct pros_nvme_controller *controller,
                               struct pros_dma_buffer *buffer);
#endif
#endif

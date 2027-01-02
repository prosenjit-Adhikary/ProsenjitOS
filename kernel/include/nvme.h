#ifndef PROSENJIT_NVME_H
#define PROSENJIT_NVME_H
#include <stdint.h>
#define PROS_NVME_OK 0
#define PROS_NVME_EINVAL -1
#define PROS_NVME_EUNSUPPORTED -2
#define PROS_NVME_EOVERFLOW -3
#define PROS_NVME_EIO -4
#define PROS_NVME_MAX_PAGE_SIZE (1u << 27)
struct pros_nvme_caps {
 uint16_t max_queue_entries;
 uint8_t timeout_500ms, doorbell_stride_shift, min_page_shift, max_page_shift;
 uint8_t command_sets, arbitration_mechanisms, contiguous_queues_required;
 uint8_t subsystem_reset_supported, boot_partition_supported;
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
struct pros_nvme_prp_plan {
 uint64_t first_page_offset;
 uint32_t data_page_count, prp_list_entries;
 uint64_t transfer_bytes;
};
int pros_nvme_decode_capabilities(uint64_t cap, struct pros_nvme_caps *out);
int pros_nvme_validate_controller(const uint8_t identify[4096], const struct pros_nvme_caps *caps, struct pros_nvme_controller_info *out);
int pros_nvme_validate_namespace(const uint8_t identify[4096], struct pros_nvme_namespace *out);
int pros_nvme_plan_prps(uint64_t data_address, uint64_t byte_count, uint32_t controller_page_size, struct pros_nvme_prp_plan *out);
int pros_nvme_doorbell_offset(uint32_t queue_id, uint8_t completion_queue, uint8_t stride_shift, uint64_t *offset);
#endif

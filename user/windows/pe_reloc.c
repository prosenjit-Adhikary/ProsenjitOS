#include "abi/windows_pe.h"

#define PE_RELOC_BLOCK_HEADER_SIZE 8u
#define PE_RELOC_ABSOLUTE 0u
#define PE_RELOC_DIR64 10u

static uint16_t reloc_u16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t reloc_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint64_t reloc_u64(const uint8_t *p)
{
    return (uint64_t)reloc_u32(p) |
           ((uint64_t)reloc_u32(p + 4u) << 32);
}

static void reloc_put_u64(uint8_t *p, uint64_t value)
{
    for (uint32_t i = 0u; i < 8u; ++i)
        p[i] = (uint8_t)(value >> (i * 8u));
}

static int reloc_add_delta(uint64_t value, int64_t delta, uint64_t *out)
{
    if (delta >= 0) {
        uint64_t amount = (uint64_t)delta;
        if (value > UINT64_MAX - amount)
            return -1;
        *out = value + amount;
        return 0;
    }

    /* Avoid negating INT64_MIN directly. */
    uint64_t amount = (uint64_t)(-(delta + 1)) + 1u;
    if (value < amount)
        return -1;
    *out = value - amount;
    return 0;
}

int pros_win_pe_apply_relocations(uint8_t *image,
                                  uint32_t image_size,
                                  uint32_t relocation_rva,
                                  uint32_t relocation_size,
                                  int64_t delta)
{
    uint32_t cursor = 0u;

    if (!image || image_size == 0u)
        return PROS_WIN_PE_EINVAL;
    if (relocation_rva == 0u || relocation_size == 0u) {
        if (relocation_rva == 0u && relocation_size == 0u && delta == 0)
            return PROS_WIN_PE_OK;
        return PROS_WIN_PE_ENOTSUP;
    }
    if (relocation_rva >= image_size ||
        relocation_size > image_size - relocation_rva)
        return PROS_WIN_PE_EBOUNDS;

    /* Validate the entire directory before mutating any relocation target. */
    while (cursor < relocation_size) {
        const uint8_t *block;
        uint32_t page_rva, block_size, entries;

        if (relocation_size - cursor < PE_RELOC_BLOCK_HEADER_SIZE)
            return PROS_WIN_PE_EFORMAT;
        block = image + relocation_rva + cursor;
        page_rva = reloc_u32(block);
        block_size = reloc_u32(block + 4u);
        if ((page_rva & 0xFFFu) != 0u ||
            block_size < PE_RELOC_BLOCK_HEADER_SIZE ||
            (block_size & 1u) != 0u ||
            block_size > relocation_size - cursor ||
            page_rva >= image_size)
            return PROS_WIN_PE_EFORMAT;

        entries = (block_size - PE_RELOC_BLOCK_HEADER_SIZE) / 2u;
        for (uint32_t i = 0u; i < entries; ++i) {
            uint16_t item = reloc_u16(block + PE_RELOC_BLOCK_HEADER_SIZE +
                                      i * 2u);
            uint16_t type = item >> 12;
            uint32_t offset = item & 0x0FFFu;
            uint64_t target = (uint64_t)page_rva + offset;
            if (type == PE_RELOC_ABSOLUTE)
                continue;
            if (type != PE_RELOC_DIR64)
                return PROS_WIN_PE_ENOTSUP;
            if (target > image_size || 8u > image_size - target)
                return PROS_WIN_PE_EBOUNDS;
            /* A relocation must not rewrite the directory being traversed. */
            if (target < (uint64_t)relocation_rva + relocation_size &&
                (uint64_t)relocation_rva < target + 8u)
                return PROS_WIN_PE_ECONFLICT;
            if (delta != 0) {
                uint64_t ignored;
                if (reloc_add_delta(reloc_u64(image + target), delta,
                                    &ignored) != 0)
                    return PROS_WIN_PE_EBOUNDS;
            }
        }
        cursor += block_size;
    }

    if (delta == 0)
        return PROS_WIN_PE_OK;

    cursor = 0u;
    while (cursor < relocation_size) {
        const uint8_t *block = image + relocation_rva + cursor;
        uint32_t page_rva = reloc_u32(block);
        uint32_t block_size = reloc_u32(block + 4u);
        uint32_t entries = (block_size - PE_RELOC_BLOCK_HEADER_SIZE) / 2u;

        for (uint32_t i = 0u; i < entries; ++i) {
            uint16_t item = reloc_u16(block + PE_RELOC_BLOCK_HEADER_SIZE +
                                      i * 2u);
            uint16_t type = item >> 12;
            uint32_t offset = item & 0x0FFFu;
            uint32_t target = page_rva + offset;
            uint64_t relocated;

            if (type == PE_RELOC_ABSOLUTE)
                continue;
            if (reloc_add_delta(reloc_u64(image + target), delta,
                                &relocated) != 0)
                return PROS_WIN_PE_EBOUNDS;
            reloc_put_u64(image + target, relocated);
        }
        cursor += block_size;
    }
    return PROS_WIN_PE_OK;
}

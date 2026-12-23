ENTRY(_start)

SECTIONS
{
    . = 1M;
    __kernel_start = .;
    .text : ALIGN(4K)
    {
        __kernel_text_start = .;
        KEEP(*(.multiboot))
        *(.text*)
    }
    __kernel_text_end = ALIGN(4K);

    .user_text : ALIGN(4K)
    {
        __user_text_start = .;
        *(.user_text*)
        __user_text_end = ALIGN(4K);
    }

    .rodata : ALIGN(4K)
    {
        __kernel_rodata_start = .;
        *(.rodata*)
    }

    __kernel_rodata_end = ALIGN(4K);

    .data : ALIGN(4K)
    {
        __kernel_data_start = .;
        *(.data*)
    }
    __kernel_data_end = ALIGN(4K);

    .bss : ALIGN(4K)
    {
        __kernel_bss_start = .;
        *(COMMON)
        *(.bss*)
        __kernel_bss_end = ALIGN(4K);
    }

    /* A reserved, non-BSS guard page lets the native BIOS regression
       place and verify a canary immediately after the exact BSS interval. */
    .bss_guard (NOLOAD) : ALIGN(4K)
    {
        __kernel_bss_after_guard = .;
        . += 4K;
    }

    . = ALIGN(4K);
    __kernel_end = .;

    /DISCARD/ :
    {
        *(.comment)
        *(.eh_frame)
        *(.note*)
    }
}

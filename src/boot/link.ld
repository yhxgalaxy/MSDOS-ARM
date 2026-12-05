ENTRY(_start)
SECTIONS
{
    . = 0x40080000;
    .text : {
        *(.text.boot)
        *(.text*)
    }
    .rodata : { *(.rodata*) }
    .data   : { *(.data*) }
    .bss (NOLOAD) : {
        . = ALIGN(8);
        __bss_start = .;
        *(.bss*)
        *(COMMON)
        . = ALIGN(8);
        __bss_end = .;
    }
    . = ALIGN(16);
    . += 0x40000;           /* 256 KiB 启动栈 */
    stack_top = .;
    . = ALIGN(16);
    heap_start = .;
}

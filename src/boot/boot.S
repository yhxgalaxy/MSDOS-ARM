/*
 * MSDOS-ARM / boot.S
 * aarch64 裸机入口：EL1、MMU 关闭、从 QEMU virt 的 0x40080000 进入。
 */
    .section .text.boot, "ax"
    .global _start
_start:
    mrs     x0, mpidr_el1
    and     x0, x0, #0xff
    cbnz    x0, park            // 只让 CPU0 跑，其余核 wfe

    ldr     x0, =stack_top
    mov     sp, x0

    // 清 BSS（MMU 未开，内存为 Device-nGnRnE 属性也可访问）
    ldr     x1, =__bss_start
    ldr     x2, =__bss_end
1:
    cmp     x1, x2
    b.hs    2f
    str     xzr, [x1], #8
    b       1b
2:
    bl      kmain
park:
    wfe
    b       park

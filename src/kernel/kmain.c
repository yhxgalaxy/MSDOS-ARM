/*
 * kmain.c —— MSDOS-ARM 内核入口
 */
#include "klib.h"
#include "fat.h"
#include "dos.h"
#include "v86.h"
#include "shell.h"

static const char *banner =
"\n"
"+----------------------------------------------------------+\n"
"|  MS-DOS 4.00   ->   ARM64        MSDOS-ARM               |\n"
"+----------------------------------------------------------+\n"
"\n"
" DOS 内核：ARM64 原生实现   用户程序：8086 解释执行\n";

void kmain(void)
{
    con_init();
    con_puts(banner);
    printf("[boot] aarch64 EL1, MMU off, kernel @ 0x40080000\n");

    if (blk_init()) {
        printf("[boot] fatal: no block device\n");
        for (;;) __asm__ __volatile__("wfe");
    }
    if (fat_mount()) {
        printf("[boot] fatal: cannot mount C:\n");
        for (;;) __asm__ __volatile__("wfe");
    }
    dos_init();
    v86_init();

    printf("\nDrive C: ready.\n\n");
    shell_run();
}

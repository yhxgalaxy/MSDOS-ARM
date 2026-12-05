/*
 * shell.c —— MSDOS-ARM 命令解释器
 * 等价于 MS-DOS 4.0 的 COMMAND.COM（这里是 ARM 原生实现，而不是 8086 二进制）。
 * 内置命令直接调用 ARM 内核服务；.COM 程序交给 v86 解释器执行。
 */
#include "shell.h"
#include "dos.h"
#include "v86.h"

#define MAXARGS 8

static char *skip_sp(char *s) { while (*s == ' ' || *s == '\t') s++; return s; }

static int split_args(char *line, char argv[][80], int max)
{
    int n = 0;
    char *p = line;
    for (;;) {
        p = skip_sp(p);
        if (!*p) break;
        if (n >= max) break;
        int i = 0;
        while (*p && *p != ' ' && *p != '\t' && i < 79) argv[n][i++] = *p++;
        argv[n][i] = 0;
        n++;
    }
    return n;
}

static void fmt_date(uint16_t fdate, char *out)
{
    if (!fdate) { strcpy(out, "  <none>  "); return; }
    int y = 1980 + ((fdate >> 9) & 0x7F);
    int m = (fdate >> 5) & 0x0F;
    int d = fdate & 0x1F;
    snprintf(out, 12, "%02d-%02d-%02d", m, d, y % 100);
}

static void fmt_time(uint16_t ftime, char *out)
{
    if (!ftime) { strcpy(out, "  <none>  "); return; }
    int h = (ftime >> 11) & 0x1F;
    int mi = (ftime >> 5) & 0x3F;
    snprintf(out, 8, "%02d:%02d", h, mi);
}

static void cmd_dir(char *arg)
{
    char pat[160];
    if (!arg[0]) strcpy(pat, "*.*");
    else strcpy(pat, arg);

    char dirpart[160], leaf[40];
    char full[160];
    dos_fullpath(pat, full, sizeof full);

    /* 直接指向目录时，列该目录内容，而不是目录项本身 */
    FENT de0;
    int has_wild = 0;
    for (const char *q = pat; *q; q++) if (*q == '*' || *q == '?') has_wild = 1;
    if (!has_wild && dos_stat(pat, &de0) == 0 && (de0.attr & ATTR_DIR)) {
        snprintf(dirpart, sizeof dirpart, "%s", full);
        snprintf(pat, sizeof pat, "%s\\*.*", full);
    } else {
        fat_path_parent(full, dirpart, leaf);
    }

    printf("\n Volume in drive %c is MSDOS-ARM\n", dos_boot_drive);
    printf(" Directory of %c:\\%s\n\n", dos_boot_drive, dirpart);

    FCTX ctx;
    dos_find_init(pat, &ctx);
    FENT e;
    char n83[16];
    int files = 0, dirs = 0;
    uint32_t bytes = 0;
    while (dos_find_next(&ctx, &e, n83) == 0) {
        char dn[16], dd[12], dt[8];
        fmt_date(e.wdate, dd);
        fmt_time(e.wtime, dt);
        if (e.attr & ATTR_DIR) {
            snprintf(dn, sizeof dn, "<DIR>");
            printf("%-12s %-9s %10s   %s\n", e.name, dn, "", dd);
            dirs++;
        } else {
            printf("%-12s %-9s %10lu   %s %s\n", e.name, "", (unsigned long)e.size, dd, dt);
            files++;
            bytes += e.size;
        }
    }
    printf("\n%8d file(s) %12lu bytes\n", files, (unsigned long)bytes);
    printf("%8d dir(s)\n\n", dirs);
}

static void cmd_type(char *arg)
{
    if (!arg[0]) { printf("Syntax error\n"); return; }
    char full[160];
    dos_fullpath(arg, full, sizeof full);
    FENT e;
    if (dos_stat(full, &e)) { printf("File not found - %s\n", arg); return; }
    if (e.attr & ATTR_DIR) { printf("Access denied - %s\n", arg); return; }
    static char buf[8192];
    uint32_t got = 0;
    if (fat_read_file(full, buf, sizeof buf - 1, &got)) { printf("Read error\n"); return; }
    for (uint32_t i = 0; i < got; i++) {
        char ch = buf[i];
        if (ch == 0x0A) continue;
        if (ch == 0x0D) con_putc('\n');
        else if (ch == 0x1A) break;
        else con_putc(ch);
    }
    /* 文件里是纯 LF 的话补一个换行 */
    if (got && buf[got - 1] != 0x0D && buf[got - 1] != 0x0A) con_putc('\n');
}

static void cmd_copy(char *a1, char *a2)
{
    if (!a1[0] || !a2[0]) { printf("Syntax: COPY <source> <dest>\n"); return; }
    char src[160], dst[160];
    dos_fullpath(a1, src, sizeof src);
    FENT e;
    if (dos_stat(src, &e)) { printf("File not found - %s\n", a1); return; }
    if (e.attr & ATTR_DIR) { printf("Access denied - %s\n", a1); return; }

    /* 目标是目录则拼上文件名 */
    dos_fullpath(a2, dst, sizeof dst);
    FENT de;
    if (dos_stat(dst, &de) == 0 && (de.attr & ATTR_DIR)) {
        char leaf[40]; char parent[160];
        fat_path_parent(src, parent, leaf);
        char tmp[160];
        snprintf(tmp, sizeof tmp, "%s\\%s", dst, leaf);
        strcpy(dst, tmp);
    }

    static char buf[32768];
    uint32_t got = 0;
    if (fat_read_file(src, buf, sizeof buf, &got)) { printf("Read error\n"); return; }
    if (fat_write_file(dst, buf, got)) { printf("Write error (disk full?)\n"); return; }
    printf("        1 file(s) copied\n");
}

static void cmd_del(char *arg)
{
    if (!arg[0]) { printf("Syntax: DEL <filespec>\n"); return; }
    FCTX ctx;
    dos_find_init(arg, &ctx);
    FENT e;
    char n83[16];
    int n = 0;
    while (dos_find_next(&ctx, &e, n83) == 0) {
        if (e.attr & ATTR_DIR) continue;
        char full[160];
        char dir[160], leaf[40];
        dos_find_init(arg, &ctx);
        /* 重建完整路径 */
        char pat[160];
        dos_fullpath(arg, pat, sizeof pat);
        fat_path_parent(pat, dir, leaf);
        if (dir[0]) snprintf(full, sizeof full, "%s\\%s", dir, e.name);
        else snprintf(full, sizeof full, "%s", e.name);
        if (fat_delete(full) == 0) n++;
    }
    if (!n) printf("File not found - %s\n", arg);
}

static void cmd_ren(char *a1, char *a2)
{
    if (!a1[0] || !a2[0]) { printf("Syntax: REN <old> <new>\n"); return; }
    int r = dos_rename(a1, a2);
    if (r) printf("%s - %s\n", dos_errstr(r), a1);
}

static void cmd_mem(void)
{
    uint32_t tc, fc; uint16_t spc;
    fat_stats(&tc, &fc, &spc);
    /* 常规内存：640K 上限，内核常驻部分约 40K（shell + 解释器 + 缓冲区） */
    uint32_t conv_used = 40, conv_free = 640 - conv_used;
    printf("\n Memory Type        Total       Used       Free\n");
    printf(" ------------------ ---------- ---------- ----------\n");
    printf(" Conventional         640K      %3luK      %3luK\n",
           (unsigned long)conv_used, (unsigned long)conv_free);
    printf(" Disk (drive C:)    %5luK    %5luK    %5luK\n",
           (unsigned long)(tc * spc / 2), (unsigned long)((tc - fc) * spc / 2), (unsigned long)(fc * spc / 2));
    printf("\n Largest executable program size    %luK\n\n", (unsigned long)conv_free);
}

static int run_external(const char *cmd, const char *args)
{
    char full[160];
    char probe[200];
    char name[160];
    FENT e;
    int ok = 0;
    snprintf(name, sizeof name, "%s", cmd);
    if (dos_stat(name, &e) == 0 && !(e.attr & ATTR_DIR)) ok = 1;
    if (!ok) {
        snprintf(name, sizeof name, "%s.COM", cmd);
        if (dos_stat(name, &e) == 0 && !(e.attr & ATTR_DIR)) ok = 1;
    }
    if (!ok) {
        snprintf(name, sizeof name, "%s.EXE", cmd);
        if (dos_stat(name, &e) == 0 && !(e.attr & ATTR_DIR)) ok = 1;
    }
    if (!ok) return -1;
    (void)probe;
    dos_fullpath(name, full, sizeof full);
    if (e.size > 65024) { printf("Program too large\n"); return -2; }
    printf("\n");
    int code = 0;
    if (v86_run_file(full, args, &code)) { printf("Cannot execute %s\n", full); return -2; }
    (void)code;
    return 0;
}

void shell_run(void)
{
    char line[256];
    char argv[MAXARGS][80];

    for (;;) {
        if (dos_cwd[0]) printf("%c:\\%s>", dos_boot_drive, dos_cwd);
        else printf("%c:\\>", dos_boot_drive);
        con_readline(line, sizeof line, 1);
        memset(argv, 0, sizeof argv);
        int n = split_args(line, argv, MAXARGS);
        if (!n) continue;

        char cmd[80];
        strncpy(cmd, argv[0], sizeof cmd - 1);
        strupr_(cmd);

        if (!strcmp(cmd, "DIR")) cmd_dir(argv[1]);
        else if (!strcmp(cmd, "CD") || !strcmp(cmd, "CHDIR")) {
            if (!argv[1][0]) { printf("%c:\\%s\n", dos_boot_drive, dos_cwd); }
            else { int r = dos_chdir(argv[1]); if (r) printf("Invalid directory - %s\n", argv[1]); }
        }
        else if (!strcmp(cmd, "MD") || !strcmp(cmd, "MKDIR")) {
            if (!argv[1][0]) printf("Syntax: MD <dir>\n");
            else { int r = dos_mkdir(argv[1]); if (r) printf("Unable to create directory - %s\n", argv[1]); }
        }
        else if (!strcmp(cmd, "RD") || !strcmp(cmd, "RMDIR")) {
            if (!argv[1][0]) printf("Syntax: RD <dir>\n");
            else { int r = dos_rmdir(argv[1]); if (r) printf("Invalid directory - %s\n", argv[1]); }
        }
        else if (!strcmp(cmd, "DEL") || !strcmp(cmd, "ERASE")) cmd_del(argv[1]);
        else if (!strcmp(cmd, "REN") || !strcmp(cmd, "RENAME")) cmd_ren(argv[1], argv[2]);
        else if (!strcmp(cmd, "TYPE")) cmd_type(argv[1]);
        else if (!strcmp(cmd, "COPY")) cmd_copy(argv[1], argv[2]);
        else if (!strcmp(cmd, "CLS")) con_clear();
        else if (!strcmp(cmd, "VER")) printf("\nMS-DOS Version 4.00 [ARM64 Edition]\n\n");
        else if (!strcmp(cmd, "MEM")) cmd_mem();
        else if (!strcmp(cmd, "ECHO")) {
            for (int i = 1; i < n; i++) { printf("%s", argv[i]); if (i + 1 < n) printf(" "); }
            printf("\n");
        }
        else if (!strcmp(cmd, "DATE")) {
            int y, mo, d, h, mi, s;
            rtc_datetime(&y, &mo, &d, &h, &mi, &s);
            printf("Current date is %02d-%02d-%04d\n", mo, d, y);
        }
        else if (!strcmp(cmd, "TIME")) {
            int y, mo, d, h, mi, s;
            rtc_datetime(&y, &mo, &d, &h, &mi, &s);
            printf("Current time is %02d:%02d:%02d.%02d\n", h, mi, s, 0);
        }
        else if (!strcmp(cmd, "HELP") || !strcmp(cmd, "?")) {
            printf("\nMSDOS-ARM 内置命令:\n");
            printf("  DIR      列出目录            CD/CHDIR  切换目录\n");
            printf("  MD       创建目录            RD/RMDIR  删除目录\n");
            printf("  DEL      删除文件            REN       重命名\n");
            printf("  TYPE     显示文件内容        COPY      复制文件\n");
            printf("  CLS      清屏                VER       版本\n");
            printf("  MEM      内存/磁盘信息       DATE/TIME 日期时间\n");
            printf("  ECHO     回显                EXIT      退出\n");
            printf("  <name>   运行 .COM 程序（8086 解释执行）\n\n");
        }
        else if (!strcmp(cmd, "EXIT")) { printf("MSDOS-ARM 已退出。\n"); for (;;) __asm__ __volatile__("wfe"); }
        else {
            char args[128]; args[0] = 0;
            for (int i = 1; i < n; i++) {
                if (i > 1) strcat(args, " ");
                strcat(args, argv[i]);
            }
            if (run_external(argv[0], args) == -1)
                printf("Bad command or file name - %s\n", argv[0]);
        }
    }
}

/*
 * v86.c —— 8086 实模式指令解释器 + DOS/BIOS 中断挂钩
 *
 * MS-DOS 4.0 的用户态程序（COMMAND.COM、.COM/.EXE 工具）仍然是指令集 x86 的二进制。
 * 本模块在 ARM64 上重新实现 8086 的寄存器组、内存模型与中断语义，把 INT 21h
 * 转发给 ARM 原生的 DOS 服务层（dos.c），把 INT 10h/16h/1Ah 转发给 ARM 原生的
 * 控制台/时钟。这样 DOS 内核是 ARM 原生的，用户程序保持二进制兼容。
 */
#include "v86.h"
#include "dos.h"

#define MEMSZ (1u << 20)
static uint8_t vmem[MEMSZ] __attribute__((aligned(4096)));

/* 标志位 */
#define F_CF 0x0001
#define F_PF 0x0004
#define F_AF 0x0010
#define F_ZF 0x0040
#define F_SF 0x0080
#define F_TF 0x0100
#define F_IF 0x0200
#define F_DF 0x0400
#define F_OF 0x0800

typedef struct {
    uint16_t r[8];      /* 0=ax 1=cx 2=dx 3=bx 4=sp 5=bp 6=si 7=di */
    uint16_t es, cs, ss, ds;
    uint16_t ip;
    uint16_t flags;
    int      halted;
    int      depth;
    int      exitcode;
} CPU;

static CPU *cur;

static uint16_t g_dta_off = 0x80, g_dta_seg;
static FCTX g_fctx;
static int g_find_active;

/* ---------------- 基础访问 ---------------- */
static inline uint8_t rd8(uint32_t a) { return vmem[a & 0xFFFFF]; }
static inline void wr8(uint32_t a, uint8_t v) { vmem[a & 0xFFFFF] = v; }
static inline uint16_t rd16(uint32_t a)
{
    return (uint16_t)(rd8(a) | ((uint16_t)rd8(a + 1) << 8));
}
static inline void wr16(uint32_t a, uint16_t v)
{
    wr8(a, (uint8_t)(v & 0xFF));
    wr8(a + 1, (uint8_t)(v >> 8));
}

static inline uint8_t g8(CPU *c, int i)
{
    return (i < 4) ? (uint8_t)(c->r[i] & 0xFF) : (uint8_t)(c->r[i - 4] >> 8);
}
static inline void s8(CPU *c, int i, uint8_t v)
{
    if (i < 4) c->r[i] = (uint16_t)((c->r[i] & 0xFF00) | v);
    else c->r[i - 4] = (uint16_t)((c->r[i - 4] & 0x00FF) | ((uint16_t)v << 8));
}

static uint32_t lin(CPU *c, uint16_t seg, uint16_t off) { return ((uint32_t)seg << 4) + off; }

/* ---------------- 取指 ---------------- */
static uint8_t fetch8(CPU *c) { return rd8(lin(c, c->cs, c->ip++)); }
static uint16_t fetch16(CPU *c)
{
    uint16_t v = rd16(lin(c, c->cs, c->ip));
    c->ip += 2;
    return v;
}

/* ---------------- 标志 ---------------- */
static void set_szp8(CPU *c, uint8_t v)
{
    c->flags &= ~(uint16_t)(F_ZF | F_SF | F_PF);
    if (v == 0) c->flags |= F_ZF;
    if (v & 0x80) c->flags |= F_SF;
    int bits = 0;
    for (int i = 0; i < 8; i++) if (v & (1 << i)) bits++;
    if (!(bits & 1)) c->flags |= F_PF;
}
static void set_szp16(CPU *c, uint16_t v)
{
    c->flags &= ~(uint16_t)(F_ZF | F_SF | F_PF);
    if (v == 0) c->flags |= F_ZF;
    if (v & 0x8000) c->flags |= F_SF;
    int bits = 0;
    for (int i = 0; i < 16; i++) if (v & (1u << i)) bits++;
    if (!(bits & 1)) c->flags |= F_PF;
}

/* ---------------- ModRM ---------------- */
static uint8_t modrm_byte(CPU *c, int *mod, int *reg, int *rm)
{
    uint8_t b = fetch8(c);
    *mod = b >> 6; *reg = (b >> 3) & 7; *rm = b & 7;
    return b;
}

static int seg_override = -1;   /* -1 无覆盖；0 es 1 cs 2 ss 3 ds */
static int rep_mode;            /* 0 无；1 F3(rep/repe)；2 F2(repne) */

static uint16_t ea_of(CPU *c, int mod, int rm, int *is_reg, uint16_t *seg)
{
    *is_reg = 0;
    uint16_t defseg = c->ds;
    uint32_t base, disp = 0;
    if (mod == 3) { *is_reg = 1; *seg = c->ds; return 0; }
    switch (rm) {
    case 0: base = c->r[3] + c->r[6]; break;
    case 1: base = c->r[3] + c->r[7]; break;
    case 2: base = c->r[5] + c->r[6]; defseg = c->ss; break;
    case 3: base = c->r[5] + c->r[7]; defseg = c->ss; break;
    case 4: base = c->r[6]; break;
    case 5: base = c->r[7]; break;
    case 6:
        if (mod == 0) { base = 0; disp = fetch16(c); }
        else { base = c->r[5]; defseg = c->ss; }
        break;
    default: base = c->r[3]; break;
    }
    if (mod == 1) disp = (uint32_t)(int32_t)(int8_t)fetch8(c);
    else if (mod == 2) disp = fetch16(c);

    uint16_t off = (uint16_t)(base + disp);
    switch (seg_override) {
    case 0: *seg = c->es; break;
    case 1: *seg = c->cs; break;
    case 2: *seg = c->ss; break;
    case 3: *seg = c->ds; break;
    default: *seg = defseg; break;
    }
    return off;
}

/* ---------------- ALU ---------------- */
enum { OP_ADD, OP_OR, OP_ADC, OP_SBB, OP_AND, OP_SUB, OP_XOR, OP_CMP };

static uint8_t alu8(CPU *c, int op, uint8_t a, uint8_t b, uint8_t cf_in)
{
    uint16_t res;
    uint8_t cf = (uint8_t)(cf_in & 1);
    switch (op) {
    case OP_ADD:
        res = (uint16_t)a + b;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (res > 0xFF) c->flags |= F_CF;
        if (((a ^ res) & (b ^ res) & 0x80)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res = (uint8_t)res; break;
    case OP_ADC:
        res = (uint16_t)a + b + cf;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (res > 0xFF) c->flags |= F_CF;
        if (((a ^ res) & (b ^ res) & 0x80)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res = (uint8_t)res; break;
    case OP_SUB: case OP_CMP:
        res = (uint16_t)a - b;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (a < b) c->flags |= F_CF;
        if (((a ^ b) & (a ^ res) & 0x80)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res = (uint8_t)res; break;
    case OP_SBB:
        res = (uint16_t)a - b - cf;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if ((uint16_t)(a - b - cf) > 0xFF) c->flags |= F_CF;
        if (((a ^ b) & (a ^ res) & 0x80)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res = (uint8_t)res; break;
    case OP_AND:
        res = (uint8_t)(a & b);
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    case OP_OR:
        res = (uint8_t)(a | b);
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    default:
        res = (uint8_t)(a ^ b);
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    }
    uint8_t r = (uint8_t)res;
    set_szp8(c, r);
    return r;
}

static uint16_t alu16(CPU *c, int op, uint16_t a, uint16_t b, uint16_t cf_in)
{
    uint32_t res;
    uint16_t cf = (uint16_t)(cf_in & 1);
    switch (op) {
    case OP_ADD:
        res = (uint32_t)a + b;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (res > 0xFFFF) c->flags |= F_CF;
        if (((a ^ res) & (b ^ res) & 0x8000)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res &= 0xFFFF; break;
    case OP_ADC:
        res = (uint32_t)a + b + cf;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (res > 0xFFFF) c->flags |= F_CF;
        if (((a ^ res) & (b ^ res) & 0x8000)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res &= 0xFFFF; break;
    case OP_SUB: case OP_CMP:
        res = (uint32_t)a - b;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if (a < b) c->flags |= F_CF;
        if (((a ^ b) & (a ^ res) & 0x8000)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res &= 0xFFFF; break;
    case OP_SBB:
        res = (uint32_t)a - b - cf;
        c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF);
        if ((uint32_t)a < (uint32_t)b + cf) c->flags |= F_CF;
        if (((a ^ b) & (a ^ res) & 0x8000)) c->flags |= F_OF;
        if (((a ^ b ^ res) & 0x10)) c->flags |= F_AF;
        res &= 0xFFFF; break;
    case OP_AND: res = (uint16_t)(a & b); c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    case OP_OR:  res = (uint16_t)(a | b); c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    default:     res = (uint16_t)(a ^ b); c->flags &= ~(uint16_t)(F_CF | F_OF | F_AF); break;
    }
    uint16_t r = (uint16_t)res;
    set_szp16(c, r);
    return r;
}

static void push16(CPU *c, uint16_t v)
{
    c->r[4] -= 2;
    wr16(lin(c, c->ss, c->r[4]), v);
}
static uint16_t pop16(CPU *c)
{
    uint16_t v = rd16(lin(c, c->ss, c->r[4]));
    c->r[4] += 2;
    return v;
}

/* ---------------- 访客字符串 ---------------- */
static void guest_str(CPU *c, uint16_t seg, uint16_t off, char *buf, int max)
{
    int i = 0;
    for (; i < max - 1; i++) {
        uint8_t ch = rd8(lin(c, seg, (uint16_t)(off + i)));
        if (!ch) break;
        buf[i] = (char)ch;
    }
    buf[i] = 0;
}

/* ---------------- 程序加载 ---------------- */
static int load_com(CPU *c, const char *path, const char *args, uint16_t psp_seg)
{
    static uint8_t buf[65536];
    uint32_t got = 0;
    if (fat_read_file(path, buf, sizeof buf, &got)) return -1;
    if (got == 0 || got > 65024) return -1;

    uint32_t base = (uint32_t)psp_seg << 4;
    if (base + 0x10000 > MEMSZ) return -1;

    /* PSP */
    memset(vmem + base, 0, 256);
    vmem[base + 0] = 0xCD; vmem[base + 1] = 0x20;             /* INT 20h */
    wr16(base + 2, 0xA000);                                    /* 内存顶端段 */
    vmem[base + 0x5C] = 0x00;
    /* 命令行 */
    int alen = (int)strlen(args);
    if (alen > 126) alen = 126;
    vmem[base + 0x80] = (uint8_t)alen;
    for (int i = 0; i < alen; i++) vmem[base + 0x81 + i] = (uint8_t)args[i];
    vmem[base + 0x81 + alen] = 0x0D;

    g_dta_seg = psp_seg;
    g_dta_off = 0x80;

    memcpy(vmem + base + 0x100, buf, got);

    for (int i = 0; i < 8; i++) c->r[i] = 0;
    c->cs = psp_seg; c->ds = psp_seg; c->es = psp_seg; c->ss = psp_seg;
    c->ip = 0x100;
    c->r[4] = 0xFFFE;
    wr16(lin(c, c->ss, 0xFFFE), 0x0000);        /* RET -> PSP:0 INT 20h */
    c->flags = 0x0202;
    c->halted = 0;
    c->exitcode = 0;
    return 0;
}

/* ---------------- DOS INT 21h ---------------- */
static void int21(CPU *c);

static int run_loop(CPU *c, uint32_t max_inst);

/* 供 EXEC 使用：递归执行一个 .COM */
static int spawn(CPU *c, const char *path, const char *args)
{
    CPU child;
    int depth = c->depth + 1;
    if (depth > 3) return -1;
    uint16_t seg = (uint16_t)(0x1000 + depth * 0x1000);
    child = *c;
    child.depth = depth;
    if (load_com(&child, path, args, seg)) return -1;
    CPU save = *c;
    cur = &child;
    run_loop(&child, 30000000);
    cur = &save;
    int code = child.exitcode;
    *c = save;
    c->r[0] = (uint16_t)code;
    cur = c;
    return 0;
}

/* ---------------- 中断服务 ---------------- */
static void int10(CPU *c)
{
    uint8_t ah = (uint8_t)(c->r[0] >> 8);
    switch (ah) {
    case 0x00: break;
    case 0x02: break;
    case 0x03: c->r[2] = 0; c->r[3] = 0; break;
    case 0x06:
        if ((uint8_t)(c->r[0] & 0xFF) == 0) con_clear();
        break;
    case 0x09: {
        int n = c->r[1];
        char ch = (char)(c->r[0] & 0xFF);
        for (int i = 0; i < n; i++) con_putc(ch);
        break; }
    case 0x0E: con_putc((char)(c->r[0] & 0xFF)); break;
    case 0x0F: c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | 0x03); c->r[1] = 80; c->r[2] = 25; break;
    default: break;
    }
}

static void int16(CPU *c)
{
    uint8_t ah = (uint8_t)(c->r[0] >> 8);
    if (ah == 0x00 || ah == 0x10) {
        char ch = con_getc();
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)ch);
    } else if (ah == 0x01) {
        c->flags &= ~(uint16_t)F_ZF;
        if (!con_poll()) c->flags |= F_ZF;
    } else if (ah == 0x02) {
        c->r[0] = (uint16_t)(c->r[0] & 0xFF00);
    }
}

static void int1a(CPU *c)
{
    uint8_t ah = (uint8_t)(c->r[0] >> 8);
    int y, mo, d, h, mi, s;
    rtc_datetime(&y, &mo, &d, &h, &mi, &s);
    if (ah == 0x00) {
        c->r[1] = (uint16_t)(((h * 3600 + mi * 60 + s) * 182) / 10 / 100 * 1); /* 近似 tick */
        c->r[2] = 0;
    } else if (ah == 0x02) {
        c->r[1] = (uint16_t)((h << 8) | mi);
        c->r[2] = (uint16_t)((s << 8) | 0);
    } else if (ah == 0x04) {
        c->r[1] = (uint16_t)(((y - 1980) << 8) | mo);
        c->r[2] = (uint16_t)((d << 8) | 0);
    }
}

static void build_dta(CPU *c, FENT *e, const char *name83)
{
    uint16_t dta_off = g_dta_off, dta_seg = g_dta_seg;
    uint32_t base = lin(c, dta_seg, dta_off);
    memset(vmem + base, 0, 43);
    vmem[base + 0x15] = e->attr;
    wr16(base + 0x16, e->wtime);
    wr16(base + 0x18, e->wdate);
    wr16(base + 0x1A, (uint16_t)(e->size & 0xFFFF));
    wr16(base + 0x1C, (uint16_t)(e->size >> 16));
    /* 名字 8.3 空格填充 */
    char raw[11];
    memset(raw, ' ', 11);
    int k = 0;
    for (const char *p = name83; *p && *p != '.' && k < 8; p++) raw[k++] = *p;
    if (*name83) {
        const char *dot = name83;
        while (*dot && *dot != '.') dot++;
        if (*dot == '.') {
            k = 8;
            for (const char *p = dot + 1; *p && k < 11; p++) raw[k++] = *p;
        }
    }
    memcpy(vmem + base + 0x1E, raw, 11);
}

uint16_t g_dta_off_unused;
static void int21(CPU *c)
{
    uint8_t ah = (uint8_t)(c->r[0] >> 8);
    uint8_t al = (uint8_t)(c->r[0] & 0xFF);
    char p1[160], p2[160];
    char name83[16];
    switch (ah) {
    case 0x00:
        c->halted = 1; break;
    case 0x01: /* 读字符带回显 */
    {
        char ch = con_getc();
        con_putc(ch);
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)ch);
        break;
    }
    case 0x02:
        con_putc((char)(c->r[2] & 0xFF));
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(c->r[2] & 0xFF));
        break;
    case 0x06:
        if (al == 0xFF) {
            c->flags &= ~(uint16_t)F_ZF;
            if (!con_poll()) c->flags |= F_ZF;
        } else if (al != 0) {
            if (con_poll()) c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)con_getc());
            else c->r[0] = (uint16_t)(c->r[0] & 0xFF00);
        }
        break;
    case 0x07: case 0x08: {
        char ch = con_getc();
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)ch);
        break; }
    case 0x09: {
        /* 打印 DS:DX 起以 '$' 结尾的字符串 */
        uint32_t a = lin(c, c->ds, c->r[2]);
        for (int i = 0; i < 4096; i++) {
            uint8_t ch = rd8(a + i);
            if (ch == '$') break;
            con_putc((char)ch);
        }
        break; }
    case 0x0A: {
        uint32_t a = lin(c, c->ds, c->r[2]);
        int max = rd8(a);
        char buf[256];
        con_readline(buf, max > 254 ? 254 : max, 1);
        int n = (int)strlen(buf);
        wr8(a + 1, (uint8_t)n);
        for (int i = 0; i < n; i++) wr8(a + 2 + i, (uint8_t)buf[i]);
        wr8(a + 2 + n, 0x0D);
        break; }
    case 0x0B:
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (con_poll() ? 0xFF : 0x00));
        break;
    case 0x0C:
        c->r[0] = (uint16_t)(c->r[0] & 0xFF00);
        break;
    case 0x19:
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (dos_boot_drive - 'A'));
        break;
    case 0x1A:
        g_dta_off = c->r[2];
        g_dta_seg = c->ds;
        break;
    case 0x25: break;                     /* 设置中断向量：忽略（由解释器统一挂钩） */
    case 0x2A: {
        int y, mo, d, h, mi, s;
        rtc_datetime(&y, &mo, &d, &h, &mi, &s);
        /* 计算星期：0=周日 */
        int wd = (int)(((uint32_t)0) + ((uint32_t)((y - 1970) * 365 + (y - 1969) / 4) % 7));
        (void)wd;
        c->r[1] = (uint16_t)(y - 1980);
        c->r[2] = (uint16_t)((mo << 8) | d);
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | 0);
        break; }
    case 0x2C: {
        int y, mo, d, h, mi, s;
        rtc_datetime(&y, &mo, &d, &h, &mi, &s);
        c->r[1] = (uint16_t)((h << 8) | mi);
        c->r[2] = (uint16_t)((s << 8) | (s / 100));
        break; }
    case 0x30:
        c->r[0] = 0x0004;                  /* MS-DOS 4.00 */
        c->r[3] = 0;
        break;
    case 0x33: break;
    case 0x35: break;
    case 0x36: {
        uint32_t tc, fc; uint16_t spc;
        fat_stats(&tc, &fc, &spc);
        c->r[0] = spc;                     /* AX = 每簇扇区数 */
        c->r[1] = (uint16_t)fc;            /* BX = 可用簇数 */
        c->r[2] = 512;                     /* CX = 每扇区字节数 */
        c->r[3] = (uint16_t)tc;            /* DX = 总簇数 */
        break; }
    case 0x39:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-dos_mkdir(p1) & 0xFF));
        c->flags &= ~(uint16_t)F_CF;
        if (c->r[0] & 0xFF) c->flags |= F_CF;
        break;
    case 0x3A:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-dos_rmdir(p1) & 0xFF));
        c->flags &= ~(uint16_t)F_CF;
        if (c->r[0] & 0xFF) c->flags |= F_CF;
        break;
    case 0x3B:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        {
            int r = dos_chdir(p1);
            c->flags &= ~(uint16_t)F_CF;
            c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (r ? (uint8_t)(-r) : 0));
            if (r) c->flags |= F_CF;
        }
        break;
    case 0x3C:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        {
            int h = dos_creat(p1, ATTR_ARC);
            c->flags &= ~(uint16_t)F_CF;
            if (h < 0) { c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-h)); c->flags |= F_CF; }
            else c->r[0] = (uint16_t)h;
        }
        break;
    case 0x3D:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        {
            int mode = (al & 3) == 0 ? 0 : ((al & 3) == 1 ? 1 : 2);
            int h = dos_open(p1, mode);
            c->flags &= ~(uint16_t)F_CF;
            if (h < 0) { c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-h)); c->flags |= F_CF; }
            else c->r[0] = (uint16_t)h;
        }
        break;
    case 0x3E: {
        int r = dos_close(c->r[3]);
        c->flags &= ~(uint16_t)F_CF;
        if (r) { c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-r)); c->flags |= F_CF; }
        break; }
    case 0x3F: {
        int n = dos_read(c->r[3], vmem + lin(c, c->ds, c->r[2]), c->r[1]);
        c->flags &= ~(uint16_t)F_CF;
        if (n < 0) { c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-n)); c->flags |= F_CF; }
        else c->r[0] = (uint16_t)n;
        break; }
    case 0x40: {
        int n = dos_write(c->r[3], vmem + lin(c, c->ds, c->r[2]), c->r[1]);
        c->flags &= ~(uint16_t)F_CF;
        if (n < 0) { c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (uint8_t)(-n)); c->flags |= F_CF; }
        else c->r[0] = (uint16_t)n;
        break; }
    case 0x41:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        {
            int r = dos_delete(p1);
            c->flags &= ~(uint16_t)F_CF;
            c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (r ? (uint8_t)(-r) : 0));
            if (r) c->flags |= F_CF;
        }
        break;
    case 0x42: {
        long r = dos_seek(c->r[3], (long)(int32_t)(((uint32_t)c->r[1] << 16) | c->r[2]), al);
        c->flags &= ~(uint16_t)F_CF;
        if (r < 0) { c->r[0] = 0x0006; c->flags |= F_CF; }
        else { c->r[0] = (uint16_t)(r & 0xFFFF); c->r[2] = (uint16_t)(r >> 16); }
        break; }
    case 0x43:
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        if (al == 0) {
            int attr = 0; int r = dos_attrib(p1, &attr);
            c->r[1] = (uint16_t)attr;
            c->flags &= ~(uint16_t)F_CF;
            if (r) { c->r[0] = 0x02; c->flags |= F_CF; }
        }
        break;
    case 0x44:
        if (al == 0) { c->r[2] = 0x0080; c->r[0] &= 0xFF00; }
        else if (al == 1) { c->r[0] &= 0xFF00; }
        break;
    case 0x45: c->r[0] = (uint16_t)(c->r[3]); break;
    case 0x47:
        {
            char full[160];
            snprintf(full, sizeof full, "%s", dos_cwd);
            uint32_t a = lin(c, c->ds, c->r[6]);
            for (int i = 0;; i++) { wr8(a + i, full[i] ? (uint8_t)full[i] : 0); if (!full[i]) break; }
            c->r[0] = 0x0000;
        }
        break;
    case 0x48: c->r[0] = 0x0008; c->flags |= F_CF; break;   /* 内存分配失败（由 v86 统一管理） */
    case 0x49: c->r[0] = 0; break;
    case 0x4A: c->r[0] = 0; break;
    case 0x4B: {
        /* EXEC: DS:DX = 程序名，ES:BX = 参数块 */
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        char args[128]; args[0] = 0;
        uint32_t pb = lin(c, c->es, c->r[3]);
        uint16_t cmd_off = rd16(pb + 2), cmd_seg = rd16(pb + 4);
        if (cmd_seg) {
            char raw[128];
            guest_str(c, cmd_seg, cmd_off, raw, sizeof raw);
            /* 第一个字节是长度 */
            int n = (int)(uint8_t)raw[0];
            memcpy(args, raw + 1, (size_t)(n > 126 ? 126 : n));
            args[n > 126 ? 126 : n] = 0;
        }
        int r = spawn(c, p1, args);
        c->flags &= ~(uint16_t)F_CF;
        if (r) { c->r[0] = 0x0002; c->flags |= F_CF; }
        break; }
    case 0x4C:
        c->exitcode = (int)(c->r[0] & 0xFF);
        c->halted = 1;
        break;
    case 0x4E: {
        guest_str(c, c->ds, c->r[2], p1, sizeof p1);
        dos_find_init(p1, &g_fctx);
        g_dta_seg = c->ds;
        g_find_active = 1;
        FENT e;
        int r = dos_find_next(&g_fctx, &e, name83);
        c->flags &= ~(uint16_t)F_CF;
        if (r) { c->r[0] = 0x0012; c->flags |= F_CF; }
        else {
            build_dta(c, &e, name83);
            c->r[0] = 0;
            /* DTA[0x1E] 名字返回 */
            uint32_t dba = lin(c, g_dta_seg, g_dta_off);
            char raw[11]; memset(raw, ' ', 11);
            int k = 0;
            for (const char *p = name83; *p && *p != '.' && k < 8; p++) raw[k++] = *p;
            const char *dot = name83; while (*dot && *dot != '.') dot++;
            if (*dot == '.') { k = 8; for (const char *p = dot + 1; *p && k < 11; p++) raw[k++] = *p; }
            memcpy(vmem + dba + 0x1E, raw, 11);
        }
        break; }
    case 0x4F: {
        FENT e;
        int r = g_find_active ? dos_find_next(&g_fctx, &e, name83) : 1;
        c->flags &= ~(uint16_t)F_CF;
        if (r) { c->r[0] = 0x0012; c->flags |= F_CF; }
        else {
            build_dta(c, &e, name83);
            uint32_t dba = lin(c, g_dta_seg, g_dta_off);
            char raw[11]; memset(raw, ' ', 11);
            int k = 0;
            for (const char *p = name83; *p && *p != '.' && k < 8; p++) raw[k++] = *p;
            const char *dot = name83; while (*dot && *dot != '.') dot++;
            if (*dot == '.') { k = 8; for (const char *p = dot + 1; *p && k < 11; p++) raw[k++] = *p; }
            memcpy(vmem + dba + 0x1E, raw, 11);
            c->r[0] = 0;
        }
        break; }
    case 0x56:
        guest_str(c, c->ds, c->r[1], p1, sizeof p1);
        guest_str(c, c->es, c->r[7], p2, sizeof p2);
        {
            int r = dos_rename(p1, p2);
            c->flags &= ~(uint16_t)F_CF;
            c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (r ? (uint8_t)(-r) : 0));
            if (r) c->flags |= F_CF;
        }
        break;
    case 0x57:
        c->r[1] = 0; c->r[2] = 0;
        c->flags &= ~(uint16_t)F_CF;
        break;
    default:
        c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | 0);
        c->flags &= ~(uint16_t)F_CF;
        break;
    }
}

/* ---------------- 解释器主循环 ---------------- */
static int run_loop(CPU *c, uint32_t max_inst)
{
    while (!c->halted && max_inst--) {
        uint8_t op = fetch8(c);
        seg_override = -1;
        rep_mode = 0;

    prefix:
        switch (op) {
        case 0x26: seg_override = 0; op = fetch8(c); goto prefix;
        case 0x2E: seg_override = 1; op = fetch8(c); goto prefix;
        case 0x36: seg_override = 2; op = fetch8(c); goto prefix;
        case 0x3E: seg_override = 3; op = fetch8(c); goto prefix;
        case 0xF0: op = fetch8(c); goto prefix;
        case 0xF2: rep_mode = 2; op = fetch8(c); goto prefix;
        case 0xF3: rep_mode = 1; op = fetch8(c); goto prefix;
        case 0x90: break;
        case 0xF4: c->halted = 1; break;
        case 0xFA: c->flags &= ~(uint16_t)F_IF; break;
        case 0xFB: c->flags |= F_IF; break;
        case 0xFC: c->flags &= ~(uint16_t)F_DF; break;
        case 0xFD: c->flags |= F_DF; break;
        case 0xF8: c->flags &= ~(uint16_t)F_CF; break;
        case 0xF9: c->flags |= F_CF; break;
        case 0xF5: c->flags ^= F_CF; break;   /* cmc */

        case 0x06: push16(c, c->es); break;
        case 0x07: c->es = pop16(c); break;
        case 0x0E: push16(c, c->cs); break;
        case 0x16: push16(c, c->ss); break;
        case 0x17: c->ss = pop16(c); break;
        case 0x1E: push16(c, c->ds); break;
        case 0x1F: c->ds = pop16(c); break;

        case 0x40: case 0x41: case 0x42: case 0x43:
        case 0x44: case 0x45: case 0x46: case 0x47:
        case 0x48: case 0x49: case 0x4A: case 0x4B:
        case 0x4C: case 0x4D: case 0x4E: case 0x4F: {
            int r = op & 7;
            uint16_t v;
            if (op & 8) { v = (uint16_t)(c->r[r] - 1); c->flags = (c->flags & ~(uint16_t)F_OF) | ((v == 0x7FFF) ? F_OF : 0); }
            else { v = (uint16_t)(c->r[r] + 1); c->flags = (c->flags & ~(uint16_t)F_OF) | ((v == 0x8000) ? F_OF : 0); }
            c->r[r] = v;
            set_szp16(c, v);
            break; }

        case 0x50: case 0x51: case 0x52: case 0x53:
        case 0x54: case 0x55: case 0x56: case 0x57:
            push16(c, c->r[op & 7]); break;
        case 0x58: case 0x59: case 0x5A: case 0x5B:
        case 0x5C: case 0x5D: case 0x5E: case 0x5F:
            c->r[op & 7] = pop16(c); break;

        case 0x60: {   /* pusha */
            uint16_t sp0 = c->r[4];
            push16(c, c->r[0]); push16(c, c->r[1]); push16(c, c->r[2]); push16(c, c->r[3]);
            push16(c, sp0); push16(c, c->r[5]); push16(c, c->r[6]); push16(c, c->r[7]);
            break; }
        case 0x61: {   /* popa */
            c->r[7] = pop16(c); c->r[6] = pop16(c); c->r[5] = pop16(c);
            (void)pop16(c);
            c->r[3] = pop16(c); c->r[2] = pop16(c); c->r[1] = pop16(c); c->r[0] = pop16(c);
            break; }
        case 0x68: push16(c, fetch16(c)); break;
        case 0x6A: push16(c, (uint16_t)(int16_t)(int8_t)fetch8(c)); break;
        case 0x69: {   /* imul r16,r/m16,imm16 */
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint16_t a = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
            uint16_t b = fetch16(c);
            c->r[reg] = (uint16_t)(a * b);
            break; }

        case 0x70: case 0x71: case 0x72: case 0x73:
        case 0x74: case 0x75: case 0x76: case 0x77:
        case 0x78: case 0x79: case 0x7A: case 0x7B:
        case 0x7C: case 0x7D: case 0x7E: case 0x7F: {
            int8_t rel = (int8_t)fetch8(c);
            int cond = 0;
            switch (op & 0x0F) {
            case 0x0: cond = c->flags & F_OF; break;
            case 0x1: cond = !(c->flags & F_OF); break;
            case 0x2: cond = c->flags & F_CF; break;
            case 0x3: cond = !(c->flags & F_CF); break;
            case 0x4: cond = c->flags & F_ZF; break;
            case 0x5: cond = !(c->flags & F_ZF); break;
            case 0x6: cond = (c->flags & F_CF) || (c->flags & F_ZF); break;
            case 0x7: cond = !((c->flags & F_CF) || (c->flags & F_ZF)); break;
            case 0x8: cond = c->flags & F_SF; break;
            case 0x9: cond = !(c->flags & F_SF); break;
            case 0xA: cond = c->flags & F_PF; break;
            case 0xB: cond = !(c->flags & F_PF); break;
            case 0xC: cond = (!!(c->flags & F_SF)) != (!!(c->flags & F_OF)); break;
            case 0xD: cond = (!!(c->flags & F_SF)) == (!!(c->flags & F_OF)); break;
            case 0xE: cond = (c->flags & F_ZF) || ((!!(c->flags & F_SF)) != (!!(c->flags & F_OF))); break;
            default:  cond = !(c->flags & F_ZF) && ((!!(c->flags & F_SF)) == (!!(c->flags & F_OF))); break;
            }
            if (cond) c->ip = (uint16_t)(c->ip + rel);
            break; }

        case 0x80: case 0x81: case 0x82: case 0x83: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0x81) {
                uint16_t imm = fetch16(c);
                uint16_t a = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                uint16_t r = alu16(c, reg, a, imm, c->flags);
                if (reg != OP_CMP) { if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r); }
            } else {
                uint8_t imm = fetch8(c);
                if (op == 0x83) imm = (uint8_t)(int8_t)imm;
                uint8_t a = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                uint8_t r = alu8(c, reg, a, imm, (uint8_t)(c->flags & F_CF));
                if (reg != OP_CMP) { if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r); }
            }
            break; }

        case 0x84: case 0x85: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0x85) {
                uint16_t b = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                set_szp16(c, (uint16_t)(c->r[reg] & b));
                c->flags &= ~(uint16_t)(F_CF | F_OF);
            } else {
                uint8_t b = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                set_szp8(c, (uint8_t)(g8(c, reg) & b));
                c->flags &= ~(uint16_t)(F_CF | F_OF);
            }
            break; }

        case 0x86: case 0x87: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0x87) {
                uint16_t a = c->r[reg], b = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                c->r[reg] = b;
                if (isreg) c->r[rm] = a; else wr16(lin(c, seg, ea), a);
            } else {
                uint8_t a = g8(c, reg), b = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                s8(c, reg, b);
                if (isreg) s8(c, rm, a); else wr8(lin(c, seg, ea), a);
            }
            break; }

        case 0x88: case 0x89: case 0x8A: case 0x8B: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0x89) { if (isreg) c->r[rm] = c->r[reg]; else wr16(lin(c, seg, ea), c->r[reg]); }
            else if (op == 0x8B) { c->r[reg] = isreg ? c->r[rm] : rd16(lin(c, seg, ea)); }
            else if (op == 0x88) { if (isreg) s8(c, rm, g8(c, reg)); else wr8(lin(c, seg, ea), g8(c, reg)); }
            else { s8(c, reg, isreg ? g8(c, rm) : rd8(lin(c, seg, ea))); }
            break; }

        case 0x8C: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint16_t v = (reg == 0) ? c->es : (reg == 1) ? c->cs : (reg == 2) ? c->ss : c->ds;
            if (isreg) c->r[rm] = v; else wr16(lin(c, seg, ea), v);
            break; }
        case 0x8E: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
            if (reg == 0) c->es = v; else if (reg == 2) c->ss = v; else if (reg == 3) c->ds = v;
            break; }
        case 0x8D: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg;
            uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            c->r[reg] = ea;
            break; }
        case 0x8F: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint16_t v = pop16(c);
            if (isreg) c->r[rm] = v; else wr16(lin(c, seg, ea), v);
            break; }
        case 0x91: case 0x92: case 0x93: case 0x94: case 0x95: case 0x96: case 0x97: {
            uint16_t t = c->r[0]; c->r[0] = c->r[op & 7]; c->r[op & 7] = t;
            break; }
        case 0x98: c->r[0] = (uint16_t)(int16_t)(int8_t)(c->r[0] & 0xFF); break;
        case 0x99: c->r[2] = (c->r[0] & 0x8000) ? 0xFFFF : 0x0000; break;
        case 0x9A: {   /* call far */
            uint16_t off = fetch16(c); uint16_t seg = fetch16(c);
            push16(c, c->cs); push16(c, c->ip);
            c->cs = seg; c->ip = off;
            break; }
        case 0x9B: break;
        case 0x9C: push16(c, c->flags | 0xF002); break;
        case 0x9D: c->flags = (uint16_t)(pop16(c) & 0x0FD5) | 0x0002; break;
        case 0x9E: c->flags = (uint16_t)((c->flags & 0xFF00) | (c->r[0] & 0xD5) | 0x02); break;
        case 0x9F: c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | (c->flags & 0xD5) | 0x02); break;
        case 0xC3: c->ip = pop16(c); break;
        case 0xC2: { uint16_t n = fetch16(c); c->ip = pop16(c); c->r[4] += n; break; }
        case 0xCB: { uint16_t off = pop16(c); uint16_t seg = pop16(c); c->ip = off; c->cs = seg; break; }
        case 0xCA: { uint16_t n = fetch16(c); uint16_t off = pop16(c); uint16_t seg = pop16(c); c->ip = off; c->cs = seg; c->r[4] += n; break; }
        case 0xC4: case 0xC5: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            c->r[reg] = rd16(lin(c, seg, ea));
            uint16_t s = rd16(lin(c, seg, (uint16_t)(ea + 2)));
            if (op == 0xC4) c->es = s; else c->ds = s;
            break; }
        case 0xC6: case 0xC7: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0xC7) { uint16_t v = fetch16(c); if (isreg) c->r[rm] = v; else wr16(lin(c, seg, ea), v); }
            else { uint8_t v = fetch8(c); if (isreg) s8(c, rm, v); else wr8(lin(c, seg, ea), v); }
            break; }
        case 0xC8: { uint16_t n = fetch16(c); uint8_t lvl = fetch8(c); push16(c, c->r[5]); c->r[5] = c->r[4]; c->r[4] -= n; (void)lvl; break; }
        case 0xC9: c->r[4] = c->r[5]; c->r[5] = pop16(c); break;
        case 0xCC: { push16(c, c->flags); push16(c, c->cs); push16(c, c->ip); c->halted = 1; break; }
        case 0xCE: if (c->flags & F_OF) { /* into */ push16(c, c->flags); push16(c, c->cs); push16(c, c->ip); c->halted = 1; } break;
        case 0xCF: { c->ip = pop16(c); c->cs = pop16(c); c->flags = pop16(c); break; }

        case 0xCD: {
            uint8_t n = fetch8(c);
            if (n == 0x21) int21(c);
            else if (n == 0x20) c->halted = 1;
            else if (n == 0x10) int10(c);
            else if (n == 0x16) int16(c);
            else if (n == 0x1A) int1a(c);
            else if (n == 0x27 || n == 0x28) c->halted = 1;
            break; }

        case 0xD0: case 0xD1: case 0xD2: case 0xD3: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint8_t cnt = (op & 1) ? (uint8_t)(c->r[1] & 0xFF) : 1;
            if (op & 1) { /* 16 bit */
                uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                uint16_t r = v;
                if (cnt) {
                    switch (reg) {
                    case 0: r = (uint16_t)(v << cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v << (cnt - 1)) & 0x8000 ? F_CF : 0); break;
                    case 1: r = (uint16_t)(v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v >> (cnt - 1)) & 1 ? F_CF : 0); break;
                    case 2: r = (uint16_t)((int16_t)v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v >> (cnt - 1)) & 1 ? F_CF : 0); break;
                    case 3: r = (uint16_t)((v << cnt) | (v >> (16 - cnt))); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 1) ? F_CF : 0); break;
                    case 4: case 6: c->flags = (c->flags & ~(uint16_t)(F_CF | F_OF)) | ((v & 0x8000) ? (F_CF | F_OF) : 0); break;
                    case 5: r = (uint16_t)((v >> cnt) | (v << (16 - cnt))); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 0x8000) ? F_CF : 0); break;
                    case 7: { /* sar */
                        r = (uint16_t)((int16_t)v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 0x8000) ? F_CF : 0); break; }
                    default: break;
                    }
                    set_szp16(c, r);
                }
                if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r);
            } else {
                uint8_t v = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                uint8_t r = v;
                if (cnt) {
                    switch (reg) {
                    case 0: r = (uint8_t)(v << cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v << (cnt - 1)) & 0x80 ? F_CF : 0); break;
                    case 1: r = (uint8_t)(v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v >> (cnt - 1)) & 1 ? F_CF : 0); break;
                    case 2: r = (uint8_t)((int8_t)v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((v >> (cnt - 1)) & 1 ? F_CF : 0); break;
                    case 3: r = (uint8_t)((v << cnt) | (v >> (8 - cnt))); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 1) ? F_CF : 0); break;
                    case 4: case 6: c->flags = (c->flags & ~(uint16_t)(F_CF | F_OF)) | ((v & 0x80) ? (F_CF | F_OF) : 0); break;
                    case 5: r = (uint8_t)((v >> cnt) | (v << (8 - cnt))); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 0x80) ? F_CF : 0); break;
                    case 7: r = (uint8_t)((int8_t)v >> cnt); c->flags = (c->flags & ~(uint16_t)F_CF) | ((r & 0x80) ? F_CF : 0); break;
                    default: break;
                    }
                }
                set_szp8(c, r);
                if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r);
            }
            break; }

        case 0xC0: case 0xC1: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint8_t cnt = fetch8(c);
            if (op == 0xC1) {
                uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                uint16_t r = v;
                if (cnt) switch (reg) {
                case 0: r = (uint16_t)(v << cnt); break;
                case 1: r = (uint16_t)(v >> cnt); break;
                case 2: r = (uint16_t)((int16_t)v >> cnt); break;
                case 4: case 6: break;
                case 5: r = (uint16_t)((v >> cnt) | (v << (16 - cnt))); break;
                default: r = v; break;
                }
                set_szp16(c, r);
                if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r);
            } else {
                uint8_t v = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                uint8_t r = v;
                if (cnt) switch (reg) {
                case 0: r = (uint8_t)(v << cnt); break;
                case 1: r = (uint8_t)(v >> cnt); break;
                case 2: r = (uint8_t)((int8_t)v >> cnt); break;
                case 4: case 6: break;
                case 5: r = (uint8_t)((v >> cnt) | (v << (8 - cnt))); break;
                default: r = v; break;
                }
                set_szp8(c, r);
                if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r);
            }
            break; }

        case 0xD4: { uint8_t b = fetch8(c); if (b) { c->r[0] = (uint16_t)(((c->r[0] & 0xFF) / b) | (((c->r[0] & 0xFF) % b) << 8)); set_szp8(c, c->r[0] & 0xFF); } break; }
        case 0xD5: { uint8_t b = fetch8(c); c->r[0] = (uint16_t)((c->r[0] & 0xFF) + ((c->r[0] >> 8) * b)); set_szp8(c, c->r[0] & 0xFF); break; }
        case 0xD7: { uint16_t a = lin(c, c->ds, (uint16_t)(c->r[3] + (c->r[0] & 0xFF))); c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | rd8(a)); break; }
        case 0xD8: case 0xD9: case 0xDA: case 0xDB: case 0xDC: case 0xDD: case 0xDE: case 0xDF: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            if (mod != 3) { int isreg; uint16_t seg; ea_of(c, mod, rm, &isreg, &seg); }
            break; }

        case 0xE0: { int8_t rel = (int8_t)fetch8(c); c->r[1]--; if (c->r[1] && !(c->flags & F_ZF)) c->ip = (uint16_t)(c->ip + rel); break; }
        case 0xE1: { int8_t rel = (int8_t)fetch8(c); c->r[1]--; if (c->r[1] && (c->flags & F_ZF)) c->ip = (uint16_t)(c->ip + rel); break; }
        case 0xE2: { int8_t rel = (int8_t)fetch8(c); c->r[1]--; if (c->r[1]) c->ip = (uint16_t)(c->ip + rel); break; }
        case 0xE3: { int8_t rel = (int8_t)fetch8(c); if (!c->r[1]) c->ip = (uint16_t)(c->ip + rel); break; }
        case 0xE8: { uint16_t rel = fetch16(c); push16(c, c->ip); c->ip = (uint16_t)(c->ip + (int16_t)rel); break; }
        case 0xE9: { uint16_t rel = fetch16(c); c->ip = (uint16_t)(c->ip + (int16_t)rel); break; }
        case 0xEA: { uint16_t off = fetch16(c); uint16_t seg = fetch16(c); c->ip = off; c->cs = seg; break; }
        case 0xEB: { int8_t rel = (int8_t)fetch8(c); c->ip = (uint16_t)(c->ip + rel); break; }

        case 0xF6: case 0xF7: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (op == 0xF7) {
                uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                switch (reg) {
                case 0: { uint16_t imm = fetch16(c); set_szp16(c, (uint16_t)(v & imm)); c->flags &= ~(uint16_t)(F_CF | F_OF); break; }
                case 2: { uint16_t r = (uint16_t)~v; set_szp16(c, r); if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r); break; }
                case 3: { uint16_t r = (uint16_t)(0 - v); c->flags = (c->flags & ~(uint16_t)F_CF) | (v ? F_CF : 0); set_szp16(c, r); if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r); break; }
                case 4: {
                    uint32_t p = (uint32_t)c->r[0] * v; c->r[0] = (uint16_t)(p & 0xFFFF); c->r[2] = (uint16_t)(p >> 16);
                    c->flags = (c->flags & ~(uint16_t)(F_CF | F_OF)) | ((c->r[2] != 0) ? (F_CF | F_OF) : 0);
                    break; }
                case 5: {
                    int32_t p = (int32_t)(int16_t)c->r[0] * (int32_t)(int16_t)v; c->r[0] = (uint16_t)(p & 0xFFFF); c->r[2] = (uint16_t)(p >> 16);
                    c->flags = (c->flags & ~(uint16_t)(F_CF | F_OF)) | ((p > 32767 || p < -32768) ? (F_CF | F_OF) : 0);
                    break; }
                case 6: {
                    if (!v) { c->halted = 1; break; }
                    uint32_t num = ((uint32_t)c->r[2] << 16) | c->r[0];
                    c->r[0] = (uint16_t)(num / v); c->r[2] = (uint16_t)(num % v);
                    break; }
                case 7: {
                    if (!v) { c->halted = 1; break; }
                    int32_t num = (int32_t)(((uint32_t)c->r[2] << 16) | c->r[0]);
                    c->r[0] = (uint16_t)((num / (int16_t)v) & 0xFFFF); c->r[2] = (uint16_t)((num % (int16_t)v) & 0xFFFF);
                    break; }
                default: break;
                }
            } else {
                uint8_t v = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                switch (reg) {
                case 0: { uint8_t imm = fetch8(c); set_szp8(c, (uint8_t)(v & imm)); c->flags &= ~(uint16_t)(F_CF | F_OF); break; }
                case 2: { uint8_t r = (uint8_t)~v; set_szp8(c, r); if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r); break; }
                case 3: { uint8_t r = (uint8_t)(0 - v); c->flags = (c->flags & ~(uint16_t)F_CF) | (v ? F_CF : 0); set_szp8(c, r); if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r); break; }
                case 4: { uint16_t p = (uint16_t)((c->r[0] & 0xFF) * v); c->r[0] = p; break; }
                case 6: {
                    if (!v) { c->halted = 1; break; }
                    uint16_t num = c->r[0];
                    c->r[0] = (uint16_t)(((num / v) & 0xFF) | (((num % v) & 0xFF) << 8));
                    break; }
                default: break;
                }
            }
            break; }

        case 0xFE: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            uint8_t v = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
            uint8_t r = (reg & 1) ? (uint8_t)(v - 1) : (uint8_t)(v + 1);
            set_szp8(c, r);
            if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r);
            break; }
        case 0xFF: {
            int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
            int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
            if (reg == 2 || reg == 3) {   /* call/jmp near */
                uint16_t target = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                if (reg == 2) push16(c, c->ip);
                c->ip = target;
            } else if (reg == 4 || reg == 5) {   /* jmp/call far */
                uint16_t off = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                uint16_t sg = rd16(lin(c, seg, (uint16_t)(ea + 2)));
                if (reg == 3 - 0) { }
                c->ip = off; c->cs = sg;
            } else if (reg == 6) {
                uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea)); push16(c, v);
            } else {  /* inc/dec r/m16 */
                uint16_t v = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                uint16_t r = (reg & 1) ? (uint16_t)(v - 1) : (uint16_t)(v + 1);
                set_szp16(c, r);
                if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r);
            }
            break; }

        case 0xA0: case 0xA1: case 0xA2: case 0xA3: {
            uint16_t a = fetch16(c);
            uint16_t seg = (seg_override == 0) ? c->es : (seg_override == 2) ? c->ss : (seg_override == 1) ? c->cs : c->ds;
            if (op == 0xA0) c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | rd8(lin(c, seg, a)));
            else if (op == 0xA1) c->r[0] = rd16(lin(c, seg, a));
            else if (op == 0xA2) wr8(lin(c, seg, a), (uint8_t)(c->r[0] & 0xFF));
            else wr16(lin(c, seg, a), c->r[0]);
            break; }
        case 0xA8: set_szp8(c, (uint8_t)((c->r[0] & 0xFF) & fetch8(c))); c->flags &= ~(uint16_t)(F_CF | F_OF); break;
        case 0xA9: set_szp16(c, (uint16_t)(c->r[0] & fetch16(c))); c->flags &= ~(uint16_t)(F_CF | F_OF); break;

        case 0xA4: case 0xA5: case 0xA6: case 0xA7:
        case 0xAA: case 0xAB: case 0xAC: case 0xAD:
        case 0xAE: case 0xAF: {
            int width = (op & 1) ? 2 : 1;
            int dir = (c->flags & F_DF) ? -1 : 1;
            uint16_t sseg = (seg_override == 0) ? c->es : c->ds;
            int limit = rep_mode ? c->r[1] : 1;
            int is_cmp = (op == 0xA6 || op == 0xA7 || op == 0xAE || op == 0xAF);
            for (int i = 0; i < limit; i++) {
                switch (op) {
                case 0xA4: case 0xA5:
                    if (width == 1) wr8(lin(c, c->es, c->r[7]), rd8(lin(c, sseg, c->r[6])));
                    else wr16(lin(c, c->es, c->r[7]), rd16(lin(c, sseg, c->r[6])));
                    c->r[6] = (uint16_t)(c->r[6] + dir * width);
                    c->r[7] = (uint16_t)(c->r[7] + dir * width);
                    break;
                case 0xA6: case 0xA7: {
                    uint16_t a = (width == 1) ? rd8(lin(c, sseg, c->r[6])) : rd16(lin(c, sseg, c->r[6]));
                    uint16_t b = (width == 1) ? rd8(lin(c, c->es, c->r[7])) : rd16(lin(c, c->es, c->r[7]));
                    if (width == 1) alu8(c, OP_CMP, (uint8_t)a, (uint8_t)b, 0);
                    else alu16(c, OP_CMP, a, b, 0);
                    c->r[6] = (uint16_t)(c->r[6] + dir * width);
                    c->r[7] = (uint16_t)(c->r[7] + dir * width);
                    break; }
                case 0xAA: case 0xAB:
                    if (width == 1) wr8(lin(c, c->es, c->r[7]), (uint8_t)(c->r[0] & 0xFF));
                    else wr16(lin(c, c->es, c->r[7]), c->r[0]);
                    c->r[7] = (uint16_t)(c->r[7] + dir * width);
                    break;
                case 0xAC: case 0xAD:
                    if (width == 1) c->r[0] = (uint16_t)((c->r[0] & 0xFF00) | rd8(lin(c, sseg, c->r[6])));
                    else c->r[0] = rd16(lin(c, sseg, c->r[6]));
                    c->r[6] = (uint16_t)(c->r[6] + dir * width);
                    break;
                default: {   /* scas */
                    uint16_t b = (width == 1) ? rd8(lin(c, c->es, c->r[7])) : rd16(lin(c, c->es, c->r[7]));
                    if (width == 1) alu8(c, OP_CMP, (uint8_t)(c->r[0] & 0xFF), (uint8_t)b, 0);
                    else alu16(c, OP_CMP, c->r[0], b, 0);
                    c->r[7] = (uint16_t)(c->r[7] + dir * width);
                    break; }
                }
                if (rep_mode) c->r[1]--;
                if (rep_mode && is_cmp) {
                    int zf = (c->flags & F_ZF) != 0;
                    if (rep_mode == 1 && !zf) break;      /* repe: ZF=0 退出 */
                    if (rep_mode == 2 && zf) break;       /* repne: ZF=1 退出 */
                }
                if (rep_mode && c->r[1] == 0) break;
            }
            break; }

        case 0xB0: case 0xB1: case 0xB2: case 0xB3:
        case 0xB4: case 0xB5: case 0xB6: case 0xB7:
            s8(c, op & 7, fetch8(c)); break;
        case 0xB8: case 0xB9: case 0xBA: case 0xBB:
        case 0xBC: case 0xBD: case 0xBE: case 0xBF:
            c->r[op & 7] = fetch16(c); break;

        default:
            if (1) {   /* 0x00-0x3F 已在上面的 case 处理，这里只剩 ALU 组 */
                int wid = op & 1;
                int opn = (op >> 3) & 7;
                int form = op & 7;
                switch (form) {
                case 0: case 1: { /* r/m, r */
                    int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
                    int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
                    if (wid) {
                        uint16_t a = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                        uint16_t r = alu16(c, opn, a, c->r[reg], (uint16_t)(c->flags & F_CF));
                        if (opn != OP_CMP) { if (isreg) c->r[rm] = r; else wr16(lin(c, seg, ea), r); }
                    } else {
                        uint8_t a = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                        uint8_t r = alu8(c, opn, a, g8(c, reg), (uint8_t)(c->flags & F_CF));
                        if (opn != OP_CMP) { if (isreg) s8(c, rm, r); else wr8(lin(c, seg, ea), r); }
                    }
                    break; }
                case 2: case 3: { /* r, r/m */
                    int mod, reg, rm; modrm_byte(c, &mod, &reg, &rm);
                    int isreg; uint16_t seg; uint16_t ea = ea_of(c, mod, rm, &isreg, &seg);
                    if (wid) {
                        uint16_t b = isreg ? c->r[rm] : rd16(lin(c, seg, ea));
                        uint16_t r = alu16(c, opn, c->r[reg], b, (uint16_t)(c->flags & F_CF));
                        if (opn != OP_CMP) c->r[reg] = r;
                    } else {
                        uint8_t b = isreg ? g8(c, rm) : rd8(lin(c, seg, ea));
                        uint8_t r = alu8(c, opn, g8(c, reg), b, (uint8_t)(c->flags & F_CF));
                        if (opn != OP_CMP) s8(c, reg, r);
                    }
                    break; }
                case 4: { /* al, imm8 */
                    uint8_t r = alu8(c, opn, (uint8_t)(c->r[0] & 0xFF), fetch8(c), (uint8_t)(c->flags & F_CF));
                    if (opn != OP_CMP) s8(c, 0, r);
                    break; }
                case 5: { /* ax, imm16 */
                    uint16_t r = alu16(c, opn, c->r[0], fetch16(c), (uint16_t)(c->flags & F_CF));
                    if (opn != OP_CMP) c->r[0] = r;
                    break; }
                default: break;
                }
                break;
            }
            /* 未实现指令：跳过，避免死锁 */
            #ifdef V86_TRACE_UNKNOWN
            printf("[v86] unknown opcode %02x at %04x:%04x\n", op, c->cs, (uint16_t)(c->ip - 1));
            #endif
            break;
        }
    }
    return c->exitcode;
}

/* ---------------- 对外接口 ---------------- */
static CPU main_cpu;
static int v86_ready;

void v86_init(void)
{
    memset(vmem, 0, MEMSZ);
    memset(&main_cpu, 0, sizeof main_cpu);
    main_cpu.flags = 0x0202;
    v86_ready = 1;
}

int v86_run_file(const char *path, const char *args, int *exitcode)
{
    if (!v86_ready) v86_init();
    CPU c;
    memset(&c, 0, sizeof c);
    c.depth = 0;
    c.flags = 0x0202;
    if (load_com(&c, path, args ? args : "", 0x1000)) return -1;
    cur = &c;
    run_loop(&c, 40000000);
    cur = &main_cpu;
    if (exitcode) *exitcode = c.exitcode;
    return 0;
}

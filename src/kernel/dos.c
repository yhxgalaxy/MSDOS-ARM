/*
 * dos.c —— MS-DOS 4.0 内核服务层（ARM 原生实现）
 *
 * 对应关系：
 *   DOS/HANDLE.ASM  -> 句柄表 fh[]、dos_open/dos_close
 *   DOS/FILE.ASM    -> dos_read/write/seek
 *   DOS/CREATE.ASM  -> dos_creat
 *   DOS/DELETE.ASM  -> dos_delete
 *   DOS/DIR.ASM     -> dos_mkdir/dos_rmdir/dos_stat
 *   DOS/ISEARCH.ASM -> dos_find_init/dos_find_next (含通配符)
 *   DOS/EXEC.ASM    -> 由 v86.c 的 EXEC 实现
 */
#include "dos.h"

typedef struct {
    int      used;
    char     path[128];
    FENT     e;
    uint8_t *buf;
    uint32_t size;
    uint32_t pos;
    uint32_t cap;
    int      dirty;
    int      mode;
} FH;

static FH fh[DOS_MAXFH];
char dos_cwd[128];
char dos_boot_drive = 'C';

int dos_init(void)
{
    for (int i = 0; i < DOS_MAXFH; i++) fh[i].used = 0;
    dos_cwd[0] = 0;
    return 0;
}

char *dos_fullpath(const char *in, char *out, int outsz)
{
    char work[160];
    int abs = 0;
    if (!in) in = "";
    if (in[0] && in[1] == ':') in += 2;
    if (in[0] == '\\' || in[0] == '/') { abs = 1; in++; }
    if (abs || !dos_cwd[0]) snprintf(work, sizeof work, "%s", in);
    else {
        int cl = (int)strlen(dos_cwd);
        /* 已经是相对当前目录的完整路径（防止重复拼接） */
        if (strncmp(in, dos_cwd, (size_t)cl) == 0 && (in[cl] == '\\' || in[cl] == 0))
            snprintf(work, sizeof work, "%s", in);
        else
            snprintf(work, sizeof work, "%s\\%s", dos_cwd, in);
    }
    fat_normalize(work, out, outsz);
    return out;
}

/* ---------------- 句柄 ---------------- */
static int alloc_fh(void)
{
    for (int i = 5; i < DOS_MAXFH; i++) if (!fh[i].used) return i;
    return -1;
}

int dos_open(const char *path, int mode)
{
    char full[160];
    FENT e;
    dos_fullpath(path, full, sizeof full);
    if (fat_resolve(full, &e)) return -2;          /* 文件不存在 */
    if (e.attr & ATTR_DIR) return -5;              /* 是目录 */
    int h = alloc_fh();
    if (h < 0) return -4;
    FH *f = &fh[h];
    memset(f->buf, 0, 0);
    f->cap = DOS_MAXFILE;
    f->buf = kmalloc(f->cap);
    if (!f->buf) return -8;
    memset(f->buf, 0, f->cap);
    f->size = e.size > DOS_MAXFILE ? DOS_MAXFILE : e.size;
    if (f->size) {
        uint32_t got = 0;
        fat_read_at(&e, f->buf, 0, f->size, &got);
        f->size = got;
    }
    f->e = e;
    f->pos = 0;
    f->dirty = 0;
    f->mode = mode;
    f->used = 1;
    strncpy(f->path, full, sizeof f->path - 1);
    return h;
}

int dos_creat(const char *path, int attr)
{
    char full[160];
    FENT e;
    dos_fullpath(path, full, sizeof full);
    if (fat_resolve(full, &e) == 0 && !(e.attr & ATTR_DIR)) {
        /* 覆盖：删除后重建 */
        fat_delete(full);
    } else if (fat_resolve(full, &e) == 0 && (e.attr & ATTR_DIR)) {
        return -5;
    }
    if (fat_create(full, (uint8_t)(attr ? attr : ATTR_ARC), &e)) return -2;
    int h = alloc_fh();
    if (h < 0) return -4;
    FH *f = &fh[h];
    f->cap = DOS_MAXFILE;
    f->buf = kmalloc(f->cap);
    if (!f->buf) return -8;
    memset(f->buf, 0, f->cap);
    f->size = 0; f->pos = 0; f->dirty = 0; f->mode = 2;
    f->e = e; f->used = 1;
    strncpy(f->path, full, sizeof f->path - 1);
    return h;
}

int dos_close(int h)
{
    if (h < 5 || h >= DOS_MAXFH || !fh[h].used) return -6;
    FH *f = &fh[h];
    if (f->dirty) {
        if (fat_write_file(f->path, f->buf, f->size)) { f->used = 0; return -1; }
    }
    f->used = 0;
    return 0;
}

int dos_read(int h, void *buf, int n)
{
    if (h >= 0 && h <= 2) return 0;
    if (h < 5 || h >= DOS_MAXFH || !fh[h].used) return -6;
    FH *f = &fh[h];
    if (f->pos >= f->size) return 0;
    uint32_t avail = f->size - f->pos;
    if ((uint32_t)n > avail) n = (int)avail;
    memcpy(buf, f->buf + f->pos, (size_t)n);
    f->pos += (uint32_t)n;
    return n;
}

int dos_write(int h, const void *buf, int n)
{
    if (h == 1 || h == 2) {                     /* 控制台 */
        const char *s = buf;
        int i;
        for (i = 0; i < n; i++) con_putc(s[i]);
        return n;
    }
    if (h < 5 || h >= DOS_MAXFH || !fh[h].used) return -6;
    FH *f = &fh[h];
    if (f->mode == 0) return -5;
    if (f->pos + (uint32_t)n > f->cap) {
        uint32_t newcap = f->cap;
        while (newcap < f->pos + (uint32_t)n) newcap *= 2;
        if (newcap > DOS_MAXFILE) return -8;
        uint8_t *nb = kmalloc(newcap);
        if (!nb) return -8;
        memcpy(nb, f->buf, f->size);
        f->buf = nb; f->cap = newcap;
    }
    memcpy(f->buf + f->pos, buf, (size_t)n);
    f->pos += (uint32_t)n;
    if (f->pos > f->size) f->size = f->pos;
    f->dirty = 1;
    return n;
}

long dos_seek(int h, long off, int whence)
{
    if (h < 5 || h >= DOS_MAXFH || !fh[h].used) return -6;
    FH *f = &fh[h];
    long base = 0;
    if (whence == 1) base = (long)f->pos;
    else if (whence == 2) base = (long)f->size;
    long np = base + off;
    if (np < 0) return -1;
    f->pos = (uint32_t)np;
    return np;
}

int dos_delete(const char *path)
{
    char full[160];
    dos_fullpath(path, full, sizeof full);
    FENT e;
    if (fat_resolve(full, &e)) return -2;
    if (e.attr & ATTR_DIR) return -5;
    return fat_delete(full) == 0 ? 0 : -1;
}

int dos_mkdir(const char *path)
{
    char full[160];
    dos_fullpath(path, full, sizeof full);
    return fat_mkdir(full) == 0 ? 0 : -3;
}

int dos_rmdir(const char *path)
{
    char full[160];
    dos_fullpath(path, full, sizeof full);
    int r = fat_rmdir(full);
    if (r == -2) return -5;      /* 目录非空 */
    if (r == -3) return -2;
    return r == 0 ? 0 : -1;
}

int dos_rename(const char *o, const char *n)
{
    char fo[160], fn[160];
    dos_fullpath(o, fo, sizeof fo);
    /* 新名字若没有路径部分，则与旧路径同目录 */
    if (!strchr(n, '\\') && !strchr(n, '/') && !(n[0] && n[1] == ':')) {
        char parent[160]; char leaf[32];
        fat_path_parent(fo, parent, leaf);
        if (parent[0]) snprintf(fn, sizeof fn, "%s\\%s", parent, n);
        else snprintf(fn, sizeof fn, "%s", n);
    } else {
        dos_fullpath(n, fn, sizeof fn);
    }
    return fat_rename(fo, fn) == 0 ? 0 : -2;
}

int dos_attrib(const char *path, int *attr)
{
    char full[160];
    FENT e;
    dos_fullpath(path, full, sizeof full);
    if (fat_resolve(full, &e)) return -2;
    *attr = e.attr;
    return 0;
}

/* 归一化路径：折叠 "." 与 ".." */
static void norm_path(char *p)
{
    char tmp[160];
    int o = 0;
    char *s = p;
    while (*s) {
        while (*s == '\\') s++;
        if (!*s) break;
        char *e = s;
        while (*e && *e != '\\') e++;
        int len = (int)(e - s);
        if (len == 1 && s[0] == '.') { /* skip */ }
        else if (len == 2 && s[0] == '.' && s[1] == '.') {
            while (o > 0 && tmp[o - 1] != '\\') o--;
            if (o > 0) o--;                 /* 去掉分隔符 */
        } else {
            if (o) tmp[o++] = '\\';
            for (int i = 0; i < len && o < 158; i++) tmp[o++] = s[i];
        }
        s = e;
    }
    tmp[o] = 0;
    strcpy(p, tmp);
}

int dos_chdir(const char *path)
{
    char full[160];
    dos_fullpath(path, full, sizeof full);
    FENT e;
    if (!full[0]) { dos_cwd[0] = 0; return 0; }
    if (fat_resolve(full, &e)) return -2;
    if (!(e.attr & ATTR_DIR)) return -3;
    norm_path(full);
    strncpy(dos_cwd, full, sizeof dos_cwd - 1);
    return 0;
}

int dos_stat(const char *path, FENT *e)
{
    char full[160];
    dos_fullpath(path, full, sizeof full);
    return fat_resolve(full, e) == 0 ? 0 : -2;
}

/* ---------------- 通配符 ---------------- */
/* 把 "NAME.EXT" 形态填成 8+3 的空格填充形式 */
static void fmt83(const char *s, char out[11])
{
    memset(out, ' ', 11);
    int i = 0;
    while (*s && *s != '.' && i < 8) {
        char c = *s++;
        if (c >= 'a' && c <= 'z') c -= 32;
        out[i++] = c;
    }
    while (*s && *s != '.') s++;
    if (*s == '.') {
        s++;
        int j = 8;
        while (*s && j < 11) {
            char c = *s++;
            if (c >= 'a' && c <= 'z') c -= 32;
            out[j++] = c;
        }
    }
}

int dos_wildmatch(const char *pat, const char *name)
{
    char p[11], n[11];
    fmt83(pat, p);
    fmt83(name, n);
    for (int seg = 0; seg < 2; seg++) {
        int base = seg ? 8 : 0, len = seg ? 3 : 8;
        int has_star = 0;
        for (int i = 0; i < len; i++) if (p[base + i] == '*') { has_star = 1; break; }
        if (seg == 1) {
            /* 扩展名为空（如 "DIRNAME"）等价于 "*" */
            int all_blank = 1;
            for (int i = 0; i < 3; i++) if (p[8 + i] != ' ') all_blank = 0;
            if (all_blank) has_star = 1;
        }
        if (has_star) continue;
        for (int i = 0; i < len; i++) {
            if (p[base + i] == '?') {
                if (n[base + i] == ' ') return 0;
                continue;
            }
            if (p[base + i] != n[base + i]) return 0;
        }
    }
    return 1;
}

static void build83(const char *leaf, char *out)
{
    char raw[11];
    fmt83(leaf, raw);
    int k = 0;
    for (int a = 0; a < 8; a++) if (raw[a] != ' ') out[k++] = raw[a];
    int he = 0;
    for (int a = 8; a < 11; a++) if (raw[a] != ' ') he = 1;
    if (he) {
        out[k++] = '.';
        for (int a = 8; a < 11; a++) if (raw[a] != ' ') out[k++] = raw[a];
    }
    out[k] = 0;
}

static void ent_to_83(const FENT *e, char *name83)
{
    char raw[11];
    fmt83(e->name, raw);
    int k = 0;
    for (int a = 0; a < 8; a++) if (raw[a] != ' ') name83[k++] = raw[a];
    int he = 0;
    for (int a = 8; a < 11; a++) if (raw[a] != ' ') he = 1;
    if (he) {
        name83[k++] = '.';
        for (int a = 8; a < 11; a++) if (raw[a] != ' ') name83[k++] = raw[a];
    }
    name83[k] = 0;
}

int dos_find_init(const char *pattern, FCTX *c)
{
    char full[160];
    char parent[160], leaf[32];
    dos_fullpath(pattern, full, sizeof full);
    fat_path_parent(full, parent, leaf);
    strncpy(c->dir, parent, sizeof c->dir - 1);
    build83(leaf, c->pat);
    c->idx = 0;
    return 0;
}

int dos_find_next(FCTX *c, FENT *e, char *name83)
{
    while (1) {
        int r = fat_listdir(c->dir, c->idx, e);
        if (r) return -2;                 /* 没有更多 */
        c->idx++;
        char n83[16];
        ent_to_83(e, n83);
        int m = dos_wildmatch(c->pat, n83);
        if (m) {
            if (name83) strcpy(name83, n83);
            return 0;
        }
    }
}

const char *dos_errstr(int code)
{
    switch (code) {
    case -1: return "General failure";
    case -2: return "File not found";
    case -3: return "Path not found";
    case -4: return "Too many open files";
    case -5: return "Access denied";
    case -6: return "Invalid handle";
    case -8: return "Insufficient memory";
    default: return "Unknown error";
    }
}

/*
 * fat.c —— FAT12/FAT16 文件系统驱动
 * 结构对应 MS-DOS 4.0 源码：
 *   DOS/FAT.ASM      -> FAT 表读取/写入、簇链分配 (fat_get/fat_set/clus_alloc)
 *   DOS/ALLOC.ASM    -> 空间分配策略
 *   DOS/DIR.ASM      -> 目录项扫描与查找 (dir_find)
 *   DOS/ISEARCH.ASM  -> 通配符匹配 (fat_listdir / match)
 *   DOS/CREATE.ASM   -> 创建目录项 (fat_create)
 */
#include "fat.h"

struct dent32 {
    uint8_t  name[11];
    uint8_t  attr;
    uint8_t  ntres;
    uint8_t  ctenth;
    uint16_t ctime, cdate;
    uint16_t adate;
    uint16_t hip;
    uint16_t wtime, wdate;
    uint16_t start;
    uint32_t size;
} __attribute__((packed));

typedef struct {
    uint16_t bps;
    uint8_t  spc;
    uint16_t rsvd;
    uint8_t  nfats;
    uint16_t rootents;
    uint32_t totsec;
    uint16_t fatsz;
    uint32_t rootdir_sec;
    uint32_t rootdir_secs;
    uint32_t data_sec;
    uint32_t clusters;
    int      type;        /* 12 / 16 */
    uint8_t *fat;
    uint32_t fat_bytes;
    uint16_t root_start;
} FS;

static FS fs;
static int mounted;
static uint8_t secbuf[512] __attribute__((aligned(16)));
static uint8_t secbuf2[512] __attribute__((aligned(16)));

static void fat_writeback_sector(uint32_t fat_sector)
{
    uint8_t *p = fs.fat + fat_sector * 512;
    blk_write(fs.rsvd + fat_sector, p, 1);
    if (fs.nfats > 1)
        blk_write(fs.rsvd + fs.fatsz + fat_sector, p, 1);
}

uint32_t fat_get(uint16_t n)
{
    if (n >= fs.clusters + 2) return 0x0FFFFFFF;
    if (fs.type == 16) {
        uint32_t o = (uint32_t)n * 2;
        return *(uint16_t *)(fs.fat + o);
    } else {
        uint32_t o = n + (n >> 1);
        uint32_t v = (uint32_t)fs.fat[o] | ((uint32_t)fs.fat[o + 1] << 8);
        return (n & 1) ? (v >> 4) : (v & 0xFFF);
    }
}

static void fat_set(uint16_t n, uint32_t val)
{
    if (fs.type == 16) {
        uint32_t o = (uint32_t)n * 2;
        *(uint16_t *)(fs.fat + o) = (uint16_t)val;
        fat_writeback_sector(o / 512);
    } else {
        uint32_t o = n + (n >> 1);
        uint8_t *p = fs.fat + o;
        if (n & 1) {
            p[0] = (uint8_t)((p[0] & 0x0F) | ((val & 0x0F) << 4));
            p[1] = (uint8_t)(val >> 4);
        } else {
            p[0] = (uint8_t)((p[0] & 0xF0) | (val & 0x0F));
            p[1] = (uint8_t)((val >> 4) & 0xFF);
        }
        fat_writeback_sector(o / 512);
        if ((o / 512) != ((o + 1) / 512)) fat_writeback_sector((o + 1) / 512);
    }
}

static inline uint32_t clus_lba(uint16_t c)
{
    return fs.data_sec + (uint32_t)(c - 2) * fs.spc;
}

int fat_mounted(void) { return mounted; }

int fat_mount(void)
{
    if (blk_read(0, secbuf, 1)) { printf("[fat] boot sector read failed\n"); return -1; }
    uint16_t bps = *(uint16_t *)(secbuf + 11);
    uint8_t  spc = secbuf[13];
    uint16_t rsvd = *(uint16_t *)(secbuf + 14);
    uint8_t  nfats = secbuf[16];
    uint16_t rootents = *(uint16_t *)(secbuf + 17);
    uint16_t tot16 = *(uint16_t *)(secbuf + 19);
    uint16_t fatsz = *(uint16_t *)(secbuf + 22);
    uint32_t tot32 = *(uint32_t *)(secbuf + 32);

    if (bps != 512 || spc == 0 || fatsz == 0 || nfats == 0) {
        printf("[fat] unsupported BPB (bps=%u spc=%u fatsz=%u nfats=%u)\n", bps, spc, fatsz, nfats);
        return -1;
    }
    fs.bps = bps; fs.spc = spc; fs.rsvd = rsvd; fs.nfats = nfats;
    fs.rootents = rootents;
    fs.totsec = tot32 ? tot32 : tot16;
    fs.fatsz = fatsz;
    fs.rootdir_sec = rsvd + (uint32_t)nfats * fatsz;
    fs.rootdir_secs = (uint32_t)(rootents * 32 + 511) / 512;
    fs.data_sec = fs.rootdir_sec + fs.rootdir_secs;
    fs.clusters = (fs.totsec - fs.data_sec) / spc;
    fs.type = (fs.clusters < 4085) ? 12 : 16;
    fs.root_start = 0;
    fs.fat_bytes = (uint32_t)fatsz * 512;
    fs.fat = kmalloc(fs.fat_bytes);
    if (!fs.fat) return -1;
    if (blk_read(rsvd, fs.fat, fatsz)) { printf("[fat] FAT read failed\n"); return -1; }

    mounted = 1;
    printf("[fat] FAT%d  %lu sectors, %u sec/cluster, %lu clusters, root %u entries\n",
           fs.type, (unsigned long)fs.totsec, spc, (unsigned long)fs.clusters, rootents);
    return 0;
}

void fat_stats(uint32_t *total_clusters, uint32_t *free_clusters, uint16_t *spc)
{
    uint32_t freec = 0;
    for (uint32_t i = 2; i < fs.clusters + 2; i++) if (fat_get((uint16_t)i) == 0) freec++;
    *total_clusters = fs.clusters; *free_clusters = freec; *spc = fs.spc;
}

static uint16_t clus_alloc(void)
{
    for (uint32_t i = 2; i < fs.clusters + 2; i++) {
        if (fat_get((uint16_t)i) == 0) {
            fat_set((uint16_t)i, 0xFFFF);
            /* 清零 */
            uint8_t z[512];
            memset(z, 0, 512);
            for (uint8_t s = 0; s < fs.spc; s++) blk_write(clus_lba((uint16_t)i) + s, z, 1);
            return (uint16_t)i;
        }
    }
    return 0;
}

static void clus_free_chain(uint16_t start)
{
    uint16_t c = start;
    int guard = 0;
    while (c >= 2 && c < 0xFFF0 && guard++ < 20000) {
        uint16_t next = (uint16_t)fat_get(c);
        fat_set(c, 0);
        c = next;
    }
}

/* ---- 目录项定位 ---- */
/* 目录线性第 idx 项所在扇区号；返回 0 表示失败，*off 返回项内偏移 */
static int dir_entry_lba(uint16_t dir_clus, uint16_t idx, uint32_t *lba, uint32_t *off)
{
    uint16_t per_sec = 16;
    uint32_t sec_index = idx / per_sec;
    *off = (uint32_t)(idx % per_sec) * 32;
    if (dir_clus == 0) {
        if (sec_index >= fs.rootdir_secs) return -1;
        *lba = fs.rootdir_sec + sec_index;
        return 0;
    }
    uint16_t c = dir_clus;
    for (uint32_t i = 0; i < sec_index; i++) {
        c = (uint16_t)fat_get(c);
        if (c < 2 || c >= 0xFFF0) return -1;
    }
    *lba = clus_lba(c);
    return 0;
}

static int dir_read(uint16_t dir_clus, uint16_t idx, struct dent32 *de)
{
    uint32_t lba, off;
    if (dir_entry_lba(dir_clus, idx, &lba, &off)) return -1;
    if (blk_read(lba, secbuf, 1)) return -1;
    memcpy(de, secbuf + off, 32);
    return 0;
}

static int dir_write(uint16_t dir_clus, uint16_t idx, struct dent32 *de)
{
    uint32_t lba, off;
    if (dir_entry_lba(dir_clus, idx, &lba, &off)) return -1;
    if (blk_read(lba, secbuf, 1)) return -1;
    memcpy(secbuf + off, de, 32);
    return blk_write(lba, secbuf, 1);
}

static uint16_t dir_slots(uint16_t dir_clus)
{
    if (dir_clus == 0) return (uint16_t)(fs.rootdir_secs * 16);
    uint16_t c = dir_clus, n = 0;
    int guard = 0;
    while (c >= 2 && c < 0xFFF0 && guard++ < 20000) { n += fs.spc * 16; c = (uint16_t)fat_get(c); }
    return n;
}

/* ---- 名字/路径 ---- */
static void split83(const char *leaf, char *name11)
{
    memset(name11, ' ', 11);
    int i = 0;
    while (*leaf && *leaf != '.' && i < 8) {
        char c = *leaf++;
        if (c >= 'a' && c <= 'z') c -= 32;
        name11[i++] = c;
    }
    while (*leaf && *leaf != '.') leaf++;
    if (*leaf == '.') {
        leaf++;
        int j = 0;
        while (*leaf && j < 3) {
            char c = *leaf++;
            if (c >= 'a' && c <= 'z') c -= 32;
            name11[8 + j++] = c;
        }
    }
}

void fat_normalize(const char *in, char *out, int outsz)
{
    int i = 0;
    /* 去掉盘符 */
    if (in[0] && in[1] == ':') in += 2;
    while (*in == '\\' || *in == '/') in++;
    while (*in && i < outsz - 1) {
        char c = *in++;
        if (c == '/') c = '\\';
        if (c >= 'a' && c <= 'z') c -= 32;
        out[i++] = c;
    }
    out[i] = 0;
}

/* 在指定目录中按 8.3 名查找；找到返回 0 */
static int dir_find(uint16_t dir_clus, const char *name11, struct dent32 *de, uint16_t *idx_out)
{
    uint16_t slots = dir_slots(dir_clus);
    for (uint16_t i = 0; i < slots; i++) {
        struct dent32 d;
        if (dir_read(dir_clus, i, &d)) break;
        if (d.name[0] == 0) break;
        if (d.name[0] == 0xE5) continue;
        if ((d.attr & 0x3F) == ATTR_VOL || d.attr == 0x0F) continue;
        if (memcmp(d.name, name11, 11) == 0) {
            if (de) *de = d;
            if (idx_out) *idx_out = i;
            return 0;
        }
    }
    return -1;
}

int fat_resolve(const char *path, FENT *e)
{
    char norm[128];
    fat_normalize(path, norm, sizeof norm);
    uint16_t cur = 0;
    struct dent32 de;
    int found_any = 0;
    uint16_t found_dir_clus = 0, found_idx = 0;

    if (!norm[0]) return -1;           /* 不接受空路径 */

    char comp[16];
    int ci = 0;
    for (int i = 0; ; i++) {
        char c = norm[i];
        if (c == '\\' || c == 0) {
            comp[ci] = 0;
            if (ci) {
                if (!strcmp(comp, ".")) { /* skip */ }
                else if (!strcmp(comp, "..")) {
                    if (cur != 0) {
                        char dots[11];
                        memset(dots, ' ', 11);
                        dots[0] = '.'; dots[1] = '.';
                        uint16_t idx;
                        if (dir_find(cur, dots, &de, &idx) == 0) cur = de.start;
                        else cur = 0;
                    }
                } else {
                    char n11[11];
                    split83(comp, n11);
                    uint16_t idx;
                    if (dir_find(cur, n11, &de, &idx)) return -1;
                    found_dir_clus = cur;
                    found_idx = idx;
                    cur = de.start;
                    found_any = 1;
                }
                ci = 0;
            }
            if (c == 0) break;
            continue;
        }
        if (ci < 15) comp[ci++] = c;
    }
    if (!found_any) return -1;

    /* 组装名字 */
    memset(e, 0, sizeof *e);
    int k = 0;
    for (int i = 0; i < 8; i++) if (de.name[i] != ' ') e->name[k++] = de.name[i];
    int has_ext = 0;
    for (int i = 8; i < 11; i++) if (de.name[i] != ' ') has_ext = 1;
    if (has_ext) {
        e->name[k++] = '.';
        for (int i = 8; i < 11; i++) if (de.name[i] != ' ') e->name[k++] = de.name[i];
    }
    e->name[k] = 0;
    e->attr = de.attr;
    e->cluster = de.start;
    e->size = de.size;
    e->wtime = de.wtime;
    e->wdate = de.wdate;
    e->dir_clus = found_dir_clus;
    e->dir_idx = found_idx;
    e->loc = 1;
    return 0;
}

/* 解析目录路径（父目录）+ 叶子名 */
void fat_path_parent(const char *path, char *parent, char *leaf)
{
    char norm[128];
    fat_normalize(path, norm, sizeof norm);
    int last = -1;
    for (int i = 0; norm[i]; i++) if (norm[i] == '\\') last = i;
    if (last < 0) { parent[0] = 0; strcpy(leaf, norm); }
    else {
        memcpy(parent, norm, last); parent[last] = 0;
        strcpy(leaf, norm + last + 1);
    }
    /* 去掉结尾反斜杠 */
    int l = (int)strlen(parent);
    while (l > 0 && parent[l - 1] == '\\') parent[--l] = 0;
}

/* 解析到目录的簇号（根 = 0） */
static int resolve_dir_clus(const char *path, uint16_t *out)
{
    char norm[128];
    fat_normalize(path, norm, sizeof norm);
    if (!norm[0]) { *out = 0; return 0; }
    FENT e;
    if (fat_resolve(path, &e)) return -1;
    if (!(e.attr & ATTR_DIR)) return -1;
    *out = e.cluster;
    return 0;
}

static int alloc_slot(uint16_t dir_clus, uint16_t *idx_out)
{
    uint16_t slots = dir_slots(dir_clus);
    for (uint16_t i = 0; i < slots; i++) {
        struct dent32 d;
        if (dir_read(dir_clus, i, &d)) break;
        if (d.name[0] == 0 || d.name[0] == 0xE5) { *idx_out = i; return 0; }
    }
    return -1;
}

static void fat_datetime(uint16_t *fdate, uint16_t *ftime)
{
    int y, mo, d, h, mi, s;
    rtc_datetime(&y, &mo, &d, &h, &mi, &s);
    *fdate = (uint16_t)(((y - 1980) << 9) | (mo << 5) | d);
    *ftime = (uint16_t)((h << 11) | (mi << 5) | (s / 2));
}

int fat_create(const char *path, uint8_t attr, FENT *out)
{
    char parent[128], leaf[32];
    fat_path_parent(path, parent, leaf);
    uint16_t pclus;
    if (resolve_dir_clus(parent, &pclus)) return -1;
    char n11[11];
    split83(leaf, n11);
    if (n11[0] == ' ') return -1;
    struct dent32 exist;
    if (dir_find(pclus, n11, &exist, 0) == 0) return -1;

    uint16_t idx;
    if (alloc_slot(pclus, &idx)) return -1;

    struct dent32 d;
    memset(&d, 0, sizeof d);
    memcpy(d.name, n11, 11);
    d.attr = attr;
    uint16_t dt, tm;
    fat_datetime(&dt, &tm);
    d.cdate = dt; d.wdate = dt; d.adate = dt;
    d.ctime = tm; d.wtime = tm;
    d.start = 0;
    d.size = 0;
    if (dir_write(pclus, idx, &d)) return -1;

    if (out) {
        memset(out, 0, sizeof *out);
        int k = 0;
        for (int i = 0; i < 8; i++) if (d.name[i] != ' ') out->name[k++] = d.name[i];
        int he = 0;
        for (int i = 8; i < 11; i++) if (d.name[i] != ' ') he = 1;
        if (he) { out->name[k++] = '.'; for (int i = 8; i < 11; i++) if (d.name[i] != ' ') out->name[k++] = d.name[i]; }
        out->name[k] = 0;
        out->attr = attr;
        out->cluster = 0;
        out->size = 0;
        out->dir_clus = pclus;
        out->dir_idx = idx;
        out->loc = 1;
        out->wdate = dt; out->wtime = tm;
    }
    return 0;
}

int fat_mkdir(const char *path)
{
    FENT e;
    if (fat_create(path, ATTR_DIR, &e)) return -1;
    char parent[128], leaf[32];
    fat_path_parent(path, parent, leaf);
    uint16_t pclus;
    if (resolve_dir_clus(parent, &pclus)) return -1;
    char n11[11]; split83(leaf, n11);
    struct dent32 d;
    uint16_t idx;
    if (dir_find(pclus, n11, &d, &idx)) return -1;
    uint16_t cl = clus_alloc();
    if (!cl) return -1;
    d.start = cl;
    d.size = 0;
    if (dir_write(pclus, idx, &d)) return -1;

    /* 写入 "." 与 ".." */
    struct dent32 dot, dotdot;
    memset(&dot, 0, sizeof dot); memset(&dotdot, 0, sizeof dotdot);
    memset(dot.name, ' ', 11); memset(dotdot.name, ' ', 11);
    dot.name[0] = '.'; dot.attr = ATTR_DIR; dot.start = cl;
    dotdot.name[0] = '.'; dotdot.name[1] = '.'; dotdot.attr = ATTR_DIR; dotdot.start = pclus;
    uint16_t dt, tm; fat_datetime(&dt, &tm);
    dot.cdate = dot.wdate = dot.adate = dt; dot.ctime = dot.wtime = tm;
    dotdot.cdate = dotdot.wdate = dotdot.adate = dt; dotdot.ctime = dotdot.wtime = tm;
    uint32_t lba = clus_lba(cl);
    if (blk_read(lba, secbuf, 1)) return -1;
    memset(secbuf, 0, 512);
    memcpy(secbuf, &dot, 32);
    memcpy(secbuf + 32, &dotdot, 32);
    return blk_write(lba, secbuf, 1);
}

int fat_rmdir(const char *path)
{
    FENT e;
    if (fat_resolve(path, &e)) return -1;
    if (!(e.attr & ATTR_DIR)) return -3;
    char parent[128], leaf[32];
    fat_path_parent(path, parent, leaf);
    uint16_t pclus; if (resolve_dir_clus(parent, &pclus)) return -1;
    /* 目录必须为空（除 . 和 ..） */
    uint16_t slots = dir_slots(e.cluster);
    for (uint16_t i = 2; i < slots; i++) {
        struct dent32 d;
        if (dir_read(e.cluster, i, &d)) break;
        if (d.name[0] == 0) break;
        if (d.name[0] == 0xE5 || d.attr == 0x0F) continue;
        return -2;
    }
    char n11[11]; split83(leaf, n11);
    struct dent32 d; uint16_t idx;
    if (dir_find(pclus, n11, &d, &idx)) return -1;
    clus_free_chain(d.start);
    d.name[0] = 0xE5;
    return dir_write(pclus, idx, &d);
}

int fat_delete(const char *path)
{
    FENT e;
    if (fat_resolve(path, &e)) return -1;
    char parent[128], leaf[32];
    fat_path_parent(path, parent, leaf);
    uint16_t pclus; if (resolve_dir_clus(parent, &pclus)) return -1;
    char n11[11]; split83(leaf, n11);
    struct dent32 d; uint16_t idx;
    if (dir_find(pclus, n11, &d, &idx)) return -1;
    if (d.attr & ATTR_RO) return -2;
    if (d.start) clus_free_chain(d.start);
    d.name[0] = 0xE5;
    return dir_write(pclus, idx, &d);
}

int fat_rename(const char *oldp, const char *newp)
{
    FENT e;
    if (fat_resolve(oldp, &e)) return -1;
    char parent[128], leaf[32];
    fat_path_parent(oldp, parent, leaf);
    uint16_t pclus; if (resolve_dir_clus(parent, &pclus)) return -1;
    char n11[11]; split83(leaf, n11);
    struct dent32 d; uint16_t idx;
    if (dir_find(pclus, n11, &d, &idx)) return -1;
    char nleaf[32]; char nparent[128];
    fat_path_parent(newp, nparent, nleaf);
    char n11b[11]; split83(nleaf, n11b);
    if (n11b[0] == ' ') return -1;
    memcpy(d.name, n11b, 11);
    return dir_write(pclus, idx, &d);
}

/* ---- 读写 ---- */
int fat_read_at(FENT *e, void *buf, uint32_t off, uint32_t len, uint32_t *got)
{
    uint32_t done = 0;
    uint8_t *out = buf;
    if (off >= e->size) { if (got) *got = 0; return 0; }
    if (off + len > e->size) len = e->size - off;
    uint16_t c = e->cluster;
    uint32_t skip = off / (fs.spc * 512);
    while (skip-- && c >= 2 && c < 0xFFF0) c = (uint16_t)fat_get(c);
    uint32_t in_cluster = off % (fs.spc * 512);
    while (done < len && c >= 2 && c < 0xFFF0) {
        uint32_t lba = clus_lba(c);
        uint8_t tmp[512];
        for (uint8_t s = 0; s < fs.spc && done < len; s++) {
            if (blk_read(lba + s, tmp, 1)) break;
            uint32_t chunk = 512 - in_cluster;
            if (chunk > len - done) chunk = len - done;
            memcpy(out + done, tmp + in_cluster, chunk);
            done += chunk;
            in_cluster = 0;
        }
        c = (uint16_t)fat_get(c);
    }
    if (got) *got = done;
    return 0;
}

/* 在目录项 e 所在位置更新大小 */
static int update_size(FENT *e, uint32_t size)
{
    struct dent32 d;
    char n11[11];
    if (!e->loc) return 0;
    if (dir_read(e->dir_clus, e->dir_idx, &d)) return -1;
    split83(e->name, n11);
    if (memcmp(d.name, n11, 11)) return 0;
    d.size = size;
    uint16_t dt, tm; fat_datetime(&dt, &tm);
    d.wdate = dt; d.wtime = tm; d.adate = dt;
    return dir_write(e->dir_clus, e->dir_idx, &d);
}

int fat_truncate(FENT *e, uint32_t size)
{
    if (size == 0) {
        if (e->cluster) clus_free_chain(e->cluster);
        e->cluster = 0; e->size = 0;
        return update_size(e, 0);
    }
    return -1;   /* 仅支持截断到 0 */
}

int fat_write_at(FENT *e, const void *buf, uint32_t off, uint32_t len)
{
    const uint8_t *in = buf;
    if (off + len > 0x00FFFFFF) return -1;
    /* 确保起始簇 */
    if (!e->cluster) {
        e->cluster = clus_alloc();
        if (!e->cluster) return -1;
        /* 把新簇号写回目录项 */
        struct dent32 d;
        if (e->loc) {
            if (dir_read(e->dir_clus, e->dir_idx, &d) == 0) {
                d.start = e->cluster;
                dir_write(e->dir_clus, e->dir_idx, &d);
            }
        }
    }
    /* 走到目标簇，必要时追加 */
    uint16_t c = e->cluster;
    uint32_t need_clusters = (off + len + fs.spc * 512 - 1) / (fs.spc * 512);
    uint32_t have = 0;
    { uint16_t t = c; while (t >= 2 && t < 0xFFF0) { have++; t = (uint16_t)fat_get(t); } }
    while (have < need_clusters) {
        uint16_t n = clus_alloc();
        if (!n) return -1;
        /* 找到链尾 */
        uint16_t t = c;
        while (fat_get(t) >= 2 && fat_get(t) < 0xFFF0) t = (uint16_t)fat_get(t);
        fat_set(t, n);
        have++;
    }
    uint32_t skip = off / (fs.spc * 512);
    while (skip--) c = (uint16_t)fat_get(c);
    uint32_t in_cluster = off % (fs.spc * 512);
    uint32_t done = 0;
    while (done < len && c >= 2 && c < 0xFFF0) {
        uint32_t lba = clus_lba(c);
        for (uint8_t s = 0; s < fs.spc && done < len; s++) {
            uint32_t pos = in_cluster;
            uint32_t chunk = 512 - pos;
            if (chunk > len - done) chunk = len - done;
            if (pos || chunk < 512) {
                if (blk_read(lba + s, secbuf, 1)) return -1;
                memcpy(secbuf + pos, in + done, chunk);
                if (blk_write(lba + s, secbuf, 1)) return -1;
            } else {
                if (blk_write(lba + s, in + done, 1)) return -1;
            }
            done += chunk;
            in_cluster = 0;
        }
        c = (uint16_t)fat_get(c);
    }
    if (off + done > e->size) e->size = off + done;
    update_size(e, e->size);
    return 0;
}

int fat_read_file(const char *path, void *buf, uint32_t max, uint32_t *got)
{
    FENT e;
    if (fat_resolve(path, &e)) return -1;
    if (e.attr & ATTR_DIR) return -2;
    return fat_read_at(&e, buf, 0, max, got);
}

int fat_write_file(const char *path, const void *buf, uint32_t size)
{
    FENT e;
    if (fat_resolve(path, &e)) {
        if (fat_create(path, ATTR_ARC, &e)) return -1;
    }
    if (fat_truncate(&e, 0)) return -1;
    if (size == 0) return 0;
    return fat_write_at(&e, buf, 0, size);
}

/* ---- 枚举 ---- */
int fat_listdir(const char *path, int index, FENT *out)
{
    uint16_t dclus;
    char norm[128];
    fat_normalize(path, norm, sizeof norm);
    if (norm[0] == 0) dclus = 0;
    else if (resolve_dir_clus(path, &dclus)) return -1;

    uint16_t slots = dir_slots(dclus);
    int seen = 0;
    for (uint16_t i = 0; i < slots; i++) {
        struct dent32 d;
        int rc = dir_read(dclus, i, &d);
        if (rc) break;
        if (d.name[0] == 0) break;
        if (d.name[0] == 0xE5) continue;
        if (d.attr == 0x0F) continue;
        if ((d.attr & 0x3F) == ATTR_VOL) continue;
        if (d.name[0] == '.' && (d.name[1] == ' ' || d.name[1] == '.')) continue;
        if (seen++ < index) continue;
        memset(out, 0, sizeof *out);
        int k = 0;
        for (int j = 0; j < 8; j++) if (d.name[j] != ' ') out->name[k++] = d.name[j];
        int he = 0;
        for (int j = 8; j < 11; j++) if (d.name[j] != ' ') he = 1;
        if (he) { out->name[k++] = '.'; for (int j = 8; j < 11; j++) if (d.name[j] != ' ') out->name[k++] = d.name[j]; }
        out->name[k] = 0;
        out->attr = d.attr;
        out->cluster = d.start;
        out->size = d.size;
        out->wtime = d.wtime; out->wdate = d.wdate;
        out->dir_clus = dclus; out->dir_idx = i;
        return 0;
    }
    return 1;
}

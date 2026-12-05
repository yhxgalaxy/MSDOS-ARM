#ifndef FAT_H
#define FAT_H
#include "klib.h"

#define ATTR_RO   0x01
#define ATTR_HID  0x02
#define ATTR_SYS  0x04
#define ATTR_VOL  0x08
#define ATTR_DIR  0x10
#define ATTR_ARC  0x20

typedef struct {
    char     name[13];      /* "NAME.EXT" 大写 */
    uint8_t  attr;
    uint16_t cluster;
    uint32_t size;
    uint16_t dir_clus;      /* 0 = 根目录 */
    uint16_t dir_idx;
    uint8_t  loc;           /* dir_clus/dir_idx 有效 */
    uint16_t wtime, wdate;
} FENT;

int  fat_mount(void);
int  fat_resolve(const char *path, FENT *e);          /* 路径 -> 目录项 */
int  fat_mkdir(const char *path);
int  fat_rmdir(const char *path);
int  fat_create(const char *path, uint8_t attr, FENT *e);
int  fat_delete(const char *path);
int  fat_rename(const char *oldp, const char *newp);
int  fat_read_file(const char *path, void *buf, uint32_t max, uint32_t *got);
int  fat_write_file(const char *path, const void *buf, uint32_t size);
int  fat_read_at(FENT *e, void *buf, uint32_t off, uint32_t len, uint32_t *got);
int  fat_write_at(FENT *e, const void *buf, uint32_t off, uint32_t len);
int  fat_truncate(FENT *e, uint32_t size);
int  fat_listdir(const char *path, int index, FENT *out);   /* 枚举目录项，index 递增 */
uint32_t fat_dir_count(const char *path);
void fat_path_parent(const char *path, char *parent, char *leaf);
void fat_normalize(const char *in, char *out, int outsz);
int  fat_mounted(void);
void fat_stats(uint32_t *total_clusters, uint32_t *free_clusters, uint16_t *spc);
#endif

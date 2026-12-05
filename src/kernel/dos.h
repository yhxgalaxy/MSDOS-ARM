#ifndef DOS_H
#define DOS_H
#include "fat.h"

#define DOS_MAXFH  20
#define DOS_MAXFILE 131072

extern char dos_cwd[128];
extern char dos_boot_drive;

int  dos_init(void);
char *dos_fullpath(const char *in, char *out, int outsz);
int  dos_open(const char *path, int mode);        /* mode: 0=ro 1=wo 2=rw */
int  dos_close(int h);
int  dos_read(int h, void *buf, int n);
int  dos_write(int h, const void *buf, int n);
long dos_seek(int h, long off, int whence);
int  dos_creat(const char *path, int attr);
int  dos_delete(const char *path);
int  dos_mkdir(const char *path);
int  dos_rmdir(const char *path);
int  dos_rename(const char *o, const char *n);
int  dos_attrib(const char *path, int *attr);
int  dos_chdir(const char *path);
int  dos_stat(const char *path, FENT *e);

/* 通配符查找 */
typedef struct { char dir[128]; char pat[16]; int idx; } FCTX;
int  dos_find_init(const char *pattern, FCTX *c);
int  dos_find_next(FCTX *c, FENT *e, char *name83);
int  dos_wildmatch(const char *pat, const char *name);
const char *dos_errstr(int code);

#endif

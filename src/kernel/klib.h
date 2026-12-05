#ifndef KLIB_H
#define KLIB_H
#include <stdint.h>
#include <stddef.h>

/* ---- 内存/字符串 ---- */
void *memset(void *d, int c, size_t n);
void *memcpy(void *d, const void *s, size_t n);
void *memmove(void *d, const void *s, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
size_t strlen(const char *s);
int   strcmp(const char *a, const char *b);
int   strncmp(const char *a, const char *b, size_t n);
char *strcpy(char *d, const char *s);
char *strncpy(char *d, const char *s, size_t n);
char *strcat(char *d, const char *s);
int   atoi(const char *s);
char *strchr(const char *s, int c);
char *strrchr(const char *s, int c);
void  strupr_(char *s);
void  strlwr_(char *s);

/* ---- 格式化 ---- */
int   vsnprintf(char *buf, size_t n, const char *fmt, __builtin_va_list ap);
int   snprintf(char *buf, size_t n, const char *fmt, ...);
int   printf(const char *fmt, ...);

/* ---- 控制台 ---- */
void con_init(void);
void con_putc(char c);
void con_puts(const char *s);
char con_getc(void);
int  con_poll(void);
void con_readline(char *buf, int max, int echo);
void con_clear(void);

/* ---- 块设备 ---- */
int  blk_init(void);
int  blk_read(uint64_t lba, void *buf, uint32_t count);
int  blk_write(uint64_t lba, const void *buf, uint32_t count);
uint64_t blk_size(void);

/* ---- RTC ---- */
void rtc_datetime(int *y, int *mo, int *d, int *h, int *mi, int *s);

/* ---- 内核堆 ---- */
void *kmalloc(size_t n);
void  kfree(void *p);

#endif

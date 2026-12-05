#include "klib.h"

void *memset(void *d, int c, size_t n)
{
    uint8_t *p = d;
    while (n--) *p++ = (uint8_t)c;
    return d;
}
void *memcpy(void *d, const void *s, size_t n)
{
    uint8_t *p = d; const uint8_t *q = s;
    while (n--) *p++ = *q++;
    return d;
}
void *memmove(void *d, const void *s, size_t n)
{
    uint8_t *p = d; const uint8_t *q = s;
    if (p == q || n == 0) return d;
    if (p < q) { while (n--) *p++ = *q++; }
    else { p += n; q += n; while (n--) *--p = *--q; }
    return d;
}
int memcmp(const void *a, const void *b, size_t n)
{
    const uint8_t *p = a, *q = b;
    while (n--) { if (*p != *q) return (int)*p - (int)*q; p++; q++; }
    return 0;
}
size_t strlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b)
{
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
int strncmp(const char *a, const char *b, size_t n)
{
    while (n && *a && *a == *b) { a++; b++; n--; }
    if (!n) return 0;
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}
char *strcpy(char *d, const char *s) { char *r = d; while ((*d++ = *s++)); return r; }
char *strncpy(char *d, const char *s, size_t n)
{
    char *r = d;
    while (n && *s) { *d++ = *s++; n--; }
    while (n--) *d++ = 0;
    return r;
}
char *strcat(char *d, const char *s) { char *r = d; while (*d) d++; while ((*d++ = *s++)); return r; }
int atoi(const char *s){
    int v = 0, neg = 0;
    while (*s == ' ') s++;
    if (*s == '-') { neg = 1; s++; } else if (*s == '+') s++;
    while (*s >= '0' && *s <= '9') v = v * 10 + (*s++ - '0');
    return neg ? -v : v;
}
void strupr_(char *s) { while (*s) { if (*s >= 'a' && *s <= 'z') *s -= 32; s++; } }void strlwr_(char *s) { while (*s) { if (*s >= 'A' && *s <= 'Z') *s += 32; s++; } }

char *strchr(const char *s, int c)
{
    while (*s) { if (*s == c) return (char *)s; s++; }
    return (c == 0) ? (char *)s : 0;
}
char *strrchr(const char *s, int c)
{
    const char *last = 0;
    while (*s) { if (*s == c) last = s; s++; }
    if (c == 0) return (char *)s;
    return (char *)last;
}

/* ---------------- 格式化输出 ---------------- */
static int utoa(char *p, unsigned long v, int base, int width, char pad, int neg)
{
    char tmp[32]; int n = 0, i = 0, len;
    if (v == 0) tmp[n++] = '0';
    while (v) { int d = (int)(v % (unsigned long)base); tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v /= (unsigned long)base; }
    len = n + (neg ? 1 : 0);
    while (len < width) { p[i++] = pad; len++; }
    if (neg) p[i++] = '-';
    while (n) p[i++] = tmp[--n];
    return i;
}

int vsnprintf(char *buf, size_t n, const char *fmt, __builtin_va_list ap)
{
    size_t o = 0;
    char tmp[80];
#define PUT(ch) do { if (o + 1 < n) buf[o] = (char)(ch); o++; } while (0)
    for (; *fmt; fmt++) {
        if (*fmt != '%') { PUT(*fmt); continue; }
        fmt++;
        int width = 0, zero = 0, left = 0, lng = 0;
        if (*fmt == '-') { left = 1; fmt++; }
        if (*fmt == '0') { zero = 1; fmt++; }
        if (*fmt == '+') fmt++;
        while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt - '0'); fmt++; }
        if (*fmt == '.') { fmt++; while (*fmt >= '0' && *fmt <= '9') fmt++; }
        if (*fmt == 'l') { lng = 1; fmt++; }
        else if (*fmt == 'h' || *fmt == 'z') { fmt++; }
        int len = 0;
        switch (*fmt) {
        case 'd': case 'i': {
            long v = lng ? __builtin_va_arg(ap, long) : (long)__builtin_va_arg(ap, int);
            int neg = v < 0; unsigned long u = neg ? (unsigned long)(-v) : (unsigned long)v;
            len = utoa(tmp, u, 10, width, zero ? '0' : ' ', neg);
            break; }
        case 'u': {
            unsigned long v = lng ? __builtin_va_arg(ap, unsigned long) : (unsigned long)__builtin_va_arg(ap, unsigned);
            len = utoa(tmp, v, 10, width, zero ? '0' : ' ', 0); break; }
        case 'x': case 'X': {
            unsigned long v = lng ? __builtin_va_arg(ap, unsigned long) : (unsigned long)__builtin_va_arg(ap, unsigned);
            len = utoa(tmp, v, 16, width, zero ? '0' : ' ', 0);
            if (*fmt == 'X') for (int i = 0; i < len; i++) if (tmp[i] >= 'a') tmp[i] -= 32;
            break; }
        case 'p': {
            unsigned long v = (unsigned long)__builtin_va_arg(ap, void *);
            tmp[0] = '0'; tmp[1] = 'x';
            len = 2 + utoa(tmp + 2, v, 16, 8, '0', 0);
            break; }
        case 'c': {
            char ch = (char)__builtin_va_arg(ap, int);
            if (!left) for (int i = 1; i < width; i++) PUT(' ');
            PUT(ch);
            if (left) for (int i = 1; i < width; i++) PUT(' ');
            continue; }
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            if (!s) s = "(null)";
            int sl = (int)strlen(s);
            if (!left) for (int i = sl; i < width; i++) PUT(' ');
            for (int i = 0; i < sl; i++) PUT(s[i]);
            if (left) for (int i = sl; i < width; i++) PUT(' ');
            continue; }
        case '%': PUT('%'); continue;
        default: PUT('%'); if (*fmt) PUT(*fmt); continue;
        }
        for (int i = 0; i < len; i++) PUT(tmp[i]);
    }
#undef PUT
    if (n) buf[o < n ? o : n - 1] = 0;
    return (int)o;
}

int snprintf(char *buf, size_t n, const char *fmt, ...)
{
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int r = vsnprintf(buf, n, fmt, ap);
    __builtin_va_end(ap);
    return r;
}
int printf(const char *fmt, ...)
{
    char b[512];
    __builtin_va_list ap; __builtin_va_start(ap, fmt);
    int r = vsnprintf(b, sizeof b, fmt, ap);
    __builtin_va_end(ap);
    con_puts(b);
    return r;
}

/* ---------------- 简易堆 ---------------- */
extern char __bss_end[];
extern char heap_start[];
static char *heap_ptr;
static char *heap_end;

void *kmalloc(size_t n)
{
    if (!heap_ptr) { heap_ptr = (char *)(((uintptr_t)heap_start + 15) & ~15UL); heap_end = heap_ptr; }
    n = (n + 15) & ~15UL;
    if (heap_end + n > heap_ptr + 8 * 1024 * 1024) return 0;   /* 8MB 上限 */
    void *r = heap_end; heap_end += n; return r;
}
void kfree(void *p) { (void)p; }

#include "klib.h"

#define UART_BASE   0x09000000UL
#define UART_DR     (*(volatile uint32_t *)(UART_BASE + 0x00))
#define UART_FR     (*(volatile uint32_t *)(UART_BASE + 0x18))
#define UART_IBRD   (*(volatile uint32_t *)(UART_BASE + 0x24))
#define UART_FBRD   (*(volatile uint32_t *)(UART_BASE + 0x28))
#define UART_LCRH   (*(volatile uint32_t *)(UART_BASE + 0x2C))
#define UART_CR     (*(volatile uint32_t *)(UART_BASE + 0x30))
#define UART_IMSC   (*(volatile uint32_t *)(UART_BASE + 0x38))
#define UART_ICR    (*(volatile uint32_t *)(UART_BASE + 0x44))

#define FR_TXFF     (1u << 5)
#define FR_RXFE     (1u << 4)

static char line_buf[256];

void con_init(void)
{
    UART_CR = 0;
    UART_IBRD = 13;         /* 115200 @ 24MHz 参考时钟 */
    UART_FBRD = 1;
    UART_LCRH = (3u << 5) | (1u << 4);   /* 8N1, FIFO */
    UART_IMSC = 0;
    UART_ICR = 0x7FF;
    UART_CR = (1u << 0) | (1u << 8) | (1u << 9);  /* UARTEN|TXE|RXE */
}

void con_putc(char c)
{
    if (c == '\n') con_putc('\r');
    while (UART_FR & FR_TXFF) ;
    UART_DR = (uint8_t)c;
}

void con_puts(const char *s) { while (*s) con_putc(*s++); }

char con_getc(void)
{
    while (UART_FR & FR_RXFE) ;
    return (char)(UART_DR & 0xFF);
}

int con_poll(void) { return !(UART_FR & FR_RXFE); }

void con_clear(void) { con_puts("\x1b[2J\x1b[H"); }

/* 带回显与退格的行输入 */
void con_readline(char *buf, int max, int echo)
{
    int n = 0;
    for (;;) {
        char c = con_getc();
        if (c == '\r' || c == '\n') {
            if (echo) con_puts("\r\n");
            buf[n] = 0;
            return;
        }
        if (c == 8 || c == 127) {
            if (n > 0) { n--; if (echo) con_puts("\b \b"); }
            continue;
        }
        if (c == 27) { continue; }        /* 忽略方向键序列起始 */
        if ((unsigned char)c < 32) continue;
        if (n < max - 1) {
            buf[n++] = c;
            if (echo) con_putc(c);
        }
    }
    (void)line_buf;
}

/* ---------------- PL031 RTC ---------------- */
#define RTC_BASE 0x09010000UL
#define RTC_DR   (*(volatile uint32_t *)(RTC_BASE + 0x00))

void rtc_datetime(int *y, int *mo, int *d, int *h, int *mi, int *s)
{
    uint32_t t = RTC_DR + 8 * 3600;      /* QEMU PL031 为 UTC，按东八区显示 */
    uint32_t days = t / 86400;
    uint32_t secs = t % 86400;
    *h = (int)(secs / 3600);
    *mi = (int)((secs % 3600) / 60);
    *s = (int)(secs % 60);

    /* days -> y/m/d */
    int year = 1970;
    while (1) {
        int leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
        uint32_t yd = leap ? 366 : 365;
        if (days < yd) break;
        days -= yd; year++;
    }
    static const int mdays[12] = {31,28,31,30,31,30,31,31,30,31,30,31};
    int leap = ((year % 4 == 0 && year % 100 != 0) || year % 400 == 0);
    int m = 0;
    for (m = 0; m < 12; m++) {
        int dm = mdays[m] + ((m == 1 && leap) ? 1 : 0);
        if (days < (uint32_t)dm) break;
        days -= dm;
    }
    *y = year; *mo = m + 1; *d = (int)days + 1;
}

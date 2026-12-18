#include "ctype.h"
#include "types.h"
#include "platform.h"
#include "defs.h"
#include <stdarg.h>

void *memset(void *dst, int c, uint n) {
    uchar *cdst = (uchar *)dst;
    /*
     * Word-at-a-time fill.  The old byte loop is the kernel's hottest
     * primitive: every kalloc() zeroes a page and every kfree() fills one,
     * so fork/exec/signal paid ~8 KiB of byte stores per page.  Align the
     * destination first so no misaligned store is ever issued (OpenSBI
     * emulation of misaligned accesses is extremely slow).
     */
    uint64 v = (uchar)c;
    v |= v << 8;
    v |= v << 16;
    v |= v << 32;

    while (n && ((uint64)cdst & 7)) {
        *cdst++ = (uchar)c;
        n--;
    }
    while (n >= 64) {
        uint64 *w = (uint64 *)cdst;
        w[0] = v; w[1] = v; w[2] = v; w[3] = v;
        w[4] = v; w[5] = v; w[6] = v; w[7] = v;
        cdst += 64;
        n -= 64;
    }
    while (n >= 32) {
        ((uint64 *)cdst)[0] = v;
        ((uint64 *)cdst)[1] = v;
        ((uint64 *)cdst)[2] = v;
        ((uint64 *)cdst)[3] = v;
        cdst += 32;
        n -= 32;
    }
    while (n >= 8) {
        *(uint64 *)cdst = v;
        cdst += 8;
        n -= 8;
    }
    while (n) {
        *cdst++ = (uchar)c;
        n--;
    }
    return dst;
}

int memcmp(const void *v1, const void *v2, uint n) {
    const uchar *s1, *s2;

    s1 = v1;
    s2 = v2;
    while (n-- > 0) {
        if (*s1 != *s2) return *s1 - *s2;
        s1++, s2++;
    }

    return 0;
}

void *memmove(void *dst, const void *src, uint n) {
    uchar *d = dst;
    const uchar *s = src;

    if (n == 0 || d == s) return dst;

    /*
     * The old byte-at-a-time loop dominated every syscall that touches
     * user memory under TCG: a 1 KB loopback copy cost ~12 us and the
     * socket path copies each byte four times (user->tmp->ring->tmp->user).
     * Copy 32 bytes per iteration when both sides share 8-byte alignment,
     * 4 bytes per iteration when they share 4-byte alignment.  RISC-V and
     * LoongArch may trap on misaligned loads/stores (OpenSBI emulation is
     * very slow), so the fast path never performs an unaligned access.
     */
    if (d < s || (uint64)d >= (uint64)s + (uint64)n) {
        if (((uint64)d & 7) != ((uint64)s & 7)) {
            /*
             * v21.73: dst and src do not share 8-byte alignment, so an
             * 8-byte word copy would need unaligned accesses (RISC-V and
             * LoongArch trap on those and OpenSBI emulates them very
             * slowly).  v21.69 rebuilt each output word from two aligned
             * source words with shifts; on the loopback socket path every
             * single copy is in this case (the ring is a byte stream, so
             * its phase stops being 8-byte aligned after the first partial
             * transfer) and measurement showed the shift loop is no faster
             * than the byte loop under TCG: 0.13-0.33 GB/s against 0.9-1.0
             * GB/s for the widest shared-alignment word loop and 2.0 GB/s
             * for the aligned path.
             *
             * So fall back to the widest access size the two sides still
             * share: 4 bytes when both are 4-byte aligned (the common
             * block-buffer case), 2 bytes when both are even.
             *
             * v21.74: when the two sides differ by an ODD number of bytes
             * nothing but single bytes is legal without unaligned accesses,
             * and measurement showed the byte loop is slightly *slower* than
             * the v21.69 shift/merge loop (0.28 vs 0.33 GB/s).  The loopback
             * ring's phase is history dependent, so keep the shift path as
             * the odd-phase fallback instead of regressing that case.
             */
            if ((((uint64)d ^ (uint64)s) & 3) == 0) {
                while (((uint64)d & 3) && n) { *d++ = *s++; n--; }
                while (n >= 16) {
                    ((uint32 *)d)[0] = ((const uint32 *)s)[0];
                    ((uint32 *)d)[1] = ((const uint32 *)s)[1];
                    ((uint32 *)d)[2] = ((const uint32 *)s)[2];
                    ((uint32 *)d)[3] = ((const uint32 *)s)[3];
                    d += 16; s += 16; n -= 16;
                }
                while (n >= 4) { *(uint32 *)d = *(const uint32 *)s; d += 4; s += 4; n -= 4; }
            } else {
                /* odd phase: shift/merge, v21.69 (faster than the byte loop) */
                while (((uint64)d & 7) && n) { *d++ = *s++; n--; }
                if (n >= 16) {
                    uint sh = (uint)(((uint64)s & 7) * 8);
                    uint64 lo = *(const uint64 *)((uint64)s & ~7ULL);
                    const uint64 *sp = (const uint64 *)(((uint64)s & ~7ULL) + 8);
                    while (n >= 40) {
                        uint64 h0 = sp[0], h1 = sp[1], h2 = sp[2], h3 = sp[3];
                        ((uint64 *)d)[0] = (lo >> sh) | (h0 << (64 - sh));
                        ((uint64 *)d)[1] = (h0 >> sh) | (h1 << (64 - sh));
                        ((uint64 *)d)[2] = (h1 >> sh) | (h2 << (64 - sh));
                        ((uint64 *)d)[3] = (h2 >> sh) | (h3 << (64 - sh));
                        lo = h3; sp += 4; d += 32; s += 32; n -= 32;
                    }
                    while (n >= 16) {
                        uint64 hi = *sp++;
                        *(uint64 *)d = (lo >> sh) | (hi << (64 - sh));
                        lo = hi; d += 8; s += 8; n -= 8;
                    }
                }
                while (n--) *d++ = *s++;
                return dst;
            }
            while (n--) *d++ = *s++;
            return dst;
        }
        if (((uint64)d & 7) == ((uint64)s & 7)) {
            while (((uint64)d & 7) && n) { *d++ = *s++; n--; }
            while (n >= 64) {
                ((uint64 *)d)[0] = ((const uint64 *)s)[0];
                ((uint64 *)d)[1] = ((const uint64 *)s)[1];
                ((uint64 *)d)[2] = ((const uint64 *)s)[2];
                ((uint64 *)d)[3] = ((const uint64 *)s)[3];
                ((uint64 *)d)[4] = ((const uint64 *)s)[4];
                ((uint64 *)d)[5] = ((const uint64 *)s)[5];
                ((uint64 *)d)[6] = ((const uint64 *)s)[6];
                ((uint64 *)d)[7] = ((const uint64 *)s)[7];
                d += 64; s += 64; n -= 64;
            }
            while (n >= 32) {
                ((uint64 *)d)[0] = ((const uint64 *)s)[0];
                ((uint64 *)d)[1] = ((const uint64 *)s)[1];
                ((uint64 *)d)[2] = ((const uint64 *)s)[2];
                ((uint64 *)d)[3] = ((const uint64 *)s)[3];
                d += 32; s += 32; n -= 32;
            }
            while (n >= 8) {
                *(uint64 *)d = *(const uint64 *)s;
                d += 8; s += 8; n -= 8;
            }
        } else if (((uint64)d & 3) == ((uint64)s & 3)) {
            while (((uint64)d & 3) && n) { *d++ = *s++; n--; }
            while (n >= 4) {
                *(uint32 *)d = *(const uint32 *)s;
                d += 4; s += 4; n -= 4;
            }
        }
        while (n-- > 0) *d++ = *s++;
    } else {
        if ((((uint64)d + n) & 7) == (((uint64)s + n) & 7)) {
            while ((((uint64)d + n) & 7) && n) { n--; d[n] = s[n]; }
            while (n >= 64) {
                n -= 64;
                /* v21.13: dst > src, so copy the eight words from the
                 * highest address down.  Ascending order let a word read
                 * source bytes that this same iteration had just
                 * overwritten whenever the two ranges overlap by less than
                 * 64 bytes (ext4_dir_dx_insert_entry() shifts its htree
                 * index by exactly 8 bytes, which smeared the index tail,
                 * lost directory entries and made 28 LTP cases fail with
                 * execve=ENOENT/exit(127)). */
                ((uint64 *)(d + n))[7] = ((const uint64 *)(s + n))[7];
                ((uint64 *)(d + n))[6] = ((const uint64 *)(s + n))[6];
                ((uint64 *)(d + n))[5] = ((const uint64 *)(s + n))[5];
                ((uint64 *)(d + n))[4] = ((const uint64 *)(s + n))[4];
                ((uint64 *)(d + n))[3] = ((const uint64 *)(s + n))[3];
                ((uint64 *)(d + n))[2] = ((const uint64 *)(s + n))[2];
                ((uint64 *)(d + n))[1] = ((const uint64 *)(s + n))[1];
                ((uint64 *)(d + n))[0] = ((const uint64 *)(s + n))[0];
            }
            while (n >= 32) {
                n -= 32;
                ((uint64 *)(d + n))[3] = ((const uint64 *)(s + n))[3];
                ((uint64 *)(d + n))[2] = ((const uint64 *)(s + n))[2];
                ((uint64 *)(d + n))[1] = ((const uint64 *)(s + n))[1];
                ((uint64 *)(d + n))[0] = ((const uint64 *)(s + n))[0];
            }
            while (n >= 8) {
                n -= 8;
                *(uint64 *)(d + n) = *(const uint64 *)(s + n);
            }
        } else if ((((uint64)d + n) & 3) == (((uint64)s + n) & 3)) {
            while ((((uint64)d + n) & 3) && n) { n--; d[n] = s[n]; }
            while (n >= 4) {
                n -= 4;
                *(uint32 *)(d + n) = *(const uint32 *)(s + n);
            }
        }
        while (n-- > 0) d[n] = s[n];
    }

    return dst;
}

// memcpy exists to placate GCC.  Use memmove.
int memcpy(void *dst, const void *src, uint n) {
    memmove(dst, src, n);
    return 0;
}

int strncmp(const char *p, const char *q, uint n) {
    while (n > 0 && *p && *p == *q) n--, p++, q++;
    if (n == 0) return 0;
    return (uchar)*p - (uchar)*q;
}

int strcmp(const char *p, const char *q) {
    while (*p && *p == *q) p++, q++;
    return (uchar)*p - (uchar)*q;
}

char *strcpy(char *s, const char *t) {
    char *os = s;
    while ((*s++ = *t++) != 0);
    return os;
}

// Like strncpy but guaranteed to NUL-terminate.
char *strncpy(char *s, const char *t, int n) {
    char *os = s;
    if (n <= 0) return os;
    while (n-- > 0 && (*s++ = *t++) != 0);
    *s = 0;
    return os;
}

int strlen(const char *s) {
    int n;

    for (n = 0; s[n]; n++);
    return n;
}

size_t strnlen(const char *s, size_t count) {
    const char *sc;

    for (sc = s; *sc != '\0' && count--; ++sc) /* nothing */
        ;
    return sc - s;
}

char *strchr(const char *str, int c) {
    while (*str != '\0') {
        if (*str == (char)c) {
            return (char *)str;
        }
        str++;
    }
    if (c == '\0') {
        return (char *)str;
    }
    return NULL;
}

int str_split(const char *str, const char ch, char *str1, char *str2) {
    char *p = strchr(str, ch);
    if (p == NULL) {
        return -1;
    }
    strncpy(str1, str, p - str);
    strncpy(str2, p + 1, strlen(str) - 1 - (p - str));

    return 1;
}

char *strcat(char *dest, const char *src) {
    char *p = dest;
    while (*p) {
        ++p;
    }
    while (*src) {
        *p++ = *src++;
    }
    *p = '\0';
    return dest;
}

char *safestrcpy(char *dest, const char *src, int n) {
    if (n <= 0) {
        return dest;
    }
    char *d = dest;
    const char *s = src;

    while (--n > 0 && (*d++ = *s++) != '\0');

    *d = '\0';  // ensure null-termination
    return dest;
}

// 数字字符数组，与 printf.c 中的保持一致
static char digits[] = "0123456789abcdef";

// 辅助函数：将整数转换为字符串并写入缓冲区
static int printint_to_buf(char *buf, int bufsize, int *pos, long long xx, int base, int sign) {
    char temp[32];
    int i = 0;
    unsigned long long x;
    int written = 0;

    if (sign && (sign = (xx < 0)))
        x = -xx;
    else
        x = xx;

    // 转换数字到临时缓冲区
    if (x == 0) {
        temp[i++] = '0';
    } else {
        do {
            temp[i++] = digits[x % base];
        } while ((x /= base) != 0);
    }

    if (sign) temp[i++] = '-';

    // 写入最终缓冲区（逆序）
    while (--i >= 0 && *pos < bufsize - 1) {
        buf[(*pos)++] = temp[i];
        written++;
    }

    return written;
}

// 写入单个字符到缓冲区
static int putchar_to_buf(char *buf, int bufsize, int *pos, char c) {
    if (*pos < bufsize - 1) {
        buf[(*pos)++] = c;
        return 1;
    }
    return 0;
}

// 写入字符串到缓冲区
static int puts_to_buf(char *buf, int bufsize, int *pos, const char *s) {
    int written = 0;
    if (!s) s = "(null)";

    while (*s && *pos < bufsize - 1) {
        buf[(*pos)++] = *s++;
        written++;
    }
    return written;
}

int snprintf(char *str, size_t size, const char *fmt, ...) {
    va_list ap;
    int pos = 0;     // 当前写入位置
    int needed = 0;  // 总共需要的字符数
    int i;

    if (!str || size == 0) return 0;

    va_start(ap, fmt);

    for (i = 0; fmt[i] != 0; i++) {
        if (fmt[i] != '%') {
            if (putchar_to_buf(str, size, &pos, fmt[i])) {
                needed++;
            } else {
                needed++;  // 即使写不下也要计数
            }
            continue;
        }

        i++;  // 跳过 '%'
        int c0 = fmt[i] & 0xff;
        int c1 = 0, c2 = 0;

        if (c0) c1 = fmt[i + 1] & 0xff;
        if (c1) c2 = fmt[i + 2] & 0xff;

        // 处理格式说明符（复用 printf.c 的逻辑）
        if (c0 == 'd') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, int), 10, 1);
            needed += written;
        } else if (c0 == 'l' && c1 == 'd') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 10, 1);
            needed += written;
            i += 1;
        } else if (c0 == 'l' && c1 == 'l' && c2 == 'd') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 10, 1);
            needed += written;
            i += 2;
        } else if (c0 == 'u') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, int), 10, 0);
            needed += written;
        } else if (c0 == 'l' && c1 == 'u') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 10, 0);
            needed += written;
            i += 1;
        } else if (c0 == 'l' && c1 == 'l' && c2 == 'u') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 10, 0);
            needed += written;
            i += 2;
        } else if (c0 == 'x') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, int), 16, 0);
            needed += written;
        } else if (c0 == 'l' && c1 == 'x') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 16, 0);
            needed += written;
            i += 1;
        } else if (c0 == 'l' && c1 == 'l' && c2 == 'x') {
            int written = printint_to_buf(str, size, &pos, va_arg(ap, uint64), 16, 0);
            needed += written;
            i += 2;
        } else if (c0 == 's') {
            char *s = va_arg(ap, char *);
            int written = puts_to_buf(str, size, &pos, s);
            needed += written;
        } else if (c0 == 'c') {
            char c = (char)va_arg(ap, int);
            if (putchar_to_buf(str, size, &pos, c)) {
                needed++;
            } else {
                needed++;
            }
        } else if (c0 == '%') {
            if (putchar_to_buf(str, size, &pos, '%')) {
                needed++;
            } else {
                needed++;
            }
        } else if (c0 == 0) {
            break;
        } else {
            // 未知格式，直接输出
            if (putchar_to_buf(str, size, &pos, '%')) needed++;
            if (putchar_to_buf(str, size, &pos, c0)) needed++;
        }
    }

    // 确保字符串以 null 结尾
    str[pos] = '\0';

    va_end(ap);
    return needed;
}
/*
 * dbuf.c - jsrt util/dbuf.h 的独立实现（引擎无关）
 *
 * 本文件实现 src/util/dbuf.h 声明的动态缓冲区 API，纯 C 标准库依赖，
 * 不依赖任何 QuickJS 引擎（Bellard 或 NG/turbo）的 cutils.c。
 *
 * 这样 jsrt-turbo 工程彻底摆脱对 deps/quickjs（qjs_final/Bellard 引擎）
 * 的构建期依赖：引擎只由 deps/quickjs-turbo/lib/arm64/libqjs.a 提供。
 *
 * DynBuf 布局与 util/dbuf.h 一致：buf/size/allocated_size/error/
 * realloc_func/opaque。realloc_func 为 NULL 时用 realloc()。
 */
#include "dbuf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void *dbuf_default_realloc(void *opaque, void *ptr, size_t size)
{
    (void)opaque;
    return realloc(ptr, size);
}

void dbuf_init2(DynBuf *s, void *opaque, DynBufReallocFunc *realloc_func)
{
    memset(s, 0, sizeof(*s));
    if (!realloc_func)
        realloc_func = dbuf_default_realloc;
    s->opaque = opaque;
    s->realloc_func = realloc_func;
}

void dbuf_init(DynBuf *s)
{
    dbuf_init2(s, NULL, NULL);
}

/* 确保可再追加 len 字节；成功返回 0，失败返回 -1 并置 s->error */
static int dbuf_claim(DynBuf *s, size_t len)
{
    size_t new_size, cur;
    uint8_t *new_buf;

    new_size = s->size + len;
    if (new_size < len)
        return -1; /* 溢出 */
    if (new_size <= s->allocated_size)
        return 0;
    if (s->error)
        return -1;

    cur = s->allocated_size;
    new_size = cur + (cur >> 1) + 16; /* 1.5x + 16，避免小额反复扩容 */
    if (new_size < s->size + len)
        new_size = s->size + len;
    new_buf = (uint8_t *)s->realloc_func(s->opaque, s->buf, new_size);
    if (!new_buf) {
        s->error = true;
        return -1;
    }
    s->buf = new_buf;
    s->allocated_size = new_size;
    return 0;
}

int dbuf_realloc(DynBuf *s, size_t new_size)
{
    uint8_t *new_buf;
    if (new_size < s->size)
        return -1;
    if (new_size == s->allocated_size)
        return 0;
    new_buf = (uint8_t *)s->realloc_func(s->opaque, s->buf, new_size ? new_size : 1);
    if (!new_buf) {
        s->error = true;
        return -1;
    }
    s->buf = new_buf;
    s->allocated_size = new_size;
    return 0;
}

int dbuf_write(DynBuf *s, size_t offset, const uint8_t *data, size_t len)
{
    if (offset > s->size)
        return -1;
    if (len > s->allocated_size - offset) {
        if (dbuf_claim(s, offset + len - s->size))
            return -1;
    }
    if (len)
        memcpy(s->buf + offset, data, len);
    if (offset + len > s->size)
        s->size = offset + len;
    return 0;
}

int dbuf_put(DynBuf *s, const uint8_t *data, size_t len)
{
    if (len > s->allocated_size - s->size) {
        if (dbuf_claim(s, len))
            return -1;
    }
    if (len)
        memcpy(s->buf + s->size, data, len);
    s->size += len;
    return 0;
}

int dbuf_put_self(DynBuf *s, size_t offset, size_t len)
{
    if (offset > s->size)
        return -1;
    if (len > s->allocated_size - s->size) {
        if (dbuf_claim(s, len))
            return -1;
    }
    if (len)
        memcpy(s->buf + s->size, s->buf + offset, len);
    s->size += len;
    return 0;
}

int dbuf_putc(DynBuf *s, uint8_t c)
{
    return dbuf_put(s, &c, 1);
}

int dbuf_putstr(DynBuf *s, const char *str)
{
    return dbuf_put(s, (const uint8_t *)str, strlen(str));
}

int dbuf_printf(DynBuf *s, const char *fmt, ...)
{
    va_list ap;
    char buf[256];
    int len;

    va_start(ap, fmt);
    len = vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    if (len < 0)
        return -1;
    if ((size_t)len < sizeof(buf))
        return dbuf_put(s, (const uint8_t *)buf, (size_t)len);

    if (dbuf_claim(s, (size_t)len + 1))
        return -1;
    va_start(ap, fmt);
    vsnprintf((char *)(s->buf + s->size), s->allocated_size - s->size, fmt, ap);
    va_end(ap);
    s->size += (size_t)len;
    return 0;
}

void dbuf_free(DynBuf *s)
{
    if (s->buf) {
        s->realloc_func(s->opaque, s->buf, 0);
    }
    memset(s, 0, sizeof(*s));
}

/* UTF-8 编解码：jsrt util/dbuf.h 声明；当前无调用点，给出标准实现备用 */
int unicode_to_utf8(uint8_t *buf, unsigned int c)
{
    if (c < 0x80) {
        buf[0] = (uint8_t)c;
        return 1;
    } else if (c < 0x800) {
        buf[0] = (uint8_t)(0xc0 | (c >> 6));
        buf[1] = (uint8_t)(0x80 | (c & 0x3f));
        return 2;
    } else if (c < 0x10000) {
        buf[0] = (uint8_t)(0xe0 | (c >> 12));
        buf[1] = (uint8_t)(0x80 | ((c >> 6) & 0x3f));
        buf[2] = (uint8_t)(0x80 | (c & 0x3f));
        return 3;
    } else if (c < 0x200000) {
        buf[0] = (uint8_t)(0xf0 | (c >> 18));
        buf[1] = (uint8_t)(0x80 | ((c >> 12) & 0x3f));
        buf[2] = (uint8_t)(0x80 | ((c >> 6) & 0x3f));
        buf[3] = (uint8_t)(0x80 | (c & 0x3f));
        return 4;
    }
    return 0;
}

int unicode_from_utf8(const uint8_t *p, int max_len, const uint8_t **pp)
{
    unsigned int c;
    int l, i;

    c = p[0];
    if (c < 0x80) {
        *pp = p + 1;
        return (int)c;
    }
    if (c < 0xc0)
        return -1;
    if (c < 0xe0) {
        l = 2;
        c &= 0x1f;
    } else if (c < 0xf0) {
        l = 3;
        c &= 0x0f;
    } else if (c < 0xf8) {
        l = 4;
        c &= 0x07;
    } else {
        return -1;
    }
    if (l > max_len)
        return -1;
    for (i = 1; i < l; i++) {
        if ((p[i] & 0xc0) != 0x80)
            return -1;
        c = (c << 6) | (p[i] & 0x3f);
    }
    *pp = p + l;
    return (int)c;
}

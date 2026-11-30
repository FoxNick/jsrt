/*
 * dbuf.c - jsrt util/dbuf.h 缺失实现补齐
 *
 * jsrt 源码树声明了 util/dbuf.h 全套 API，但发布包内未附带 dbuf.c；
 * 其中 dbuf_init/dbuf_put/dbuf_free 等符号由 quickjs 的 cutils.c 以
 * 同名外部函数提供（DynBuf 前三个字段 buf/size/allocated_size 布局一致），
 * 唯独 dbuf_putc 在 quickjs/cutils.h 里是 static inline（无外部符号），
 * 导致 repl.c 链接失败。
 *
 * 这里补一个符合 jsrt util/dbuf.h 声明的 dbuf_putc 外部符号，直接委托
 * 给 cutils.c 导出的 dbuf_put（扩容/错误语义完全一致）。
 */
#include "dbuf.h"

int dbuf_putc(DynBuf *s, uint8_t c)
{
    return dbuf_put(s, &c, 1);
}

#ifndef _REPORT_H
#define _REPORT_H

#include <assert.h>

#include "source.h"
#include "span.h"

#define unreachable() \
    report_blunder(NULL, "unreachable reached at %s:%d\n", __FILE__, __LINE__)

#if defined(__GNUC__) || defined(__clang__)
#define CHECK_FMT(...) \
    __attribute__((format(printf, __VA_ARGS__)))
#define NORETURN \
    __attribute__((noreturn))
#else
#define CHECK_FMT(...)
#define NORETURN
#endif

CHECK_FMT(2, 3)
void report_error(const struct span *span, const char *fmt, ...);

CHECK_FMT(2, 3)
void report_warning(const struct span *span, const char *fmt, ...);

CHECK_FMT(2, 3)
void report_info(const struct span *span, const char *fmt, ...);

CHECK_FMT(2, 3) NORETURN
void report_blunder(const struct span *span, const char *fmt, ...);

#endif

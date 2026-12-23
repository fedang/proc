#ifndef _REPORT_H
#define _REPORT_H

#include <stddef.h>

struct span;

#define _REPORT_STRINGIFY(x) #x
#define REPORT_STRINGIFY(x)  _REPORT_STRINGIFY(x)

#define REPORT_LOCATION \
    __FILE__ ":" REPORT_STRINGIFY(__LINE__)

#define INVARIANT(cond, ...) \
    do { \
        if (!(cond)) \
            report_blunder(NULL, "Invariant " REPORT_STRINGIFY(cond) " failed at " \
                           REPORT_LOCATION "\n" __VA_ARGS__); \
    } while (0)

#define IMPOSSIBLE(...) \
    report_blunder(NULL, "Impossible condition at " \
                   REPORT_LOCATION "\n" __VA_ARGS__)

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

#ifndef _KIND_H
#define _KIND_H

#include <stdbool.h>
#include <stdio.h>

#define KIND_IS_T(x, t)    (((const struct kind *)(x))->tag == (t))
#define KIND_IS_INVALID(x) KIND_IS_T(x, KIND_INVALID)
#define KIND_IS_VALUE(x)   KIND_IS_T(x, KIND_VALUE)
#define KIND_IS_TYPE(x)    KIND_IS_T(x, KIND_TYPE)
#define KIND_IS_SIG(x)     KIND_IS_T(x, KIND_SIG)
#define KIND_IS_MODULE(x)  KIND_IS_T(x, KIND_MODULE)
#define KIND_IS_ATTR(x)    KIND_IS_T(x, KIND_ATTR)
#define KIND_IS_MACRO(x)   KIND_IS_T(x, KIND_MACRO)

enum kind_tag {
    KIND_INVALID,
    KIND_VALUE,
    KIND_TYPE,
    KIND_SIG,
    KIND_MODULE,
    KIND_ATTR,
    KIND_MACRO,
};

struct kind {
    enum kind_tag tag;
};

static inline bool
kind_same(const struct kind *k1, const struct kind *k2)
{
    /*
     * Kinds are interned!
     */
    return k1 == k2;
}

struct kind *kind_get_invalid(void);

struct kind *kind_get_value(void);

struct kind *kind_get_type(void);

struct kind *kind_get_sig(void);

struct kind *kind_get_module(void);

struct kind *kind_get_attr(void);

struct kind *kind_get_macro(void);

void kind_format(FILE *out, const struct kind *kind);

#endif

#ifndef _MACRO_H
#define _MACRO_H

#include <stdbool.h>

struct decl_macro;

struct scope;

enum macro_tag {
    MACRO_INVALID,
    MACRO_EXPAND,
    /* Builtins */
    MACRO_TYPEOF,
    MACRO_QUOTE,
    MACRO_UNQUOTE,
    MACRO_UNSPLICE,
    MACRO_TRAP,
    MACRO_SCOPE,
    MACRO_SIZEOF,
    MACRO_ALIGNOF,
    MACRO_COUNTOF,
    MACRO_OFFSETOF,
    MACRO_CAST,
    MACRO_SLICE,
    MACRO_ZERO,
    MACRO_UNDEF,
    MACRO_FILL,
    MACRO_EVAL,
};

struct macro {
    enum macro_tag tag;
    struct decl_macro *decl;
};

static inline bool
macro_is_invalid(const struct macro *macro)
{
    return macro->tag == MACRO_INVALID;
}

struct macro *macro_get_invalid(void);

struct macro *macro_get_builtin(enum macro_tag tag);

void macro_push_builtin(struct scope *scope);

#endif

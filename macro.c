#include "macro.h"
#include "scope.h"
#include "report.h"

#define MACRO_MAKE(sym, _tag, ...) \
    static struct macro macro_ ## sym = { .tag = _tag, __VA_ARGS__ };

MACRO_MAKE(invalid, MACRO_INVALID)
MACRO_MAKE(typeof, MACRO_TYPEOF)
MACRO_MAKE(quote, MACRO_QUOTE)
MACRO_MAKE(unquote, MACRO_UNQUOTE)
MACRO_MAKE(unsplice, MACRO_UNSPLICE)
MACRO_MAKE(trap, MACRO_TRAP)
MACRO_MAKE(scope, MACRO_SCOPE)
MACRO_MAKE(sizeof, MACRO_SIZEOF)
MACRO_MAKE(alignof, MACRO_ALIGNOF)
MACRO_MAKE(countof, MACRO_COUNTOF)
MACRO_MAKE(offsetof, MACRO_OFFSETOF)
MACRO_MAKE(cast, MACRO_CAST)
MACRO_MAKE(slice, MACRO_SLICE)
MACRO_MAKE(zero, MACRO_ZERO)
MACRO_MAKE(undef, MACRO_UNDEF)
MACRO_MAKE(fill, MACRO_FILL)
MACRO_MAKE(eval, MACRO_EVAL)


struct macro *
macro_get_invalid(void)
{
    return &macro_invalid;
}

struct macro *
macro_get_builtin(enum macro_tag tag)
{
    switch (tag) {
        case MACRO_TYPEOF:
            return &macro_typeof;

        case MACRO_QUOTE:
            return &macro_quote;

        case MACRO_UNQUOTE:
            return &macro_unquote;

        case MACRO_UNSPLICE:
            return &macro_unsplice;

        case MACRO_TRAP:
            return &macro_trap;

        case MACRO_SCOPE:
            return &macro_scope;

        case MACRO_SIZEOF:
            return &macro_sizeof;

        case MACRO_ALIGNOF:
            return &macro_alignof;

        case MACRO_COUNTOF:
            return &macro_countof;

        case MACRO_OFFSETOF:
            return &macro_offsetof;

        case MACRO_CAST:
            return &macro_cast;

        case MACRO_SLICE:
            return &macro_slice;

        case MACRO_ZERO:
            return &macro_zero;

        case MACRO_UNDEF:
            return &macro_undef;

        case MACRO_FILL:
            return &macro_fill;

        case MACRO_EVAL:
            return &macro_eval;

        default:
            IMPOSSIBLE("Unexpected macro tag: %d", tag);
    }
}

void macro_push_builtin(struct scope *scope)
{
    struct binding *bind;

#define PUSH(name, init) \
    do { \
        bind = scope_push(scope, symbol_make(#name), \
                          kind_get_macro(), NULL, 0); \
        bind->macro = (init); \
    } while (false)

    PUSH(type_of, macro_get_builtin(MACRO_TYPEOF));
    PUSH(quote, macro_get_builtin(MACRO_QUOTE));
    PUSH(unquote, macro_get_builtin(MACRO_UNQUOTE));
    PUSH(unsplice, macro_get_builtin(MACRO_UNSPLICE));
    PUSH(trap, macro_get_builtin(MACRO_TRAP));
    PUSH(scope, macro_get_builtin(MACRO_SCOPE));
    PUSH(size_of, macro_get_builtin(MACRO_SIZEOF));
    PUSH(align_of, macro_get_builtin(MACRO_ALIGNOF));
    PUSH(count_of, macro_get_builtin(MACRO_COUNTOF));
    PUSH(offset_of, macro_get_builtin(MACRO_OFFSETOF));
    PUSH(cast, macro_get_builtin(MACRO_CAST));
    PUSH(slice, macro_get_builtin(MACRO_SLICE));
    PUSH(zero, macro_get_builtin(MACRO_ZERO));
    PUSH(undef, macro_get_builtin(MACRO_UNDEF));
    PUSH(fill, macro_get_builtin(MACRO_FILL));
    PUSH(eval, macro_get_builtin(MACRO_EVAL));

#undef PUSH
}

#include "kind.h"
#include "report.h"

#define KIND_MAKE(sym, _tag, ...) \
    static struct kind kind_ ## sym = { .tag = _tag, __VA_ARGS__ };

KIND_MAKE(invalid, KIND_INVALID)
KIND_MAKE(value, KIND_VALUE)
KIND_MAKE(type, KIND_TYPE)
KIND_MAKE(sig, KIND_SIG)
KIND_MAKE(module, KIND_MODULE)
KIND_MAKE(attr, KIND_ATTR)
KIND_MAKE(macro, KIND_MACRO)

struct kind *
kind_get_invalid(void)
{
    return &kind_invalid;
}

struct kind *
kind_get_value(void)
{
    return &kind_value;
}

struct kind *
kind_get_type(void)
{
    return &kind_type;
}

struct kind *
kind_get_sig(void)
{
    return &kind_sig;
}

struct kind *
kind_get_module(void)
{
    return &kind_module;
}

struct kind *
kind_get_attr(void)
{
    return &kind_attr;
}

struct kind *
kind_get_macro(void)
{
    return &kind_macro;
}

void
kind_format(FILE *out, const struct kind *kind)
{
    INVARIANT(kind, "Expected a valid kind");

    switch (kind->tag) {
        case KIND_INVALID:
            fprintf(out, "<invalid>");
            break;

        case KIND_VALUE:
            fprintf(out, "value");
            break;

        case KIND_TYPE:
            fprintf(out, "type");
            break;

        case KIND_SIG:
            fprintf(out, "signature");
            break;

        case KIND_MODULE:
            fprintf(out, "module");
            break;

        case KIND_ATTR:
            fprintf(out, "attribute");
            break;

        case KIND_MACRO:
            fprintf(out, "macro");
            break;

        default:
            IMPOSSIBLE("Unexpected kind tag: %d", kind->tag);
    }
}

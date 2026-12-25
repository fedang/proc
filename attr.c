#include <string.h>

#include "attr.h"
#include "arena.h"
#include "scope.h"
#include "report.h"

#define ATTR_MAKE(sym, _tag, ...) \
    static struct attr attr_ ## sym = { .tag = _tag, __VA_ARGS__ };

ATTR_MAKE(invalid, ATTR_INVALID)
ATTR_MAKE(align, ATTR_ALIGN)
ATTR_MAKE(packed, ATTR_PACKED)
ATTR_MAKE(noinline, ATTR_NOINLINE)
ATTR_MAKE(comptime, ATTR_COMPTIME)
ATTR_MAKE(rest, ATTR_REST)
ATTR_MAKE(body, ATTR_BODY)

struct attr *
attr_get_invalid(void)
{
    return &attr_invalid;
}

struct attr *
attr_get_builtin(enum attr_tag tag)
{
    switch (tag) {
        case ATTR_ALIGN:
            return &attr_align;

        case ATTR_PACKED:
            return &attr_packed;

        case ATTR_NOINLINE:
            return &attr_noinline;

        case ATTR_COMPTIME:
            return &attr_comptime;

        case ATTR_REST:
            return &attr_rest;

        case ATTR_BODY:
            return &attr_body;

        default:
            IMPOSSIBLE("Unexpected attribute tag: %d", tag);
    }
}

void
attr_push_builtin(struct scope *scope)
{
    struct binding *bind;

#define PUSH(name, init) \
    do { \
        bind = scope_push(scope, symbol_make(#name), \
                          kind_get_attr(), NULL, 0); \
        bind->attr = (init); \
    } while (false)

    PUSH(align, attr_get_builtin(ATTR_ALIGN));
    PUSH(packed, attr_get_builtin(ATTR_PACKED));
    PUSH(noinline, attr_get_builtin(ATTR_NOINLINE));
    PUSH(comptime, attr_get_builtin(ATTR_COMPTIME));
    PUSH(rest, attr_get_builtin(ATTR_REST));
    PUSH(body, attr_get_builtin(ATTR_BODY));

#undef PUSH
}

struct attr_list *
attr_list_make(struct span span, struct expr *callee,
               struct expr **args, size_t args_count)
{
    struct attr_list *attr;

    attr = arena_alloc_zero(&arena_ast, sizeof(struct attr_list));
    attr->span = span;
    attr->callee = callee;

    if (args_count > 0) {
        attr->args = arena_alloc(&arena_ast,
                                 args_count * sizeof(struct expr *));
        memcpy(attr->args, args, args_count * sizeof(struct expr *));
        attr->args_count = args_count;
    }
    return attr;
}

struct attr_list *
attr_list_concat(struct attr_list *head, struct attr_list *tail)
{
    struct attr_list *node;

    if (!head)
        return tail;

    if (!tail)
        return head;

    node = head;
    while (node->next)
        node = node->next;

    node->next = tail;
    return head;
}

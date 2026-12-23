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

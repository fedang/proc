#ifndef _ATTR_H
#define _ATTR_H

#include <stdbool.h>
#include <stddef.h>

#include "span.h"
#include "symbol.h"

struct decl_attr;

struct expr;

struct binding;

struct scope;

enum attr_tag {
    ATTR_INVALID,
    ATTR_USER,
    /* Builtins */
    ATTR_ALIGN,
    ATTR_PACKED,
    ATTR_NOINLINE,
    ATTR_COMPTIME,
    ATTR_REST,
    ATTR_BODY,
};

struct attr {
    enum attr_tag tag;
    struct decl_attr *decl;
};

static inline bool
attr_is_invalid(const struct attr *attr)
{
    return attr->tag == ATTR_INVALID;
}

struct attr_list {
    struct span span;
    struct expr *callee;
    struct attr *attr;
    struct binding *bind;
    struct expr **args;
    size_t args_count;
    struct attr_list *next;
};

struct attr *attr_get_invalid(void);

struct attr *attr_get_builtin(enum attr_tag tag);

void attr_push_builtin(struct scope *scope);

struct attr_list *attr_list_make(struct span span, struct expr *callee,
                                 struct expr **args, size_t args_count);

struct attr_list *attr_list_concat(struct attr_list *head,
                                   struct attr_list *tail);

#endif

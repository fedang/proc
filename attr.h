#ifndef _ATTR_H
#define _ATTR_H

#include <stddef.h>

#include "span.h"
#include "symbol.h"

struct decl_attr;

struct expr;

struct scope;

enum attr_tag {
    ATTR_INVALID,
};

struct attr {
    enum attr_tag tag;
    struct symbol *sym;
    struct decl_attr *decl;
};

struct attr_list {
    struct span span;
    struct symbol *name;
    struct symbol **path;
    struct attr *attr;
    size_t path_count;
    struct expr **args;
    size_t args_count;
    struct attr_list *next;
};

void attr_push_builtin(struct scope *scope);

struct attr_list *attr_list_make(struct span span, struct symbol **path,
                                 size_t path_count, struct expr **args,
                                 size_t args_count);

struct attr_list *attr_list_concat(struct attr_list *head,
                                   struct attr_list *tail);

#endif

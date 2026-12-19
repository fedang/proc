#ifndef _ATTR_H
#define _ATTR_H

#include <stddef.h>

#include "span.h"
#include "symbol.h"

struct expr;

struct binding;

struct attr {
    struct span span;
    struct symbol *name;
    struct symbol **path;
    struct binding *bind;
    size_t path_count;
    struct expr **args;
    size_t args_count;
    struct attr *next;
};

struct attr *attr_make(struct span span, struct symbol **path, size_t path_count,
                       struct expr **args, size_t args_count);

struct attr *attr_concat(struct attr *head, struct attr *tail);

#endif

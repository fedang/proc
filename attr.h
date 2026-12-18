#ifndef _ATTR_H
#define _ATTR_H

#include <stddef.h>

#include "span.h"
#include "symbol.h"

struct binding;
struct expr;
struct scope;

struct attr {
    struct span span;
    struct symbol *name;
    struct symbol **path;
    size_t path_count;
    struct expr *payload;
    struct binding *def;
    struct scope *scope;
    struct attr *next;
};

struct attr *attr_make(struct symbol **path, size_t path_count,
                       struct expr *payload, struct span span);

struct attr *attr_concat(struct attr *head, struct attr *tail);

#endif

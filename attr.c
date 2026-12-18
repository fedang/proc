#include <string.h>

#include "attr.h"
#include "arena.h"

struct attr *
attr_make(struct span span, struct symbol **path, size_t path_count,
          struct expr **args, size_t args_count)
{
    struct attr *attr;

    attr = arena_alloc_zero(&arena_ast, sizeof(struct attr));
    attr->span = span;

    assert(path_count > 0);
    attr->path = arena_alloc(&arena_ast,
                             path_count * sizeof(struct symbol *));
    memcpy(attr->path, path, path_count * sizeof(struct symbol *));
    attr->path_count = path_count;
    attr->name = path[path_count - 1];

    if (args_count > 0) {
        attr->args = arena_alloc(&arena_ast,
                                 args_count * sizeof(struct expr *));
        memcpy(attr->args, args, args_count * sizeof(struct expr *));
        attr->args_count = args_count;
    }
    return attr;
}

struct attr *
attr_concat(struct attr *head, struct attr *tail)
{
    struct attr *node;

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

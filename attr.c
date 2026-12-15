#include <string.h>

#include "attr.h"
#include "arena.h"

struct attr *
attr_make(struct symbol **path, size_t path_count, struct expr *payload,
          struct span span)
{
    struct attr *attr;

    attr = arena_alloc_zero(&arena_ast, sizeof(struct attr));
    attr->span = span;
    attr->path = arena_alloc(&arena_ast,
                             path_count * sizeof(struct symbol *));
    memcpy(attr->path, path, path_count * sizeof(struct symbol *));
    attr->path_count = path_count;
    attr->name = path[path_count - 1];
    attr->payload = payload;
    return attr;
}

struct attr *
attr_concat(struct attr *head, struct attr *tail)
{
    struct attr *curr;

    if (!head)
        return tail;
    if (!tail)
        return head;

    curr = head;
    while (curr->next)
        curr = curr->next;

    curr->next = tail;
    return head;
}

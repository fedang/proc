#include <string.h>

#include "attr.h"
#include "arena.h"

void
attr_push_builtin(struct scope *scope)
{
}

struct attr_list *
attr_list_make(struct span span, struct symbol **path, size_t path_count,
          struct expr **args, size_t args_count)
{
    struct attr_list *attr;

    attr = arena_alloc_zero(&arena_ast, sizeof(struct attr_list));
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

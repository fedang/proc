#include <stdlib.h>
#include <stdio.h>

#include "arena.h"
#include "scope.h"

bool
bind_is_valid(const struct binding *bind)
{
    if (!bind || !bind->kind)
        return false;

    if (bind_is_module(bind)) {
        return bind->module && bind->module->scope &&
               bind->module->sig && TYPE_IS_SIG(bind->module->sig) &&
               !type_is_invalid(bind->module->sig);
    }

    if (bind_has_type(bind))
        return bind->type && !type_is_invalid(bind->type);

    if (bind_is_attr(bind))
        return bind->attr && !attr_is_invalid(bind->attr);

    if (bind_is_macro(bind))
        return bind->macro && !macro_is_invalid(bind->macro);

    return false;
}

struct scope *
scope_make(struct symbol *name, struct symbol *prefix, struct scope *parent,
           struct modfile *file)
{
    struct scope *scope;

    scope = arena_alloc_zero(&arena_scope, sizeof(struct scope));
    scope->name = name;
    scope->prefix = prefix;
    scope->parent = parent;
    scope->file = file ? file : (parent ? parent->file : NULL);
    return scope;
}

struct binding *
binding_make(struct scope *scope, struct symbol *sym,
             struct kind *kind, struct decl *decl, int flags)
{
    struct binding *bind;

    bind = arena_alloc_zero(&arena_scope, sizeof(struct binding));
    bind->sym = sym;
    bind->resolve = decl ? RESOLVE_NONE : RESOLVE_DONE;
    bind->validate = decl ? VALIDATE_NONE : VALIDATE_DONE;
    bind->scope = scope;
    bind->decl = decl;
    bind->local_decl = decl;
    bind->kind = kind;
    bind->flags = flags;

    if (BIND_IS_LINKED(bind)) {
        bind->link_sym = (BIND_IS_EXTERN(bind) || BIND_IS_EXPORT(bind))
                       ? sym
                       : symbol_mangle(scope->prefix, sym);
    }

    return bind;
}

struct binding *
scope_push(struct scope *scope, struct symbol *sym,
           struct kind *kind, struct decl *decl, int flags)
{
    struct binding *bind;

    bind = binding_make(scope, sym, kind, decl, flags);
    if (scope->tail) {
        scope->tail->next = bind;
    } else {
        scope->head = bind;
    }
    scope->tail = bind;

    return bind;
}

struct binding *
scope_lookup_local(struct scope *scope, struct symbol *sym)
{
    struct binding *bind;

    for (bind = scope->head; bind != NULL; bind = bind->next) {
        if (bind->sym == sym)
            return bind;
    }

    return NULL;
}

struct binding *
scope_lookup(struct scope *scope, struct symbol *sym)
{
    struct binding *bind;

    do {
        bind = scope_lookup_local(scope, sym);
        if (bind)
            return bind;
    } while ((scope = scope->parent) != NULL);

    return NULL;
}

bool
scope_contained(const struct scope *curr, const struct scope *target)
{
    while (curr != NULL) {
        if (curr == target)
            return true;
        curr = curr->parent;
    }

    return false;
}

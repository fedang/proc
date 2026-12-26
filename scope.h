#ifndef _SCOPE_H
#define _SCOPE_H

#include <stddef.h>
#include <stdbool.h>

#include "type.h"
#include "kind.h"
#include "decl.h"
#include "module.h"

#define BIND_SEALED    (1 << 0)
#define BIND_LINKED    (1 << 1)
#define BIND_EXTERN    (1 << 2)
#define BIND_EXPORT    (1 << 3)
#define BIND_EMIT      (1 << 4)
#define BIND_MUTABLE   (1 << 5)
#define BIND_FORWARDED (1 << 6)

#define BIND_CHECK_FLAG(b, f)   (((b)->flags & (f)) == (f))
#define BIND_CLEAR_FLAG(b, f)   ((b)->flags &= ~(f))
#define BIND_SET_FLAG(b, f)     ((b)->flags |= (f))

#define BIND_IS_SEALED(b)    BIND_CHECK_FLAG(b, BIND_SEALED)
#define BIND_IS_LINKED(b)    BIND_CHECK_FLAG(b, BIND_LINKED)
#define BIND_IS_EXTERN(b)    BIND_CHECK_FLAG(b, BIND_EXTERN)
#define BIND_IS_EXPORT(b)    BIND_CHECK_FLAG(b, BIND_EXPORT)
#define BIND_IS_EMIT(b)      BIND_CHECK_FLAG(b, BIND_EMIT)
#define BIND_IS_MUTABLE(b)   BIND_CHECK_FLAG(b, BIND_MUTABLE)
#define BIND_IS_FORWARDED(b) BIND_CHECK_FLAG(b, BIND_FORWARDED)

#define SCOPE_FILE   (1 << 0)
#define SCOPE_OPAQUE (1 << 1)
#define SCOPE_VTABLE (1 << 2)

#define SCOPE_CHECK_FLAG(s, f)  (((s)->flags & (f)) == (f))
#define SCOPE_CLEAR_FLAG(s, f)  ((s)->flags &= ~(f))
#define SCOPE_SET_FLAG(s, f)    ((s)->flags |= (f))

#define SCOPE_IS_FILE(s)   SCOPE_CHECK_FLAG(s, SCOPE_FILE)
#define SCOPE_IS_OPAQUE(s) SCOPE_CHECK_FLAG(s, SCOPE_OPAQUE)
#define SCOPE_IS_VTABLE(s) SCOPE_CHECK_FLAG(s, SCOPE_VTABLE)

enum resolve_status {
    RESOLVE_NONE,
    RESOLVE_PENDING,
    RESOLVE_DONE,
};

enum validate_status {
    VALIDATE_NONE,
    VALIDATE_PENDING,
    VALIDATE_DONE,
    VALIDATE_INVALID,
};

struct binding {
    struct symbol *sym;
    struct symbol *link_sym;
    struct symbol *import_sym;
    struct scope *scope;
    enum resolve_status resolve;
    enum validate_status validate;
    struct kind *kind;
    union {
        struct {
            struct type *type;
            struct type *seal_type;
        };
        struct module *module;
        struct attr *attr;
        struct macro *macro;
    };
    struct decl *decl;
    struct decl *local_decl;
    int flags;
    struct binding *next;
};

struct scope {
    struct symbol *name;
    struct symbol *prefix;
    struct scope *parent;
    struct modfile *file;
    struct decl *decl;
    int flags;
    struct binding *head;
    struct binding *tail;
};

static inline bool
bind_is_value(const struct binding *bind)
{
    INVARIANT(bind && bind->kind, "Binding is missing its kind");
    return KIND_IS_VALUE(bind->kind);
}

static inline bool
bind_is_type(const struct binding *bind)
{
    INVARIANT(bind && bind->kind, "Binding is missing its kind");
    return KIND_IS_TYPE(bind->kind) || KIND_IS_SIG(bind->kind);
}

static inline bool
bind_has_type(const struct binding *bind)
{
    return bind_is_value(bind) || bind_is_type(bind);
}

static inline struct type *
bind_get_type(const struct binding *bind)
{
    if (bind_has_type(bind))
        return bind->type;
    return NULL;
}

static inline bool
bind_is_module(const struct binding *bind)
{
    INVARIANT(bind && bind->kind, "Binding is missing its kind");
    return KIND_IS_MODULE(bind->kind);
}

static inline bool
bind_is_attr(const struct binding *bind)
{
    INVARIANT(bind && bind->kind, "Binding is missing its kind");
    return KIND_IS_ATTR(bind->kind);
}

static inline bool
bind_is_macro(const struct binding *bind)
{
    INVARIANT(bind && bind->kind, "Binding is missing its kind");
    return KIND_IS_MACRO(bind->kind);
}

bool bind_is_valid(const struct binding *bind);

struct scope *scope_make(struct symbol *name, struct symbol *prefix,
                         struct scope *parent, struct modfile *file);

struct binding *binding_make(struct scope *scope, struct symbol *sym,
                             struct kind *kind, struct decl *decl, int flags);

struct binding *scope_push(struct scope *scope, struct symbol *sym,
                           struct kind *kind, struct decl *decl, int flags);

struct binding *scope_lookup_local(struct scope *scope, struct symbol *sym);

struct binding *scope_lookup(struct scope *scope, struct symbol *sym);

bool scope_contained(const struct scope *curr, const struct scope *target);

#endif

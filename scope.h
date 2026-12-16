#ifndef _SCOPE_H
#define _SCOPE_H

#include <stddef.h>
#include <stdbool.h>

#include "type.h"
#include "decl.h"

#define BIND_TYPE   (1 << 0)
#define BIND_MACRO  (1 << 1)
#define BIND_SEALED (1 << 2)
#define BIND_LINKED (1 << 3)
#define BIND_EXTERN (1 << 4)
#define BIND_EXPORT (1 << 5)
#define BIND_EMIT     (1 << 6)
#define BIND_ATTR     (1 << 7)
#define BIND_CONST    (1 << 8)
#define BIND_LET      (1 << 9)
#define BIND_COMPTIME (1 << 10)

#define BIND_CHECK_FLAG(b, f)   (((b)->flags & (f)) == (f))
#define BIND_CLEAR_FLAG(b, f)   ((b)->flags &= ~(f))
#define BIND_SET_FLAG(b, f)     ((b)->flags |= (f))

#define BIND_IS_TYPE(b)     BIND_CHECK_FLAG(b, BIND_TYPE)
#define BIND_IS_MACRO(b)    BIND_CHECK_FLAG(b, BIND_MACRO)
#define BIND_IS_SEALED(b)   BIND_CHECK_FLAG(b, BIND_SEALED)
#define BIND_IS_LINKED(b)   BIND_CHECK_FLAG(b, BIND_LINKED)
#define BIND_IS_EXTERN(b)   BIND_CHECK_FLAG(b, BIND_EXTERN)
#define BIND_IS_EXPORT(b)   BIND_CHECK_FLAG(b, BIND_EXPORT)
#define BIND_IS_EMIT(b)     BIND_CHECK_FLAG(b, BIND_EMIT)
#define BIND_IS_ATTR(b)     BIND_CHECK_FLAG(b, BIND_ATTR)
#define BIND_IS_CONST(b)    BIND_CHECK_FLAG(b, BIND_CONST)
#define BIND_IS_LET(b)      BIND_CHECK_FLAG(b, BIND_LET)
#define BIND_IS_COMPTIME(b) BIND_CHECK_FLAG(b, BIND_COMPTIME)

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
    RESOLVE_INVALID,
};

enum validate_status {
    VALIDATE_NONE,
    VALIDATE_PENDING,
    VALIDATE_DONE,
    VALIDATE_INVALID,
};

struct eval_cell;

struct binding {
    struct symbol *sym;
    struct symbol *link_sym;
    struct symbol *import_sym;
    struct scope *scope;
    enum resolve_status resolved;
    enum validate_status validated;
    struct decl *decl;
    struct decl *orig_decl;
    struct type *type;
    struct type *seal_type;
    struct value ctval;
    struct eval_cell *comptime_cell;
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

struct scope *scope_make(struct symbol *name, struct symbol *prefix,
                         struct scope *parent, struct modfile *file);

struct binding *scope_push(struct scope *scope, struct symbol *sym,
                           struct type *type, struct decl *decl, int flags);

struct binding *scope_lookup_local(struct scope *scope, struct symbol *sym);

struct binding *scope_lookup(struct scope *scope, struct symbol *sym);

bool scope_contained(const struct scope *curr, const struct scope *target);

#endif

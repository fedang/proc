#ifndef _DECL_H
#define _DECL_H

#include <stddef.h>
#include <stdint.h>

#include "expr.h"

#define DECL_IS_T(x, t)    (((const struct decl *)(x))->tag == (t))
#define DECL_AS_T(x, t)    ((struct t *)(x))
#define DECL_IS_INVALID(x) DECL_IS_T(x, DECL_INVALID)
#define DECL_AS_INVALID(x) DECL_AS_T(x, decl)
#define DECL_IS_PROC(x)    DECL_IS_T(x, DECL_PROC)
#define DECL_AS_PROC(x)    DECL_AS_T(x, decl_proc)
#define DECL_IS_ATTR(x)    DECL_IS_T(x, DECL_ATTR)
#define DECL_AS_ATTR(x)    DECL_AS_T(x, decl_attr)
#define DECL_IS_STRUCT(x)  DECL_IS_T(x, DECL_STRUCT)
#define DECL_AS_STRUCT(x)  DECL_AS_T(x, decl_struct)
#define DECL_IS_TYPE(x)    DECL_IS_T(x, DECL_TYPE)
#define DECL_AS_TYPE(x)    DECL_AS_T(x, decl_type)
#define DECL_IS_MODULE(x)  DECL_IS_T(x, DECL_MODULE)
#define DECL_AS_MODULE(x)  DECL_AS_T(x, decl_module)
#define DECL_IS_SIG(x)     DECL_IS_T(x, DECL_SIG)
#define DECL_AS_SIG(x)     DECL_AS_T(x, decl_sig)
#define DECL_IS_IMPORT(x)  DECL_IS_T(x, DECL_IMPORT)
#define DECL_AS_IMPORT(x)  DECL_AS_T(x, decl_import)
#define DECL_IS_VAR(x)     DECL_IS_T(x, DECL_VAR)
#define DECL_AS_VAR(x)     DECL_AS_T(x, decl_var)
#define DECL_IS_CONST(x)   DECL_IS_T(x, DECL_CONST)
#define DECL_AS_CONST(x)   DECL_AS_T(x, decl_const)
#define DECL_IS_EXPR(x)    DECL_IS_T(x, DECL_EXPR)
#define DECL_AS_EXPR(x)    DECL_AS_T(x, decl_expr)

struct scope;

struct binding;

struct proc_arg {
    struct attr *attr;
    struct type *type;
    struct symbol *sym;
    unsigned slot;
};

enum decl_tag {
    DECL_INVALID,
    DECL_PROC,
    DECL_ATTR,
    DECL_STRUCT,
    DECL_TYPE,
    DECL_MODULE,
    DECL_SIG,
    DECL_IMPORT,
    DECL_VAR,
    DECL_CONST,
    DECL_EXPR,
};

struct decl {
    struct span span;
    enum decl_tag tag;
    struct attr *attr;
    struct binding *bind;
};

struct decl_proc {
    struct decl decl;
    struct symbol *sym;
    struct symbol *section;
    struct type *out;
    struct expr *body;
    bool noinline;
    size_t args_count;
    struct proc_arg args[];
};

struct decl_attr {
    struct decl decl;
    struct symbol *sym;
    struct symbol *param;
    bool has_param;
    bool has_rest;
};

struct decl_struct {
    struct decl decl;
    struct symbol *sym;
    struct type *type;
    size_t fields_count;
    struct struct_field fields[];
};

struct decl_type {
    struct decl decl;
    struct symbol *sym;
    struct type *type;
};

struct decl_module {
    struct decl decl;
    struct symbol *sym;
    struct type *sig;
    struct expr *block;
    struct type *type;
};

struct decl_sig {
    struct decl decl;
    struct symbol *sym;
    struct expr *block;
    struct type *type;
};

struct decl_import {
    struct decl decl;
    struct expr *expr;
    struct scope *target_scope;
    bool resolved;
};

struct decl_var {
    struct decl decl;
    struct symbol *sym;
    struct symbol *section;
    struct type *type;
    struct expr *value;
    size_t align;
    unsigned slot;
    bool is_let;
};

struct decl_const {
    struct decl decl;
    struct symbol *sym;
    struct type *type;
    struct expr *value;
};

struct decl_expr {
    struct decl decl;
    struct expr *expr;
};

static inline void
decl_set_span(struct decl *decl, struct span span)
{
    decl->span = span;
}

static inline void
decl_set_attr(struct decl *decl, struct attr *attr)
{
    decl->attr = attr;
}

struct decl *decl_make_proc(struct symbol *sym, struct type *out,
                            struct proc_arg *args, size_t args_count,
                            struct expr *body);

struct decl *decl_make_attr(struct symbol *sym, struct symbol *param);

struct decl *decl_make_struct(struct symbol *sym, struct struct_field *fields,
                              size_t fields_count);

struct decl *decl_make_type(struct symbol *sym, struct type *type);

struct decl *decl_make_module(struct symbol *sym, struct type *sig,
                              struct expr *block);

struct decl *decl_make_sig(struct symbol *sym, struct expr *block);

struct decl *decl_make_import(struct expr *expr);


struct decl *decl_make_var(struct symbol *sym, struct type *type,
                           struct expr *value, bool is_let);

struct decl *decl_make_const(struct symbol *sym, struct type *type,
                             struct expr *value);

struct decl *decl_make_expr(struct expr *expr);

#endif

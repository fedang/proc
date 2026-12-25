#ifndef _DECL_H
#define _DECL_H

#include <stddef.h>
#include <stdint.h>

#include "expr.h"
#include "macro.h"
#include "module.h"
#include "attr.h"

#define DECL_IS_T(x, t)    (((const struct decl *)(x))->tag == (t))
#define DECL_AS_T(x, t)    ((struct t *)(x))
#define DECL_IS_INVALID(x) DECL_IS_T(x, DECL_INVALID)
#define DECL_AS_INVALID(x) DECL_AS_T(x, decl)
#define DECL_IS_PROC(x)    DECL_IS_T(x, DECL_PROC)
#define DECL_AS_PROC(x)    DECL_AS_T(x, decl_proc)
#define DECL_IS_MACRO(x)   DECL_IS_T(x, DECL_MACRO)
#define DECL_AS_MACRO(x)   DECL_AS_T(x, decl_macro)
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
#define DECL_IS_EXPR(x)    DECL_IS_T(x, DECL_EXPR)
#define DECL_AS_EXPR(x)    DECL_AS_T(x, decl_expr)
#define DECL_IS_ATTR(x)    DECL_IS_T(x, DECL_ATTR)
#define DECL_AS_ATTR(x)    DECL_AS_T(x, decl_attr)

struct scope;

struct binding;

enum param_tag {
    PARAM_NORMAL,
    PARAM_DISCARD,
    PARAM_BODY,
    PARAM_REST,
};

struct param {
    enum param_tag tag;
    struct attr_list *attrs;
    struct expr *type_expr;
    struct type *type;
    struct symbol *sym;
    unsigned slot;
};

enum decl_tag {
    DECL_INVALID,
    DECL_PROC,
    DECL_MACRO,
    DECL_STRUCT,
    DECL_TYPE,
    DECL_MODULE,
    DECL_SIG,
    DECL_IMPORT,
    DECL_VAR,
    DECL_EXPR,
    DECL_ATTR,
};

struct decl {
    struct span span;
    enum decl_tag tag;
    struct attr_list *attrs;
    struct binding *bind;
};

struct decl_proc {
    struct decl decl;
    struct symbol *sym;
    struct expr *out_expr;
    struct type *out;
    struct expr *body;
    size_t args_count;
    struct expr **args_expr;
    struct param *args;
};

struct decl_macro {
    struct decl decl;
    struct symbol *sym;
    struct macro macro;
    struct expr *out_expr;
    struct type *out;
    struct expr *body;
    size_t args_count;
    struct expr **args_expr;
    struct param *args;
    struct param *body_arg;
    struct param *rest_arg;
};

struct decl_struct {
    struct decl decl;
    struct symbol *sym;
    struct type *type;
    struct expr *block;
    size_t fields_count;
    struct struct_field *fields;
};

struct decl_type {
    struct decl decl;
    struct symbol *sym;
    struct expr *type_expr;
    struct type *type;
};

struct decl_module {
    struct decl decl;
    struct symbol *sym;
    struct expr *block;
    struct module module;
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
    struct expr *type_expr;
    struct type *type;
    struct expr *value;
    unsigned slot;
    bool mutable;
};

struct decl_expr {
    struct decl decl;
    struct expr *expr;
};

struct decl_attr {
    struct decl decl;
    struct symbol *sym;
    struct attr attr;
    size_t args_count;
    struct expr **args_expr;
    struct param *args;
};

static inline struct symbol *
decl_get_symbol(const struct decl *decl)
{
    if (DECL_IS_PROC(decl))
        return DECL_AS_PROC(decl)->sym;
    if (DECL_IS_MACRO(decl))
        return DECL_AS_MACRO(decl)->sym;
    if (DECL_IS_STRUCT(decl))
        return DECL_AS_STRUCT(decl)->sym;
    if (DECL_IS_TYPE(decl))
        return DECL_AS_TYPE(decl)->sym;
    if (DECL_IS_MODULE(decl))
        return DECL_AS_MODULE(decl)->sym;
    if (DECL_IS_SIG(decl))
        return DECL_AS_SIG(decl)->sym;
    if (DECL_IS_VAR(decl))
        return DECL_AS_VAR(decl)->sym;
    if (DECL_IS_ATTR(decl))
        return DECL_AS_ATTR(decl)->sym;
    return NULL;
}

static inline void
decl_set_span(struct decl *decl, struct span span)
{
    decl->span = span;
}

static inline void
decl_set_attrs(struct decl *decl, struct attr_list *attrs)
{
    decl->attrs = attrs;
}

struct decl *decl_make_proc(struct symbol *sym, struct expr *out,
                            struct expr **args, size_t args_count,
                            struct expr *body);

struct decl *decl_make_macro(struct symbol *sym, struct expr *out,
                             struct expr **args, size_t args_count,
                             struct expr *body);

struct decl *decl_make_struct(struct symbol *sym, struct expr *block);

struct decl *decl_make_type(struct symbol *sym, struct expr *type);

struct decl *decl_make_module(struct symbol *sym, struct expr *sig,
                              struct expr *block);

struct decl *decl_make_sig(struct symbol *sym, struct expr *block);

struct decl *decl_make_import(struct expr *expr);


struct decl *decl_make_var(struct symbol *sym, struct expr *type,
                           struct expr *value, bool mutable);

struct decl *decl_make_expr(struct expr *expr);

struct decl *decl_make_attr(struct symbol *sym, struct expr **args,
                            size_t args_count);

#endif

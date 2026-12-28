#include <stdlib.h>
#include <string.h>

#include "decl.h"
#include "arena.h"

static void *
decl_make(size_t size, enum decl_tag tag)
{
    struct decl *decl;

    decl = arena_alloc_zero(&arena_ast, size);
    decl->tag = tag;
    return decl;
}

static void *
decl_copy_array(const void *items, size_t count, size_t size)
{
    void *copy;

    if (count == 0)
        return NULL;

    copy = arena_alloc(&arena_ast, count * size);
    memcpy(copy, items, count * size);
    return copy;
}

struct decl *
decl_make_proc(struct expr *name_expr, struct expr *out,
               struct expr **args_expr, size_t args_count, struct expr *body)
{
    struct decl_proc *decl;

    decl = decl_make(sizeof(struct decl_proc), DECL_PROC);
    decl->decl.name_expr = name_expr;
    decl->out_expr = out;
    decl->body = body;
    decl->args_count = args_count;
    decl->args_expr = decl_copy_array(args_expr, args_count,
                                      sizeof(*args_expr));
    return &decl->decl;
}

struct decl *
decl_make_macro(struct expr *name_expr, struct expr *out,
                struct expr **args_expr, size_t args_count, struct expr *body)
{
    struct decl_macro *decl;

    decl = decl_make(sizeof(struct decl_macro), DECL_MACRO);
    decl->decl.name_expr = name_expr;
    decl->macro.tag = MACRO_INVALID;
    decl->macro.decl = decl;
    decl->out_expr = out;
    decl->body = body;
    decl->args_count = args_count;
    decl->args_expr = decl_copy_array(args_expr, args_count,
                                      sizeof(*args_expr));
    return &decl->decl;
}

struct decl *
decl_make_struct(struct expr *name_expr, struct expr *block)
{
    struct decl_struct *decl;

    decl = decl_make(sizeof(struct decl_struct), DECL_STRUCT);
    decl->decl.name_expr = name_expr;
    decl->block = block;
    return &decl->decl;
}

struct decl *
decl_make_type(struct expr *name_expr, struct expr *type)
{
    struct decl_type *decl;

    decl = decl_make(sizeof(struct decl_type), DECL_TYPE);
    decl->decl.name_expr = name_expr;
    decl->type_expr = type;
    return &decl->decl;
}

struct decl *
decl_make_module(struct expr *name_expr, struct expr *sig, struct expr *block)
{
    struct decl_module *decl;

    decl = decl_make(sizeof(struct decl_module), DECL_MODULE);
    decl->decl.name_expr = name_expr;
    decl->module.sig_expr = sig;
    decl->block = block;
    return &decl->decl;
}

struct decl *
decl_make_sig(struct expr *name_expr, struct expr *block)
{
    struct decl_sig *decl;

    decl = decl_make(sizeof(struct decl_sig), DECL_SIG);
    decl->decl.name_expr = name_expr;
    decl->block = block;
    return &decl->decl;
}

struct decl *
decl_make_import(struct expr *expr)
{
    struct decl_import *decl;

    decl = decl_make(sizeof(struct decl_import), DECL_IMPORT);
    decl->expr = expr;
    return &decl->decl;
}

struct decl *
decl_make_var(struct expr *name_expr, struct expr *type, struct expr *value,
              bool mutable)
{
    struct decl_var *decl;

    decl = decl_make(sizeof(struct decl_var), DECL_VAR);
    decl->decl.name_expr = name_expr;
    decl->type_expr = type;
    decl->value = value;
    decl->mutable = mutable;
    return &decl->decl;
}

struct decl *
decl_make_expr(struct expr *expr)
{
    struct decl_expr *decl;

    decl = decl_make(sizeof(struct decl_expr), DECL_EXPR);
    decl->expr = expr;
    return &decl->decl;
}

struct decl *
decl_make_attr(struct expr *name_expr, struct expr **args_expr,
               size_t args_count)
{
    struct decl_attr *decl;

    decl = decl_make(sizeof(struct decl_attr), DECL_ATTR);
    decl->decl.name_expr = name_expr;
    decl->attr.tag = ATTR_USER;
    decl->attr.decl = decl;
    decl->args_count = args_count;
    decl->args_expr = decl_copy_array(args_expr, args_count,
                                      sizeof(*args_expr));
    return &decl->decl;
}

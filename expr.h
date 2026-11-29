#ifndef _EXPR_H
#define _EXPR_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#include "symbol.h"
#include "type.h"
#include "span.h"
#include "value.h"

struct binding;

enum expr_tag {
    EXPR_INVALID,
    EXPR_LITERAL,
    EXPR_IDENT,
    EXPR_BINOP,
    EXPR_UNOP,
    EXPR_CALL,
    EXPR_INDEX,
    EXPR_ACCESS,
    EXPR_ARRAY,
    EXPR_STRUCT,
    EXPR_MACRO,
    /* Statement expressions */
    EXPR_BLOCK,
    EXPR_IF,
    EXPR_WHILE,
    EXPR_RETURN,
    EXPR_BREAK,
    EXPR_CONTINUE,
};

enum binop_tag {
    BINOP_INVALID,
    BINOP_EQ,
    BINOP_NOTEQ,
    BINOP_GT,
    BINOP_GTEQ,
    BINOP_LT,
    BINOP_LTEQ,
    BINOP_BOOL_OR,
    BINOP_BOOL_AND,
    BINOP_OR,
    BINOP_AND,
    BINOP_XOR,
    BINOP_SHL,
    BINOP_SHR,
    BINOP_ADD,
    BINOP_SUB,
    BINOP_MUL,
    BINOP_DIV,
    BINOP_MOD,
    BINOP_SET,
    BINOP_OR_SET,
    BINOP_AND_SET,
    BINOP_XOR_SET,
    BINOP_SHL_SET,
    BINOP_SHR_SET,
    BINOP_ADD_SET,
    BINOP_SUB_SET,
    BINOP_MUL_SET,
    BINOP_DIV_SET,
    BINOP_MOD_SET,
    BINOP_ARROW,
    BINOP_RANGE,
};

enum unop_tag {
    UNOP_INVALID,
    UNOP_ADDROF,
    UNOP_DEREF,
    UNOP_NEG,
    UNOP_NOT,
};

struct struct_init {
    struct expr_ident *field;
    struct expr *value;
    bool colon;
};

enum macro_tag {
    MACRO_INVALID,
    MACRO_EXPR,
    // Builtins
    MACRO_SIZEOF,
    MACRO_ALIGNOF,
    MACRO_COUNTOF,
    MACRO_CAST,
    MACRO_SLICE,
};

struct macro {
    enum macro_tag tag;
    union {
        struct expr *expr;
        int64_t value;
    };
};

struct expr {
    struct span span;
    struct type *type;
    enum expr_tag tag;
    struct value ctval;
};

struct expr_ident {
    struct expr expr;
    struct symbol *sym;
    struct binding *bind;
    unsigned slot;
};

struct expr_binop {
    struct expr expr;
    struct expr *op_lhs;
    struct expr *op_rhs;
    enum binop_tag binop;
};

struct expr_unop {
    struct expr expr;
    struct expr *op;
    enum unop_tag unop;
};

struct expr_call {
    struct expr expr;
    struct expr *op;
    size_t args_count;
    struct expr *args[];
};

struct expr_index {
    struct expr expr;
    struct expr *op;
    struct expr *index;
    unsigned slot;
};

struct expr_access {
    struct expr expr;
    struct expr *op;
    struct symbol *field;
    unsigned index;
    struct binding *bind;
};

struct expr_array {
    struct expr expr;
    unsigned slot;
    size_t args_count;
    struct expr *args[];
};

struct expr_struct {
    struct expr expr;
    struct expr *op;
    unsigned slot;
    size_t fields_count;
    struct struct_init fields[];
};

struct expr_macro {
    struct expr expr;
    struct symbol *name;
    struct expr *body;
    struct macro macro;
    size_t args_count;
    struct expr *args[];
};

struct decl;

struct expr_block {
    struct expr expr;
    size_t items_count;
    struct decl *items[];
};

struct expr_if {
    struct expr expr;
    struct expr *cond;
    struct expr *b_true;
    struct expr *b_false;
};

struct expr_while {
    struct expr expr;
    struct expr *cond;
    struct expr *body;
};

struct expr_return {
    struct expr expr;
    struct expr *value;
};

static inline struct binding *
expr_get_binding(struct expr *expr)
{
    if (expr->tag == EXPR_IDENT)
        return ((struct expr_ident *)expr)->bind;
    if (expr->tag == EXPR_ACCESS)
        return ((struct expr_access *)expr)->bind;
    return NULL;
}

static inline void
expr_set_span(struct expr *expr, struct span span)
{
    expr->span = span;
}

static inline void
expr_set_ctval(struct expr *expr, struct value ctval)
{
    expr->ctval = ctval;
}

struct expr *expr_make_literal(void);

struct expr *expr_make_ident(struct symbol *sym);

struct expr *expr_make_binop(struct expr *op_lhs, struct expr *op_rhs,
                             enum binop_tag binop);

struct expr *expr_make_unop(struct expr *op, enum unop_tag unop);

struct expr *expr_make_call(struct expr *op, size_t args_count);

struct expr *expr_make_index(struct expr *op, struct expr *index);

struct expr *expr_make_access(struct expr *op, struct symbol *field);

struct expr *expr_make_array(size_t args_count);

struct expr *expr_make_struct(struct expr *op, size_t fields_count);

struct expr *expr_make_macro(struct symbol *name, struct expr *body,
                             size_t args_count);

struct expr *expr_make_block(size_t items_count);

struct expr *expr_make_if(struct expr *cond, struct expr *b_true,
                          struct expr *b_false);

struct expr *expr_make_return(struct expr *value);

struct expr *expr_make_while(struct expr *cond, struct expr *body);

struct expr *expr_make_continue(void);

struct expr *expr_make_break(void);

bool expr_is_lvalue(const struct expr *expr);

bool expr_is_mem(const struct expr *expr);

bool expr_returns(const struct expr *expr);

#endif

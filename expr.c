#include <stdlib.h>
#include <limits.h>

#include "expr.h"
#include "decl.h"
#include "scope.h"
#include "arena.h"

static void *
expr_make(size_t size, enum expr_tag tag)
{
    struct expr *expr;

    expr = arena_alloc_zero(&arena_ast, size);
    expr->tag = tag;
    return expr;
}

struct expr *
expr_make_literal(void)
{
    return expr_make(sizeof(struct expr), EXPR_LITERAL);
}

struct expr *
expr_make_ident(struct symbol *sym)
{
    struct expr_ident *expr;

    expr = expr_make(sizeof(struct expr_ident), EXPR_IDENT);
    expr->sym = sym;
    return &expr->expr;
}

struct expr *
expr_make_binop(struct expr *op_lhs, struct expr *op_rhs, enum binop_tag binop)
{
    struct expr_binop *expr;

    expr = expr_make(sizeof(struct expr_binop), EXPR_BINOP);
    expr->binop = binop;
    expr->op_lhs = op_lhs;
    expr->op_rhs = op_rhs;
    return &expr->expr;
}

struct expr *
expr_make_unop(struct expr *op, enum unop_tag unop)
{
    struct expr_unop *expr;

    expr = expr_make(sizeof(struct expr_unop), EXPR_UNOP);
    expr->unop = unop;
    expr->op = op;
    return &expr->expr;
}

struct expr *
expr_make_call(struct expr *op, size_t args_count)
{
    struct expr_call *expr;
    size_t size;

    size = sizeof(struct expr_call) + args_count * sizeof(struct expr *);
    expr = expr_make(size, EXPR_CALL);
    expr->op = op;
    expr->args_count = args_count;
    return &expr->expr;
}

struct expr *
expr_make_index(struct expr *op, struct expr *index)
{
    struct expr_index *expr;

    expr = expr_make(sizeof(struct expr_index), EXPR_INDEX);
    expr->op = op;
    expr->index = index;
    return &expr->expr;
}

struct expr *
expr_make_access(struct expr *op, struct symbol *field)
{
    struct expr_access *expr;

    expr = expr_make(sizeof(struct expr_access), EXPR_ACCESS);
    expr->op = op;
    expr->field = field;
    return &expr->expr;
}

struct expr *
expr_make_array(size_t args_count)
{
    struct expr_array *expr;
    size_t size;

    size = sizeof(struct expr_array) + args_count * sizeof(struct expr *);
    expr = expr_make(size, EXPR_ARRAY);
    expr->args_count = args_count;
    return &expr->expr;
}

struct expr *
expr_make_struct(struct expr *op, size_t fields_count)
{
    struct expr_struct *expr;
    size_t size;

    size = sizeof(struct expr_struct) + fields_count * sizeof(struct struct_init);
    expr = expr_make(size, EXPR_STRUCT);
    expr->op = op;
    expr->fields_count = fields_count;
    return &expr->expr;
}

struct expr *
expr_make_sig(struct expr *block)
{
    struct expr_sig *expr;

    expr = expr_make(sizeof(struct expr_sig), EXPR_SIG);
    expr->block = block;
    return &expr->expr;
}

struct expr *
expr_make_macro(struct symbol *name, struct expr *body, size_t args_count)
{
    struct expr_macro *expr;
    size_t size;

    size = sizeof(struct expr_macro) + args_count * sizeof(struct expr *);
    expr = expr_make(size, EXPR_MACRO);
    expr->name = name;
    expr->body = body;
    expr->args_count = args_count;
    return &expr->expr;
}

struct expr *
expr_make_block(size_t items_count)
{
    struct expr_block *expr;
    size_t size;

    size = sizeof(struct expr_block) + items_count * sizeof(struct decl *);
    expr = expr_make(size, EXPR_BLOCK);
    expr->items_count = items_count;
    return &expr->expr;
}

struct expr *
expr_make_if(struct expr *cond, struct expr *b_true, struct expr *b_false)
{
    struct expr_if *expr;

    expr = expr_make(sizeof(struct expr_if), EXPR_IF);
    expr->cond = cond;
    expr->b_true = b_true;
    expr->b_false = b_false;
    return &expr->expr;
}

struct expr *
expr_make_return(struct expr *value)
{
    struct expr_return *expr;

    expr = expr_make(sizeof(struct expr_return), EXPR_RETURN);
    expr->value = value;
    return &expr->expr;
}

struct expr *
expr_make_while(struct expr *cond, struct expr *body)
{
    struct expr_while *expr;

    expr = expr_make(sizeof(struct expr_while), EXPR_WHILE);
    expr->cond = cond;
    expr->body = body;
    return &expr->expr;
}

struct expr *
expr_make_continue(void)
{
    return expr_make(sizeof(struct expr), EXPR_CONTINUE);
}

struct expr *
expr_make_break(void)
{
    return expr_make(sizeof(struct expr), EXPR_BREAK);
}

bool
expr_is_lvalue(const struct expr *expr)
{
    const struct expr_ident *ident;
    const struct expr_index *index;
    const struct expr_access *access;
    const struct expr_macro *macro;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            return ident->bind
                 ? !BIND_IS_CONST(ident->bind)
                 : ident->slot != UINT_MAX;

        case EXPR_INDEX:
            index = (const struct expr_index *)expr;
            if (index->index->type && TYPE_IS_RANGE(index->index->type))
                return false;
            if (index->op->type &&
                (TYPE_IS_PTR(index->op->type) ||
                 TYPE_IS_SLICE(index->op->type)))
                return true;
            return expr_is_lvalue(index->op);

        case EXPR_ACCESS:
            access = (const struct expr_access *)expr;
            if (access->bind && BIND_IS_CONST(access->bind))
                return false;
            if (access->op->type && TYPE_IS_PTR(access->op->type))
                return true;
            return expr_is_lvalue(access->op);

        case EXPR_UNOP:
            return ((const struct expr_unop *)expr)->unop == UNOP_DEREF;

        case EXPR_MACRO:
            macro = (const struct expr_macro *)expr;
            if (macro->macro.tag == MACRO_EXPR)
                return expr_is_lvalue(macro->macro.expr);
            /* fall through */

        default:
            return false;
    }
}

bool
expr_is_mem(const struct expr *expr)
{
    const struct expr_ident *ident;
    const struct expr_index *index;
    const struct expr_access *access;
    const struct expr_macro *macro;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            return ident->bind
                 ? !BIND_IS_CONST(ident->bind)
                 : ident->slot != UINT_MAX;

        case EXPR_ARRAY:
        case EXPR_STRUCT:
            return true;

        case EXPR_UNOP:
            return ((const struct expr_unop *)expr)->unop == UNOP_DEREF;

        case EXPR_INDEX:
            index = (const struct expr_index *)expr;
            if (index->index->type && TYPE_IS_RANGE(index->index->type))
                return false;
            if (index->op->type &&
                (TYPE_IS_PTR(index->op->type) ||
                 TYPE_IS_SLICE(index->op->type)))
                return true;
            return expr_is_mem(index->op);

        case EXPR_ACCESS:
            access = (const struct expr_access *)expr;
            if (access->bind && BIND_IS_CONST(access->bind))
                return false;
            if (access->op->type && TYPE_IS_PTR(access->op->type))
                return true;
            return expr_is_mem(access->op);

        case EXPR_MACRO:
            macro = (const struct expr_macro *)expr;
            if (macro->macro.tag == MACRO_EXPR)
                return expr_is_mem(macro->macro.expr);
            /* fall through */

        default:
            return false;
    }
}

unsigned
expr_lvalue_quals(const struct expr *expr)
{
    const struct expr_unop *unop;
    const struct expr_index *index;
    const struct expr_access *access;
    const struct expr_macro *macro;
    const struct type *type;

    switch (expr->tag) {
        case EXPR_IDENT:
            return ((const struct expr_ident *)expr)->is_let
                 ? TYPE_QUAL_CONST
                 : TYPE_QUAL_NONE;

        case EXPR_UNOP:
            unop = (const struct expr_unop *)expr;
            if (unop->unop == UNOP_DEREF && unop->op->type)
                return unop->op->type->quals;
            return TYPE_QUAL_NONE;

        case EXPR_INDEX:
            index = (const struct expr_index *)expr;
            if (!index->op->type ||
                (index->index->type && TYPE_IS_RANGE(index->index->type)))
                return TYPE_QUAL_NONE;
            if (TYPE_IS_PTR(index->op->type) ||
                TYPE_IS_SLICE(index->op->type))
                return index->op->type->quals;
            if (TYPE_IS_ARRAY(index->op->type))
                return expr_lvalue_quals(index->op);
            return TYPE_QUAL_NONE;

        case EXPR_ACCESS:
            access = (const struct expr_access *)expr;
            if (access->is_let)
                return TYPE_QUAL_CONST;
            if (access->bind) {
                return BIND_IS_LET(access->bind)
                     ? TYPE_QUAL_CONST
                     : TYPE_QUAL_NONE;
            }
            if (!access->op->type)
                return TYPE_QUAL_NONE;
            type = access->op->type;
            if (TYPE_IS_PTR(type)) {
                while (TYPE_IS_PTR(type->pointer))
                    type = type->pointer;
                return type->quals;
            }
            return expr_lvalue_quals(access->op);

        case EXPR_MACRO:
            macro = (const struct expr_macro *)expr;
            if (macro->macro.tag == MACRO_EXPR)
                return expr_lvalue_quals(macro->macro.expr);
            return TYPE_QUAL_NONE;

        default:
            return TYPE_QUAL_NONE;
    }
}

bool
expr_is_packed_field(const struct expr *expr)
{
    const struct expr_access *access;
    const struct expr_index *index;
    const struct expr_macro *macro;
    const struct type *type;

    switch (expr->tag) {
        case EXPR_ACCESS:
            access = (const struct expr_access *)expr;
            if (access->bind || !access->op->type)
                return false;

            type = access->op->type;
            if (TYPE_IS_PTR(type)) {
                while (TYPE_IS_PTR(type))
                    type = type->pointer;
                return TYPE_IS_STRUCT(type) && type->strukt.packed;
            }

            if (TYPE_IS_STRUCT(type) && type->strukt.packed)
                return true;

            return expr_is_packed_field(access->op);

        case EXPR_INDEX:
            index = (const struct expr_index *)expr;
            if (index->index->type && TYPE_IS_RANGE(index->index->type))
                return false;
            if (index->op->type && TYPE_IS_ARRAY(index->op->type))
                return expr_is_packed_field(index->op);
            return false;

        case EXPR_MACRO:
            macro = (const struct expr_macro *)expr;
            if (macro->macro.tag == MACRO_EXPR)
                return expr_is_packed_field(macro->macro.expr);
            return false;

        default:
            return false;
    }
}

bool
expr_returns(const struct expr *expr)
{
    struct decl_expr *d_expr;
    struct decl_var *d_var;
    struct expr_binop *binop;
    struct expr_block *block;
    struct expr_macro *macro;
    struct expr_call *call;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_if *e_if;
    size_t i;

    if (!expr)
        return false;

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_BREAK:
        case EXPR_CONTINUE:
            return false;

        case EXPR_IDENT:
            return expr->type && TYPE_IS_NEVER(expr->type);

        case EXPR_WHILE:
            return expr_returns(EXPR_AS_WHILE(expr)->cond);

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop == BINOP_BOOL_AND ||
                binop->binop == BINOP_BOOL_OR) {
                /*
                 * Short-circuiting operators might skip the rhs!
                 */
                return expr_returns(binop->op_lhs);
            }
            return expr_returns(binop->op_lhs)
                || expr_returns(binop->op_rhs);

        case EXPR_UNOP:
            return expr_returns(EXPR_AS_UNOP(expr)->op);

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            if (call->expr.type && TYPE_IS_NEVER(call->expr.type))
                return true;
            if (expr_returns(call->op))
                return true;

            for (i = 0; i < call->args_count; i++) {
                if (expr_returns(call->args[i]))
                    return true;
            }
            return false;

        case EXPR_INDEX:
            if (expr->type && TYPE_IS_NEVER(expr->type))
                return true;
            return expr_returns(EXPR_AS_INDEX(expr)->op)
                || expr_returns(EXPR_AS_INDEX(expr)->index);

        case EXPR_ACCESS:
            if (expr->type && TYPE_IS_NEVER(expr->type))
                return true;
            return expr_returns(EXPR_AS_ACCESS(expr)->op);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            for (i = 0; i < array->args_count; i++) {
                if (expr_returns(array->args[i]))
                    return true;
            }
            return false;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            for (i = 0; i < strukt->fields_count; i++) {
                if (expr_returns(strukt->fields[i].value))
                    return true;
            }
            return false;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->macro.tag == MACRO_EXPR)
                return expr_returns(macro->macro.expr);
            if (macro->macro.tag == MACRO_CAST)
                return expr_returns(macro->args[1]);
            if (macro->macro.tag == MACRO_SLICE ||
                macro->macro.tag == MACRO_FILL)
                return expr_returns(macro->args[0]);
            return false;

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            for (i = 0; i < block->items_count; i++) {
                if (DECL_IS_EXPR(block->items[i])) {
                    d_expr = DECL_AS_EXPR(block->items[i]);
                    if (expr_returns(d_expr->expr))
                        return true;
                } else if (DECL_IS_VAR(block->items[i])) {
                    d_var = DECL_AS_VAR(block->items[i]);
                    if (d_var->value && expr_returns(d_var->value))
                        return true;
                }
            }
            return false;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            if (expr_returns(e_if->cond))
                return true;
            return expr_returns(e_if->b_false)
                && expr_returns(e_if->b_true);

        case EXPR_RETURN:
            return true;

        default:
            return false;
    }
}

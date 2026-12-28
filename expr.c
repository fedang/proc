#include <stdlib.h>
#include <string.h>

#include "expr.h"
#include "decl.h"
#include "scope.h"
#include "arena.h"
#include "report.h"

static void *
expr_make(size_t size, enum expr_tag tag)
{
    struct expr *expr;

    expr = arena_alloc_zero(&arena_ast, size);
    expr->tag = tag;
    return expr;
}

static void *
expr_copy_array(const void *items, size_t count, size_t size)
{
    void *copy;

    if (count == 0)
        return NULL;

    copy = arena_alloc(&arena_ast, count * size);
    memcpy(copy, items, count * size);
    return copy;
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
expr_make_call(struct expr *op, struct expr **args, size_t args_count)
{
    struct expr_call *expr;

    expr = expr_make(sizeof(struct expr_call), EXPR_CALL);
    expr->op = op;
    expr->args_count = args_count;
    expr->args = expr_copy_array(args, args_count, sizeof(*args));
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
expr_make_array(struct expr **args, size_t args_count)
{
    struct expr_array *expr;

    expr = expr_make(sizeof(struct expr_array), EXPR_ARRAY);
    expr->args_count = args_count;
    expr->args = expr_copy_array(args, args_count, sizeof(*args));
    return &expr->expr;
}

struct expr *
expr_make_struct(struct expr *op, struct expr *block)
{
    struct expr_struct *expr;

    expr = expr_make(sizeof(struct expr_struct), EXPR_STRUCT);
    expr->op = op;
    expr->block = block;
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
expr_make_macro(struct expr *callee, struct expr *body,
                struct expr **args, size_t args_count)
{
    struct expr_macro *expr;

    expr = expr_make(sizeof(struct expr_macro), EXPR_MACRO);
    expr->callee = callee;
    expr->body = body;
    expr->args_count = args_count;
    expr->args = expr_copy_array(args, args_count, sizeof(*args));
    return &expr->expr;
}

struct expr *
expr_make_block(struct decl **items, size_t items_count)
{
    struct expr_block *expr;

    expr = expr_make(sizeof(struct expr_block), EXPR_BLOCK);
    expr->items_count = items_count;
    expr->items = expr_copy_array(items, items_count, sizeof(*items));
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
expr_make_yield(struct expr *value)
{
    struct expr_yield *expr;

    expr = expr_make(sizeof(struct expr_yield), EXPR_YIELD);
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

struct symbol *
expr_path_leaf(const struct expr *expr)
{
    if (EXPR_IS_IDENT(expr))
        return EXPR_AS_IDENT(expr)->sym;

    INVARIANT(EXPR_IS_ACCESS(expr));
    return EXPR_AS_ACCESS(expr)->field;
}

bool
expr_is_lvalue(const struct expr *expr)
{
    const struct expr_index *index;
    const struct expr_access *access;
    const struct expr_macro *macro;

    switch (expr->tag) {
        case EXPR_IDENT:
            return true;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            if (index->index->type && TYPE_IS_RANGE(index->index->type))
                return false;
            if (index->op->type &&
                (TYPE_IS_PTR(index->op->type) ||
                 TYPE_IS_SLICE(index->op->type)))
                return true;
            return expr_is_lvalue(index->op);

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind)
                return bind_is_value(access->bind);
            if (access->op->type && TYPE_IS_PTR(access->op->type))
                return true;
            return expr_is_lvalue(access->op);

        case EXPR_UNOP:
            return EXPR_AS_UNOP(expr)->unop == UNOP_DEREF;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return expr_is_lvalue(macro->expand);
            /* fall through */

        default:
            return false;
    }
}

bool
expr_is_mem(const struct expr *expr)
{
    const struct expr_index *index;
    const struct expr_access *access;
    const struct expr_macro *macro;

    switch (expr->tag) {
        case EXPR_IDENT:
        case EXPR_ARRAY:
        case EXPR_STRUCT:
            return true;

        case EXPR_UNOP:
            return EXPR_AS_UNOP(expr)->unop == UNOP_DEREF;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            if (index->index->type && TYPE_IS_RANGE(index->index->type))
                return false;
            if (index->op->type &&
                (TYPE_IS_PTR(index->op->type) ||
                 TYPE_IS_SLICE(index->op->type)))
                return true;
            return expr_is_mem(index->op);

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind)
                return BIND_IS_LINKED(access->bind);
            if (access->op->type && TYPE_IS_PTR(access->op->type))
                return true;
            return expr_is_mem(access->op);

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return expr_is_mem(macro->expand);
            /* fall through */

        default:
            return false;
    }
}

bool
expr_is_mutable(const struct expr *expr)
{
    const struct expr_access *access;
    const struct expr_macro *macro;

    switch (expr->tag) {
        case EXPR_IDENT:
            return EXPR_AS_IDENT(expr)->mutable;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind)
                return BIND_IS_MUTABLE(access->bind);
            return expr_is_mutable(access->op);

        case EXPR_INDEX:
            return expr_is_mutable(EXPR_AS_INDEX(expr)->op);

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return expr_is_mutable(macro->expand);
            if (macro->macro->tag == MACRO_SLICE)
                return expr_is_mutable(macro->args[0]);
            return true;

        default:
            return true;
    }
}

static bool
expr_stops(const struct expr *expr)
{
    if (!expr)
        return false;
    if (expr->type && TYPE_IS_NEVER(expr->type))
        return true;
    return expr_yields(expr);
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
    struct expr_return *e_ret;
    struct expr *item;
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
            if (expr_returns(binop->op_lhs))
                return true;
            if (expr_stops(binop->op_lhs))
                return false;
            return expr_returns(binop->op_rhs);

        case EXPR_UNOP:
            return expr_returns(EXPR_AS_UNOP(expr)->op);

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            if (expr_returns(call->op))
                return true;
            if (expr_stops(call->op))
                return false;

            for (i = 0; i < call->args_count; i++) {
                if (expr_returns(call->args[i]))
                    return true;
                if (expr_stops(call->args[i]))
                    return false;
            }

            /*
             * All operands complete normally, so a never result can only
             * come from a noreturn procedure return type.
             */
            return call->expr.type && TYPE_IS_NEVER(call->expr.type);

        case EXPR_INDEX:
            if (expr_returns(EXPR_AS_INDEX(expr)->op))
                return true;
            if (expr_stops(EXPR_AS_INDEX(expr)->op))
                return false;
            return expr_returns(EXPR_AS_INDEX(expr)->index);

        case EXPR_ACCESS:
            return expr_returns(EXPR_AS_ACCESS(expr)->op);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            for (i = 0; i < array->args_count; i++) {
                if (expr_returns(array->args[i]))
                    return true;
                if (expr_stops(array->args[i]))
                    return false;
            }
            return false;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            for (i = 0; i < strukt->fields_count; i++) {
                if (expr_returns(strukt->fields[i].value))
                    return true;
                if (expr_stops(strukt->fields[i].value))
                    return false;
            }
            return false;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return expr_returns(macro->expand);
            if (!macro->macro)
                return false;
            if (macro->macro->tag == MACRO_TRAP)
                return true;
            if (macro->macro->tag == MACRO_CAST)
                return expr_returns(macro->args[1]);
            if (macro->macro->tag == MACRO_SLICE ||
                macro->macro->tag == MACRO_FILL)
                return expr_returns(macro->args[0]);
            return false;

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            /*
             * A block that yields is typed as its explicit yield type, even
             * if a yield is unreachable, so it cannot be assumed to escape
             */
            if (block->yield_type)
                return false;

            for (i = 0; i < block->items_count; i++) {
                item = NULL;
                if (DECL_IS_EXPR(block->items[i])) {
                    d_expr = DECL_AS_EXPR(block->items[i]);
                    item = d_expr->expr;
                } else if (DECL_IS_VAR(block->items[i])) {
                    d_var = DECL_AS_VAR(block->items[i]);
                    item = d_var->value;
                }

                if (!item)
                    continue;
                if (expr_returns(item))
                    return true;
                if (expr_stops(item))
                    return false;
            }
            return false;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            if (expr_returns(e_if->cond))
                return true;
            if (expr_stops(e_if->cond))
                return false;
            return expr_returns(e_if->b_false)
                && expr_returns(e_if->b_true);

        case EXPR_RETURN:
            e_ret = EXPR_AS_RETURN(expr);
            if (!e_ret->value || expr_returns(e_ret->value))
                return true;
            return !expr_stops(e_ret->value);

        case EXPR_YIELD:
            return expr_returns(EXPR_AS_YIELD(expr)->value);

        default:
            return false;
    }
}

bool
expr_yields(const struct expr *expr)
{
    const struct expr_while *e_while;
    const struct expr_binop *binop;
    const struct expr_call *call;
    const struct expr_macro *macro;
    const struct expr_array *array;
    const struct expr_struct *strukt;
    const struct expr_if *e_if;
    size_t i;

    if (!expr)
        return false;

    switch (expr->tag) {
        case EXPR_YIELD:
            return true;

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop == BINOP_BOOL_AND ||
                binop->binop == BINOP_BOOL_OR) {
                /*
                 * Short-circuiting operators might skip the rhs!
                 */
                return expr_yields(binop->op_lhs);
            }
            return expr_yields(binop->op_lhs)
                || expr_yields(binop->op_rhs);

        case EXPR_UNOP:
            return expr_yields(EXPR_AS_UNOP(expr)->op);

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            if (expr_yields(call->op))
                return true;
            for (i = 0; i < call->args_count; i++) {
                if (expr_yields(call->args[i]))
                    return true;
            }
            return false;

        case EXPR_INDEX:
            return expr_yields(EXPR_AS_INDEX(expr)->op) ||
                   expr_yields(EXPR_AS_INDEX(expr)->index);

        case EXPR_ACCESS:
            return expr_yields(EXPR_AS_ACCESS(expr)->op);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            for (i = 0; i < array->args_count; i++) {
                if (expr_yields(array->args[i]))
                    return true;
            }
            return false;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            for (i = 0; i < strukt->fields_count; i++) {
                if (expr_yields(strukt->fields[i].value))
                    return true;
            }
            return false;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            if (expr_yields(e_if->cond))
                return true;
            return e_if->b_false
                && expr_yields(e_if->b_true)
                && expr_yields(e_if->b_false);

        case EXPR_WHILE:
            e_while = EXPR_AS_WHILE(expr);
            return expr_yields(e_while->cond);

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return expr_yields(macro->expand);
            if (!macro->macro)
                return false;
            if (macro->macro->tag == MACRO_CAST)
                return expr_yields(macro->args[1]);
            if (macro->macro->tag == MACRO_SLICE ||
                macro->macro->tag == MACRO_FILL)
                return expr_yields(macro->args[0]);
            return false;

        default:
            return false;
    }
}

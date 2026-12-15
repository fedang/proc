#include <stdlib.h>

#include "arena.h"
#include "eval.h"
#include "report.h"

#define DEFAULT_FUEL    1000

#define EVAL_REPORT(state, span, ...) \
    report_error(&(span), __VA_ARGS__)

#define EVAL_BURN(state) \
    do { \
        if ((state)->fuel == 0) \
            return EVAL_EXHAUSTED; \
        (state)->fuel--; \
    } while (false)

static struct value
eval_value_clone(struct value val)
{
    struct value copy;
    size_t i, count;

    if (val.tag != VALUE_AGGREGATE)
        return val;

    count = val.agg.count;
    copy = value_make_aggregate(count, NULL);
    for (i = 0; i < count; i++)
        copy.agg.items[i] = eval_value_clone(val.agg.items[i]);

    return copy;
}

struct eval_cell *
eval_cell_alloc(struct eval *state, struct environ *owner, struct value init)
{
    struct eval_cell *cell;

    cell = arena_alloc(&arena_blob, sizeof(struct eval_cell));
    cell->id = ++state->next_cell_id;
    cell->alive = true;
    cell->read_only = false;
    cell->slot = eval_value_clone(init);
    cell->next_in_env = NULL;

    if (owner) {
        cell->next_in_env = owner->cells;
        owner->cells = cell;
    }

    return cell;
}

void
eval_init(struct eval *state, struct checker *checker)
{
    state->checker = checker;
    state->env = NULL;
    state->ret_val = value_make_invalid();
    state->fuel = 0;
    state->depth = 0;
    state->next_cell_id = 0;
    state->allow_mutable_globals = false;
    state->touched_mutable_global = false;
}

void
eval_env_push(struct eval *state, struct environ *env)
{
    env->parent = state->env;
    env->cells = NULL;
    env->vars = NULL;
    env->vars_count = 0;
    env->vars_size = 0;
    state->env = env;
}

void
eval_env_pop(struct eval *state)
{
    struct environ *env;
    struct eval_cell *cell;

    assert(state->env != NULL);
    env = state->env;
    state->env = env->parent;

    for (cell = env->cells; cell != NULL; cell = cell->next_in_env)
        cell->alive = false;

    free(env->vars);
}

struct eval_cell *
eval_env_bind(struct eval *state, struct symbol *sym, struct value init)
{
    struct environ *env;
    struct eval_cell *cell;

    assert(state->env != NULL);
    env = state->env;

    cell = eval_cell_alloc(state, env, init);

    if (env->vars_count >= env->vars_size) {
        env->vars_size = env->vars_size ? env->vars_size * 2 : 16;
        env->vars = realloc(env->vars, env->vars_size * sizeof(struct named));
        assert(env->vars && "out of memory");
    }

    env->vars[env->vars_count].sym = sym;
    env->vars[env->vars_count].cell = cell;
    env->vars_count++;
    return cell;
}

struct eval_cell *
eval_env_lookup_cell(struct eval *state, struct symbol *sym)
{
    struct environ *env;
    size_t i;

    for (env = state->env; env != NULL; env = env->parent) {
        for (i = env->vars_count; i > 0; i--) {
            if (env->vars[i - 1].sym == sym)
                return env->vars[i - 1].cell;
        }
    }

    return NULL;
}

enum eval_status
eval_value_zero(struct eval *state, const struct type *type, struct value *out)
{
    enum eval_status status;
    struct value val;
    size_t i, count;

    EVAL_BURN(state);

    switch (type->tag) {
        case TYPE_VOID:
            *out = value_make_void();
            return EVAL_OK;

        case TYPE_BOOL:
            *out = value_make_bool(false);
            return EVAL_OK;

        case TYPE_INT:
        case TYPE_UINT:
        case TYPE_PTR:
            *out = value_from_u64(0);
            return EVAL_OK;

        case TYPE_RANGE:
            val = value_make_aggregate(2, NULL);
            val.agg.items[0] = value_from_u64(0);
            val.agg.items[1] = value_from_u64(0);
            *out = val;
            return EVAL_OK;

        case TYPE_SLICE:
            *out = value_make_slice(NULL, NULL, 0, 0);
            return EVAL_OK;

        case TYPE_ARRAY:
            count = type->array.count;
            if (count > state->fuel)
                return EVAL_EXHAUSTED;

            val = value_make_aggregate(count, NULL);
            for (i = 0; i < count; i++) {
                status = eval_value_zero(state, type->array.item,
                                         &val.agg.items[i]);
                if (status != EVAL_OK)
                    return status;
            }
            *out = val;
            return EVAL_OK;

        case TYPE_STRUCT:
            count = type->strukt.fields_count;
            if (count > state->fuel)
                return EVAL_EXHAUSTED;

            val = value_make_aggregate(count, NULL);
            for (i = 0; i < count; i++) {
                status = eval_value_zero(state,
                                         type->strukt.fields[i].type,
                                         &val.agg.items[i]);
                if (status != EVAL_OK)
                    return status;
            }
            *out = val;
            return EVAL_OK;

        default:
            return EVAL_NOT_CONST;
    }
}

static int64_t
eval_normalize(struct type *type, int64_t val)
{
    size_t bits;
    uint64_t mask, tmp;

    /*
     * Don't change the value while in an untyped contex (e.g. array sizes)
     */
    switch (type->tag) {
        case TYPE_INT:
        case TYPE_UINT:
        case TYPE_PTR:
            break;

        case TYPE_BOOL:
            return val ? 1 : 0;

        default:
            return val;
    }

    bits = type_bit_width(type);
    if (bits >= 64)
        return val;

    mask = (1ULL << bits) - 1;
    tmp = (uint64_t)val & mask;

    if (TYPE_IS_INT(type) && (tmp & (1ULL << (bits - 1))))
        return (int64_t)(tmp | ~mask);

    return (int64_t)tmp;
}

static enum eval_status eval_expr(struct eval *state, struct expr *expr,
                                  struct value *out);

static enum eval_status
eval_expr_unop(struct eval *state, struct expr_unop *expr, struct value *out)
{
    enum eval_status status;

    status = eval_expr(state, expr->op, out);
    if (status != EVAL_OK)
        return status;

    switch (expr->unop) {
        case UNOP_NEG:
            assert(out->tag == VALUE_INTEGER);
            if (TYPE_IS_UINT(expr->expr.type) ||
                TYPE_IS_PTR(expr->expr.type)) {
                *out = value_from_i64(eval_normalize(expr->expr.type,
                                                     (int64_t)(0ULL - value_to_i64(*out))));
                return EVAL_OK;
            }
            if (expr->expr.type && !type_is_invalid(expr->expr.type) &&
                !TYPE_IS_ANY_INT(expr->expr.type) &&
                !value_fits_type(value_negate(*out), expr->expr.type)) {
                EVAL_REPORT(state, expr->expr.span,
                            "Integer overflow in constant expression\n");
                return EVAL_ERROR;
            }
            *out = value_negate(*out);
            return EVAL_OK;

        case UNOP_NOT:
            if (out->tag == VALUE_BOOL) {
                *out = value_make_bool(value_is_zero(*out));
                return EVAL_OK;
            }
            assert(out->tag == VALUE_INTEGER);
            *out = value_from_i64(eval_normalize(expr->expr.type,
                                                (int64_t)(~value_to_u64(*out))));
            return EVAL_OK;

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_binop_arith(struct eval *state, struct expr_binop *expr,
                 int64_t lhs, int64_t rhs, struct value *out)
{
    size_t width;
    int64_t result, min_val;
    uint64_t u_lhs, u_rhs;
    bool unsigned_op;

    // XXX
    width = !TYPE_IS_ANY_INT(expr->expr.type)
          ? type_bit_width(expr->expr.type)
          : 64;

    unsigned_op = TYPE_IS_UINT(expr->expr.type)
               || TYPE_IS_PTR(expr->expr.type);

    min_val = width >= 64 ? INT64_MIN : -(1LL << (width - 1));
    u_lhs = (uint64_t)lhs;
    u_rhs = (uint64_t)rhs;

    switch (expr->binop) {
        case BINOP_ADD:
            result = (int64_t)(u_lhs + u_rhs);
            break;

        case BINOP_SUB:
            result = (int64_t)(u_lhs - u_rhs);
            break;

        case BINOP_MUL:
            result = (int64_t)(u_lhs * u_rhs);
            break;

        case BINOP_DIV:
            if (rhs == 0) {
                EVAL_REPORT(state, expr->expr.span,
                            "Division by zero in constant expression\n");
                return EVAL_ERROR;
            }
            if (!unsigned_op && lhs == min_val && rhs == -1) {
                EVAL_REPORT(state, expr->expr.span,
                            "Integer overflow in constant expression\n");
                return EVAL_ERROR;
            }
            result = unsigned_op ? (int64_t)(u_lhs / u_rhs) : lhs / rhs;
            break;

        case BINOP_MOD:
            if (rhs == 0) {
                EVAL_REPORT(state, expr->expr.span,
                            "Modulo by zero in constant expression\n");
                return EVAL_ERROR;
            }
            if (!unsigned_op && lhs == min_val && rhs == -1) {
                EVAL_REPORT(state, expr->expr.span,
                            "Integer overflow in constant expression\n");
                return EVAL_ERROR;
            }
            result = unsigned_op ? (int64_t)(u_lhs % u_rhs) : lhs % rhs;
            break;

        case BINOP_SHL:
            if (rhs < 0 || (size_t)rhs >= width) {
                EVAL_REPORT(state, expr->expr.span,
                            "Shift amount out of bounds in constant expression\n");
                return EVAL_ERROR;
            }
            result = (int64_t)(u_lhs << rhs);
            break;

        case BINOP_SHR:
            if (rhs < 0 || (size_t)rhs >= width) {
                EVAL_REPORT(state, expr->expr.span,
                            "Shift amount out of bounds in constant expression\n");
                return EVAL_ERROR;
            }
            result = unsigned_op ? (int64_t)(u_lhs >> rhs) : lhs >> rhs;
            break;

        case BINOP_OR:
            result = (int64_t)(u_lhs | u_rhs);
            break;

        case BINOP_AND:
            result = (int64_t)(u_lhs & u_rhs);
            break;

        case BINOP_XOR:
            result = (int64_t)(u_lhs ^ u_rhs);
            break;

        default:
            return EVAL_NOT_CONST;
    }

    *out = value_from_i64(eval_normalize(expr->expr.type, result));
    return EVAL_OK;
}

static enum eval_status
eval_binop_compare(struct eval *state, struct expr_binop *expr,
                   int64_t lhs, int64_t rhs, struct value *out)
{
    uint64_t u_lhs, u_rhs;
    bool unsigned_op;

    unsigned_op = TYPE_IS_UINT(expr->op_lhs->type)
               || TYPE_IS_PTR(expr->op_lhs->type);

    u_lhs = (uint64_t)lhs;
    u_rhs = (uint64_t)rhs;

    switch (expr->binop) {
        case BINOP_EQ:
            *out = value_make_bool(lhs == rhs);
            return EVAL_OK;

        case BINOP_NOTEQ:
            *out = value_make_bool(lhs != rhs);
            return EVAL_OK;

        case BINOP_GT:
            *out = value_make_bool(unsigned_op ? u_lhs >  u_rhs : lhs >  rhs);
            return EVAL_OK;

        case BINOP_GTEQ:
            *out = value_make_bool(unsigned_op ? u_lhs >= u_rhs : lhs >= rhs);
            return EVAL_OK;

        case BINOP_LT:
            *out = value_make_bool(unsigned_op ? u_lhs <  u_rhs : lhs <  rhs);
            return EVAL_OK;

        case BINOP_LTEQ:
            *out = value_make_bool(unsigned_op ? u_lhs <= u_rhs : lhs <= rhs);
            return EVAL_OK;

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_expr_binop(struct eval *state, struct expr_binop *expr, struct value *out)
{
    enum eval_status status;
    struct value lhs, rhs;

    status = eval_expr(state, expr->op_lhs, &lhs);
    if (status != EVAL_OK)
        return status;

    /*
     * Short-circuit logic for && and ||
     */
    if (expr->binop == BINOP_BOOL_AND) {
        assert(lhs.tag == VALUE_BOOL);
        if (value_is_zero(lhs)) {
            *out = value_make_bool(false);
            return EVAL_OK;
        }
    } else if (expr->binop == BINOP_BOOL_OR) {
        assert(lhs.tag == VALUE_BOOL);
        if (!value_is_zero(lhs)) {
            *out = value_make_bool(true);
            return EVAL_OK;
        }
    }

    status = eval_expr(state, expr->op_rhs, &rhs);
    if (status != EVAL_OK)
        return status;

    if (expr->binop == BINOP_BOOL_AND || expr->binop == BINOP_BOOL_OR) {
        assert(lhs.tag == VALUE_BOOL && rhs.tag == VALUE_BOOL);
        *out = value_make_bool(!value_is_zero(rhs));
        return EVAL_OK;
    }

    if (expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ) {
        if (lhs.tag != VALUE_INTEGER && lhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        if (rhs.tag != VALUE_INTEGER && rhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        return eval_binop_compare(state, expr, value_to_i64(lhs), value_to_i64(rhs), out);
    }

    if (expr->binop == BINOP_RANGE || expr->binop == BINOP_ARROW)
        return EVAL_NOT_CONST;

    if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER)
        return EVAL_NOT_CONST;

    return eval_binop_arith(state, expr, value_to_i64(lhs), value_to_i64(rhs), out);
}

static enum eval_status
eval_expr_macro(struct eval *state, struct expr_macro *expr, struct value *out)
{
    enum eval_status status;
    struct value op;

    switch (expr->macro.tag) {
        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            *out = expr->macro.value;
            return EVAL_OK;

        case MACRO_ZERO:
            switch (expr->expr.type->tag) {
                case TYPE_INT:
                case TYPE_UINT:
                case TYPE_PTR:
                    *out = value_from_u64(0);
                    return EVAL_OK;

                case TYPE_BOOL:
                    *out = value_make_bool(false);
                    return EVAL_OK;

                case TYPE_VOID:
                    *out = value_make_void();
                    return EVAL_OK;

                default:
                    return EVAL_NOT_CONST;
            }

        case MACRO_CAST:
            status = eval_expr(state, expr->args[1], &op);
            if (status != EVAL_OK)
                return status;

            if (op.tag != VALUE_INTEGER && op.tag != VALUE_BOOL)
                return EVAL_NOT_CONST;

            switch (expr->expr.type->tag) {
                case TYPE_INT:
                case TYPE_UINT:
                case TYPE_PTR:
                    *out = value_from_i64(eval_normalize(expr->expr.type,
                                                         value_to_i64(op)));
                    return EVAL_OK;

                case TYPE_BOOL:
                    *out = value_make_bool(!value_is_zero(op));
                    return EVAL_OK;

                default:
                    return EVAL_NOT_CONST;
            }

        case MACRO_EXPR:
            if (!expr->macro.expr)
                return EVAL_NOT_CONST;
            return eval_expr(state, expr->macro.expr, out);

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_expr(struct eval *state, struct expr *expr, struct value *out)
{
    EVAL_BURN(state);

    if (expr->ctval.tag != VALUE_INVALID) {
        *out = expr->ctval;
        return EVAL_OK;
    }

    switch (expr->tag) {
        case EXPR_LITERAL:
            *out = expr->ctval;
            return EVAL_OK;

        case EXPR_UNOP:
            return eval_expr_unop(state, EXPR_AS_UNOP(expr), out);

        case EXPR_BINOP:
            return eval_expr_binop(state, EXPR_AS_BINOP(expr), out);

        case EXPR_MACRO:
            return eval_expr_macro(state, EXPR_AS_MACRO(expr), out);

        case EXPR_BLOCK:
            if (EXPR_AS_BLOCK(expr)->items_count == 0) {
                *out = value_make_void();
                return EVAL_OK;
            }
            return EVAL_NOT_CONST;

        default:
            return EVAL_NOT_CONST;
    }
}

enum eval_status
eval_try_ctval(struct eval *state, struct expr *expr)
{
    struct value ctval;
    enum eval_status status;

    /*
     * We already computed the compile-time value
     */
    if (expr->ctval.tag != VALUE_INVALID)
        return EVAL_OK;

    if (!expr->type || type_is_invalid(expr->type))
        return EVAL_ERROR;

    /*
     * Refill the steps limit. In the future this should be tweakable
     */
    state->fuel = DEFAULT_FUEL;

    status = eval_expr(state, expr, &ctval);
    if (status == EVAL_EXHAUSTED) {
        EVAL_REPORT(state, expr->span,
                    "Expression exceeded constant evaluation steps limit\n");
        return EVAL_ERROR;
    }

    if (status == EVAL_OK)
        expr->ctval = ctval;

    return status;
}

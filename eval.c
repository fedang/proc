#include <stdlib.h>

#include "eval.h"
#include "report.h"

#define DEFAULT_FUEL    1000

#define EVAL_BURN(state) \
    do { \
        if ((state)->fuel == 0) \
            return EVAL_EXHAUSTED; \
        (state)->fuel--; \
    } while (false)

void
eval_init(struct eval *state)
{
    state->env = NULL;
    state->fuel = 0;
}

void
eval_env_push(struct eval *state, struct environ *env)
{
    env->parent = state->env;
    env->vars = NULL;
    env->vars_count = 0;
    env->vars_size = 0;
    state->env = env;
}

void
eval_env_pop(struct eval *state)
{
    struct environ *env;

    INVARIANT(state->env != NULL, "Evaluation environment is not initialized");
    env = state->env;
    state->env = env->parent;
    free(env->vars);
}

void
eval_env_bind(struct eval *state, struct named var)
{
    struct environ *env;

    INVARIANT(state->env != NULL, "Evaluation environment is not initialized");
    env = state->env;

    if (env->vars_count >= env->vars_size) {
        env->vars_size = env->vars_size ? env->vars_size * 2 : 16;
        env->vars = realloc(env->vars, env->vars_size * sizeof(struct named));
        INVARIANT(env->vars, "Failed to allocate evaluation variables");
    }

    env->vars[env->vars_count] = var;
    env->vars_count++;
}

struct value *
eval_env_lookup(struct eval *state, struct symbol *sym)
{
    struct environ *env;
    size_t i;

    for (env = state->env; env; env = env->parent) {
        for (i = env->vars_count; i > 0; i--) {
            if (env->vars[i - 1].sym == sym)
                return &env->vars[i - 1].value;
        }
    }

    return NULL;
}

static struct value
eval_normalize_bits(struct type *type, uint64_t bits)
{
    size_t width;
    uint64_t mask;

    switch (type->tag) {
        case TYPE_BOOL:
            return value_make_bool(bits != 0);

        case TYPE_UINT:
        case TYPE_PTR:
            width = type_bit_width(type);
            mask = width >= 64 ? UINT64_MAX : (1ULL << width) - 1;
            bits &= mask;
            return value_make_integer(bits, false);

        case TYPE_INT:
            width = type_bit_width(type);
            mask = width >= 64 ? UINT64_MAX : (1ULL << width) - 1;
            bits &= mask;
            if (bits & (1ULL << (width - 1)))
                return value_make_integer(((~bits) & mask) + 1, true);
            return value_make_integer(bits, false);

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }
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
            INVARIANT(out->tag == VALUE_INTEGER);
            if (TYPE_IS_ANY_INT(expr->expr.type)) {
                *out = value_negate(*out);
                return EVAL_OK;
            }
            if (TYPE_IS_INT(expr->expr.type) &&
                !value_fits_type(value_negate(*out), expr->expr.type)) {
                report_error(&expr->expr.span,
                            "Integer overflow in constant expression");
                return EVAL_ERROR;
            }
            *out = eval_normalize_bits(expr->expr.type,
                                       0ULL - value_to_u64(*out));
            return EVAL_OK;

        case UNOP_NOT:
            if (out->tag == VALUE_BOOL) {
                *out = value_make_bool(value_is_zero(*out));
                return EVAL_OK;
            }
            INVARIANT(out->tag == VALUE_INTEGER);
            if (TYPE_IS_ANY_INT(expr->expr.type)) {
                if (value_is_negative(*out)) {
                    *out = value_make_integer(value_magnitude(*out) - 1, false);
                    return EVAL_OK;
                }
                if (value_magnitude(*out) == UINT64_MAX) {
                    report_error(&expr->expr.span,
                                "Integer overflow in constant expression");
                    return EVAL_ERROR;
                }
                *out = value_make_integer(value_magnitude(*out) + 1, true);
                return EVAL_OK;
            }
            *out = eval_normalize_bits(expr->expr.type,
                                       ~value_to_u64(*out));
            return EVAL_OK;

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_untyped_arith(struct eval *state, struct expr_binop *expr,
                   struct value lhs, struct value rhs, struct value *out)
{
    uint64_t lhs_mag, rhs_mag, result;
    bool lhs_neg, rhs_neg, neg;

    lhs_mag = value_magnitude(lhs);
    rhs_mag = value_magnitude(rhs);
    lhs_neg = value_is_negative(lhs);
    rhs_neg = value_is_negative(rhs);

    switch (expr->binop) {
        case BINOP_SUB:
            rhs_neg = rhs_mag != 0 && !rhs_neg;
            /* fall through */

        case BINOP_ADD:
            if (lhs_neg == rhs_neg) {
                if (lhs_mag > UINT64_MAX - rhs_mag) {
                    report_error(&expr->expr.span,
                                "Integer overflow in constant expression");
                    return EVAL_ERROR;
                }
                *out = value_make_integer(lhs_mag + rhs_mag, lhs_neg);
            } else if (lhs_mag >= rhs_mag) {
                *out = value_make_integer(lhs_mag - rhs_mag, lhs_neg);
            } else {
                *out = value_make_integer(rhs_mag - lhs_mag, rhs_neg);
            }
            return EVAL_OK;

        case BINOP_MUL:
            if (lhs_mag != 0 && rhs_mag > UINT64_MAX / lhs_mag) {
                report_error(&expr->expr.span,
                            "Integer overflow in constant expression");
                return EVAL_ERROR;
            }
            *out = value_make_integer(lhs_mag * rhs_mag, lhs_neg != rhs_neg);
            return EVAL_OK;

        case BINOP_DIV:
            if (rhs_mag == 0) {
                report_error(&expr->expr.span,
                            "Division by zero in constant expression");
                return EVAL_ERROR;
            }
            *out = value_make_integer(lhs_mag / rhs_mag, lhs_neg != rhs_neg);
            return EVAL_OK;

        case BINOP_MOD:
            if (rhs_mag == 0) {
                report_error(&expr->expr.span,
                            "Modulo by zero in constant expression");
                return EVAL_ERROR;
            }
            *out = value_make_integer(lhs_mag % rhs_mag, lhs_neg);
            return EVAL_OK;

        case BINOP_SHL:
            if (rhs_neg || rhs_mag >= 64) {
                report_error(&expr->expr.span,
                            "Shift amount out of bounds in constant expression");
                return EVAL_ERROR;
            }
            if (rhs_mag > 0 && lhs_mag > (UINT64_MAX >> rhs_mag)) {
                report_error(&expr->expr.span,
                            "Integer overflow in constant expression");
                return EVAL_ERROR;
            }
            *out = value_make_integer(lhs_mag << rhs_mag, lhs_neg);
            return EVAL_OK;

        case BINOP_SHR:
            if (rhs_neg || rhs_mag >= 64) {
                report_error(&expr->expr.span,
                            "Shift amount out of bounds in constant expression");
                return EVAL_ERROR;
            }
            result = lhs_neg ? (((lhs_mag - 1) >> rhs_mag) + 1)
                          : (lhs_mag >> rhs_mag);
            *out = value_make_integer(result, lhs_neg);
            return EVAL_OK;

        case BINOP_OR:
            result = value_to_u64(lhs) | value_to_u64(rhs);
            neg = lhs_neg || rhs_neg;
            break;

        case BINOP_AND:
            result = value_to_u64(lhs) & value_to_u64(rhs);
            neg = lhs_neg && rhs_neg;
            break;

        case BINOP_XOR:
            result = value_to_u64(lhs) ^ value_to_u64(rhs);
            neg = lhs_neg != rhs_neg;
            break;

        default:
            return EVAL_NOT_CONST;
    }

    if (neg) {
        if (result == 0) {
            report_error(&expr->expr.span,
                        "Integer overflow in constant expression");
            return EVAL_ERROR;
        }
        *out = value_make_integer(0ULL - result, true);
    } else {
        *out = value_make_integer(result, false);
    }
    return EVAL_OK;
}

static enum eval_status
eval_binop_arith(struct eval *state, struct expr_binop *expr,
                 struct value lhs, struct value rhs, struct value *out)
{
    size_t width;
    uint64_t u_lhs, u_rhs, result;
    bool unsigned_op;

    if (TYPE_IS_ANY_INT(expr->expr.type))
        return eval_untyped_arith(state, expr, lhs, rhs, out);

    width = type_bit_width(expr->expr.type);
    unsigned_op = TYPE_IS_UINT(expr->expr.type)
               || TYPE_IS_PTR(expr->expr.type);

    u_lhs = value_to_u64(lhs);
    u_rhs = value_to_u64(rhs);

    switch (expr->binop) {
        case BINOP_ADD:
            result = u_lhs + u_rhs;
            break;

        case BINOP_SUB:
            result = u_lhs - u_rhs;
            break;

        case BINOP_MUL:
            result = u_lhs * u_rhs;
            break;

        case BINOP_DIV:
            if (value_is_zero(rhs)) {
                report_error(&expr->expr.span,
                            "Division by zero in constant expression");
                return EVAL_ERROR;
            }
            if (!unsigned_op) {
                if (value_is_negative(lhs) && value_magnitude(lhs) == (1ULL << (width - 1)) &&
                    value_is_negative(rhs) && value_magnitude(rhs) == 1) {
                    report_error(&expr->expr.span,
                                "Integer overflow in constant expression");
                    return EVAL_ERROR;
                }
                result = value_magnitude(lhs) / value_magnitude(rhs);
                if (value_is_negative(lhs) != value_is_negative(rhs))
                    result = 0ULL - result;
                break;
            }
            result = u_lhs / u_rhs;
            break;

        case BINOP_MOD:
            if (value_is_zero(rhs)) {
                report_error(&expr->expr.span,
                            "Modulo by zero in constant expression");
                return EVAL_ERROR;
            }
            if (!unsigned_op) {
                if (value_is_negative(lhs) && value_magnitude(lhs) == (1ULL << (width - 1)) &&
                    value_is_negative(rhs) && value_magnitude(rhs) == 1) {
                    report_error(&expr->expr.span,
                                "Integer overflow in constant expression");
                    return EVAL_ERROR;
                }
                result = value_magnitude(lhs) % value_magnitude(rhs);
                if (value_is_negative(lhs))
                    result = 0ULL - result;
                break;
            }
            result = u_lhs % u_rhs;
            break;

        case BINOP_SHL:
            if (value_is_negative(rhs) || value_magnitude(rhs) >= width) {
                report_error(&expr->expr.span,
                            "Shift amount out of bounds in constant expression");
                return EVAL_ERROR;
            }
            result = u_lhs << value_magnitude(rhs);
            break;

        case BINOP_SHR:
            if (value_is_negative(rhs) || value_magnitude(rhs) >= width) {
                report_error(&expr->expr.span,
                            "Shift amount out of bounds in constant expression");
                return EVAL_ERROR;
            }
            result = !unsigned_op && value_is_negative(lhs)
                   ? ~((~u_lhs) >> value_magnitude(rhs))
                   : u_lhs >> value_magnitude(rhs);
            break;

        case BINOP_OR:
            result = u_lhs | u_rhs;
            break;

        case BINOP_AND:
            result = u_lhs & u_rhs;
            break;

        case BINOP_XOR:
            result = u_lhs ^ u_rhs;
            break;

        default:
            return EVAL_NOT_CONST;
    }

    *out = eval_normalize_bits(expr->expr.type, result);
    return EVAL_OK;
}

static enum eval_status
eval_binop_compare(struct eval *state, struct expr_binop *expr,
                   struct value lhs, struct value rhs, struct value *out)
{
    bool lhs_neg, rhs_neg;
    int cmp;

    lhs_neg = value_is_negative(lhs);
    rhs_neg = value_is_negative(rhs);

    if (lhs_neg != rhs_neg) {
        cmp = lhs_neg ? -1 : 1;
    } else if (value_magnitude(lhs) == value_magnitude(rhs)) {
        cmp = 0;
    } else if (value_magnitude(lhs) < value_magnitude(rhs)) {
        cmp = lhs_neg ? 1 : -1;
    } else {
        cmp = lhs_neg ? -1 : 1;
    }

    switch (expr->binop) {
        case BINOP_EQ:
            *out = value_make_bool(cmp == 0);
            return EVAL_OK;

        case BINOP_NOTEQ:
            *out = value_make_bool(cmp != 0);
            return EVAL_OK;

        case BINOP_GT:
            *out = value_make_bool(cmp > 0);
            return EVAL_OK;

        case BINOP_GTEQ:
            *out = value_make_bool(cmp >= 0);
            return EVAL_OK;

        case BINOP_LT:
            *out = value_make_bool(cmp < 0);
            return EVAL_OK;

        case BINOP_LTEQ:
            *out = value_make_bool(cmp <= 0);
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
        INVARIANT(lhs.tag == VALUE_BOOL);
        if (value_is_zero(lhs)) {
            *out = value_make_bool(false);
            return EVAL_OK;
        }
    } else if (expr->binop == BINOP_BOOL_OR) {
        INVARIANT(lhs.tag == VALUE_BOOL);
        if (!value_is_zero(lhs)) {
            *out = value_make_bool(true);
            return EVAL_OK;
        }
    }

    status = eval_expr(state, expr->op_rhs, &rhs);
    if (status != EVAL_OK)
        return status;

    if (expr->binop == BINOP_BOOL_AND || expr->binop == BINOP_BOOL_OR) {
        INVARIANT(lhs.tag == VALUE_BOOL && rhs.tag == VALUE_BOOL);
        *out = value_make_bool(!value_is_zero(rhs));
        return EVAL_OK;
    }

    if (expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ) {
        if (lhs.tag != VALUE_INTEGER && lhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        if (rhs.tag != VALUE_INTEGER && rhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        return eval_binop_compare(state, expr, lhs, rhs, out);
    }

    if (expr->binop == BINOP_COLON ||
        expr->binop == BINOP_RANGE ||
        expr->binop == BINOP_ARROW)
        return EVAL_NOT_CONST;

    if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER)
        return EVAL_NOT_CONST;

    return eval_binop_arith(state, expr, lhs, rhs, out);
}

static enum eval_status
eval_expr_ident(struct eval *state, struct expr_ident *expr,
                struct value *out)
{
    struct value *slot;

    slot = eval_env_lookup(state, expr->sym);
    if (!slot)
        return EVAL_NOT_CONST;

    *out = *slot;
    return EVAL_OK;
}

static enum eval_status
eval_expr_return(struct eval *state, struct expr_return *expr,
                 struct value *out)
{
    enum eval_status status;

    if (!expr->value) {
        *out = value_make_void();
        return EVAL_RETURN;
    }

    status = eval_expr(state, expr->value, out);
    if (status != EVAL_OK)
        return status;

    return EVAL_RETURN;
}

static enum eval_status
eval_expr_block(struct eval *state, struct expr_block *expr,
                struct value *out)
{
    struct decl *item;
    enum eval_status status;
    size_t i;

    for (i = 0; i < expr->items_count; i++) {
        item = expr->items[i];
        if (!DECL_IS_EXPR(item))
            return EVAL_NOT_CONST;

        status = eval_expr(state, DECL_AS_EXPR(item)->expr, out);
        if (status != EVAL_OK)
            return status;
    }

    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_macro(struct eval *state, struct expr_macro *expr, struct value *out)
{
    enum eval_status status;
    struct value op;

    switch (expr->macro->tag) {
        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            *out = expr->expr.ctval;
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

            if (op.tag != VALUE_INTEGER && op.tag != VALUE_BOOL) {
                if (TYPE_IS_PTR(expr->expr.type) && op.tag == VALUE_STRING) {
                    *out = op;
                    return EVAL_OK;
                }
                return EVAL_NOT_CONST;
            }

            switch (expr->expr.type->tag) {
                case TYPE_INT:
                case TYPE_UINT:
                case TYPE_PTR:
                    *out = eval_normalize_bits(expr->expr.type, value_to_u64(op));
                    return EVAL_OK;

                case TYPE_BOOL:
                    *out = value_make_bool(!value_is_zero(op));
                    return EVAL_OK;

                default:
                    return EVAL_NOT_CONST;
            }

        case MACRO_EXPAND:
            if (!expr->expand)
                return EVAL_NOT_CONST;
            return eval_expr(state, expr->expand, out);

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_expr(struct eval *state, struct expr *expr, struct value *out)
{
    EVAL_BURN(state);

    switch (expr->tag) {
        case EXPR_LITERAL:
            *out = expr->ctval;
            return EVAL_OK;

        case EXPR_IDENT:
            return eval_expr_ident(state, EXPR_AS_IDENT(expr), out);

        case EXPR_UNOP:
            return eval_expr_unop(state, EXPR_AS_UNOP(expr), out);

        case EXPR_BINOP:
            return eval_expr_binop(state, EXPR_AS_BINOP(expr), out);

        case EXPR_MACRO:
            return eval_expr_macro(state, EXPR_AS_MACRO(expr), out);

        case EXPR_BLOCK:
            return eval_expr_block(state, EXPR_AS_BLOCK(expr), out);

        case EXPR_RETURN:
            return eval_expr_return(state, EXPR_AS_RETURN(expr), out);

        default:
            return EVAL_NOT_CONST;
    }
}

enum eval_status
eval_run(struct eval *state, struct expr *expr, struct value *out)
{
    enum eval_status status;

    /*
     * Refill the steps limit. In the future this should be tweakable
     */
    state->fuel = DEFAULT_FUEL;

    status = eval_expr(state, expr, out);
    if (status == EVAL_EXHAUSTED) {
        report_error(&expr->span,
                    "Expression exceeded constant evaluation steps limit");
        return EVAL_ERROR;
    }

    return status;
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

    status = eval_run(state, expr, &ctval);
    if (status == EVAL_OK)
        expr->ctval = ctval;

    return status;
}

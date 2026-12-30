#include <inttypes.h>
#include <stdlib.h>

#include "eval.h"
#include "report.h"
#include "scope.h"
#include "scratch.h"

#define DEFAULT_FUEL    1000
#define MAX_EVAL_DEPTH  64

#define EVAL_BURN(state) \
    do { \
        if ((state)->fuel == 0) \
            return EVAL_EXHAUSTED; \
        (state)->fuel--; \
    } while (false)

#define EVAL_UNSUPPORTED(state, span, ...) \
    do { \
        if (!(state)->strict) \
            return EVAL_NOT_CONST; \
        report_error((span), __VA_ARGS__); \
        return EVAL_ERROR; \
    } while (false)

void
eval_init(struct eval *state)
{
    cell_table_init(&state->cells);
    state->env = NULL;
    state->flow = value_make_invalid();
    state->fuel = 0;
    state->depth = 0;
    state->strict = false;
}

void
eval_env_push(struct eval *state, struct environ *env)
{
    env->parent = state->env;
    env->slots = NULL;
    env->slots_size = 0;
    state->env = env;
}

void
eval_env_pop(struct eval *state)
{
    struct environ *env;
    size_t i;

    INVARIANT(state->env != NULL, "Missing environment to pop");
    env = state->env;
    state->env = env->parent;

    for (i = 0; i < env->slots_size; i++) {
        if (!cell_is_invalid(env->slots[i]))
            cell_free(&state->cells, env->slots[i]);
    }
    free(env->slots);
}

void
eval_env_bind(struct eval *state, size_t slot, struct value value)
{
    struct environ *env;
    struct cell_ref *slots;
    size_t i, size;

    INVARIANT(state->env != NULL, "Missing environment to bind");
    INVARIANT(!VALUE_IS_INVALID(value),
              "Cannot bind an invalid value in evaluation environment");

    env = state->env;
    if (slot >= env->slots_size) {
        size = env->slots_size ? env->slots_size : 64;
        while (slot >= size)
            size *= 2;

        slots = realloc(env->slots, size * sizeof(*slots));
        INVARIANT(slots, "Failed to allocate evaluation slots");

        for (i = env->slots_size; i < size; i++)
            slots[i] = cell_get_invalid();

        env->slots = slots;
        env->slots_size = size;
    }

    if (!cell_is_invalid(env->slots[slot]))
        cell_free(&state->cells, env->slots[slot]);

    env->slots[slot] = cell_alloc(&state->cells, value);
}

bool
eval_env_lookup(struct eval *state, size_t slot, struct cell_ref *out)
{
    struct environ *env;
    struct value *value;

    INVARIANT(state->env != NULL, "Missing environment to lookup");
    env = state->env;

    if (slot >= env->slots_size || cell_is_invalid(env->slots[slot]))
        return false;

    value = cell_get(&state->cells, env->slots[slot]);
    INVARIANT(value, "Stale cell reference in evaluation environment");
    *out = env->slots[slot];
    return true;
}

static struct value
eval_expr_take(const struct expr *expr, struct value val)
{
    if (expr->ctval.tag != VALUE_INVALID)
        return value_clone(val);

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_ARRAY:
        case EXPR_STRUCT:
            return val;

        case EXPR_BINOP:
            if (EXPR_AS_BINOP(expr)->binop == BINOP_RANGE)
                return val;
            /* fall through */

        default:
            return value_clone(val);
    }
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
eval_aggregate_slot(struct eval *state, struct span span, struct value *agg,
                    int64_t index, struct value **out)
{
    if (!VALUE_IS_AGGREGATE(*agg)) {
        EVAL_UNSUPPORTED(state, &span,
                         "Expected an aggregate value in compile-time evaluation");
    }

    if (index < 0 || (size_t)index >= agg->agg.count) {
        report_error(&span,
                     "Index %" PRId64 " out of bounds in compile-time evaluation",
                     index);
        return EVAL_ERROR;
    }

    *out = &agg->agg.items[index];
    return EVAL_OK;
}

static enum eval_status
eval_lvalue(struct eval *state, struct expr *expr,
            struct value **out)
{
    struct value *base, idx_val, *slot;
    struct cell_ref ref;
    struct expr_ident *ident;
    struct expr_index *index;
    struct expr_access *access;
    struct expr *op;
    enum eval_status status;
    int64_t idx;

    expr = expr_expand(expr);

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            if (ident->bind || !eval_env_lookup(state, ident->slot, &ref)) {
                EVAL_UNSUPPORTED(state, &expr->span,
                                 "Cannot assign to '%pS' in compile-time evaluation",
                                 ident->sym);
            }

            slot = cell_get(&state->cells, ref);
            INVARIANT(slot, "Stale cell reference in evaluation environment");
            *out = slot;
            return EVAL_OK;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            status = eval_lvalue(state, index->op, &base);
            if (status != EVAL_OK)
                return status;

            status = eval_expr(state, index->index, &idx_val);
            if (status != EVAL_OK)
                return status;

            if (!VALUE_IS_INTEGER(idx_val)) {
                EVAL_UNSUPPORTED(state, &index->index->span,
                                 "Index expression must be an integer in compile-time evaluation");
            }
            idx = value_to_i64(idx_val);
            return eval_aggregate_slot(state, expr->span, base,
                                       idx, out);

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            status = eval_lvalue(state, access->op, &base);
            if (status != EVAL_OK)
                return status;

            op = expr_expand(access->op);
            if (!TYPE_IS_STRUCT(op->type)) {
                EVAL_UNSUPPORTED(state, &expr->span,
                                 "Only struct fields can be assigned in compile-time evaluation");
            }
            return eval_aggregate_slot(state, expr->span, base,
                                       access->index, out);

        default:
            EVAL_UNSUPPORTED(state, &expr->span,
                             "Cannot assign to this expression in compile-time evaluation");
    }
}

static enum eval_status
eval_expr_unop(struct eval *state, struct expr_unop *expr,
               struct value *out)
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
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Unary operator is not supported in compile-time evaluation");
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
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Operator is not supported in compile-time evaluation");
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
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Operator is not supported in compile-time evaluation");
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
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Comparison operator is not supported in compile-time evaluation");
    }
}

static enum eval_status
eval_expr_assign(struct eval *state, struct expr_binop *expr,
                 struct value *out)
{
    struct value *slot, rhs, lhs, result;
    struct expr *op_lhs;
    struct expr_binop op;
    enum eval_status status;

    op_lhs = expr_expand(expr->op_lhs);
    if (EXPR_IS_IDENT(op_lhs) &&
        EXPR_AS_IDENT(op_lhs)->sym == symbol_underscore) {
        status = eval_expr(state, expr->op_rhs, &rhs);
        if (status != EVAL_OK)
            return status;

        *out = value_make_void();
        return EVAL_OK;
    }

    status = eval_lvalue(state, expr->op_lhs, &slot);
    if (status != EVAL_OK)
        return status;

    status = eval_expr(state, expr->op_rhs, &rhs);
    if (status != EVAL_OK)
        return status;

    if (expr->binop == BINOP_SET) {
        *slot = eval_expr_take(expr->op_rhs, rhs);
        *out = value_make_void();
        return EVAL_OK;
    }

    lhs = *slot;
    if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Compound assignment requires integer operands in compile-time evaluation");
    }

    op = *expr;
    op.expr.type = expr->op_lhs->type;

    switch (expr->binop) {
        case BINOP_OR_SET:
            op.binop = BINOP_OR;
            break;

        case BINOP_AND_SET:
            op.binop = BINOP_AND;
            break;

        case BINOP_XOR_SET:
            op.binop = BINOP_XOR;
            break;

        case BINOP_SHL_SET:
            op.binop = BINOP_SHL;
            break;

        case BINOP_SHR_SET:
            op.binop = BINOP_SHR;
            break;

        case BINOP_ADD_SET:
            op.binop = BINOP_ADD;
            break;

        case BINOP_SUB_SET:
            op.binop = BINOP_SUB;
            break;

        case BINOP_MUL_SET:
            op.binop = BINOP_MUL;
            break;

        case BINOP_DIV_SET:
            op.binop = BINOP_DIV;
            break;

        case BINOP_MOD_SET:
            op.binop = BINOP_MOD;
            break;

        default:
            IMPOSSIBLE();
    }

    status = eval_binop_arith(state, &op, lhs, rhs, &result);
    if (status != EVAL_OK)
        return status;

    *slot = result;
    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_binop(struct eval *state, struct expr_binop *expr,
                struct value *out)
{
    enum eval_status status;
    struct value lhs, rhs;

    if (expr->binop >= BINOP_SET && expr->binop <= BINOP_MOD_SET)
        return eval_expr_assign(state, expr, out);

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
        if (lhs.tag != VALUE_INTEGER && lhs.tag != VALUE_BOOL) {
            EVAL_UNSUPPORTED(state, &expr->op_lhs->span,
                             "Comparison operands must be integer or bool in compile-time evaluation");
        }

        if (rhs.tag != VALUE_INTEGER && rhs.tag != VALUE_BOOL) {
            EVAL_UNSUPPORTED(state, &expr->op_rhs->span,
                             "Comparison operands must be integer or bool in compile-time evaluation");
        }

        return eval_binop_compare(state, expr, lhs, rhs, out);
    }

    INVARIANT(expr->binop != BINOP_COLON && expr->binop != BINOP_ARROW);
    if (expr->binop == BINOP_RANGE) {
        if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER) {
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Range operands must be integers in compile-time evaluation");
        }

        *out = value_make_aggregate(2, NULL);
        out->agg.items[0] = lhs;
        out->agg.items[1] = rhs;
        return EVAL_OK;
    }

    if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Arithmetic operands must be integers in compile-time evaluation");
    }

    return eval_binop_arith(state, expr, lhs, rhs, out);
}

static enum eval_status
eval_binding_value(struct eval *state, const struct span *span,
                   struct binding *bind, struct symbol *sym,
                   struct value *out)
{
    struct decl_var *var;

    INVARIANT(bind->decl,
              "Non-builtin binding is missing its declaration");

    if (!DECL_IS_VAR(bind->decl)) {
        EVAL_UNSUPPORTED(state, span,
                         "Cannot evaluate '%pS' at compile time",
                         sym);
    }

    var = DECL_AS_VAR(bind->decl);
    if (!var->value) {
        EVAL_UNSUPPORTED(state, span,
                         "Variable '%pS' has no initializer",
                         sym);
    }

    if (var->value->ctval.tag != VALUE_INVALID) {
        *out = var->value->ctval;
        return EVAL_OK;
    }

    EVAL_UNSUPPORTED(state, span,
                     "Variable '%pS' is not a compile-time constant",
                     sym);
}

static enum eval_status
eval_expr_ident(struct eval *state, struct expr_ident *expr,
                struct value *out)
{
    struct cell_ref ref;
    struct value *value;

    if (expr->bind)
        return eval_binding_value(state, &expr->expr.span, expr->bind,
                                  expr->sym, out);

    if (!eval_env_lookup(state, expr->slot, &ref)) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Variable '%pS' is not available at compile time",
                         expr->sym);
    }

    value = cell_get(&state->cells, ref);
    INVARIANT(value, "Stale cell reference in evaluation environment");
    *out = *value;
    return EVAL_OK;
}

static enum eval_status
eval_expr_index(struct eval *state, struct expr_index *expr,
                struct value *out)
{
    struct value op, idx, *slot;
    enum eval_status status;
    int64_t index;

    status = eval_expr(state, expr->op, &op);
    if (status != EVAL_OK)
        return status;

    if (!VALUE_IS_AGGREGATE(op)) {
        EVAL_UNSUPPORTED(state, &expr->op->span,
                         "Cannot index a non-aggregate value in compile-time evaluation");
    }

    status = eval_expr(state, expr->index, &idx);
    if (status != EVAL_OK)
        return status;

    if (!VALUE_IS_INTEGER(idx)) {
        EVAL_UNSUPPORTED(state, &expr->index->span,
                         "Index expression must be an integer in compile-time evaluation");
    }

    index = value_to_i64(idx);
    status = eval_aggregate_slot(state, expr->expr.span, &op, index, &slot);
    if (status != EVAL_OK)
        return status;

    *out = *slot;
    return EVAL_OK;
}

static enum eval_status
eval_expr_access(struct eval *state, struct expr_access *expr,
                 struct value *out)
{
    struct value op, *slot;
    enum eval_status status;

    if (expr->bind)
        return eval_binding_value(state, &expr->expr.span, expr->bind,
                                  expr->field, out);

    status = eval_expr(state, expr->op, &op);
    if (status != EVAL_OK)
        return status;

    if (TYPE_IS_SLICE(expr->op->type) && expr->field == symbol_len) {
        INVARIANT(VALUE_IS_AGGREGATE(op));
        *out = value_from_u64(op.agg.count);
        return EVAL_OK;
    }

    if (TYPE_IS_STRUCT(expr->op->type) || TYPE_IS_RANGE(expr->op->type)) {
        status = eval_aggregate_slot(state, expr->expr.span, &op,
                                     expr->index, &slot);
        if (status != EVAL_OK)
            return status;
        *out = *slot;
        return EVAL_OK;
    }

    EVAL_UNSUPPORTED(state, &expr->expr.span,
                     "This field access is not supported in compile-time evaluation");
}

static enum eval_status
eval_expr_array(struct eval *state, struct expr_array *expr,
                struct value *out)
{
    enum eval_status status;
    struct value item;
    size_t i;

    *out = value_make_aggregate(expr->args_count, NULL);
    for (i = 0; i < expr->args_count; i++) {
        status = eval_expr(state, expr->args[i], &item);
        if (status != EVAL_OK)
            return status;

        out->agg.items[i] = eval_expr_take(expr->args[i], item);
    }

    return EVAL_OK;
}

static enum eval_status
eval_expr_struct(struct eval *state, struct expr_struct *expr,
                 struct value *out)
{
    struct type *type;
    struct value item;
    struct struct_init *init;
    enum eval_status status;
    unsigned index;
    size_t i;

    type = expr->expr.type;
    if (!TYPE_IS_STRUCT(type)) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Expected a struct expression in compile-time evaluation");
    }

    *out = value_zero(type);
    for (i = 0; i < expr->fields_count; i++) {
        init = &expr->fields[i];

        if (!type_field_lookup(type, init->name, NULL, &index)) {
            EVAL_UNSUPPORTED(state, &init->name_expr->span,
                             "Unknown struct field '%pS' in compile-time evaluation",
                             init->name);
        }

        INVARIANT(index < out->agg.count,
                  "Struct field index is out of bounds");

        status = eval_expr(state, init->value, &item);
        if (status != EVAL_OK)
            return status;

        out->agg.items[index] = eval_expr_take(init->value, item);
    }

    return EVAL_OK;
}

static enum eval_status
eval_expr_call(struct eval *state, struct expr_call *expr,
               struct value *out)
{
    struct scratch_frame scratch;
    struct expr *op;
    struct binding *bind;
    struct decl_proc *proc;
    struct environ env;
    struct value *args;
    enum eval_status status;
    size_t i;

    op = expr_expand(expr->op);
    bind = expr_get_binding(op);
    if (!bind) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Cannot call this expression at compile time");
    }

    INVARIANT(bind->decl,
              "Non-builtin binding is missing its declaration");
    if (!DECL_IS_PROC(bind->decl)) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Cannot call this expression at compile time");
    }

    proc = DECL_AS_PROC(bind->decl);
    if (!proc->body) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Procedure '%pS' has no body and cannot be evaluated",
                         proc->decl.name);
    }

    if (expr->args_count != proc->args_count) {
        EVAL_UNSUPPORTED(state, &expr->expr.span,
                         "Procedure '%pS' argument count does not match",
                         proc->decl.name);
    }

    if (state->depth >= MAX_EVAL_DEPTH) {
        report_error(&expr->expr.span,
                     "Compile-time evaluation depth limit exceeded");
        return EVAL_ERROR;
    }

    scratch_begin(&scratch);
    args = expr->args_count
         ? scratch_alloc(&scratch, expr->args_count * sizeof(*args))
         : NULL;

    for (i = 0; i < expr->args_count; i++) {
        status = eval_expr(state, expr->args[i], &args[i]);
        if (status != EVAL_OK) {
            scratch_end(&scratch);
            return status;
        }
    }

    eval_env_push(state, &env);
    for (i = 0; i < expr->args_count; i++) {
        if (proc->args[i].name != symbol_underscore) {
            eval_env_bind(state, proc->args[i].slot,
                          value_clone(args[i]));
        }
    }
    scratch_end(&scratch);

    state->depth++;
    status = eval_expr(state, proc->body, out);
    state->depth--;
    eval_env_pop(state);

    if (status == EVAL_RETURN) {
        *out = state->flow;
        return EVAL_OK;
    }
    return status;
}

static enum eval_status
eval_expr_return(struct eval *state, struct expr_return *expr,
                 struct value *out)
{
    enum eval_status status;
    struct value val;

    if (!expr->value) {
        state->flow = value_make_void();
        return EVAL_RETURN;
    }

    status = eval_expr(state, expr->value, &val);
    if (status != EVAL_OK)
        return status;

    state->flow = val;
    return EVAL_RETURN;
}

static enum eval_status
eval_expr_yield(struct eval *state, struct expr_yield *expr,
                struct value *out)
{
    enum eval_status status;
    struct value val;

    if (!expr->value) {
        state->flow = value_make_void();
        return EVAL_YIELD;
    }

    status = eval_expr(state, expr->value, &val);
    if (status != EVAL_OK)
        return status;

    state->flow = val;
    return EVAL_YIELD;
}

static enum eval_status
eval_expr_block(struct eval *state, struct expr_block *expr,
                struct value *out)
{
    struct decl *item;
    enum eval_status status;
    struct decl_var *var;
    struct value val;
    size_t i;

    status = EVAL_OK;

    for (i = 0; i < expr->items_count; i++) {
        item = expr->items[i];
        if (DECL_IS_EXPR(item)) {
            status = eval_expr(state, DECL_AS_EXPR(item)->expr, &val);
            if (status != EVAL_OK)
                goto done;
        } else if (DECL_IS_VAR(item)) {
            var = DECL_AS_VAR(item);
            if (!var->value) {
                EVAL_UNSUPPORTED(state, &var->decl.span,
                                 "Variable '%pS' requires an initializer in compile-time evaluation",
                                 var->decl.name);
            }

            status = eval_expr(state, var->value, &val);
            if (status != EVAL_OK)
                goto done;

            if (var->decl.name != symbol_underscore) {
                eval_env_bind(state, var->slot,
                              eval_expr_take(var->value, val));
            }
        } else {
            EVAL_UNSUPPORTED(state, &item->span,
                             "Declaration is not supported in compile-time evaluation");
        }
    }

    *out = value_make_void();

done:
    if (status == EVAL_YIELD) {
        *out = state->flow;
        return EVAL_OK;
    }
    return status;
}

static enum eval_status eval_quote_expr(struct eval *state, struct expr *expr,
                                        struct expr **out, bool splice);

static enum eval_status
eval_quote_unquote(struct eval *state, struct expr_macro *macro,
                   struct expr *expr, struct expr **out)
{
    struct expr *copy;
    struct value val;
    enum eval_status status;

    status = eval_expr(state, macro->args[0], &val);
    if (status != EVAL_OK)
        return status;

    if (VALUE_IS_EXPR(val) && val.expr)
        return eval_quote_expr(state, val.expr, out, false);

    switch (val.tag) {
        case VALUE_INTEGER:
        case VALUE_BOOL:
        case VALUE_STRING:
            copy = expr_make_literal();
            copy->ctval = val;
            expr_set_span(copy, expr->span);
            expr_set_attrs(copy, expr->attrs);
            *out = copy;
            return EVAL_OK;

        default:
            report_error(&expr->span,
                         "Cannot unquote this value in @quote");
            return EVAL_ERROR;
    }
}

static enum eval_status
eval_quote_expr_list(struct eval *state, struct scratch_frame *scratch,
                     struct expr **args, size_t args_count, bool splice,
                     struct expr ***out_args, size_t *out_count);

static enum eval_status
eval_quote_decl(struct eval *state, struct decl *decl,
                struct decl **out, bool splice)
{
    struct scratch_frame scratch;
    struct decl_proc *proc;
    struct decl_macro *macro;
    struct decl_struct *strukt;
    struct decl_type *d_type;
    struct decl_attr *attr;
    struct decl_sig *sig;
    struct decl_module *mod;
    struct decl_import *import;
    struct decl_var *var;
    struct decl *copy;
    struct expr **args;
    struct expr *name_expr, *out_expr, *value, *body;
    size_t args_count;
    enum eval_status status;

    *out = NULL;
    if (!decl)
        return EVAL_OK;

    switch (decl->tag) {
        case DECL_EXPR:
            status = eval_quote_expr(state, DECL_AS_EXPR(decl)->expr,
                                     &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_expr(value);
            break;

        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, var->type_expr,
                                     &out_expr, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, var->value, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_var(name_expr, out_expr, value, var->mutable);
            break;

        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, proc->out_expr, &out_expr, splice);
            if (status != EVAL_OK)
                return status;

            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch, proc->args_expr,
                                          proc->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }

            status = eval_quote_expr(state, proc->body, &body, splice);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }

            copy = decl_make_proc(name_expr, out_expr, args, args_count, body);
            scratch_end(&scratch);
            break;

        case DECL_MACRO:
            macro = DECL_AS_MACRO(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, macro->out_expr, &out_expr, splice);
            if (status != EVAL_OK)
                return status;

            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch, macro->args_expr,
                                          macro->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }

            status = eval_quote_expr(state, macro->body, &body, splice);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }

            copy = decl_make_macro(name_expr, out_expr, args,
                                   args_count, body);
            scratch_end(&scratch);
            break;

        case DECL_STRUCT:
            strukt = DECL_AS_STRUCT(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, strukt->block, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_struct(name_expr, value);
            break;

        case DECL_TYPE:
            d_type = DECL_AS_TYPE(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, d_type->type_expr, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_type(name_expr, value);
            break;

        case DECL_ATTR:
            attr = DECL_AS_ATTR(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch, attr->args_expr,
                                          attr->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }

            copy = decl_make_attr(name_expr, args, args_count);
            scratch_end(&scratch);
            break;

        case DECL_SIG:
            sig = DECL_AS_SIG(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, sig->block, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_sig(name_expr, value);
            break;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            INVARIANT(decl->name_expr, "Declaration is missing a name");
            status = eval_quote_expr(state, decl->name_expr,
                                     &name_expr, true);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, mod->module.sig_expr,
                                     &out_expr, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, mod->block, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_module(name_expr, out_expr, value);
            break;

        case DECL_IMPORT:
            import = DECL_AS_IMPORT(decl);
            status = eval_quote_expr(state, import->expr, &value, splice);
            if (status != EVAL_OK)
                return status;

            copy = decl_make_import(value);
            break;

        default:
            EVAL_UNSUPPORTED(state, &decl->span,
                             "Cannot quote this declaration at compile time");
    }

    decl_set_span(copy, decl->span);
    decl_set_attrs(copy, decl->attrs);
    *out = copy;
    return EVAL_OK;
}

static enum eval_status
eval_quote_unsplice_value(struct eval *state, const struct expr *expr,
                          struct value *out)
{
    struct expr_macro *macro;
    enum eval_status status;

    macro = EXPR_AS_MACRO(expr);
    INVARIANT(!macro->body && macro->args_count == 1,
              "Unsplice call has invalid shape");

    status = eval_expr(state, macro->args[0], out);
    if (status != EVAL_OK)
        return status;

    if (!VALUE_IS_AGGREGATE(*out)) {
        report_error(&expr->span,
                     "Expected an '[expr]' value for @unsplice");
        return EVAL_ERROR;
    }

    return EVAL_OK;
}

static enum eval_status
eval_quote_expr_list(struct eval *state, struct scratch_frame *scratch,
                     struct expr **args, size_t args_count, bool splice,
                     struct expr ***out_args, size_t *out_count)
{
    struct macro *macro;
    struct expr **slot;
    struct value val;
    enum eval_status status;
    size_t count, i, j;

    count = 0;
    for (i = 0; i < args_count; i++) {
        macro = EXPR_IS_MACRO(args[i])
              ? EXPR_AS_MACRO(args[i])->macro
              : NULL;

        if (splice && macro && macro->tag == MACRO_UNSPLICE) {
            status = eval_quote_unsplice_value(state, args[i], &val);
            if (status != EVAL_OK)
                return status;

            for (j = 0; j < val.agg.count; j++) {
                INVARIANT(VALUE_IS_EXPR(val.agg.items[j]) && val.agg.items[j].expr,
                          "Expected only 'expr' elements during splicing");

                slot = scratch_append(scratch, sizeof(*slot));
                status = eval_quote_expr(state, val.agg.items[j].expr,
                                         slot, false);
                if (status != EVAL_OK)
                    return status;

                count++;
            }
            continue;
        }

        slot = scratch_append(scratch, sizeof(*slot));
        status = eval_quote_expr(state, args[i], slot, splice);
        if (status != EVAL_OK)
            return status;

        count++;
    }

    *out_args = scratch_data(scratch);
    *out_count = count;
    return EVAL_OK;
}

static enum eval_status
eval_quote_expr(struct eval *state, struct expr *expr,
                struct expr **out, bool splice)
{
    struct scratch_frame scratch;
    struct expr **args;
    struct expr *copy, *lhs, *rhs;
    struct expr_binop *binop;
    struct expr_unop *unop;
    struct expr_call *call;
    struct expr_index *index;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_sig *e_sig;
    struct expr_macro *macro;
    struct expr_block *block;
    struct expr_if *e_if;
    struct expr_while *e_while;
    struct expr_return *e_ret;
    struct expr_yield *e_yield;
    struct decl **items;
    enum eval_status status;
    size_t args_count;
    size_t i;

    *out = NULL;
    if (!expr)
        return EVAL_OK;

    switch (expr->tag) {
        case EXPR_LITERAL:
            copy = expr_make_literal();
            copy->ctval = expr->ctval;
            break;

        case EXPR_IDENT:
            copy = expr_make_ident(EXPR_AS_IDENT(expr)->sym);
            break;

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            status = eval_quote_expr(state, binop->op_lhs, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, binop->op_rhs, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_binop(lhs, rhs, binop->binop);
            break;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            status = eval_quote_expr(state, unop->op, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_unop(lhs, unop->unop);
            break;

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            status = eval_quote_expr(state, call->op, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch,
                                          call->args, call->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }
            copy = expr_make_call(lhs, args, args_count);
            scratch_end(&scratch);
            break;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            status = eval_quote_expr(state, index->op, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, index->index, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_index(lhs, rhs);
            break;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            status = eval_quote_expr(state, access->op, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_access(lhs, access->field);
            break;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch,
                                          array->args, array->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }
            copy = expr_make_array(args, args_count);
            scratch_end(&scratch);
            break;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            status = eval_quote_expr(state, strukt->op, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, strukt->block, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_struct(lhs, rhs);
            break;

        case EXPR_SIG:
            e_sig = EXPR_AS_SIG(expr);
            status = eval_quote_expr(state, e_sig->block, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_sig(lhs);
            break;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);

            /*
             * The @unquote builtin splices its value in place. Nested @quote
             * stays opaque so its inner unquotes belong to that quote, while
             * other macro calls remain part of the current template
             */
            if (splice && macro->macro &&
                macro->macro->tag == MACRO_UNQUOTE) {
                INVARIANT(!macro->body && macro->args_count == 1,
                          "Unquote call has invalid shape");
                return eval_quote_unquote(state, macro, expr, out);
            }

            if (splice && macro->macro &&
                macro->macro->tag == MACRO_UNSPLICE) {
                EVAL_UNSUPPORTED(state, &expr->span,
                                 "Cannot use '@unsplice' in this context in @quote");
            }

            if (macro->expand)
                return eval_quote_expr(state, macro->expand, out, splice);

            if (macro->macro && macro->macro->tag == MACRO_QUOTE)
                splice = false;

            status = eval_quote_expr(state, macro->callee, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, macro->body, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            scratch_begin(&scratch);
            status = eval_quote_expr_list(state, &scratch,
                                          macro->args, macro->args_count, splice,
                                          &args, &args_count);
            if (status != EVAL_OK) {
                scratch_end(&scratch);
                return status;
            }
            copy = expr_make_macro(lhs, rhs, args, args_count);
            scratch_end(&scratch);
            EXPR_AS_MACRO(copy)->macro = macro->macro;
            EXPR_AS_MACRO(copy)->bind = macro->bind;
            break;

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            scratch_begin(&scratch);
            items = scratch_alloc(&scratch,
                                  block->items_count * sizeof(*items));
            for (i = 0; i < block->items_count; i++) {
                status = eval_quote_decl(state, block->items[i],
                                         &items[i], splice);
                if (status != EVAL_OK) {
                    scratch_end(&scratch);
                    return status;
                }
            }
            copy = expr_make_block(items, block->items_count);
            scratch_end(&scratch);
            break;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            status = eval_quote_expr(state, e_if->cond, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, e_if->b_true, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_if(lhs, rhs, NULL);
            if (e_if->b_false) {
                status = eval_quote_expr(state, e_if->b_false, &lhs, splice);
                if (status != EVAL_OK)
                    return status;

                EXPR_AS_IF(copy)->b_false = lhs;
            }
            break;

        case EXPR_WHILE:
            e_while = EXPR_AS_WHILE(expr);
            status = eval_quote_expr(state, e_while->cond, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            status = eval_quote_expr(state, e_while->body, &rhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_while(lhs, rhs);
            break;

        case EXPR_RETURN:
            e_ret = EXPR_AS_RETURN(expr);
            status = eval_quote_expr(state, e_ret->value, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_return(lhs);
            break;

        case EXPR_YIELD:
            e_yield = EXPR_AS_YIELD(expr);
            status = eval_quote_expr(state, e_yield->value, &lhs, splice);
            if (status != EVAL_OK)
                return status;

            copy = expr_make_yield(lhs);
            break;

        case EXPR_BREAK:
            copy = expr_make_break();
            break;

        case EXPR_CONTINUE:
            copy = expr_make_continue();
            break;

        default:
            EVAL_UNSUPPORTED(state, &expr->span,
                             "Cannot quote this expression at compile time");
    }

    if (!copy) {
        EVAL_UNSUPPORTED(state, &expr->span,
                         "Cannot quote this expression at compile time");
    }

    expr_set_span(copy, expr->span);
    expr_set_attrs(copy, expr->attrs);
    *out = copy;
    return EVAL_OK;
}

static enum eval_status
eval_expr_macro(struct eval *state, struct expr_macro *expr,
                struct value *out)
{
    enum eval_status status;
    struct expr *target, *quoted;
    struct value op;
    size_t i;

    switch (expr->macro->tag) {
        case MACRO_QUOTE:
            target = expr->body ? expr->body : expr->args[0];
            INVARIANT(target != NULL, "Quote argument is missing");
            quoted = NULL;
            status = eval_quote_expr(state, target, &quoted, true);
            if (status != EVAL_OK)
                return status;

            *out = value_make_expr(quoted);
            return EVAL_OK;

        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            *out = expr->expr.ctval;
            return EVAL_OK;

        case MACRO_EVAL:
            target = expr->body ? expr->body : expr->args[0];
            INVARIANT(target != NULL, "Eval argument is missing");
            return eval_expr(state, target, out);

        case MACRO_TRAP:
            report_error(&expr->expr.span,
                         "Tried to evaluate '@trap' here");
            return EVAL_ERROR;

        case MACRO_ZERO:
        case MACRO_UNDEF:
            *out = value_zero(expr->expr.type);
            if (VALUE_IS_INVALID(*out)) {
                EVAL_UNSUPPORTED(state, &expr->expr.span,
                                 "Cannot evaluate '@%pS' for this type at compile time",
                                 expr_path_leaf(expr->callee));
            }
            return EVAL_OK;

        case MACRO_FILL:
            INVARIANT(!expr->body && expr->args_count >= 1 && expr->args_count <= 2);
            if (!TYPE_IS_ARRAY(expr->expr.type)) {
                EVAL_UNSUPPORTED(state, &expr->expr.span,
                                 "Expected an array type for @fill in compile-time evaluation");
            }

            status = eval_expr(state, expr->args[0], &op);
            if (status != EVAL_OK)
                return status;

            *out = value_make_aggregate(expr->expr.type->array.count, NULL);
            for (i = 0; i < out->agg.count; i++) {
                out->agg.items[i] = value_clone(op);
            }
            return EVAL_OK;

        case MACRO_CAST:
            status = eval_expr(state, expr->args[1], &op);
            if (status != EVAL_OK)
                return status;

            if (op.tag != VALUE_INTEGER && op.tag != VALUE_BOOL) {
                if (TYPE_IS_PTR(expr->expr.type) && op.tag == VALUE_STRING) {
                    *out = op;
                    return EVAL_OK;
                }
                EVAL_UNSUPPORTED(state, &expr->args[1]->span,
                                 "Cannot evaluate @cast of this value at compile time");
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
                    EVAL_UNSUPPORTED(state, &expr->expr.span,
                                     "Unsupported @cast target type in compile-time evaluation");
            }

        case MACRO_EXPAND:
            if (!expr->expand) {
                EVAL_UNSUPPORTED(state, &expr->expr.span,
                                 "Macro expansion is missing at compile time");
            }
            return eval_expr(state, expr->expand, out);

        default:
            EVAL_UNSUPPORTED(state, &expr->expr.span,
                             "Cannot evaluate builtin macro '@%pS' at compile time",
                             expr_path_leaf(expr->callee));
    }
}

static enum eval_status
eval_expr_if(struct eval *state, struct expr_if *expr,
             struct value *out)
{
    enum eval_status status;
    struct value cond;

    status = eval_expr(state, expr->cond, &cond);
    if (status != EVAL_OK)
        return status;

    INVARIANT(cond.tag == VALUE_BOOL);
    if (!value_is_zero(cond)) {
        status = eval_expr(state, expr->b_true, out);
    } else if (expr->b_false) {
        status = eval_expr(state, expr->b_false, out);
    } else {
        *out = value_make_void();
        status = EVAL_OK;
    }

    if (status != EVAL_OK)
        return status;

    if (TYPE_IS_VOID(expr->expr.type))
        *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_while(struct eval *state, struct expr_while *expr,
                struct value *out)
{
    enum eval_status status;
    struct value cond;

    while (true) {
        status = eval_expr(state, expr->cond, &cond);
        if (status != EVAL_OK)
            return status;

        INVARIANT(cond.tag == VALUE_BOOL);
        if (value_is_zero(cond))
            break;

        status = eval_expr(state, expr->body, out);
        if (status == EVAL_OK || status == EVAL_CONTINUE)
            continue;
        if (status == EVAL_BREAK)
            break;
        return status;
    }

    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr(struct eval *state, struct expr *expr, struct value *out)
{
    INVARIANT(expr->type && !type_is_invalid(expr->type));
    EVAL_BURN(state);

    /*
     * Use cached/folded constants directly
     */
    if (expr->ctval.tag != VALUE_INVALID) {
        *out = expr->ctval;
        return EVAL_OK;
    }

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

        case EXPR_INDEX:
            return eval_expr_index(state, EXPR_AS_INDEX(expr), out);

        case EXPR_ACCESS:
            return eval_expr_access(state, EXPR_AS_ACCESS(expr), out);

        case EXPR_ARRAY:
            return eval_expr_array(state, EXPR_AS_ARRAY(expr), out);

        case EXPR_STRUCT:
            return eval_expr_struct(state, EXPR_AS_STRUCT(expr), out);

        case EXPR_CALL:
            return eval_expr_call(state, EXPR_AS_CALL(expr), out);

        case EXPR_MACRO:
            return eval_expr_macro(state, EXPR_AS_MACRO(expr), out);

        case EXPR_BLOCK:
            return eval_expr_block(state, EXPR_AS_BLOCK(expr), out);

        case EXPR_IF:
            return eval_expr_if(state, EXPR_AS_IF(expr), out);

        case EXPR_WHILE:
            return eval_expr_while(state, EXPR_AS_WHILE(expr), out);

        case EXPR_RETURN:
            return eval_expr_return(state, EXPR_AS_RETURN(expr), out);

        case EXPR_YIELD:
            return eval_expr_yield(state, EXPR_AS_YIELD(expr), out);

        case EXPR_BREAK:
            *out = value_make_void();
            return EVAL_BREAK;

        case EXPR_CONTINUE:
            *out = value_make_void();
            return EVAL_CONTINUE;

        default:
            EVAL_UNSUPPORTED(state, &expr->span,
                             "Expression is not supported in compile-time evaluation");
    }
}

static enum eval_status
eval_run(struct eval *state, struct expr *expr, struct value *out,
         bool strict)
{
    enum eval_status status;
    bool saved;

    /*
     * Refill the steps limit. In the future this should be tweakable
     */
    state->fuel = DEFAULT_FUEL;
    INVARIANT(state->env != NULL, "Missing top-level environment");

    saved = state->strict;
    state->strict = strict;
    status = eval_expr(state, expr, out);
    state->strict = saved;

    switch (status) {
        case EVAL_OK:
        case EVAL_RETURN:
        case EVAL_ERROR:
            return status;

        case EVAL_NOT_CONST:
            INVARIANT(!strict);
            return status;

        case EVAL_YIELD:
            report_error(&expr->span,
                         "Unexpected control flow in constant expression");
            return EVAL_ERROR;

        case EVAL_BREAK:
        case EVAL_CONTINUE:
            report_error(&expr->span,
                         "Control flow outside of a loop in constant expression");
            return EVAL_ERROR;

        case EVAL_EXHAUSTED:
            report_error(&expr->span,
                        "Constant evaluation exceeded steps limit");
            return EVAL_ERROR;

        default:
            IMPOSSIBLE();
    }
}

enum eval_status
eval_body(struct eval *state, struct expr *expr, struct value *out,
          bool strict)
{
    enum eval_status status;

    status = eval_run(state, expr, out, strict);
    if (status == EVAL_RETURN) {
        *out = state->flow;
        return EVAL_OK;
    }
    return status;
}

enum eval_status
eval_value(struct eval *state, struct expr *expr, struct value *out,
           bool strict)
{
    enum eval_status status;

    status = eval_run(state, expr, out, strict);
    if (status == EVAL_RETURN) {
        report_error(&expr->span,
                    "Unexpected control flow in constant expression");
        return EVAL_ERROR;
    }
    return status;
}

enum eval_status
eval_cache_value(struct eval *state, struct expr *expr, bool strict)
{
    struct value ctval;
    struct environ env;
    enum eval_status status;

    /*
     * We already computed the compile-time value
     */
    if (expr->ctval.tag != VALUE_INVALID)
        return EVAL_OK;

    if (!expr->type || type_is_invalid(expr->type))
        return EVAL_ERROR;

    eval_env_push(state, &env);
    status = eval_value(state, expr, &ctval, strict);
    if (status == EVAL_OK) {
        expr->ctval = ctval;
    }
    eval_env_pop(state);
    return status;
}

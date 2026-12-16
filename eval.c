#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

#include "arena.h"
#include "checker.h"
#include "eval.h"
#include "scope.h"
#include "scratch.h"
#include "report.h"

#define DEFAULT_FUEL    1000000
#define PLUGIN_FUEL     10000000
#define MAX_EVAL_DEPTH  256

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

static bool
eval_value_has_cell_ptr(struct value val)
{
    size_t i;

    if (val.tag == VALUE_PTR)
        return true;

    if (val.tag == VALUE_AGGREGATE) {
        for (i = 0; i < val.agg.count; i++) {
            if (eval_value_has_cell_ptr(val.agg.items[i]))
                return true;
        }
    }

    return false;
}

static bool
eval_value_has_dead_cell(struct value val)
{
    size_t i;

    if (val.tag == VALUE_PTR)
        return val.ptr.cell != NULL && !val.ptr.cell->alive;

    if (val.tag == VALUE_SLICE)
        return val.slice.cell != NULL && !val.slice.cell->alive;

    if (val.tag == VALUE_AGGREGATE) {
        for (i = 0; i < val.agg.count; i++) {
            if (eval_value_has_dead_cell(val.agg.items[i]))
                return true;
        }
    }

    return false;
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

static struct environ *
eval_root_env(struct eval *state)
{
    struct environ *env;

    env = state->env;
    while (env && env->parent)
        env = env->parent;
    return env;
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

static enum eval_status
eval_comptime_var_cell(struct eval *state, struct binding *bind,
                       struct span span, struct eval_cell **out)
{
    struct decl *orig_decl;
    struct binding *orig_bind;

    *out = NULL;
    if (!bind)
        return EVAL_NOT_CONST;

    orig_decl = bind->orig_decl ? bind->orig_decl : bind->decl;
    if (!orig_decl || !DECL_IS_VAR(orig_decl) || !orig_decl->bind)
        return EVAL_NOT_CONST;

    orig_bind = orig_decl->bind;
    if (!BIND_IS_COMPTIME(orig_bind))
        return EVAL_NOT_CONST;

    if (!BIND_IS_LET(orig_bind)) {
        if (!state->allow_mutable_globals) {
            EVAL_REPORT(state, span,
                        "Cannot access mutable '#comptime var' '%pS' in pure constant/type expression; use 'const' or '#comptime let'\n",
                        orig_bind->sym);
            return EVAL_ERROR;
        }
        state->touched_mutable_global = true;
    }

    if (!orig_bind->comptime_cell) {
        if (orig_bind->validated == VALIDATE_PENDING) {
            EVAL_REPORT(state, span,
                        "Cyclic compile-time variable initialization involving '%pS'\n",
                        orig_bind->sym);
            return EVAL_ERROR;
        }
        if (orig_bind->validated == VALIDATE_INVALID)
            return EVAL_ERROR;

        if (!state->checker ||
            !checker_validate_binding(state->checker, orig_bind) ||
            !orig_bind->comptime_cell)
            return EVAL_ERROR;
    }

    *out = orig_bind->comptime_cell;
    return EVAL_OK;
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

static enum eval_status eval_call_proc(struct eval *state,
                                       struct decl_proc *proc,
                                       struct value *args, size_t args_count,
                                       struct value *out);

static void
eval_value_assign(struct value *dst, struct value src)
{
    size_t i;

    if (dst->tag == VALUE_AGGREGATE && src.tag == VALUE_AGGREGATE &&
        dst->agg.count == src.agg.count) {
        if (dst->agg.items == src.agg.items)
            return;
        for (i = 0; i < dst->agg.count; i++)
            eval_value_assign(&dst->agg.items[i], src.agg.items[i]);
        return;
    }

    *dst = eval_value_clone(src);
}

static int64_t
eval_value_to_i64(struct value val)
{
    assert(val.tag == VALUE_INTEGER);
    return value_to_i64(val);
}

static enum eval_status
eval_check_ptr_live(struct eval *state, struct span span, struct value ptr_val,
                    struct value_ptr *out)
{
    if (ptr_val.tag == VALUE_INTEGER) {
        EVAL_REPORT(state, span,
                    "Null or raw pointer dereference in compile-time evaluation\n");
        return EVAL_ERROR;
    }

    if (ptr_val.tag != VALUE_PTR)
        return EVAL_NOT_CONST;

    if (!ptr_val.ptr.cell || !ptr_val.ptr.target) {
        EVAL_REPORT(state, span,
                    "Null pointer dereference in compile-time evaluation\n");
        return EVAL_ERROR;
    }

    if (!ptr_val.ptr.cell->alive) {
        EVAL_REPORT(state, span,
                    "Dangling pointer dereference in compile-time evaluation\n");
        return EVAL_ERROR;
    }

    *out = ptr_val.ptr;
    return EVAL_OK;
}

static enum eval_status
eval_lvalue(struct eval *state, struct expr *expr, struct value_ptr *out)
{
    struct expr_ident *ident;
    struct expr_unop *unop;
    struct expr_index *index;
    struct expr_access *access;
    struct eval_cell *cell;
    struct value_ptr base;
    struct value val, slice_val, idx;
    const struct type *type;
    enum eval_status status;
    int64_t elem;
    size_t elem_idx;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            if (ident->bind != NULL) {
                status = eval_comptime_var_cell(state, ident->bind, expr->span,
                                                &cell);
                if (status != EVAL_OK)
                    return status;

                *out = (struct value_ptr) {
                    .cell = cell,
                    .target = &cell->slot,
                    .parent_agg = NULL,
                    .elem_index = 0,
                };
                return EVAL_OK;
            }

            cell = eval_env_lookup_cell(state, ident->sym);
            if (!cell)
                return EVAL_NOT_CONST;

            *out = (struct value_ptr) {
                .cell = cell,
                .target = &cell->slot,
                .parent_agg = NULL,
                .elem_index = 0,
            };
            return EVAL_OK;

        case EXPR_ARRAY:
        case EXPR_STRUCT:
            status = eval_expr(state, expr, &val);
            if (status != EVAL_OK)
                return status;

            cell = eval_cell_alloc(state, eval_root_env(state), val);
            *out = (struct value_ptr) {
                .cell = cell,
                .target = &cell->slot,
                .parent_agg = NULL,
                .elem_index = 0,
            };
            return EVAL_OK;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            if (unop->unop != UNOP_DEREF)
                return EVAL_NOT_CONST;

            status = eval_expr(state, unop->op, &val);
            if (status != EVAL_OK)
                return status;

            return eval_check_ptr_live(state, expr->span, val, out);

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            if (TYPE_IS_RANGE(index->index->type))
                return EVAL_NOT_CONST;

            if (TYPE_IS_PTR(index->op->type)) {
                status = eval_expr(state, index->op, &val);
                if (status != EVAL_OK)
                    return status;

                status = eval_expr(state, index->index, &idx);
                if (status != EVAL_OK)
                    return status;

                if (idx.tag != VALUE_INTEGER)
                    return EVAL_NOT_CONST;

                status = eval_check_ptr_live(state, index->op->span, val, &base);
                if (status != EVAL_OK)
                    return status;

                if (base.parent_agg) {
                    elem = (int64_t)base.elem_index
                         + eval_value_to_i64(idx);
                    if (elem < 0 || (size_t)elem >= base.parent_agg->count) {
                        EVAL_REPORT(state, expr->span,
                                    "Pointer index %" PRId64 " out of bounds in compile-time evaluation\n",
                                    eval_value_to_i64(idx));
                        return EVAL_ERROR;
                    }
                    *out = (struct value_ptr) {
                        .cell = base.cell,
                        .target = &base.parent_agg->items[elem],
                        .parent_agg = base.parent_agg,
                        .elem_index = (size_t)elem,
                    };
                    return EVAL_OK;
                }

                if (eval_value_to_i64(idx) == 0) {
                    *out = base;
                    return EVAL_OK;
                }

                EVAL_REPORT(state, expr->span,
                            "Pointer index %" PRId64 " out of bounds in compile-time evaluation\n",
                            eval_value_to_i64(idx));
                return EVAL_ERROR;
            }

            if (TYPE_IS_SLICE(index->op->type)) {
                status = eval_expr(state, index->op, &slice_val);
                if (status != EVAL_OK)
                    return status;

                if (slice_val.tag != VALUE_SLICE)
                    return EVAL_NOT_CONST;

                status = eval_expr(state, index->index, &idx);
                if (status != EVAL_OK)
                    return status;

                if (idx.tag != VALUE_INTEGER)
                    return EVAL_NOT_CONST;

                if (slice_val.slice.cell && !slice_val.slice.cell->alive) {
                    EVAL_REPORT(state, expr->span,
                                "Dangling slice access in compile-time evaluation\n");
                    return EVAL_ERROR;
                }

                if (eval_value_to_i64(idx) < 0 ||
                    (size_t)eval_value_to_i64(idx) >= slice_val.slice.len) {
                    EVAL_REPORT(state, expr->span,
                                "Index %" PRId64 " out of bounds in compile-time evaluation\n",
                                eval_value_to_i64(idx));
                    return EVAL_ERROR;
                }

                elem_idx = slice_val.slice.offset
                         + (size_t)eval_value_to_i64(idx);
                *out = (struct value_ptr) {
                    .cell = slice_val.slice.cell,
                    .target = &slice_val.slice.backing->items[elem_idx],
                    .parent_agg = slice_val.slice.backing,
                    .elem_index = elem_idx,
                };
                return EVAL_OK;
            }

            status = eval_lvalue(state, index->op, &base);
            if (status != EVAL_OK)
                return status;

            if (base.target->tag != VALUE_AGGREGATE)
                return EVAL_NOT_CONST;

            status = eval_expr(state, index->index, &idx);
            if (status != EVAL_OK)
                return status;

            if (idx.tag != VALUE_INTEGER)
                return EVAL_NOT_CONST;

            if (eval_value_to_i64(idx) < 0 ||
                (size_t)eval_value_to_i64(idx) >= base.target->agg.count) {
                EVAL_REPORT(state, expr->span,
                            "Index %" PRId64 " out of bounds in compile-time evaluation\n",
                            eval_value_to_i64(idx));
                return EVAL_ERROR;
            }

            *out = (struct value_ptr) {
                .cell = base.cell,
                .target = &base.target->agg.items[eval_value_to_i64(idx)],
                .parent_agg = &base.target->agg,
                .elem_index = (size_t)eval_value_to_i64(idx),
            };
            return EVAL_OK;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind != NULL) {
                status = eval_comptime_var_cell(state, access->bind, expr->span,
                                                &cell);
                if (status != EVAL_OK)
                    return status;

                *out = (struct value_ptr) {
                    .cell = cell,
                    .target = &cell->slot,
                    .parent_agg = NULL,
                    .elem_index = 0,
                };
                return EVAL_OK;
            }

            if (TYPE_IS_SLICE(access->op->type))
                return EVAL_NOT_CONST;

            if (TYPE_IS_PTR(access->op->type)) {
                status = eval_expr(state, access->op, &val);
                if (status != EVAL_OK)
                    return status;

                status = eval_check_ptr_live(state, access->op->span, val,
                                             &base);
                if (status != EVAL_OK)
                    return status;

                type = access->op->type;
                while (TYPE_IS_PTR(type->pointer)) {
                    status = eval_check_ptr_live(state, access->op->span,
                                                 *base.target, &base);
                    if (status != EVAL_OK)
                        return status;
                    type = type->pointer;
                }
            } else {
                status = eval_lvalue(state, access->op, &base);
                if (status != EVAL_OK)
                    return status;
            }

            if (base.target->tag != VALUE_AGGREGATE ||
                access->index >= base.target->agg.count)
                return EVAL_NOT_CONST;

            *out = (struct value_ptr) {
                .cell = base.cell,
                .target = &base.target->agg.items[access->index],
                .parent_agg = NULL,
                .elem_index = 0,
            };
            return EVAL_OK;

        case EXPR_MACRO:
            if (EXPR_AS_MACRO(expr)->macro.tag == MACRO_EXPR &&
                EXPR_AS_MACRO(expr)->macro.expr) {
                return eval_lvalue(state, EXPR_AS_MACRO(expr)->macro.expr, out);
            }
            return EVAL_NOT_CONST;

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_expr_ident(struct eval *state, struct expr_ident *expr, struct value *out)
{
    enum eval_status status;
    struct eval_cell *cell;

    if (expr->expr.ctval.tag != VALUE_INVALID) {
        *out = eval_value_clone(expr->expr.ctval);
        return EVAL_OK;
    }

    if (expr->bind != NULL) {
        if (BIND_IS_CONST(expr->bind) &&
            expr->bind->ctval.tag != VALUE_INVALID) {
            *out = eval_value_clone(expr->bind->ctval);
            return EVAL_OK;
        }
        status = eval_comptime_var_cell(state, expr->bind, expr->expr.span,
                                        &cell);
        if (status != EVAL_OK)
            return status;

        *out = eval_value_clone(cell->slot);
        return EVAL_OK;
    }

    cell = eval_env_lookup_cell(state, expr->sym);
    if (!cell)
        return EVAL_NOT_CONST;

    *out = eval_value_clone(cell->slot);
    return EVAL_OK;
}

static enum eval_status
eval_expr_unop(struct eval *state, struct expr_unop *expr, struct value *out)
{
    enum eval_status status;
    struct value_ptr ptr;

    if (expr->unop == UNOP_ADDROF) {
        status = eval_lvalue(state, expr->op, &ptr);
        if (status != EVAL_OK)
            return status;

        *out = value_make_ptr(ptr);
        return EVAL_OK;
    }

    if (expr->unop == UNOP_DEREF) {
        status = eval_lvalue(state, &expr->expr, &ptr);
        if (status != EVAL_OK)
            return status;

        *out = eval_value_clone(*ptr.target);
        return EVAL_OK;
    }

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
                 struct type *op_type, int64_t lhs, int64_t rhs,
                 struct value *out)
{
    size_t width;
    int64_t result, min_val;
    uint64_t u_lhs, u_rhs;
    bool unsigned_op;

    // XXX
    width = !TYPE_IS_ANY_INT(op_type)
          ? type_bit_width(op_type)
          : 64;

    unsigned_op = TYPE_IS_UINT(op_type)
               || TYPE_IS_PTR(op_type);

    min_val = width >= 64 ? INT64_MIN : -(1LL << (width - 1));
    u_lhs = (uint64_t)lhs;
    u_rhs = (uint64_t)rhs;

    switch (expr->binop) {
        case BINOP_ADD_SET:
        case BINOP_ADD:
            result = (int64_t)(u_lhs + u_rhs);
            break;

        case BINOP_SUB_SET:
        case BINOP_SUB:
            result = (int64_t)(u_lhs - u_rhs);
            break;

        case BINOP_MUL_SET:
        case BINOP_MUL:
            result = (int64_t)(u_lhs * u_rhs);
            break;

        case BINOP_DIV_SET:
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

        case BINOP_MOD_SET:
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

        case BINOP_SHL_SET:
        case BINOP_SHL:
            if (rhs < 0 || (size_t)rhs >= width) {
                EVAL_REPORT(state, expr->expr.span,
                            "Shift amount out of bounds in constant expression\n");
                return EVAL_ERROR;
            }
            result = (int64_t)(u_lhs << rhs);
            break;

        case BINOP_SHR_SET:
        case BINOP_SHR:
            if (rhs < 0 || (size_t)rhs >= width) {
                EVAL_REPORT(state, expr->expr.span,
                            "Shift amount out of bounds in constant expression\n");
                return EVAL_ERROR;
            }
            result = unsigned_op ? (int64_t)(u_lhs >> rhs) : lhs >> rhs;
            break;

        case BINOP_OR_SET:
        case BINOP_OR:
            result = (int64_t)(u_lhs | u_rhs);
            break;

        case BINOP_AND_SET:
        case BINOP_AND:
            result = (int64_t)(u_lhs & u_rhs);
            break;

        case BINOP_XOR_SET:
        case BINOP_XOR:
            result = (int64_t)(u_lhs ^ u_rhs);
            break;

        default:
            return EVAL_NOT_CONST;
    }

    *out = value_from_i64(eval_normalize(op_type, result));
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
    struct value lhs, rhs, res;
    struct value_ptr slot;
    bool eq;

    if (expr->binop >= BINOP_SET && expr->binop <= BINOP_MOD_SET) {
        if (EXPR_IS_IDENT(expr->op_lhs) &&
            EXPR_AS_IDENT(expr->op_lhs)->sym == symbol_underscore) {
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

        if (!slot.cell || !slot.cell->alive) {
            EVAL_REPORT(state, expr->op_lhs->span,
                        "Dangling pointer store in compile-time evaluation\n");
            return EVAL_ERROR;
        }

        if (slot.cell->read_only) {
            EVAL_REPORT(state, expr->op_lhs->span,
                        "Cannot mutate immutable '#comptime let' cell in compile-time evaluation\n");
            return EVAL_ERROR;
        }

        if (expr->binop == BINOP_SET) {
            eval_value_assign(slot.target, rhs);
        } else {
            if (slot.target->tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER)
                return EVAL_NOT_CONST;

            status = eval_binop_arith(state, expr, expr->op_lhs->type,
                                      value_to_i64(*slot.target),
                                      value_to_i64(rhs), &res);
            if (status != EVAL_OK)
                return status;

            *slot.target = res;
        }

        *out = value_make_void();
        return EVAL_OK;
    }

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

    if (expr->binop == BINOP_RANGE) {
        if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER)
            return EVAL_NOT_CONST;
        res = value_make_aggregate(2, NULL);
        res.agg.items[0] = lhs;
        res.agg.items[1] = rhs;
        *out = res;
        return EVAL_OK;
    }

    if ((expr->binop == BINOP_EQ || expr->binop == BINOP_NOTEQ) &&
        (lhs.tag == VALUE_PTR || rhs.tag == VALUE_PTR)) {
        if (lhs.tag == VALUE_PTR && rhs.tag == VALUE_PTR) {
            eq = lhs.ptr.target == rhs.ptr.target;
        } else if ((lhs.tag == VALUE_PTR &&
                    (rhs.tag == VALUE_INTEGER || rhs.tag == VALUE_STRING)) ||
                   (rhs.tag == VALUE_PTR &&
                    (lhs.tag == VALUE_INTEGER || lhs.tag == VALUE_STRING))) {
            eq = false;
        } else {
            return EVAL_NOT_CONST;
        }
        *out = value_make_bool(expr->binop == BINOP_EQ ? eq : !eq);
        return EVAL_OK;
    }

    if (expr->binop >= BINOP_GT && expr->binop <= BINOP_LTEQ &&
        lhs.tag == VALUE_PTR && rhs.tag == VALUE_PTR &&
        lhs.ptr.parent_agg != NULL &&
        lhs.ptr.parent_agg == rhs.ptr.parent_agg) {
        return eval_binop_compare(state, expr,
                                  (int64_t)lhs.ptr.elem_index,
                                  (int64_t)rhs.ptr.elem_index, out);
    }

    if ((expr->binop == BINOP_EQ || expr->binop == BINOP_NOTEQ) &&
        (lhs.tag == VALUE_STRING || rhs.tag == VALUE_STRING)) {
        if (lhs.tag == VALUE_STRING && rhs.tag == VALUE_STRING) {
            eq = lhs.string.len == rhs.string.len &&
                 (lhs.string.len == 0 ||
                  memcmp(lhs.string.data, rhs.string.data,
                         lhs.string.len) == 0);
        } else if ((lhs.tag == VALUE_STRING &&
                    rhs.tag == VALUE_INTEGER && value_is_zero(rhs)) ||
                   (rhs.tag == VALUE_STRING &&
                    lhs.tag == VALUE_INTEGER && value_is_zero(lhs))) {
            eq = false;
        } else {
            return EVAL_NOT_CONST;
        }
        *out = value_make_bool(expr->binop == BINOP_EQ ? eq : !eq);
        return EVAL_OK;
    }

    if (expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ) {
        if (lhs.tag != VALUE_INTEGER && lhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        if (rhs.tag != VALUE_INTEGER && rhs.tag != VALUE_BOOL)
            return EVAL_NOT_CONST;

        return eval_binop_compare(state, expr, value_to_i64(lhs), value_to_i64(rhs), out);
    }

    if (expr->binop == BINOP_ARROW)
        return EVAL_NOT_CONST;

    if (lhs.tag != VALUE_INTEGER || rhs.tag != VALUE_INTEGER)
        return EVAL_NOT_CONST;

    return eval_binop_arith(state, expr, expr->expr.type,
                            value_to_i64(lhs), value_to_i64(rhs), out);
}

static enum eval_status
eval_expr_call(struct eval *state, struct expr_call *expr, struct value *out)
{
    struct decl *decl;
    struct decl_proc *proc;
    struct binding *bind;
    struct scratch_frame scratch;
    struct value arg, *slot;
    enum eval_status status;
    size_t i;

    bind = expr_get_binding(expr->op);
    if (!bind)
        return EVAL_NOT_CONST;

    decl = bind->orig_decl ? bind->orig_decl : bind->decl;
    if (!decl || !DECL_IS_PROC(decl))
        return EVAL_NOT_CONST;

    proc = DECL_AS_PROC(decl);
    if (!proc->body)
        return EVAL_NOT_CONST;

    if (decl->bind && state->checker &&
        !checker_validate_binding(state->checker, decl->bind))
        return EVAL_ERROR;

    if (!proc->body->type || type_is_invalid(proc->body->type))
        return EVAL_NOT_CONST;

    scratch_begin(&scratch);
    for (i = 0; i < expr->args_count; i++) {
        status = eval_expr(state, expr->args[i], &arg);
        if (status != EVAL_OK) {
            scratch_end(&scratch);
            return status;
        }

        slot = scratch_append(&scratch, sizeof(struct value));
        *slot = arg;
    }

    status = eval_call_proc(state, proc, scratch_data(&scratch),
                            expr->args_count, out);
    scratch_end(&scratch);
    return status;
}

static enum eval_status
eval_expr_array(struct eval *state, struct expr_array *expr, struct value *out)
{
    enum eval_status status;
    struct value agg, item;
    size_t i;

    if (expr->args_count > state->fuel)
        return EVAL_EXHAUSTED;

    agg = value_make_aggregate(expr->args_count, NULL);
    for (i = 0; i < expr->args_count; i++) {
        status = eval_expr(state, expr->args[i], &item);
        if (status != EVAL_OK)
            return status;
        agg.agg.items[i] = eval_value_clone(item);
    }

    *out = agg;
    return EVAL_OK;
}

static enum eval_status
eval_expr_struct(struct eval *state, struct expr_struct *expr, struct value *out)
{
    enum eval_status status;
    struct value agg, val;
    size_t i, j, field_index;

    status = eval_value_zero(state, expr->expr.type, &agg);
    if (status != EVAL_OK)
        return status;

    for (i = 0; i < expr->fields_count; i++) {
        field_index = i;
        for (j = 0; j < expr->expr.type->strukt.fields_count; j++) {
            if (expr->expr.type->strukt.fields[j].name
                    == expr->fields[i].field->sym) {
                field_index = expr->expr.type->strukt.fields[j].index;
                break;
            }
        }

        status = eval_expr(state, expr->fields[i].value, &val);
        if (status != EVAL_OK)
            return status;

        agg.agg.items[field_index] = eval_value_clone(val);
    }

    *out = agg;
    return EVAL_OK;
}

static enum eval_status
eval_expr_subslice(struct eval *state, struct expr_index *expr,
                   struct value *out)
{
    struct value range_val, op, agg;
    struct value_ptr slot;
    struct eval_cell *cell;
    struct value_aggregate *backing;
    enum eval_status status;
    int64_t start, end;
    size_t base_offset, max_len, i, len;

    cell = NULL;
    if (TYPE_IS_ARRAY(expr->op->type)) {
        if (expr_is_mem(expr->op)) {
            status = eval_lvalue(state, expr->op, &slot);
            if (status != EVAL_OK)
                return status;
            if (slot.target->tag != VALUE_AGGREGATE)
                return EVAL_NOT_CONST;
            cell = slot.cell;
            backing = &slot.target->agg;
        } else {
            status = eval_expr(state, expr->op, &op);
            if (status != EVAL_OK)
                return status;
            if (op.tag != VALUE_AGGREGATE)
                return EVAL_NOT_CONST;
            cell = eval_cell_alloc(state, eval_root_env(state), op);
            backing = &cell->slot.agg;
        }
        base_offset = 0;
        max_len = backing->count;
    } else if (TYPE_IS_SLICE(expr->op->type)) {
        status = eval_expr(state, expr->op, &op);
        if (status != EVAL_OK)
            return status;
        if (op.tag != VALUE_SLICE)
            return EVAL_NOT_CONST;
        if (op.slice.cell && !op.slice.cell->alive) {
            EVAL_REPORT(state, expr->op->span,
                        "Dangling slice access in compile-time evaluation\n");
            return EVAL_ERROR;
        }
        cell = op.slice.cell;
        backing = op.slice.backing;
        base_offset = op.slice.offset;
        max_len = op.slice.len;
    } else if (TYPE_IS_PTR(expr->op->type)) {
        status = eval_expr(state, expr->op, &op);
        if (status != EVAL_OK)
            return status;

        if (op.tag == VALUE_PTR) {
            status = eval_check_ptr_live(state, expr->op->span, op, &slot);
            if (status != EVAL_OK)
                return status;
            if (slot.parent_agg) {
                cell = slot.cell;
                backing = slot.parent_agg;
                base_offset = slot.elem_index;
                max_len = backing->count - base_offset;
                goto range_check;
            }
            return EVAL_NOT_CONST;
        }

        if (op.tag != VALUE_STRING)
            return EVAL_NOT_CONST;

        status = eval_expr(state, expr->index, &range_val);
        if (status != EVAL_OK)
            return status;
        if (range_val.tag != VALUE_AGGREGATE || range_val.agg.count != 2)
            return EVAL_NOT_CONST;

        start = eval_value_to_i64(range_val.agg.items[0]);
        end = eval_value_to_i64(range_val.agg.items[1]);
        if (start < 0 || end < start || (size_t)end > op.string.len) {
            EVAL_REPORT(state, expr->expr.span,
                        "Slice bounds %" PRId64 "..%" PRId64 " out of range in compile-time evaluation\n",
                        start, end);
            return EVAL_ERROR;
        }

        len = (size_t)(end - start);
        if (len > state->fuel)
            return EVAL_EXHAUSTED;
        agg = value_make_aggregate(len, NULL);
        for (i = 0; i < len; i++) {
            agg.agg.items[i] = value_from_u64(
                (unsigned char)op.string.data[(size_t)start + i]);
        }
        cell = eval_cell_alloc(state, eval_root_env(state), agg);
        *out = value_make_slice(cell, &cell->slot.agg, 0, len);
        return EVAL_OK;
    } else {
        return EVAL_NOT_CONST;
    }

range_check:
    status = eval_expr(state, expr->index, &range_val);
    if (status != EVAL_OK)
        return status;
    if (range_val.tag != VALUE_AGGREGATE || range_val.agg.count != 2)
        return EVAL_NOT_CONST;

    start = eval_value_to_i64(range_val.agg.items[0]);
    end = eval_value_to_i64(range_val.agg.items[1]);
    if (start < 0 || end < start || (size_t)end > max_len) {
        EVAL_REPORT(state, expr->expr.span,
                    "Slice bounds %" PRId64 "..%" PRId64 " out of range in compile-time evaluation\n",
                    start, end);
        return EVAL_ERROR;
    }

    *out = value_make_slice(cell, backing, base_offset + (size_t)start,
                            (size_t)(end - start));
    return EVAL_OK;
}

static enum eval_status
eval_expr_index(struct eval *state, struct expr_index *expr, struct value *out)
{
    enum eval_status status;
    struct value op, idx;
    struct value_ptr slot;
    size_t len;
    int64_t index;

    if (TYPE_IS_RANGE(expr->index->type))
        return eval_expr_subslice(state, expr, out);

    if (TYPE_IS_PTR(expr->op->type)) {
        status = eval_expr(state, expr->op, &op);
        if (status != EVAL_OK)
            return status;

        if (op.tag == VALUE_PTR || op.tag == VALUE_INTEGER) {
            status = eval_lvalue(state, &expr->expr, &slot);
            if (status != EVAL_OK)
                return status;
            *out = eval_value_clone(*slot.target);
            return EVAL_OK;
        }
    } else {
        status = eval_expr(state, expr->op, &op);
        if (status != EVAL_OK)
            return status;
    }

    status = eval_expr(state, expr->index, &idx);
    if (status != EVAL_OK)
        return status;

    if (idx.tag != VALUE_INTEGER)
        return EVAL_NOT_CONST;
    index = eval_value_to_i64(idx);

    if (op.tag == VALUE_STRING) {
        len = op.string.len;
        if (index < 0 || (size_t)index > len) {
            EVAL_REPORT(state, expr->expr.span,
                        "String index %" PRId64 " out of bounds in compile-time evaluation\n",
                        index);
            return EVAL_ERROR;
        }
        *out = value_from_u64((size_t)index == len
                               ? 0
                               : (unsigned char)op.string.data[index]);
        return EVAL_OK;
    }

    if (op.tag == VALUE_SLICE) {
        if (op.slice.cell && !op.slice.cell->alive) {
            EVAL_REPORT(state, expr->expr.span,
                        "Dangling slice access in compile-time evaluation\n");
            return EVAL_ERROR;
        }
        if (index < 0 || (size_t)index >= op.slice.len) {
            EVAL_REPORT(state, expr->expr.span,
                        "Index %" PRId64 " out of bounds in compile-time evaluation\n",
                        index);
            return EVAL_ERROR;
        }
        *out = eval_value_clone(
            op.slice.backing->items[op.slice.offset + (size_t)index]);
        return EVAL_OK;
    }

    if (op.tag != VALUE_AGGREGATE)
        return EVAL_NOT_CONST;

    if (index < 0 || (size_t)index >= op.agg.count) {
        EVAL_REPORT(state, expr->expr.span,
                    "Index %" PRId64 " out of bounds in compile-time evaluation\n",
                    index);
        return EVAL_ERROR;
    }

    *out = eval_value_clone(op.agg.items[index]);
    return EVAL_OK;
}

static enum eval_status
eval_expr_access(struct eval *state, struct expr_access *expr, struct value *out)
{
    enum eval_status status;
    struct value op;
    struct value_ptr ptr;
    struct eval_cell *cell;

    if (expr->expr.ctval.tag != VALUE_INVALID) {
        *out = eval_value_clone(expr->expr.ctval);
        return EVAL_OK;
    }

    if (expr->bind != NULL) {
        if (BIND_IS_CONST(expr->bind) &&
            expr->bind->ctval.tag != VALUE_INVALID) {
            *out = eval_value_clone(expr->bind->ctval);
            return EVAL_OK;
        }
        status = eval_comptime_var_cell(state, expr->bind, expr->expr.span,
                                        &cell);
        if (status != EVAL_OK)
            return status;

        *out = eval_value_clone(cell->slot);
        return EVAL_OK;
    }

    if (TYPE_IS_PTR(expr->op->type)) {
        status = eval_lvalue(state, &expr->expr, &ptr);
        if (status != EVAL_OK)
            return status;
        *out = eval_value_clone(*ptr.target);
        return EVAL_OK;
    }

    status = eval_expr(state, expr->op, &op);
    if (status != EVAL_OK)
        return status;

    if (TYPE_IS_SLICE(expr->op->type)) {
        if (op.tag != VALUE_SLICE)
            return EVAL_NOT_CONST;

        if (expr->index == 1) {
            *out = value_from_u64(op.slice.len);
            return EVAL_OK;
        }

        if (expr->index == 0) {
            if (!op.slice.backing || op.slice.len == 0) {
                *out = value_from_u64(0);
                return EVAL_OK;
            }
            if (op.slice.cell && !op.slice.cell->alive) {
                EVAL_REPORT(state, expr->expr.span,
                            "Dangling slice pointer access in compile-time evaluation\n");
                return EVAL_ERROR;
            }
            *out = value_make_ptr((struct value_ptr) {
                .cell = op.slice.cell,
                .target = &op.slice.backing->items[op.slice.offset],
                .parent_agg = op.slice.backing,
                .elem_index = op.slice.offset,
            });
            return EVAL_OK;
        }

        return EVAL_NOT_CONST;
    }

    if (op.tag != VALUE_AGGREGATE || expr->index >= op.agg.count)
        return EVAL_NOT_CONST;

    *out = eval_value_clone(op.agg.items[expr->index]);
    return EVAL_OK;
}

static enum eval_status
eval_expr_block(struct eval *state, struct expr_block *expr, struct value *out)
{
    struct environ env;
    struct decl *item;
    struct decl_var *var;
    struct decl_const *konst;
    struct value val;
    enum eval_status status;
    size_t i;

    if (expr->items_count == 0) {
        *out = value_make_void();
        return EVAL_OK;
    }

    memset(&env, 0, sizeof(env));
    eval_env_push(state, &env);

    for (i = 0; i < expr->items_count; i++) {
        item = expr->items[i];

        switch (item->tag) {
            case DECL_VAR:
                var = DECL_AS_VAR(item);
                assert(var->value != NULL);
                status = eval_expr(state, var->value, &val);
                if (status != EVAL_OK) {
                    eval_env_pop(state);
                    return status;
                }

                if (var->sym != symbol_underscore)
                    eval_env_bind(state, var->sym, val);
                break;

            case DECL_CONST:
                konst = DECL_AS_CONST(item);
                if (konst->sym != symbol_underscore &&
                    konst->value && konst->value->ctval.tag != VALUE_INVALID) {
                    eval_env_bind(state, konst->sym, konst->value->ctval);
                }
                break;

            case DECL_IMPORT:
            case DECL_TYPE:
            case DECL_STRUCT:
                break;

            case DECL_EXPR:
                status = eval_expr(state, DECL_AS_EXPR(item)->expr, &val);
                if (status != EVAL_OK) {
                    eval_env_pop(state);
                    return status;
                }
                break;

            default:
                eval_env_pop(state);
                return EVAL_NOT_CONST;
        }
    }

    eval_env_pop(state);
    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_if(struct eval *state, struct expr_if *expr, struct value *out)
{
    enum eval_status status;
    struct value cond;

    status = eval_expr(state, expr->cond, &cond);
    if (status != EVAL_OK)
        return status;

    assert(cond.tag == VALUE_BOOL);
    if (!value_is_zero(cond))
        return eval_expr(state, expr->b_true, out);

    if (expr->b_false)
        return eval_expr(state, expr->b_false, out);

    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_while(struct eval *state, struct expr_while *expr, struct value *out)
{
    enum eval_status status;
    struct value cond, body;

    while (true) {
        EVAL_BURN(state);

        status = eval_expr(state, expr->cond, &cond);
        if (status != EVAL_OK)
            return status;

        assert(cond.tag == VALUE_BOOL);
        if (value_is_zero(cond))
            break;

        status = eval_expr(state, expr->body, &body);
        if (status == EVAL_BREAK)
            break;
        if (status == EVAL_CONTINUE || status == EVAL_OK)
            continue;
        return status;
    }

    *out = value_make_void();
    return EVAL_OK;
}

static enum eval_status
eval_expr_return(struct eval *state, struct expr_return *expr, struct value *out)
{
    enum eval_status status;
    struct value val;

    if (expr->value) {
        status = eval_expr(state, expr->value, &val);
        if (status != EVAL_OK)
            return status;
        state->ret_val = eval_value_clone(val);
    } else {
        state->ret_val = value_make_void();
    }

    *out = value_make_void();
    return EVAL_RETURN;
}

static enum eval_status
eval_expr_macro(struct eval *state, struct expr_macro *expr, struct value *out)
{
    enum eval_status status;
    struct value op, agg;
    struct value_ptr slot;
    struct eval_cell *cell;
    size_t i, count;

    switch (expr->macro.tag) {
        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            *out = expr->macro.value;
            return EVAL_OK;

        case MACRO_CAST:
            status = eval_expr(state, expr->args[1], &op);
            if (status != EVAL_OK)
                return status;

            if (op.tag == VALUE_PTR) {
                if (TYPE_IS_PTR(expr->expr.type)) {
                    *out = op;
                    return EVAL_OK;
                }
                if (TYPE_IS_BOOL(expr->expr.type)) {
                    *out = value_make_bool(true);
                    return EVAL_OK;
                }
                return EVAL_NOT_CONST;
            }

            if (op.tag == VALUE_STRING && TYPE_IS_PTR(expr->expr.type)) {
                *out = op;
                return EVAL_OK;
            }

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

        case MACRO_SLICE:
            if (TYPE_IS_PTR(expr->args[0]->type)) {
                status = eval_expr(state, expr->args[0], &op);
                if (status != EVAL_OK)
                    return status;
                status = eval_check_ptr_live(state, expr->args[0]->span, op,
                                             &slot);
                if (status != EVAL_OK)
                    return status;
                if (slot.target->tag != VALUE_AGGREGATE)
                    return EVAL_NOT_CONST;
                *out = value_make_slice(slot.cell, &slot.target->agg, 0,
                                        slot.target->agg.count);
                return EVAL_OK;
            }

            if (expr_is_mem(expr->args[0])) {
                status = eval_lvalue(state, expr->args[0], &slot);
                if (status != EVAL_OK)
                    return status;
                if (slot.target->tag != VALUE_AGGREGATE)
                    return EVAL_NOT_CONST;
                *out = value_make_slice(slot.cell, &slot.target->agg, 0,
                                        slot.target->agg.count);
                return EVAL_OK;
            }

            status = eval_expr(state, expr->args[0], &op);
            if (status != EVAL_OK)
                return status;

            if (op.tag != VALUE_AGGREGATE)
                return EVAL_NOT_CONST;

            cell = eval_cell_alloc(state, eval_root_env(state), op);
            *out = value_make_slice(cell, &cell->slot.agg, 0,
                                    cell->slot.agg.count);
            return EVAL_OK;

        case MACRO_ZERO:
            return eval_value_zero(state, expr->expr.type, out);

        case MACRO_UNDEF:
            if (state->depth == 0)
                return EVAL_NOT_CONST;
            return eval_value_zero(state, expr->expr.type, out);

        case MACRO_FILL:
            assert(TYPE_IS_ARRAY(expr->expr.type));
            status = eval_expr(state, expr->args[0], &op);
            if (status != EVAL_OK)
                return status;

            count = expr->expr.type->array.count;
            if (count > state->fuel)
                return EVAL_EXHAUSTED;

            state->fuel -= (unsigned)count;
            agg = value_make_aggregate(count, NULL);
            for (i = 0; i < count; i++)
                agg.agg.items[i] = eval_value_clone(op);

            *out = agg;
            return EVAL_OK;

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

        case EXPR_CALL:
            return eval_expr_call(state, EXPR_AS_CALL(expr), out);

        case EXPR_INDEX:
            return eval_expr_index(state, EXPR_AS_INDEX(expr), out);

        case EXPR_ACCESS:
            return eval_expr_access(state, EXPR_AS_ACCESS(expr), out);

        case EXPR_ARRAY:
            return eval_expr_array(state, EXPR_AS_ARRAY(expr), out);

        case EXPR_STRUCT:
            return eval_expr_struct(state, EXPR_AS_STRUCT(expr), out);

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

        case EXPR_BREAK:
            return EVAL_BREAK;

        case EXPR_CONTINUE:
            return EVAL_CONTINUE;

        default:
            return EVAL_NOT_CONST;
    }
}

static enum eval_status
eval_call_body(struct eval *state, struct proc_arg *params,
               size_t params_count, struct expr *body,
               struct value *args, size_t args_count, struct value *out)
{
    struct environ frame, *saved_env;
    struct value saved_ret;
    struct proc_arg *arg;
    enum eval_status status;
    size_t i;

    if (state->depth >= MAX_EVAL_DEPTH)
        return EVAL_EXHAUSTED;

    memset(&frame, 0, sizeof(frame));
    saved_env = state->env;
    saved_ret = state->ret_val;
    state->env = NULL;
    state->ret_val = value_make_void();
    state->depth++;

    eval_env_push(state, &frame);
    for (i = 0; i < params_count; i++) {
        arg = &params[i];
        assert(i < args_count && "mismatched arg count!");
        if (arg->sym != symbol_underscore)
            eval_env_bind(state, arg->sym, args[i]);
    }

    *out = value_make_void();
    status = eval_expr(state, body, out);
    if (status == EVAL_RETURN) {
        *out = state->ret_val;
        status = EVAL_OK;
    }

    eval_env_pop(state);
    state->env = saved_env;
    state->ret_val = saved_ret;
    state->depth--;

    return status;
}

static enum eval_status
eval_call_proc(struct eval *state, struct decl_proc *proc,
               struct value *args, size_t args_count, struct value *out)
{
    return eval_call_body(state, proc->args, proc->args_count, proc->body,
                          args, args_count, out);
}

enum eval_status
eval_try_ctval(struct eval *state, struct expr *expr)
{
    struct value ctval, saved_ret;
    struct environ *saved_env;
    unsigned saved_fuel, saved_depth;
    bool saved_allow, saved_touched, touched;
    enum eval_status status;

    /*
     * We already computed the compile-time value
     */
    if (expr->ctval.tag != VALUE_INVALID)
        return EVAL_OK;

    if (!expr->type || type_is_invalid(expr->type))
        return EVAL_ERROR;

    saved_env = state->env;
    saved_ret = state->ret_val;
    saved_fuel = state->fuel;
    saved_depth = state->depth;
    saved_allow = state->allow_mutable_globals;
    saved_touched = state->touched_mutable_global;

    state->env = NULL;
    state->ret_val = value_make_invalid();
    state->fuel = DEFAULT_FUEL;
    state->depth = 0;
    state->allow_mutable_globals = false;
    state->touched_mutable_global = false;

    status = eval_expr(state, expr, &ctval);

    touched = state->touched_mutable_global;
    state->env = saved_env;
    state->ret_val = saved_ret;
    state->fuel = saved_fuel;
    state->depth = saved_depth;
    state->allow_mutable_globals = saved_allow;
    state->touched_mutable_global = saved_touched || touched;

    if (status == EVAL_EXHAUSTED) {
        EVAL_REPORT(state, expr->span,
                    "Expression exceeded constant evaluation steps limit\n");
        return EVAL_ERROR;
    }

    if (status == EVAL_RETURN || status == EVAL_BREAK ||
        status == EVAL_CONTINUE)
        return EVAL_NOT_CONST;

    if (status == EVAL_OK) {
        if (eval_value_has_cell_ptr(ctval))
            return EVAL_NOT_CONST;
        if (!touched)
            expr->ctval = ctval;
    }

    return status;
}

enum eval_status
eval_comptime_init(struct eval *state, struct expr *expr,
                   bool allow_mutable_globals, struct value *out)
{
    struct value val, saved_ret;
    struct environ *saved_env;
    unsigned saved_fuel, saved_depth;
    bool saved_allow, saved_touched;
    enum eval_status status;

    *out = value_make_invalid();
    if (!expr || !expr->type || type_is_invalid(expr->type))
        return EVAL_ERROR;

    if (state->depth >= MAX_EVAL_DEPTH) {
        EVAL_REPORT(state, expr->span,
                    "Expression exceeded constant evaluation steps limit\n");
        return EVAL_ERROR;
    }

    saved_env = state->env;
    saved_ret = state->ret_val;
    saved_fuel = state->fuel;
    saved_depth = state->depth;
    saved_allow = state->allow_mutable_globals;
    saved_touched = state->touched_mutable_global;

    state->env = NULL;
    state->ret_val = value_make_invalid();
    state->fuel = PLUGIN_FUEL;
    state->depth = saved_depth + 1;
    state->allow_mutable_globals = allow_mutable_globals;
    state->touched_mutable_global = false;

    status = eval_expr(state, expr, &val);

    state->env = saved_env;
    state->ret_val = saved_ret;
    state->fuel = saved_fuel;
    state->depth = saved_depth;
    state->allow_mutable_globals = saved_allow;
    state->touched_mutable_global = saved_touched;

    if (status == EVAL_EXHAUSTED) {
        EVAL_REPORT(state, expr->span,
                    "Expression exceeded constant evaluation steps limit\n");
        return EVAL_ERROR;
    }

    if (status == EVAL_RETURN || status == EVAL_BREAK ||
        status == EVAL_CONTINUE)
        return EVAL_NOT_CONST;

    if (status == EVAL_OK && eval_value_has_dead_cell(val)) {
        EVAL_REPORT(state, expr->span,
                    "Dangling pointer or slice in compile-time variable initializer\n");
        return EVAL_ERROR;
    }

    if (status == EVAL_OK)
        *out = val;

    return status;
}

enum eval_status
eval_run_proc(struct eval *state, struct decl_proc *proc,
              struct span call_span, struct value *args,
              size_t args_count, struct value *out)
{
    struct environ *saved_env;
    struct value saved_ret;
    unsigned saved_fuel, saved_depth;
    bool saved_allow, saved_touched;
    enum eval_status status;

    *out = value_make_invalid();
    if (!proc || !proc->body)
        return EVAL_NOT_CONST;

    if (proc->decl.bind && state->checker &&
        !checker_validate_binding(state->checker, proc->decl.bind))
        return EVAL_ERROR;

    if (!proc->body->type || type_is_invalid(proc->body->type))
        return EVAL_ERROR;

    saved_env = state->env;
    saved_ret = state->ret_val;
    saved_fuel = state->fuel;
    saved_depth = state->depth;
    saved_allow = state->allow_mutable_globals;
    saved_touched = state->touched_mutable_global;

    state->env = NULL;
    state->ret_val = value_make_invalid();
    state->fuel = saved_depth == 0 ? PLUGIN_FUEL : saved_fuel;
    state->allow_mutable_globals = true;
    state->touched_mutable_global = false;

    status = eval_call_proc(state, proc, args, args_count, out);

    if (saved_depth > 0)
        saved_fuel = state->fuel;

    state->env = saved_env;
    state->ret_val = saved_ret;
    state->fuel = saved_fuel;
    state->depth = saved_depth;
    state->allow_mutable_globals = saved_allow;
    state->touched_mutable_global = saved_touched;

    if (status == EVAL_EXHAUSTED) {
        EVAL_REPORT(state, call_span,
                    "Compile-time procedure '%pS' exceeded evaluation steps limit\n",
                    proc->sym);
        return EVAL_ERROR;
    }

    return status;
}

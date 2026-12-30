#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "irgen.h"
#include "options.h"
#include "report.h"
#include "scratch.h"

#define IR_EMITF(state, ...) \
    fprintf((state)->out, __VA_ARGS__)

#define IR_EMITC(state, chr) \
    fputc((chr), (state)->out)

void
irgen_init(struct irgen *state, FILE *out)
{
    memset(state, 0, sizeof(struct irgen));
    state->out = out;
}

static inline unsigned
irgen_fresh_reg(struct irgen *state)
{
    return ++state->regs;
}

static inline unsigned
irgen_fresh_label(struct irgen *state)
{
    return ++state->labels;
}

static void
irgen_alloc_slot(struct irgen *state, unsigned slot, struct irval val)
{
    size_t size;

    if (slot >= state->slots_size) {
        size = state->slots_size ? state->slots_size : 64;
        while (slot >= size)
            size *= 2;

        state->slots = realloc(state->slots, size * sizeof(struct irval));
        INVARIANT(state->slots, "Failed to allocate local slots");
        memset(state->slots + state->slots_size, 0,
               (size - state->slots_size) * sizeof(struct irval));
        state->slots_size = size;
    }

    state->slots[slot] = val;
}

static struct irval
irgen_alloc_string(struct irgen *state, struct value_string string)
{
    if (state->strings_count >= state->strings_size) {
        state->strings_size = state->strings_size ? state->strings_size * 2 : 64;
        state->strings = realloc(state->strings,
                                 state->strings_size * sizeof(struct value_string));
        INVARIANT(state->strings, "Failed to allocate string table");
    }

    state->strings[state->strings_count] = string;
    return IRVAL_STRING(state->strings_count++);
}

static void
irgen_val(struct irgen *state, struct irval val)
{
    switch (val.tag) {
        case IRVAL_ZERO:
            IR_EMITF(state, "zeroinitializer");
            break;

        case IRVAL_UNDEF:
            IR_EMITF(state, "undef");
            break;

        case IRVAL_POISON:
            IR_EMITF(state, "poison");
            break;

        case IRVAL_INT:
            IR_EMITF(state, "%" PRId64, val.ival);
            break;

        case IRVAL_REG:
            IR_EMITF(state, "%%%u", val.reg);
            break;

        case IRVAL_GLOBAL:
            IR_EMITF(state, "@\"%s\"", val.global);
            break;

        case IRVAL_STRING:
            IR_EMITF(state, "@.str.%u", val.reg);
            break;

        default:
            IMPOSSIBLE("Unexpected IR value tag: %d", val.tag);
    }
}

static struct symbol *
irgen_link_sym(struct irgen *state, struct decl *decl)
{
    INVARIANT(decl->bind, "Declaration has no binding");
    INVARIANT(BIND_IS_LINKED(decl->bind), "Declaration binding is not linked");
    return decl->bind->link_sym;
}

/*
 * Types
 */
static void
irgen_type(struct irgen *state, struct type *type)
{
    struct symbol *link_sym;
    size_t i;

    INVARIANT(type, "Expected a valid type");
    switch (type->tag) {
        case TYPE_BOOL:
        case TYPE_INT:
        case TYPE_UINT:
            IR_EMITF(state, "i%zu", type_bit_width(type));
            break;

        case TYPE_VOID:
        case TYPE_NEVER:
            IR_EMITF(state, "{}");
            break;

        case TYPE_PTR:
        case TYPE_PROC:
            IR_EMITF(state, "ptr");
            break;

        case TYPE_ARRAY:
            IR_EMITF(state, "[%zu x ", type->array.count);
            irgen_type(state, type->array.item);
            IR_EMITF(state, "]");
            break;

        case TYPE_SLICE:
            IR_EMITF(state, "{ ptr, i%zu }",  type_int_bits());
            break;

        case TYPE_STRUCT:
            if (type->strukt.decl) {
                link_sym = irgen_link_sym(state, &type->strukt.decl->decl);
                IR_EMITF(state, "%%\"%s\"", link_sym->str);
            } else {
                /*
                 * Anonymous structs
                 */
                IR_EMITF(state, "{ ");
                for (i = 0; i < type->strukt.fields_count; i++) {
                    if (i != 0)
                        IR_EMITF(state, ", ");

                    irgen_type(state, type->strukt.fields[i].type);
                }
                IR_EMITF(state, " }");
            }
            break;

        case TYPE_RANGE:
            IR_EMITF(state, "{ i%zu, i%zu }",
                     type_int_bits(), type_int_bits());
            break;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }
}

static void
irgen_type_ret(struct irgen *state, struct type *type)
{
    INVARIANT(type, "Expected a valid type");

    if (type_is_zst(type)) {
        IR_EMITF(state, "void");
    } else {
        irgen_type(state, type);
    }
}

/*
 * IR instruction helpers
 */
static struct irval
irgen_emit_simple0(struct irgen *state, const char *instr, struct type *type)
{
    struct irval out;

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = %s ", out.reg, instr);
    irgen_type(state, type);
    IR_EMITC(state, '\n');
    return out;
}

static struct irval
irgen_emit_simple2(struct irgen *state, const char *instr, struct type *type,
                   struct irval op1, struct irval op2)
{
    struct irval out;

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = %s ", out.reg, instr);
    irgen_type(state, type);

    IR_EMITC(state, ' ');
    irgen_val(state, op1);

    IR_EMITF(state, ", ");
    irgen_val(state, op2);

    IR_EMITC(state, '\n');
    return out;
}

static struct irval
irgen_emit_phi(struct irgen *state, struct type *type, unsigned n, ...)
{
    struct irval val, out;
    unsigned i, label;
    va_list args;

    va_start(args, n);
    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = phi ", out.reg);
    irgen_type(state, type);

    for (i = 0; i < n; i++) {
        val = va_arg(args, struct irval);
        label = va_arg(args, unsigned);

        if (i != 0)
            fputc(',', state->out);

        IR_EMITF(state, " [ ");
        irgen_val(state, val);
        IR_EMITF(state, ", %%b%u ]", label);
    }

    IR_EMITC(state, '\n');
    va_end(args);
    return out;
}

static struct irval
irgen_emit_conv(struct irgen *state, const char *instr, struct irval val,
                struct type *src, struct type *dst)
{
    struct irval out;

    out = IRVAL_REG(irgen_fresh_reg(state));

    IR_EMITF(state, "\t%%%u = %s ", out.reg, instr);
    irgen_type(state, src);

    IR_EMITC(state, ' ');
    irgen_val(state, val);
    IR_EMITF(state, " to ");
    irgen_type(state, dst);

    IR_EMITC(state, '\n');
    return out;
}

static struct irval
irgen_emit_gep(struct irgen *state, struct type *type, struct irval ptr,
               unsigned n, ...)
{
    struct gep_index {
        struct irval val;
        struct type *type;
    } *slot, *idxs;
    struct irval idx, out;
    struct type *idx_type, *conv;
    struct scratch_frame scratch;
    size_t i;
    va_list args;

    scratch_begin(&scratch);
    va_start(args, n);
    for (i = 0; i < n; i++) {
        idx = va_arg(args, struct irval);
        idx_type = va_arg(args, struct type *);

        if (idx_type && TYPE_IS_UINT(idx_type) &&
            type_bit_width(idx_type) < type_ptr_bits()) {
            conv = type_get_uint(NULL, type_ptr_bits());
            idx = irgen_emit_conv(state, "zext", idx, idx_type, conv);
            idx_type = conv;
        }

        slot = scratch_append(&scratch, sizeof(*slot));
        slot->val = idx;
        slot->type = idx_type;
    }
    va_end(args);

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = getelementptr ", out.reg);
    irgen_type(state, type);

    IR_EMITF(state, ", ptr ");
    irgen_val(state, ptr);

    idxs = scratch_data(&scratch);
    for (i = 0; i < n; i++) {
        IR_EMITF(state, ", ");
        if (idxs[i].type)
            irgen_type(state, idxs[i].type);
        else
            IR_EMITF(state, "i32");

        IR_EMITC(state, ' ');
        irgen_val(state, idxs[i].val);
    }

    IR_EMITC(state, '\n');
    scratch_end(&scratch);
    return out;
}

static struct irval
irgen_emit_extractvalue(struct irgen *state, struct irval arr,
                        struct type *arr_type, struct type *type, size_t idx)
{
    struct irval out;

    if (type_is_zst(arr_type) || type_is_zst(type))
        return IRVAL_POISON();

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = extractvalue ", out.reg);
    irgen_type(state, arr_type);
    IR_EMITC(state, ' ');
    irgen_val(state, arr);
    IR_EMITF(state, ", %zu\n", idx);
    return out;
}

static struct irval
irgen_emit_insertvalue(struct irgen *state, struct irval arr, struct type *arr_type,
                       struct irval val, struct type *type, size_t idx)
{
    struct irval out;

    if (type_is_zst(arr_type) || type_is_zst(type))
        return IRVAL_POISON();

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = insertvalue ", out.reg);
    irgen_type(state, arr_type);
    IR_EMITC(state, ' ');
    irgen_val(state, arr);
    IR_EMITF(state, ", ");
    irgen_type(state, type);
    IR_EMITC(state, ' ');
    irgen_val(state, val);
    IR_EMITF(state, ", %zu\n", idx);
    return out;
}

static struct irval
irgen_emit_load(struct irgen *state, struct type *type, struct irval slot)
{
    struct irval out;

    if (type_is_zst(type))
        return IRVAL_POISON();

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = load ", out.reg);
    irgen_type(state, type);

    IR_EMITF(state, ", ptr ");
    irgen_val(state, slot);
    IR_EMITC(state, '\n');
    return out;
}

static void
irgen_emit_store(struct irgen *state, struct type *type, struct irval slot,
                 struct irval val)
{
    if (type_is_zst(type))
        return;

    IR_EMITF(state, "\tstore ");
    irgen_type(state, type);
    IR_EMITC(state, ' ');
    irgen_val(state, val);
    IR_EMITF(state, ", ptr ");
    irgen_val(state, slot);
    IR_EMITC(state, '\n');
}

static void
irgen_emit_ret(struct irgen *state, struct type *type, struct irval val)
{
    if (state->terminated)
        return;

    IR_EMITF(state, "\tret ");
    irgen_type_ret(state, type);

    if (type && !type_is_zst(type)) {
        IR_EMITC(state, ' ');
        irgen_val(state, val);
    }

    IR_EMITC(state, '\n');
    state->terminated = true;
}

static void
irgen_emit_br(struct irgen *state, unsigned label)
{
    if (state->terminated)
        return;

    IR_EMITF(state, "\tbr label %%b%u\n", label);
    state->terminated = true;
}

static void
irgen_emit_condbr(struct irgen *state, struct irval cond,
                  unsigned t_label, unsigned f_label)
{
    if (state->terminated)
        return;

    IR_EMITF(state, "\tbr i1 ");
    irgen_val(state, cond);
    IR_EMITF(state, ", label %%b%u, label %%b%u\n", t_label, f_label);
    state->terminated = true;
}

static unsigned
irgen_emit_block(struct irgen *state, unsigned label)
{
    unsigned prev;

    prev = state->in_block;
    state->in_block = label;
    state->terminated = false;

    IR_EMITF(state, "b%u:\n", label);
    return prev;
}

/*
 * Expressions
 */
struct irval irgen_expr(struct irgen *state, struct expr *expr);

static struct irval
irgen_expr_addr(struct irgen *state, struct expr *expr)
{
    struct expr_ident *ident;
    struct expr_unop *unop;
    struct expr_index *index;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_macro *macro;
    struct irval val, ptr, idx;
    struct type *type;
    unsigned field_index;
    size_t i, j;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            if (ident->bind) {
                INVARIANT(BIND_IS_LINKED(ident->bind) && ident->bind->link_sym,
                          "Identifier binding is not linked");
                return IRVAL_GLOBAL(ident->bind->link_sym->str);
            }

            INVARIANT(ident->slot < state->slots_size,
                      "Local slot is out of bounds");
            INVARIANT(state->slots[ident->slot].tag != IRVAL_INVALID,
                      "Local slot is uninitialized");
            return state->slots[ident->slot];

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            if (unop->unop == UNOP_DEREF) {
                return irgen_expr(state, unop->op);
            }
            break;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);

            /*
             * Array operands must lvalues, while pointers can by anything
             */
            if (TYPE_IS_ARRAY(index->op->type)) {
                ptr = irgen_expr_addr(state, index->op);
                if (state->terminated)
                    return IRVAL_POISON();
                idx = irgen_expr(state, index->index);
                if (state->terminated)
                    return IRVAL_POISON();
                return irgen_emit_gep(state, index->op->type, ptr, 2,
                                      IRVAL_INT(0), NULL,
                                      idx, index->index->type);
            }

            if (TYPE_IS_SLICE(index->op->type)) {
                val = irgen_expr(state, index->op);
                if (state->terminated)
                    return IRVAL_POISON();

                idx = irgen_expr(state, index->index);
                if (state->terminated)
                    return IRVAL_POISON();

                ptr = irgen_emit_extractvalue(state, val, index->op->type,
                                              type_get_ptr(NULL, index->expr.type), 0);
            } else {
                ptr = irgen_expr(state, index->op);
                if (state->terminated)
                    return IRVAL_POISON();
                idx = irgen_expr(state, index->index);
                if (state->terminated)
                    return IRVAL_POISON();
            }

            return irgen_emit_gep(state, index->expr.type, ptr, 1,
                                  idx, index->index->type);

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind) {
                INVARIANT(BIND_IS_LINKED(access->bind) &&
                          access->bind->link_sym,
                          "Access binding is not linked");
                return IRVAL_GLOBAL(access->bind->link_sym->str);
            }

            type = access->op->type;
            if (TYPE_IS_PTR(type)) {
                ptr = irgen_expr(state, access->op);
                if (state->terminated)
                    return IRVAL_POISON();
                type = type->pointer;

                /*
                 * Auto-dereference struct pointers
                 */
                while (TYPE_IS_PTR(type)) {
                    ptr = irgen_emit_load(state, type, ptr);
                    type = type->pointer;
                }
            } else {
                ptr = irgen_expr_addr(state, access->op);
                if (state->terminated)
                    return IRVAL_POISON();
            }

            return irgen_emit_gep(state, type, ptr, 2,
                                  IRVAL_INT(0), NULL,
                                  IRVAL_INT(access->index), NULL);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            ptr = IRVAL_REG(array->slot);

            for (i = 0; i < array->args_count; i++) {
                val = irgen_expr(state, array->args[i]);
                if (state->terminated)
                    return IRVAL_POISON();
                if (type_is_zst(array->expr.type))
                    continue;

                idx = irgen_emit_gep(state, array->expr.type, ptr, 2,
                                     IRVAL_INT(0), NULL,
                                     IRVAL_INT(i), NULL);
                irgen_emit_store(state, array->args[i]->type, idx, val);
            }
            return ptr;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            INVARIANT(strukt->fields,
                      "Struct literal has unlowered fields");
            ptr = IRVAL_REG(strukt->slot);

            /*
             * Zero initialize the struct, then populate the fields
             */
            irgen_emit_store(state, strukt->expr.type, ptr, IRVAL_ZERO());

            for (i = 0; i < strukt->fields_count; i++) {
                for (j = 0; j < strukt->expr.type->strukt.fields_count; j++) {
                    if (strukt->expr.type->strukt.fields[j].name
                            == strukt->fields[i].name) {
                        field_index = strukt->expr.type->strukt.fields[j].index;
                        break;
                    }
                }

                INVARIANT(j != strukt->expr.type->strukt.fields_count,
                          "Struct field was not found");

                val = irgen_expr(state, strukt->fields[i].value);
                if (state->terminated)
                    return IRVAL_POISON();
                if (type_is_zst(strukt->fields[i].value->type))
                    continue;

                idx = irgen_emit_gep(state, strukt->expr.type, ptr, 2,
                                     IRVAL_INT(0), NULL,
                                     IRVAL_INT(field_index), NULL);
                irgen_emit_store(state, strukt->fields[i].value->type, idx, val);
            }
            return ptr;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return irgen_expr_addr(state, macro->expand);
            break;

        default:
            break;
    }

    IMPOSSIBLE("Unexpected expression tag: %d", expr->tag);
}

static struct irval
irgen_expr_literal(struct irgen *state, struct expr *expr)
{
    switch (expr->ctval.tag) {
        case VALUE_INTEGER:
        case VALUE_BOOL:
            return IRVAL_INT(value_to_i64(expr->ctval));

        case VALUE_STRING:
            return irgen_alloc_string(state, expr->ctval.string);

        default:
            IMPOSSIBLE("Unexpected constant value tag: %d", expr->ctval.tag);
    }
}

static struct irval
irgen_expr_binop(struct irgen *state, struct expr_binop *expr)
{
    struct expr *op_lhs;
    struct irval lhs, rhs, tmp;
    unsigned block_lhs, block_rhs, rhs_label, merge_label;
    const char *instr;
    bool unsigned_op, rhs_term;

    if (expr->expr.ctval.tag != VALUE_INVALID) {
        INVARIANT(VALUE_IS_INTEGER(expr->expr.ctval) ||
                  VALUE_IS_BOOL(expr->expr.ctval));
        return IRVAL_INT(value_to_i64(expr->expr.ctval));
    }

    if (expr->binop == BINOP_RANGE) {
        lhs = irgen_expr(state, expr->op_lhs);
        if (state->terminated)
            return IRVAL_POISON();
        rhs = irgen_expr(state, expr->op_rhs);
        if (state->terminated)
            return IRVAL_POISON();
        tmp = irgen_emit_insertvalue(state, IRVAL_POISON(), expr->expr.type,
                                     lhs, expr->op_lhs->type, 0);
        return irgen_emit_insertvalue(state, tmp, expr->expr.type,
                                      rhs, expr->op_rhs->type, 1);
    }

    unsigned_op = TYPE_IS_UINT(expr->op_lhs->type)
               || TYPE_IS_PTR(expr->op_lhs->type);

    /*
     * Select the correct IR instruction
     */
    switch (expr->binop) {
        case BINOP_BOOL_OR:
        case BINOP_BOOL_AND:
        case BINOP_SET:
            instr = NULL;
            break;

        case BINOP_EQ:
            instr = "icmp eq";
            break;

        case BINOP_NOTEQ:
            instr = "icmp ne";
            break;

        case BINOP_GT:
            instr = unsigned_op ? "icmp ugt": "icmp sgt";
            break;

        case BINOP_GTEQ:
            instr = unsigned_op ? "icmp uge": "icmp sge";
            break;

        case BINOP_LT:
            instr = unsigned_op ? "icmp ult": "icmp slt";
            break;

        case BINOP_LTEQ:
            instr = unsigned_op ? "icmp ule": "icmp sle";
            break;

        case BINOP_OR:
        case BINOP_OR_SET:
            instr = "or";
            break;

        case BINOP_AND:
        case BINOP_AND_SET:
            instr = "and";
            break;

        case BINOP_XOR:
        case BINOP_XOR_SET:
            instr = "xor";
            break;

        case BINOP_SHL:
        case BINOP_SHL_SET:
            instr = "shl";
            break;

        case BINOP_SHR:
        case BINOP_SHR_SET:
            instr = unsigned_op ? "lshr": "ashr";
            break;

        case BINOP_ADD:
        case BINOP_ADD_SET:
            instr = "add";
            break;

        case BINOP_SUB:
        case BINOP_SUB_SET:
            instr = "sub";
            break;

        case BINOP_MUL:
        case BINOP_MUL_SET:
            instr = "mul";
            break;

        case BINOP_DIV:
        case BINOP_DIV_SET:
            instr = unsigned_op ? "udiv": "sdiv";
            break;

        case BINOP_MOD:
        case BINOP_MOD_SET:
            instr = unsigned_op ? "urem": "srem";
            break;

        default:
            IMPOSSIBLE("Unexpected binary operator: %d", expr->binop);
    }

    /*
     * Assignments require lvalue handling
     */
    if (expr->binop >= BINOP_SET && expr->binop <= BINOP_MOD_SET) {
        op_lhs = expr_expand(expr->op_lhs);
        if (EXPR_IS_IDENT(op_lhs) &&
            EXPR_AS_IDENT(op_lhs)->sym == symbol_underscore) {
            irgen_expr(state, expr->op_rhs);
            return IRVAL_POISON();
        }

        lhs = irgen_expr_addr(state, expr->op_lhs);
        if (state->terminated)
            return IRVAL_POISON();

        rhs = irgen_expr(state, expr->op_rhs);
        if (state->terminated)
            return IRVAL_POISON();

        if (expr->binop != BINOP_SET) {
            tmp = irgen_emit_load(state, expr->op_lhs->type, lhs);

            rhs = irgen_emit_simple2(state, instr, expr->op_lhs->type,
                                     tmp, rhs);
        }

        irgen_emit_store(state, expr->op_lhs->type, lhs, rhs);
        return IRVAL_POISON();
    }

    lhs = irgen_expr(state, expr->op_lhs);
    if (state->terminated)
        return IRVAL_POISON();

    /*
     * Logical && and || require shortcircuiting
     */
    if (expr->binop == BINOP_BOOL_OR || expr->binop == BINOP_BOOL_AND) {
        rhs_label = irgen_fresh_label(state);
        merge_label = irgen_fresh_label(state);

        if (expr->binop == BINOP_BOOL_AND) {
            irgen_emit_condbr(state, lhs, rhs_label, merge_label);
        } else {
            irgen_emit_condbr(state, lhs, merge_label, rhs_label);
        }

        block_lhs = irgen_emit_block(state, rhs_label);
        rhs = irgen_expr(state, expr->op_rhs);
        rhs_term = state->terminated;

        irgen_emit_br(state, merge_label);
        block_rhs = irgen_emit_block(state, merge_label);

        /*
         * Coming from block_lhs means we exited early,
         * for && this means false, while for || this means true
         */
        if (rhs_term)
            return IRVAL_INT(expr->binop == BINOP_BOOL_OR);

        return irgen_emit_phi(state, expr->expr.type, 2,
                              IRVAL_INT(expr->binop == BINOP_BOOL_OR),
                              block_lhs, rhs, block_rhs);
    }

    rhs = irgen_expr(state, expr->op_rhs);
    if (state->terminated)
        return IRVAL_POISON();

    return irgen_emit_simple2(state, instr, expr->op_lhs->type, lhs, rhs);
}

static struct irval
irgen_expr_unop(struct irgen *state, struct expr_unop *expr)
{
    struct irval op;

    if (expr->unop == UNOP_ADDROF) {
        return irgen_expr_addr(state, expr->op);
    }

    op = irgen_expr(state, expr->op);
    if (state->terminated)
        return IRVAL_POISON();

    switch (expr->unop) {
        case UNOP_DEREF:
            return irgen_emit_load(state, expr->expr.type, op);

        case UNOP_NOT:
            return irgen_emit_simple2(state, "xor", expr->expr.type,
                                      op, IRVAL_INT(-1));

        case UNOP_NEG:
            return irgen_emit_simple2(state, "sub", expr->expr.type,
                                      IRVAL_INT(0), op);

        default:
            IMPOSSIBLE("Unexpected unary operator: %d", expr->unop);
    }
}

static struct irval
irgen_expr_call(struct irgen *state, struct expr_call *expr)
{
    struct irval func, out, val, *vals;
    struct scratch_frame scratch;
    unsigned i, k;

    func = irgen_expr(state, expr->op);
    if (state->terminated)
        return IRVAL_POISON();

    scratch_begin(&scratch);
    for (i = 0; i < expr->args_count; i++) {
        val = irgen_expr(state, expr->args[i]);
        if (state->terminated) {
            scratch_end(&scratch);
            return IRVAL_POISON();
        }
        vals = scratch_append(&scratch, sizeof(struct irval));
        *vals = val;
    }
    vals = scratch_data(&scratch);

    if (type_is_zst(expr->expr.type)) {
        out = IRVAL_POISON();
        IR_EMITF(state, "\tcall ");
    } else {
        out = IRVAL_REG(irgen_fresh_reg(state));
        IR_EMITF(state, "\t%%%u = call ", out.reg);
    }

    irgen_type_ret(state, expr->expr.type);
    IR_EMITC(state, ' ');
    irgen_val(state, func);
    IR_EMITC(state, '(');

    for (i = 0, k = 0; i < expr->args_count; i++) {
        if (type_is_zst(expr->args[i]->type))
            continue;

        if (k != 0)
            IR_EMITF(state, ", ");

        irgen_type(state, expr->args[i]->type);
        IR_EMITC(state, ' ');
        irgen_val(state, vals[i]);
        k++;
    }

    IR_EMITF(state, ")\n");
    scratch_end(&scratch);

    if (TYPE_IS_NEVER(expr->expr.type)) {
        IR_EMITF(state, "\tunreachable\n");
        state->terminated = true;
    }
    return out;
}

static struct irval
irgen_expr_access(struct irgen *state, struct expr_access *expr)
{
    struct irval val;

    val = irgen_expr(state, expr->op);
    if (state->terminated)
        return IRVAL_POISON();
    return irgen_emit_extractvalue(state, val, expr->op->type,
                                   expr->expr.type, expr->index);
}

static struct irval
irgen_expr_index(struct irgen *state, struct expr_index *expr)
{
    struct irval val, idx, ptr, start, end, len;
    struct type *elem_type;

    if (TYPE_IS_RANGE(expr->index->type)) {
        elem_type = expr->expr.type->slice.item;

        if (TYPE_IS_ARRAY(expr->op->type)) {
            ptr = irgen_expr_addr(state, expr->op);
            if (state->terminated)
                return IRVAL_POISON();
        } else if (TYPE_IS_SLICE(expr->op->type)) {
            val = irgen_expr(state, expr->op);
            if (state->terminated)
                return IRVAL_POISON();
            ptr = irgen_emit_extractvalue(state, val, expr->op->type,
                                          type_get_ptr(NULL, elem_type), 0);
        } else {
            INVARIANT(TYPE_IS_PTR(expr->op->type),
                      "Expected pointer, slice, or array operand");
            ptr = irgen_expr(state, expr->op);
            if (state->terminated)
                return IRVAL_POISON();
        }

        /*
         * Extract the start and end values from the range
         */
        val = irgen_expr(state, expr->index);
        if (state->terminated)
            return IRVAL_POISON();
        start = irgen_emit_extractvalue(state, val, expr->index->type,
                                        type_get_int(NULL, 0), 0);
        end = irgen_emit_extractvalue(state, val, expr->index->type,
                                      type_get_int(NULL, 0), 1);

        /*
         * Add the start offset to the ptr and calculate the length
         */
        ptr = irgen_emit_gep(state, elem_type, ptr, 1,
                             start, type_get_int(NULL, 0));
        len = irgen_emit_simple2(state, "sub", type_get_int(NULL, 0), end, start);

        val = irgen_emit_insertvalue(state, IRVAL_POISON(), expr->expr.type,
                                     ptr, type_get_ptr(NULL, elem_type), 0);
        return irgen_emit_insertvalue(state, val, expr->expr.type,
                                      len, type_get_int(NULL, 0), 1);
    }

    val = irgen_expr(state, expr->op);
    if (state->terminated)
        return IRVAL_POISON();
    idx = irgen_expr(state, expr->index);
    if (state->terminated)
        return IRVAL_POISON();
    if (type_is_zst(expr->expr.type))
        return IRVAL_POISON();

    INVARIANT(TYPE_IS_ARRAY(expr->op->type));

    /*
     * Materialize the hoisted array into its temporary slot
     */
    ptr = IRVAL_REG(expr->slot);
    irgen_emit_store(state, expr->op->type, ptr, val);
    ptr = irgen_emit_gep(state, expr->op->type, ptr, 2,
                         IRVAL_INT(0), NULL,
                         idx, expr->index->type);

    return irgen_emit_load(state, expr->expr.type, ptr);
}

static const char *
irgen_cast_instr(const struct type *src, const struct type *dst)
{
    size_t src_bits, dst_bits;
    bool src_ptr, dst_ptr;

    src_ptr = TYPE_IS_PTR(src);
    dst_ptr = TYPE_IS_PTR(dst);
    if (src_ptr && dst_ptr)
        return NULL;

    if (src_ptr)
        return "ptrtoint";

    if (dst_ptr)
        return "inttoptr";

    src_bits = type_bit_width(src);
    dst_bits = type_bit_width(dst);

    if (src_bits == dst_bits)
        return NULL;

    if (dst_bits < src_bits)
        return "trunc";

    return TYPE_IS_INT(src) ? "sext" : "zext";
}

static struct irval
irgen_init_array(struct irgen *state, struct type *type, struct type *inner,
                 size_t count, struct irval val, struct irval ptr, struct irval idx)
{
    unsigned loop_label, body_label, done_label;
    struct irval next, idx_val, cond, elem_ptr;
    struct type *idx_type;

    idx_type = type_get_uint(NULL, type_ptr_bits());
    irgen_emit_store(state, idx_type, idx, IRVAL_INT(0));

    loop_label = irgen_fresh_label(state);
    body_label = irgen_fresh_label(state);
    done_label = irgen_fresh_label(state);

    irgen_emit_br(state, loop_label);
    irgen_emit_block(state, loop_label);

    idx_val = irgen_emit_load(state, idx_type, idx);
    cond = irgen_emit_simple2(state, "icmp ult", idx_type,
                              idx_val, IRVAL_INT(count));
    irgen_emit_condbr(state, cond, body_label, done_label);

    irgen_emit_block(state, body_label);
    elem_ptr = irgen_emit_gep(state, type, ptr, 2,
                              IRVAL_INT(0), NULL, idx_val, idx_type);
    irgen_emit_store(state, inner, elem_ptr, val);
    next = irgen_emit_simple2(state, "add", idx_type,
                              idx_val, IRVAL_INT(1));
    irgen_emit_store(state, idx_type, idx, next);
    irgen_emit_br(state, loop_label);

    irgen_emit_block(state, done_label);
    return irgen_emit_load(state, type, ptr);
}

static struct irval
irgen_runtime_value(struct irgen *state, struct type *type, struct value val)
{
    struct struct_field *field;
    struct irval out, elem;
    unsigned index;
    size_t i;

    if (type_is_zst(type))
        return IRVAL_POISON();

    out = IRVAL_UNDEF();
    if (TYPE_IS_ARRAY(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) &&
                  val.agg.count == type->array.count);
        for (i = 0; i < type->array.count; i++) {
            if (type_is_zst(type->array.item))
                continue;

            elem = irgen_runtime_value(state, type->array.item,
                                       val.agg.items[i]);
            out = irgen_emit_insertvalue(state, out, type, elem,
                                         type->array.item, i);
        }
        return out;
    }

    if (TYPE_IS_STRUCT(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) &&
                  val.agg.count == type->strukt.fields_count);
        for (i = 0; i < type->strukt.fields_count; i++) {
            field = &type->strukt.fields[i];
            if (type_is_zst(field->type))
                continue;

            index = field->index;
            INVARIANT(index < val.agg.count, "Field index out of bounds");

            elem = irgen_runtime_value(state, field->type,
                                       val.agg.items[index]);
            out = irgen_emit_insertvalue(state, out, type, elem,
                                         field->type, index);
        }
        return out;
    }

    if (TYPE_IS_RANGE(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) && val.agg.count == 2);
        elem = irgen_runtime_value(state, type_get_int(NULL, 0),
                                   val.agg.items[0]);
        out = irgen_emit_insertvalue(state, out, type, elem,
                                     type_get_int(NULL, 0), 0);
        elem = irgen_runtime_value(state, type_get_int(NULL, 0),
                                   val.agg.items[1]);
        return irgen_emit_insertvalue(state, out, type, elem,
                                      type_get_int(NULL, 0), 1);
    }

    if (TYPE_IS_SLICE(type)) {
        if (VALUE_IS_AGGREGATE(val) && val.agg.count == 0)
            return IRVAL_ZERO();
        IMPOSSIBLE("Non-empty slice cannot be materialized");
    }

    if (TYPE_IS_VOID(type) || TYPE_IS_NEVER(type) ||
        TYPE_IS_EXPR(type) || TYPE_IS_OPAQUE(type))
        return IRVAL_ZERO();

    switch (val.tag) {
        case VALUE_INTEGER:
        case VALUE_BOOL:
            out = IRVAL_INT(value_to_i64(val));
            if (TYPE_IS_PTR(type)) {
                return irgen_emit_conv(state, "inttoptr", out,
                                       type_get_uint(NULL, type_ptr_bits()),
                                       type);
            }
            return out;

        case VALUE_STRING:
            return irgen_alloc_string(state, val.string);

        default:
            IMPOSSIBLE("Unexpected constant value tag: %d", val.tag);
    }
}

static struct irval
irgen_expr_macro(struct irgen *state, struct expr_macro *expr)
{
    struct type *type;
    struct expr *arg;
    struct irval val, ptr;
    const char *instr;
    size_t count;

    switch (expr->macro->tag) {
        case MACRO_EXPAND:
            INVARIANT(expr->expand, "Macro expansion expression is missing");
            return irgen_expr(state, expr->expand);

        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            INVARIANT(VALUE_IS_INTEGER(expr->expr.ctval));
            return IRVAL_INT(value_to_i64(expr->expr.ctval));

        case MACRO_EVAL:
            INVARIANT(expr->expr.ctval.tag != VALUE_INVALID,
                      "Folded @eval expression is missing its value");
            return irgen_runtime_value(state, expr->expr.type,
                                       expr->expr.ctval);

        case MACRO_CAST:
            /*
             * Untyped expressions can be directly emitted
             */
            if (expr->expr.ctval.tag != VALUE_INVALID) {
                if (expr->expr.ctval.tag == VALUE_STRING)
                    return irgen_alloc_string(state, expr->expr.ctval.string);

                INVARIANT(VALUE_IS_INTEGER(expr->expr.ctval) ||
                          VALUE_IS_BOOL(expr->expr.ctval));
                val = IRVAL_INT(value_to_i64(expr->expr.ctval));
                if (TYPE_IS_PTR(expr->expr.type)) {
                    return irgen_emit_conv(state, "inttoptr", val,
                                           type_get_uint(NULL, type_ptr_bits()),
                                           expr->expr.type);
                }
                return val;
            }

            arg = expr->args[1];
            val = irgen_expr(state, arg);
            if (state->terminated)
                return IRVAL_POISON();

            if (TYPE_IS_BOOL(expr->expr.type) && !TYPE_IS_BOOL(arg->type)) {
                /*
                 * Special case for booleans, do not simply truncate to i1
                 */
                return irgen_emit_simple2(state, "icmp ne", arg->type,
                                          val, IRVAL_ZERO());
            }

            instr = irgen_cast_instr(arg->type, expr->expr.type);
            return instr
                 ? irgen_emit_conv(state, instr, val, arg->type, expr->expr.type)
                 : val;

        case MACRO_SLICE:
            arg = expr->args[0];

            if (TYPE_IS_PTR(arg->type)) {
                type = arg->type->pointer->array.item;
                count = arg->type->pointer->array.count;
                ptr = irgen_expr(state, arg);
            } else {
                type = arg->type->array.item;
                count = arg->type->array.count;
                ptr = irgen_expr_addr(state, arg);
            }

            if (state->terminated)
                return IRVAL_POISON();

            val = IRVAL_UNDEF();
            val = irgen_emit_insertvalue(state, val, expr->expr.type,
                                         ptr, type_get_ptr(NULL, type), 0);
            val = irgen_emit_insertvalue(state, val, expr->expr.type,
                                         IRVAL_INT(count), type_get_int(NULL, 0), 1);
            return val;

        case MACRO_TRAP:
            IR_EMITF(state, "\tcall void @llvm.trap()\n");
            return IRVAL_POISON();

        case MACRO_ZERO:
            return type_is_zst(expr->expr.type)
                 ? IRVAL_POISON()
                 : IRVAL_ZERO();

        case MACRO_UNDEF:
            return type_is_zst(expr->expr.type)
                 ? IRVAL_POISON()
                 : IRVAL_UNDEF();

        case MACRO_FILL:
            type = expr->expr.type->array.item;
            count = expr->expr.type->array.count;

            val = irgen_expr(state, expr->args[0]);
            if (state->terminated)
                return IRVAL_POISON();

            if (type_is_zst(expr->expr.type) || count == 0)
                return IRVAL_POISON();

            if (val.tag == IRVAL_ZERO || val.tag == IRVAL_UNDEF)
                return val;

            return irgen_init_array(state, expr->expr.type, type, count,
                                    val, IRVAL_REG(expr->slot),
                                    IRVAL_REG(expr->idx_slot));

        default:
            IMPOSSIBLE("Unexpected macro tag: %d", expr->macro->tag);
    }
}

static void
irgen_block_item(struct irgen *state, struct decl *decl)
{
    struct decl_var *var;
    struct irval slot, val;

    switch (decl->tag) {
        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (var->decl.name == symbol_underscore) {
                if (var->value)
                    irgen_expr(state, var->value);
                break;
            }

            INVARIANT(var->slot < state->slots_size,
                      "Local slot is out of bounds");
            slot = state->slots[var->slot];
            INVARIANT(slot.tag != IRVAL_INVALID, "Local slot is uninitialized");

            if (var->value) {
                val = irgen_expr(state, var->value);
                if (!state->terminated)
                    irgen_emit_store(state, var->type, slot, val);
            }
            break;

        case DECL_EXPR:
            irgen_expr(state, DECL_AS_EXPR(decl)->expr);
            break;

        default:
            IMPOSSIBLE("Unexpected declaration tag: %d", decl->tag);
    }
}

static struct irval
irgen_expr_block(struct irgen *state, struct expr_block *expr)
{
    struct irval val;
    unsigned saved_exit, saved_slot, exit;
    struct type *saved_type;
    size_t i;

    if (expr->yield_type) {
        saved_exit = state->yield_exit;
        saved_slot = state->yield_slot;
        saved_type = state->yield_type;

        exit = irgen_fresh_label(state);
        state->yield_exit = exit;
        state->yield_slot = expr->slot;
        state->yield_type = expr->expr.type;
    }

    for (i = 0; i < expr->items_count; i++) {
        if (state->terminated)
            break;

        irgen_block_item(state, expr->items[i]);
    }

    if (!expr->yield_type)
        return IRVAL_POISON();

    irgen_emit_br(state, exit);
    irgen_emit_block(state, exit);
    val = expr->slot
        ? irgen_emit_load(state, expr->expr.type, IRVAL_REG(expr->slot))
        : IRVAL_POISON();

    state->yield_exit = saved_exit;
    state->yield_slot = saved_slot;
    state->yield_type = saved_type;
    return val;
}

static struct irval
irgen_expr_return(struct irgen *state, struct expr_return *expr)
{
    struct irval val;

    if (expr->value) {
        val = irgen_expr(state, expr->value);
        irgen_emit_ret(state, expr->value->type, val);
    } else {
        val = IRVAL_POISON();
        irgen_emit_ret(state, type_get_void(NULL), val);
    }

    return IRVAL_POISON();
}

static struct irval
irgen_expr_yield(struct irgen *state, struct expr_yield *expr)
{
    struct irval val;

    INVARIANT(state->yield_exit != 0, "Yield without enclosing block");

    val = IRVAL_POISON();
    if (expr->value) {
        val = irgen_expr(state, expr->value);
        if (state->terminated)
            return IRVAL_POISON();
    }

    if (state->yield_slot && state->yield_type) {
        irgen_emit_store(state, state->yield_type,
                         IRVAL_REG(state->yield_slot), val);
    }
    irgen_emit_br(state, state->yield_exit);
    return IRVAL_POISON();
}

/*
 * IR structure
 *
 *      ...
 *      br i1 %cond, label %t_label, label %f_label
 * t_label:
 *      ...
 *      br label %merge_label
 * f_label:
 *      ...
 *      br label %merge_label
 *  merge_label:
 *      ...
 */
static struct irval
irgen_expr_if(struct irgen *state, struct expr_if *expr)
{
    struct irval cond, val;
    unsigned t_label, f_label, merge_label;
    bool t_term, f_term;

    cond = irgen_expr(state, expr->cond);
    if (state->terminated)
        return IRVAL_POISON();

    t_label = irgen_fresh_label(state);

    if (expr->b_false) {
        f_label = irgen_fresh_label(state);
        merge_label = irgen_fresh_label(state);
        irgen_emit_condbr(state, cond, t_label, f_label);
    } else {
        merge_label = irgen_fresh_label(state);
        irgen_emit_condbr(state, cond, t_label, merge_label);
    }

    irgen_emit_block(state, t_label);
    val = irgen_expr(state, expr->b_true);
    if (!state->terminated && expr->slot) {
        irgen_emit_store(state, expr->expr.type,
                         IRVAL_REG(expr->slot), val);
    }
    t_term = state->terminated;
    irgen_emit_br(state, merge_label);

    if (expr->b_false) {
        irgen_emit_block(state, f_label);
        val = irgen_expr(state, expr->b_false);
        if (!state->terminated && expr->slot) {
            irgen_emit_store(state, expr->expr.type,
                             IRVAL_REG(expr->slot), val);
        }
        f_term = state->terminated;
        irgen_emit_br(state, merge_label);

        if (t_term && f_term) {
            state->terminated = true;
            return IRVAL_POISON();
        }
    }

    irgen_emit_block(state, merge_label);
    if (expr->slot) {
        return irgen_emit_load(state, expr->expr.type,
                               IRVAL_REG(expr->slot));
    }
    return IRVAL_POISON();
}

/*
 * IR structure
 *
 *      ...
 *      br label %cond_label
 * cond_label:
 *      ...
 *      br i1 %cond, label %body_label, label %exit_label
 * body_label:
 *      ...
 *      br label %cond_label
 * exit_label:
 *      ...
 */
static struct irval
irgen_expr_while(struct irgen *state, struct expr_while *expr)
{
    struct irval cond;
    unsigned cond_label, body_label, exit_label;
    unsigned saved_cond, saved_exit;

    cond_label = irgen_fresh_label(state);
    body_label = irgen_fresh_label(state);
    exit_label = irgen_fresh_label(state);

    irgen_emit_br(state, cond_label);
    irgen_emit_block(state, cond_label);
    cond = irgen_expr(state, expr->cond);
    if (state->terminated)
        return IRVAL_POISON();
    irgen_emit_condbr(state, cond, body_label, exit_label);

    saved_cond = state->loop_cond;
    saved_exit = state->loop_exit;
    state->loop_cond = cond_label;
    state->loop_exit = exit_label;

    irgen_emit_block(state, body_label);
    irgen_expr(state, expr->body);
    irgen_emit_br(state, cond_label);

    state->loop_cond = saved_cond;
    state->loop_exit = saved_exit;

    irgen_emit_block(state, exit_label);
    return IRVAL_POISON();
}

static struct irval
irgen_expr_continue(struct irgen *state, struct expr *expr)
{
    irgen_emit_br(state, state->loop_cond);
    return IRVAL_POISON();
}

static struct irval
irgen_expr_break(struct irgen *state, struct expr *expr)
{
    irgen_emit_br(state, state->loop_exit);
    return IRVAL_POISON();
}

struct irval
irgen_expr(struct irgen *state, struct expr *expr)
{
    struct irval val, ptr;

    if (expr_is_mem(expr)) {
        ptr = irgen_expr_addr(state, expr);
        if (state->terminated)
            return IRVAL_POISON();
        val = !type_is_sized(expr->type)
            ? ptr
            : irgen_emit_load(state, expr->type, ptr);
    } else {
        switch (expr->tag) {
            case EXPR_LITERAL:
                val = irgen_expr_literal(state, expr);
                break;

            case EXPR_BINOP:
                val = irgen_expr_binop(state, EXPR_AS_BINOP(expr));
                break;

            case EXPR_UNOP:
                val = irgen_expr_unop(state, EXPR_AS_UNOP(expr));
                break;

            case EXPR_CALL:
                val = irgen_expr_call(state, EXPR_AS_CALL(expr));
                break;

            case EXPR_INDEX:
                val = irgen_expr_index(state, EXPR_AS_INDEX(expr));
                break;

            case EXPR_ACCESS:
                val = irgen_expr_access(state, EXPR_AS_ACCESS(expr));
                break;

            case EXPR_MACRO:
                val = irgen_expr_macro(state, EXPR_AS_MACRO(expr));
                break;

            case EXPR_BLOCK:
                val = irgen_expr_block(state, EXPR_AS_BLOCK(expr));
                break;

            case EXPR_IF:
                val = irgen_expr_if(state, EXPR_AS_IF(expr));
                break;

            case EXPR_RETURN:
                val = irgen_expr_return(state, EXPR_AS_RETURN(expr));
                break;

            case EXPR_YIELD:
                val = irgen_expr_yield(state, EXPR_AS_YIELD(expr));
                break;

            case EXPR_WHILE:
                val = irgen_expr_while(state, EXPR_AS_WHILE(expr));
                break;

            case EXPR_CONTINUE:
                val = irgen_expr_continue(state, (struct expr *)expr);
                break;

            case EXPR_BREAK:
                val = irgen_expr_break(state, (struct expr *)expr);
                break;

            default:
                IMPOSSIBLE("Unexpected expression tag: %d", expr->tag);
        }
    }

    if (expr->type && TYPE_IS_NEVER(expr->type) && !state->terminated) {
        IR_EMITF(state, "\tunreachable\n");
        state->terminated = true;
        return IRVAL_POISON();
    }

    return val;
}

/*
 * Hoist local vars to the first IR block for mem2reg
 */
static void irgen_hoist_expr(struct irgen *state, struct expr *expr);

static void
irgen_hoist_decl(struct irgen *state, struct decl *decl)
{
    struct decl_var *var;
    struct irval slot;

    switch (decl->tag) {
        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (var->decl.name != symbol_underscore) {
                slot = irgen_emit_simple0(state, "alloca", var->type);
                irgen_alloc_slot(state, var->slot, slot);
            }
            irgen_hoist_expr(state, var->value);
            break;

        case DECL_EXPR:
            irgen_hoist_expr(state, DECL_AS_EXPR(decl)->expr);
            break;

        default:
            IMPOSSIBLE("Unexpected declaration tag: %d", decl->tag);
    }
}

static void
irgen_hoist_expr(struct irgen *state, struct expr *expr)
{
    struct expr_call *call;
    struct expr_array *array;
    struct expr_index *index;
    struct expr_struct *strukt;
    struct expr_macro *macro;
    struct expr_block *block;
    struct expr_if *e_if;
    size_t i;

    if (!expr)
        return;

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_IDENT:
            break;

        case EXPR_BINOP:
            if (expr->ctval.tag == VALUE_INVALID) {
                irgen_hoist_expr(state, EXPR_AS_BINOP(expr)->op_lhs);
                irgen_hoist_expr(state, EXPR_AS_BINOP(expr)->op_rhs);
            }
            break;

        case EXPR_UNOP:
            irgen_hoist_expr(state, EXPR_AS_UNOP(expr)->op);
            break;

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            irgen_hoist_expr(state, call->op);
            for (i = 0; i < call->args_count; i++) {
                irgen_hoist_expr(state, call->args[i]);
            }
            break;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            if (TYPE_IS_ARRAY(index->op->type) && !expr_is_mem(index->op)) {
                index->slot = irgen_emit_simple0(state, "alloca",
                                                 index->op->type).reg;
            }
            irgen_hoist_expr(state, index->op);
            irgen_hoist_expr(state, index->index);
            break;

        case EXPR_ACCESS:
            irgen_hoist_expr(state, EXPR_AS_ACCESS(expr)->op);
            break;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            array->slot = irgen_emit_simple0(state, "alloca", expr->type).reg;
            for (i = 0; i < array->args_count; i++) {
                irgen_hoist_expr(state, array->args[i]);
            }
            break;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            INVARIANT(strukt->fields,
                      "Struct literal has unlowered fields");
            strukt->slot = irgen_emit_simple0(state, "alloca", expr->type).reg;
            for (i = 0; i < strukt->fields_count; i++) {
                irgen_hoist_expr(state, strukt->fields[i].value);
            }
            break;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);

            if (macro->expand) {
                irgen_hoist_expr(state, macro->expand);
            } else if (macro->macro->tag == MACRO_CAST) {
                if (expr->ctval.tag == VALUE_INVALID)
                    irgen_hoist_expr(state, macro->args[1]);
            } else if (macro->macro->tag == MACRO_SLICE) {
                irgen_hoist_expr(state, macro->args[0]);
            } else if (macro->macro->tag == MACRO_FILL) {
                if (!type_is_zst(expr->type) && expr->type->array.count > 0) {
                    macro->slot = irgen_emit_simple0(state, "alloca", expr->type).reg;
                    macro->idx_slot = irgen_emit_simple0(state, "alloca",
                                                         type_get_uint(NULL, type_ptr_bits())).reg;
                }
                irgen_hoist_expr(state, macro->args[0]);
            }
            break;

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            if (block->yield_type && !type_is_zst(expr->type)) {
                block->slot = irgen_emit_simple0(state, "alloca", expr->type).reg;
            }
            for (i = 0; i < block->items_count; i++)
                irgen_hoist_decl(state, block->items[i]);
            break;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            if (!TYPE_IS_NEVER(expr->type) && !type_is_zst(expr->type)) {
                e_if->slot = irgen_emit_simple0(state, "alloca", expr->type).reg;
            }
            irgen_hoist_expr(state, e_if->cond);
            irgen_hoist_expr(state, e_if->b_true);
            irgen_hoist_expr(state, e_if->b_false);
            break;

        case EXPR_WHILE:
            irgen_hoist_expr(state, EXPR_AS_WHILE(expr)->cond);
            irgen_hoist_expr(state, EXPR_AS_WHILE(expr)->body);
            break;

        case EXPR_RETURN:
            irgen_hoist_expr(state, EXPR_AS_RETURN(expr)->value);
            break;

        case EXPR_YIELD:
            irgen_hoist_expr(state, EXPR_AS_YIELD(expr)->value);
            break;

        case EXPR_CONTINUE:
        case EXPR_BREAK:
            break;

        default:
            IMPOSSIBLE("Unexpected expression tag: %d", expr->tag);
    }
}

/*
 * Declarations
 */
static void
irgen_decl_proc(struct irgen *state, struct decl_proc *decl)
{
    struct param *ptr;
    struct symbol *link_sym;
    struct irval slot;
    unsigned reg, i, k;

    if (!BIND_IS_EMIT(decl->decl.bind))
        return;

    INVARIANT(decl->args_count == 0 || decl->args,
              "Procedure '%pS' has unlowered parameters",
              decl->decl.name);
    link_sym = irgen_link_sym(state, &decl->decl);

    /*
     * External declaration
     */
    if (BIND_IS_EXTERN(decl->decl.bind)) {
        IR_EMITF(state, "\ndeclare ");
        irgen_type_ret(state, decl->out);
        IR_EMITF(state, " @\"%s\"(", link_sym->str);

        for (i = 0, k = 0; i < decl->args_count; i++) {
            ptr = &decl->args[i];
            if (type_is_zst(ptr->type))
                continue;

            if (k != 0)
                IR_EMITF(state, ", ");

            irgen_type(state, ptr->type);
            k++;
        }

        IR_EMITF(state, ")%s\n",
                 TYPE_IS_NEVER(decl->out) ? " noreturn" : "");
        return;
    }

    state->regs = 0;
    state->labels = 0;

    IR_EMITF(state, "\ndefine ");
    irgen_type_ret(state, decl->out);
    IR_EMITF(state, " @\"%s\"(", link_sym->str);

    for (i = 0, k = 0; i < decl->args_count; i++) {
        ptr = &decl->args[i];
        if (type_is_zst(ptr->type))
            continue;

        if (k != 0)
            IR_EMITF(state, ", ");

        irgen_type(state, ptr->type);
        IR_EMITF(state, " %%%u", irgen_fresh_reg(state));
        k++;
    }

    IR_EMITF(state, ")");
    if (TYPE_IS_NEVER(decl->out))
        IR_EMITF(state, " noreturn");
    if (opts.target->fn_attrs)
        IR_EMITF(state, " #0");
    IR_EMITF(state, " {\n");

    irgen_emit_block(state, 0);
    reg = 1;

    for (i = 0; i < decl->args_count; i++) {
        ptr = &decl->args[i];
        if (ptr->name == symbol_underscore) {
            if (!type_is_zst(ptr->type))
                reg++;
            continue;
        }

        slot = irgen_emit_simple0(state, "alloca", ptr->type);
        if (!type_is_zst(ptr->type))
            irgen_emit_store(state, ptr->type, slot, IRVAL_REG(reg++));

        irgen_alloc_slot(state, ptr->slot, slot);
    }

    irgen_hoist_expr(state, decl->body);
    irgen_expr(state, decl->body);

    if (!state->terminated) {
        if (type_is_zst(decl->out) && !TYPE_IS_NEVER(decl->out)) {
            IR_EMITF(state, "\tret void\n");
        } else {
            IR_EMITF(state, "\tunreachable\n");
        }
    }

    IR_EMITF(state, "}\n");
}

static void
irgen_decl_struct(struct irgen *state, struct decl_struct *decl)
{
    struct symbol *link_sym;
    size_t i;

    if (!BIND_IS_EMIT(decl->decl.bind))
        return;

    INVARIANT(decl->fields, "Struct '%pS' has unlowered fields",
              decl->decl.name);
    link_sym = irgen_link_sym(state, &decl->decl);
    IR_EMITF(state, "\n%%\"%s\" = type { ", link_sym->str);

    for (i = 0; i < decl->fields_count; i++) {
        if (i != 0)
            IR_EMITF(state, ", ");

        irgen_type(state, decl->fields[i].type);
    }

    IR_EMITF(state, " }\n");
}

static void
irgen_const_value(struct irgen *state, struct type *type, struct value val)
{
    struct struct_field *field;
    struct type *field_type;
    struct irval str;
    unsigned index;
    size_t i;

    /*
     * Handle aggregate types
     */
    if (TYPE_IS_ARRAY(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) &&
                  val.agg.count == type->array.count);

        if (type->array.count == 0) {
            IR_EMITF(state, "zeroinitializer");
            return;
        }

        IR_EMITF(state, "[ ");
        for (i = 0; i < type->array.count; i++) {
            if (i != 0)
                IR_EMITF(state, ", ");

            irgen_type(state, type->array.item);
            IR_EMITC(state, ' ');
            irgen_const_value(state, type->array.item, val.agg.items[i]);
        }
        IR_EMITF(state, " ]");
        return;
    }

    if (TYPE_IS_STRUCT(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) &&
                  val.agg.count == type->strukt.fields_count);

        if (type->strukt.fields_count == 0) {
            IR_EMITF(state, "zeroinitializer");
            return;
        }

        IR_EMITF(state, "{ ");
        for (i = 0; i < type->strukt.fields_count; i++) {
            if (i != 0)
                IR_EMITF(state, ", ");

            field = &type->strukt.fields[i];
            field_type = field->type;
            index = field->index;
            INVARIANT(index < val.agg.count,
                      "Struct field index is out of bounds");

            irgen_type(state, field_type);
            IR_EMITC(state, ' ');
            irgen_const_value(state, field_type, val.agg.items[index]);
        }
        IR_EMITF(state, " }");
        return;
    }

    if (TYPE_IS_RANGE(type)) {
        INVARIANT(VALUE_IS_AGGREGATE(val) && val.agg.count == 2);

        IR_EMITF(state, "{ ");
        irgen_type(state, type_get_int(NULL, 0));
        IR_EMITC(state, ' ');
        irgen_const_value(state, type_get_int(NULL, 0), val.agg.items[0]);
        IR_EMITF(state, ", ");
        irgen_type(state, type_get_int(NULL, 0));
        IR_EMITC(state, ' ');
        irgen_const_value(state, type_get_int(NULL, 0), val.agg.items[1]);
        IR_EMITF(state, " }");
        return;
    }

    if (TYPE_IS_SLICE(type)) {
        if (VALUE_IS_AGGREGATE(val) && val.agg.count == 0) {
            IR_EMITF(state, "zeroinitializer");
            return;
        }
        IMPOSSIBLE("Non-empty slice cannot be emitted as a global constant");
    }

    if (TYPE_IS_VOID(type) || TYPE_IS_NEVER(type) || TYPE_IS_EXPR(type) ||
        TYPE_IS_OPAQUE(type)) {
        IR_EMITF(state, "zeroinitializer");
        return;
    }

    /*
     * Handle basic types
     */
    switch (val.tag) {
        case VALUE_INTEGER:
            if (TYPE_IS_PTR(type)) {
                if (value_is_zero(val)) {
                    IR_EMITF(state, "zeroinitializer");
                } else {
                    IR_EMITF(state, "inttoptr (i%zu %" PRId64 " to ptr)",
                             type_ptr_bits(), value_to_i64(val));
                }
                return;
            }
            if (value_is_zero(val)) {
                IR_EMITF(state, "zeroinitializer");
                return;
            }
            IR_EMITF(state, "%" PRId64, value_to_i64(val));
            return;

        case VALUE_BOOL:
            if (value_is_zero(val)) {
                IR_EMITF(state, "zeroinitializer");
            } else {
                IR_EMITF(state, "1");
            }
            return;

        case VALUE_VOID:
            IR_EMITF(state, "zeroinitializer");
            return;

        case VALUE_STRING:
            str = irgen_alloc_string(state, val.string);
            irgen_val(state, str);
            return;

        default:
            IMPOSSIBLE("Unexpected constant value tag: %d", val.tag);
    }
}

static void
irgen_decl_var(struct irgen *state, struct decl_var *decl)
{
    struct symbol *link_sym;
    const char *class;

    if (!BIND_IS_EMIT(decl->decl.bind))
        return;

    link_sym = irgen_link_sym(state, &decl->decl);
    class = decl->mutable ? "global" : "constant";

    if (BIND_IS_EXTERN(decl->decl.bind)) {
        IR_EMITF(state, "\n@\"%s\" = external %s ", link_sym->str, class);
        irgen_type(state, decl->type);
        IR_EMITC(state, '\n');
        return;
    }

    IR_EMITF(state, "\n@\"%s\" = %s ", link_sym->str, class);
    irgen_type(state, decl->type);

    INVARIANT(decl->value && decl->value->ctval.tag != VALUE_INVALID,
              "Global initializer was not evaluated");
    IR_EMITC(state, ' ');
    irgen_const_value(state, decl->type, decl->value->ctval);
    IR_EMITC(state, '\n');
}

static void
irgen_decl_types(struct irgen *state, struct decl *decl)
{
    struct decl_module *mod;
    struct expr_block *block;
    size_t i;

    switch (decl->tag) {
        case DECL_STRUCT:
            irgen_decl_struct(state, DECL_AS_STRUCT(decl));
            break;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (mod->block) {
                INVARIANT(EXPR_IS_BLOCK(mod->block));

                block = EXPR_AS_BLOCK(mod->block);
                for (i = 0; i < block->items_count; i++) {
                    irgen_decl_types(state, block->items[i]);
                }
            }
            break;

        default:
            /* No IR to generate */
            break;
    }
}

static void
irgen_decl_bodies(struct irgen *state, struct decl *decl)
{
    struct decl_module *mod;
    struct expr_block *block;
    size_t i;

    switch (decl->tag) {
        case DECL_PROC:
            irgen_decl_proc(state, DECL_AS_PROC(decl));
            break;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (mod->block) {
                INVARIANT(EXPR_IS_BLOCK(mod->block));

                block = EXPR_AS_BLOCK(mod->block);
                for (i = 0; i < block->items_count; i++) {
                    irgen_decl_bodies(state, block->items[i]);
                }
            }
            break;

        case DECL_VAR:
            irgen_decl_var(state, DECL_AS_VAR(decl));
            break;

        default:
            /* No IR to generate */
            break;
    }
}

bool
irgen_modcache(struct irgen *state, struct modcache *cache)
{
    size_t i, j, len;
    uint8_t c;

    INVARIANT(!opts.dbg_info, "Debug info is not supported yet");
    INVARIANT(opts.target, "No target configured");
    IR_EMITF(state, "target triple = \"%s\"\n", opts.target->triple);

    /*
     * Emit all types to avoid declaration ordering issues
     */
    for (i = 0; i < cache->mods_count; i++) {
        irgen_decl_types(state, cache->mods[i].decl);
    }

    /*
     * Emit all procedure bodies
     */
    for (i = 0; i < cache->mods_count; i++) {
        irgen_decl_bodies(state, cache->mods[i].decl);
    }

    IR_EMITF(state, "\ndeclare void @llvm.trap()\n");

    /*
     * Emit collected string literals
     */
    for (i = 0; i < state->strings_count; i++) {
        len = state->strings[i].len;
        IR_EMITF(state, "\n@.str.%zu ="
                 " private unnamed_addr constant [%zu x i8] c\"",
                 i, len + 1);

        for (j = 0; j < len; j++) {
            c = state->strings[i].data[j];

            if (c >= 32 && c <= 126 && c != '"' && c != '\\') {
                IR_EMITC(state, c);
            } else {
                IR_EMITF(state, "\\%02X", c);
            }
        }
        IR_EMITF(state, "\\00\", align 1\n");
    }

    if (opts.target->fn_attrs) {
        IR_EMITF(state, "\nattributes #0 = { %s }\n",
                 opts.target->fn_attrs);
    }

    return true;
}

#include <stdarg.h>
#include <string.h>
#include <stdlib.h>
#include <inttypes.h>

#include "irgen.h"
#include "options.h"
#include "report.h"
#include "scratch.h"
#include "sig.h"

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
        size = state->slots_size ? state->slots_size * 2 : 64;
        while (slot >= size)
            size *= 2;

        state->slots = realloc(state->slots, size * sizeof(struct irval));
        assert(state->slots && "out of memory");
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
        assert(state->strings && "out of memory");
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
            unreachable();
    }
}

static struct symbol *
irgen_link_sym(struct irgen *state, struct decl *decl)
{
    assert(decl->bind && "unresolved decl?");
    assert(BIND_IS_LINKED(decl->bind) && "unlinked struct?");
    return decl->bind->link_sym;
}

static struct symbol *
irgen_vtable_sym(struct scope *mod_scope)
{
    assert(mod_scope && mod_scope->prefix);
    return symbol_mangle(symbol_make(".vtable"), mod_scope->prefix);
}

/*
 * Types
 */
static void
irgen_type(struct irgen *state, struct type *type)
{
    struct symbol *link_sym;
    size_t i;

    assert(type && "expected valid type");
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
                IR_EMITF(state, "%s{ ", type->strukt.packed ? "<" : "");
                for (i = 0; i < type->strukt.fields_count; i++) {
                    if (i != 0)
                        IR_EMITF(state, ", ");

                    irgen_type(state, type->strukt.fields[i].type);
                }
                IR_EMITF(state, " }%s", type->strukt.packed ? ">" : "");
            }
            break;

        case TYPE_RANGE:
            IR_EMITF(state, "{ i%zu, i%zu }",
                     type_int_bits(), type_int_bits());
            break;

        default:
            unreachable();
    }
}

static void
irgen_type_ret(struct irgen *state, struct type *type)
{
    assert(type && "expected valid type");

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
irgen_emit_alloca(struct irgen *state, struct type *type, size_t align)
{
    struct irval out;

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = alloca ", out.reg);
    irgen_type(state, type);
    if (align)
        IR_EMITF(state, ", align %zu", align);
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
irgen_emit_load(struct irgen *state, struct type *type, struct irval slot,
                bool is_volatile, bool unaligned)
{
    struct irval out;

    if (type_is_zst(type))
        return IRVAL_POISON();

    out = IRVAL_REG(irgen_fresh_reg(state));
    IR_EMITF(state, "\t%%%u = load %s", out.reg,
             is_volatile ? "volatile " : "");
    irgen_type(state, type);

    IR_EMITF(state, ", ptr ");
    irgen_val(state, slot);
    if (unaligned)
        IR_EMITF(state, ", align 1");
    IR_EMITC(state, '\n');
    return out;
}

static void
irgen_emit_store(struct irgen *state, struct type *type, struct irval slot,
                 struct irval val, bool is_volatile, bool unaligned)
{
    if (type_is_zst(type))
        return;

    IR_EMITF(state, "\tstore %s", is_volatile ? "volatile " : "");
    irgen_type(state, type);
    IR_EMITC(state, ' ');
    irgen_val(state, val);
    IR_EMITF(state, ", ptr ");
    irgen_val(state, slot);
    if (unaligned)
        IR_EMITF(state, ", align 1");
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
                assert(BIND_IS_LINKED(ident->bind) && ident->bind->link_sym);
                return IRVAL_GLOBAL(ident->bind->link_sym->str);
            }

            assert(ident->slot < state->slots_size && "local slot out of bounds!");
            assert(state->slots[ident->slot].tag != IRVAL_INVALID && "invalid local slot!");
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
                assert(BIND_IS_LINKED(access->bind) && access->bind->link_sym);
                return IRVAL_GLOBAL(access->bind->link_sym->str);
            }

            type = access->op->type;
            if (TYPE_IS_PTR(type)) {
                ptr = irgen_expr(state, access->op);
                if (state->terminated)
                    return IRVAL_POISON();

                /*
                 * Auto-dereference struct pointers
                 */
                while (TYPE_IS_PTR(type->pointer)) {
                    ptr = irgen_emit_load(state, type->pointer, ptr,
                                          (type->quals & TYPE_QUAL_VOLATILE) != 0,
                                          false);
                    type = type->pointer;
                }
                type = type->pointer;
            } else {
                ptr = irgen_expr_addr(state, access->op);
                if (state->terminated)
                    return IRVAL_POISON();
            }

            if (TYPE_IS_SIG(type)) {
                ptr = irgen_emit_gep(state, access->op->type, ptr, 1,
                                     IRVAL_INT(access->index), NULL);
                return irgen_emit_load(state, access->op->type, ptr,
                                       false, false);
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
                irgen_emit_store(state, array->args[i]->type, idx, val, false, false);
            }
            return ptr;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            ptr = IRVAL_REG(strukt->slot);

            /*
             * Zero initialize the struct, then populate the fields
             */
            irgen_emit_store(state, strukt->expr.type, ptr, IRVAL_ZERO(), false, false);

            for (i = 0; i < strukt->fields_count; i++) {
                for (j = 0; j < strukt->expr.type->strukt.fields_count; j++) {
                    if (strukt->expr.type->strukt.fields[j].name
                            == strukt->fields[i].field->sym) {
                        field_index = strukt->expr.type->strukt.fields[j].index;
                        break;
                    }
                }

                assert(j != strukt->expr.type->strukt.fields_count && "not found!");

                val = irgen_expr(state, strukt->fields[i].value);
                if (state->terminated)
                    return IRVAL_POISON();
                if (type_is_zst(strukt->fields[i].value->type))
                    continue;

                idx = irgen_emit_gep(state, strukt->expr.type, ptr, 2,
                                     IRVAL_INT(0), NULL,
                                     IRVAL_INT(field_index), NULL);
                irgen_emit_store(state, strukt->fields[i].value->type, idx, val,
                                 false, false);
            }
            return ptr;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->macro.tag == MACRO_EXPR)
                return irgen_expr_addr(state, macro->macro.expr);
            break;

        default:
            break;
    }

    unreachable();
}

static struct irval
irgen_expr_literal(struct irgen *state, struct expr *expr)
{
    switch (expr->ctval.tag) {
        case VALUE_VOID:
            return IRVAL_POISON();

        case VALUE_INTEGER:
            if (TYPE_IS_PTR(expr->type)) {
                if (value_is_zero(expr->ctval))
                    return IRVAL_ZERO();
                return irgen_emit_conv(state, "inttoptr",
                                       IRVAL_INT(value_to_i64(expr->ctval)),
                                       type_get_uint(NULL, type_ptr_bits()),
                                       expr->type);
            }
            /* fall through */

        case VALUE_BOOL:
            return IRVAL_INT(value_to_i64(expr->ctval));

        case VALUE_STRING:
            return irgen_alloc_string(state, expr->ctval.string);

        default:
            unreachable();
    }
}

static struct irval
irgen_expr_binop(struct irgen *state, struct expr_binop *expr)
{
    struct irval lhs, rhs, tmp;
    unsigned block_lhs, block_rhs, rhs_label, merge_label;
    const char *instr;
    bool unsigned_op, rhs_term, is_volatile, unaligned;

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
            unreachable();
    }

    /*
     * Assignments require lvalue handling
     */
    if (expr->binop >= BINOP_SET && expr->binop <= BINOP_MOD_SET) {
        if (EXPR_IS_IDENT(expr->op_lhs) &&
            EXPR_AS_IDENT(expr->op_lhs)->sym == symbol_underscore) {
            irgen_expr(state, expr->op_rhs);
            return IRVAL_POISON();
        }

        lhs = irgen_expr_addr(state, expr->op_lhs);
        if (state->terminated)
            return IRVAL_POISON();

        rhs = irgen_expr(state, expr->op_rhs);
        if (state->terminated)
            return IRVAL_POISON();

        is_volatile = (expr_lvalue_quals(expr->op_lhs) & TYPE_QUAL_VOLATILE) != 0;
        unaligned = expr_is_packed_field(expr->op_lhs);
        if (expr->binop != BINOP_SET) {
            tmp = irgen_emit_load(state, expr->op_rhs->type, lhs,
                                  is_volatile, unaligned);

            rhs = irgen_emit_simple2(state, instr, expr->op_rhs->type,
                                     tmp, rhs);
        }

        irgen_emit_store(state, expr->op_rhs->type, lhs, rhs,
                         is_volatile, unaligned);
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
        if (TYPE_IS_MODULE(expr->op->type)) {
            return IRVAL_GLOBAL(irgen_vtable_sym(
                                expr->op->type->module.scope)->str);
        }
        return irgen_expr_addr(state, expr->op);
    }

    op = irgen_expr(state, expr->op);
    if (state->terminated)
        return IRVAL_POISON();

    switch (expr->unop) {
        case UNOP_DEREF:
            return irgen_emit_load(state, expr->expr.type, op, false, false);

        case UNOP_NOT:
            return irgen_emit_simple2(state, "xor", expr->expr.type,
                                      op, IRVAL_INT(-1));

        case UNOP_NEG:
            return irgen_emit_simple2(state, "sub", expr->expr.type,
                                      IRVAL_INT(0), op);

        default:
            unreachable();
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

    if (expr->bind && BIND_IS_CONST(expr->bind))
        return irgen_expr_literal(state, &expr->expr);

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
            assert(TYPE_IS_PTR(expr->op->type) && "impossible");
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

    assert(TYPE_IS_ARRAY(expr->op->type) && "impossible");

    /*
     * Materialize the hoisted array into its temporary slot
     */
    ptr = IRVAL_REG(expr->slot);
    irgen_emit_store(state, expr->op->type, ptr, val, false, false);
    ptr = irgen_emit_gep(state, expr->op->type, ptr, 2,
                         IRVAL_INT(0), NULL,
                         idx, expr->index->type);

    return irgen_emit_load(state, expr->expr.type, ptr, false, false);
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
    irgen_emit_store(state, idx_type, idx, IRVAL_INT(0), false, false);

    loop_label = irgen_fresh_label(state);
    body_label = irgen_fresh_label(state);
    done_label = irgen_fresh_label(state);

    irgen_emit_br(state, loop_label);
    irgen_emit_block(state, loop_label);

    idx_val = irgen_emit_load(state, idx_type, idx, false, false);
    cond = irgen_emit_simple2(state, "icmp ult", idx_type,
                              idx_val, IRVAL_INT(count));
    irgen_emit_condbr(state, cond, body_label, done_label);

    irgen_emit_block(state, body_label);
    elem_ptr = irgen_emit_gep(state, type, ptr, 2,
                              IRVAL_INT(0), NULL, idx_val, idx_type);
    irgen_emit_store(state, inner, elem_ptr, val, false, false);
    next = irgen_emit_simple2(state, "add", idx_type,
                              idx_val, IRVAL_INT(1));
    irgen_emit_store(state, idx_type, idx, next, false, false);
    irgen_emit_br(state, loop_label);

    irgen_emit_block(state, done_label);
    return irgen_emit_load(state, type, ptr, false, false);
}

static struct irval
irgen_expr_macro(struct irgen *state, struct expr_macro *expr)
{
    struct type *type;
    struct expr *arg;
    struct irval val, ptr;
    const char *instr;
    size_t count;

    switch (expr->macro.tag) {
        case MACRO_EXPR:
            return irgen_expr(state, expr->macro.expr);

        case MACRO_SIZEOF:
        case MACRO_ALIGNOF:
        case MACRO_COUNTOF:
        case MACRO_OFFSETOF:
            assert(VALUE_IS_INTEGER(expr->macro.value));
            return IRVAL_INT(value_to_i64(expr->macro.value));

        case MACRO_CAST:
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
            unreachable();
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
            if (var->sym == symbol_underscore) {
                if (var->value)
                    irgen_expr(state, var->value);
                break;
            }

            slot = state->slots[var->slot];
            assert(slot.tag != IRVAL_INVALID && "invalid local slot!");
            if (var->value) {
                val = irgen_expr(state, var->value);
                if (!state->terminated)
                    irgen_emit_store(state, var->value->type, slot, val, false, false);
            }
            break;

        case DECL_CONST:
            break;

        case DECL_EXPR:
            irgen_expr(state, DECL_AS_EXPR(decl)->expr);
            break;

        default:
            unreachable();
    }
}

static struct irval
irgen_expr_block(struct irgen *state, struct expr_block *expr)
{
    size_t i;

    for (i = 0; i < expr->items_count; i++) {
        if (state->terminated)
            break;

        irgen_block_item(state, expr->items[i]);
    }

    return IRVAL_POISON();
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
    struct irval cond;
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
    irgen_expr(state, expr->b_true);
    t_term = state->terminated;
    irgen_emit_br(state, merge_label);

    if (expr->b_false) {
        irgen_emit_block(state, f_label);
        irgen_expr(state, expr->b_false);
        f_term = state->terminated;
        irgen_emit_br(state, merge_label);

        if (t_term && f_term) {
            state->terminated = true;
            return IRVAL_POISON();
        }
    }

    irgen_emit_block(state, merge_label);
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
            : irgen_emit_load(state, expr->type, ptr,
                              (expr_lvalue_quals(expr) & TYPE_QUAL_VOLATILE) != 0,
                              expr_is_packed_field(expr));
    } else {
        switch (expr->tag) {
            case EXPR_LITERAL:
            case EXPR_IDENT:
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
                unreachable();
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
            if (var->sym != symbol_underscore) {
                slot = irgen_emit_alloca(state, var->type, var->align);
                irgen_alloc_slot(state, var->slot, slot);
            }
            irgen_hoist_expr(state, var->value);
            break;

        case DECL_CONST:
            break;

        case DECL_EXPR:
            irgen_hoist_expr(state, DECL_AS_EXPR(decl)->expr);
            break;

        default:
            unreachable();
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
    size_t i;

    if (!expr)
        return;

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_IDENT:
            break;

        case EXPR_BINOP:
            irgen_hoist_expr(state, EXPR_AS_BINOP(expr)->op_lhs);
            irgen_hoist_expr(state, EXPR_AS_BINOP(expr)->op_rhs);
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
                index->slot = irgen_emit_alloca(state, index->op->type, 0).reg;
            }
            irgen_hoist_expr(state, index->op);
            irgen_hoist_expr(state, index->index);
            break;

        case EXPR_ACCESS:
            irgen_hoist_expr(state, EXPR_AS_ACCESS(expr)->op);
            break;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            array->slot = irgen_emit_alloca(state, expr->type, 0).reg;
            for (i = 0; i < array->args_count; i++) {
                irgen_hoist_expr(state, array->args[i]);
            }
            break;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            strukt->slot = irgen_emit_alloca(state, expr->type, 0).reg;
            for (i = 0; i < strukt->fields_count; i++) {
                irgen_hoist_expr(state, strukt->fields[i].value);
            }
            break;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);

            if (macro->macro.tag == MACRO_EXPR) {
                irgen_hoist_expr(state, macro->macro.expr);
            } else if (macro->macro.tag == MACRO_CAST) {
                irgen_hoist_expr(state, macro->args[1]);
            } else if (macro->macro.tag == MACRO_SLICE) {
                irgen_hoist_expr(state, macro->args[0]);
            } else if (macro->macro.tag == MACRO_FILL) {
                if (!type_is_zst(expr->type) && expr->type->array.count > 0) {
                    macro->slot = irgen_emit_alloca(state, expr->type, 0).reg;
                    macro->idx_slot = irgen_emit_alloca(state,
                                                        type_get_uint(NULL, type_ptr_bits()),
                                                        0).reg;
                }
                irgen_hoist_expr(state, macro->args[0]);
            }
            break;

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            for (i = 0; i < block->items_count; i++)
                irgen_hoist_decl(state, block->items[i]);
            break;

        case EXPR_IF:
            irgen_hoist_expr(state, EXPR_AS_IF(expr)->cond);
            irgen_hoist_expr(state, EXPR_AS_IF(expr)->b_true);
            irgen_hoist_expr(state, EXPR_AS_IF(expr)->b_false);
            break;

        case EXPR_WHILE:
            irgen_hoist_expr(state, EXPR_AS_WHILE(expr)->cond);
            irgen_hoist_expr(state, EXPR_AS_WHILE(expr)->body);
            break;

        case EXPR_RETURN:
            irgen_hoist_expr(state, EXPR_AS_RETURN(expr)->value);
            break;

        case EXPR_CONTINUE:
        case EXPR_BREAK:
            break;

        default:
            unreachable();
    }
}

/*
 * Declarations
 */
static void
irgen_decl_proc(struct irgen *state, struct decl_proc *decl)
{
    struct proc_arg *ptr;
    struct symbol *link_sym;
    struct irval slot;
    unsigned reg, i, k;

    if (!BIND_IS_EMIT(decl->decl.bind))
        return;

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

    IR_EMITF(state, "\ndefine %s",
             (BIND_IS_EXPORT(decl->decl.bind) || decl->section)
             ? "" : "internal ");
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
    if (decl->noinline)
        IR_EMITF(state, " noinline");
    if (opts.target->fn_attrs)
        IR_EMITF(state, " #0");
    if (decl->section)
        IR_EMITF(state, " section \"%s\"", decl->section->str);
    IR_EMITF(state, " {\n");

    irgen_emit_block(state, 0);
    reg = 1;

    for (i = 0; i < decl->args_count; i++) {
        ptr = &decl->args[i];
        if (ptr->sym == symbol_underscore) {
            if (!type_is_zst(ptr->type))
                reg++;
            continue;
        }

        slot = irgen_emit_alloca(state, ptr->type, 0);
        if (!type_is_zst(ptr->type))
            irgen_emit_store(state, ptr->type, slot, IRVAL_REG(reg++), false, false);

        irgen_alloc_slot(state, ptr->slot, slot);
    }

    irgen_hoist_expr(state, decl->body);
    irgen_expr(state, decl->body);

    if (!state->terminated) {
        if (decl->out && type_is_zst(decl->out) && !TYPE_IS_NEVER(decl->out)) {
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

    link_sym = irgen_link_sym(state, &decl->decl);
    IR_EMITF(state, "\n%%\"%s\" = type %s{ ", link_sym->str,
             decl->type->strukt.packed ? "<" : "");

    for (i = 0; i < decl->fields_count; i++) {
        if (i != 0)
            IR_EMITF(state, ", ");

        irgen_type(state, decl->fields[i].type);
    }

    IR_EMITF(state, " }%s\n", decl->type->strukt.packed ? ">" : "");
}

static void
irgen_emit_ctval(struct irgen *state, struct type *type, struct value ctval)
{
    struct irval val;
    size_t i;
    int64_t integer;

    if (ctval.tag == VALUE_VOID ||
        ((ctval.tag == VALUE_INTEGER || ctval.tag == VALUE_BOOL) &&
         value_is_zero(ctval))) {
        IR_EMITF(state, "zeroinitializer");
        return;
    }

    switch (ctval.tag) {
        case VALUE_INTEGER:
            integer = value_to_i64(ctval);
            if (TYPE_IS_PTR(type)) {
                IR_EMITF(state, "inttoptr (i%zu %" PRId64 " to ptr)",
                         type_ptr_bits(), integer);
                return;
            }
            /* fall through */

        case VALUE_BOOL:
            IR_EMITF(state, "%" PRId64, value_to_i64(ctval));
            return;

        case VALUE_STRING:
            val = irgen_alloc_string(state, ctval.string);
            irgen_val(state, val);
            return;

        case VALUE_AGGREGATE:
            if (TYPE_IS_ARRAY(type)) {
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
                    irgen_emit_ctval(state, type->array.item,
                                     ctval.agg.items[i]);
                }
                IR_EMITF(state, " ]");
                return;
            }
            if (TYPE_IS_STRUCT(type)) {
                if (type->strukt.fields_count == 0) {
                    IR_EMITF(state, "zeroinitializer");
                    return;
                }
                IR_EMITF(state, "%s{ ", type->strukt.packed ? "<" : "");
                for (i = 0; i < type->strukt.fields_count; i++) {
                    if (i != 0)
                        IR_EMITF(state, ", ");
                    irgen_type(state, type->strukt.fields[i].type);
                    IR_EMITC(state, ' ');
                    irgen_emit_ctval(state, type->strukt.fields[i].type,
                                     ctval.agg.items[i]);
                }
                IR_EMITF(state, " }%s", type->strukt.packed ? ">" : "");
                return;
            }
            unreachable();

        default:
            unreachable();
    }
}

static void
irgen_const_value(struct irgen *state, struct type *type, struct expr *expr)
{
    struct expr_macro *macro;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr *leaf, *field_val;
    struct type *leaf_type, *field_type;
    struct irval val;
    size_t i, j;

    while (expr && EXPR_IS_MACRO(expr) &&
           EXPR_AS_MACRO(expr)->macro.tag == MACRO_EXPR) {
        expr = EXPR_AS_MACRO(expr)->macro.expr;
    }

    /*
     * Unwrap nested @fill to zero, undef, void respectively
     */
    leaf = expr;
    leaf_type = type;

    while (leaf && EXPR_IS_MACRO(leaf) &&
           EXPR_AS_MACRO(leaf)->macro.tag == MACRO_FILL) {
        if (leaf_type->array.count == 0) {
            IR_EMITF(state, "zeroinitializer");
            return;
        }
        leaf_type = leaf_type->array.item;
        leaf = EXPR_AS_MACRO(leaf)->args[0];
    }

    if (!leaf || (EXPR_IS_MACRO(leaf) &&
                  EXPR_AS_MACRO(leaf)->macro.tag == MACRO_ZERO)) {
        IR_EMITF(state, "zeroinitializer");
        return;
    }

    if (EXPR_IS_MACRO(leaf) &&
        EXPR_AS_MACRO(leaf)->macro.tag == MACRO_UNDEF) {
        IR_EMITF(state, "undef");
        return;
    }

    if (leaf->ctval.tag == VALUE_VOID ||
        ((leaf->ctval.tag == VALUE_INTEGER ||
          leaf->ctval.tag == VALUE_BOOL) &&
         value_is_zero(leaf->ctval))) {
        IR_EMITF(state, "zeroinitializer");
        return;
    }

    if (EXPR_IS_MACRO(expr) && EXPR_AS_MACRO(expr)->macro.tag == MACRO_FILL) {
        macro = EXPR_AS_MACRO(expr);
        IR_EMITF(state, "[ ");
        for (i = 0; i < type->array.count; i++) {
            if (i != 0)
                IR_EMITF(state, ", ");
            irgen_type(state, type->array.item);
            IR_EMITC(state, ' ');
            irgen_const_value(state, type->array.item, macro->args[0]);
        }
        IR_EMITF(state, " ]");
        return;
    }

    if (EXPR_IS_ARRAY(expr)) {
        array = EXPR_AS_ARRAY(expr);
        IR_EMITF(state, "[ ");
        for (i = 0; i < array->args_count; i++) {
            if (i != 0)
                IR_EMITF(state, ", ");
            irgen_type(state, type->array.item);
            IR_EMITC(state, ' ');
            irgen_const_value(state, type->array.item, array->args[i]);
        }
        IR_EMITF(state, " ]");
        return;
    }

    if (EXPR_IS_STRUCT(expr)) {
        if (type->strukt.fields_count == 0) {
            IR_EMITF(state, "zeroinitializer");
            return;
        }
        strukt = EXPR_AS_STRUCT(expr);
        IR_EMITF(state, "{ ");
        for (i = 0; i < type->strukt.fields_count; i++) {
            if (i != 0)
                IR_EMITF(state, ", ");
            field_type = type->strukt.fields[i].type;
            irgen_type(state, field_type);
            IR_EMITC(state, ' ');

            field_val = NULL;
            for (j = 0; j < strukt->fields_count; j++) {
                if (strukt->fields[j].field->sym == type->strukt.fields[i].name) {
                    field_val = strukt->fields[j].value;
                    break;
                }
            }

            if (field_val) {
                irgen_const_value(state, field_type, field_val);
            } else {
                IR_EMITF(state, "zeroinitializer");
            }
        }
        IR_EMITF(state, " }");
        return;
    }

    if (EXPR_IS_UNOP(expr) && EXPR_AS_UNOP(expr)->unop == UNOP_ADDROF &&
        TYPE_IS_MODULE(EXPR_AS_UNOP(expr)->op->type)) {
        val = IRVAL_GLOBAL(irgen_vtable_sym(
                           EXPR_AS_UNOP(expr)->op->type->module.scope)->str);
        irgen_val(state, val);
        return;
    }

    irgen_emit_ctval(state, type, expr->ctval);
}

static void
irgen_decl_var(struct irgen *state, struct decl_var *decl)
{
    struct symbol *link_sym;
    const char *kind;

    if (!BIND_IS_EMIT(decl->decl.bind))
        return;

    kind = decl->is_let ? "constant" : "global";
    link_sym = irgen_link_sym(state, &decl->decl);
    if (BIND_IS_EXTERN(decl->decl.bind)) {
        IR_EMITF(state, "\n@\"%s\" = external %s ", link_sym->str, kind);
        irgen_type(state, decl->type);
        if (decl->align)
            IR_EMITF(state, ", align %zu", decl->align);
        IR_EMITC(state, '\n');
        return;
    }

    IR_EMITF(state, "\n@\"%s\" = %s%s ", link_sym->str,
             (BIND_IS_EXPORT(decl->decl.bind) || decl->section)
             ? "" : "internal ",
             kind);
    irgen_type(state, decl->type);

    IR_EMITC(state, ' ');
    irgen_const_value(state, decl->type, decl->value);
    if (decl->section)
        IR_EMITF(state, ", section \"%s\"", decl->section->str);
    if (decl->align)
        IR_EMITF(state, ", align %zu", decl->align);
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
                assert(EXPR_IS_BLOCK(mod->block));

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
irgen_decl_vtable(struct irgen *state, struct decl_module *mod)
{
    struct scope *mod_scope, *sig_scope;
    struct binding *sig_bind, *bind;
    struct symbol *vtable_sym;
    size_t count = 0, i = 0;

    mod_scope = mod->type->module.scope;
    assert(mod->sig && TYPE_IS_SIG(mod->sig));
    sig_scope = mod->sig->sig.scope;
    vtable_sym = irgen_vtable_sym(mod_scope);

    for (sig_bind = sig_scope->head; sig_bind != NULL; sig_bind = sig_bind->next) {
        if (sig_binding_is_slot(sig_bind))
            count++;
    }

    if (count == 0) {
        IR_EMITF(state, "\n@\"%s\" = private constant [1 x i8] zeroinitializer\n",
                 vtable_sym->str);
        return;
    }

    IR_EMITF(state, "\n@\"%s\" = private constant [%zu x ptr] [ ",
             vtable_sym->str, count);

    for (sig_bind = sig_scope->head; sig_bind != NULL; sig_bind = sig_bind->next) {
        if (!sig_binding_is_slot(sig_bind))
            continue;

        bind = scope_lookup_local(mod_scope, sig_bind->sym);
        assert(bind && BIND_IS_LINKED(bind) && bind->link_sym);

        if (i++ != 0)
            IR_EMITF(state, ", ");

        IR_EMITF(state, "ptr @\"%s\"", bind->link_sym->str);
    }

    IR_EMITF(state, " ]\n");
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
                assert(EXPR_IS_BLOCK(mod->block));

                block = EXPR_AS_BLOCK(mod->block);
                for (i = 0; i < block->items_count; i++) {
                    irgen_decl_bodies(state, block->items[i]);
                }

                if (SCOPE_IS_VTABLE(mod->type->module.scope)) {
                    irgen_decl_vtable(state, mod);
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

    assert(!opts.dbg_info && "not supported yet");
    assert(opts.target && "no target!");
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

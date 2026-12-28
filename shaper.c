#include <stdbool.h>
#include <stddef.h>
#include <string.h>

#include "shaper.h"
#include "arena.h"
#include "decl.h"
#include "expr.h"
#include "report.h"
#include "scratch.h"
#include "symbol.h"

static bool shaper_block(struct expr *expr);

static bool
shaper_lower_decl_struct(struct decl_struct *strukt)
{
    struct expr_block *block;
    struct scratch_frame scratch;
    struct decl *item;
    struct expr *expr;
    struct expr_binop *binop;
    struct struct_field *slot, *fields;
    size_t i, count;
    bool ok = true;

    if (strukt->fields)
        return true;

    if (!strukt->block || !EXPR_IS_BLOCK(strukt->block)) {
        report_error(&strukt->decl.span,
                     "Struct '%pS' has a malformed body",
                     strukt->decl.name);
        return false;
    }

    block = EXPR_AS_BLOCK(strukt->block);
    count = 0;
    scratch_begin(&scratch);

    for (i = 0; i < block->items_count; i++) {
        item = block->items[i];
        if (!DECL_IS_EXPR(item)) {
            report_error(&item->span,
                         "Expected field declaration 'name: type' in struct '%pS'",
                         strukt->decl.name);
            ok = false;
            continue;
        }

        expr = DECL_AS_EXPR(item)->expr;
        if (!EXPR_IS_BINOP(expr) ||
            EXPR_AS_BINOP(expr)->binop != BINOP_COLON) {
            report_error(&expr->span,
                         "Expected field declaration 'name: type' in struct '%pS'",
                         strukt->decl.name);
            ok = false;
            continue;
        }

        binop = EXPR_AS_BINOP(expr);
        if (!binop->op_lhs || !EXPR_IS_IDENT(binop->op_lhs)) {
            report_error(&expr->span,
                         "Expected field declaration 'name: type' in struct '%pS'",
                         strukt->decl.name);
            if (binop->op_rhs)
                shaper_type(binop->op_rhs);
            ok = false;
            continue;
        }

        slot = scratch_append(&scratch, sizeof(struct struct_field));
        slot->name = EXPR_AS_IDENT(binop->op_lhs)->sym;
        slot->name_expr = binop->op_lhs;
        slot->type = NULL;

        if (binop->op_rhs && shaper_type(binop->op_rhs)) {
            slot->type_expr = binop->op_rhs;
        } else {
            slot->type_expr = NULL;
            ok = false;
        }

        slot->index = count++;
    }

    fields = arena_alloc(&arena_ast,
                         (count + 1) * sizeof(struct struct_field));
    if (count > 0) {
        memcpy(fields, scratch_data(&scratch),
               count * sizeof(struct struct_field));
    }
    scratch_end(&scratch);

    strukt->fields = fields;
    strukt->fields_count = count;
    return ok;
}

static bool
shaper_lower_expr_struct(struct expr_struct *strukt)
{
    struct expr_block *block;
    struct scratch_frame scratch;
    struct decl *item;
    struct expr *expr;
    struct expr_binop *binop;
    struct struct_init *slot, *fields;
    size_t i, count;
    bool ok = true;

    if (strukt->fields)
        return true;

    if (!strukt->block || !EXPR_IS_BLOCK(strukt->block)) {
        report_error(&strukt->expr.span, "Malformed struct body");
        return false;
    }

    block = EXPR_AS_BLOCK(strukt->block);
    count = 0;
    scratch_begin(&scratch);

    for (i = 0; i < block->items_count; i++) {
        item = block->items[i];
        if (!DECL_IS_EXPR(item)) {
            report_error(&item->span,
                         "Declarations are not allowed inside struct body");
            ok = false;
            continue;
        }

        expr = DECL_AS_EXPR(item)->expr;

        if (EXPR_IS_IDENT(expr)) {
            slot = scratch_append(&scratch, sizeof(struct struct_init));
            slot->name = EXPR_AS_IDENT(expr)->sym;
            slot->name_expr = expr;
            slot->value = NULL;
            slot->tag = TOKEN_INVALID;
            count++;
            continue;
        }

        if (EXPR_IS_BINOP(expr)) {
            binop = EXPR_AS_BINOP(expr);
            INVARIANT(binop->op_lhs != NULL);

            if (binop->binop == BINOP_SET || binop->binop == BINOP_COLON) {
                if (!EXPR_IS_IDENT(binop->op_lhs)) {
                    report_error(&binop->op_lhs->span,
                                 "Expected an identifier as field name");
                    ok = false;
                    continue;
                }

                slot = scratch_append(&scratch, sizeof(struct struct_init));
                slot->name = EXPR_AS_IDENT(binop->op_lhs)->sym;
                slot->name_expr = binop->op_lhs;
                slot->value = binop->op_rhs;
                slot->tag = binop->binop == BINOP_COLON
                          ? TOKEN_COLON : TOKEN_EQ;
                count++;
                continue;
            }
        }

        report_error(&expr->span,
                     "Expected field initializer or declaration in struct body");
        ok = false;
    }

    fields = arena_alloc(&arena_ast,
                         (count + 1) * sizeof(struct struct_init));
    if (count > 0) {
        memcpy(fields, scratch_data(&scratch),
               count * sizeof(struct struct_init));
    }
    scratch_end(&scratch);

    strukt->fields = fields;
    strukt->fields_count = count;
    return ok;
}

static bool
shaper_type_arrow(struct expr *lhs, struct expr *rhs)
{
    struct expr_call *call;
    size_t i;
    bool ok = true;

    if (!lhs || !rhs)
        return false;

    if (EXPR_IS_CALL(lhs)) {
        call = EXPR_AS_CALL(lhs);
        if (EXPR_IS_IDENT(call->op) &&
            EXPR_AS_IDENT(call->op)->sym == symbol_proc) {
            for (i = 0; i < call->args_count; i++) {
                if (!shaper_type(call->args[i])) {
                    ok = false;
                }
            }
        } else if (!shaper_type(lhs)) {
            ok = false;
        }
    } else if (!shaper_type(lhs)) {
        ok = false;
    }

    if (!shaper_type(rhs)) {
        ok = false;
    }
    return ok;
}

bool
shaper_type(struct expr *expr)
{
    struct expr_binop *binop;
    struct expr_unop *unop;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_sig *e_sig;
    struct struct_init *fields;
    size_t i;
    bool ok = true;

    if (!expr)
        return false;

    switch (expr->tag) {
        case EXPR_IDENT:
            return true;

        case EXPR_MACRO:
            return true;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            if (unop->unop != UNOP_DEREF) {
                report_error(&expr->span,
                             "Invalid unary operator in type");
                return false;
            }
            return shaper_type(unop->op);

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop != BINOP_ARROW) {
                report_error(&expr->span,
                             "Invalid binary operator in type");
                return false;
            }
            return shaper_type_arrow(binop->op_lhs, binop->op_rhs);

        case EXPR_INDEX:
            report_error(&expr->span,
                         "Array types are '[type, count]', not 'type[count]'");
            return false;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (!access->field || !access->op) {
                report_error(&expr->span, "Malformed access expression");
                return false;
            }
            return shaper_type(access->op);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            if (array->args_count != 1 && array->args_count != 2) {
                report_error(&expr->span,
                             "Expected '[type]' or '[type, count]' for array/slice");
                return false;
            }

            if (!shaper_type(array->args[0])) {
                ok = false;
            }
            if (array->args_count == 2 && !shaper_expr(array->args[1])) {
                ok = false;
            }
            return ok;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            if (strukt->fields)
                return true;

            ok = shaper_lower_expr_struct(strukt);
            if (!strukt->fields)
                return false;

            if (strukt->op != NULL) {
                report_error(&expr->span,
                             "Named struct literal is not a type");
                return false;
            }

            fields = strukt->fields;
            for (i = 0; i < strukt->fields_count; i++) {
                if (!fields[i].value) {
                    report_error(&fields[i].name_expr->span,
                                 "Field '%pS' of anonymous struct type has no type",
                                 fields[i].name);
                    return false;
                }
            }

            for (i = 0; i < strukt->fields_count; i++) {
                if (!fields[i].value)
                    continue;

                if (fields[i].tag == TOKEN_COLON) {
                    if (!shaper_type(fields[i].value)) {
                        ok = false;
                        fields[i].value = NULL;
                    }
                } else if (!shaper_expr(fields[i].value)) {
                    ok = false;
                    fields[i].value = NULL;
                }
            }
            return ok;

        case EXPR_SIG:
            e_sig = EXPR_AS_SIG(expr);
            return e_sig->block ? shaper_block(e_sig->block) : true;

        default:
            report_error(&expr->span, "Invalid type expression");
            return false;
    }
}

bool
shaper_expr(struct expr *expr)
{
    struct expr_binop *binop;
    struct expr_unop *unop;
    struct expr_call *call;
    struct expr_index *index;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_sig *e_sig;
    struct expr_block *block;
    struct expr_if *e_if;
    struct expr_while *e_while;
    struct expr_return *e_ret;
    struct expr_yield *e_yield;
    size_t i;
    bool ok = true;

    if (!expr)
        return false;

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_IDENT:
        case EXPR_BREAK:
        case EXPR_CONTINUE:
        case EXPR_MACRO:
            return true;

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop == BINOP_COLON) {
                report_error(&expr->span,
                             "Operator ':' can only be used in parameter lists");
                return false;
            }
            if (binop->binop == BINOP_ARROW) {
                report_error(&expr->span,
                             "Operator '->' can only be used in procedure types");
                return false;
            }

            if (!shaper_expr(binop->op_lhs)) {
                ok = false;
            }
            if (!shaper_expr(binop->op_rhs)) {
                ok = false;
            }
            return ok;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            return shaper_expr(unop->op);

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            if (!shaper_expr(call->op)) {
                ok = false;
            }
            for (i = 0; i < call->args_count; i++) {
                if (!shaper_expr(call->args[i])) {
                    ok = false;
                }
            }
            return ok;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            if (!shaper_expr(index->op)) {
                ok = false;
            }
            if (!shaper_expr(index->index)) {
                ok = false;
            }
            return ok;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (!access->field || !access->op) {
                report_error(&expr->span, "Malformed access expression");
                return false;
            }
            return shaper_expr(access->op);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            for (i = 0; i < array->args_count; i++) {
                if (!shaper_expr(array->args[i])) {
                    ok = false;
                }
            }
            return ok;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            if (strukt->fields)
                return true;

            ok = shaper_lower_expr_struct(strukt);
            if (!strukt->fields)
                return false;

            if (strukt->op && !shaper_type(strukt->op)) {
                ok = false;
            }
            for (i = 0; i < strukt->fields_count; i++) {
                if (strukt->fields[i].value &&
                    !shaper_expr(strukt->fields[i].value)) {
                    ok = false;
                    strukt->fields[i].value = NULL;
                }
            }
            return ok;

        case EXPR_SIG:
            e_sig = EXPR_AS_SIG(expr);
            if (!e_sig->block)
                return true;
            return shaper_block(e_sig->block);

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            return shaper_block(&block->expr);

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            if (!shaper_expr(e_if->cond)) {
                ok = false;
            }
            if (e_if->b_true && !shaper_expr(e_if->b_true)) {
                ok = false;
            }
            if (e_if->b_false && !shaper_expr(e_if->b_false)) {
                ok = false;
            }
            return ok;

        case EXPR_WHILE:
            e_while = EXPR_AS_WHILE(expr);
            if (!shaper_expr(e_while->cond)) {
                ok = false;
            }
            if (e_while->body && !shaper_expr(e_while->body)) {
                ok = false;
            }
            return ok;

        case EXPR_RETURN:
            e_ret = EXPR_AS_RETURN(expr);
            if (!e_ret->value)
                return true;
            return shaper_expr(e_ret->value);

        case EXPR_YIELD:
            e_yield = EXPR_AS_YIELD(expr);
            if (!e_yield->value)
                return true;
            return shaper_expr(e_yield->value);

        default:
            report_error(&expr->span, "Malformed expression node");
            return false;
    }
}

static bool
shaper_block(struct expr *expr)
{
    struct expr_block *block;
    size_t i;
    bool ok = true;

    INVARIANT(expr != NULL);
    if (!EXPR_IS_BLOCK(expr)) {
        report_error(&expr->span, "Expected block expression");
        return false;
    }

    block = EXPR_AS_BLOCK(expr);
    for (i = 0; i < block->items_count; i++) {
        if (!shaper_decl(block->items[i])) {
            ok = false;
        }
    }

    return ok;
}

static bool
shaper_params(struct expr **args_expr, size_t args_count,
              const char *what, bool allow_untyped,
              struct param **args_out)
{
    struct param *args, *slot;
    struct expr *arg, *lhs;
    struct expr_binop *binop;
    size_t i;
    bool ok = true;

    *args_out = NULL;
    if (args_count == 0)
        return true;

    args = arena_alloc_zero(&arena_ast, args_count * sizeof(struct param));
    for (i = 0; i < args_count; i++) {
        arg = args_expr[i];
        slot = &args[i];
        INVARIANT(arg != NULL);

        if (EXPR_IS_BINOP(arg) && EXPR_AS_BINOP(arg)->binop == BINOP_COLON) {
            binop = EXPR_AS_BINOP(arg);
            lhs = binop->op_lhs;
            slot->name_expr = lhs;

            if (!EXPR_IS_IDENT(lhs)) {
                report_error(&lhs->span,
                             "Expected an identifier as %s parameter name",
                             what);
                slot->name = symbol_underscore;
                slot->type = type_get_invalid();
                ok = false;
                continue;
            }

            slot->name = EXPR_AS_IDENT(lhs)->sym;
            slot->attrs = lhs->attrs;
            slot->type_expr = binop->op_rhs;
            if (!slot->type_expr) {
                slot->type = type_get_invalid();
                ok = false;
            }
        } else if (EXPR_IS_IDENT(arg)) {
            slot->name = EXPR_AS_IDENT(arg)->sym;
            slot->attrs = arg->attrs;
            slot->name_expr = arg;
            if (!allow_untyped) {
                report_error(&arg->span,
                             "Parameter '%pS' requires a type annotation",
                             slot->name);
                slot->type = type_get_invalid();
                ok = false;
            }
        } else if (EXPR_IS_MACRO(arg)) {
            report_error(&arg->span,
                         "Expected an identifier as %s parameter name",
                         what);
            slot->name_expr = arg;
            slot->name = symbol_underscore;
            slot->type = type_get_invalid();
            ok = false;
            continue;
        } else {
            if (allow_untyped) {
                report_error(&arg->span,
                             "Expected %s parameter of the form 'name' or 'name: type'",
                             what);
            } else {
                report_error(&arg->span,
                             "Expected %s parameter of the form 'name: type'",
                             what);
            }
            slot->name = symbol_underscore;
            slot->type = type_get_invalid();
            ok = false;
            continue;
        }
    }

    for (i = 0; i < args_count; i++) {
        if (args[i].type_expr && !shaper_type(args[i].type_expr)) {
            ok = false;
        }
    }

    /*
     * Publish the parameter array even when shaping failed
     */
    *args_out = args;
    return ok;
}

static bool
shaper_import_path(struct expr *path)
{
    struct expr_access *access;

    if (!path)
        return false;

    if (EXPR_IS_IDENT(path) || EXPR_IS_MACRO(path))
        return true;

    if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);
        if (!access->field || !access->op) {
            report_error(&path->span,
                         "Invalid expression in import path");
            return false;
        }

        if (EXPR_IS_MACRO(access->op))
            return true;

        return shaper_import_path(access->op);
    }

    report_error(&path->span,
                 "Invalid expression in import path");
    return false;
}

static bool
shaper_import(struct decl_import *decl)
{
    struct expr_struct *extract;
    struct expr *path, *value;
    size_t i;
    bool ok = true;

    if (!decl->expr) {
        report_error(&decl->decl.span,
                     "Expected module path in import");
        return false;
    }

    extract = EXPR_IS_STRUCT(decl->expr)
            ? EXPR_AS_STRUCT(decl->expr)
            : NULL;

    if (extract) {
        ok = shaper_lower_expr_struct(extract);
        if (!extract->fields)
            return false;
    }

    path = extract ? extract->op : decl->expr;
    if (!path) {
        report_error(&decl->decl.span,
                     "Expected module path in import");
        return false;
    }

    if (!shaper_import_path(path)) {
        ok = false;
    }

    if (!extract)
        return ok;

    for (i = 0; i < extract->fields_count; i++) {
        if (extract->fields[i].tag == TOKEN_COLON) {
            report_error(&extract->expr.span,
                         "Import extraction uses '=', not ':'");
            ok = false;
            continue;
        }

        value = extract->fields[i].value;
        if (!value)
            continue;

        if (!EXPR_IS_IDENT(value)) {
            report_error(&value->span,
                         "Extraction alias must be a simple identifier");
            ok = false;
            continue;
        }
    }

    return ok;
}

bool
shaper_decl(struct decl *decl)
{
    struct decl_proc *proc;
    struct decl_struct *strukt;
    struct decl_type *d_type;
    struct decl_module *mod;
    struct decl_sig *sig;
    struct decl_var *var;
    struct decl_attr *attr;
    struct decl_macro *macro;
    bool ok = true;

    if (!decl)
        return false;

    if (decl->name_expr != NULL) {
        if (!EXPR_IS_IDENT(decl->name_expr)) {
            report_error(&decl->name_expr->span,
                         "Expected an identifier as declaration name");
        } else {
            decl->name = EXPR_AS_IDENT(decl->name_expr)->sym;
        }
    }

    switch (decl->tag) {
        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (mod->module.sig_expr &&
                !shaper_type(mod->module.sig_expr)) {
                ok = false;
            }
            if (mod->block && !shaper_block(mod->block)) {
                ok = false;
            }
            return ok;

        case DECL_SIG:
            sig = DECL_AS_SIG(decl);
            if (sig->block && !shaper_block(sig->block)) {
                ok = false;
            }
            return ok;

        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            if (!shaper_params(proc->args_expr, proc->args_count,
                               "procedure", false, &proc->args)) {
                ok = false;
            }
            if (proc->out_expr && !shaper_type(proc->out_expr)) {
                ok = false;
            }
            if (proc->body && !shaper_block(proc->body)) {
                ok = false;
            }
            return ok;

        case DECL_STRUCT:
            strukt = DECL_AS_STRUCT(decl);
            return shaper_lower_decl_struct(strukt);

        case DECL_TYPE:
            d_type = DECL_AS_TYPE(decl);
            if (d_type->type_expr && !shaper_type(d_type->type_expr)) {
                ok = false;
            }
            return ok;

        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (var->type_expr && !shaper_type(var->type_expr)) {
                ok = false;
            }
            if (var->value && !shaper_expr(var->value)) {
                ok = false;
            }
            return ok;

        case DECL_EXPR:
            return shaper_expr(DECL_AS_EXPR(decl)->expr);

        case DECL_IMPORT:
            return shaper_import(DECL_AS_IMPORT(decl));

        case DECL_ATTR:
            attr = DECL_AS_ATTR(decl);
            return shaper_params(attr->args_expr, attr->args_count,
                                 "attribute", true, &attr->args);

        case DECL_MACRO:
            macro = DECL_AS_MACRO(decl);
            if (!shaper_params(macro->args_expr, macro->args_count,
                               "macro", true, &macro->args)) {
                ok = false;
            }
            if (macro->out_expr && !shaper_type(macro->out_expr)) {
                ok = false;
            }
            if (macro->body && !shaper_block(macro->body)) {
                ok = false;
            }
            return ok;

        default:
            return false;
    }
}

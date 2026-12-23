#include <stdbool.h>
#include <stddef.h>

#include "shaper.h"
#include "arena.h"
#include "decl.h"
#include "expr.h"
#include "report.h"
#include "symbol.h"

static bool shaper_block(struct expr *expr);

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
        } else {
            ok = shaper_type(lhs);
        }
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
    size_t i, j;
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
            if (strukt->op != NULL) {
                report_error(&expr->span,
                             "Named struct literal is not a type");
                return false;
            }

            for (i = 0; i < strukt->fields_count; i++) {
                if (!strukt->fields[i].value) {
                    report_error(&strukt->fields[i].field->expr.span,
                                 "Field '%pS' of anonymous struct type has no type",
                                 strukt->fields[i].field->sym);
                    return false;
                }

                if (!strukt->fields[i].colon) {
                    report_error(&expr->span,
                                 "Struct type must use ':' instead of '='");
                    return false;
                }

                for (j = 0; j < i; j++) {
                    if (strukt->fields[j].field->sym ==
                        strukt->fields[i].field->sym) {
                        report_error(&strukt->fields[i].field->expr.span,
                                     "Field '%pS' declared more than once",
                                     strukt->fields[i].field->sym);
                        return false;
                    }
                }
            }

            for (i = 0; i < strukt->fields_count; i++) {
                if (!shaper_type(strukt->fields[i].value)) {
                    ok = false;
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
    struct expr_return *e_return;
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
            if (strukt->op && !shaper_type(strukt->op)) {
                ok = false;
            }
            for (i = 0; i < strukt->fields_count; i++) {
                if (strukt->fields[i].value &&
                    !shaper_expr(strukt->fields[i].value)) {
                    ok = false;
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
            e_return = EXPR_AS_RETURN(expr);
            if (!e_return->value)
                return true;
            return shaper_expr(e_return->value);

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

        if (EXPR_IS_BINOP(arg) &&
            EXPR_AS_BINOP(arg)->binop == BINOP_COLON) {
            binop = EXPR_AS_BINOP(arg);
            lhs = binop->op_lhs;

            if (!lhs || !EXPR_IS_IDENT(lhs)) {
                report_error(lhs ? &lhs->span : &arg->span,
                             "Expected %s parameter name before ':'",
                             what);

                slot->sym = symbol_underscore;
                slot->type = type_get_invalid();
                ok = false;
                continue;
            }

            slot->sym = EXPR_AS_IDENT(lhs)->sym;
            slot->attrs = lhs->attrs;
            slot->type_expr = binop->op_rhs;
            if (!slot->type_expr) {
                slot->type = type_get_invalid();
                ok = false;
            }
        } else if (EXPR_IS_IDENT(arg)) {
            slot->sym = EXPR_AS_IDENT(arg)->sym;
            slot->attrs = arg->attrs;
            if (!allow_untyped) {
                report_error(&arg->span,
                             "Parameter '%pS' requires a type annotation",
                             slot->sym);
                slot->type = type_get_invalid();
                ok = false;
            }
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
            slot->sym = symbol_underscore;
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

    if (ok) {
        *args_out = args;
    }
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
        if (extract->fields[i].colon) {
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
    size_t i;
    bool ok = true;

    if (!decl)
        return false;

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
            for (i = 0; i < strukt->fields_count; i++) {
                if (strukt->fields[i].type_expr &&
                    !shaper_type(strukt->fields[i].type_expr)) {
                    ok = false;
                }
            }
            return ok;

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
            return shaper_params(macro->args_expr, macro->args_count,
                                 "macro", true, &macro->args);

        default:
            return false;
    }
}

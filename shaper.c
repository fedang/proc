#include <stdbool.h>
#include <stddef.h>

#include "shaper.h"
#include "arena.h"
#include "decl.h"
#include "expr.h"
#include "report.h"
#include "symbol.h"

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

    if (ok) {
        *args_out = args;
    }
    return ok;
}

static bool
shaper_block(struct expr *expr)
{
    struct expr_block *block;
    size_t i;
    bool ok = true;

    if (!expr || !EXPR_IS_BLOCK(expr))
        return false;

    block = EXPR_AS_BLOCK(expr);
    for (i = 0; i < block->items_count; i++) {
        if (!shaper_decl(block->items[i])) {
            ok = false;
        }
    }

    return ok;
}

bool
shaper_decl(struct decl *decl)
{
    struct decl_proc *proc;
    struct decl_module *mod;
    struct decl_sig *sig;
    struct decl_attr *attr;
    struct decl_macro *macro;
    bool ok;

    if (!decl)
        return false;

    switch (decl->tag) {
        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (mod->block && !shaper_block(mod->block))
                return false;
            return true;

        case DECL_SIG:
            sig = DECL_AS_SIG(decl);
            if (sig->block && !shaper_block(sig->block))
                return false;
            return true;

        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            ok = shaper_params(proc->args_expr, proc->args_count,
                               "procedure", false, &proc->args);

            if (proc->body && !shaper_block(proc->body)) {
                ok = false;
            }
            return ok;

        case DECL_ATTR:
            attr = DECL_AS_ATTR(decl);
            return shaper_params(attr->args_expr, attr->args_count,
                                 "attribute", true, &attr->args);

        case DECL_MACRO:
            macro = DECL_AS_MACRO(decl);
            return shaper_params(macro->args_expr, macro->args_count,
                                 "macro", true, &macro->args);

        default:
            return true;
    }
}

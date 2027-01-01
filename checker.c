#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>

#include "checker.h"
#include "arena.h"
#include "report.h"
#include "scratch.h"
#include "sig.h"
#include "shaper.h"

#define MAX_MACRO_DEPTH     64

static bool checker_resolve_type(struct checker *state, struct expr *expr,
                                 struct type **type);

static bool checker_resolve_binding(struct checker *state, struct binding *bind);

static bool checker_resolve_binding_span(struct checker *state,
                                         struct binding *bind,
                                         const struct span *span);

static bool checker_validate_binding_span(struct checker *state,
                                          struct binding *bind,
                                          const struct span *span);

static struct type *checker_resolve_raw(struct checker *state, struct expr *expr);

static struct binding *checker_resolve_path(struct checker *state,
                                            struct expr *expr, bool strict);

static bool checker_binding_visible(struct checker *state, struct binding *bind,
                                    struct span span);

static bool checker_expr(struct checker *state, struct expr *expr,
                         struct type *target);

static bool checker_expr_infer(struct checker *state, struct expr *expr,
                               struct type *target, const char *what);

static bool checker_expr_typed(struct checker *state, struct expr *expr,
                               struct type *target, const char *what);

static bool checker_expr_macro(struct checker *state, struct expr_macro *expr,
                               struct type *target);

static bool checker_register_file(struct checker *state, struct modfile *file);

static bool checker_resolve_file(struct checker *state, struct modfile *file);

static bool checker_register_sig(struct checker *state, struct decl_sig *decl);

static struct macro *checker_resolve_macro(struct checker *state,
                                           struct expr *callee,
                                           struct span span);

static size_t
checker_local_push(struct checker *state, struct symbol *sym,
                   struct type *type, bool mutable)
{
    size_t slot;

    if (state->locals_count >= state->locals_size) {
        state->locals_size = state->locals_size ? state->locals_size * 2 : 64;
        state->locals = realloc(state->locals,
                                state->locals_size * sizeof(struct local_var));
        INVARIANT(state->locals, "Failed to allocate local variable table");
    }

    slot = state->next_slot++;
    state->locals[state->locals_count].sym = sym;
    state->locals[state->locals_count].type = type;
    state->locals[state->locals_count].slot = slot;
    state->locals[state->locals_count].mutable = mutable;
    state->locals_count++;
    return slot;
}

static void
checker_local_pop(struct checker *state, size_t n)
{
    INVARIANT(state->locals_count >= n && n >= state->locals_base,
              "Local frame pop is out of bounds");
    state->locals_count = n;
}

static void
checker_local_begin(struct checker *state, struct local_frame *frame,
                    struct type *ret_type)
{
    frame->loop_depth = state->loop_depth;
    frame->ret_type = state->ret_type;
    frame->block = state->block;
    frame->yield_target = state->yield_target;
    frame->locals_base = state->locals_base;
    frame->next_slot = state->next_slot;
    frame->ct_depth = state->ct_depth;

    state->loop_depth = 0;
    state->ret_type = ret_type;
    state->block = NULL;
    state->yield_target = NULL;
    state->locals_base = state->locals_count;
    state->next_slot = 0;
    state->ct_depth = 0;
}

static void
checker_local_end(struct checker *state, struct local_frame *frame)
{
    checker_local_pop(state, state->locals_base);
    state->loop_depth = frame->loop_depth;
    state->ret_type = frame->ret_type;
    state->block = frame->block;
    state->yield_target = frame->yield_target;
    state->locals_base = frame->locals_base;
    state->next_slot = frame->next_slot;
    state->ct_depth = frame->ct_depth;
}

void
checker_init(struct checker *state, struct modcache *cache)
{
    struct scope *root;

    state->cache = cache;
    state->ret_type = NULL;
    state->block = NULL;
    state->yield_target = NULL;
    state->loop_depth = 0;
    state->locals = NULL;
    state->locals_count = 0;
    state->locals_size = 0;
    state->locals_base = 0;
    state->next_slot = 0;
    state->ct_depth = 0;
    state->macro_depth = 0;
    state->links = NULL;
    state->links_count = 0;
    state->links_size = 0;

    root = scope_make(NULL, NULL, NULL, NULL);
    state->root_scope = root;
    state->curr_scope = root;

    type_push_builtin(root);
    attr_push_builtin(root);
    macro_push_builtin(root);

    eval_init(&state->eval);
}

static void
checker_links_grow(struct checker *state, size_t size)
{
    struct binding **table;
    size_t i, idx;

    table = calloc(size, sizeof(struct binding *));
    INVARIANT(table, "Failed to allocate binding table");

    for (i = 0; i < state->links_size; i++) {
        if (!state->links[i])
            continue;

        idx = state->links[i]->link_sym->hash & (size - 1);
        while (table[idx])
            idx = (idx + 1) & (size - 1);
        table[idx] = state->links[i];
    }

    free(state->links);
    state->links = table;
    state->links_size = size;
}

static bool
checker_register_link(struct checker *state, struct binding *bind)
{
    struct binding *prev;
    struct symbol *sym;
    struct type *type, *prev_type;
    size_t idx;

    /*
     * Only external and exported symbols share a flat linker namespace
     * and can collide across modules.
     */
    type = bind_get_type(bind);
    if (!BIND_IS_LINKED(bind) || bind->sym == symbol_underscore ||
        (!BIND_IS_EXTERN(bind) && !BIND_IS_EXPORT(bind)) ||
        !type || type_is_invalid(type)) {
        return true;
    }

    if (state->links_count * 2 >= state->links_size) {
        checker_links_grow(state, state->links_size ? state->links_size * 2 : 128);
    }

    sym = bind->link_sym;
    idx = sym->hash & (state->links_size - 1);
    while (state->links[idx]) {
        prev = state->links[idx];
        if (prev->link_sym == sym) {
            /*
             * Same-scope redefinitions are already reported by register_binding
             */
            if (prev->scope == bind->scope && prev->sym == bind->sym)
                return true;

            /*
             * Resolve collisions between extern (declare) and export (define):
             *   export + export -> error, duplicate definition
             *   extern + extern -> check type, suppress the new declare
             *   export + extern -> check type, suppress the new declare
             *   extern + export -> check type, suppress prev and promote export
             */
            if (!BIND_IS_EXTERN(prev) && !BIND_IS_EXTERN(bind)) {
                report_error(&bind->decl->span,
                             "Duplicate definition of exported symbol '%pS'",
                             sym);
                report_info(&prev->decl->span,
                            "Previous definition of '%pS' was here", sym);
                return false;
            }

            prev_type = bind_get_type(prev);
            if (prev->decl->tag != bind->decl->tag ||
                !type_same(type, prev_type)) {
                report_error(&bind->decl->span,
                             "Conflicting declaration for external symbol '%pS': got '%pT', expected '%pT'",
                             sym, type, prev_type);
                report_info(&prev->decl->span,
                            "Previous declaration of '%pS' was here", sym);
                return false;
            }

            if (BIND_IS_MUTABLE(prev) != BIND_IS_MUTABLE(bind)) {
                report_error(&bind->decl->span,
                             "Conflicting mutability for external symbol '%pS'",
                             sym);
                report_info(&prev->decl->span,
                            "Previous declaration of '%pS' was here", sym);
                return false;
            }

            if (BIND_IS_EXTERN(bind)) {
                BIND_CLEAR_FLAG(bind, BIND_EMIT);
            } else {
                BIND_CLEAR_FLAG(prev, BIND_EMIT);
                state->links[idx] = bind;
            }
            return true;
        }
        idx = (idx + 1) & (state->links_size - 1);
    }

    state->links[idx] = bind;
    state->links_count++;
    return true;
}

static bool
checker_cmp(struct checker *state, struct type *t1, struct type *t2)
{
    /*
     * Treat invalid types as wildcard to prevent error cascades
     */
    if (type_is_invalid(t1) || type_is_invalid(t2))
        return true;

    return type_same(t1, t2);
}

/*
 * Compile time evaluation
 */
static struct attr *
checker_resolve_attr(struct checker *state, struct attr_list *attrs)
{
    struct binding *bind;
    struct symbol *name;

    if (attrs->attr) {
        if (attrs->bind &&
            !checker_binding_visible(state, attrs->bind, attrs->span)) {
            attrs->attr = attr_get_invalid();
        }
        return attrs->attr;
    }

    if (!EXPR_IS_IDENT(attrs->callee) && !EXPR_IS_ACCESS(attrs->callee)) {
        report_error(&attrs->span,
                     "Invalid attribute expression");
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    name = expr_path_leaf(attrs->callee);
    bind = checker_resolve_path(state, attrs->callee, true);
    if (!bind) {
        if (EXPR_IS_IDENT(attrs->callee) &&
            !EXPR_AS_IDENT(attrs->callee)->bind) {
            report_error(&attrs->span,
                         "Unknown attribute '#%pS'",
                         name);
        }
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    if (!checker_resolve_binding_span(state, bind, &attrs->span)) {
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    if (!checker_binding_visible(state, bind, attrs->span)) {
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    if (KIND_IS_INVALID(bind->kind)) {
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    if (!bind_is_attr(bind) || !bind->attr) {
        report_error(&attrs->span,
                     "Symbol '%pS' is not an attribute",
                     name);
        attrs->attr = attr_get_invalid();
        return attrs->attr;
    }

    attrs->attr = bind->attr;
    attrs->bind = bind;
    if (attrs->attr->tag == ATTR_USER) {
        report_warning(&attrs->span,
                       "Attribute '#%pS' does not do anything",
                       expr_path_leaf(attrs->callee));
    }
    return attrs->attr;
}

static bool
checker_decl_attrs(struct checker *state, struct attr_list *attrs,
                   const char *where, struct attr_list **comptime)
{
    struct attr_list *node;
    struct attr *attr;
    bool ok = true;

    if (comptime)
        *comptime = NULL;

    for (node = attrs; node != NULL; node = node->next) {
        attr = node->attr
            ? node->attr
            : checker_resolve_attr(state, node);

        if (attr_is_invalid(attr)) {
            node->attr = attr_get_invalid();
            ok = false;
            continue;
        }

        if (node->bind &&
            !checker_binding_visible(state, node->bind, node->span)) {
            node->attr = attr_get_invalid();
            ok = false;
            continue;
        }

        if (attr->tag == ATTR_USER)
            continue;

        if (comptime && attr->tag == ATTR_COMPTIME) {
            if (node->args_count > 0) {
                report_error(&node->span,
                             "Attribute '#comptime' does not take arguments");
                node->attr = attr_get_invalid();
                ok = false;
                continue;
            }
            if (*comptime) {
                report_error(&node->span,
                             "Duplicate '#comptime' attribute");
                node->attr = attr_get_invalid();
                ok = false;
            } else {
                *comptime = node;
            }
            continue;
        }

        report_error(&node->span,
                     "Attribute '#%pS' is not supported on %s",
                     expr_path_leaf(node->callee), where);
        node->attr = attr_get_invalid();
        ok = false;
    }
    return ok;
}

static bool
checker_expr_attrs(struct checker *state, struct attr_list *attrs,
                   const char *where, struct attr_list **rest,
                   struct attr_list **body)
{
    struct attr_list *node;
    struct attr *attr;
    bool ok = true;

    if (rest)
        *rest = NULL;
    if (body)
        *body = NULL;

    for (node = attrs; node != NULL; node = node->next) {
        attr = node->attr
            ? node->attr
            : checker_resolve_attr(state, node);

        if (attr_is_invalid(attr)) {
            node->attr = attr_get_invalid();
            ok = false;
            continue;
        }

        if (node->bind &&
            !checker_binding_visible(state, node->bind, node->span)) {
            node->attr = attr_get_invalid();
            ok = false;
            continue;
        }

        if (attr->tag == ATTR_USER)
            continue;

        if (rest && attr->tag == ATTR_REST) {
            if (node->args_count > 0) {
                report_error(&node->span,
                             "Attribute '#rest' does not take arguments");
                node->attr = attr_get_invalid();
                ok = false;
            } else if (*rest) {
                report_error(&node->span,
                             "Duplicate '#rest' attribute");
                node->attr = attr_get_invalid();
                ok = false;
            } else {
                *rest = node;
            }
            continue;
        }

        if (body && attr->tag == ATTR_BODY) {
            if (node->args_count > 0) {
                report_error(&node->span,
                             "Attribute '#body' does not take arguments");
                node->attr = attr_get_invalid();
                ok = false;
            } else if (*body) {
                report_error(&node->span,
                             "Duplicate '#body' attribute");
                node->attr = attr_get_invalid();
                ok = false;
            } else {
                *body = node;
            }
            continue;
        }

        report_error(&node->span,
                     "Attribute '#%pS' is not supported on %s",
                     expr_path_leaf(node->callee), where);
        node->attr = attr_get_invalid();
        ok = false;
    }
    return ok;
}

static void
checker_set_comptime(struct binding *bind, struct attr_list *comptime)
{
    if (!comptime)
        return;

    BIND_SET_FLAG(bind, BIND_COMPTIME);
    BIND_CLEAR_FLAG(bind, BIND_LINKED | BIND_EMIT | BIND_EXPORT | BIND_EXTERN);
}

static bool
checker_eval_integer(struct checker *state, struct expr *expr, int64_t *out)
{
    enum eval_status status;

    if (!type_is_integer(expr->type)) {
        report_error(&expr->span,
                     "Expected integer constant expression, but got '%pT'",
                     expr->type);
        return false;
    }

    status = eval_cache_value(&state->eval, expr, true);
    switch (status) {
        case EVAL_OK:
            INVARIANT(expr->ctval.tag == VALUE_INTEGER);
            if (!value_fits_type(expr->ctval, type_get_int(NULL, 64))) {
                report_error(&expr->span,
                             "Constant value '%pV' out of range",
                             &expr->ctval);
                return false;
            }
            // FIXME: Don't use int64 in the checker
            *out = value_to_i64(expr->ctval);
            return true;

        case EVAL_ERROR:
            return false;

        default:
            IMPOSSIBLE("Unexpected evaluation status: %d", status);
    }
}

static bool
checker_resolve_seal(struct checker *state, struct span span,
                     const struct scope *curr_scope,
                     const struct scope *target_scope)
{
    struct decl_module *mod;

    if (scope_contained(curr_scope, target_scope))
        return true;

    if (!target_scope->decl || !DECL_IS_MODULE(target_scope->decl))
        return true;

    mod = DECL_AS_MODULE(target_scope->decl);
    if (!mod->module.sig && mod->module.sig_expr) {
        report_error(&span,
                     "Cyclic dependency on module '%pS' before its signature is resolved",
                     target_scope->name);
        return false;
    }

    return true;
}

static struct type *
checker_binding_type(struct checker *state, struct binding *bind,
                     struct span span)
{
    struct decl_struct *strukt;
    struct attr_list *comptime;
    struct scope *saved;
    size_t saved_ct_depth;

    /*
     * Struct bindings have their nominal type handle allocated during
     * resolution. Resolving their fields should be deferred until layout
     * or field access actually requires them so pointer indirections do
     * not depend on declaration order
     */
    if (!bind->decl || !DECL_IS_STRUCT(bind->decl)) {
        if (!checker_resolve_binding_span(state, bind, &span))
            return NULL;
    } else if (!bind->type) {
        strukt = DECL_AS_STRUCT(bind->decl);
        if (!strukt->type) {
            strukt->type = strukt->fields
                         ? type_get_struct(NULL, bind->decl,
                                           strukt->decl.name,
                                           strukt->fields,
                                           strukt->fields_count)
                         : type_get_invalid();
        }
        bind->type = strukt->type;

        saved = state->curr_scope;
        saved_ct_depth = state->ct_depth;
        state->curr_scope = bind->scope;
        state->ct_depth = 0;
        checker_decl_attrs(state, bind->local_decl->attrs,
                           "struct declarations", &comptime);
        state->ct_depth = saved_ct_depth;
        state->curr_scope = saved;

        checker_set_comptime(bind, comptime);
        if (comptime && !type_is_invalid(bind->type))
            bind->type->traits |= TRAIT_COMPTIME;
    }

    if (bind_is_module(bind)) {
        if (!bind->module)
            return NULL;

        if (!bind->module->sig && bind->module->sig_expr) {
            report_error(&span,
                         "Cyclic dependency on module '%pS' before its signature is resolved",
                         bind->sym);
            return NULL;
        }

        return bind->module->sig;
    }

    if (!bind_has_type(bind))
        return NULL;

    /*
     * If this binding was sealed by a signature and we are outside its
     * defining module's scope, return the sealed type
     */
    if (bind->seal_type && !scope_contained(state->curr_scope, bind->scope))
        return bind->seal_type;

    return bind->type;
}

static bool
checker_binding_accessible(struct checker *state, struct binding *bind)
{
    if (BIND_IS_COMPTIME(bind) && !state->ct_depth)
        return false;
    return sig_binding_accessible(state->curr_scope, bind);
}

static bool
checker_binding_visible(struct checker *state, struct binding *bind,
                        struct span span)
{
    if (BIND_IS_COMPTIME(bind) && !state->ct_depth) {
        report_error(&span,
                     "Symbol '%pS' is only available at compile time",
                     bind->sym);
        return false;
    }

    /*
     * Check if the binding is visible from the current scope
     */
    return sig_binding_visible(state->curr_scope, bind, span);
}

static bool
checker_validate_value_binding(struct checker *state, struct binding *bind,
                               const struct span *span)
{
    INVARIANT(bind && bind->decl,
              "Value binding is missing its declaration");

    if (!DECL_IS_VAR(bind->decl))
        return true;

    return checker_validate_binding_span(state, bind, span);
}

/*
 * Check type layout completeness, forbidding cycles that are not
 * wrapped by pointers or slices
 */
static bool
checker_resolve_layout(struct checker *state, struct type *type)
{
    struct decl_struct *decl;
    struct binding *bind;
    size_t i;

    if (!type || type_is_invalid(type))
        return false;

    switch (type->tag) {
        case TYPE_PTR:
        case TYPE_SLICE:
            return true;

        case TYPE_ARRAY:
            return checker_resolve_layout(state, type->array.item);

        case TYPE_STRUCT:
            decl = type->strukt.decl;
            if (!decl) {
                /*
                 * Anonymous struct types do not have an associated declaration
                 */
                for (i = 0; i < type->strukt.fields_count; i++) {
                    if (!checker_resolve_layout(state, type->strukt.fields[i].type))
                        return false;
                }

                return true;
            }

            bind = decl->decl.bind;
            INVARIANT(bind, "Named struct is missing its binding");

            if (bind->resolve == RESOLVE_PENDING) {
                INVARIANT(bind->scope && bind->scope->file,
                          "Root type cycle has no source scope");
                report_error(&bind->decl->span,
                             "Struct '%pS' has infinitely recursive layout",
                             bind->sym);

                bind->type = type_get_invalid();
                return false;
            }

            if (bind->resolve == RESOLVE_NONE &&
                !checker_resolve_binding(state, bind))
                return false;

            return bind->type && !type_is_invalid(bind->type);

        default:
            return true;
    }
}

static bool
checker_resolve_sized(struct checker *state, struct span span,
                      struct type *type)
{
    if (!type_is_sized(type)) {
        report_error(&span,
                     "Expected a sized type, but got '%pT'",
                     type);
        return false;
    }

    return checker_resolve_layout(state, type);
}

static bool
checker_check_params(struct checker *state, struct decl *decl, const char *what,
                     const char *where, struct param *args, size_t args_count,
                     struct param **body_arg, struct param **rest_arg)
{
    struct param *ptr, *prev;
    struct attr_list *rest_attr, *body_attr, *later;
    size_t i, j;
    bool ok = true;

    if (body_arg)
        *body_arg = NULL;

    if (rest_arg)
        *rest_arg = NULL;

    for (i = 0; i < args_count; i++) {
        ptr = &args[i];

        if (ptr->name != symbol_underscore && ptr->name) {
            for (j = 0; j < i; j++) {
                prev = &args[j];
                if (prev->name == ptr->name) {
                    report_error(&decl->span,
                                 "Duplicate parameter '%pS' in %s '%pS'",
                                 ptr->name, what, decl->name);
                    ok = false;
                    break;
                }
            }
        }

        rest_attr = NULL;
        body_attr = NULL;
        if (!checker_expr_attrs(state, ptr->attrs, where,
                                rest_arg ? &rest_attr : NULL,
                                body_arg ? &body_attr : NULL)) {
            ok = false;
        }

        if (rest_attr && body_attr) {
            later = rest_attr->span.start > body_attr->span.start
                  ? rest_attr : body_attr;
            report_error(&later->span,
                         "Parameter '%pS' cannot be both '#rest' and '#body'",
                         ptr->name);
            ptr->type = type_get_invalid();
            ok = false;
        } else if (rest_attr) {
            ptr->tag = PARAM_REST;
            if (*rest_arg) {
                report_error(&rest_attr->span,
                             "Invalid or duplicate '#rest' parameter on %s",
                             what);
                ok = false;
            } else {
                *rest_arg = ptr;
            }
        } else if (body_attr) {
            ptr->tag = PARAM_BODY;
            if (*body_arg) {
                report_error(&body_attr->span,
                             "Invalid or duplicate '#body' parameter on %s",
                             what);
                ok = false;
            } else if (i + 1 != args_count) {
                report_error(&body_attr->span,
                             "Attribute '#body' can be only on the final parameter of %s",
                             what);
                ok = false;
            } else {
                *body_arg = ptr;
            }
        }

        if (ptr->tag == PARAM_NORMAL &&
            ((body_arg && *body_arg) || (rest_arg && *rest_arg))) {
            report_error(&decl->span,
                         "Positional %s parameter '%pS' cannot follow '#rest' or '#body'",
                         what, ptr->name);
            ok = false;
        }
    }
    return ok;
}

static bool
checker_check_pointer(struct checker *state, struct span span,
                      struct type *pointee, const char *what)
{
    if (!type_is_sized(pointee) && !type_is_untyped(pointee)) {
        report_error(&span,
                     "Cannot %s pointer to unsized type '%pT'",
                     what, pointee);
        return false;
    }

    if (type_is_sized(pointee)) {
        if (!checker_resolve_layout(state, pointee))
            return false;

        if (!type_is_inhabited(pointee)) {
            report_error(&span,
                         "Cannot %s pointer to uninhabited type '%pT'",
                         what, pointee);
            return false;
        }
    }

    return true;
}

static struct type *
checker_resolve_array(struct checker *state, struct span span,
                      struct type *item, int64_t count)
{
    if (!item || type_is_invalid(item))
        return item;

    if (!type_is_untyped(item)) {
        if (!checker_resolve_sized(state, span, item))
            return NULL;
    }

    if (count < 0) {
        /*
         * Note that this reports the whole array instead of the count
         * expression, but for now it should be fine
         */
        report_error(&span,
                     "Array size cannot be negative");
        return NULL;
    }

    if (!type_is_untyped(item) && count > 0 &&
        type_sizeof(item) > (size_t)INT64_MAX / count) {
        report_error(&span,
                     "Array type is too large");
        return NULL;
    }

    return type_get_array(NULL, item, count);
}

static bool
checker_resolve_field(struct checker *state, struct span span,
                      struct type *type, struct symbol *name,
                      struct type **out_type, unsigned *out_index)
{
    struct binding *bind;
    struct type *field_type;
    unsigned index;

    if (out_type)
        *out_type = NULL;
    if (out_index)
        *out_index = 0;

    if (TYPE_IS_STRUCT(type) && type->strukt.decl) {
        bind = type->strukt.decl->decl.bind;
        if (bind && bind->resolve == RESOLVE_NONE &&
            !checker_resolve_binding(state, bind)) {
            return false;
        }
        if (bind && type_is_invalid(bind->type))
            return true;
    }

    if (!type_field_lookup(type, name, &field_type, &index)) {
        if (TYPE_IS_SLICE(type)) {
            report_error(&span,
                         "Slices have no field named '%pS'",
                         name);
        } else if (TYPE_IS_RANGE(type)) {
            report_error(&span,
                         "Ranges have no field named '%pS'",
                         name);
        } else {
            report_error(&span,
                         "Struct '%pT' has no field named '%pS'",
                         type, name);
        }
        return false;
    }

    // XXX: does not support some cases, like forward field access
    if (TYPE_IS_STRUCT(type) && !field_type &&
        index < type->strukt.fields_count &&
        type->strukt.fields[index].type_expr) {
        report_error(&span,
                     "Cyclic definition involving field '%pS' of struct '%pT'",
                     name, type);
        return false;
    }

    if (out_type)
        *out_type = field_type;
    if (out_index)
        *out_index = index;
    return true;
}

static struct type *
checker_resolve_arrow(struct checker *state, struct expr *e_arg,
                      struct expr *e_out)
{
    struct scratch_frame scratch;
    struct type *type, *out, **slot;
    struct expr **args;
    struct expr_call *call;
    size_t i, args_count;

    args = &e_arg;
    args_count = 1;

    if (EXPR_IS_CALL(e_arg)) {
        call = EXPR_AS_CALL(e_arg);
        if (EXPR_IS_IDENT(call->op) &&
            EXPR_AS_IDENT(call->op)->sym == symbol_proc) {
            if (!checker_expr_attrs(state, e_arg->attrs, "types", NULL, NULL) ||
                !checker_expr_attrs(state, call->op->attrs, "types", NULL, NULL))
                return NULL;

            args = call->args;
            args_count = call->args_count;
        }
    }

    out = checker_resolve_raw(state, e_out);
    if (!out || type_is_invalid(out))
        return out;

    if (!type_is_sized(out)) {
        report_error(&e_out->span,
                     "Procedure type has unsized return type '%pT'",
                     out);
        return NULL;
    }

    scratch_begin(&scratch);
    for (i = 0; i < args_count; i++) {
        type = checker_resolve_raw(state, args[i]);
        if (!type || type_is_invalid(type)) {
            scratch_end(&scratch);
            return type;
        }

        if (!type_is_sized(type)) {
            report_error(&args[i]->span,
                         "Procedure parameter has unsized type '%pT', consider using a pointer instead",
                         type);
            scratch_end(&scratch);
            return NULL;
        }

        slot = scratch_append(&scratch, sizeof(struct type *));
        *slot = type;
    }

    type = type_get_proc(NULL, out, scratch_data(&scratch), args_count);
    scratch_end(&scratch);
    return type;
}

static struct binding *
checker_macro_scope(struct checker *state, struct expr_macro *expr,
                    struct scope *scope)
{
    struct binding *bind;
    struct expr *arg;
    struct symbol *name;
    struct scope *curr;
    int64_t index;

    if (expr->bind) {
        if (!checker_resolve_binding_span(state, expr->bind, &expr->expr.span) ||
            !checker_binding_visible(state, expr->bind, expr->expr.span)) {
            goto fail;
        }
        return expr->bind;
    }

    if (!expr->macro) {
        expr->macro = checker_resolve_macro(state, expr->callee,
                                            expr->expr.span);
    }

    if (macro_is_invalid(expr->macro) || expr->macro->tag != MACRO_SCOPE)
        return NULL;

    name = expr_path_leaf(expr->callee);
    if (expr->body || expr->args_count != 1) {
        report_error(&expr->expr.span,
                     "Expected 1 argument and no block for '@%pS(N)'",
                     name);
        goto fail;
    }

    arg = expr->args[0];
    if (!shaper_expr(arg))
        goto fail;
    if (!checker_expr(state, arg, NULL) || type_is_invalid(arg->type))
        goto fail;

    if (!type_is_integer(arg->type)) {
        report_error(&arg->span,
                     "Expected integer constant expression, but got '%pT'",
                     arg->type);
        goto fail;
    }

    if (!checker_eval_integer(state, arg, &index))
        goto fail;

    bind = NULL;
    for (curr = scope; curr != NULL; curr = curr->parent) {
        if (!curr->decl || !DECL_IS_MODULE(curr->decl))
            continue;

        if (index < 0) {
            bind = curr->decl->bind;
            continue;
        }

        if (index == 0) {
            bind = curr->decl->bind;
            break;
        }

        index--;
    }

    if (!bind) {
        report_error(&expr->expr.span,
                     "Macro '@%pS(%pV)' found no enclosing module at that depth",
                     name, &arg->ctval);
        goto fail;
    }

    if (!checker_resolve_binding_span(state, bind, &expr->expr.span))
        goto fail;

    if (!checker_binding_visible(state, bind, expr->expr.span))
        goto fail;

    expr->bind = bind;
    return bind;

fail:
    expr->macro = macro_get_invalid();
    return NULL;
}

static bool
checker_resolve_member_local(struct checker *state, struct scope *scope,
                             struct symbol *member, struct span span,
                             struct binding **out)
{
    struct binding *bind;

    if (!checker_resolve_seal(state, span, state->curr_scope, scope))
        return false;

    bind = scope_lookup_local(scope, member);
    if (!bind)
        return false;

    if (!checker_resolve_binding_span(state, bind, &span))
        return false;

    if (!checker_binding_visible(state, bind, span))
        return false;

    *out = bind;
    return true;
}

static bool
checker_resolve_member(struct checker *state, struct binding *bind,
                       struct symbol *member, struct span span,
                       struct binding **out)
{
    if (!bind_is_module(bind) || !bind->module)
        return false;

    return checker_resolve_member_local(state, bind->module->scope,
                                        member, span, out);
}

static struct binding *
checker_try_resolve_binding(struct checker *state, struct expr *expr)
{
    struct expr_access *access;
    struct binding *bind;

    if (!expr)
        return NULL;

    if (EXPR_IS_IDENT(expr)) {
        bind = scope_lookup(state->curr_scope, EXPR_AS_IDENT(expr)->sym);
        if (!bind || !checker_binding_accessible(state, bind))
            return NULL;
        return bind;
    }

    if (!EXPR_IS_ACCESS(expr))
        return NULL;

    access = EXPR_AS_ACCESS(expr);
    bind = checker_try_resolve_binding(state, expr_expand(access->op));
    if (!bind || !bind_is_module(bind) || !bind->module ||
        !bind->module->scope)
        return NULL;

    bind = scope_lookup_local(bind->module->scope, access->field);
    if (!bind || !checker_binding_accessible(state, bind))
        return NULL;

    return bind;
}

/*
 * Resolve an identifier/access expression through module bindings, caching
 * each resolved binding on its expression node. When strict is true,
 * failures report the first unresolved access step
 */
static struct binding *
checker_resolve_path(struct checker *state, struct expr *expr, bool strict)
{
    struct expr_access *access;
    struct expr_ident *ident;
    struct expr_macro *macro;
    struct binding *base, *bind;

    while (EXPR_IS_MACRO(expr)) {
        macro = EXPR_AS_MACRO(expr);
        if (!macro->expand)
            return checker_macro_scope(state, macro, state->curr_scope);
        expr = macro->expand;
    }

    bind = expr_get_binding(expr);
    if (bind) {
        if (!checker_resolve_binding_span(state, bind, &expr->span))
            return NULL;

        if (!checker_binding_visible(state, bind, expr->span))
            return NULL;

        return bind;
    }

    if (EXPR_IS_IDENT(expr)) {
        ident = EXPR_AS_IDENT(expr);
        bind = scope_lookup(state->curr_scope, ident->sym);
        if (!bind)
            return NULL;

        ident->bind = bind;
        if (!checker_resolve_binding_span(state, bind, &expr->span))
            return NULL;

        if (!checker_binding_visible(state, bind, expr->span))
            return NULL;

        return bind;
    }

    if (!EXPR_IS_ACCESS(expr))
        return NULL;

    access = EXPR_AS_ACCESS(expr);
    base = checker_resolve_path(state, access->op, strict);
    if (!base) {
        if (strict) {
            expr = expr_expand(access->op);
            if (EXPR_IS_IDENT(expr) &&
                !EXPR_AS_IDENT(expr)->bind) {
                report_error(&access->op->span,
                             "Unknown symbol '%pS'",
                             expr_path_leaf(expr));
            }
        }
        return NULL;
    }

    if (!bind_is_module(base) || !base->module) {
        if (strict) {
            report_error(&access->op->span,
                         "Symbol '%pS' is not a module",
                         expr_path_leaf(access->op));
        }
        return NULL;
    }

    if (!checker_resolve_member(state, base, access->field,
                                expr->span, &bind)) {
        if (strict && !scope_lookup_local(base->module->scope,
                                          access->field)) {
            report_error(&expr->span,
                         "Module '%pS' has no member named '%pS'",
                         base->module->scope->name, access->field);
        }
        return NULL;
    }

    access->bind = bind;
    if (!checker_resolve_binding_span(state, bind, &expr->span))
        return NULL;

    return bind;
}

static struct macro *
checker_resolve_macro(struct checker *state, struct expr *callee,
                      struct span span)
{
    struct binding *bind;
    struct symbol *name;

    if (!EXPR_IS_IDENT(callee) && !EXPR_IS_ACCESS(callee)) {
        report_error(&span,
                     "Invalid macro expression");
        return macro_get_invalid();
    }

    name = expr_path_leaf(callee);
    bind = checker_resolve_path(state, callee, true);
    if (!bind) {
        if (EXPR_IS_IDENT(callee) &&
            !EXPR_AS_IDENT(callee)->bind) {
            report_error(&span,
                         "Unknown macro '@%pS'", name);
        }
        return macro_get_invalid();
    }

    if (KIND_IS_INVALID(bind->kind))
        return macro_get_invalid();

    if (!bind_is_macro(bind) || !bind->macro) {
        report_error(&span,
                     "Symbol '%pS' is not a macro", name);
        return macro_get_invalid();
    }

    if (!checker_resolve_binding_span(state, bind, &span))
        return macro_get_invalid();

    return bind->macro;
}

static struct type *
checker_resolve_raw(struct checker *state, struct expr *expr)
{
    struct binding *bind;
    struct type *type, *field_type;
    struct expr_ident *ident;
    struct expr_sig *e_sig;
    struct expr_unop *unop;
    struct expr_binop *binop;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct scratch_frame scratch;
    struct struct_field *slot;
    struct expr_macro *macro;
    struct scope *sig_scope, *saved;
    struct decl *sig_decl;
    int64_t count;
    size_t i, j;
    bool ok;

    if (!checker_expr_attrs(state, expr->attrs, "types", NULL, NULL))
        return NULL;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            if (ident->sym == symbol_underscore) {
                report_error(&expr->span,
                             "Identifier '_' cannot be used as a type");
                return NULL;
            }

            bind = ident->bind
                 ? ident->bind
                 : scope_lookup(state->curr_scope, ident->sym);
            if (!bind) {
                report_error(&expr->span,
                             "Unknown type '%pS'",
                             ident->sym);
                return NULL;
            }

            type = checker_binding_type(state, bind, expr->span);
            if (!checker_binding_visible(state, bind, expr->span))
                return NULL;

            if (!bind_is_type(bind)) {
                if (!KIND_IS_INVALID(bind->kind)) {
                    report_error(&expr->span,
                                 "Symbol '%pS' is not a type",
                                 ident->sym);
                }
                return NULL;
            }

            return type;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            if (unop->unop != UNOP_DEREF)
                return NULL;

            type = checker_resolve_raw(state, unop->op);
            if (!type || type_is_invalid(type))
                return type;

            if (TYPE_IS_SIG(type)) {
                report_error(&expr->span,
                             "Cannot make a pointer type from '%pT'",
                             type);
                return NULL;
            }

            return type_get_ptr(NULL, type);

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop != BINOP_ARROW)
                return NULL;

            return checker_resolve_arrow(state, binop->op_lhs, binop->op_rhs);

        case EXPR_INDEX:
            return NULL;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            bind = checker_resolve_path(state, expr, false);
            if (bind) {
                if (KIND_IS_INVALID(bind->kind))
                    return NULL;

                if (!bind_is_type(bind)) {
                    report_error(&expr->span,
                                 "Symbol '%pS' is not a type",
                                 expr_path_leaf(expr));
                    return NULL;
                }

                return checker_binding_type(state, bind, expr->span);
            }

            bind = expr_get_binding(expr_expand(access->op));
            if (bind) {
                if (!checker_binding_visible(state, bind, access->op->span))
                    return NULL;

                if (KIND_IS_INVALID(bind->kind))
                    return NULL;

                if (bind_is_module(bind)) {
                    if (bind->module &&
                        !scope_lookup_local(bind->module->scope,
                                            access->field)) {
                        report_error(&expr->span,
                                     "Module '%pS' has no member named '%pS'",
                                     bind->module->scope->name,
                                     access->field);
                    }
                    return NULL;
                }

                if (!bind_is_type(bind)) {
                    report_error(&access->op->span,
                                 "Symbol '%pS' is not a type",
                                 expr_path_leaf(access->op));
                    return NULL;
                }

                type = checker_binding_type(state, bind, expr->span);
            } else {
                /*
                 * When there is no binding, it goes through field resolution
                 */
                type = checker_resolve_raw(state, access->op);
            }

            if (!type || type_is_invalid(type))
                return type;

            if (TYPE_IS_STRUCT(type) || TYPE_IS_SLICE(type) || TYPE_IS_RANGE(type)) {
                if (!checker_resolve_field(state, expr->span, type,
                                           access->field, &field_type, NULL))
                     return NULL;

                return field_type ? field_type : type_get_invalid();
            }

            report_error(&expr->span,
                         "Expected a module or struct for member access, but got '%pT'",
                         type);
            return NULL;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            if (array->args_count != 1 && array->args_count != 2)
                return NULL;

            type = checker_resolve_raw(state, array->args[0]);
            if (!type || type_is_invalid(type))
                return type;

            if (array->args_count == 1) {
                if (!type_is_sized(type)) {
                    report_error(&array->args[0]->span,
                                 "Array element type '%pT' is unsized",
                                 type);
                    return NULL;
                }
                return type_get_slice(NULL, type);
            }

            /*
             * We deliberatly allow untyped integers here as they are safe
             * to evaluate in the constant folder
             */
            if (!checker_expr(state, array->args[1], NULL))
                return NULL;

            if (type_is_invalid(array->args[1]->type))
                return type_get_invalid();

            if (!checker_eval_integer(state, array->args[1], &count))
                return NULL;

            return checker_resolve_array(state, expr->span, type, count);

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            if (!strukt->fields)
                return NULL;

            if (strukt->op != NULL)
                return NULL;

            for (i = 0; i < strukt->fields_count; i++) {
                INVARIANT(strukt->fields[i].name &&
                          strukt->fields[i].name_expr,
                          "Anonymous struct field was not validated by shaper");

                if (!strukt->fields[i].value)
                    return NULL;

                if (strukt->fields[i].tag != TOKEN_COLON) {
                    report_error(&expr->span,
                                 "Struct type must use ':' instead of '='");
                    return NULL;
                }

                for (j = 0; j < i; j++) {
                    if (strukt->fields[j].name == strukt->fields[i].name) {
                        report_error(&strukt->fields[i].name_expr->span,
                                     "Field '%pS' declared more than once",
                                     strukt->fields[i].name);
                        return NULL;
                    }
                }
            }

            scratch_begin(&scratch);
            for (i = 0; i < strukt->fields_count; i++) {
                type = checker_resolve_raw(state, strukt->fields[i].value);
                if (!type || type_is_invalid(type)) {
                    scratch_end(&scratch);
                    return NULL;
                }

                if (type_is_comptime(type) && !state->ct_depth) {
                    report_error(&strukt->fields[i].value->span,
                                 "Anonymous struct field '%pS' has compile-time type '%pT'",
                                 strukt->fields[i].name, type);
                    scratch_end(&scratch);
                    return NULL;
                }

                if (!type_is_sized(type)) {
                    report_error(&strukt->fields[i].value->span,
                                 "Anonymous struct field '%pS' has unsized type '%pT'",
                                 strukt->fields[i].name, type);
                    scratch_end(&scratch);
                    return NULL;
                }

                if (!checker_resolve_layout(state, type)) {
                    scratch_end(&scratch);
                    return NULL;
                }

                slot = scratch_append(&scratch, sizeof(struct struct_field));
                slot->name = strukt->fields[i].name;
                slot->name_expr = NULL;
                slot->type_expr = NULL;
                slot->type = type;
                slot->index = i;
            }

            type = type_get_struct(NULL, NULL, NULL,
                                   scratch_data(&scratch), strukt->fields_count);
            scratch_end(&scratch);

            if (!type_try_sizeof(type, NULL)) {
                report_error(&expr->span,
                             "Struct type is too large");
                return NULL;
            }
            return type;

        case EXPR_SIG:
            e_sig = EXPR_AS_SIG(expr);
            sig_decl = decl_make_sig(NULL, e_sig->block);
            decl_set_span(sig_decl, expr->span);

            sig_scope = scope_make(NULL, state->curr_scope->prefix,
                                   state->curr_scope, NULL);
            sig_scope->decl = sig_decl;
            type = type_get_sig(NULL, sig_scope);
            DECL_AS_SIG(sig_decl)->type = type;

            saved = state->curr_scope;
            state->curr_scope = sig_scope;
            ok = checker_register_sig(state, DECL_AS_SIG(sig_decl));
            state->curr_scope = saved;

            for (bind = sig_scope->head; bind != NULL; bind = bind->next) {
                if (!checker_resolve_binding(state, bind)) {
                    ok = false;
                }
            }

            return ok ? type : type_get_invalid();

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (!macro->macro) {
                macro->macro = checker_resolve_macro(state, macro->callee,
                                                     expr->span);
            }

            if (macro_is_invalid(macro->macro))
                return NULL;

            if (macro->macro->tag == MACRO_SCOPE) {
                bind = checker_macro_scope(state, macro,
                                           state->curr_scope);
                return bind
                     ? checker_binding_type(state, bind, expr->span)
                     : NULL;
            }

            if (macro->macro->tag == MACRO_TYPEOF) {
                if (macro->body || macro->args_count != 1) {
                    report_error(&expr->span,
                                 "Expected 1 argument and no block");
                    return NULL;
                }

                if (!shaper_expr(macro->args[0]))
                    return NULL;

                state->ct_depth++;
                ok = checker_expr_typed(state, macro->args[0], NULL,
                                        "@type_of argument");
                state->ct_depth--;

                return ok ? macro->args[0]->type : NULL;
            }

            report_error(&expr->span,
                         "Macro '@%pS' cannot be used as a type",
                         expr_path_leaf(macro->callee));
            return NULL;

        default:
            return NULL;
    }
}

static bool
checker_resolve_type(struct checker *state, struct expr *expr,
                     struct type **type_ptr)
{
    struct type *type;

    if (!type_ptr)
        return true;

    /*
     * An already resolved type supersedes its raw type expression
     */
    if (*type_ptr)
        return !type_is_invalid(*type_ptr);

    if (!expr)
        return true;

    type = checker_resolve_raw(state, expr);
    if (!type || type_is_invalid(type)) {
        *type_ptr = type_get_invalid();
        return false;
    }

    *type_ptr = type;
    return true;
}

static struct scope *
checker_eval_import(struct checker *state, struct scope *curr_scope,
                    struct expr *path, struct decl *decl)
{
    struct expr_access *access;
    struct expr_macro *macro;
    enum import_status status;
    struct symbol *segment;
    struct binding *bind, *test;
    struct scope *scope;
    struct modfile *file;
    const char *workdir;

    if (EXPR_IS_MACRO(path)) {
        macro = EXPR_AS_MACRO(path);
        bind = checker_macro_scope(state, macro, curr_scope);
        if (!bind) {
            if (macro->macro && !macro_is_invalid(macro->macro) &&
                macro->macro->tag != MACRO_SCOPE) {
                report_error(&path->span,
                             "Invalid expression in import path");
            }
            return NULL;
        }
        return bind->module ? bind->module->scope : NULL;
    }

    if (EXPR_IS_IDENT(path)) {
        segment = EXPR_AS_IDENT(path)->sym;

        /*
         * Look for the segment in the current scope and its parents,
         * skipping the stub binding pushed during registration
         */

        scope = curr_scope;
        bind = NULL;

        do {
            test = scope_lookup_local(scope, segment);
            if (test && test->decl != decl) {
                bind = test;
                break;
            }

            scope = scope->parent;
        } while (scope && scope != state->root_scope);

        /*
         * If we found a module already in scope, resolve it now
         */
        if (bind) {
            if (!checker_resolve_binding_span(state, bind, &path->span))
                return NULL;

            if (!checker_binding_visible(state, bind, path->span))
                return NULL;

            if (!bind_is_module(bind) || !bind->module) {
                if (!bind_is_valid(bind))
                    return NULL;

                report_error(&path->span,
                             "Symbol '%pS' is not a module",
                             segment);
                return NULL;
            }

            return bind->module->scope;
        }

        /*
         * If the lexical search did not find a matching local module,
         * call the modcache importer to search in the filesystem
         */

        workdir = curr_scope->file
                ? curr_scope->file->dir_path
                : state->cache->rootdir;

        status = modcache_import(state->cache, segment, workdir, &file);

        if (status == IMPORT_NOT_FOUND) {
            report_error(&path->span,
                         "Cannot find module '%pS' to import",
                         segment);
            return NULL;
        }

        if (status == IMPORT_ERROR) {
            /*
             * Errors should already have been displayed by the importer
             */
            return NULL;
        }

        if (!checker_register_file(state, file))
            return NULL;

        if (!checker_resolve_file(state, file))
            return NULL;

        return DECL_AS_MODULE(file->decl)->module.scope;
    }

    if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);

        /*
         * Evaluate the parent scope down the chain
         */
        scope = checker_eval_import(state, curr_scope, access->op, decl);
        if (!scope)
            return NULL;

        /*
         * Subsequent segments strictly walk the resolved module's scope,
         * without the possibility to call the importer
         */
        if (!checker_resolve_member_local(state, scope, access->field,
                                          path->span, &bind)) {
            if (!scope_lookup_local(scope, access->field)) {
                report_error(&path->span,
                             "Module '%pS' has no member named '%pS'",
                             scope->name, access->field);
            }
            return NULL;
        }

        if (!checker_resolve_binding_span(state, bind, &path->span))
            return NULL;

        if (!bind_is_module(bind) || !bind->module) {
            if (!bind_is_valid(bind))
                return NULL;

            report_error(&path->span,
                         "Symbol '%pS' is not a module",
                         access->field);
            return NULL;
        }

        return bind->module->scope;
    }

    report_error(&path->span,
                 "Invalid expression in import path");
    return NULL;
}

static bool
checker_resolve_import(struct checker *state, struct binding *bind)
{
    struct decl_import *import;
    struct expr *path;
    struct binding *orig_bind;
    bool comptime;

    INVARIANT(bind->local_decl &&
              DECL_IS_IMPORT(bind->local_decl),
              "Import binding has no local import declaration");

    import = DECL_AS_IMPORT(bind->local_decl);
    if (!import->resolved) {
        import->resolved = true;

        path = EXPR_IS_STRUCT(import->expr)
             ? EXPR_AS_STRUCT(import->expr)->op
             : import->expr;

        import->target_scope = checker_eval_import(state, bind->scope, path,
                                                   bind->local_decl);
    }

    if (!import->target_scope) {
        bind->kind = kind_get_invalid();
        return false;
    }

    /*
     * For simple imports we have no particular symbol to extract,
     * just bind the last module in the path
     */
    if (!bind->import_sym) {
        INVARIANT(import->target_scope->decl &&
                  DECL_IS_MODULE(import->target_scope->decl),
                  "Import target is not a module");

        bind->kind = kind_get_module();
        bind->module = &DECL_AS_MODULE(import->target_scope->decl)->module;
        bind->decl = import->target_scope->decl;
        if (bind->decl->bind && BIND_IS_COMPTIME(bind->decl->bind))
            BIND_SET_FLAG(bind, BIND_COMPTIME);
        // XXX: Check binding flags propagation
        BIND_CLEAR_FLAG(bind, BIND_SEALED);
        return true;
    }

    if (!checker_resolve_seal(state, bind->local_decl->span,
                              state->curr_scope, import->target_scope)) {
        bind->kind = kind_get_invalid();
        return false;
    }

    orig_bind = scope_lookup_local(import->target_scope, bind->import_sym);
    if (!orig_bind) {
        report_error(&bind->local_decl->span,
                     "Module '%pS' has no member named '%pS'",
                     import->target_scope->name, bind->import_sym);
        bind->kind = kind_get_invalid();
        return false;
    }

    if (!checker_resolve_binding_span(state, orig_bind,
                                      &bind->local_decl->span)) {
        bind->kind = kind_get_invalid();
        return false;
    }

    if (!checker_binding_visible(state, orig_bind, bind->local_decl->span)) {
        bind->kind = kind_get_invalid();
        return false;
    }

    bind->kind = orig_bind->kind;
    if (bind_is_module(orig_bind)) {
        bind->module = orig_bind->module;
    } else if (bind_is_attr(orig_bind)) {
        bind->attr = orig_bind->attr;
    } else if (bind_is_macro(orig_bind)) {
        bind->macro = orig_bind->macro;
    } else if (bind_has_type(orig_bind)) {
        bind->type = checker_binding_type(state, orig_bind,
                                          bind->local_decl->span);
        if (!bind->type) {
            bind->kind = kind_get_invalid();
            return false;
        }

        if (orig_bind->seal_type &&
            !checker_cmp(state, bind->type, orig_bind->seal_type)) {
            /*
             * If we are inside the module (access to type != seal_type),
             * propagate the sealing down the chain for other imports
             */
            bind->seal_type = orig_bind->seal_type;
        }
    } else {
        bind->kind = kind_get_invalid();
        return false;
    }

    bind->link_sym = orig_bind->link_sym;
    INVARIANT(orig_bind->decl,
              "Imported binding is missing its declaration");
    bind->decl = orig_bind->decl;

    comptime = BIND_IS_COMPTIME(bind);
    if (BIND_IS_SEALED(bind)) {
        bind->flags = orig_bind->flags;
        BIND_CLEAR_FLAG(bind, BIND_SEALED | BIND_EMIT);
    } else {
        bind->flags = orig_bind->flags;
        BIND_CLEAR_FLAG(bind, BIND_EMIT);
    }
    if (comptime)
        BIND_SET_FLAG(bind, BIND_COMPTIME);

    if (!bind_is_valid(bind)) {
        bind->kind = kind_get_invalid();
        return false;
    }

    return true;
}

static bool
checker_seal_module(struct checker *state, struct decl_module *mod)
{
    struct scope *scope, *sig_scope;
    struct binding *bind, *sig_bind;
    struct type *type, *sig_type;
    bool ok = true;

    scope = mod->module.scope;
    INVARIANT(mod->module.sig && TYPE_IS_SIG(mod->module.sig),
              "Module is missing a valid signature");
    sig_scope = mod->module.sig->sig.scope;

    /*
     * Mark all bindings in the module as sealed, then clear them as we go
     */
    for (bind = scope->head; bind != NULL; bind = bind->next) {
        BIND_SET_FLAG(bind, BIND_SEALED);
    }

    for (sig_bind = sig_scope->head; sig_bind != NULL; sig_bind = sig_bind->next) {
        bind = scope_lookup_local(scope, sig_bind->sym);

        if (!bind) {
            if (sig_scope->name) {
                report_error(&mod->decl.span,
                             "Module '%pS' is missing '%pS' required by signature '%pS'",
                             mod->decl.name, sig_bind->sym, sig_scope->name);
            } else {
                report_error(&mod->decl.span,
                             "Module '%pS' is missing '%pS' required by anonymous signature",
                             mod->decl.name, sig_bind->sym);
            }

            if (sig_bind->decl) {
                report_info(&sig_bind->decl->span,
                            "Symbol '%pS' is required by signature here",
                            sig_bind->sym);
            }
            ok = false;
            continue;
        }

        if (KIND_IS_INVALID(bind->kind) || KIND_IS_INVALID(sig_bind->kind)) {
            ok = false;
            continue;
        }

        if (!kind_same(bind->kind, sig_bind->kind)) {
            report_error(&bind->decl->span,
                         "Symbol '%pS' in module '%pS' has kind %pK, but signature expects %pK",
                         sig_bind->sym, mod->decl.name, bind->kind,
                         sig_bind->kind);

            if (sig_bind->decl) {
                report_info(&sig_bind->decl->span,
                            "Symbol '%pS' was declared in signature here",
                            sig_bind->sym);
            }
            ok = false;
            continue;
        }

        if (BIND_IS_MUTABLE(sig_bind) != BIND_IS_MUTABLE(bind)) {
            report_error(&bind->decl->span,
                         "Mutability mismatch for '%pS' in module '%pS', signature expects %s",
                         sig_bind->sym, mod->decl.name,
                         BIND_IS_MUTABLE(sig_bind) ? "mutable" : "immutable");

            if (sig_bind->decl) {
                report_info(&sig_bind->decl->span,
                            "Symbol '%pS' was declared in signature here",
                            sig_bind->sym);
            }
            ok = false;
        }

        if (BIND_IS_COMPTIME(sig_bind) != BIND_IS_COMPTIME(bind)) {
            report_error(&bind->decl->span,
                         "Comptime mismatch for '%pS' in module '%pS', signature expects %s",
                         sig_bind->sym, mod->decl.name,
                         BIND_IS_COMPTIME(sig_bind) ? "comptime" : "runtime");

            if (sig_bind->decl) {
                report_info(&sig_bind->decl->span,
                            "Symbol '%pS' was declared in signature here",
                            sig_bind->sym);
            }
            ok = false;
        }

        if (!bind_is_valid(sig_bind) || !bind_is_valid(bind)) {
            ok = false;
            continue;
        }

        if (bind_is_attr(bind)) {
            // TODO
            BIND_CLEAR_FLAG(bind, BIND_SEALED);
            continue;
        }

        if (bind_is_macro(bind)) {
            // TODO
            BIND_CLEAR_FLAG(bind, BIND_SEALED);
            continue;
        }

        if (bind_is_module(bind)) {
            type = bind->module->sig;
            sig_type = sig_bind->module->sig;
        } else {
            type = bind->type;
            sig_type = sig_bind->type;
        }

        if (SCOPE_IS_OPAQUE(sig_scope)) {
            sig_type = sig_rebind_type(sig_type, scope, sig_scope, false);
        }

        if (!checker_cmp(state, type, sig_type)) {
            report_error(&bind->decl->span,
                         "Type mismatch for '%pS' in module '%pS': got '%pT', but signature expects '%pT'",
                         sig_bind->sym, mod->decl.name, type, sig_type);

            if (sig_bind->decl) {
                report_info(&sig_bind->decl->span,
                            "Expected %pK declared in signature here",
                            bind->kind);
            }
            ok = false;
            continue;
        }

        /*
         * The module's binding matches the signature, unseal it
         */
        BIND_CLEAR_FLAG(bind, BIND_SEALED);

        if (bind_is_module(bind) || !SCOPE_IS_OPAQUE(sig_scope))
            continue;

        bind->seal_type = sig_rebind_type(sig_bind->type, scope, sig_scope, true);
    }

    return ok;
}

static bool
checker_resolve_module(struct checker *state, struct decl_module *mod)
{
    struct scope *scope, *sig_scope, *saved;
    struct binding *bind, *sig_bind;
    bool seal, ok = true;

    scope = mod->module.scope;
    saved = state->curr_scope;

    /*
     * Nested modules resolve their signature in their enclosing scope,
     * while file modules resolve their signature in the file's own scope
     */
    state->curr_scope = mod->decl.bind ? mod->decl.bind->scope : scope;

    if (mod->module.sig || mod->module.sig_expr) {
        if (!checker_resolve_type(state, mod->module.sig_expr,
                                  &mod->module.sig)) {
            ok = false;
        } else if (!TYPE_IS_SIG(mod->module.sig)) {
            report_error(&mod->decl.span,
                         "Expected signature type to seal module '%pS', but got '%pT'",
                         mod->decl.name, mod->module.sig);
            mod->module.sig = type_get_invalid();
            ok = false;
        }
        seal = ok;
    } else {
        /*
         * Unsealed modules have an implicit signature that exports
         * all of their members
         */
        mod->module.sig = type_get_sig(NULL, scope);
        seal = false;
    }

    if (seal) {
        sig_scope = mod->module.sig->sig.scope;
        ok = sig_forward_types(scope, sig_scope);

        /*
         * Pre-seal non-exported bindings and opaque seal types before
         * resolving imports so circular imports cannot bypass sealing
         */
        for (bind = scope->head; bind != NULL; bind = bind->next) {
            sig_bind = scope_lookup_local(sig_scope, bind->sym);
            if (!sig_bind) {
                BIND_SET_FLAG(bind, BIND_SEALED);
            } else if (kind_same(bind->kind, sig_bind->kind) &&
                       bind_has_type(sig_bind) &&
                       sig_bind->resolve == RESOLVE_DONE &&
                       bind_is_valid(sig_bind)) {
                bind->seal_type = sig_rebind_type(sig_bind->type, scope,
                                                  sig_scope, true);
            }
        }
    }

    for (bind = scope->head; bind != NULL; bind = bind->next) {
        if (!checker_resolve_binding(state, bind)) {
            ok = false;
        }
    }

    if (seal && !checker_seal_module(state, mod)) {
         ok = false;
    }

    state->curr_scope = saved;
    return ok;
}

static bool
checker_resolve_binding_span(struct checker *state, struct binding *bind,
                             const struct span *span)
{
    struct decl_proc *proc;
    struct decl_macro *macro;
    struct decl_struct *strukt;
    struct decl_attr *d_attr;
    struct decl_type *d_type;
    struct decl_module *mod;
    struct decl_var *var;
    struct type *type, **slot;
    struct scratch_frame scratch;
    struct param *ptr, *rest_arg;
    struct scope *saved, *scope;
    struct binding *inner, **deps;
    size_t i, j, count;
    size_t saved_ct_depth;
    struct attr_list *comptime = NULL;
    bool ok = true;

    if (bind->resolve == RESOLVE_DONE)
        return true;

    if (bind->resolve == RESOLVE_PENDING) {
        /*
         * Bindings whose identity is already established may be referenced
         * recursively while their body is still being resolved
         */
        if ((bind_has_type(bind) && bind->type) ||
            (bind_is_module(bind) && bind->module))
            return true;

        INVARIANT(bind->local_decl,
                  "Non-builtin binding is missing its local declaration");
        report_error(span ? span : &bind->local_decl->span,
                     "Cyclic definition involving symbol '%pS'",
                     bind->sym);

        report_info(&bind->local_decl->span,
                    "Symbol '%pS' was originally declared here",
                    bind->sym);

        bind->kind = kind_get_invalid();
        bind->resolve = RESOLVE_DONE;
        return false;
    }

    saved = state->curr_scope;
    state->curr_scope = bind->scope;
    saved_ct_depth = state->ct_depth;
    state->ct_depth = 0;

    /*
     * Mark binding as pending to prevent cyclical definitions
     */
    bind->resolve = RESOLVE_PENDING;

    switch (bind->local_decl->tag) {
        case DECL_TYPE:
            d_type = DECL_AS_TYPE(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "type declarations", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;
            if (!d_type->type && !d_type->type_expr) {
                bind->type = type_get_opaque(NULL, bind);
                if (comptime)
                    bind->type->traits |= TRAIT_COMPTIME;
                break;
            }

            /*
             * If this type declaration was forwarded from a signature,
             * rebind any opaque signature types in it to this module's scope
             */
            if (bind->decl->bind && bind->decl->bind != bind) {
                scratch_begin(&scratch);
                count = sig_collect_unresolved(&scratch,
                                                    bind->decl->bind->type,
                                                    bind->scope,
                                                    bind->decl->bind->scope);
                deps = scratch_data(&scratch);
                for (i = 0; i < count; i++) {
                    if (!checker_resolve_binding(state, deps[i])) {
                        ok = false;
                    }
                }
                scratch_end(&scratch);

                bind->type = sig_rebind_type(bind->decl->bind->type,
                                             bind->scope,
                                             bind->decl->bind->scope,
                                             false);
                break;
            }

            if (!checker_resolve_type(state, d_type->type_expr, &d_type->type)) {
                ok = false;
            } else if (TYPE_IS_SIG(d_type->type)) {
                report_error(&bind->decl->span,
                             "Cannot alias type '%pS' to '%pT'",
                             bind->sym, d_type->type);
                ok = false;
                d_type->type = type_get_invalid();
            }

            bind->type = d_type->type;
            break;

        case DECL_STRUCT:
            strukt = DECL_AS_STRUCT(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "struct declarations", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;
            if (!strukt->fields) {
                ok = false;
                bind->type = type_get_invalid();
                break;
            }

            if (!bind->type) {
                if (!strukt->type) {
                    strukt->type = type_get_struct(NULL, bind->decl,
                                                   strukt->decl.name,
                                                   strukt->fields,
                                                   strukt->fields_count);
                }
                bind->type = strukt->type;
            }
            if (comptime && !type_is_invalid(bind->type))
                bind->type->traits |= TRAIT_COMPTIME;

            type = bind->type;

            for (i = 0; i < type->strukt.fields_count; i++) {
                INVARIANT(type->strukt.fields[i].name,
                          "Struct field name was not validated by shaper");

                for (j = 0; j < i; j++) {
                    if (type->strukt.fields[j].name == type->strukt.fields[i].name) {
                        report_error(&bind->decl->span,
                                     "Field '%pS' declared more than once in struct '%pS'",
                                     type->strukt.fields[i].name, bind->sym);
                        ok = false;
                        break;
                    }
                }

                if (!type->strukt.fields[i].type_expr) {
                    ok = false;
                    type->strukt.fields[i].type = type_get_invalid();
                    continue;
                }

                if (!checker_resolve_type(state, type->strukt.fields[i].type_expr,
                                          &type->strukt.fields[i].type)) {
                    ok = false;
                } else if (!state->ct_depth &&
                           type_is_comptime(type->strukt.fields[i].type)) {
                    report_error(&bind->decl->span,
                                 "Struct field '%pS' has compile-time type '%pT'",
                                 type->strukt.fields[i].name,
                                 type->strukt.fields[i].type);
                    ok = false;
                    type->strukt.fields[i].type = type_get_invalid();
                } else if (!type_is_sized(type->strukt.fields[i].type)) {
                    report_error(&bind->decl->span,
                                 "Struct field '%pS' has unsized type '%pT'",
                                 type->strukt.fields[i].name,
                                 type->strukt.fields[i].type);
                    ok = false;
                    type->strukt.fields[i].type = type_get_invalid();
                }
            }

            for (i = 0; i < type->strukt.fields_count; i++) {
                if (type_is_invalid(type->strukt.fields[i].type))
                    continue;

                if (!checker_resolve_layout(state, type->strukt.fields[i].type)) {
                    ok = false;
                    type->strukt.fields[i].type = type_get_invalid();
                }
            }

            type_refresh_traits(type);
            if (comptime)
                type->traits |= TRAIT_COMPTIME;

            if (ok && !type_try_sizeof(type, NULL)) {
                report_error(&bind->decl->span,
                             "Struct type is too large");
                ok = false;
            }

            if (!ok) {
                bind->type = type_get_invalid();
            }
            break;

        case DECL_PROC:
            proc = DECL_AS_PROC(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "procedures", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;

            INVARIANT(proc->args_count == 0 || proc->args,
                      "Procedure parameters were not lowered by shaper");

            if (!checker_resolve_type(state, proc->out_expr, &proc->out)) {
                ok = false;
            } else if (!state->ct_depth && type_is_comptime(proc->out)) {
                report_error(&proc->decl.span,
                             "Procedure '%pS' has compile-time return type '%pT'",
                             proc->decl.name, proc->out);
                ok = false;
                proc->out = type_get_invalid();
            } else if (!type_is_sized(proc->out)) {
                report_error(&proc->decl.span,
                             "Procedure '%pS' has unsized return type '%pT'",
                             proc->decl.name, proc->out);
                ok = false;
                proc->out = type_get_invalid();
            }

            if (!checker_check_params(state, bind->decl, "procedure",
                                      "procedure parameters", proc->args,
                                      proc->args_count, NULL, NULL)) {
                ok = false;
            }

            for (i = 0; i < proc->args_count; i++) {
                ptr = &proc->args[i];
                if (ptr->type && type_is_invalid(ptr->type))
                    continue;

                if (!checker_resolve_type(state, ptr->type_expr, &ptr->type)) {
                    ok = false;
                } else if (!state->ct_depth && type_is_comptime(ptr->type)) {
                    report_error(&proc->decl.span,
                                 "Parameter '%pS' has compile-time type '%pT'",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                } else if (!type_is_sized(ptr->type)) {
                    report_error(&proc->decl.span,
                                 "Parameter '%pS' has unsized type '%pT', consider using a pointer instead",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                }
            }

            if (ok) {
                scratch_begin(&scratch);
                for (i = 0; i < proc->args_count; i++) {
                    slot = scratch_append(&scratch, sizeof(struct type *));
                    *slot = proc->args[i].type;
                }
                bind->type = type_get_proc(NULL, proc->out,
                                           scratch_data(&scratch), proc->args_count);
                scratch_end(&scratch);

                if (!checker_register_link(state, bind))
                    ok = false;
            } else {
                bind->type = type_get_invalid();
            }
            break;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "modules", NULL)) {
                ok = false;
            }
            checker_set_comptime(bind, NULL);
            state->ct_depth = 0;
            if (!checker_resolve_module(state, mod)) {
                ok = false;
            }
            break;

        case DECL_SIG:
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "signatures", NULL)) {
                ok = false;
            }
            checker_set_comptime(bind, NULL);
            state->ct_depth = 0;
            scope = bind->type->sig.scope;
            for (inner = scope->head; inner != NULL; inner = inner->next) {
                if (!checker_resolve_binding(state, inner)) {
                    ok = false;
                }
            }
            break;

        case DECL_IMPORT:
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "imports", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;
            if (!checker_resolve_import(state, bind)) {
                ok = false;
            }
            break;

        case DECL_ATTR:
            d_attr = DECL_AS_ATTR(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "attributes", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;
            if (!checker_check_params(state, bind->decl, "attribute",
                                      "attribute parameters", d_attr->args,
                                      d_attr->args_count, NULL, &rest_arg)) {
                ok = false;
            }

            for (i = 0; i < d_attr->args_count; i++) {
                ptr = &d_attr->args[i];
                if (ptr->type && type_is_invalid(ptr->type))
                    continue;

                if (!ptr->type_expr && !ptr->type) {
                    if (ptr == rest_arg)
                        ptr->type = type_get_slice(NULL, type_get_expr(NULL));
                    else
                        ptr->type = type_get_expr(NULL);
                } else if (!checker_resolve_type(state, ptr->type_expr, &ptr->type)) {
                    ok = false;
                } else if (ptr == rest_arg &&
                           !(TYPE_IS_SLICE(ptr->type) &&
                             TYPE_IS_EXPR(ptr->type->slice.item))) {
                    report_error(&d_attr->decl.span,
                                 "'#rest' parameter '%pS' must have type '[expr]', but got '%pT'",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                } else if (!type_is_sized(ptr->type)) {
                    report_error(&d_attr->decl.span,
                                 "Parameter '%pS' has unsized type '%pT', consider using a pointer instead",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                }
            }
            break;

        case DECL_MACRO:
            macro = DECL_AS_MACRO(bind->decl);
            macro->macro.tag = MACRO_EXPAND;

            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "macros", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;

            /*
             * Macro signatures are compile-time interfaces, so aggregate
             * types with compile-time fields are valid parameter types
             */
            state->ct_depth++;

            if (!checker_resolve_type(state, macro->out_expr, &macro->out)) {
                ok = false;
            } else if (!type_is_sized(macro->out)) {
                report_error(&macro->decl.span,
                             "Macro '%pS' has unsized return type '%pT'",
                             macro->decl.name, macro->out);
                ok = false;
                macro->out = type_get_invalid();
            }

            INVARIANT(macro->args_count == 0 || macro->args,
                      "Macro parameters were not lowered by shaper");

            if (!checker_check_params(state, bind->decl, "macro",
                                      "macro parameters",
                                      macro->args, macro->args_count,
                                      &macro->body_arg, &macro->rest_arg)) {
                ok = false;
            }

            for (i = 0; i < macro->args_count; i++) {
                ptr = &macro->args[i];
                if (ptr->type && type_is_invalid(ptr->type))
                    continue;

                if (!ptr->type_expr && !ptr->type) {
                    if (ptr == macro->rest_arg)
                        ptr->type = type_get_slice(NULL, type_get_expr(NULL));
                    else
                        ptr->type = type_get_expr(NULL);
                } else if (!checker_resolve_type(state, ptr->type_expr, &ptr->type)) {
                    ok = false;
                } else if (ptr == macro->body_arg && !TYPE_IS_EXPR(ptr->type)) {
                    report_error(&macro->decl.span,
                                 "'#body' parameter '%pS' must have type 'expr', but got '%pT'",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                } else if (ptr == macro->rest_arg &&
                           !(TYPE_IS_SLICE(ptr->type) &&
                             TYPE_IS_EXPR(ptr->type->slice.item))) {
                    report_error(&macro->decl.span,
                                 "'#rest' parameter '%pS' must have type '[expr]', but got '%pT'",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                } else if (!type_is_sized(ptr->type)) {
                    report_error(&macro->decl.span,
                                 "Parameter '%pS' has unsized type '%pT', consider using a pointer instead",
                                 ptr->name, ptr->type);
                    ok = false;
                    ptr->type = type_get_invalid();
                }
            }

            state->ct_depth--;
            break;

        case DECL_VAR:
            var = DECL_AS_VAR(bind->decl);
            if (!checker_decl_attrs(state, bind->local_decl->attrs,
                                    "variables", &comptime)) {
                ok = false;
            }
            checker_set_comptime(bind, comptime);
            state->ct_depth = comptime ? 1 : 0;

            if (!var->type && !var->type_expr) {
                report_error(&var->decl.span,
                             "Global variable '%pS' requires explicit type annotation",
                             var->decl.name);
                var->type = type_get_invalid();
                ok = false;
            } else {
                /*
                 * Global variables require explicit annotation, otherwise the
                 * inference of the value type would need eager validation
                 */
                if (!checker_resolve_type(state, var->type_expr, &var->type)) {
                    ok = false;
                } else if (!state->ct_depth && type_is_comptime(var->type)) {
                    report_error(&var->decl.span,
                                 "Global variable '%pS' has compile-time type '%pT'",
                                 var->decl.name, var->type);
                    ok = false;
                    var->type = type_get_invalid();
                } else if (!type_is_sized(var->type)) {
                    report_error(&var->decl.span,
                                 "Global variable '%pS' has unsized type '%pT'",
                                 var->decl.name, var->type);
                    ok = false;
                    var->type = type_get_invalid();
                }
            }

            bind->type = var->type;
            if (ok && !checker_register_link(state, bind))
                ok = false;
            break;

        default:
            IMPOSSIBLE("Unexpected declaration tag: %d",
                       bind->local_decl->tag);
    }

    state->ct_depth = saved_ct_depth;
    state->curr_scope = saved;

    bind->resolve = RESOLVE_DONE;
    return ok;
}

static bool
checker_resolve_binding(struct checker *state, struct binding *bind)
{
    return checker_resolve_binding_span(state, bind, NULL);
}

/*
 * Expressions
 */
static bool
checker_expr_coerce(struct checker *state, struct expr *expr,
                    struct type *target)
{
    struct expr_unop *unop;
    struct expr_binop *binop;
    struct expr_array *array;
    struct expr_index *index;
    struct expr_access *access;
    struct expr_struct *strukt;
    struct expr_macro *macro;
    struct type *type, *inner, *coerce;
    struct scratch_frame scratch;
    struct struct_field *slot;
    struct value val;
    size_t i;

    if (!expr->type || type_is_invalid(expr->type))
        return true;

    if (TYPE_IS_NEVER(expr->type))
        return true;

    if (target && type_is_invalid(target))
        target = NULL;

    if (target && type_is_untyped(target))
        return false;

    if (!type_is_untyped(expr->type))
        return !target || checker_cmp(state, expr->type, target);

    /*
     * Reject impossible coercion to non-integer type
     */
    if (TYPE_IS_ANY_INT(expr->type) && target && !type_is_integer(target))
        return false;

#define COERCE_PROPAGATE(child, target) \
    do { \
        if (!checker_expr_coerce(state, (child), (target))) { \
            if (type_is_invalid((child)->type)) \
                expr->type = type_get_invalid(); \
            return false; \
        } \
    } while (false)

    switch (expr->tag) {
        case EXPR_LITERAL:
            if (!TYPE_IS_ANY_INT(expr->type))
                break;

            type = target ? target : type_get_int(NULL, 0);
            INVARIANT(expr->ctval.tag == VALUE_INTEGER);

            if (!value_fits_type(expr->ctval, type)) {
                report_error(&expr->span,
                             "Integer literal '%pV' out of range for '%pT'",
                             &expr->ctval, type);
                expr->type = type_get_invalid();
                return false;
            }
            expr->type = type;
            break;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);

            if (unop->unop == UNOP_NEG && EXPR_IS_LITERAL(unop->op) &&
                TYPE_IS_ANY_INT(expr->type)) {
                type = target ? target : type_get_int(NULL, 0);
                val = value_negate(unop->op->ctval);

                if (!value_fits_type(val, type)) {
                    report_error(&expr->span,
                                 "Integer literal '%pV' out of range for '%pT'",
                                 &val, type);
                    expr->type = type_get_invalid();
                    return false;
                }

                unop->op->type = type;
                expr->type = type;
                break;
            }

            type = target;
            if (target && unop->unop == UNOP_ADDROF) {
                if (!TYPE_IS_PTR(target))
                    break;
                type = target->pointer;
            } else if (target && unop->unop == UNOP_DEREF) {
                type = type_get_ptr(NULL, target);
            }

            COERCE_PROPAGATE(unop->op, type);

            if (TYPE_IS_ANY_INT(expr->type)) {
                expr->type = target ? target : type_get_int(NULL, 0);
            } else if (unop->unop == UNOP_ADDROF) {
                expr->type = type_get_ptr(NULL, unop->op->type);
            } else if (unop->unop == UNOP_DEREF) {
                expr->type = unop->op->type->pointer;
            }
            break;

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (TYPE_IS_ANY_INT(expr->type)) {
                COERCE_PROPAGATE(binop->op_lhs, target);
                COERCE_PROPAGATE(binop->op_rhs, target);
                expr->type = target ? target : type_get_int(NULL, 0);
            }
            break;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);

            type = NULL;
            if (target) {
                if (!TYPE_IS_ARRAY(target))
                    break;
                if (target->array.count != array->args_count)
                    break;
                type = target->array.item;
            }

            for (i = 0; i < array->args_count; i++) {
                COERCE_PROPAGATE(array->args[i], type);
            }

            type = array->args[0]->type;
            for (i = 1; i < array->args_count && TYPE_IS_NEVER(type); i++) {
                type = array->args[i]->type;
            }
            type = checker_resolve_array(state, expr->span, type,
                                         array->args_count);
            if (!type) {
                expr->type = type_get_invalid();
                return false;
            }
            expr->type = type;
            break;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);

            type = NULL;
            if (target) {
                if (TYPE_IS_RANGE(index->index->type)) {
                    if (!TYPE_IS_SLICE(target))
                        break;
                    coerce = target->slice.item;
                } else {
                    coerce = target;
                }

                inner = index->op->type;
                if (TYPE_IS_ARRAY(inner)) {
                    type = type_get_array(NULL, coerce, inner->array.count);
                } else if (TYPE_IS_SLICE(inner)) {
                    type = type_get_slice(NULL, coerce);
                } else if (TYPE_IS_PTR(inner)) {
                    type = type_get_ptr(NULL, coerce);
                }
            }

            COERCE_PROPAGATE(index->op, type);

            if (TYPE_IS_ARRAY(index->op->type)) {
                inner = index->op->type->array.item;
            } else if (TYPE_IS_SLICE(index->op->type)) {
                inner = index->op->type->slice.item;
            } else {
                inner = index->op->type->pointer;
            }

            expr->type = TYPE_IS_RANGE(index->index->type)
                       ? type_get_slice(NULL, inner)
                       : inner;
            break;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);

            type = NULL;
            if (target && TYPE_IS_PTR(target) &&
                type_is_sized(target->pointer) && access->index == 0) {
                inner = access->op->type;
                while (TYPE_IS_PTR(inner))
                    inner = inner->pointer;

                if (TYPE_IS_SLICE(inner)) {
                    type = type_get_slice(NULL, target->pointer);
                    inner = access->op->type;
                    while (TYPE_IS_PTR(inner)) {
                        type = type_get_ptr(NULL, type);
                        inner = inner->pointer;
                    }
                }
            }

            COERCE_PROPAGATE(access->op, type);

            inner = access->op->type;
            while (TYPE_IS_PTR(inner))
                inner = inner->pointer;

            if (TYPE_IS_STRUCT(inner) &&
                access->index < inner->strukt.fields_count) {
                expr->type = inner->strukt.fields[access->index].type;
            } else if (TYPE_IS_SLICE(inner)) {
                expr->type = access->index == 0
                           ? type_get_ptr(NULL, inner->slice.item)
                           : type_get_int(NULL, 0);
            }
            break;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);

            /*
             * Only try to coerce anonymous structs
             */
            if (strukt->op != NULL)
                break;

            if (target) {
                if (!TYPE_IS_STRUCT(target) || target->strukt.decl != NULL)
                    break;

                if (target->strukt.fields_count != strukt->fields_count)
                    break;

                for (i = 0; i < strukt->fields_count; i++) {
                    if (!type_field_lookup(target, strukt->fields[i].name,
                                           NULL, NULL))
                        return false;
                }
            }

            for (i = 0; i < strukt->fields_count; i++) {
                coerce = NULL;
                if (target) {
                    type_field_lookup(target, strukt->fields[i].name,
                                      &coerce, NULL);
                }

                COERCE_PROPAGATE(strukt->fields[i].value, coerce);
            }

            if (target) {
                type = target;
            } else {
                scratch_begin(&scratch);
                for (i = 0; i < strukt->fields_count; i++) {
                    slot = scratch_append(&scratch, sizeof(struct struct_field));
                    slot->name  = strukt->fields[i].name;
                    slot->name_expr = NULL;
                    slot->type_expr = NULL;
                    slot->type  = strukt->fields[i].value->type;
                    slot->index = i;
                }
                type = type_get_struct(NULL, NULL, NULL,
                                       scratch_data(&scratch),
                                       strukt->fields_count);
                scratch_end(&scratch);
            }

            if (!type_try_sizeof(type, NULL)) {
                report_error(&expr->span,
                             "Struct type is too large");
                expr->type = type_get_invalid();
                return false;
            }
            expr->type = type;
            break;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);

            if (macro->expand) {
                COERCE_PROPAGATE(macro->expand, target);
                expr->type = macro->expand->type;
                break;
            }

            if (macro->expr.ctval.tag != VALUE_INVALID) {
                type = target ? target : type_get_int(NULL, 0);
                if (!value_fits_type(macro->expr.ctval, type)) {
                    report_error(&expr->span,
                                 "Constant value '%pV' out of range for '%pT'",
                                 &macro->expr.ctval, type);
                    expr->type = type_get_invalid();
                    return false;
                }
                expr->type = type;
                break;
            }

            if (macro_is_invalid(macro->macro)) {
                expr->type = type_get_invalid();
                return false;
            }

            if (macro->macro->tag == MACRO_SLICE) {
                inner = macro->args[0]->type;
                if (TYPE_IS_PTR(inner)) {
                    inner = inner->pointer;
                }

                if (!TYPE_IS_ARRAY(inner))
                    break;

                type = NULL;
                if (target) {
                    if (!TYPE_IS_SLICE(target))
                        break;
                    type = target->slice.item;
                }

                coerce = type
                       ? type_get_array(NULL, type, inner->array.count)
                       : NULL;
                if (coerce && TYPE_IS_PTR(macro->args[0]->type)) {
                    coerce = type_get_ptr(NULL, coerce);
                }

                COERCE_PROPAGATE(macro->args[0], coerce);

                inner = macro->args[0]->type;
                if (TYPE_IS_PTR(inner))
                    inner = inner->pointer;

                expr->type = target
                           ? target
                           : type_get_slice(NULL, inner->array.item);
            } else if (macro->macro->tag == MACRO_ZERO ||
                       macro->macro->tag == MACRO_UNDEF) {
                if (!TYPE_IS_ANY(expr->type))
                    break;

                if (!target)
                    return false;

                if (!checker_resolve_sized(state, expr->span, target)) {
                    expr->type = type_get_invalid();
                    return false;
                }

                if (!type_is_inhabited(target)) {
                    report_error(&expr->span,
                                 "Cannot initialize uninhabited type '%pT'",
                                 target);
                    expr->type = type_get_invalid();
                    return false;
                }

                if (type_is_inhabited(target) && !type_is_trivial(target)) {
                    report_error(&expr->span,
                                 "Type '%pT' cannot be initialized with '@%pS'",
                                 target, expr_path_leaf(macro->callee));
                    expr->type = type_get_invalid();
                    return false;
                }

                expr->type = target;
                return true;
            } else if (macro->macro->tag == MACRO_FILL) {
                if (TYPE_IS_ANY(expr->type)) {
                    if (!target || !TYPE_IS_ARRAY(target))
                        return false;

                    COERCE_PROPAGATE(macro->args[0], target->array.item);
                    type = checker_resolve_array(state, expr->span,
                                                 macro->args[0]->type,
                                                 target->array.count);
                    if (!type) {
                        expr->type = type_get_invalid();
                        return false;
                    }
                    if (type_is_inhabited(type) && !type_is_trivial(type)) {
                        report_error(&expr->span,
                                     "Type '%pT' cannot be initialized with '@%pS'",
                                     type, expr_path_leaf(macro->callee));
                        expr->type = type_get_invalid();
                        return false;
                    }
                    expr->type = type;
                    return true;
                }

                if (!TYPE_IS_ARRAY(expr->type))
                    break;

                type = NULL;
                if (target) {
                    if (!TYPE_IS_ARRAY(target) ||
                        target->array.count != expr->type->array.count) {
                        return false;
                    }
                    type = target->array.item;
                }

                COERCE_PROPAGATE(macro->args[0], type);

                type = checker_resolve_array(state, expr->span,
                                             macro->args[0]->type,
                                             expr->type->array.count);
                if (!type) {
                    expr->type = type_get_invalid();
                    return false;
                }
                if (type_is_inhabited(type) && !type_is_trivial(type)) {
                    report_error(&expr->span,
                                 "Type '%pT' cannot be initialized with '@%pS'",
                                 type, expr_path_leaf(macro->callee));
                    expr->type = type_get_invalid();
                    return false;
                }
                expr->type = type;
                return true;
            } else if (TYPE_IS_ANY_INT(expr->type)) {
                type = target ? target : type_get_int(NULL, 0);
                expr->type = type;
            }
            break;

        default:
            // XXX: Implement all expr checks
            INVARIANT(!TYPE_IS_ANY_INT(expr->type) && !TYPE_IS_ANY(expr->type),
                      "Expected concrete expression type");
            break;
    }

#undef COERCE_PROPAGATE

    return !target || checker_cmp(state, expr->type, target);
}

static bool
checker_expr_infer(struct checker *state, struct expr *expr,
                   struct type *target, const char *what)
{
    if (checker_expr_coerce(state, expr, target))
        return true;

    if (what && !type_is_invalid(expr->type)) {
        report_error(&expr->span,
                     "Cannot infer type of %s",
                     what);
        expr->type = type_get_invalid();
    }
    return false;
}

static bool
checker_expr_typed(struct checker *state, struct expr *expr,
                   struct type *target, const char *what)
{
    if (!checker_expr(state, expr, target)) {
        expr->type = type_get_invalid();
        return false;
    }

    return type_is_invalid(expr->type)
        || checker_expr_infer(state, expr, target, what);
}

static bool
checker_expr_literal(struct checker *state, struct expr *expr)
{
    switch (expr->ctval.tag) {
        case VALUE_INTEGER:
            expr->type = type_get_any_int();
            break;

        case VALUE_STRING:
            expr->type = type_get_ptr(NULL, type_get_uint(NULL, 8));
            break;

        case VALUE_BOOL:
            expr->type = type_get_bool(NULL);
            break;

        case VALUE_EXPR:
            expr->type = type_get_expr(NULL);
            break;

        case VALUE_DECL:
            expr->type = type_get_decl(NULL);
            break;

        default:
            IMPOSSIBLE("Unexpected constant value tag: %d", expr->ctval.tag);
    }

    return true;
}

static bool
checker_expr_ident(struct checker *state, struct expr_ident *expr)
{
    struct binding *bind;
    struct type *type;
    size_t i;

    if (expr->sym == symbol_underscore) {
        report_error(&expr->expr.span,
                     "Identifier '_' cannot be used as a value");
        expr->expr.type = type_get_invalid();
        return false;
    }

    for (i = state->locals_count; i > state->locals_base; i--) {
        if (state->locals[i - 1].sym == expr->sym) {
            expr->expr.type = state->locals[i - 1].type;
            expr->slot = state->locals[i - 1].slot;
            expr->mutable = state->locals[i - 1].mutable;
            return true;
        }
    }

    bind = expr->bind;
    if (!bind)
        bind = scope_lookup(state->curr_scope, expr->sym);

    if (!bind) {
        report_error(&expr->expr.span,
                     "Undefined variable '%pS'",
                     expr->sym);
        expr->expr.type = type_get_invalid();
        return false;
    }

    type = checker_binding_type(state, bind, expr->expr.span);
    if (!checker_binding_visible(state, bind, expr->expr.span)) {
        expr->expr.type = type_get_invalid();
        return false;
    }
    if (!type) {
        if (!bind_is_value(bind) && !bind_is_module(bind)
                && !KIND_IS_INVALID(bind->kind)) {
            report_error(&expr->expr.span,
                         "Symbol '%pS' has kind %pK, which cannot be used as a value",
                         expr->sym, bind->kind);
        }
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (bind_is_type(bind)) {
        report_error(&expr->expr.span,
                     "Type '%pS' cannot be used as a value",
                     expr->sym);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_validate_value_binding(state, bind, &expr->expr.span)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = type;
    expr->bind = bind;
    expr->mutable = BIND_IS_MUTABLE(bind);
    return true;
}

static bool
checker_expr_discard(struct checker *state, struct expr_binop *expr)
{
    struct expr *op_lhs;

    if (!checker_expr_attrs(state, expr->op_lhs->attrs, "expressions",
                            NULL, NULL)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->binop != BINOP_SET) {
        report_error(&expr->expr.span,
                     "Only simple assignment is allowed on '_'");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_expr_typed(state, expr->op_rhs, NULL,
                            "discarded expression")) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!state->ct_depth &&
        !type_is_invalid(expr->op_rhs->type) &&
        type_is_comptime(expr->op_rhs->type)) {
        report_error(&expr->op_rhs->span,
                     "Cannot discard compile-time type '%pT'",
                     expr->op_rhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!type_is_invalid(expr->op_rhs->type) &&
        !type_is_sized(expr->op_rhs->type)) {
        report_error(&expr->op_rhs->span,
                     "Cannot discard unsized type '%pT'",
                     expr->op_rhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->op_lhs->type = expr->op_rhs->type;
    op_lhs = expr_expand(expr->op_lhs);
    if (op_lhs != expr->op_lhs)
        op_lhs->type = expr->op_rhs->type;
    expr->expr.type = TYPE_IS_NEVER(expr->op_rhs->type)
                    ? type_get_never(NULL)
                    : type_get_void(NULL);
    return true;
}

static bool
checker_expr_assign(struct checker *state, struct expr_binop *expr)
{
    if (!checker_expr(state, expr->op_lhs, NULL))
        return false;

    if (!checker_expr(state, expr->op_rhs, expr->op_lhs->type))
        return false;

    if (type_is_invalid(expr->op_lhs->type) ||
        type_is_invalid(expr->op_rhs->type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (!checker_cmp(state, expr->op_lhs->type, expr->op_rhs->type) &&
        !checker_expr_coerce(state, expr->op_rhs, expr->op_lhs->type)) {
        if (type_is_invalid(expr->op_rhs->type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }
        if (!type_is_untyped(expr->op_lhs->type) ||
            !checker_expr_coerce(state, expr->op_lhs, expr->op_rhs->type)) {
            if (!type_is_invalid(expr->op_lhs->type)) {
                report_error(&expr->expr.span,
                             "Cannot apply binary operator to '%pT' and '%pT'",
                             expr->op_lhs->type, expr->op_rhs->type);
            }
            expr->expr.type = type_get_invalid();
            return false;
        }
    }

    if (!expr_is_lvalue(expr->op_lhs)) {
        report_error(&expr->expr.span,
                     "Assignments require a lvalue left operand");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!expr_is_mutable(expr->op_lhs)) {
        report_error(&expr->expr.span,
                     "Assignments require a mutable left operand");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!type_is_untyped(expr->op_lhs->type) &&
        !type_is_sized(expr->op_lhs->type)) {
        report_error(&expr->expr.span,
                     "Assignments disallowed on unsized type '%pT'",
                     expr->op_lhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->binop != BINOP_SET && !type_is_integer(expr->op_lhs->type)) {
        report_error(&expr->expr.span,
                     "Operator requires integer type, but got '%pT'",
                     expr->op_lhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_expr_infer(state, expr->op_lhs, NULL, "left operand") ||
        !checker_expr_infer(state, expr->op_rhs, NULL, "right operand")) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = TYPE_IS_NEVER(expr->op_lhs->type) || TYPE_IS_NEVER(expr->op_rhs->type)
                    ? type_get_never(NULL)
                    : type_get_void(NULL);
    return true;
}

static bool
checker_expr_binop(struct checker *state, struct expr_binop *expr,
                   struct type *target)
{
    struct expr *op_lhs;
    struct type *lhs_target, *rhs_target, *op_type;
    enum eval_status status;

    if (expr->binop == BINOP_COLON) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->binop == BINOP_ARROW) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    op_lhs = expr_expand(expr->op_lhs);
    if (EXPR_IS_IDENT(op_lhs) &&
        EXPR_AS_IDENT(op_lhs)->sym == symbol_underscore) {
        return checker_expr_discard(state, expr);
    }

    if (expr->binop >= BINOP_SET && expr->binop <= BINOP_MOD_SET) {
        return checker_expr_assign(state, expr);
    }

    lhs_target = NULL;
    if (expr->binop == BINOP_RANGE) {
        lhs_target = type_get_int(NULL, 0);
    } else if (expr->binop == BINOP_BOOL_OR || expr->binop == BINOP_BOOL_AND) {
        lhs_target = type_get_bool(NULL);
    } else if (expr->binop >= BINOP_OR && expr->binop <= BINOP_MOD &&
               target && type_is_integer(target)) {
        lhs_target = target;
    }

    if (!checker_expr(state, expr->op_lhs, lhs_target))
        return false;

    rhs_target = lhs_target ? lhs_target : expr->op_lhs->type;
    if (!checker_expr(state, expr->op_rhs, rhs_target))
        return false;

    if (type_is_invalid(expr->op_lhs->type) ||
        type_is_invalid(expr->op_rhs->type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    /*
     * Try to coerce the operands into each other
     */
    if (!checker_cmp(state, expr->op_lhs->type, expr->op_rhs->type)) {
        if (!checker_expr_coerce(state, expr->op_rhs, expr->op_lhs->type)) {
            if (type_is_invalid(expr->op_rhs->type)) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!checker_expr_coerce(state, expr->op_lhs, expr->op_rhs->type)) {
                if (!type_is_invalid(expr->op_lhs->type)) {
                    report_error(&expr->expr.span,
                                 "Cannot apply binary operator to '%pT' and '%pT'",
                                 expr->op_lhs->type, expr->op_rhs->type);
                }
                expr->expr.type = type_get_invalid();
                return false;
            }
        }
    }

    op_type = TYPE_IS_NEVER(expr->op_lhs->type)
            ? expr->op_rhs->type
            : expr->op_lhs->type;

    if (TYPE_IS_NEVER(op_type)) {
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    switch (expr->binop) {
        case BINOP_RANGE:
            if (!TYPE_IS_ANY_INT(op_type) &&
                !checker_cmp(state, op_type, type_get_int(NULL, 0))) {
                report_error(&expr->expr.span,
                             "Range start and end require 'int' values, but got '%pT'",
                             op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_range(NULL);
            break;

        case BINOP_BOOL_OR:
        case BINOP_BOOL_AND:
            if (!TYPE_IS_BOOL(op_type)) {
                report_error(&expr->expr.span,
                             "Logical operators require 'bool' operands, but got '%pT'",
                             op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_bool(NULL);
            break;

        case BINOP_EQ:
        case BINOP_NOTEQ:
            if (!type_is_scalar(op_type)) {
                report_error(&expr->expr.span,
                             "Equality operator requires scalar type, but got '%pT'",
                             op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_bool(NULL);
            break;

        case BINOP_GT:
        case BINOP_GTEQ:
        case BINOP_LT:
        case BINOP_LTEQ:
            if (!type_is_ordered(op_type)) {
                report_error(&expr->expr.span,
                             "Comparison operator requires ordered type, but got '%pT'",
                             op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_bool(NULL);
            break;

        default:
            if (!type_is_integer(op_type)) {
                report_error(&expr->expr.span,
                             "Operator requires integer type, but got '%pT'",
                             op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = op_type;
            break;
    }

    if (TYPE_IS_NEVER(expr->op_lhs->type) ||
        (expr->binop != BINOP_BOOL_AND && expr->binop != BINOP_BOOL_OR &&
         TYPE_IS_NEVER(expr->op_rhs->type))) {
        expr->expr.type = type_get_never(NULL);
    }

    /*
     * A comparison between two untyped operands is itself a compile-time
     * constant, so try to fold before collapsing to the default type
     */
    if (expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ &&
        TYPE_IS_ANY_INT(expr->op_lhs->type) &&
        TYPE_IS_ANY_INT(expr->op_rhs->type)) {
        status = eval_cache_value(&state->eval, &expr->expr, false);
        switch (status) {
            case EVAL_OK:
                return true;

            case EVAL_NOT_CONST:
                break;

            case EVAL_ERROR:
                expr->expr.type = type_get_invalid();
                return false;

            default:
                IMPOSSIBLE("Unexpected evaluation status: %d", status);
        }
    }

    /*
     * When the result is a concrete type we need to make sure
     * there are no lingering untyped sub-expressions
     */
    if (!TYPE_IS_ANY_INT(expr->expr.type)) {
        op_type = expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ
                ? NULL
                : lhs_target;
        if (!checker_expr_infer(state, expr->op_lhs, op_type, "left operand") ||
            !checker_expr_infer(state, expr->op_rhs, op_type, "right operand")) {
            expr->expr.type = type_get_invalid();
            return false;
        }
    }

    return true;
}

static bool
checker_expr_unop(struct checker *state, struct expr_unop *expr,
                  struct type *target)
{
    struct type *op_target;

    op_target = NULL;
    if (target) {
        switch (expr->unop) {
            case UNOP_ADDROF:
                if (TYPE_IS_PTR(target))
                    op_target = target->pointer;
                break;

            case UNOP_DEREF:
                op_target = type_get_ptr(NULL, target);
                break;

            case UNOP_NEG:
                if (type_is_integer(target))
                    op_target = target;
                break;

            case UNOP_NOT:
                if (TYPE_IS_BOOL(target) || type_is_integer(target))
                    op_target = target;
                break;

            default:
                break;
        }
    }

    if (!checker_expr(state, expr->op, op_target))
        return false;

    if (expr->unop == UNOP_ADDROF) {
        if (!expr_is_mem(expr->op)) {
            report_error(&expr->expr.span,
                         "Address-of operator requires a memory location");
            return false;
        }

        if (TYPE_IS_SIG(expr->op->type)) {
            report_error(&expr->expr.span,
                         "Address-of module is not implemented yet");
            return false;
        }
    }

    if (type_is_invalid(expr->op->type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_NEVER(expr->op->type)) {
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    switch (expr->unop) {
        case UNOP_DEREF:
            if (!TYPE_IS_PTR(expr->op->type)) {
                report_error(&expr->expr.span,
                             "Cannot dereference non-pointer type '%pT'",
                             expr->op->type);
                return false;
            }

            if (!TYPE_IS_PROC(expr->op->type->pointer) &&
                !checker_check_pointer(state, expr->expr.span,
                                       expr->op->type->pointer,
                                       "dereference")) {
                expr->expr.type = type_get_invalid();
                return false;
            }

            expr->expr.type = expr->op->type->pointer;
            break;

        case UNOP_ADDROF:
            expr->expr.type = type_get_ptr(NULL, expr->op->type);
            break;

        case UNOP_NOT:
            if (!TYPE_IS_BOOL(expr->op->type) &&
                !type_is_integer(expr->op->type)) {
                report_error(&expr->expr.span,
                             "Expected 'bool' or integer type, but got '%pT'",
                             expr->op->type);
                return false;
            }

            expr->expr.type = expr->op->type;
            break;

        case UNOP_NEG:
            if (!type_is_integer(expr->op->type)) {
                report_error(&expr->expr.span,
                             "Expected integer type, but got '%pT'",
                             expr->op->type);
                return false;
            }

            expr->expr.type = expr->op->type;
            break;

        default:
            IMPOSSIBLE("Unexpected unary operator: %d", expr->unop);
    }

    return true;
}

static bool
checker_expr_call(struct checker *state, struct expr_call *expr)
{
    struct expr *callee;
    struct binding *bind;
    struct type *proc;
    size_t i;
    bool diverges;

    if (!checker_expr_typed(state, expr->op, NULL,
                            "callee expression"))
        return false;

    callee = expr_expand(expr->op);
    proc = expr->op->type;
    if (type_is_invalid(proc)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_NEVER(proc)) {
        for (i = 0; i < expr->args_count; i++) {
            if (!checker_expr_typed(state, expr->args[i], NULL,
                                    "call argument"))
                return false;
        }
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    /*
     * Allow one level of automatic pointer dereference for proc pointers
     */
    if (TYPE_IS_PTR(proc) && TYPE_IS_PROC(proc->pointer)) {
        proc = proc->pointer;
    }

    if (!TYPE_IS_PROC(proc)) {
        report_error(&expr->expr.span,
                     "Expected procedure type, but got '%pT'",
                     proc);
        return false;
    }

    bind = expr_get_binding(callee);
    if (bind && bind->decl && DECL_IS_PROC(bind->decl) &&
        !checker_validate_binding_span(state, bind, &expr->expr.span)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (proc->proc.args_count != expr->args_count) {
        report_error(&expr->expr.span,
                     "Procedure expects %zu arguments, but %zu were provided",
                     proc->proc.args_count, expr->args_count);

        if (bind) {
            INVARIANT(bind->decl,
                      "Procedure binding is missing its declaration");
            report_info(&bind->decl->span,
                        "Procedure '%pS' was declared here",
                        bind->sym);
        }
        return false;
    }

    diverges = false;
    for (i = 0; i < expr->args_count; i++) {
        if (!checker_expr_typed(state, expr->args[i], proc->proc.args[i], NULL)) {
            if (!type_is_invalid(expr->args[i]->type)) {
                report_error(&expr->expr.span,
                             "Argument has type '%pT', expected '%pT'",
                             expr->args[i]->type, proc->proc.args[i]);
                expr->args[i]->type = type_get_invalid();
            }
            return false;
        }
        if (TYPE_IS_NEVER(expr->args[i]->type))
            diverges = true;
    }

    expr->expr.type = diverges ? type_get_never(NULL) : proc->proc.out;
    return true;
}

static bool
checker_expr_index(struct checker *state, struct expr_index *expr)
{
    if (!checker_expr(state, expr->op, NULL) ||
        !checker_expr(state, expr->index, NULL))
        return false;

    if (type_is_invalid(expr->op->type) ||
        type_is_invalid(expr->index->type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_NEVER(expr->op->type) || TYPE_IS_NEVER(expr->index->type)) {
        if (!checker_expr_infer(state, expr->op, NULL, "indexed expression") ||
            !checker_expr_infer(state, expr->index, NULL, "index value")) {
            expr->expr.type = type_get_invalid();
            return false;
        }
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    if (TYPE_IS_RANGE(expr->index->type)) {
        if (TYPE_IS_ARRAY(expr->op->type)) {
            if (!expr_is_mem(expr->op)) {
                report_error(&expr->op->span,
                             "Cannot slice non-memory array value");
                return false;
            }
            expr->expr.type = type_get_slice(NULL, expr->op->type->array.item);
            return true;
        }

        if (TYPE_IS_SLICE(expr->op->type)) {
            expr->expr.type = expr->op->type;
            return true;
        }

        if (TYPE_IS_PTR(expr->op->type)) {
            if (!checker_check_pointer(state, expr->expr.span,
                                       expr->op->type->pointer, "slice")) {
                expr->expr.type = type_get_invalid();
                return false;
            }

            expr->expr.type = type_get_slice(NULL, expr->op->type->pointer);
            return true;
        }

        report_error(&expr->expr.span,
                     "Cannot slice type '%pT'",
                     expr->op->type);
        return false;
    }

    if (!type_is_integer(expr->index->type)) {
        report_error(&expr->expr.span,
                     "Expected index of integer or range type, but got '%pT'",
                     expr->index->type);
        return false;
    }

    if (TYPE_IS_ANY_INT(expr->index->type) &&
        !checker_expr_infer(state, expr->index, NULL, "index value"))
        return false;

    if (TYPE_IS_ARRAY(expr->op->type)) {
        // TODO: This allows indexing inside zero-length arrays in general
        if (expr->op->type->array.count == 0 &&
            type_is_sized(expr->op->type->array.item)) {
            if (!checker_resolve_layout(state, expr->op->type->array.item)) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!type_is_inhabited(expr->op->type->array.item)) {
                report_error(&expr->expr.span,
                             "Cannot index zero-length array of uninhabited type '%pT'",
                             expr->op->type->array.item);
                return false;
            }
        }
        expr->expr.type = expr->op->type->array.item;
        return true;
    }

    if (TYPE_IS_SLICE(expr->op->type)) {
        if (type_is_sized(expr->op->type->slice.item)) {
            if (!checker_resolve_layout(state, expr->op->type->slice.item)) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!type_is_inhabited(expr->op->type->slice.item)) {
                report_error(&expr->expr.span,
                             "Cannot index slice of uninhabited type '%pT'",
                             expr->op->type->slice.item);
                return false;
            }
        }
        expr->expr.type = expr->op->type->slice.item;
        return true;
    }

    if (TYPE_IS_PTR(expr->op->type)) {
        if (!checker_check_pointer(state, expr->expr.span,
                                   expr->op->type->pointer, "index")) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->expr.type = expr->op->type->pointer;
        return true;
    }

    report_error(&expr->expr.span,
                 "Cannot index into type '%pT'",
                 expr->op->type);
    return false;
}

static bool
checker_expr_access(struct checker *state, struct expr_access *expr)
{
    struct expr *op;
    struct type *type, *field_type;
    struct binding *bind, *member;
    unsigned index;

    if (!checker_expr(state, expr->op, NULL))
        return false;

    op = expr_expand(expr->op);
    type = expr->op->type;
    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_NEVER(type)) {
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    bind = expr_get_binding(op);
    if (bind && bind_is_module(bind)) {
        member = checker_resolve_path(state, &expr->expr, false);
        if (!member) {
            if (bind->module &&
                !scope_lookup_local(bind->module->scope, expr->field)) {
                report_error(&expr->expr.span,
                             "Module '%pS' has no member named '%pS'",
                             bind->module->scope->name, expr->field);
            }
            expr->expr.type = type_get_invalid();
            return false;
        }

        type = checker_binding_type(state, member, expr->expr.span);
        if (!type) {
            if (!bind_is_value(member) && !bind_is_module(member)
                    && !KIND_IS_INVALID(member->kind)) {
                report_error(&expr->expr.span,
                             "Symbol '%pS' has kind %pK, which cannot be used as a value",
                             expr->field, member->kind);
            }
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (bind_is_type(member)) {
            report_error(&expr->expr.span,
                         "Type '%pS' cannot be used as a value",
                         expr->field);
            return false;
        }

        if (!checker_validate_value_binding(state, member, &expr->expr.span)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->expr.type = type;
        expr->bind = member;
        return true;
    }

    /*
     * Automatically dereference struct and slice pointers
     */
    while (TYPE_IS_PTR(type)) {
        type = type->pointer;
    }

    if (!TYPE_IS_STRUCT(type) && !TYPE_IS_SLICE(type) && !TYPE_IS_RANGE(type)) {
        report_error(&expr->expr.span,
                     "Cannot access field '%pS' on non-struct type '%pT'",
                     expr->field, type);
        return false;
    }

    if (!checker_resolve_field(state, expr->expr.span, type,
                               expr->field, &field_type, &index)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!field_type) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_PTR(expr->op->type) && type_is_sized(field_type)) {
        if (!checker_resolve_layout(state, field_type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }
        if (!type_is_inhabited(field_type)) {
            report_error(&expr->expr.span,
                         "Cannot access uninhabited field '%pS' of type '%pT' through pointer",
                         expr->field, field_type);
            return false;
        }
    }

    /*
     * While slice 'ptr' propagates the inner type, struct access and
     * slice 'len' must coerce the operand explicitly
     */
    if (TYPE_IS_STRUCT(type) || (TYPE_IS_SLICE(type) && expr->field == symbol_len)) {
        if (!checker_expr_infer(state, expr->op, NULL, "field access operand")) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        /*
         * Refresh the type since coercion could have changed it
         */
        if (TYPE_IS_STRUCT(type)) {
            type = expr->op->type;
            while (TYPE_IS_PTR(type))
                type = type->pointer;
            field_type = type->strukt.fields[index].type;
        }
    }

    expr->index = index;
    expr->expr.type = field_type;
    return true;
}

static bool
checker_expr_array(struct checker *state, struct expr_array *expr,
                   struct type *target)
{
    struct type *type, *item_target;
    size_t i, j;

    // XXX: Allow [] in the future?
    if (expr->args_count == 0) {
        report_error(&expr->expr.span,
                     "Empty array literal is not allowed");
        expr->expr.type = type_get_invalid();
        return false;
    }

    item_target = NULL;
    if (target && TYPE_IS_ARRAY(target) &&
        target->array.count == expr->args_count) {
        item_target = target->array.item;
    }

    if (!checker_expr(state, expr->args[0], item_target)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    type = expr->args[0]->type;
    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (!type_is_untyped(type) && !type_is_sized(type)) {
        report_error(&expr->args[0]->span,
                     "Array element has unsized type '%pT'",
                     type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    for (i = 1; i < expr->args_count; i++) {
        target = item_target ? item_target : type;
        if (!checker_expr(state, expr->args[i], target)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (type_is_invalid(expr->args[i]->type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (TYPE_IS_NEVER(type)) {
            type = expr->args[i]->type;
            continue;
        }

        if (TYPE_IS_NEVER(expr->args[i]->type) ||
            checker_cmp(state, type, expr->args[i]->type))
            continue;

        /*
         * Try coercing the new element to the accumulated type
         */
        if (checker_expr_coerce(state, expr->args[i], type))
            continue;

        if (type_is_invalid(expr->args[i]->type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        /*
         * Defer unresolved <any> elements until a concrete type is seen
         */
        if (TYPE_IS_ANY(expr->args[i]->type) && type_is_untyped(type))
            continue;

        if (TYPE_IS_ANY(type) && type_is_untyped(expr->args[i]->type)) {
            type = expr->args[i]->type;
            continue;
        }

        /*
         * If the accumulated type was untyped, coerce all previous elements
         * to this element's type and make this the reference
         */
        for (j = 0; j < i; j++) {
            if (!checker_expr_coerce(state, expr->args[j], expr->args[i]->type)) {
                if (!type_is_invalid(expr->args[j]->type)) {
                    report_error(&expr->args[j]->span,
                                 "Elements have mismatched types '%pT' and '%pT'",
                                 expr->args[j]->type, expr->args[i]->type);
                }
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        type = expr->args[i]->type;
    }

    if (TYPE_IS_NEVER(type) && item_target) {
        type = item_target;
    }

    type = checker_resolve_array(state, expr->expr.span, type, expr->args_count);
    if (!type) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = type;
    return true;
}

static bool
checker_expr_struct(struct checker *state, struct expr_struct *expr,
                    struct type *target)
{
    struct type *type, *field_target;
    struct scratch_frame scratch;
    struct struct_field *field, *slot;
    size_t i, j;
    bool ok = true;

    if (!expr->fields) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    /*
     * Anonymous struct literals
     */
    if (!expr->op) {
        if (target && TYPE_IS_STRUCT(target) && !target->strukt.decl &&
            target->strukt.fields_count == expr->fields_count) {
            for (i = 0; i < expr->fields_count; i++) {
                INVARIANT(expr->fields[i].name,
                          "Struct literal field was not validated by shaper");

                if (!type_field_lookup(target, expr->fields[i].name, NULL, NULL)) {
                    target = NULL;
                    break;
                }
            }
        } else {
            target = NULL;
        }

        for (i = 0; i < expr->fields_count; i++) {
            INVARIANT(expr->fields[i].name,
                      "Struct literal field was not validated by shaper");

            if (expr->fields[i].tag == TOKEN_COLON) {
                report_error(&expr->expr.span,
                             "Struct literals use '=', not ':'");
                ok = false;
            }

            /*
             * Iterate fields to prevent invalid duplicates
             */
            for (j = 0; j < i; j++) {
                if (expr->fields[j].name == expr->fields[i].name) {
                    report_error(&expr->fields[i].name_expr->span,
                                 "Field '%pS' initialized more than once",
                                 expr->fields[i].name);
                    ok = false;
                    break;
                }
            }

            if (!expr->fields[i].value) {
                /*
                 * If the value is missing despite a valid delimiter,
                 * the shaper did not validate the rhs
                 */
                if (expr->fields[i].tag != TOKEN_INVALID) {
                    ok = false;
                    continue;
                }
                expr->fields[i].value = expr->fields[i].name_expr;
            }

            if (expr->fields[i].tag == TOKEN_COLON)
                continue;

            field_target = NULL;
            if (target) {
                type_field_lookup(target, expr->fields[i].name,
                                  &field_target, NULL);
            }

            /*
             * Leave untyped literals here and coerce the whole struct later on
             */
            if (!checker_expr(state, expr->fields[i].value, field_target)) {
                expr->fields[i].value->type = type_get_invalid();
                ok = false;
            } else if (!state->ct_depth &&
                       !type_is_untyped(expr->fields[i].value->type) &&
                       !type_is_invalid(expr->fields[i].value->type) &&
                       type_is_comptime(expr->fields[i].value->type)) {
                report_error(&expr->fields[i].value->span,
                             "Anonymous struct field '%pS' has compile-time type '%pT'",
                             expr->fields[i].name,
                             expr->fields[i].value->type);
                expr->fields[i].value->type = type_get_invalid();
                ok = false;
            } else if (!type_is_untyped(expr->fields[i].value->type) &&
                       !type_is_invalid(expr->fields[i].value->type) &&
                       !type_is_sized(expr->fields[i].value->type)) {
                report_error(&expr->fields[i].value->span,
                             "Anonymous struct field '%pS' has unsized type '%pT'",
                             expr->fields[i].name,
                             expr->fields[i].value->type);
                expr->fields[i].value->type = type_get_invalid();
                ok = false;
            }
        }

        if (ok) {
            scratch_begin(&scratch);
            for (i = 0; i < expr->fields_count; i++) {
                slot = scratch_append(&scratch, sizeof(struct struct_field));
                slot->name = expr->fields[i].name;
                slot->name_expr = NULL;
                slot->type_expr = NULL;
                slot->type = expr->fields[i].value->type;
                slot->index = i;
            }
            type = type_get_struct(NULL, NULL, NULL,
                                   scratch_data(&scratch), expr->fields_count);
            scratch_end(&scratch);

            if (!type_is_untyped(type) && !type_try_sizeof(type, NULL)) {
                report_error(&expr->expr.span,
                             "Struct type is too large");
                type = type_get_invalid();
                ok = false;
            }
        } else {
            type = type_get_invalid();
        }
        expr->expr.type = type;
        return ok;
    }

    /*
     * Named struct literals
     */
    type = checker_resolve_raw(state, expr->op);
    if (!type) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (!TYPE_IS_STRUCT(type)) {
        report_error(&expr->op->span,
                     "Expected struct type for literal, but got '%pT'",
                     type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_resolve_layout(state, type)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    for (i = 0; i < expr->fields_count; i++) {
        INVARIANT(expr->fields[i].name,
                  "Struct literal field was not validated by shaper");

        field = NULL;
        if (expr->fields[i].tag == TOKEN_COLON) {
            report_error(&expr->expr.span,
                         "Struct literals use '=', not ':'");
            ok = false;
        }

        for (j = 0; j < i; j++) {
            if (expr->fields[j].name == expr->fields[i].name) {
                report_error(&expr->fields[i].name_expr->span,
                             "Field '%pS' initialized more than once",
                             expr->fields[i].name);
                ok = false;
                break;
            }
        }

        for (j = 0; j < type->strukt.fields_count; j++) {
            if (type->strukt.fields[j].name == expr->fields[i].name) {
                field = &type->strukt.fields[j];
                break;
            }
        }

        if (!field) {
            report_error(&expr->fields[i].name_expr->span,
                         "Struct '%pT' has no field named '%pS'",
                         type, expr->fields[i].name);

            if (type->strukt.decl) {
                report_info(&type->strukt.decl->decl.span,
                            "Struct '%pT' was declared here",
                            type);
            }
            ok = false;
            continue;
        }

        if (!expr->fields[i].value) {
            if (expr->fields[i].tag != TOKEN_INVALID) {
                ok = false;
                continue;
            }
            /*
             * Synthesize value if we don't get an explicit expression
             */
            expr->fields[i].value = expr->fields[i].name_expr;
        }

        if (expr->fields[i].tag == TOKEN_COLON)
            continue;

        if (!checker_expr_typed(state, expr->fields[i].value, field->type, NULL)) {
            if (!type_is_invalid(expr->fields[i].value->type)) {
                report_error(&expr->fields[i].value->span,
                             "Field '%pS' type mismatch, got '%pT' instead of '%pT'",
                             expr->fields[i].name,
                             expr->fields[i].value->type,
                             field->type);
                expr->fields[i].value->type = type_get_invalid();
            }
            ok = false;
        }
    }

    // TODO: This is temporary until we decide if requiring all init fields
    if (ok) {
        for (j = 0; j < type->strukt.fields_count; j++) {
            if (type_is_inhabited(type->strukt.fields[j].type))
                continue;

            field = NULL;
            for (i = 0; i < expr->fields_count; i++) {
                if (expr->fields[i].name == type->strukt.fields[j].name) {
                    field = &type->strukt.fields[j];
                    break;
                }
            }
            if (!field) {
                report_error(&expr->expr.span,
                             "Cannot omit uninhabited field '%pS' of type '%pT'",
                             type->strukt.fields[j].name,
                             type->strukt.fields[j].type);
                ok = false;
            }
        }
    }

    expr->expr.type = ok ? type : type_get_invalid();
    return ok;
}

static struct type *
checker_offset_path(struct checker *state, struct type *type,
                    struct expr *path, size_t *out_offset)
{
    struct expr_access *access;
    struct symbol *field;
    struct type *field_type;
    unsigned index;

    path = expr_expand(path);

    if (!checker_expr_attrs(state, path->attrs, "@offset_of field",
                            NULL, NULL))
        return NULL;

    if (EXPR_IS_IDENT(path)) {
        field = EXPR_AS_IDENT(path)->sym;
    } else if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);
        type = checker_offset_path(state, type, access->op, out_offset);
        if (!type)
            return NULL;

        field = access->field;
    } else {
        report_error(&path->span,
                     "Expected a field name in '@offset_of'");
        return NULL;
    }

    if (!TYPE_IS_STRUCT(type) && !TYPE_IS_SLICE(type) && !TYPE_IS_RANGE(type)) {
        report_error(&path->span,
                     "Cannot take field offset of non-struct type '%pT'",
                     type);
        return NULL;
    }

    if (!checker_resolve_layout(state, type))
        return NULL;

    if (!checker_resolve_field(state, path->span, type, field, &field_type, &index)
            || !field_type)
        return NULL;

    *out_offset += type_offsetof(type, index);
    return field_type;
}

static bool
checker_check_quote(struct checker *state, struct expr *expr,
                    bool allow_unsplice)
{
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
    struct binding *bind;
    struct decl_var *var;
    struct decl_proc *proc;
    struct decl_macro *d_macro;
    struct decl_type *d_type;
    struct decl_struct *d_strukt;
    struct decl_attr *attr;
    struct decl_sig *sig;
    struct decl_module *mod;
    struct decl_import *import;
    struct decl *item;
    size_t i, j;

    if (!expr)
        return true;

    switch (expr->tag) {
        case EXPR_LITERAL:
        case EXPR_IDENT:
        case EXPR_BREAK:
        case EXPR_CONTINUE:
            return true;

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            return checker_check_quote(state, binop->op_lhs, false)
                && checker_check_quote(state, binop->op_rhs, false);

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            return checker_check_quote(state, unop->op, false);

        case EXPR_CALL:
            call = EXPR_AS_CALL(expr);
            if (!checker_check_quote(state, call->op, false))
                return false;
            for (i = 0; i < call->args_count; i++) {
                if (!checker_check_quote(state, call->args[i], true))
                    return false;
            }
            return true;

        case EXPR_INDEX:
            index = EXPR_AS_INDEX(expr);
            return checker_check_quote(state, index->op, false)
                && checker_check_quote(state, index->index, false);

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            return checker_check_quote(state, access->op, false);

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            for (i = 0; i < array->args_count; i++) {
                if (!checker_check_quote(state, array->args[i], true))
                    return false;
            }
            return true;

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            return checker_check_quote(state, strukt->op, false)
                && checker_check_quote(state, strukt->block, false);

        case EXPR_SIG:
            e_sig = EXPR_AS_SIG(expr);
            return checker_check_quote(state, e_sig->block, false);

        case EXPR_BLOCK:
            block = EXPR_AS_BLOCK(expr);
            for (i = 0; i < block->items_count; i++) {
                item = block->items[i];
                if (item->name_expr != NULL) {
                    if (!checker_expr_attrs(state, item->name_expr->attrs,
                                            "declaration names", NULL, NULL) ||
                        !checker_check_quote(state, item->name_expr, false))
                        return false;
                }

                switch (item->tag) {
                    case DECL_EXPR:
                        if (!checker_check_quote(state, DECL_AS_EXPR(item)->expr, false))
                            return false;
                        break;

                    case DECL_VAR:
                        var = DECL_AS_VAR(item);
                        if (!checker_check_quote(state, var->type_expr, false) ||
                            !checker_check_quote(state, var->value, false))
                            return false;
                        break;

                    case DECL_PROC:
                        proc = DECL_AS_PROC(item);
                        if (!checker_check_quote(state, proc->out_expr, false))
                            return false;
                        for (j = 0; j < proc->args_count; j++) {
                            if (!checker_check_quote(state, proc->args_expr[j], true))
                                return false;
                        }
                        if (!checker_check_quote(state, proc->body, false))
                            return false;
                        break;

                    case DECL_MACRO:
                        d_macro = DECL_AS_MACRO(item);
                        if (!checker_check_quote(state, d_macro->out_expr, false))
                            return false;
                        for (j = 0; j < d_macro->args_count; j++) {
                            if (!checker_check_quote(state, d_macro->args_expr[j], true))
                                return false;
                        }
                        if (!checker_check_quote(state, d_macro->body, false))
                            return false;
                        break;

                    case DECL_TYPE:
                        d_type = DECL_AS_TYPE(item);
                        if (!checker_check_quote(state, d_type->type_expr, false))
                            return false;
                        break;

                    case DECL_STRUCT:
                        d_strukt = DECL_AS_STRUCT(item);
                        if (!checker_check_quote(state, d_strukt->block, false))
                            return false;
                        break;

                    case DECL_ATTR:
                        attr = DECL_AS_ATTR(item);
                        for (j = 0; j < attr->args_count; j++) {
                            if (!checker_check_quote(state, attr->args_expr[j], true))
                                return false;
                        }
                        break;

                    case DECL_SIG:
                        sig = DECL_AS_SIG(item);
                        if (!checker_check_quote(state, sig->block, false))
                            return false;
                        break;

                    case DECL_MODULE:
                        mod = DECL_AS_MODULE(item);
                        if (!checker_check_quote(state, mod->module.sig_expr, false) ||
                            !checker_check_quote(state, mod->block, false))
                            return false;
                        break;

                    case DECL_IMPORT:
                        import = DECL_AS_IMPORT(item);
                        if (!checker_check_quote(state, import->expr, false))
                            return false;
                        break;

                    default:
                        IMPOSSIBLE();
                }
            }
            return true;

        case EXPR_IF:
            e_if = EXPR_AS_IF(expr);
            return checker_check_quote(state, e_if->cond, false)
                && checker_check_quote(state, e_if->b_true, false)
                && checker_check_quote(state, e_if->b_false, false);

        case EXPR_WHILE:
            e_while = EXPR_AS_WHILE(expr);
            return checker_check_quote(state, e_while->cond, false)
                && checker_check_quote(state, e_while->body, false);

        case EXPR_RETURN:
            e_ret = EXPR_AS_RETURN(expr);
            return checker_check_quote(state, e_ret->value, false);

        case EXPR_YIELD:
            e_yield = EXPR_AS_YIELD(expr);
            return checker_check_quote(state, e_yield->value, false);

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->expand)
                return checker_check_quote(state, macro->expand,
                                           allow_unsplice);

            if (!macro->macro) {
                bind = checker_try_resolve_binding(state, macro->callee);
                if (bind && bind_is_macro(bind) && bind->macro) {
                    macro->bind = bind;
                    macro->macro = bind->macro;
                }
            }

            if (macro->macro && macro->macro->tag == MACRO_QUOTE)
                return true;

            if (macro->macro && macro->macro->tag == MACRO_UNQUOTE) {
                if (macro->body || macro->args_count != 1) {
                    report_error(&expr->span,
                                 "Expected 1 argument and no block for '@unquote'");
                    return false;
                }

                if (!shaper_expr(macro->args[0]))
                    return false;

                if (!checker_expr(state, macro->args[0], NULL))
                    return false;

                if (type_is_invalid(macro->args[0]->type))
                    return false;

                if (!type_is_scalar(macro->args[0]->type) &&
                    !TYPE_IS_EXPR(macro->args[0]->type)) {
                    report_error(&macro->args[0]->span,
                                 "Expected argument of type 'expr' for '@unquote', but got '%pT'",
                                 macro->args[0]->type);
                    return false;
                }

                return true;
            }

            if (macro->macro && macro->macro->tag == MACRO_UNSPLICE) {
                if (!allow_unsplice) {
                    report_error(&expr->span,
                                 "Macro '@unsplice' can only be used in an argument list or array literal");
                    return false;
                }

                if (macro->body || macro->args_count != 1) {
                    report_error(&expr->span,
                                 "Expected 1 argument and no block for '@unsplice'");
                    return false;
                }

                if (!shaper_expr(macro->args[0]))
                    return false;

                if (!checker_expr(state, macro->args[0], NULL))
                    return false;

                if (type_is_invalid(macro->args[0]->type))
                    return false;

                if (!TYPE_IS_SLICE(macro->args[0]->type) ||
                    !TYPE_IS_EXPR(macro->args[0]->type->slice.item)) {
                    report_error(&macro->args[0]->span,
                                 "Expected argument of type '[expr]' for '@unsplice', but got '%pT'",
                                 macro->args[0]->type);
                    return false;
                }

                return true;
            }

            if (!checker_check_quote(state, macro->callee, false) ||
                !checker_check_quote(state, macro->body, false))
                return false;

            for (i = 0; i < macro->args_count; i++) {
                if (!checker_check_quote(state, macro->args[i], true))
                    return false;
            }
            return true;

        default:
            return true;
    }
}

static bool
checker_expand_macro(struct checker *state, struct expr_macro *expr,
                     struct macro *macro, struct type *target)
{
    struct decl_macro *decl;
    struct scratch_frame scratch;
    struct value *args;
    struct symbol *name;
    struct param *ptr;
    struct environ env;
    struct expr *arg;
    struct value val, out;
    struct value *items;
    size_t i, j, idx, normal_count, rest_count;
    enum eval_status status;
    bool ok = true;

    name = expr_path_leaf(expr->callee);
    decl = macro->decl;
    INVARIANT(decl, "User macro is missing its declaration");
    INVARIANT(decl->decl.bind, "Macro declaration is missing its binding");

    if (!checker_validate_binding_span(state, decl->decl.bind,
                                       &expr->expr.span))
        return false;

    if (!decl->body) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' has no body and cannot be expanded",
                     name);
        return false;
    }

    INVARIANT(!type_is_invalid(decl->out),
              "Macro has invalid return type after validation");

    if (expr->body && !decl->body_arg) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' does not accept a trailing block",
                     name);
        return false;
    }

    if (!expr->body && decl->body_arg) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' expects a trailing block",
                     name);
        return false;
    }

    normal_count = decl->args_count
                 - (decl->body_arg != NULL)
                 - (decl->rest_arg != NULL);

    if (decl->rest_arg) {
        if (expr->args_count < normal_count) {
            report_error(&expr->expr.span,
                         "Macro '@%pS' expects at least %zu arguments, but %zu were provided",
                         name, normal_count, expr->args_count);
            return false;
        }
    } else if (expr->args_count != normal_count) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' expects %zu arguments, but %zu were provided",
                     name, normal_count, expr->args_count);
        return false;
    }

    scratch_begin(&scratch);
    idx = 0;
    args = decl->args_count
         ? scratch_alloc(&scratch, decl->args_count * sizeof(*args))
         : NULL;

    for (i = 0; i < decl->args_count; i++) {
        ptr = &decl->args[i];

        if (ptr == decl->body_arg) {
            INVARIANT(expr->body != NULL);
            arg = expr->body;
        } else if (ptr == decl->rest_arg) {
            rest_count = expr->args_count - normal_count;
            items = rest_count
                  ? scratch_alloc(&scratch, rest_count * sizeof(*items))
                  : NULL;

            for (j = 0; j < rest_count; j++) {
                arg = expr->args[normal_count + j];
                if (!shaper_expr(arg)) {
                    ok = false;
                    break;
                }
                items[j] = value_make_expr(arg);
            }
            if (!ok)
                break;

            args[i] = value_make_aggregate(rest_count, items);
            continue;
        } else {
            INVARIANT(ptr->tag == PARAM_NORMAL);
            arg = expr->args[idx++];
        }

        if (!shaper_expr(arg)) {
            ok = false;
            continue;
        }

        if (TYPE_IS_EXPR(ptr->type)) {
            val = value_make_expr(arg);
        } else {
            state->ct_depth++;
            if (!checker_expr_typed(state, arg, ptr->type, NULL)) {
                state->ct_depth--;
                if (!type_is_invalid(arg->type)) {
                    report_error(&arg->span,
                                 "Macro argument has type '%pT', expected '%pT'",
                                 arg->type, ptr->type);
                }
                ok = false;
                break;
            }
            state->ct_depth--;

            status = eval_cache_value(&state->eval, arg, true);
            if (status == EVAL_OK) {
                val = arg->ctval;
            } else {
                if (status == EVAL_NOT_CONST) {
                    report_error(&arg->span,
                                 "Macro argument must be a compile-time constant");
                } else {
                    INVARIANT(status == EVAL_ERROR);
                }
                ok = false;
                break;
            }
        }

        args[i] = val;
    }

    if (!ok) {
        scratch_end(&scratch);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (state->macro_depth >= MAX_MACRO_DEPTH) {
        report_error(&expr->expr.span,
                     "Macro expansion depth limit exceeded for '@%pS'",
                     name);
        scratch_end(&scratch);
        expr->expr.type = type_get_invalid();
        return false;
    }
    state->macro_depth++;

    eval_env_push(&state->eval, &env);
    for (i = 0; i < decl->args_count; i++) {
        ptr = &decl->args[i];
        if (ptr->name != symbol_underscore)
            eval_env_bind(&state->eval, ptr->slot, args[i]);
    }
    scratch_end(&scratch);

    status = eval_body(&state->eval, decl->body, &out, true);
    eval_env_pop(&state->eval);

    switch (status) {
        case EVAL_OK:
            break;

        case EVAL_ERROR:
            report_info(&expr->expr.span,
                        "Macro '@%pS' was called here", name);
            goto fail;

        default:
            IMPOSSIBLE("Unexpected evaluation status: %d", status);
    }

    INVARIANT(VALUE_IS_EXPR(out) && out.expr,
              "Macro expression evaluation did not produce an expression");

    if (!shaper_expr(out.expr) || !checker_expr(state, out.expr, target)) {
        /*
         * Avoid repeating the same generated call site while recursive
         * expansions unwind
         */
        if (!span_same(expr->expr.span, out.expr->span)) {
            report_info(&expr->expr.span,
                        "Macro '@%pS' was called here", name);
        }
        goto fail;
    }

    expr->expand = out.expr;
    expr->expr.type = out.expr->type;
    if (out.expr->ctval.tag != VALUE_INVALID)
        expr->expr.ctval = out.expr->ctval;
    state->macro_depth--;
    return true;

fail:
    state->macro_depth--;
    expr->expr.type = type_get_invalid();
    return false;
}

static bool
checker_expr_macro(struct checker *state, struct expr_macro *expr,
                   struct type *target)
{
    struct binding *bind;
    struct macro *macro;
    struct symbol *name;
    struct expr *arg;
    struct type *op_target, *item, *type;
    size_t offset;
    int64_t count;
    enum eval_status status;

    if (!expr->macro) {
        expr->macro = checker_resolve_macro(state, expr->callee,
                                            expr->expr.span);
    }

    macro = expr->macro;
    if (macro_is_invalid(macro)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    bind = expr->bind;
    if (!bind && macro->decl) {
        bind = macro->decl->decl.bind;
    }

    if (bind &&
        (!checker_resolve_binding_span(state, bind, &expr->expr.span) ||
         !checker_binding_visible(state, bind, expr->expr.span))) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    name = expr_path_leaf(expr->callee);

    if (macro->tag == MACRO_SCOPE) {
        type = checker_resolve_raw(state, &expr->expr);
        expr->expr.type = type ? type : type_get_invalid();
        return type != NULL;
    }

    if (macro->tag == MACRO_TYPEOF) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' produces a type and cannot be used as a value",
                     name);
        return false;
    }

    if (macro->tag == MACRO_TRAP) {
        if (expr->body || expr->args_count != 0) {
            report_error(&expr->expr.span,
                         "Expected no arguments or block for '@%pS'",
                         name);
            expr->expr.type = type_get_invalid();
            return false;
        }
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    if (macro->tag == MACRO_EVAL) {
        if (expr->body && expr->args_count == 0) {
            arg = expr->body;
        } else if (!expr->body && expr->args_count == 1) {
            arg = expr->args[0];
        } else {
            report_error(&expr->expr.span,
                         "Expected 1 argument or a block");
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (!shaper_expr(arg))
            return false;

        state->ct_depth++;
        if (!checker_expr_typed(state, arg, target, "@eval expression")) {
            state->ct_depth--;
            expr->expr.type = type_get_invalid();
            return false;
        }
        state->ct_depth--;

        if (type_is_invalid(arg->type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        expr->expr.type = arg->type;
        if (state->ct_depth)
            return true;

        if (type_is_comptime(expr->expr.type)) {
            report_error(&expr->expr.span,
                         "Unsupported compile-time type '%pT' in runtime context",
                         expr->expr.type);
            expr->expr.type = type_get_invalid();
            return false;
        }

        status = eval_cache_value(&state->eval, &expr->expr, true);
        switch (status) {
            case EVAL_OK:
                return true;

            case EVAL_ERROR:
                expr->expr.type = type_get_invalid();
                return false;

            default:
                IMPOSSIBLE("Unexpected evaluation status: %d", status);
        }
    }

    if (macro->tag == MACRO_QUOTE) {
        if (!state->ct_depth) {
            report_error(&expr->expr.span,
                         "Macro '@%pS' can only be used in compile-time code",
                         name);
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (expr->body && expr->args_count == 0) {
            arg = expr->body;
        } else if (!expr->body && expr->args_count == 1) {
            arg = expr->args[0];
        } else {
            report_error(&expr->expr.span,
                         "Expected 1 argument or a block");
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (!checker_check_quote(state, arg, false)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->expr.type = type_get_expr(NULL);
        return true;
    }

    if (macro->tag == MACRO_UNQUOTE || macro->tag == MACRO_UNSPLICE) {
        report_error(&expr->expr.span,
                     "Macro '@%pS' cannot be used outside of quoted expression",
                     name);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (macro->tag == MACRO_EXPAND) {
        if (!checker_expand_macro(state, expr, macro, target)) {
            expr->expr.type = type_get_invalid();
            return false;
        }
        return true;
    }

    if (macro->tag == MACRO_SIZEOF || macro->tag == MACRO_ALIGNOF) {
        if (expr->body || expr->args_count != 1) {
            report_error(&expr->expr.span,
                         "Expected 1 argument and no block");
            return false;
        }

        if (!shaper_type(expr->args[0]))
            return false;

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (!checker_resolve_sized(state, expr->expr.span, type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->expr.ctval = value_from_u64(macro->tag == MACRO_SIZEOF
                                          ? type_sizeof(type)
                                          : type_alignof(type));
        expr->expr.type = type_get_any_int();
        return true;
    }

    if (macro->tag == MACRO_COUNTOF) {
        if (expr->body || expr->args_count != 1) {
            report_error(&expr->expr.span,
                         "Expected 1 argument and no block");
            return false;
        }

        if (!shaper_type(expr->args[0]))
            return false;

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (TYPE_IS_PTR(type) && TYPE_IS_ARRAY(type->pointer)) {
            type = type->pointer;
        } else if (!TYPE_IS_ARRAY(type)) {
            report_error(&expr->expr.span,
                         "Expected an array type, but got '%pT'",
                         type);
            return false;
        }

        expr->expr.ctval = value_from_u64(type->array.count);
        expr->expr.type = type_get_any_int();
        return true;
    }

    if (macro->tag == MACRO_OFFSETOF) {
        if (expr->body || expr->args_count != 2) {
            report_error(&expr->expr.span,
                         "Expected 2 arguments: @%pS(type, field)",
                         name);
            return false;
        }

        if (!shaper_type(expr->args[0]))
            return false;

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (!shaper_expr(expr->args[1]))
            return false;

        offset = 0;
        if (!checker_offset_path(state, type, expr->args[1], &offset))
            return false;

        expr->expr.ctval = value_from_u64(offset);
        expr->expr.type = type_get_any_int();
        return true;
    }

    if (macro->tag == MACRO_CAST) {
        if (expr->body || expr->args_count != 2) {
            report_error(&expr->expr.span,
                         "Expected 2 arguments: @%pS(type, expr)",
                         name);
            return false;
        }

        if (!shaper_type(expr->args[0]))
            return false;

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (!shaper_expr(expr->args[1]))
            return false;

        if (!checker_expr(state, expr->args[1], NULL))
            return false;

        if (type_is_invalid(type) || type_is_invalid(expr->args[1]->type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (type_is_untyped(type)) {
            report_error(&expr->expr.span,
                         "Cannot cast to untyped type '%pT'",
                         type);
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (TYPE_IS_NEVER(expr->args[1]->type)) {
            if (!type_is_scalar(type)) {
                report_error(&expr->expr.span,
                             "Unsupported non-scalar cast from type '%pT' to '%pT'",
                             expr->args[1]->type, type);
                return false;
            }
            expr->expr.type = type_get_never(NULL);
            return true;
        }

        if (!TYPE_IS_ANY_INT(expr->args[1]->type) &&
            !checker_expr_infer(state, expr->args[1], NULL,
                                "@cast argument")) {
            return false;
        }

        if (!type_is_scalar(expr->args[1]->type) || !type_is_scalar(type)) {
            report_error(&expr->expr.span,
                         "Unsupported non-scalar cast from type '%pT' to '%pT'",
                         expr->args[1]->type, type);
            return false;
        }

        expr->expr.type = type;

        status = eval_cache_value(&state->eval, &expr->expr, false);
        switch (status) {
            case EVAL_OK:
                break;

            case EVAL_NOT_CONST:
                if (TYPE_IS_ANY_INT(expr->args[1]->type)) {
                    /*
                     * Don't reject untyped expressions that are not
                     * known by eval so they can be handled at runtime
                     */
                    if (!checker_expr_infer(state, expr->args[1], NULL,
                                            "@cast argument")) {
                        expr->expr.type = type_get_invalid();
                        return false;
                    }
                }
                break;

            case EVAL_ERROR:
                expr->expr.type = type_get_invalid();
                return false;

            default:
                IMPOSSIBLE("Unexpected evaluation status: %d", status);
        }

        return true;
    }

    if (macro->tag == MACRO_SLICE) {
        if (expr->body || expr->args_count != 1) {
            report_error(&expr->expr.span,
                         "Expected 1 argument: @%pS(array)",
                         name);
            return false;
        }

        if (!shaper_expr(expr->args[0]))
            return false;

        if (!checker_expr(state, expr->args[0], NULL))
            return false;

        item = expr->args[0]->type;
        if (type_is_invalid(item)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (TYPE_IS_ARRAY(item)) {
            if (!expr_is_mem(expr->args[0])) {
                report_error(&expr->args[0]->span,
                             "Cannot slice non-memory array value");
                return false;
            }
            type = item->array.item;
        } else if (TYPE_IS_PTR(item) && TYPE_IS_ARRAY(item->pointer)) {
            type = item->pointer->array.item;
        } else {
            report_error(&expr->expr.span,
                         "Expected an array or pointer to array, but got '%pT'",
                         item);
            return false;
        }

        expr->expr.type = type_get_slice(NULL, type);
        return true;
    }

    if (macro->tag == MACRO_ZERO || macro->tag == MACRO_UNDEF) {
        if (expr->body || expr->args_count > 1) {
            report_error(&expr->expr.span,
                         "Expected 0 or 1 argument: @%pS() or @%pS(type)",
                         name, name);
            return false;
        }

        if (expr->args_count == 1 && !shaper_type(expr->args[0]))
            return false;

        if (expr->args_count == 0) {
            /*
             * If the target type is not known, try to defer until unification
             */
            type = target ? target : type_get_any();
        } else {
            type = checker_resolve_raw(state, expr->args[0]);
            if (!type)
                return false;

            if (type_is_invalid(type)) {
                expr->expr.type = type_get_invalid();
                return true;
            }
        }

        if (!TYPE_IS_ANY(type)) {
            if (!checker_resolve_sized(state, expr->expr.span, type)) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!type_is_inhabited(type)) {
                report_error(&expr->expr.span,
                             "Cannot initialize uninhabited type '%pT'",
                             type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (type_is_inhabited(type) && !type_is_trivial(type)) {
                report_error(&expr->expr.span,
                             "Type '%pT' cannot be initialized with '@%pS'",
                             type, name);
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        expr->expr.type = type;
        return true;
    }

    if (macro->tag == MACRO_FILL) {
        if (expr->body || expr->args_count < 1 || expr->args_count > 2) {
            report_error(&expr->expr.span,
                         "Expected 1 or 2 arguments: @%pS(value) or @%pS(value, count)",
                         name, name);
            return false;
        }

        if (!shaper_expr(expr->args[0]))
            return false;
        if (expr->args_count == 2 && !shaper_expr(expr->args[1]))
            return false;

        if (expr->args_count == 1) {
            if (!target) {
                if (!checker_expr(state, expr->args[0], NULL))
                    return false;

                type = expr->args[0]->type;
                if (type_is_invalid(type)) {
                    expr->expr.type = type_get_invalid();
                    return true;
                }

                if (!type_is_untyped(type) && !type_is_sized(type)) {
                    report_error(&expr->args[0]->span,
                                 "Array element has unsized type '%pT'",
                                 type);
                    return false;
                }

                expr->expr.type = type_get_any();
                return true;
            }

            if (!TYPE_IS_ARRAY(target)) {
                report_error(&expr->expr.span,
                             "Expected array target type for @%pS, but got '%pT'",
                             name, target);
                expr->expr.type = type_get_invalid();
                return false;
            }

            if (type_is_inhabited(target) && !type_is_trivial(target)) {
                report_error(&expr->expr.span,
                             "Type '%pT' cannot be initialized with '@%pS'",
                             target, name);
                expr->expr.type = type_get_invalid();
                return false;
            }

            if (!checker_expr_typed(state, expr->args[0], target->array.item, NULL)) {
                if (!type_is_invalid(expr->args[0]->type)) {
                    report_error(&expr->args[0]->span,
                                 "Cannot fill array element of type '%pT' with type '%pT'",
                                 target->array.item, expr->args[0]->type);
                }
                expr->expr.type = type_get_invalid();
                return false;
            }

            expr->expr.type = target;
            return true;
        }

        op_target = target && TYPE_IS_ARRAY(target)
                  ? target->array.item
                  : NULL;

        if (!checker_expr(state, expr->args[0], op_target))
            return false;

        if (!checker_expr(state, expr->args[1], NULL))
            return false;

        if (type_is_invalid(expr->args[1]->type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (!checker_eval_integer(state, expr->args[1], &count))
            return false;

        type = expr->args[0]->type;
        if (TYPE_IS_NEVER(type) && op_target)
            type = op_target;

        type = checker_resolve_array(state, expr->expr.span, type, count);
        if (!type) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (type_is_inhabited(type) && !type_is_trivial(type)) {
            report_error(&expr->expr.span,
                         "Type '%pT' cannot be initialized with '@%pS'",
                         type, name);
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->expr.type = type;
        return true;
    }

    report_error(&expr->expr.span,
                 "Unknown builtin macro '@%pS'",
                 name);
    return false;
}

static bool checker_decl_var(struct checker *state, struct decl_var *decl);

static bool
checker_block_item(struct checker *state, struct decl *decl)
{
    struct expr *expr;
    bool ok = true;

    switch (decl->tag) {
        case DECL_VAR:
            ok = checker_decl_attrs(state, decl->attrs, "local variables", NULL);
            if (!checker_decl_var(state, DECL_AS_VAR(decl))) {
                ok = false;
            }
            return ok;

        case DECL_EXPR:
            INVARIANT(decl->attrs == NULL, "Parser did not move attrs to the expr");

            expr = DECL_AS_EXPR(decl)->expr;
            if (!checker_expr_typed(state, expr, NULL, "expression statement")) {
                ok = false;
            }

            if (!type_is_invalid(expr->type) && !type_is_sized(expr->type)) {
                report_error(&expr->span,
                             "Expression statement has unsized type '%pT'",
                             expr->type);
                expr->type = type_get_invalid();
                ok = false;
            }
            return ok;

        default:
            report_error(&decl->span,
                         "Declaration of this kind is not allowed inside blocks");
            return false;
    }
}

static bool
checker_expr_block(struct checker *state, struct expr_block *expr,
                   struct type *target)
{
    struct expr_block *saved_block;
    struct type *saved_target;
    struct decl *item;
    struct expr *item_expr;
    size_t i, locals;
    bool ok, diverges, exits;

    locals = state->locals_count;
    saved_block = state->block;
    saved_target = state->yield_target;
    state->block = expr;
    state->yield_target = target;
    expr->yield_type = NULL;

    ok = true;
    diverges = false;
    exits = false;

    for (i = 0; i < expr->items_count; i++) {
        item = expr->items[i];
        if (!checker_block_item(state, item)) {
            ok = false;
            continue;
        }

        // TODO: Improve this eventually
        if (DECL_IS_EXPR(item)) {
            item_expr = DECL_AS_EXPR(item)->expr;
            if (TYPE_IS_NEVER(item_expr->type))
                diverges = true;
            if (expr_yields(item_expr))
                exits = true;
        } else if (DECL_IS_VAR(item)) {
            item_expr = DECL_AS_VAR(item)->value;
            if (item_expr && TYPE_IS_NEVER(item_expr->type))
                diverges = true;
            if (item_expr && expr_yields(item_expr))
                exits = true;
        }
    }

    state->block = saved_block;
    state->yield_target = saved_target;
    checker_local_pop(state, locals);
    if (!ok) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->yield_type) {
        /*
         * Either an item definitely yields, or the block cannot fall
         * through past an item with type 'never'
         */
        if (!diverges && !exits) {
            report_error(&expr->expr.span,
                         "Block with 'yield' does not return a value on all branches");
            expr->expr.type = type_get_invalid();
            return false;
        }
        expr->expr.type = expr->yield_type;
        return true;
    }

    expr->expr.type = diverges
                    ? type_get_never(NULL)
                    : type_get_void(NULL);
    return true;
}

static bool
checker_expr_if(struct checker *state, struct expr_if *expr,
                struct type *target)
{
    struct type *true_type, *false_type;
    bool ok, diverges;

    ok = true;
    if (!checker_expr_typed(state, expr->cond, type_get_bool(NULL), NULL)) {
        if (!type_is_invalid(expr->cond->type)) {
            report_error(&expr->expr.span,
                         "Condition must be 'bool', but got '%pT'",
                         expr->cond->type);
        }
        ok = false;
    }

    if (!expr->b_false) {
        if (!checker_expr(state, expr->b_true, NULL)) {
            ok = false;
        }

        if (!type_is_invalid(expr->b_true->type) &&
            !TYPE_IS_VOID(expr->b_true->type) &&
            !TYPE_IS_NEVER(expr->b_true->type)) {
            report_error(&expr->b_true->span,
                         "If expression without 'else' cannot produce a value of type '%pT'",
                         expr->b_true->type);
            ok = false;
        }

        if (!ok) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        diverges = TYPE_IS_NEVER(expr->cond->type);
        expr->expr.type = diverges ? type_get_never(NULL)
                                   : type_get_void(NULL);
        return true;
    }


    if (!checker_expr(state, expr->b_true, target)) {
        ok = false;
    }

    true_type = expr->b_true->type;
    if (!target && !type_is_invalid(true_type) && !TYPE_IS_NEVER(true_type)) {
        target = true_type;
    }

    if (!checker_expr(state, expr->b_false, target)) {
        ok = false;
    }

    if (!ok) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    false_type = expr->b_false->type;
    if (TYPE_IS_NEVER(true_type) && TYPE_IS_NEVER(false_type)) {
        expr->expr.type = type_get_never(NULL);
    } else if (TYPE_IS_NEVER(true_type)) {
        expr->expr.type = false_type;
    } else if (TYPE_IS_NEVER(false_type)) {
        expr->expr.type = true_type;
    } else if (checker_cmp(state, true_type, false_type)) {
        expr->expr.type = true_type;
    } else {
        report_error(&expr->expr.span,
                     "If branches have incompatible types '%pT' and '%pT'",
                     true_type, false_type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (TYPE_IS_NEVER(expr->cond->type))
        expr->expr.type = type_get_never(NULL);
    return true;
}

static bool
checker_expr_return(struct checker *state, struct expr_return *expr)
{
    if (!state->ret_type) {
        report_error(&expr->expr.span,
                     "Cannot use 'return' outside of a procedure");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!expr->value) {
        if (!checker_cmp(state, state->ret_type, type_get_void(NULL))) {
            report_error(&expr->expr.span,
                         "Expected return value of type '%pT'",
                         state->ret_type);
            expr->expr.type = type_get_invalid();
            return false;
        }
    } else if (!checker_expr_typed(state, expr->value, state->ret_type, NULL)) {
        if (!type_is_invalid(state->ret_type) &&
            !type_is_invalid(expr->value->type)) {
            report_error(&expr->expr.span,
                         "Cannot return type '%pT' from procedure expecting '%pT'",
                         expr->value->type, state->ret_type);
        }
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = type_get_never(NULL);
    return true;
}

static bool
checker_expr_yield(struct checker *state, struct expr_yield *expr)
{
    struct expr_block *block;
    struct type *target;
    struct type *value_type;

    block = state->block;
    if (!block) {
        report_error(&expr->expr.span,
                     "Cannot use 'yield' outside of a block");
        expr->expr.type = type_get_invalid();
        return false;
    }

    target = block->yield_type ? block->yield_type : state->yield_target;
    if (!expr->value) {
        if (target && !TYPE_IS_VOID(target)) {
            report_error(&expr->expr.span,
                         "Cannot yield without a value from block expecting '%pT'",
                         target);
            expr->expr.type = type_get_invalid();
            return false;
        }

        block->yield_type = target ? target : type_get_void(NULL);
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    if (!checker_expr_typed(state, expr->value, target, NULL)) {
        if (target && !type_is_invalid(target) &&
            !type_is_invalid(expr->value->type)) {
            report_error(&expr->expr.span,
                         "Cannot yield type '%pT' from block expecting '%pT'",
                         expr->value->type, target);
        }
        expr->expr.type = type_get_invalid();
        return false;
    }

    value_type = expr->value->type;
    if (type_is_invalid(value_type)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!block->yield_type) {
        block->yield_type = target ? target : value_type;
    } else if (!TYPE_IS_NEVER(value_type) &&
               !checker_cmp(state, block->yield_type, value_type)) {
        report_error(&expr->expr.span,
                     "Cannot yield type '%pT' from block expecting '%pT'",
                     value_type, block->yield_type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = type_get_never(NULL);
    return true;
}

static bool
checker_expr_while(struct checker *state, struct expr_while *expr)
{
    bool ok = true;

    if (!checker_expr_typed(state, expr->cond, type_get_bool(NULL), NULL)) {
        if (!type_is_invalid(expr->cond->type)) {
            report_error(&expr->expr.span,
                         "Condition must be 'bool', but got '%pT'",
                         expr->cond->type);
            expr->cond->type = type_get_invalid();
        }
        ok = false;
    }

    state->loop_depth++;
    if (!checker_expr(state, expr->body, NULL)) {
        ok = false;
    }
    state->loop_depth--;

    if (ok && EXPR_IS_BLOCK(expr->body) &&
        EXPR_AS_BLOCK(expr->body)->yield_type) {
        report_error(&expr->body->span,
                     "Cannot yield from a while body");
        ok = false;
    }

    if (!ok) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = TYPE_IS_NEVER(expr->cond->type)
                    ? type_get_never(NULL)
                    : type_get_void(NULL);
    return true;
}

static bool
checker_expr_break(struct checker *state, struct expr *expr)
{
    bool ok = true;

    if (state->loop_depth == 0) {
        report_error(&expr->span,
                     "Cannot break outside of a loop");
        ok = false;
    }

    expr->type = ok ? type_get_never(NULL) : type_get_invalid();
    return ok;
}

static bool
checker_expr_continue(struct checker *state, struct expr *expr)
{
    bool ok = true;

    if (state->loop_depth == 0) {
        report_error(&expr->span,
                     "Cannot continue outside of a loop");
        ok = false;
    }

    expr->type = ok ? type_get_never(NULL) : type_get_invalid();
    return ok;
}

static bool
checker_expr(struct checker *state, struct expr *expr,
             struct type *target)
{
    if (!checker_expr_attrs(state, expr->attrs, "expressions", NULL, NULL)) {
        expr->type = type_get_invalid();
        return false;
    }

    if (target) {
        /*
         * Safe coerce default for special types
         */
        if (type_is_invalid(target) ||
            type_is_untyped(target) ||
            TYPE_IS_NEVER(target))
            target = NULL;
    }

    switch (expr->tag) {
        case EXPR_LITERAL:
            return checker_expr_literal(state, expr);

        case EXPR_IDENT:
            return checker_expr_ident(state, EXPR_AS_IDENT(expr));

        case EXPR_BINOP:
            return checker_expr_binop(state, EXPR_AS_BINOP(expr), target);

        case EXPR_UNOP:
            return checker_expr_unop(state, EXPR_AS_UNOP(expr), target);

        case EXPR_CALL:
            return checker_expr_call(state, EXPR_AS_CALL(expr));

        case EXPR_INDEX:
            return checker_expr_index(state, EXPR_AS_INDEX(expr));

        case EXPR_ACCESS:
            return checker_expr_access(state, EXPR_AS_ACCESS(expr));

        case EXPR_ARRAY:
            return checker_expr_array(state, EXPR_AS_ARRAY(expr), target);

        case EXPR_STRUCT:
            return checker_expr_struct(state, EXPR_AS_STRUCT(expr), target);

        case EXPR_SIG:
            report_error(&expr->span,
                         "Anonymous signature cannot be used as a value");
            expr->type = type_get_invalid();
            return false;

        case EXPR_MACRO:
            return checker_expr_macro(state, EXPR_AS_MACRO(expr), target);

        case EXPR_BLOCK:
            return checker_expr_block(state, EXPR_AS_BLOCK(expr), target);

        case EXPR_IF:
            return checker_expr_if(state, EXPR_AS_IF(expr), target);

        case EXPR_RETURN:
            return checker_expr_return(state, EXPR_AS_RETURN(expr));

        case EXPR_YIELD:
            return checker_expr_yield(state, EXPR_AS_YIELD(expr));

        case EXPR_WHILE:
            return checker_expr_while(state, EXPR_AS_WHILE(expr));

        case EXPR_BREAK:
            return checker_expr_break(state, expr);

        case EXPR_CONTINUE:
            return checker_expr_continue(state, expr);

        default:
            IMPOSSIBLE("Unexpected expression tag: %d", expr->tag);
    }
}

/*
 * Declarations
 */
static bool checker_register_decl(struct checker *state, struct decl *decl);

static bool checker_validate_module(struct checker *state,
                                    struct decl_module *mod);

static bool checker_validate_file(struct checker *state, struct modfile *file);

static bool
checker_register_binding(struct checker *state, struct decl *decl,
                         struct symbol *sym)
{
    struct binding *bind;

    if (sym == symbol_underscore) {
        report_error(&decl->span,
                     "Identifier '_' cannot be used as a declaration name");
        return false;
    }

    /*
     * Duplicates are reported, but then we push them anyway
     * This way, we can check their inner nodes in the validate step
     */

    bind = scope_lookup_local(state->curr_scope, sym);
    if (!bind)
        return true;

    report_error(&decl->span,
                 "Redefinition of symbol '%pS'", sym);

    INVARIANT(bind->local_decl,
              "Existing binding is missing its local declaration");
    report_info(&bind->local_decl->span,
                "Symbol '%pS' was originally declared here",
                bind->sym);
    return false;
}

static struct symbol *
checker_import_target(struct checker *state, struct expr *path)
{
    struct expr_access *access;

    if (!checker_expr_attrs(state, path->attrs, "imports", NULL, NULL))
        return NULL;

    if (EXPR_IS_IDENT(path)) {
        return EXPR_AS_IDENT(path)->sym;
    }

    if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);

        /*
         * Macro callees are module-reference prefixes validated on
         * resolution; they are not valid import targets on their own.
         */
        if (!EXPR_IS_MACRO(access->op) &&
            !checker_import_target(state, access->op))
            return NULL;

        return access->field;
    }

    return NULL;
}

static bool
checker_decl_import(struct checker *state, struct decl_import *decl)
{
    struct expr_struct *extract;
    struct expr *path, *value;
    struct symbol *target, *local, *orig;
    struct binding *bind;
    size_t i;
    bool ok = true;

    extract = EXPR_IS_STRUCT(decl->expr)
            ? EXPR_AS_STRUCT(decl->expr)
            : NULL;

    if (extract && !checker_expr_attrs(state, extract->expr.attrs,
                                       "imports", NULL, NULL)) {
        ok = false;
    }

    path = extract ? extract->op : decl->expr;
    if (!path)
        return false;

    if (EXPR_IS_MACRO(path)) {
        report_error(&path->span,
                     "Import path must name a module member");
        return false;
    }

    target = checker_import_target(state, path);
    if (!target)
        return false;

    /*
     * For simple imports (import A.B.C) we just register a stub of the target
     */
    if (!extract) {
        if (!checker_register_binding(state, &decl->decl, target))
            return false;

        /*
         * Differently from other declarations, don't push duplicate imports
         * into scope unconditionally to avoid snowballing errors
         */
        bind = scope_push(state->curr_scope, target, kind_get_invalid(), &decl->decl, 0);
        return ok;
    }

    /*
     * Validate an import with empty extraction, then reject it
     */
    if (extract->fields_count == 0) {
        if (!checker_register_binding(state, &decl->decl, target))
            return false;

        report_error(&path->span,
                     "Import extraction must contain at least a member");
        return false;
    }

    /*
     * For imports that extract values (import A.B.C {foo = bar; baz})
     * we need to register everything with the respective import_sym
     */
    for (i = 0; i < extract->fields_count; i++) {
        INVARIANT(extract->fields[i].name,
                  "Import field was not validated by shaper");

        value = extract->fields[i].value;
        local = extract->fields[i].name;
        orig = local;

        if (extract->fields[i].tag == TOKEN_COLON) {
            ok = false;
            continue;
        }

        if (value) {
            if (!EXPR_IS_IDENT(value)) {
                ok = false;
                continue;
            }
            if (!checker_expr_attrs(state, value->attrs, "imports",
                                    NULL, NULL)) {
                ok = false;
                continue;
            }
            orig = EXPR_AS_IDENT(value)->sym;
        }

        if (!checker_register_binding(state, &decl->decl, local)) {
            ok = false;
            continue;
        }

        bind = scope_push(state->curr_scope, local, kind_get_invalid(),
                          &decl->decl, 0);
        bind->import_sym = orig;
    }

    return ok;
}

static bool
checker_decl_var(struct checker *state, struct decl_var *decl)
{
    bool ok = true;

    if (decl->decl.name_expr != NULL &&
        !checker_expr_attrs(state, decl->decl.name_expr->attrs,
                            "declaration names", NULL, NULL)) {
        ok = false;
    }

    if (decl->decl.name_expr != NULL && decl->decl.name == NULL) {
        ok = false;
    }

    /*
     * The user could have provided an explicit type
     */
    if (!checker_resolve_type(state, decl->type_expr, &decl->type)) {
        ok = false;
    } else if (decl->type && !type_is_invalid(decl->type) &&
               type_is_comptime(decl->type) && !state->ct_depth) {
        report_error(&decl->decl.span,
                     "Variable '%pS' has compile-time type '%pT'",
                     decl->decl.name, decl->type);
        ok = false;
        decl->type = type_get_invalid();
    } else if (decl->type && !type_is_invalid(decl->type) &&
               !type_is_sized(decl->type)) {
        report_error(&decl->decl.span,
                     "Variable '%pS' has unsized type '%pT', consider using a pointer instead",
                     decl->decl.name, decl->type);
        ok = false;
        decl->type = type_get_invalid();
    }

    if (decl->value) {
        if (!decl->type) {
            if (!checker_expr_typed(state, decl->value, NULL, NULL)) {
                if (!type_is_invalid(decl->value->type)) {
                    report_error(&decl->value->span,
                                 "Cannot infer type of variable '%pS'",
                                 decl->decl.name);
                }
                ok = false;
                decl->type = type_get_invalid();
            } else {
                if (type_is_invalid(decl->value->type)) {
                    ok = false;
                }
                decl->type = decl->value->type;
            }
        } else {
            /*
             * When type annotation are provided, use bidirectional checking
             */
            if (!checker_expr_typed(state, decl->value, decl->type, NULL)) {
                if (!type_is_invalid(decl->type) &&
                    !type_is_invalid(decl->value->type)) {
                    report_error(&decl->decl.span,
                                 "Cannot initialize variable of type '%pT' with type '%pT'",
                                 decl->type, decl->value->type);
                }
                ok = false;
            } else if (type_is_invalid(decl->value->type)) {
                ok = false;
            }
        }
    } else {
        report_error(&decl->decl.span,
                     "Variable '%pS' requires an initializer",
                     decl->decl.name);
        ok = false;

        if (!decl->type) {
            decl->type = type_get_invalid();
        }
    }

    if (!type_is_invalid(decl->type)) {
        if (!type_is_sized(decl->type)) {
            report_error(&decl->decl.span,
                         "Variable '%pS' has unsized type '%pT', consider using a pointer instead",
                         decl->decl.name, decl->type);
            ok = false;
            decl->type = type_get_invalid();
        } else if (!state->ct_depth && type_is_comptime(decl->type)) {
            report_error(&decl->decl.span,
                         "Variable '%pS' has compile-time type '%pT'",
                         decl->decl.name, decl->type);
            ok = false;
            decl->type = type_get_invalid();
        }
    }

    // TODO: Allow underscore redefinition? (var _ = ...)
    if (decl->decl.name != NULL && decl->decl.name != symbol_underscore) {
        decl->slot = checker_local_push(state, decl->decl.name, decl->type,
                                        decl->mutable);
    }
    return ok;
}

static bool
checker_register_module(struct checker *state, struct decl_module *decl)
{
    struct expr_block *block;
    size_t i;
    bool ok = true;

    if (!decl->block || !EXPR_IS_BLOCK(decl->block)) {
        report_error(&decl->decl.span,
                     "Module '%pS' has a malformed body",
                     decl->decl.name);
        return false;
    }

    block = EXPR_AS_BLOCK(decl->block);
    for (i = 0; i < block->items_count; i++) {
        if (!checker_register_decl(state, block->items[i])) {
            ok = false;
        }
    }

    return ok;
}

static bool
checker_register_sig(struct checker *state, struct decl_sig *decl)
{
    struct expr_block *block;
    struct decl *item;
    struct decl_proc *proc;
    struct decl_macro *macro;
    struct decl_var *var;
    size_t i;
    bool ok = true;

    if (!decl->block || !EXPR_IS_BLOCK(decl->block)) {
        report_error(&decl->decl.span,
                     "Signature '%pS' has a malformed body",
                     decl->decl.name);
        return false;
    }

    block = EXPR_AS_BLOCK(decl->block);
    for (i = 0; i < block->items_count; i++) {
        item = block->items[i];
        if (item->name_expr != NULL && item->name == NULL) {
            ok = false;
            continue;
        }

        switch (item->tag) {
            case DECL_PROC:
                proc = DECL_AS_PROC(item);
                if (proc->body) {
                    report_error(&item->span,
                                 "Procedure '%pS' in signature cannot have a body",
                                 proc->decl.name);
                    ok = false;
                }
                break;

            case DECL_VAR:
                var = DECL_AS_VAR(item);
                if (!var->type && !var->type_expr) {
                    report_error(&item->span,
                                 "Variable '%pS' in signature must have a type",
                                 var->decl.name);
                    ok = false;
                    var->type = type_get_invalid();
                }

                if (var->value) {
                    report_error(&item->span,
                                 "Variable '%pS' in signature cannot have an initializer",
                                 var->decl.name);
                    ok = false;
                    var->type = type_get_invalid();
                }
                break;

            case DECL_MACRO:
                macro = DECL_AS_MACRO(item);
                if (macro->body) {
                    report_error(&item->span,
                                 "Macro '@%pS' in signature cannot have a body",
                                 macro->decl.name);
                    ok = false;
                }
                break;

            case DECL_TYPE:
            case DECL_ATTR:
                break;

            case DECL_STRUCT:
                report_error(&item->span,
                             "Struct declarations are not allowed inside signature, use 'type' instead");
                ok = false;
                continue;

            case DECL_IMPORT:
                report_error(&item->span,
                             "Imports are not allowed inside signature");
                ok = false;
                continue;

            default:
                report_error(&item->span,
                             "Declaration of this kind is not allowed inside signature");
                ok = false;
                continue;
        }

        if (!checker_register_decl(state, item)) {
            ok = false;
        }
    }

    return ok;
}

static bool
checker_seal_file(struct checker *state, struct decl_module *mod)
{
    struct decl_module *file_mod;

    /*
     * Reject if the module is not in a file context
     */
    if (!SCOPE_IS_FILE(state->curr_scope) ||
        !state->curr_scope->decl ||
        !DECL_IS_MODULE(state->curr_scope->decl)) {
        report_error(&mod->decl.span,
                     "Nested module '%pS' must have a body",
                     mod->decl.name);
        return false;
    }

    file_mod = DECL_AS_MODULE(state->curr_scope->decl);
    if (mod->decl.name != file_mod->decl.name) {
        report_error(&mod->decl.span,
                     "Module header '%pS' does not match file module name '%pS'",
                     mod->decl.name, file_mod->decl.name);
        return false;
    }

    if (!mod->module.sig && !mod->module.sig_expr) {
        report_error(&mod->decl.span,
                     "Module header '%pS' must specify a signature",
                     mod->decl.name);
        return false;
    }

    if (file_mod->module.sig || file_mod->module.sig_expr) {
        report_error(&mod->decl.span,
                     "Duplicate signature specification for module '%pS'",
                     mod->decl.name);

        report_info(&file_mod->decl.span,
                    "Signature for module '%pS' was previously specified here",
                    mod->decl.name);
        return false;
    }

    file_mod->module.sig_expr = mod->module.sig_expr;
    file_mod->module.sig = mod->module.sig;
    file_mod->decl.span = mod->decl.span;
    return true;
}

static bool
checker_register_decl(struct checker *state, struct decl *decl)
{
    struct decl_proc *proc;
    struct decl_struct *strukt;
    struct decl_type *d_type;
    struct decl_module *mod;
    struct decl_sig *sig;
    struct decl_var *var;
    struct decl_attr *attr;
    struct decl_macro *macro;
    struct scope *saved, *scope;
    struct binding *bind;
    struct symbol *prefix;
    bool ok = true;

    if (decl->name_expr != NULL &&
        !checker_expr_attrs(state, decl->name_expr->attrs,
                            "declaration names", NULL, NULL)) {
        ok = false;
    }

    if (decl->name_expr != NULL && decl->name == NULL) {
        return false;
    }

    switch (decl->tag) {
        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            if (!checker_register_binding(state, decl, proc->decl.name)) {
                ok = false;
            }

            if (!proc->out && !proc->out_expr) {
                proc->out = type_get_void(NULL);
            }

            if (state->curr_scope->decl &&
                DECL_IS_SIG(state->curr_scope->decl)) {
                /*
                 * Procs inside a signature should not be linked
                 */
                bind = scope_push(state->curr_scope, proc->decl.name,
                                  kind_get_value(), decl, 0);
            } else if (!proc->body) {
                // XXX: do this with attrs/#extern
                bind = scope_push(state->curr_scope, proc->decl.name,
                                  kind_get_value(), decl,
                                  BIND_LINKED | BIND_EMIT | BIND_EXTERN);
            } else if (!strcmp(proc->decl.name->str, "main")) {
                // XXX: do this with attrs/#export
                bind = scope_push(state->curr_scope, proc->decl.name,
                                  kind_get_value(), decl,
                                  BIND_LINKED | BIND_EMIT | BIND_EXPORT);
            } else {
                bind = scope_push(state->curr_scope, proc->decl.name,
                                  kind_get_value(), decl,
                                  BIND_LINKED | BIND_EMIT);
            }

            decl->bind = bind;
            return ok;

        case DECL_STRUCT:
            strukt = DECL_AS_STRUCT(decl);
            if (!checker_register_binding(state, decl, strukt->decl.name)) {
                ok = false;
            }

            bind = scope_push(state->curr_scope, strukt->decl.name,
                              kind_get_type(), decl,
                              BIND_LINKED | BIND_EMIT);
            decl->bind = bind;
            return ok;

        case DECL_TYPE:
            d_type = DECL_AS_TYPE(decl);
            if (!checker_register_binding(state, decl, d_type->decl.name)) {
                ok = false;
            }

            bind = scope_push(state->curr_scope, d_type->decl.name,
                              kind_get_type(), decl, 0);

            /*
             * If no alias type is given, treat as opaque
             */
            if (!d_type->type && !d_type->type_expr) {
                if (state->curr_scope->decl &&
                    DECL_IS_SIG(state->curr_scope->decl)) {
                    SCOPE_SET_FLAG(state->curr_scope, SCOPE_OPAQUE);
                }
            }
            decl->bind = bind;
            return ok;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);

            /*
             * Module declarations without a body get interpreted in a
             * special way to support sealing file-level modules
             */
            if (!mod->block) {
                return checker_seal_file(state, mod) && ok;
            }

            if (!checker_register_binding(state, decl, mod->decl.name)) {
                ok = false;
            }

            if (!mod->module.scope) {
                /*
                 * File modules are handled in checker_register_file, while
                 * module decls inherit the prefix from the enclosing scope
                 */
                prefix = symbol_mangle(state->curr_scope->prefix,
                                       mod->decl.name);

                scope = scope_make(mod->decl.name, prefix,
                                   state->curr_scope, NULL);
                mod->module.scope = scope;
                scope->decl = decl;
            }

            bind = scope_push(state->curr_scope, mod->decl.name,
                              kind_get_module(), decl, 0);
            bind->module = &mod->module;
            decl->bind = bind;

            saved = state->curr_scope;
            state->curr_scope = mod->module.scope;

            if (!checker_register_module(state, mod)) {
                ok = false;
            }

            state->curr_scope = saved;
            return ok;

        case DECL_SIG:
            sig = DECL_AS_SIG(decl);
            if (!checker_register_binding(state, decl, sig->decl.name)) {
                ok = false;
            }

            if (!sig->type) {
                /*
                 * Signature declarations always inherit the prefix from their
                 * enclosing scope just like modules
                 */
                prefix = symbol_mangle(state->curr_scope->prefix,
                                       sig->decl.name);

                scope = scope_make(sig->decl.name, prefix,
                                   state->curr_scope, NULL);
                sig->type = type_get_sig(NULL, scope);
                scope->decl = decl;
            }

            bind = scope_push(state->curr_scope, sig->decl.name,
                              kind_get_sig(), decl, 0);
            bind->type = sig->type;
            decl->bind = bind;

            saved = state->curr_scope;
            state->curr_scope = sig->type->sig.scope;

            if (!checker_register_sig(state, sig)) {
                ok = false;
            }

            state->curr_scope = saved;
            return ok;

        case DECL_IMPORT:
            return checker_decl_import(state, DECL_AS_IMPORT(decl));

        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (!checker_register_binding(state, decl, var->decl.name)) {
                ok = false;
            }

            if (state->curr_scope->decl &&
                DECL_IS_SIG(state->curr_scope->decl)) {
                /*
                 * Globals inside a signature should not be linked
                 */
                bind = scope_push(state->curr_scope, var->decl.name,
                                  kind_get_value(), decl,
                                  var->mutable ? BIND_MUTABLE : 0);
            } else {
                bind = scope_push(state->curr_scope, var->decl.name,
                                  kind_get_value(), decl,
                                  BIND_LINKED | BIND_EMIT |
                                  (var->mutable ? BIND_MUTABLE : 0));
            }

            decl->bind = bind;
            return ok;

        case DECL_EXPR:
            // TODO: Allow macro calls here
            report_error(&decl->span,
                         "Expressions are not allowed at module scope");
            return false;

        case DECL_ATTR:
            attr = DECL_AS_ATTR(decl);
            if (!checker_register_binding(state, decl, attr->decl.name)) {
                ok = false;
            }

            bind = scope_push(state->curr_scope, attr->decl.name,
                              kind_get_attr(), decl, 0);
            bind->attr = &attr->attr;
            decl->bind = bind;
            return ok;

        case DECL_MACRO:
            macro = DECL_AS_MACRO(decl);
            if (!checker_register_binding(state, decl, macro->decl.name)) {
                ok = false;
            }

            if (!macro->out && !macro->out_expr) {
                macro->out = type_get_expr(NULL);
            }

            bind = scope_push(state->curr_scope, macro->decl.name,
                              kind_get_macro(), decl, 0);
            bind->macro = &macro->macro;
            decl->bind = bind;
            return ok;

        default:
            IMPOSSIBLE("Unexpected declaration tag: %d", decl->tag);
    }
}

static bool
checker_register_file(struct checker *state, struct modfile *file)
{
    struct decl_module *mod;
    struct binding *bind;
    struct scope *saved, *scope;
    bool ok;

    if (file->registered)
        return true;

    file->registered = true;
    ok = shaper_decl(file->decl);

    mod = DECL_AS_MODULE(file->decl);
    if (!mod->module.scope) {
        /*
         * Principal modules calculate their prefix from their file path
         */
        scope = scope_make(mod->decl.name, file->prefix,
                           state->root_scope, file);
        SCOPE_SET_FLAG(scope, SCOPE_FILE);
        mod->module.scope = scope;
        scope->decl = file->decl;

        bind = binding_make(scope, mod->decl.name, kind_get_module(),
                            file->decl, 0);
        bind->module = &mod->module;
        bind->resolve = RESOLVE_DONE;
        mod->decl.bind = bind;
    }

    saved = state->curr_scope;
    state->curr_scope = mod->module.scope;

    if (!checker_register_module(state, mod)) {
        ok = false;
    }

    state->curr_scope = saved;
    return ok;
}

static bool
checker_validate_var(struct checker *state, struct decl_var *var)
{
    enum eval_status status;

    status = eval_cache_value(&state->eval, var->value, true);
    switch (status) {
        case EVAL_OK:
            return true;

        case EVAL_ERROR:
            if (!type_is_invalid(var->value->type)) {
                report_info(&var->value->span,
                             "Global variable '%pS' does not have a constant initializer",
                             var->decl.name);
            }
            return false;

        default:
            IMPOSSIBLE("Unexpected evaluation status: %d", status);
    }
}

static bool
checker_validate_decl(struct checker *state, struct decl *decl)
{
    struct decl_module *mod;
    struct decl_proc *proc;
    struct decl_macro *macro;
    struct decl_var *var;
    struct param *ptr;
    struct local_frame frame;
    size_t i;
    bool ok = true;

    switch (decl->tag) {
        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (!mod->block) {
                /*
                 * Should be already reported by register at this point
                 */
                return true;
            }

            INVARIANT(mod->module.scope, "Nested module is missing its scope");
            if (!mod->module.scope) {
                report_error(&decl->span,
                             "Module '%pS' was not registered",
                             mod->decl.name);
                return false;
            }

            return checker_validate_module(state, mod);

        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (type_is_invalid(var->type))
                return false;

            if (BIND_IS_EXTERN(var->decl.bind)) {
                if (var->value) {
                    report_error(&var->value->span,
                                 "External variable '%pS' cannot have an initializer",
                                 var->decl.name);
                    return false;
                }
                if (!checker_resolve_layout(state, var->type))
                    return false;
                if (!type_is_inhabited(var->type)) {
                    report_error(&var->decl.span,
                                 "External variable '%pS' has uninhabited type '%pT'",
                                 var->decl.name, var->type);
                    return false;
                }
                return true;
            }

            if (!var->value) {
                report_error(&var->decl.span,
                             "Global variable '%pS' requires an initializer",
                             var->decl.name);
                return false;
            }

            checker_local_begin(state, &frame, NULL);
            if (var->decl.bind && BIND_IS_COMPTIME(var->decl.bind))
                state->ct_depth++;
            if (!checker_expr_typed(state, var->value, var->type, NULL)) {
                if (!type_is_invalid(var->value->type)) {
                    report_error(&var->value->span,
                                 "Cannot initialize variable of type '%pT' with type '%pT'",
                                 var->type, var->value->type);
                }
                if (var->decl.bind && BIND_IS_COMPTIME(var->decl.bind))
                    state->ct_depth--;
                checker_local_end(state, &frame);
                return false;
            }

            ok = checker_validate_var(state, var);
            if (var->decl.bind && BIND_IS_COMPTIME(var->decl.bind))
                state->ct_depth--;
            checker_local_end(state, &frame);
            return ok;

        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            INVARIANT(proc->out, "Procedure is missing its return type");

            // TODO: Validate even extern functions
            if (!proc->body)
                return true;

            INVARIANT(proc->args_count == 0 || proc->args,
                      "Procedure parameters were not lowered by shaper");

            checker_local_begin(state, &frame, proc->out);
            for (i = 0; i < proc->args_count; i++) {
                ptr = &proc->args[i];
                if (ptr->name != symbol_underscore) {
                    ptr->slot = checker_local_push(state, ptr->name, ptr->type, false);
                }
            }

            if (proc->decl.bind && BIND_IS_COMPTIME(proc->decl.bind))
                state->ct_depth++;
            ok = checker_expr(state, proc->body, NULL);
            if (proc->decl.bind && BIND_IS_COMPTIME(proc->decl.bind))
                state->ct_depth--;
            checker_local_end(state, &frame);

            if (ok && EXPR_IS_BLOCK(proc->body) &&
                EXPR_AS_BLOCK(proc->body)->yield_type) {
                report_error(&proc->body->span,
                             "Cannot yield from a procedure body");
                ok = false;
            }

            if (ok && !type_is_invalid(proc->out) && !TYPE_IS_VOID(proc->out)
                   && !expr_returns(proc->body)) {
                report_error(&decl->span,
                             "Procedure '%pS' does not return a value on all branches",
                             proc->decl.name);
                ok = false;
            }
            return ok;

        case DECL_MACRO:
            macro = DECL_AS_MACRO(decl);
            if (!macro->body) {
                if (!state->curr_scope->decl ||
                    !DECL_IS_SIG(state->curr_scope->decl)) {
                    report_error(&decl->span,
                                 "Macro '@%pS' must have a body outside of signatures",
                                 macro->decl.name);
                    return false;
                }
                return true;
            }

            for (i = 0; i < macro->args_count; i++) {
                if (type_is_invalid(macro->args[i].type))
                    return false;
            }

            if (type_is_invalid(macro->out))
                return false;

            if (!TYPE_IS_EXPR(macro->out) && !TYPE_IS_DECL(macro->out)) {
                report_error(&decl->span,
                             "Macro '@%pS' has non-expression return type '%pT'",
                             macro->decl.name, macro->out);
                ok = false;
            }

            checker_local_begin(state, &frame, macro->out);
            for (i = 0; i < macro->args_count; i++) {
                ptr = &macro->args[i];
                if (ptr->name != symbol_underscore) {
                    ptr->slot = checker_local_push(state, ptr->name,
                                                   ptr->type, false);
                }
            }

            state->ct_depth++;
            if (!checker_expr(state, macro->body, NULL)) {
                ok = false;
            }
            state->ct_depth--;
            checker_local_end(state, &frame);

            if (ok && EXPR_IS_BLOCK(macro->body) &&
                EXPR_AS_BLOCK(macro->body)->yield_type) {
                report_error(&macro->body->span,
                             "Cannot yield from a macro body");
                ok = false;
            }

            if (ok && !type_is_invalid(macro->out) &&
                !TYPE_IS_VOID(macro->out) &&
                !expr_returns(macro->body)) {
                report_error(&decl->span,
                             "Macro '%pS' does not return a value on all branches",
                             macro->decl.name);
                ok = false;
            }
            return ok;

        default:
            return true;
    }

    return ok;
}

static bool
checker_validate_binding_span(struct checker *state, struct binding *bind,
                              const struct span *span)
{
    struct decl_module *mod;
    struct scope *saved;
    size_t saved_ct_depth;
    bool ok = true;

    if (bind->validate == VALIDATE_DONE)
        return true;

    if (bind->validate == VALIDATE_INVALID)
        return false;

    if (bind->resolve != RESOLVE_DONE &&
        !checker_resolve_binding_span(state, bind, span)) {
        bind->validate = VALIDATE_INVALID;
        return false;
    }

    INVARIANT(bind->local_decl,
              "Non-builtin binding is missing its local declaration");

    if (DECL_IS_IMPORT(bind->local_decl)) {
        if (!bind_is_valid(bind)) {
            bind->validate = VALIDATE_INVALID;
            return false;
        }

        INVARIANT(bind->decl,
                  "Import binding is missing its target declaration");

        if (bind->decl->bind) {
            ok = checker_validate_binding_span(state, bind->decl->bind,
                                               span);
        } else if (DECL_IS_MODULE(bind->decl)) {
            mod = DECL_AS_MODULE(bind->decl);
            if (mod->module.scope && mod->module.scope->file) {
                ok = checker_validate_file(state, mod->module.scope->file);
            } else {
                ok = checker_validate_decl(state, bind->decl);
            }
        }

        bind->validate = ok ? VALIDATE_DONE : VALIDATE_INVALID;
        return ok;
    }

    if (bind->validate == VALIDATE_PENDING) {
        if (DECL_IS_MODULE(bind->local_decl) ||
            DECL_IS_PROC(bind->local_decl))
            return true;

        if (DECL_IS_MACRO(bind->local_decl)) {
            report_error(span ? span : &bind->local_decl->span,
                         "Recursive macro expansion of '@%pS'",
                         bind->sym);
            bind->validate = VALIDATE_INVALID;
            return false;
        }

        report_error(span ? span : &bind->local_decl->span,
                     "Cyclic definition involving symbol '%pS'",
                     bind->sym);

        report_info(&bind->local_decl->span,
                    "Symbol '%pS' was originally declared here",
                    bind->sym);

        bind->validate = VALIDATE_INVALID;
        return false;
    }

    saved = state->curr_scope;
    state->curr_scope = bind->scope;
    saved_ct_depth = state->ct_depth;
    state->ct_depth = BIND_IS_COMPTIME(bind) ? 1 : 0;

    bind->validate = VALIDATE_PENDING;
    ok = checker_validate_decl(state, bind->decl);
    if (bind->validate == VALIDATE_INVALID)
        ok = false;
    bind->validate = ok ? VALIDATE_DONE : VALIDATE_INVALID;

    state->ct_depth = saved_ct_depth;
    state->curr_scope = saved;
    return ok;
}

static bool
checker_validate_binding(struct checker *state, struct binding *bind)
{
    return checker_validate_binding_span(state, bind, NULL);
}

static bool
checker_validate_module(struct checker *state, struct decl_module *mod)
{
    struct scope *scope, *saved;
    struct binding *bind;
    bool ok = true;

    scope = mod->module.scope;
    saved = state->curr_scope;
    state->curr_scope = scope;

    for (bind = scope->head; bind != NULL; bind = bind->next) {
        INVARIANT(bind->local_decl,
                  "Module binding is missing its local declaration");
        if (DECL_IS_IMPORT(bind->local_decl))
            continue;

        if (!checker_validate_binding(state, bind))
            ok = false;
    }

    state->curr_scope = saved;
    return ok;
}

static bool
checker_validate_file(struct checker *state, struct modfile *file)
{
    return checker_validate_decl(state, file->decl);
}

static bool
checker_resolve_file(struct checker *state, struct modfile *file)
{
    struct decl_module *mod;

    if (file->resolved)
        return true;

    file->resolved = true;

    mod = DECL_AS_MODULE(file->decl);
    if (!mod->module.scope) {
        report_error(&mod->decl.span,
                     "Module '%s' was not registered before resolution",
                     file->abs_path);
        return false;
    }

    return checker_resolve_module(state, mod);
}

bool
checker_modcache(struct checker *state)
{
    struct modfile *file;
    size_t i;
    bool ok = true;

    /*
     * Register all declarations recursively (the list grows as we go)
     */
    for (i = 0; i < state->cache->mods_count; i++) {
        file = &state->cache->mods[i];
        if (!checker_register_file(state, file)) {
            ok = false;
        }
    }

    /*
     * Resolve bindings starting from the root modules
     */
    for (i = 0; i < state->cache->mods_count; i++) {
        file = &state->cache->mods[i];
        if (!checker_resolve_file(state, file)) {
            ok = false;
        }
    }

    /*
     * Validate AST bodies (proc, modules, etc)
     */
    for (i = 0; i < state->cache->mods_count; i++) {
        file = &state->cache->mods[i];
        if (!checker_validate_file(state, file)) {
            ok = false;
        }
    }

    INVARIANT(state->locals_count == 0 && state->locals_base == 0,
              "Local frame stack was not fully popped");
    return ok;
}

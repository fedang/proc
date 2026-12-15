#include "sig.h"
#include "report.h"

bool
sig_binding_visible(const struct scope *scope, struct binding *bind,
                    struct span span)
{
    struct type *sig;
    struct decl *orig;

    if (!BIND_IS_SEALED(bind) || scope_contained(scope, bind->scope))
        return true;

    assert(DECL_IS_MODULE(bind->scope->decl));
    sig = DECL_AS_MODULE(bind->scope->decl)->sig;
    assert(TYPE_IS_SIG(sig));

    if (sig->sig.scope->name) {
        report_error(&span,
                     "Symbol '%pS' is not exposed by signature '%pS' of module '%pS'\n",
                     bind->sym, sig->sig.scope->name, bind->scope->name);
    } else {
        report_error(&span,
                     "Symbol '%pS' is not exposed by anonymous signature of module '%pS'\n",
                     bind->sym, bind->scope->name);
    }

    report_info(&sig->sig.scope->decl->span,
               "Module '%pS' is sealed by signature declared here\n",
               bind->scope->name);

    orig = bind->orig_decl ? bind->orig_decl : bind->decl;
    if (orig) {
        report_info(&orig->span,
                   "Symbol '%pS' was declared in module '%pS' here\n",
                   bind->sym, bind->scope->name);
    }

    return false;

}

bool
sig_forward_decls(struct scope *scope, struct scope *sig_scope)
{
    struct binding *bind, *sig_bind;

    /*
     * Forward complete types and constants from the signature into the
     * module scope if they were not explicitly redeclared
     */
    for (sig_bind = sig_scope->head; sig_bind != NULL; sig_bind = sig_bind->next) {
        if (sig_bind->resolved != RESOLVE_DONE)
            continue;

        if (BIND_IS_TYPE(sig_bind)) {
            if (sig_bind->decl && DECL_IS_TYPE(sig_bind->decl) &&
                !DECL_AS_TYPE(sig_bind->decl)->type)
                continue;
        } else if (BIND_IS_CONST(sig_bind)) {
            if (!sig_bind->decl || !DECL_IS_CONST(sig_bind->decl) ||
                !DECL_AS_CONST(sig_bind->decl)->value)
                continue;
        } else {
            continue;
        }

        if (scope_lookup_local(scope, sig_bind->sym))
            continue;

        /*
         * When the signature has no opaque types, forwarded declarations can
         * be bound directly, otherwise delay resolution to rebind opaques
         */
        bind = scope_push(scope, sig_bind->sym,
                          SCOPE_IS_OPAQUE(sig_scope) ? NULL : sig_bind->type,
                          sig_bind->decl, sig_bind->flags);
        bind->link_sym = sig_bind->link_sym;
        bind->ctval = sig_bind->ctval;
        bind->orig_decl = sig_bind->orig_decl
                        ? sig_bind->orig_decl
                        : sig_bind->decl;

        if (!SCOPE_IS_OPAQUE(sig_scope))
            bind->resolved = RESOLVE_DONE;
    }

    return true;
}

size_t
sig_collect_unresolved(struct scratch_frame *frame, struct type *type,
                       struct scope *scope, struct scope *sig_scope)
{
    struct binding *bind, **slot;
    size_t i, count = 0;

    if (!type || !SCOPE_IS_OPAQUE(sig_scope))
        return 0;

    switch (type->tag) {
        case TYPE_OPAQUE:
            if (type->opaque.bind->scope != sig_scope)
                return 0;

            bind = scope_lookup_local(scope, type->opaque.bind->sym);
            if (bind && bind->resolved != RESOLVE_DONE) {
                slot = scratch_append(frame, sizeof(struct binding *));
                *slot = bind;
                return 1;
            }
            return 0;

        case TYPE_PTR:
            return sig_collect_unresolved(frame, type->pointer, scope,
                                          sig_scope);

        case TYPE_ARRAY:
            return sig_collect_unresolved(frame, type->array.item, scope,
                                          sig_scope);

        case TYPE_SLICE:
            return sig_collect_unresolved(frame, type->slice.item, scope,
                                          sig_scope);

        case TYPE_PROC:
            count += sig_collect_unresolved(frame, type->proc.out, scope,
                                            sig_scope);
            for (i = 0; i < type->proc.args_count; i++) {
                count += sig_collect_unresolved(frame, type->proc.args[i],
                                                scope, sig_scope);
            }
            return count;

        case TYPE_STRUCT:
            if (type->strukt.decl)
                return 0;
            for (i = 0; i < type->strukt.fields_count; i++) {
                count += sig_collect_unresolved(frame,
                                                type->strukt.fields[i].type,
                                                scope, sig_scope);
            }
            return count;

        default:
            return 0;
    }
}

struct type *
sig_rebind_type(struct type *type, struct scope *scope,
                struct scope *sig_scope, bool seal)
{
    struct binding *bind;
    struct type *item, *arg, *out, **slot;
    struct struct_field *field_slot;
    struct scratch_frame scratch;
    size_t i, j;
    bool changed;

    if (!type || !SCOPE_IS_OPAQUE(sig_scope))
        return type;

    switch (type->tag) {
        case TYPE_OPAQUE:
            if (type->opaque.bind->scope != sig_scope)
                return type;

            bind = scope_lookup_local(scope, type->opaque.bind->sym);
            if (!bind)
                return type;

            if (!seal) {
                if (!BIND_IS_TYPE(bind) || !bind->type ||
                    type_is_invalid(bind->type))
                    return type;

                return bind->type;
            }

            if (!bind->seal_type) {
                bind->seal_type = type_get_opaque(type->attr, bind);
            }
            return bind->seal_type;

        case TYPE_PTR:
            item = sig_rebind_type(type->pointer, scope, sig_scope, seal);
            if (type_same(item, type->pointer))
                return type;
            return type_get_ptr_qual(type->attr, type->quals, item);

        case TYPE_ARRAY:
            item = sig_rebind_type(type->array.item, scope, sig_scope, seal);
            if (type_same(item, type->array.item))
                return type;
            return type_get_array(type->attr, item, type->array.count);

        case TYPE_SLICE:
            item = sig_rebind_type(type->slice.item, scope, sig_scope, seal);
            if (type_same(item, type->slice.item))
                return type;
            return type_get_slice_qual(type->attr, type->quals, item);

        case TYPE_PROC:
            item = sig_rebind_type(type->proc.out, scope, sig_scope, seal);

            changed = false;
            if (!type_same(item, type->proc.out)) {
                changed = true;
                scratch_begin(&scratch);
            }

            for (i = 0; i < type->proc.args_count; i++) {
                arg = sig_rebind_type(type->proc.args[i], scope,
                                      sig_scope, seal);
                if (!changed && !type_same(arg, type->proc.args[i])) {
                    changed = true;
                    scratch_begin(&scratch);
                    for (j = 0; j < i; j++) {
                        slot = scratch_append(&scratch, sizeof(struct type *));
                        *slot = type->proc.args[j];
                    }
                }
                if (changed) {
                    slot = scratch_append(&scratch, sizeof(struct type *));
                    *slot = arg;
                }
            }

            if (!changed)
                return type;

            out = type_get_proc(type->attr, item, scratch_data(&scratch),
                                type->proc.args_count);
            scratch_end(&scratch);
            return out;

        case TYPE_STRUCT:
            if (type->strukt.decl)
                return type;

            changed = false;
            for (i = 0; i < type->strukt.fields_count; i++) {
                item = sig_rebind_type(type->strukt.fields[i].type,
                                       scope, sig_scope, seal);
                if (!changed && !type_same(item, type->strukt.fields[i].type)) {
                    changed = true;
                    scratch_begin(&scratch);
                    for (j = 0; j < i; j++) {
                        field_slot = scratch_append(&scratch, sizeof(struct struct_field));
                        *field_slot = type->strukt.fields[j];
                    }
                }
                if (changed) {
                    field_slot = scratch_append(&scratch, sizeof(struct struct_field));
                    *field_slot = type->strukt.fields[i];
                    field_slot->type = item;
                }
            }

            if (!changed)
                return type;

            out = type_get_struct(type->attr, NULL, NULL,
                                  scratch_data(&scratch),
                                  type->strukt.fields_count,
                                  type->strukt.packed);
            scratch_end(&scratch);
            return out;

        default:
            return type;
    }
}

bool
sig_check_vtable(struct type *sig, struct span span)
{
    struct scope *sig_scope;
    struct binding *bind;

    assert(TYPE_IS_SIG(sig));
    sig_scope = sig->sig.scope;
    if (!SCOPE_IS_OPAQUE(sig_scope))
        return true;

    report_error(&span,
                 "Signature '%pT' with opaque types cannot be used as a vtable\n",
                 sig);

    for (bind = sig_scope->head; bind != NULL; bind = bind->next) {
        if (BIND_IS_TYPE(bind) && bind->decl && DECL_IS_TYPE(bind->decl) &&
            !DECL_AS_TYPE(bind->decl)->type) {
            report_info(&bind->decl->span,
                        "Opaque type '%pS' was declared here\n",
                        bind->sym);
            break;
        }
    }

    return false;
}

bool
sig_binding_is_slot(const struct binding *bind)
{
    return !BIND_IS_TYPE(bind)
        && !BIND_IS_COMPTIME(bind)
        && bind->decl
        && (DECL_IS_PROC(bind->decl) || DECL_IS_VAR(bind->decl));
}

struct binding *
sig_lookup_slot(struct scope *sig_scope, struct symbol *name,
                unsigned *out_slot)
{
    struct binding *bind;
    unsigned slot = 0;

    for (bind = sig_scope->head; bind != NULL; bind = bind->next) {
        if (!sig_binding_is_slot(bind))
            continue;

        if (bind->sym == name) {
            if (out_slot)
                *out_slot = slot;
            return bind;
        }
        slot++;
    }

    return NULL;
}

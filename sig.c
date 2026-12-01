#include "sig.h"
#include "report.h"
#include "scratch.h"

bool
sig_binding_visible(const struct scope *curr_scope,
                    struct scope *scope,
                    struct binding *bind,
                    struct span span)
{
    struct type *sig;
    struct decl *orig;

    if (!BIND_IS_SEALED(bind) || scope_contained(curr_scope, scope))
        return true;

    assert(DECL_IS_MODULE(scope->decl));
    sig = DECL_AS_MODULE(scope->decl)->sig;
    assert(TYPE_IS_SIG(sig));

    report_error(&span,
                "Symbol '%pS' is not exposed by signature '%pS' of module '%pS'\n",
                bind->sym, sig->sig.scope->name, scope->name);

    report_info(&sig->sig.scope->decl->span,
               "Module '%pS' is sealed by signature '%pS' declared here\n",
               scope->name, sig->sig.scope->name);

    orig = bind->orig_decl ? bind->orig_decl : bind->decl;
    if (orig) {
        report_info(&orig->span,
                   "Symbol '%pS' was declared in module '%pS' here\n",
                   bind->sym, scope->name);
    }

    return false;

}

bool
sig_forward_types(struct scope *scope, struct scope *sig_scope)
{
    struct binding *bind, *sig_bind;
    struct decl_type *d_type;

    /*
     * Forward complete types from the signature into the module scope
     * if they were not explicitly redeclared
     */
    for (sig_bind = sig_scope->head; sig_bind != NULL; sig_bind = sig_bind->next) {
        if (!BIND_IS_TYPE(sig_bind) || sig_bind->status != RESOLVE_DONE)
            continue;

        if (sig_bind->decl && DECL_IS_TYPE(sig_bind->decl)) {
            d_type = DECL_AS_TYPE(sig_bind->decl);
            if (!d_type->type)
                continue;
        }

        if (scope_lookup_local(scope, sig_bind->sym))
            continue;

        /*
         * When the signature has no opaque types, forwarded types can be
         * bound directly, otherwise delay resolution to rebind opaques
         */
        bind = scope_push(scope, sig_bind->sym,
                          SCOPE_IS_OPAQUE(sig_scope) ? NULL : sig_bind->type,
                          sig_bind->decl, sig_bind->flags);
        bind->link_sym = sig_bind->link_sym;
        bind->orig_decl = sig_bind->orig_decl
                        ? sig_bind->orig_decl
                        : sig_bind->decl;

        if (!SCOPE_IS_OPAQUE(sig_scope))
            bind->status = RESOLVE_DONE;
    }

    return true;
}

struct type *
sig_rebind_type(struct type *type, struct scope *scope,
                struct scope *sig_scope, bool seal)
{
    struct binding *bind;
    struct type *item, *arg, *out, **slot;
    struct struct_field *field_slot;
    struct scratch_frame scratch;
    size_t i;

    if (!type)
        return NULL;

    assert(SCOPE_IS_OPAQUE(sig_scope) && "impossible");

    switch (type->tag) {
        case TYPE_OPAQUE:
            if (type->opaque.bind->scope != sig_scope)
                return type;

            bind = scope_lookup_local(scope, type->opaque.bind->sym);
            if (!bind || !BIND_IS_TYPE(bind) || !bind->type)
                return type;

            if (!seal)
                return bind->type;

            if (!bind->seal_type) {
                bind->seal_type = type_get_opaque(type->attr, bind);
            }
            return bind->seal_type;

        case TYPE_PTR:
            item = sig_rebind_type(type->pointer, scope, sig_scope, seal);
            return type_get_ptr(type->attr, item);

        case TYPE_ARRAY:
            item = sig_rebind_type(type->array.item, scope, sig_scope, seal);
            return type_get_array(type->attr, item, type->array.count);

        case TYPE_SLICE:
            item = sig_rebind_type(type->slice.item, scope, sig_scope, seal);
            return type_get_slice(type->attr, item);

        case TYPE_PROC:
            scratch_begin(&scratch);
            for (i = 0; i < type->proc.args_count; i++) {
                arg = sig_rebind_type(type->proc.args[i], scope,
                                         sig_scope, seal);
                slot = scratch_append(&scratch, sizeof(struct type *));
                *slot = arg;
            }
            item = sig_rebind_type(type->proc.out, scope, sig_scope, seal);
            out = type_get_proc(type->attr, item, scratch_data(&scratch),
                                type->proc.args_count);
            scratch_end(&scratch);
            return out;

        case TYPE_STRUCT:
            if (type->strukt.decl)
                return type;

            scratch_begin(&scratch);
            for (i = 0; i < type->strukt.fields_count; i++) {
                item = sig_rebind_type(type->strukt.fields[i].type,
                                          scope, sig_scope, seal);
                field_slot = scratch_append(&scratch, sizeof(struct struct_field));
                *field_slot = type->strukt.fields[i];
                field_slot->type = item;
            }

            out = type_get_struct(type->attr, NULL, NULL,
                                  scratch_data(&scratch),
                                  type->strukt.fields_count);
            scratch_end(&scratch);
            return out;

        default:
            return type;
    }
}

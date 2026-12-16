#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <inttypes.h>

#include "checker.h"
#include "report.h"
#include "scratch.h"
#include "sig.h"

#define TYCHK_ERROR(state, span, ...) \
    report_error(&(span), __VA_ARGS__)

#define TYCHK_WARN(state, span, ...) \
    report_warning(&(span), __VA_ARGS__)

#define TYCHK_INFO(state, span, ...) \
    report_info(&(span), __VA_ARGS__)

static void
checker_root_push(struct checker *state, const char *name, struct type *type)
{
    scope_push(state->root_scope, symbol_make(name), type, NULL, BIND_TYPE);
}

static size_t
checker_local_push(struct checker *state, struct symbol *sym,
                   struct type *type, bool is_let)
{
    size_t slot;

    if (state->locals_count >= state->locals_size) {
        state->locals_size = state->locals_size ? state->locals_size * 2 : 64;
        state->locals = realloc(state->locals,
                                state->locals_size * sizeof(struct local_var));
        assert(state->locals && "out of memory");
    }

    slot = state->next_slot++;
    state->locals[state->locals_count].sym = sym;
    state->locals[state->locals_count].type = type;
    state->locals[state->locals_count].ctval = value_make_invalid();
    state->locals[state->locals_count].slot = slot;
    state->locals[state->locals_count].is_let = is_let;
    state->locals_count++;
    return slot;
}

static void
checker_local_pop(struct checker *state, size_t n)
{
    assert(state->locals_count >= n && n >= state->locals_base && "invalid pop");
    state->locals_count = n;
}

static void
checker_local_begin(struct checker *state, struct local_frame *frame,
                    struct type *ret_type, bool in_comptime)
{
    checker_local_pop(state, 0);
    frame->loop_depth = state->loop_depth;
    frame->ret_type = state->ret_type;
    frame->locals_base = state->locals_base;
    frame->next_slot = state->next_slot;
    frame->in_comptime = state->in_comptime;

    state->loop_depth = 0;
    state->ret_type = ret_type;
    state->locals_base = state->locals_count;
    state->next_slot = 0;
    state->in_comptime = in_comptime;
}

static void
checker_local_end(struct checker *state, struct local_frame *frame)
{
    checker_local_pop(state, state->locals_base);
    state->loop_depth = frame->loop_depth;
    state->ret_type = frame->ret_type;
    state->locals_base = frame->locals_base;
    state->next_slot = frame->next_slot;
    state->in_comptime = frame->in_comptime;
}

static void
checker_builtin_attr(struct checker *state, enum builtin_attr id,
                     struct symbol *sym)
{
    struct decl *decl;
    struct binding *bind;

    decl = decl_make_attr(sym, NULL);
    bind = scope_push(state->root_scope, sym, type_get_void(NULL), decl,
                      BIND_ATTR);
    bind->orig_decl = decl;
    bind->resolved = RESOLVE_DONE;
    bind->validated = VALIDATE_DONE;
    decl->bind = bind;
    state->builtin_attrs[id] = bind;
}

void
checker_init(struct checker *state, struct modcache *cache)
{
    struct symbol *builtin_attrs[ATTR_COUNT] = {
        [ATTR_CONST] = symbol_const,
        [ATTR_VOLATILE] = symbol_volatile,
        [ATTR_EXTERN] = symbol_extern,
        [ATTR_EXPORT] = symbol_export,
        [ATTR_LINK_NAME] = symbol_link_name,
        [ATTR_SECTION] = symbol_section,
        [ATTR_ALIGN] = symbol_align,
        [ATTR_PACKED] = symbol_packed,
        [ATTR_NOINLINE] = symbol_noinline,
        [ATTR_COMPTIME] = symbol_comptime,
    };
    struct scope *root;
    size_t i;

    state->cache = cache;
    state->ret_type = NULL;
    state->loop_depth = 0;
    state->locals = NULL;
    state->locals_count = 0;
    state->locals_size = 0;
    state->locals_base = 0;
    state->next_slot = 0;
    state->links = NULL;
    state->links_count = 0;
    state->links_size = 0;

    root = scope_make(NULL, NULL, NULL, NULL);
    state->root_scope = root;
    state->curr_scope = root;
    state->in_comptime = false;
    state->in_call_callee = false;

    for (i = 0; i < ATTR_COUNT; i++)
        checker_builtin_attr(state, i, builtin_attrs[i]);

#define X(type, init) \
    checker_root_push(state, #type, init);
    TYPE_LIST(X)
#undef X

    eval_init(&state->eval, state);
}

static void
checker_links_grow(struct checker *state, size_t size)
{
    struct binding **table;
    size_t i, idx;

    table = calloc(size, sizeof(struct binding *));
    assert(table && "out of memory");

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
    size_t idx;

    /*
     * Only external and exported symbols share a flat linker namespace
     * and can collide across modules.
     */
    if (!BIND_IS_LINKED(bind) || bind->sym == symbol_underscore ||
        (!BIND_IS_EXTERN(bind) && !BIND_IS_EXPORT(bind)) ||
        !bind->type || type_is_invalid(bind->type)) {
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
                TYCHK_ERROR(state, bind->decl->span,
                            "Duplicate definition of exported symbol '%pS'\n",
                            sym);
                TYCHK_INFO(state, prev->decl->span,
                           "Previous definition of '%pS' was here\n", sym);
                return false;
            }

            if (prev->decl->tag != bind->decl->tag ||
                !type_same(bind->type, prev->type)) {
                TYCHK_ERROR(state, bind->decl->span,
    				        "Conflicting declaration for external symbol '%pS': got '%pT', expected '%pT'\n",
                            sym, bind->type, prev->type);
                TYCHK_INFO(state, prev->decl->span,
                           "Previous declaration of '%pS' was here\n", sym);
                return false;
            }

            if (BIND_IS_LET(prev) != BIND_IS_LET(bind)) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Conflicting mutability for external symbol '%pS'\n",
                            sym);
                TYCHK_INFO(state, prev->decl->span,
                           "Previous declaration of '%pS' was here\n", sym);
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

    assert(!TYPE_IS_RAW(t1) && "t1 invalid");
    assert(!TYPE_IS_RAW(t2) && "t2 invalid");
    return type_same(t1, t2);
}

/*
 * Compile time evaluation
 */
static bool checker_resolve_type(struct checker *state, struct type **type);

static bool checker_resolve_binding(struct checker *state, struct binding *bind);

static bool checker_resolve_binding_span(struct checker *state,
                                         struct binding *bind,
                                         const struct span *span);

static struct type *checker_resolve_raw(struct checker *state, struct expr *expr);

static bool checker_register_sig(struct checker *state, struct decl_sig *decl);

static bool checker_expr(struct checker *state, struct expr *expr,
                         struct type *target);

static bool checker_expr_coerce(struct checker *state, struct expr *expr,
                                struct type *target);

static bool checker_expr_infer(struct checker *state, struct expr *expr,
                               struct type *target, const char *what);

static bool checker_expr_typed(struct checker *state, struct expr *expr,
                               struct type *target, const char *what);

static bool checker_expr_macro(struct checker *state, struct expr_macro *expr,
                               struct type *target);

static struct binding *checker_attr_lookup(struct checker *state,
                                           struct attr *attr);

static bool
checker_reject_attrs(struct checker *state, struct attr *list,
                     const char *where)
{
    struct attr *attr;

    if (!list)
        return true;

    for (attr = list; attr != NULL; attr = attr->next) {
        /*
         * Resolve the application to its definition binding even though
         * nothing is accepted yet: this is the identity layer that later
         * 'attr' declarations and handlers build on.
         */
        checker_attr_lookup(state, attr);
        TYCHK_ERROR(state, attr->span,
                    "Attribute '#%pS' is not allowed on %s\n",
                    attr->name, where);
    }
    return false;
}

static bool
checker_type_quals(struct checker *state, struct attr *list,
                   bool allow_quals, unsigned *out)
{
    struct attr *attr;
    unsigned quals = TYPE_QUAL_NONE, bit;
    bool ok = true;

    for (attr = list; attr != NULL; attr = attr->next) {
        checker_attr_lookup(state, attr);
        if (attr->def == state->builtin_attrs[ATTR_CONST]) {
            bit = TYPE_QUAL_CONST;
        } else if (attr->def == state->builtin_attrs[ATTR_VOLATILE]) {
            bit = TYPE_QUAL_VOLATILE;
        } else {
            TYCHK_ERROR(state, attr->span,
                        "Attribute '#%pS' is not allowed on types\n",
                        attr->name);
            ok = false;
            continue;
        }

        if (!allow_quals) {
            TYCHK_ERROR(state, attr->span,
                        "Qualifier '#%pS' is only allowed on pointer and slice types\n",
                        attr->name);
            ok = false;
            continue;
        }

        if (quals & bit) {
            TYCHK_ERROR(state, attr->span,
                        "Duplicate attribute '#%pS'\n", attr->name);
            ok = false;
            continue;
        }

        if (attr->payload) {
            TYCHK_ERROR(state, attr->span,
                        "Attribute '#%pS' does not take arguments\n",
                        attr->name);
            ok = false;
            continue;
        }

        quals |= bit;
    }

    *out = quals;
    return ok;
}

static bool
checker_attr_string(struct checker *state, struct attr *attr,
                    struct symbol **out)
{
    struct value_string s;

    if (!attr->payload) {
        TYCHK_ERROR(state, attr->span,
                    "Attribute '#%pS' requires a string argument\n",
                    attr->name);
        return false;
    }

    if (!checker_expr(state, attr->payload, NULL) ||
        type_is_invalid(attr->payload->type))
        return false;

    switch (eval_try_ctval(&state->eval, attr->payload)) {
        case EVAL_OK:
            if (attr->payload->ctval.tag == VALUE_STRING)
                break;
            TYCHK_ERROR(state, attr->payload->span,
                        "Attribute '#%pS' expects a string constant, but got '%pT'\n",
                        attr->name, attr->payload->type);
            return false;

        case EVAL_NOT_CONST:
            TYCHK_ERROR(state, attr->payload->span,
                        "Attribute '#%pS' argument is not a compile-time constant\n",
                        attr->name);
            return false;

        case EVAL_ERROR:
            return false;

        default:
            TYCHK_ERROR(state, attr->payload->span,
                        "Unexpected control flow in attribute '#%pS' argument\n",
                        attr->name);
            return false;
    }

    s = attr->payload->ctval.string;
    if (s.len == 0) {
        TYCHK_ERROR(state, attr->payload->span,
                    "Attribute '#%pS' string cannot be empty\n",
                    attr->name);
        return false;
    }

    if (strlen(s.data) != s.len || strpbrk(s.data, "\"\n\r\\")) {
        TYCHK_ERROR(state, attr->payload->span,
                    "Attribute '#%pS' string contains invalid characters\n",
                    attr->name);
        return false;
    }

    *out = symbol_intern(s.data, s.len);
    return true;
}

static bool checker_eval_const(struct checker *state, struct expr *expr,
                               int64_t *out);

static bool checker_resolve_layout(struct checker *state, struct type *type);

static bool
checker_attr_align(struct checker *state, struct attr *attr, size_t *out)
{
    int64_t val;
    bool saved_ct, ok;

    if (!attr->payload) {
        TYCHK_ERROR(state, attr->span,
                    "Attribute '#%pS' requires an integer argument\n",
                    attr->name);
        return false;
    }

    saved_ct = state->in_comptime;
    state->in_comptime = true;
    ok = checker_expr(state, attr->payload, NULL);
    state->in_comptime = saved_ct;
    if (!ok ||
        type_is_invalid(attr->payload->type) ||
        !checker_eval_const(state, attr->payload, &val))
        return false;

    if (val <= 0 || ((uint64_t)val & ((uint64_t)val - 1)) != 0 ||
        val > (1LL << 29)) {
        TYCHK_ERROR(state, attr->payload->span,
                    "Alignment '%" PRId64 "' must be a positive power of two\n",
                    val);
        return false;
    }

    *out = (size_t)val;
    return true;
}

static bool
checker_check_var_align(struct checker *state, struct decl_var *var)
{
    if (!var->align || !var->type || type_is_invalid(var->type) ||
        !type_is_sized(var->type))
        return true;

    if (!checker_resolve_layout(state, var->type))
        return false;

    if (var->align < type_alignof(var->type)) {
        TYCHK_ERROR(state, var->decl.span,
                    "Alignment '%zu' is smaller than minimum alignment '%zu' of type '%pT'\n",
                    var->align, type_alignof(var->type), var->type);
        return false;
    }
    return true;
}

static bool
checker_struct_attrs(struct checker *state, struct attr *list,
                     const char *where, bool *out_packed, bool *out_comptime)
{
    struct attr *attr;
    bool packed = false, comptime = false, ok = true;

    for (attr = list; attr != NULL; attr = attr->next) {
        checker_attr_lookup(state, attr);
        if (out_packed && attr->def == state->builtin_attrs[ATTR_PACKED]) {
            if (packed) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            if (attr->payload) {
                TYCHK_ERROR(state, attr->span,
                            "Attribute '#%pS' does not take arguments\n",
                            attr->name);
                ok = false;
                continue;
            }
            packed = true;
        } else if (out_comptime &&
                   attr->def == state->builtin_attrs[ATTR_COMPTIME]) {
            if (comptime) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            if (attr->payload) {
                TYCHK_ERROR(state, attr->span,
                            "Attribute '#%pS' does not take arguments\n",
                            attr->name);
                ok = false;
                continue;
            }
            comptime = true;
        } else {
            TYCHK_ERROR(state, attr->span,
                        "Attribute '#%pS' is not allowed on %s\n",
                        attr->name, where);
            ok = false;
        }
    }

    if (out_packed)
        *out_packed = packed;
    if (out_comptime)
        *out_comptime = comptime;
    return ok;
}

static bool
checker_check_packed_align(struct checker *state, struct span span,
                           const struct expr *lval, struct type *type,
                           const char *what)
{
    if (!expr_is_packed_field(lval) || !type_is_sized(type))
        return true;

    if (!checker_resolve_layout(state, type))
        return false;

    if (type_alignof(type) > 1) {
        TYCHK_ERROR(state, span,
                    "Cannot %s unaligned packed field of type '%pT' (alignment %zu)\n",
                    what, type, type_alignof(type));
        return false;
    }
    return true;
}

static bool
checker_decl_attrs(struct checker *state, struct binding *bind)
{
    struct decl *decl = bind->decl;
    struct decl_proc *proc;
    struct decl_var *var;
    struct attr *attr;
    struct symbol *custom_sym = NULL, **sec_out;
    bool *seen, is_proc, has_extern = false, has_export = false;
    bool has_link_name = false, has_sym_arg = false;
    bool has_section = false, has_align = false, has_noinline = false;
    bool has_comptime = false, in_sig, ok = true;

    in_sig = bind->scope->decl && DECL_IS_SIG(bind->scope->decl);
    if (!decl->attr)
        return true;

    is_proc = DECL_IS_PROC(decl);
    proc = is_proc ? DECL_AS_PROC(decl) : NULL;
    var = is_proc ? NULL : DECL_AS_VAR(decl);

    if (in_sig) {
        for (attr = decl->attr; attr != NULL; attr = attr->next) {
            checker_attr_lookup(state, attr);
            if (is_proc && attr->def == state->builtin_attrs[ATTR_NOINLINE]) {
                if (has_noinline) {
                    TYCHK_ERROR(state, attr->span,
                                "Duplicate attribute '#%pS'\n", attr->name);
                    ok = false;
                    continue;
                }
                if (attr->payload) {
                    TYCHK_ERROR(state, attr->span,
                                "Attribute '#%pS' does not take arguments\n",
                                attr->name);
                    ok = false;
                    continue;
                }
                has_noinline = true;
                proc->noinline = true;
            } else if (attr->def == state->builtin_attrs[ATTR_COMPTIME]) {
                if (has_comptime) {
                    TYCHK_ERROR(state, attr->span,
                                "Duplicate attribute '#%pS'\n", attr->name);
                    ok = false;
                    continue;
                }
                if (attr->payload) {
                    TYCHK_ERROR(state, attr->span,
                                "Attribute '#%pS' does not take arguments\n",
                                attr->name);
                    ok = false;
                    continue;
                }
                has_comptime = true;
            } else {
                TYCHK_ERROR(state, attr->span,
                            "Attribute '#%pS' is not allowed on signature declarations\n",
                            attr->name);
                ok = false;
            }
        }
        if (has_comptime && has_noinline) {
            TYCHK_ERROR(state, decl->span,
                        "Compile-time procedure '%pS' cannot have '#noinline'\n",
                        bind->sym);
            return false;
        }
        if (has_comptime)
            BIND_SET_FLAG(bind, BIND_COMPTIME);
        return ok;
    }

    for (attr = decl->attr; attr != NULL; attr = attr->next) {
        checker_attr_lookup(state, attr);
        if (attr->def == state->builtin_attrs[ATTR_EXTERN] ||
            attr->def == state->builtin_attrs[ATTR_EXPORT]) {
            seen = attr->def == state->builtin_attrs[ATTR_EXTERN]
                 ? &has_extern : &has_export;
            if (*seen) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            *seen = true;
            if (attr->payload) {
                has_sym_arg = true;
                if (!checker_attr_string(state, attr, &custom_sym))
                    ok = false;
            }
        } else if (attr->def == state->builtin_attrs[ATTR_LINK_NAME]) {
            if (has_link_name) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            has_link_name = true;
            if (!checker_attr_string(state, attr, &custom_sym))
                ok = false;
        } else if (attr->def == state->builtin_attrs[ATTR_SECTION]) {
            if (has_section) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            has_section = true;
            sec_out = is_proc ? &proc->section : &var->section;
            if (!checker_attr_string(state, attr, sec_out))
                ok = false;
        } else if (is_proc &&
                   attr->def == state->builtin_attrs[ATTR_NOINLINE]) {
            if (has_noinline) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            if (attr->payload) {
                TYCHK_ERROR(state, attr->span,
                            "Attribute '#%pS' does not take arguments\n",
                            attr->name);
                ok = false;
                continue;
            }
            has_noinline = true;
            proc->noinline = true;
        } else if (attr->def == state->builtin_attrs[ATTR_COMPTIME]) {
            if (has_comptime) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            if (attr->payload) {
                TYCHK_ERROR(state, attr->span,
                            "Attribute '#%pS' does not take arguments\n",
                            attr->name);
                ok = false;
                continue;
            }
            has_comptime = true;
        } else if (!is_proc && attr->def == state->builtin_attrs[ATTR_ALIGN]) {
            if (has_align) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            has_align = true;
            if (!checker_attr_align(state, attr, &var->align))
                ok = false;
        } else {
            TYCHK_ERROR(state, attr->span,
                        "Attribute '#%pS' is not allowed on %s\n",
                        attr->name, is_proc ? "procedures" : "variables");
            ok = false;
        }
    }

    if (has_extern && has_export) {
        TYCHK_ERROR(state, decl->span,
                    "Cannot combine '#extern' and '#export' on '%pS'\n",
                    bind->sym);
        return false;
    }

    if (has_link_name && has_sym_arg) {
        TYCHK_ERROR(state, decl->span,
                    "Cannot combine '#link_name' with symbol argument on '#%s'\n",
                    has_extern ? "extern" : "export");
        ok = false;
    }

    if (is_proc) {
        if (has_extern && proc->body) {
            TYCHK_ERROR(state, decl->span,
                        "External procedure '%pS' cannot have a body\n",
                        proc->sym);
            return false;
        }
        if (has_export && !proc->body) {
            TYCHK_ERROR(state, decl->span,
                        "Exported procedure '%pS' must have a body\n",
                        proc->sym);
            return false;
        }
    }

    if (has_extern)
        BIND_SET_FLAG(bind, BIND_EXTERN);
    if (has_export)
        BIND_SET_FLAG(bind, BIND_EXPORT);

    if (has_section && BIND_IS_EXTERN(bind)) {
        TYCHK_ERROR(state, decl->span,
                    "External %s '%pS' cannot have '#section'\n",
                    is_proc ? "procedure" : "variable", bind->sym);
        return false;
    }

    if (has_noinline && BIND_IS_EXTERN(bind)) {
        TYCHK_ERROR(state, decl->span,
                    "External procedure '%pS' cannot have '#noinline'\n",
                    bind->sym);
        return false;
    }

    if (has_link_name && !BIND_IS_EXTERN(bind) && !BIND_IS_EXPORT(bind)) {
        TYCHK_ERROR(state, decl->span,
                    "Attribute '#link_name' requires '#extern' or '#export' on '%pS'\n",
                    bind->sym);
        return false;
    }

    if (has_comptime) {
        if (has_extern || has_export || has_link_name || has_section ||
            has_noinline || has_align) {
            TYCHK_ERROR(state, decl->span,
                        "Compile-time %s '%pS' cannot have linkage or codegen attributes\n",
                        is_proc ? "procedure" : "variable", bind->sym);
            return false;
        }
        if (is_proc && !proc->body) {
            TYCHK_ERROR(state, decl->span,
                        "Compile-time procedure '%pS' must have a body\n",
                        bind->sym);
            return false;
        }
        BIND_SET_FLAG(bind, BIND_COMPTIME);
        BIND_CLEAR_FLAG(bind, BIND_EMIT | BIND_LINKED | BIND_EXTERN | BIND_EXPORT);
    }

    if (!ok)
        return false;

    if (custom_sym) {
        bind->link_sym = custom_sym;
    } else if (BIND_IS_EXTERN(bind) || BIND_IS_EXPORT(bind)) {
        bind->link_sym = bind->sym;
    }
    return true;
}

static bool
checker_eval_const(struct checker *state, struct expr *expr, int64_t *out)
{
    if (!type_is_integer(expr->type)) {
        TYCHK_ERROR(state, expr->span,
                    "Expected integer constant expression, but got '%pT'\n",
                    expr->type);
        return false;
    }

    switch (eval_try_ctval(&state->eval, expr)) {
        case EVAL_OK:
            assert(expr->ctval.tag == VALUE_INTEGER);
            if (!value_fits_type(expr->ctval, type_get_int(NULL, 64))) {
                TYCHK_ERROR(state, expr->span,
                            "Constant value '%pV' out of range\n",
                            &expr->ctval);
                return false;
            }
            // FIXME: Don't use int64 in the checker
            *out = value_to_i64(expr->ctval);
            return true;

        case EVAL_NOT_CONST:
            TYCHK_ERROR(state, expr->span,
                        "Expression is not a compile-time constant\n");
            return false;

        case EVAL_ERROR:
            return false;

        default:
            TYCHK_ERROR(state, expr->span,
                        "Unexpected control flow in constant expression\n");
            return false;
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
    if (mod->sig && TYPE_IS_RAW(mod->sig)) {
        TYCHK_ERROR(state, span,
                    "Cyclic dependency on module '%pS' before its signature is resolved\n",
                    target_scope->name);
        return false;
    }

    return true;
}

static struct type *
checker_binding_type(struct checker *state, struct binding *bind,
                     struct span span)
{
    /*
     * Struct bindings already have their nominal type handle allocated
     * during registration. Resolving their fields should be deferred
     * until layout or field access actually requires them so pointer
     * indirections do not depend on declaration order
     */
    if (!bind->decl || !DECL_IS_STRUCT(bind->decl)) {
        if (!checker_resolve_binding_span(state, bind, &span))
            return NULL;
    }

    /*
     * If this binding was sealed by a signature and we are outside its
     * defining module's scope, return the sealed type
     */
    if (bind->seal_type && !scope_contained(state->curr_scope, bind->scope))
        return bind->seal_type;

    return bind->type;
}

static bool
checker_binding_visible(struct checker *state, struct binding *bind,
                        struct span span)
{
    /*
     * Check if the binding is visible from the current scope
     */
    return sig_binding_visible(state->curr_scope, bind, span);
}

static bool
checker_attr_resolve(struct checker *state, struct binding *bind,
                     struct span span)
{
    if (bind->decl && DECL_IS_IMPORT(bind->decl) &&
        bind->resolved != RESOLVE_DONE) {
        if (!checker_resolve_binding_span(state, bind, &span))
            return false;
    }

    return true;
}

static struct binding *
checker_attr_definition(struct checker *state, struct binding *bind,
                        struct span span)
{
    struct decl *orig_decl;

    if (!bind)
        return NULL;

    if (!checker_attr_resolve(state, bind, span))
        return NULL;

    /*
     * Attribute lookup is ordinary lexical lookup: a non-attribute
     * binding with the same name shadows an attribute just like any other
     * symbol. Attribute applications only accept bindings marked BIND_ATTR.
     */
    if (!BIND_IS_ATTR(bind))
        return NULL;

    if (!checker_binding_visible(state, bind, span))
        return NULL;

    /*
     * Canonicalize imports and aliases to the declaration binding so
     * builtin identity is stable regardless of the lookup path.
     */
    orig_decl = bind->orig_decl ? bind->orig_decl : bind->decl;
    if (orig_decl && DECL_IS_ATTR(orig_decl) && orig_decl->bind)
        bind = orig_decl->bind;

    return bind;
}

static struct scope *
checker_attr_module(struct checker *state, struct attr *attr,
                    struct scope *parent, struct symbol *segment)
{
    struct binding *bind;
    struct type *type;

    bind = parent
         ? scope_lookup_local(parent, segment)
         : scope_lookup(state->curr_scope, segment);

    if (!bind) {
        if (parent) {
            TYCHK_ERROR(state, attr->span,
                        "Module '%pS' has no member named '%pS'\n",
                        parent->name, segment);
        } else {
            TYCHK_ERROR(state, attr->span,
                        "Undefined module '%pS' in attribute path\n",
                        segment);
        }
        return NULL;
    }

    if (!checker_attr_resolve(state, bind, attr->span))
        return NULL;

    if (!checker_binding_visible(state, bind, attr->span))
        return NULL;

    type = checker_binding_type(state, bind, attr->span);
    if (!type || type_is_invalid(type))
        return NULL;

    if (!TYPE_IS_MODULE(type)) {
        TYCHK_ERROR(state, attr->span,
                    "'%pS' is not a module\n", segment);
        return NULL;
    }

    return type->module.scope;
}

/*
 * Attribute identity
 *
 * Attribute applications resolve through the normal lexical scope chain.
 * Builtin attributes are ordinary BIND_ATTR bindings in root_scope, so
 * user bindings can shadow them and user attributes can be imported and
 * queried like any other symbol. A qualified application (#mod.sub.attr)
 * walks module scopes explicitly and never reaches root_scope, which keeps
 * builtins out of qualified/imported attribute paths.
 */
static struct binding *
checker_attr_lookup(struct checker *state, struct attr *attr)
{
    struct binding *bind;
    struct scope *scope;
    size_t i;

    if (!state || !attr)
        return NULL;
    if (attr->def)
        return attr->def;
    if (attr->path_count == 0)
        return NULL;

    if (attr->path_count == 1) {
        bind = scope_lookup(state->curr_scope, attr->name);
        bind = checker_attr_definition(state, bind, attr->span);
    } else {
        scope = checker_attr_module(state, attr, NULL, attr->path[0]);
        if (!scope)
            return NULL;

        for (i = 1; i + 1 < attr->path_count; i++) {
            scope = checker_attr_module(state, attr, scope, attr->path[i]);
            if (!scope)
                return NULL;
        }

        bind = scope_lookup_local(scope, attr->name);
        if (!bind) {
            TYCHK_ERROR(state, attr->span,
                        "Module '%pS' has no attribute named '%pS'\n",
                        scope->name, attr->name);
            return NULL;
        }

        bind = checker_attr_definition(state, bind, attr->span);
    }

    if (bind) {
        attr->def = bind;
        if (!attr->scope)
            attr->scope = state->curr_scope;
    }

    return bind;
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
            assert(bind && "named struct must have a binding");

            if (bind->resolved == RESOLVE_PENDING) {
                assert(bind->scope && bind->scope->file && "root type cycle?");
                TYCHK_ERROR(state, bind->decl->span,
                            "Struct '%pS' has infinitely recursive layout\n",
                            bind->sym);

                bind->type = type_get_invalid();
                return false;
            }

            if (bind->resolved == RESOLVE_NONE &&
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
        TYCHK_ERROR(state, span,
                    "Expected a sized type, but got '%pT'\n",
                    type);
        return false;
    }

    return checker_resolve_layout(state, type);
}

static bool
checker_check_pointer(struct checker *state, struct span span,
                      struct type *pointee, const char *what)
{
    if (!type_is_sized(pointee) && !type_is_untyped(pointee)) {
        TYCHK_ERROR(state, span,
                    "Cannot %s pointer to unsized type '%pT'\n",
                    what, pointee);
        return false;
    }

    if (type_is_sized(pointee)) {
        if (!checker_resolve_layout(state, pointee))
            return false;

        if (!type_is_inhabited(pointee)) {
            TYCHK_ERROR(state, span,
                        "Cannot %s pointer to uninhabited type '%pT'\n",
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
        TYCHK_ERROR(state, span,
                    "Array size cannot be negative\n");
        return NULL;
    }

    if (!type_is_untyped(item) && count > 0 &&
        type_sizeof(item) > (size_t)INT64_MAX / count) {
        TYCHK_ERROR(state, span,
                    "Array type is too large\n");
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
        if (bind && bind->resolved == RESOLVE_NONE &&
            !checker_resolve_binding(state, bind)) {
            return false;
        }
        if (bind && type_is_invalid(bind->type))
            return true;
    }

    if (!type_field_lookup(type, name, &field_type, &index)) {
        if (TYPE_IS_SLICE(type)) {
            TYCHK_ERROR(state, span,
                        "Slices have no field named '%pS'\n",
                        name);
        } else if (TYPE_IS_RANGE(type)) {
            TYCHK_ERROR(state, span,
                        "Ranges have no field named '%pS'\n",
                        name);
        } else {
            TYCHK_ERROR(state, span,
                        "Struct '%pT' has no field named '%pS'\n",
                        type, name);
        }
        return false;
    }

    // XXX: does not support some cases, like forward field access
    if (TYPE_IS_RAW(field_type)) {
        TYCHK_ERROR(state, span,
                    "Cyclic definition involving field '%pS' of struct '%pT'\n",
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
            if (!checker_reject_attrs(state, e_arg->attr, "types") ||
                !checker_reject_attrs(state, call->op->attr, "types"))
                return NULL;
            args = call->args;
            args_count = call->args_count;
        }
    }

    out = checker_resolve_raw(state, e_out);
    if (!out || type_is_invalid(out))
        return out;

    if (!type_is_sized(out)) {
        TYCHK_ERROR(state, e_out->span,
                    "Procedure type has unsized return type '%pT'\n",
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
            TYCHK_ERROR(state, args[i]->span,
                        "Procedure parameter has unsized type '%pT', consider using a pointer instead\n",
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

static struct type *
checker_resolve_raw(struct checker *state, struct expr *expr)
{
    struct binding *bind;
    struct type *type, *field_type;
    struct expr_ident *ident;
    struct expr_unop *unop;
    struct expr_binop *binop;
    struct expr_access *access;
    struct expr_array *array;
    struct expr_struct *strukt;
    struct expr_sig *e_sig;
    struct scratch_frame scratch;
    struct struct_field *slot;
    struct expr_macro *macro;
    struct scope *sig_scope, *saved;
    struct decl *sig_decl;
    int64_t count;
    size_t i, j;
    unsigned quals;
    bool allow_quals, packed, ok;

    allow_quals = (EXPR_IS_UNOP(expr) &&
                   EXPR_AS_UNOP(expr)->unop == UNOP_DEREF)
               || (EXPR_IS_ARRAY(expr) &&
                   EXPR_AS_ARRAY(expr)->args_count == 1);
    if (!EXPR_IS_STRUCT(expr) &&
        !checker_type_quals(state, expr->attr, allow_quals, &quals))
        return NULL;

    switch (expr->tag) {
        case EXPR_IDENT:
            ident = EXPR_AS_IDENT(expr);
            if (ident->sym == symbol_underscore) {
                TYCHK_ERROR(state, expr->span,
                            "Identifier '_' cannot be used as a type\n");
                return NULL;
            }

            bind = scope_lookup(state->curr_scope, ident->sym);
            if (!bind) {
                TYCHK_ERROR(state, expr->span,
                            "Unknown type '%pS'\n",
                            ident->sym);
                return NULL;
            }

            type = checker_binding_type(state, bind, expr->span);
            if (!type || type_is_invalid(type))
                return type;

            if (!BIND_IS_TYPE(bind) && !TYPE_IS_MODULE(type)) {
                TYCHK_ERROR(state, expr->span, "'%pS' is not a type\n", ident->sym);
                return NULL;
            }

            return type;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);
            if (unop->unop != UNOP_DEREF) {
                TYCHK_ERROR(state, expr->span,
                            "Invalid unary operator in type\n");
                return NULL;
            }

            type = checker_resolve_raw(state, unop->op);
            if (!type || type_is_invalid(type))
                return type;

            if (TYPE_IS_MODULE(type)) {
                TYCHK_ERROR(state, expr->span,
                            "Cannot make a pointer type from '%pT'\n",
                            type);
                return NULL;
            }

            if (TYPE_IS_SIG(type)) {
                if (!sig_check_vtable(type, expr->span))
                    return NULL;

                for (bind = type->sig.scope->head; bind != NULL; bind = bind->next) {
                    if (sig_binding_is_slot(bind) &&
                        bind->resolved == RESOLVE_NONE &&
                        !checker_resolve_binding(state, bind)) {
                        return NULL;
                    }
                }
            }

            return type_get_ptr_qual(NULL, quals, type);

        case EXPR_BINOP:
            binop = EXPR_AS_BINOP(expr);
            if (binop->binop != BINOP_ARROW) {
                TYCHK_ERROR(state, expr->span,
                            "Invalid binary operator in type\n");
                return NULL;
            }

            return checker_resolve_arrow(state, binop->op_lhs, binop->op_rhs);

        case EXPR_INDEX:
            /*
             * Offer a tip to confused users
             */
            TYCHK_ERROR(state, expr->span,
                        "Array types are '[type, count]', not 'type[count]'\n");
            return NULL;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);

            type = checker_resolve_raw(state, access->op);
            if (!type || type_is_invalid(type))
                return type;

            if (TYPE_IS_STRUCT(type) || TYPE_IS_SLICE(type) || TYPE_IS_RANGE(type)) {
                if (!checker_resolve_field(state, expr->span, type,
                                           access->field, &field_type, NULL))
                     return NULL;

                return field_type ? field_type : type_get_invalid();
            }

            if (!TYPE_IS_MODULE(type)) {
                TYCHK_ERROR(state, expr->span,
                            "Expected a module or struct for member access, but got '%pT'\n",
                            type);
                return NULL;
            }

            if (!checker_resolve_seal(state, expr->span,
                                      state->curr_scope, type->module.scope))
                return NULL;

            bind = scope_lookup_local(type->module.scope, access->field);
            if (!bind) {
                TYCHK_ERROR(state, expr->span,
                            "Module '%pS' has no member named '%pS'\n",
                            type->module.scope->name, access->field);
                return NULL;
            }

            if (!checker_binding_visible(state, bind, expr->span))
               return NULL;

            type = checker_binding_type(state, bind, expr->span);
            if (!type || type_is_invalid(type))
                return type;

            if (!BIND_IS_TYPE(bind) && !TYPE_IS_MODULE(type)) {
                TYCHK_ERROR(state, expr->span, "'%pS' is not a type\n", access->field);
                return NULL;
            }

            return type;

        case EXPR_ARRAY:
            array = EXPR_AS_ARRAY(expr);
            if (array->args_count != 1 && array->args_count != 2) {
                TYCHK_ERROR(state, expr->span,
                            "Expected '[type]' or '[type, count]' for array/slice\n");
                return NULL;
            }

            type = checker_resolve_raw(state, array->args[0]);
            if (!type || type_is_invalid(type))
                return type;

            if (array->args_count == 1) {
                if (!type_is_sized(type)) {
                    TYCHK_ERROR(state, array->args[0]->span,
                                "Array element type '%pT' is unsized\n",
                                type);
                    return NULL;
                }
                return type_get_slice_qual(NULL, quals, type);
            }

            /*
             * We deliberatly allow untyped integers here as they are safe
             * to evaluate in the constant folder
             */
            {
                bool saved_ct, ok_cnt;
                saved_ct = state->in_comptime;
                state->in_comptime = true;
                ok_cnt = checker_expr(state, array->args[1], NULL);
                state->in_comptime = saved_ct;
                if (!ok_cnt)
                    return NULL;
            }

            if (type_is_invalid(array->args[1]->type))
                return type_get_invalid();

            if (!checker_eval_const(state, array->args[1], &count))
                return NULL;

            return checker_resolve_array(state, expr->span, type, count);

        case EXPR_STRUCT:
            strukt = EXPR_AS_STRUCT(expr);
            if (strukt->op != NULL) {
                TYCHK_ERROR(state, expr->span,
                            "Named struct literal is not a type\n");
                return NULL;
            }

            if (!checker_struct_attrs(state, expr->attr, "types", &packed,
                                      NULL))
                return NULL;

            for (i = 0; i < strukt->fields_count; i++) {
                if (!strukt->fields[i].value) {
                    TYCHK_ERROR(state, strukt->fields[i].field->expr.span,
                                "Field '%pS' of anonymous struct type has no type\n",
                                strukt->fields[i].field->sym);
                    return NULL;
                }

                if (!strukt->fields[i].colon) {
                    TYCHK_ERROR(state, expr->span,
                                "Struct type must use ':' instead of '='\n");
                    return NULL;
                }

                /*
                 * Iterate fields to prevent invalid duplicates
                 */
                for (j = 0; j < i; j++) {
                    if (strukt->fields[j].field->sym == strukt->fields[i].field->sym) {
                        TYCHK_ERROR(state, strukt->fields[i].field->expr.span,
                                    "Field '%pS' declared more than once\n",
                                    strukt->fields[i].field->sym);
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

                if (!type_is_sized(type)) {
                    TYCHK_ERROR(state, strukt->fields[i].value->span,
                                "Anonymous struct field '%pS' has unsized type '%pT'\n",
                                strukt->fields[i].field->sym, type);
                    scratch_end(&scratch);
                    return NULL;
                }

                if (!checker_resolve_layout(state, type)) {
                    scratch_end(&scratch);
                    return NULL;
                }

                slot = scratch_append(&scratch, sizeof(struct struct_field));
                slot->name = strukt->fields[i].field->sym;
                slot->type = type;
                slot->index = i;
            }

            type = type_get_struct(NULL, NULL, NULL,
                                   scratch_data(&scratch),
                                   strukt->fields_count, packed);
            scratch_end(&scratch);

            if (!type_try_sizeof(type, NULL)) {
                TYCHK_ERROR(state, expr->span,
                            "Struct type is too large\n");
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
                if (!checker_resolve_binding(state, bind))
                    ok = false;
            }

            return ok ? type : type_get_invalid();

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);
            if (macro->name == symbol_typeof) {
                if (macro->body || macro->args_count != 1) {
                    TYCHK_ERROR(state, expr->span,
                                "Expected 1 argument and no block\n");
                    return NULL;
                }

                if (!checker_expr_typed(state, macro->args[0], NULL,
                                        "@type_of argument"))
                    return NULL;

                return macro->args[0]->type;
            }

            TYCHK_ERROR(state, expr->span,
                        "Macro '@%pS' cannot be used as a type\n",
                        macro->name);
            return NULL;

        default:
            TYCHK_ERROR(state, expr->span,
                        "Invalid type expression\n");
            return NULL;
    }
}

static bool
checker_resolve_type(struct checker *state, struct type **type_ptr)
{
    struct type *type;
    bool ok = true;

    if (!type_ptr || !*type_ptr)
        return true;

    type = *type_ptr;
    if (TYPE_IS_INVALID(type))
        return false;

    if (TYPE_IS_RAW(type)) {
        type = checker_resolve_raw(state, type->raw);
        if (!type || type_is_invalid(type)) {
            type = type_get_invalid();
            ok = false;
        }
    }

    *type_ptr = type;
    return ok;
}

static bool checker_register_file(struct checker *state, struct modfile *file);

static bool checker_resolve_file(struct checker *state, struct modfile *file);

static struct scope *
checker_eval_import(struct checker *state, struct scope *curr_scope,
                    struct expr *path, struct decl *decl)
{
    struct expr_access *access;
    enum import_status status;
    struct symbol *segment;
    struct binding *bind, *test;
    struct scope *scope;
    struct modfile *file;
    const char *workdir;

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

            if (type_is_invalid(bind->type))
                return NULL;

            if (!TYPE_IS_MODULE(bind->type)) {
                TYCHK_ERROR(state, path->span,
                            "'%pS' is not a module\n",
                            segment);
                return NULL;
            }

            return bind->type->module.scope;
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
            TYCHK_ERROR(state, path->span,
                        "Cannot find module '%pS' to import\n",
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

        return DECL_AS_MODULE(file->decl)->type->module.scope;
    }

    if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);

        /*
         * Evaluate the parent scope down the chain
         */
        scope = checker_eval_import(state, curr_scope, access->op, decl);
        if (!scope)
            return NULL;

        if (!checker_resolve_seal(state, path->span, curr_scope, scope))
            return NULL;

        /*
         * Subsequent segments strictly walk the resolved module's scope,
         * without the possibility to call the importer
         */
        bind = scope_lookup_local(scope, access->field);
        if (!bind) {
            TYCHK_ERROR(state, path->span,
                        "Module '%pS' has no member named '%pS'\n",
                        scope->name, access->field);
            return NULL;
        }

        if (!checker_binding_visible(state, bind, path->span))
            return NULL;

        if (!checker_resolve_binding_span(state, bind, &path->span))
            return NULL;

        if (type_is_invalid(bind->type))
            return NULL;

        if (!TYPE_IS_MODULE(bind->type)) {
            TYCHK_ERROR(state, path->span,
                        "'%pS' is not a module\n", access->field);
            return NULL;
        }

        assert(!BIND_IS_TYPE(bind) && "wrong type propagation");
        return bind->type->module.scope;
    }

    TYCHK_ERROR(state, path->span,
                "Invalid expression in import path\n");
    return NULL;
}

static bool
checker_resolve_import(struct checker *state, struct binding *bind)
{
    struct decl_import *import;
    struct expr *path;
    struct binding *orig_bind, *existing, *new_bind;
    struct decl *orig_decl, *existing_orig;
    bool ok;

    import = DECL_AS_IMPORT(bind->decl);
    if (!import->resolved) {
        import->resolved = true;

        path = EXPR_IS_STRUCT(import->expr)
             ? EXPR_AS_STRUCT(import->expr)->op
             : import->expr;

        import->target_scope = checker_eval_import(state, bind->scope, path,
                                                   bind->decl);
    }

    if (!import->target_scope) {
        bind->type = type_get_invalid();
        return false;
    }

    /*
     * For simple imports we have no particular symbol to extract,
     * just bind the last module in the path
     */
    if (!bind->import_sym) {
        assert(import->target_scope->decl && "scope without decl");

        bind->type = type_get_module(NULL, import->target_scope);
        bind->orig_decl = import->target_scope->decl;
        // XXX: Check binding flags propagation
        BIND_CLEAR_FLAG(bind, BIND_SEALED);
        return true;
    }

    if (!checker_resolve_seal(state, bind->decl->span,
                              state->curr_scope, import->target_scope)) {
        bind->type = type_get_invalid();
        return false;
    }

    if (bind->sym == symbol_underscore &&
        bind->import_sym == symbol_underscore) {
        ok = true;
        for (orig_bind = import->target_scope->head;
             orig_bind != NULL;
             orig_bind = orig_bind->next) {
            if (orig_bind->sym == symbol_underscore ||
                BIND_IS_SEALED(orig_bind))
                continue;

            orig_decl = orig_bind->orig_decl
                      ? orig_bind->orig_decl
                      : orig_bind->decl;

            existing = scope_lookup_local(bind->scope, orig_bind->sym);
            if (existing) {
                if (!orig_bind->orig_decl && orig_bind->decl &&
                    DECL_IS_IMPORT(orig_bind->decl) &&
                    orig_bind->resolved == RESOLVE_NONE) {
                    if (!checker_resolve_binding(state, orig_bind)) {
                        ok = false;
                        continue;
                    }
                    orig_decl = orig_bind->orig_decl
                              ? orig_bind->orig_decl
                              : orig_bind->decl;
                }

                if (!existing->orig_decl && existing->decl &&
                    DECL_IS_IMPORT(existing->decl) &&
                    existing->resolved == RESOLVE_NONE) {
                    if (!checker_resolve_binding(state, existing)) {
                        ok = false;
                        continue;
                    }
                }

                existing_orig = existing->orig_decl
                              ? existing->orig_decl
                              : existing->decl;
                if (orig_decl && existing_orig == orig_decl &&
                    !(orig_decl->bind &&
                      SCOPE_IS_OPAQUE(orig_decl->bind->scope)))
                    continue;

                TYCHK_ERROR(state, bind->decl->span,
                            "Redefinition of symbol '%pS'\n",
                            orig_bind->sym);
                if (existing->decl) {
                    TYCHK_INFO(state, existing->decl->span,
                               "Symbol '%pS' was originally declared here\n",
                               existing->sym);
                }
                ok = false;
                continue;
            }

            new_bind = scope_push(bind->scope, orig_bind->sym, NULL,
                                  bind->decl, 0);
            new_bind->import_sym = orig_bind->sym;
            new_bind->orig_decl = orig_decl;
        }

        bind->type = ok ? type_get_void(NULL) : type_get_invalid();
        return ok;
    }

    orig_bind = scope_lookup_local(import->target_scope, bind->import_sym);
    if (!orig_bind) {
        TYCHK_ERROR(state, bind->decl->span,
                    "Module '%pS' has no member named '%pS'\n",
                    import->target_scope->name, bind->import_sym);
        bind->type = type_get_invalid();
        return false;
    }

    if (!checker_binding_visible(state, orig_bind, bind->decl->span)) {
        bind->type = type_get_invalid();
        return false;
    }

    bind->type = checker_binding_type(state, orig_bind, bind->decl->span);
    if (!bind->type) {
        bind->type = type_get_invalid();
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

    bind->link_sym = orig_bind->link_sym;
    bind->ctval = orig_bind->ctval;
    bind->orig_decl = orig_bind->orig_decl
                    ? orig_bind->orig_decl
                    : orig_bind->decl;

    if (BIND_IS_SEALED(bind)) {
        bind->flags = orig_bind->flags;
        BIND_CLEAR_FLAG(bind, BIND_SEALED | BIND_EMIT);
    } else {
        bind->flags = orig_bind->flags;
        BIND_CLEAR_FLAG(bind, BIND_EMIT);
    }

    return !type_is_invalid(bind->type);
}

static const char *
checker_binding_kind(const struct binding *bind)
{
    if (BIND_IS_TYPE(bind))
        return "type";
    if (BIND_IS_CONST(bind))
        return "constant";
    return "value";
}

static bool
checker_seal_module(struct checker *state, struct decl_module *mod)
{
    struct scope *scope, *sig_scope;
    struct binding *bind, *sig_bind;
    struct type *type, *seal_type;
    bool ok = true;

    scope = mod->type->module.scope;
    sig_scope = mod->sig->sig.scope;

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
                TYCHK_ERROR(state, mod->decl.span,
                            "Module '%pS' is missing '%pS' required by signature '%pS'\n",
                            mod->sym, sig_bind->sym, sig_scope->name);
            } else {
                TYCHK_ERROR(state, mod->decl.span,
                            "Module '%pS' is missing '%pS' required by anonymous signature\n",
                            mod->sym, sig_bind->sym);
            }

            if (sig_bind->decl) {
                TYCHK_INFO(state, sig_bind->decl->span,
                           "Symbol '%pS' is required by signature here\n",
                           sig_bind->sym);
            }
            ok = false;
            continue;
        }

        if (BIND_IS_TYPE(sig_bind) != BIND_IS_TYPE(bind) ||
            BIND_IS_CONST(sig_bind) != BIND_IS_CONST(bind)) {
            if (sig_scope->name) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Symbol '%pS' in module '%pS' is a %s, but signature '%pS' expects a %s\n",
                            sig_bind->sym, mod->sym,
                            checker_binding_kind(bind),
                            sig_scope->name,
                            checker_binding_kind(sig_bind));
            } else {
                TYCHK_ERROR(state, bind->decl->span,
                            "Symbol '%pS' in module '%pS' is a %s, but anonymous signature expects a %s\n",
                            sig_bind->sym, mod->sym,
                            checker_binding_kind(bind),
                            checker_binding_kind(sig_bind));
            }

            if (sig_bind->decl) {
                TYCHK_INFO(state, sig_bind->decl->span,
                           "Symbol '%pS' was declared in signature here\n",
                           sig_bind->sym);
            }
            ok = false;
            continue;
        }

        if (BIND_IS_LET(sig_bind) != BIND_IS_LET(bind)) {
            if (sig_scope->name) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Mutability mismatch for '%pS' in module '%pS': signature '%pS' expects '%s'\n",
                            sig_bind->sym, mod->sym, sig_scope->name,
                            BIND_IS_LET(sig_bind) ? "let" : "var");
            } else {
                TYCHK_ERROR(state, bind->decl->span,
                            "Mutability mismatch for '%pS' in module '%pS': anonymous signature expects '%s'\n",
                            sig_bind->sym, mod->sym,
                            BIND_IS_LET(sig_bind) ? "let" : "var");
            }

            if (sig_bind->decl) {
                if (sig_scope->name) {
                    TYCHK_INFO(state, sig_bind->decl->span,
                               "Symbol '%pS' was declared in signature '%pS' here\n",
                               sig_bind->sym, sig_scope->name);
                } else {
                    TYCHK_INFO(state, sig_bind->decl->span,
                               "Symbol '%pS' was declared in signature here\n",
                               sig_bind->sym);
                }
            }
            ok = false;
        }

        if (type_is_invalid(sig_bind->type) || type_is_invalid(bind->type)) {
            ok = false;
            continue;
        }

        if (BIND_IS_COMPTIME(sig_bind) != BIND_IS_COMPTIME(bind)) {
            TYCHK_ERROR(state, bind->decl->span,
                        "Compile-time mismatch for '%pS' in module '%pS'\n",
                        sig_bind->sym, mod->sym);
            ok = false;
            continue;
        }

        /*
         * The module's binding matches the signature, unseal it
         */
        BIND_CLEAR_FLAG(bind, BIND_SEALED);
        if (sig_bind->decl && bind->decl &&
            DECL_IS_PROC(sig_bind->decl) && DECL_IS_PROC(bind->decl) &&
            DECL_AS_PROC(sig_bind->decl)->noinline) {
            if (BIND_IS_EXTERN(bind)) {
                TYCHK_ERROR(state, bind->decl->span,
                            "External procedure '%pS' cannot have '#noinline'\n",
                            bind->sym);
                ok = false;
            } else {
                DECL_AS_PROC(bind->decl)->noinline = true;
            }
        }

        type = SCOPE_IS_OPAQUE(sig_scope)
             ? sig_rebind_type(sig_bind->type, scope, sig_scope, false)
             : sig_bind->type;

        if (!checker_cmp(state, bind->type, type)) {
            if (sig_scope->name) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Type mismatch for '%pS' in module '%pS': got '%pT', but signature '%pS' expects '%pT'\n",
                            sig_bind->sym, mod->sym, bind->type,
                            sig_scope->name, type);
            } else {
                TYCHK_ERROR(state, bind->decl->span,
                            "Type mismatch for '%pS' in module '%pS': got '%pT', but anonymous signature expects '%pT'\n",
                            sig_bind->sym, mod->sym, bind->type, type);
            }

            if (sig_bind->decl) {
                if (sig_scope->name) {
                    TYCHK_INFO(state, sig_bind->decl->span,
                               "Expected type declared in signature '%pS' here\n",
                               sig_scope->name);
                } else {
                    TYCHK_INFO(state, sig_bind->decl->span,
                               "Expected type declared in signature here\n");
                }
            }
            ok = false;
        } else if (BIND_IS_CONST(sig_bind) &&
                   sig_bind->ctval.tag != VALUE_INVALID &&
                   bind->ctval.tag != VALUE_INVALID &&
                   !value_equal(bind->ctval, sig_bind->ctval)) {
            if (sig_scope->name) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Value mismatch for constant '%pS' in module '%pS' sealed by signature '%pS'\n",
                            sig_bind->sym, mod->sym, sig_scope->name);
            } else {
                TYCHK_ERROR(state, bind->decl->span,
                            "Value mismatch for constant '%pS' in module '%pS' sealed by anonymous signature\n",
                            sig_bind->sym, mod->sym);
            }

            if (sig_bind->decl) {
                TYCHK_INFO(state, sig_bind->decl->span,
                           "Expected value declared in signature here\n");
            }
            ok = false;
        }

        if (!SCOPE_IS_OPAQUE(sig_scope))
            continue;

        seal_type = sig_rebind_type(sig_bind->type, scope, sig_scope, true);
        if (!checker_cmp(state, bind->type, seal_type)) {
            bind->seal_type = seal_type;
        }
    }

    return ok;
}

static bool
checker_resolve_module(struct checker *state, struct decl_module *mod)
{
    struct scope *scope, *sig_scope, *saved;
    struct binding *bind, *sig_bind;
    bool seal, ok = true;

    scope = mod->type->module.scope;
    saved = state->curr_scope;

    for (bind = scope->head; bind != NULL; bind = bind->next) {
        if (bind->decl && DECL_IS_IMPORT(bind->decl) &&
            bind->sym == symbol_underscore &&
            bind->import_sym == symbol_underscore) {
            if (!checker_resolve_binding(state, bind))
                ok = false;
        }
    }

    /*
     * Nested modules resolve their signature in their enclosing scope,
     * while file modules resolve their signature in the file's own scope
     */
    state->curr_scope = mod->decl.bind ? mod->decl.bind->scope : scope;

    if (mod->sig) {
        if (!checker_resolve_type(state, &mod->sig)) {
            mod->sig = type_get_invalid();
            ok = false;
        } else if (!TYPE_IS_SIG(mod->sig)) {
            TYCHK_ERROR(state, mod->decl.span,
                        "Expected signature type to seal module '%pS', but got '%pT'\n",
                        mod->sym, mod->sig);
            mod->sig = type_get_invalid();
            ok = false;
        }
        seal = ok;
    } else {
        /*
         * If we don't have a signature to begin with, just don't seal
         * Formally, we are creating an implicit sig coinciding with the module
         */
        seal = false;
    }

    if (seal) {
        sig_scope = mod->sig->sig.scope;
        ok = sig_forward_decls(scope, sig_scope);

        /*
         * Pre-seal non-exported bindings and opaque seal types before
         * resolving imports so circular imports cannot bypass sealing
         */
        for (bind = scope->head; bind != NULL; bind = bind->next) {
            sig_bind = scope_lookup_local(sig_scope, bind->sym);
            if (!sig_bind) {
                BIND_SET_FLAG(bind, BIND_SEALED);
            } else if (sig_bind->resolved == RESOLVE_DONE && sig_bind->type &&
                       !type_is_invalid(sig_bind->type)) {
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
checker_eval_const_decl(struct checker *state, struct decl_const *konst,
                        struct value *out_val)
{
    bool saved_ct, ok = true;

    *out_val = value_make_invalid();
    saved_ct = state->in_comptime;
    state->in_comptime = true;

    if (konst->type) {
        if (!checker_resolve_type(state, &konst->type)) {
            ok = false;
        } else if (!type_is_sized(konst->type)) {
            TYCHK_ERROR(state, konst->decl.span,
                        "Constant '%pS' has unsized type '%pT'\n",
                        konst->sym, konst->type);
            konst->type = type_get_invalid();
            ok = false;
        }
    }

    if (!konst->value) {
        TYCHK_ERROR(state, konst->decl.span,
                    "Constant '%pS' requires an initializer\n",
                    konst->sym);
        konst->type = type_get_invalid();
        state->in_comptime = saved_ct;
        return false;
    }

    if (konst->type) {
        if (!checker_expr_typed(state, konst->value, konst->type, NULL)) {
            if (!type_is_invalid(konst->type) &&
                !type_is_invalid(konst->value->type)) {
                TYCHK_ERROR(state, konst->value->span,
                            "Cannot initialize constant of type '%pT' with type '%pT'\n",
                            konst->type, konst->value->type);
            }
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
        if (!ok || type_is_invalid(konst->type) ||
            type_is_invalid(konst->value->type)) {
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
    } else {
        if (!checker_expr(state, konst->value, NULL)) {
            konst->value->type = type_get_invalid();
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
        if (type_is_invalid(konst->value->type)) {
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
        if (!TYPE_IS_ANY_INT(konst->value->type) &&
            !checker_expr_infer(state, konst->value, NULL, "constant")) {
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
        if (!TYPE_IS_ANY_INT(konst->value->type) &&
            !type_is_sized(konst->value->type)) {
            TYCHK_ERROR(state, konst->decl.span,
                        "Constant '%pS' has unsized type '%pT'\n",
                        konst->sym, konst->value->type);
            konst->type = type_get_invalid();
            state->in_comptime = saved_ct;
            return false;
        }
        konst->type = konst->value->type;
    }

    state->in_comptime = saved_ct;

    switch (eval_try_ctval(&state->eval, konst->value)) {
        case EVAL_OK:
            if (konst->value->ctval.tag == VALUE_INTEGER ||
                konst->value->ctval.tag == VALUE_BOOL ||
                konst->value->ctval.tag == VALUE_VOID ||
                konst->value->ctval.tag == VALUE_STRING) {
                *out_val = konst->value->ctval;
                return true;
            }
            TYCHK_ERROR(state, konst->value->span,
                        "Constant '%pS' has unsupported constant type '%pT'\n",
                        konst->sym, konst->type);
            break;

        case EVAL_NOT_CONST:
            TYCHK_ERROR(state, konst->value->span,
                        "Constant '%pS' does not have a constant initializer\n",
                        konst->sym);
            break;

        case EVAL_ERROR:
            break;

        default:
            unreachable();
    }

    konst->type = type_get_invalid();
    return false;
}

static struct type *
checker_rebind_forwarded(struct checker *state, struct binding *bind)
{
    struct scratch_frame scratch;
    struct binding *orig, **deps;
    size_t i, count;

    orig = bind->decl->bind;
    scratch_begin(&scratch);
    count = sig_collect_unresolved(&scratch, orig->type, bind->scope,
                                   orig->scope);
    deps = scratch_data(&scratch);
    for (i = 0; i < count; i++) {
        checker_resolve_binding(state, deps[i]);
    }
    scratch_end(&scratch);

    return sig_rebind_type(orig->type, bind->scope, orig->scope, false);
}

static bool
checker_resolve_binding_span(struct checker *state, struct binding *bind,
                             const struct span *span)
{
    struct decl_proc *proc;
    struct decl_type *d_type;
    struct decl_module *mod;
    struct decl_var *var;
    struct decl_const *konst;
    struct type *type, **slot;
    struct scratch_frame scratch;
    struct proc_arg *ptr, *prev;
    struct scope *saved, *scope;
    struct binding *inner;
    size_t i, j;
    bool ok = true;

    if (bind->resolved == RESOLVE_DONE)
        return true;

    if (bind->resolved == RESOLVE_PENDING) {
        /*
         * Bindings whose type is set before resolution (e.g. modules, structs)
         * can be safely looked up recursively
         */
        if (bind->type)
            return true;

        assert(bind->decl && "primitives should not be pending");
        TYCHK_ERROR(state, *(span ? span : &bind->decl->span),
                    "Cyclic definition involving symbol '%pS'\n",
                    bind->sym);

        TYCHK_INFO(state, bind->decl->span,
                   "Symbol '%pS' was originally declared here\n",
                   bind->sym);

        bind->type = type_get_invalid();
        return false;
    }

    saved = state->curr_scope;
    state->curr_scope = bind->scope;

    /*
     * Mark binding as pending to prevent cyclical definitions
     */
    bind->resolved = RESOLVE_PENDING;

    switch (bind->decl->tag) {
        case DECL_TYPE:
            d_type = DECL_AS_TYPE(bind->decl);
            if (!d_type->type)
                break;

            /*
             * If this type declaration was forwarded from a signature,
             * rebind any opaque signature types in it to this module's scope
             */
            if (bind->decl->bind && bind->decl->bind != bind) {
                bind->type = checker_rebind_forwarded(state, bind);
                if (bind->type && type_is_comptime(bind->type))
                    BIND_SET_FLAG(bind, BIND_COMPTIME);
                break;
            }

            if (!checker_resolve_type(state, &d_type->type)) {
                ok = false;
            } else if (TYPE_IS_MODULE(d_type->type)
                    || TYPE_IS_SIG(d_type->type)) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Cannot alias type '%pS' to '%pT'\n",
                            bind->sym, d_type->type);
                ok = false;
                d_type->type = type_get_invalid();
            }

            bind->type = d_type->type;
            if (ok && bind->type && type_is_comptime(bind->type))
                BIND_SET_FLAG(bind, BIND_COMPTIME);
            break;

        case DECL_STRUCT:
            type = bind->type;

            for (i = 0; i < type->strukt.fields_count; i++) {
                for (j = 0; j < i; j++) {
                    if (type->strukt.fields[j].name == type->strukt.fields[i].name) {
                        TYCHK_ERROR(state, bind->decl->span,
                                    "Field '%pS' declared more than once in struct '%pS'\n",
                                    type->strukt.fields[i].name, bind->sym);
                        ok = false;
                        break;
                    }
                }

                if (!checker_resolve_type(state, &type->strukt.fields[i].type)) {
                    ok = false;
                } else if (!type_is_sized(type->strukt.fields[i].type)) {
                    TYCHK_ERROR(state, bind->decl->span,
                                "Struct field '%pS' has unsized type '%pT'\n",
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

            if (ok && !type_try_sizeof(type, NULL)) {
                TYCHK_ERROR(state, bind->decl->span,
                            "Struct type is too large\n");
                ok = false;
            }

            if (!ok) {
                bind->type = type_get_invalid();
            } else if (BIND_IS_COMPTIME(bind) || type_is_comptime(type)) {
                BIND_SET_FLAG(bind, BIND_COMPTIME);
                BIND_CLEAR_FLAG(bind, BIND_EMIT | BIND_LINKED);
            }
            break;

        case DECL_PROC:
            proc = DECL_AS_PROC(bind->decl);
            if (!checker_decl_attrs(state, bind))
                ok = false;

            if (!checker_resolve_type(state, &proc->out)) {
                ok = false;
            } else if (!type_is_sized(proc->out)) {
                TYCHK_ERROR(state, proc->decl.span,
                            "Procedure '%pS' has unsized return type '%pT'\n",
                            proc->sym, proc->out);
                ok = false;
                proc->out = type_get_invalid();
            }

            for (i = 0; i < proc->args_count; i++) {
                ptr = &proc->args[i];

                if (ptr->sym != symbol_underscore) {
                    for (j = 0; j < i; j++) {
                        prev = &proc->args[j];
                        if (prev->sym == ptr->sym) {
                            TYCHK_ERROR(state, proc->decl.span,
                                        "Procedure '%pS' has duplicate parameter '%pS'\n",
                                        proc->sym, ptr->sym);
                            ok = false;
                            break;
                        }
                    }
                }

                if (!checker_resolve_type(state, &ptr->type)) {
                    ok = false;
                } else if (!type_is_sized(ptr->type)) {
                    TYCHK_ERROR(state, proc->decl.span,
                                "Parameter '%pS' has unsized type '%pT', consider using a pointer instead\n",
                                ptr->sym, ptr->type);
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

                if (BIND_IS_COMPTIME(bind) || type_is_comptime(bind->type)) {
                    if (BIND_IS_EXTERN(bind)) {
                        TYCHK_ERROR(state, proc->decl.span,
                                    "External procedure '%pS' cannot use compile-time types\n",
                                    proc->sym);
                        bind->type = type_get_invalid();
                        ok = false;
                    } else {
                        BIND_SET_FLAG(bind, BIND_COMPTIME);
                        BIND_CLEAR_FLAG(bind, BIND_EMIT | BIND_LINKED);
                    }
                } else if (!checker_register_link(state, bind)) {
                    ok = false;
                }
            } else {
                bind->type = type_get_invalid();
            }
            break;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(bind->decl);
            ok = checker_resolve_module(state, mod);
            break;

        case DECL_SIG:
            scope = bind->type->sig.scope;
            for (inner = scope->head; inner != NULL; inner = inner->next) {
                if (!checker_resolve_binding(state, inner)) {
                    ok = false;
                }
            }
            break;

        case DECL_IMPORT:
            ok = checker_resolve_import(state, bind);
            break;

        case DECL_ATTR:
            bind->type = type_get_void(NULL);
            break;

        case DECL_VAR:
            var = DECL_AS_VAR(bind->decl);
            if (!checker_decl_attrs(state, bind))
                ok = false;

            if (!var->type) {
                if (BIND_IS_COMPTIME(bind) && var->value) {
                    struct local_frame var_frame;
                    checker_local_begin(state, &var_frame, NULL, true);
                    if (!checker_expr_typed(state, var->value, NULL,
                                            "compile-time variable")) {
                        var->type = type_get_invalid();
                        ok = false;
                    } else if (type_is_invalid(var->value->type)) {
                        var->type = type_get_invalid();
                        ok = false;
                    } else if (!type_is_sized(var->value->type)) {
                        TYCHK_ERROR(state, var->decl.span,
                                    "Global variable '%pS' has unsized type '%pT'\n",
                                    var->sym, var->value->type);
                        var->type = type_get_invalid();
                        ok = false;
                    } else {
                        var->type = var->value->type;
                    }
                    checker_local_end(state, &var_frame);
                } else {
                    TYCHK_ERROR(state, var->decl.span,
                                "Global variable '%pS' requires explicit type annotation\n",
                                var->sym);
                    var->type = type_get_invalid();
                    ok = false;
                }
            } else {
                /*
                 * Global variables require explicit annotation, otherwise the
                 * inference of the value type would need eager validation
                 */
                if (!checker_resolve_type(state, &var->type)) {
                    ok = false;
                } else if (!type_is_sized(var->type)) {
                    TYCHK_ERROR(state, var->decl.span,
                                "Global variable '%pS' has unsized type '%pT'\n",
                                var->sym, var->type);
                    ok = false;
                    var->type = type_get_invalid();
                } else if (!BIND_IS_COMPTIME(bind) &&
                           type_is_comptime(var->type)) {
                    TYCHK_ERROR(state, var->decl.span,
                                "Global variable '%pS' cannot have compile-time type '%pT'\n",
                                var->sym, var->type);
                    ok = false;
                    var->type = type_get_invalid();
                }
            }

            if (BIND_IS_COMPTIME(bind))
                BIND_CLEAR_FLAG(bind, BIND_EMIT | BIND_LINKED);

            bind->type = var->type;
            if (!checker_check_var_align(state, var))
                ok = false;
            if (ok && !BIND_IS_COMPTIME(bind) &&
                !checker_register_link(state, bind))
                ok = false;
            break;

        case DECL_CONST:
            if (!checker_reject_attrs(state, bind->decl->attr,
                                      (bind->scope->decl &&
                                       DECL_IS_SIG(bind->scope->decl))
                                      ? "signature declarations"
                                      : "constants"))
                ok = false;

            if (bind->decl->bind && bind->decl->bind != bind) {
                bind->type = checker_rebind_forwarded(state, bind);
                bind->ctval = bind->decl->bind->ctval;
                ok = !type_is_invalid(bind->type) && ok;
                break;
            }
            konst = DECL_AS_CONST(bind->decl);
            ok = checker_eval_const_decl(state, konst, &bind->ctval) && ok;
            bind->type = konst->type;
            break;

        default:
            unreachable();
    }

    state->curr_scope = saved;

    bind->resolved = RESOLVE_DONE;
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
static struct type *
checker_rewrap_ptrs(const struct type *orig, struct type *leaf)
{
    if (!TYPE_IS_PTR(orig))
        return leaf;
    return type_get_ptr_qual(orig->attr, orig->quals,
                             checker_rewrap_ptrs(orig->pointer, leaf));
}

static bool
checker_coerce_const_int(struct checker *state, struct expr *expr,
                         struct type *target)
{
    struct type *type;

    if (!TYPE_IS_ANY_INT(expr->type))
        return true;

    type = target ? target : type_get_int(NULL, 0);
    assert(expr->ctval.tag == VALUE_INTEGER);

    if (!value_fits_type(expr->ctval, type)) {
        TYCHK_ERROR(state, expr->span,
                    "Constant value '%s%" PRIu64 "' out of range for '%pT'\n",
                    value_is_negative(expr->ctval) ? "-" : "",
                    value_magnitude(expr->ctval), type);
        expr->type = type_get_invalid();
        return false;
    }

    expr->type = type;
    return true;
}

static bool
checker_can_widen(const struct type *src, const struct type *dst)
{
    if (src->tag != dst->tag || src->attr != dst->attr ||
        (src->quals & ~dst->quals) != 0)
        return false;

    if (TYPE_IS_PTR(src))
        return type_same(src->pointer, dst->pointer);

    if (TYPE_IS_SLICE(src))
        return type_same(src->slice.item, dst->slice.item);

    return false;
}

static struct type *
checker_join_quals(struct type *t1, struct type *t2)
{
    if (t1->tag != t2->tag || t1->attr != t2->attr)
        return NULL;

    if (TYPE_IS_PTR(t1) && type_same(t1->pointer, t2->pointer))
        return type_get_ptr_qual(t1->attr, t1->quals | t2->quals, t1->pointer);

    if (TYPE_IS_SLICE(t1) && type_same(t1->slice.item, t2->slice.item))
        return type_get_slice_qual(t1->attr, t1->quals | t2->quals,
                                   t1->slice.item);

    return NULL;
}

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

    if (!type_is_untyped(expr->type)) {
        if (!target || checker_cmp(state, expr->type, target))
            return true;

        if (checker_can_widen(expr->type, target)) {
            expr->type = target;
            return true;
        }

        if (!EXPR_IS_ARRAY(expr) &&
            !(EXPR_IS_STRUCT(expr) && !EXPR_AS_STRUCT(expr)->op) &&
            !(EXPR_IS_MACRO(expr) &&
              (EXPR_AS_MACRO(expr)->macro.tag == MACRO_FILL ||
               EXPR_AS_MACRO(expr)->macro.tag == MACRO_EXPR))) {
            return false;
        }
    }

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
            assert(expr->ctval.tag == VALUE_INTEGER);

            if (!value_fits_type(expr->ctval, type)) {
                TYCHK_ERROR(state, expr->span,
                            "Integer literal '%pV' out of range for '%pT'\n",
                            &expr->ctval, type);
                expr->type = type_get_invalid();
                return false;
            }
            expr->type = type;
            break;

        case EXPR_IDENT:
            if (!checker_coerce_const_int(state, expr, target))
                return false;
            break;

        case EXPR_UNOP:
            unop = EXPR_AS_UNOP(expr);

            if (unop->unop == UNOP_NEG && EXPR_IS_LITERAL(unop->op) &&
                TYPE_IS_ANY_INT(expr->type) &&
                (!target || TYPE_IS_INT(target))) {
                type = target ? target : type_get_int(NULL, 0);
                val = value_negate(unop->op->ctval);
                if (!value_fits_type(val, type)) {
                    TYCHK_ERROR(state, expr->span,
                                "Integer literal '%pV' out of range for '%pT'\n",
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
                type = type_get_ptr_qual(unop->op->type->attr,
                                         unop->op->type->quals, target);
            }

            COERCE_PROPAGATE(unop->op, type);

            if (TYPE_IS_ANY_INT(expr->type)) {
                expr->type = target ? target : type_get_int(NULL, 0);
            } else if (unop->unop == UNOP_ADDROF) {
                expr->type = type_get_ptr_qual(expr->type->attr,
                                               expr->type->quals,
                                               unop->op->type);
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
            if (TYPE_IS_NEVER(type) && target) {
                type = target->array.item;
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
                    type = type_get_array(inner->attr, coerce,
                                          inner->array.count);
                } else if (TYPE_IS_SLICE(inner)) {
                    type = type_get_slice_qual(inner->attr, inner->quals,
                                               coerce);
                } else if (TYPE_IS_PTR(inner)) {
                    type = type_get_ptr_qual(inner->attr, inner->quals,
                                             coerce);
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
                       ? type_get_slice_qual(expr->type->attr,
                                             expr->type->quals, inner)
                       : inner;
            break;

        case EXPR_ACCESS:
            access = EXPR_AS_ACCESS(expr);
            if (access->bind && BIND_IS_CONST(access->bind)) {
                if (!checker_coerce_const_int(state, expr, target))
                    return false;
                break;
            }

            type = NULL;
            if (target && TYPE_IS_PTR(target) &&
                type_is_sized(target->pointer) && access->index == 0) {
                inner = access->op->type;
                while (TYPE_IS_PTR(inner))
                    inner = inner->pointer;

                if (TYPE_IS_SLICE(inner)) {
                    type = checker_rewrap_ptrs(access->op->type,
                                               type_get_slice_qual(inner->attr,
                                                                   inner->quals,
                                                                   target->pointer));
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
                           ? type_get_ptr_qual(inner->attr, inner->quals,
                                               inner->slice.item)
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
                    if (!type_field_lookup(target, strukt->fields[i].field->sym,
                                           NULL, NULL))
                        return false;
                }
            }

            for (i = 0; i < strukt->fields_count; i++) {
                coerce = NULL;
                if (target) {
                    type_field_lookup(target, strukt->fields[i].field->sym,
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
                    slot->name  = strukt->fields[i].field->sym;
                    slot->type  = strukt->fields[i].value->type;
                    slot->index = i;
                }
                type = type_get_struct(NULL, NULL, NULL,
                                       scratch_data(&scratch),
                                       strukt->fields_count, false);
                scratch_end(&scratch);
            }

            if (!type_try_sizeof(type, NULL)) {
                TYCHK_ERROR(state, expr->span,
                            "Struct type is too large\n");
                expr->type = type_get_invalid();
                return false;
            }
            expr->type = type;
            break;

        case EXPR_MACRO:
            macro = EXPR_AS_MACRO(expr);

            if (macro->macro.tag == MACRO_SLICE) {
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
                    coerce = type_get_ptr_qual(macro->args[0]->type->attr,
                                               macro->args[0]->type->quals,
                                               coerce);
                }

                COERCE_PROPAGATE(macro->args[0], coerce);

                inner = macro->args[0]->type;
                if (TYPE_IS_PTR(inner))
                    inner = inner->pointer;

                expr->type = type_get_slice_qual(expr->type->attr,
                                                 expr->type->quals,
                                                 inner->array.item);
            } else if (macro->macro.tag == MACRO_ZERO ||
                       macro->macro.tag == MACRO_UNDEF) {
                if (!TYPE_IS_ANY(expr->type))
                    break;

                if (macro->name == symbol_null) {
                    if (!target) {
                        expr->type = type_get_ptr(NULL, type_get_void(NULL));
                        return true;
                    }
                    if (!TYPE_IS_PTR(target))
                        return false;
                    expr->type = target;
                    return true;
                }

                if (!target)
                    return false;

                if (!checker_resolve_sized(state, expr->span, target)) {
                    expr->type = type_get_invalid();
                    return false;
                }

                if (!type_is_inhabited(target)) {
                    TYCHK_ERROR(state, expr->span,
                                "Cannot initialize uninhabited type '%pT'\n",
                                target);
                    expr->type = type_get_invalid();
                    return false;
                }

                expr->type = target;
                return true;
            } else if (macro->macro.tag == MACRO_FILL) {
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

                type = macro->args[0]->type;
                if (TYPE_IS_NEVER(type) && target)
                    type = target->array.item;

                type = checker_resolve_array(state, expr->span, type,
                                             expr->type->array.count);
                if (!type) {
                    expr->type = type_get_invalid();
                    return false;
                }
                expr->type = type;
                return true;
            } else if (macro->macro.tag == MACRO_EXPR) {
                COERCE_PROPAGATE(macro->macro.expr, target);
                expr->type = macro->macro.expr->type;
            } else if (TYPE_IS_ANY_INT(expr->type)) {
                type = target ? target : type_get_int(NULL, 0);
                if (!value_fits_type(macro->macro.value, type)) {
                    TYCHK_ERROR(state, expr->span,
                                "Constant value '%pV' out of range for '%pT'\n",
                                &macro->macro.value, type);
                    expr->type = type_get_invalid();
                    return false;
                }
                expr->type = type;
            }
            break;

        default:
            // XXX: Implement all expr checks
            assert(!TYPE_IS_ANY_INT(expr->type) && !TYPE_IS_ANY(expr->type));
            break;
    }

#undef COERCE_PROPAGATE

    if (!target || checker_cmp(state, expr->type, target))
        return true;

    if (checker_can_widen(expr->type, target)) {
        expr->type = target;
        return true;
    }

    return false;
}

static bool
checker_expr_infer(struct checker *state, struct expr *expr,
                   struct type *target, const char *what)
{
    if (checker_expr_coerce(state, expr, target))
        return true;

    if (what && !type_is_invalid(expr->type)) {
        TYCHK_ERROR(state, expr->span,
                    "Cannot infer type of %s\n",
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
            expr->type = type_get_ptr_qual(NULL, TYPE_QUAL_CONST,
                                           type_get_uint(NULL, 8));
            break;

        case VALUE_BOOL:
            expr->type = type_get_bool(NULL);
            break;

        default:
            unreachable();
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
        TYCHK_ERROR(state, expr->expr.span,
                    "Identifier '_' cannot be used as a value\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    for (i = state->locals_count; i > state->locals_base; i--) {
        if (state->locals[i - 1].sym == expr->sym) {
            expr->expr.type = state->locals[i - 1].type;
            expr->expr.ctval = state->locals[i - 1].ctval;
            expr->slot = state->locals[i - 1].slot;
            expr->is_let = state->locals[i - 1].is_let;
            return true;
        }
    }

    bind = scope_lookup(state->curr_scope, expr->sym);
    if (!bind) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Undefined variable '%pS'\n",
                    expr->sym);
        return false;
    }

    type = checker_binding_type(state, bind, expr->expr.span);
    if (!type) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (BIND_IS_TYPE(bind)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Type '%pS' cannot be used as a value\n",
                    expr->sym);
        return false;
    }

    if (!state->in_comptime && BIND_IS_COMPTIME(bind)) {
        struct decl *orig_decl;
        orig_decl = bind->orig_decl ? bind->orig_decl : bind->decl;
        if (orig_decl && DECL_IS_VAR(orig_decl)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Compile-time variable '%pS' cannot be used at runtime\n",
                        expr->sym);
            expr->expr.type = type_get_invalid();
            return false;
        }
        if (!state->in_call_callee) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Compile-time procedure '%pS' cannot be used at runtime\n",
                        expr->sym);
            expr->expr.type = type_get_invalid();
            return false;
        }
    }

    if (BIND_IS_CONST(bind))
        expr->expr.ctval = bind->ctval;
    expr->expr.type = type;
    expr->bind = bind;
    expr->is_let = BIND_IS_LET(bind);
    return true;
}

static bool
checker_expr_discard(struct checker *state, struct expr_binop *expr)
{
    if (!checker_reject_attrs(state, expr->op_lhs->attr, "expressions")) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->binop != BINOP_SET) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Only simple assignment is allowed on '_'\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_expr_typed(state, expr->op_rhs, NULL,
                            "discarded expression")) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!type_is_invalid(expr->op_rhs->type) &&
        !type_is_sized(expr->op_rhs->type)) {
        TYCHK_ERROR(state, expr->op_rhs->span,
                    "Cannot discard unsized type '%pT'\n",
                    expr->op_rhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->op_lhs->type = expr->op_rhs->type;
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot apply binary operator to '%pT' and '%pT'\n",
                            expr->op_lhs->type, expr->op_rhs->type);
            }
            expr->expr.type = type_get_invalid();
            return false;
        }
    }

    if (!expr_is_lvalue(expr->op_lhs)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Assignments require an lvalue as left operand\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr_lvalue_quals(expr->op_lhs) & TYPE_QUAL_CONST) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Cannot assign to read-only location\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!type_is_untyped(expr->op_lhs->type) &&
        !type_is_sized(expr->op_lhs->type)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Assignments disallowed on unsized type '%pT'\n",
                    expr->op_lhs->type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (expr->binop != BINOP_SET && !type_is_integer(expr->op_lhs->type)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Operator requires integer type, but got '%pT'\n",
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
    struct type *lhs_target, *rhs_target, *op_type;

    if (expr->binop == BINOP_ARROW) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Operator '->' can only be used in procedure types\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (EXPR_IS_IDENT(expr->op_lhs) &&
        EXPR_AS_IDENT(expr->op_lhs)->sym == symbol_underscore) {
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
        op_type = NULL;
        if (expr->binop >= BINOP_EQ && expr->binop <= BINOP_LTEQ &&
            TYPE_IS_PTR(expr->op_lhs->type) &&
            TYPE_IS_PTR(expr->op_rhs->type)) {
            op_type = checker_join_quals(expr->op_lhs->type,
                                         expr->op_rhs->type);
        }

        if (op_type) {
            checker_expr_coerce(state, expr->op_lhs, op_type);
            checker_expr_coerce(state, expr->op_rhs, op_type);
        } else if (!(type_is_untyped(expr->op_rhs->type) ||
                     TYPE_IS_NEVER(expr->op_rhs->type)) ||
                   !checker_expr_coerce(state, expr->op_rhs,
                                        expr->op_lhs->type)) {
            if (type_is_invalid(expr->op_rhs->type)) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!(type_is_untyped(expr->op_lhs->type) ||
                  TYPE_IS_NEVER(expr->op_lhs->type)) ||
                !checker_expr_coerce(state, expr->op_lhs,
                                     expr->op_rhs->type)) {
                if (!type_is_invalid(expr->op_lhs->type)) {
                    TYCHK_ERROR(state, expr->expr.span,
                                "Cannot apply binary operator to '%pT' and '%pT'\n",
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Range start and end require 'int' values, but got '%pT'\n",
                            op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_range(NULL);
            break;

        case BINOP_BOOL_OR:
        case BINOP_BOOL_AND:
            if (!TYPE_IS_BOOL(op_type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Logical operators require 'bool' operands, but got '%pT'\n",
                            op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_bool(NULL);
            break;

        case BINOP_EQ:
        case BINOP_NOTEQ:
            if (!type_is_scalar(op_type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Equality operator requires scalar type, but got '%pT'\n",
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Comparison operator requires ordered type, but got '%pT'\n",
                            op_type);
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_bool(NULL);
            break;

        default:
            if (!type_is_integer(op_type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Operator requires integer type, but got '%pT'\n",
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
     * When the result is a concrete type we need to make sure
     * there are no lingering untyped sub-expressions
     */
    if (!TYPE_IS_ANY_INT(expr->expr.type)) {
        op_type = expr->binop >= BINOP_OR && expr->binop <= BINOP_MOD
                ? lhs_target
                : NULL;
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
    struct decl_module *mod;
    struct scope *mod_scope;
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

    if (expr->unop == UNOP_ADDROF && !expr_is_mem(expr->op)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Address-of operator requires a memory location\n");
        return false;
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot dereference non-pointer type '%pT'\n",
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
            if (TYPE_IS_MODULE(expr->op->type)) {
                mod_scope = expr->op->type->module.scope;
                mod = mod_scope->decl ? DECL_AS_MODULE(mod_scope->decl) : NULL;
                if (!mod || !mod->sig) {
                    TYCHK_ERROR(state, expr->expr.span,
                                "Cannot take address of unsealed module '%pS'\n",
                                mod_scope->name);
                    expr->expr.type = type_get_invalid();
                    return false;
                }

                if (TYPE_IS_RAW(mod->sig)) {
                    TYCHK_ERROR(state, expr->expr.span,
                                "Cyclic signature definition for module '%pS'\n",
                                mod_scope->name);
                    expr->expr.type = type_get_invalid();
                    return false;
                }

                if (type_is_invalid(mod->sig)) {
                    expr->expr.type = type_get_invalid();
                    return true;
                }

                if (!sig_check_vtable(mod->sig, expr->expr.span)) {
                    expr->expr.type = type_get_invalid();
                    return false;
                }

                SCOPE_SET_FLAG(mod_scope, SCOPE_VTABLE);
                expr->expr.type = type_get_ptr(NULL, mod->sig);
                break;
            }

            if (TYPE_IS_SIG(expr->op->type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot take address of signature '%pT'\n",
                            expr->op->type);
                expr->expr.type = type_get_invalid();
                return false;
            }

            if (!checker_check_packed_align(state, expr->expr.span, expr->op,
                                            expr->op->type,
                                            "take address of")) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_ptr_qual(NULL,
                                                expr_lvalue_quals(expr->op),
                                                expr->op->type);
            break;

        case UNOP_NOT:
            if (!TYPE_IS_BOOL(expr->op->type) &&
                !type_is_integer(expr->op->type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Expected 'bool' or integer type, but got '%pT'\n",
                            expr->op->type);
                return false;
            }

            expr->expr.type = expr->op->type;
            break;

        case UNOP_NEG:
            if (!type_is_integer(expr->op->type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Expected integer type, but got '%pT'\n",
                            expr->op->type);
                return false;
            }

            expr->expr.type = expr->op->type;
            break;

        default:
            unreachable();
    }

    return true;
}

static bool
checker_expr_call(struct checker *state, struct expr_call *expr)
{
    struct binding *bind;
    struct decl *callee_decl;
    struct type *proc;
    size_t i;
    bool saved_callee, ok_op, diverges;

    saved_callee = state->in_call_callee;
    state->in_call_callee = true;
    ok_op = checker_expr_typed(state, expr->op, NULL, "callee expression");
    state->in_call_callee = saved_callee;
    if (!ok_op)
        return false;

    proc = expr->op->type;
    if (type_is_invalid(proc)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (!state->in_comptime) {
        bind = expr_get_binding(expr->op);
        callee_decl = bind ? (bind->orig_decl ? bind->orig_decl : bind->decl)
                           : NULL;
        if (type_is_comptime(proc) ||
            (bind && BIND_IS_COMPTIME(bind)) ||
            (callee_decl && callee_decl->bind &&
             BIND_IS_COMPTIME(callee_decl->bind))) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Compile-time procedure cannot be called at runtime\n");
            expr->expr.type = type_get_invalid();
            return false;
        }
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
        TYCHK_ERROR(state, expr->expr.span,
                    "Expected procedure type, but got '%pT'\n",
                    proc);
        return false;
    }

    if (proc->proc.args_count != expr->args_count) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Procedure expects %zu arguments, but %zu were provided\n",
                    proc->proc.args_count, expr->args_count);

        bind = expr_get_binding(expr->op);
        if (bind && bind->decl) {
            TYCHK_INFO(state, bind->decl->span,
                       "Procedure '%pS' was declared here\n",
                       bind->sym);
        }
        return false;
    }

    diverges = false;
    for (i = 0; i < expr->args_count; i++) {
        if (!checker_expr_typed(state, expr->args[i], proc->proc.args[i], NULL)) {
            if (!type_is_invalid(expr->args[i]->type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Argument has type '%pT', expected '%pT'\n",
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
                TYCHK_ERROR(state, expr->op->span,
                            "Cannot slice non-memory array value\n");
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!checker_check_packed_align(state, expr->expr.span, expr->op,
                                            expr->op->type->array.item,
                                            "slice")) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            expr->expr.type = type_get_slice_qual(NULL,
                                                  expr_lvalue_quals(expr->op),
                                                  expr->op->type->array.item);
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

            expr->expr.type = type_get_slice_qual(NULL, expr->op->type->quals,
                                                  expr->op->type->pointer);
            return true;
        }

        TYCHK_ERROR(state, expr->expr.span,
                    "Cannot slice type '%pT'\n",
                    expr->op->type);
        return false;
    }

    if (!type_is_integer(expr->index->type)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Expected index of integer or range type, but got '%pT'\n",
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot index zero-length array of uninhabited type '%pT'\n",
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
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot index slice of uninhabited type '%pT'\n",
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

    TYCHK_ERROR(state, expr->expr.span,
                "Cannot index into type '%pT'\n",
                expr->op->type);
    return false;
}

static bool
checker_expr_access(struct checker *state, struct expr_access *expr)
{
    struct type *type, *field_type;
    struct binding *bind;
    unsigned index;

    if (!checker_expr(state, expr->op, NULL))
        return false;

    type = expr->op->type;
    if (type_is_invalid(type)) {
        expr->expr.type = type_get_invalid();
        return true;
    }

    if (TYPE_IS_NEVER(type)) {
        expr->expr.type = type_get_never(NULL);
        return true;
    }

    if (TYPE_IS_MODULE(type)) {
        if (!checker_resolve_seal(state, expr->expr.span,
                                  state->curr_scope, type->module.scope)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        bind = scope_lookup_local(type->module.scope, expr->field);
        if (!bind) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Module '%pS' has no member named '%pS'\n",
                        type->module.scope->name, expr->field);
            return false;
        }

        if (!checker_binding_visible(state, bind, expr->expr.span)) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        type = checker_binding_type(state, bind, expr->expr.span);
        if (!type) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (BIND_IS_TYPE(bind)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Type '%pS' cannot be used as a value\n",
                        expr->field);
            return false;
        }

        if (!state->in_comptime && BIND_IS_COMPTIME(bind)) {
            struct decl *orig_decl;
            orig_decl = bind->orig_decl ? bind->orig_decl : bind->decl;
            if (orig_decl && DECL_IS_VAR(orig_decl)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Compile-time variable '%pS' cannot be used at runtime\n",
                            expr->field);
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!state->in_call_callee) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Compile-time procedure '%pS' cannot be used at runtime\n",
                            expr->field);
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        if (BIND_IS_CONST(bind))
            expr->expr.ctval = bind->ctval;
        expr->expr.type = type;
        expr->bind = bind;
        return true;
    }

    /*
     * Automatically dereference struct and slice pointers
     */
    while (TYPE_IS_PTR(type)) {
        type = type->pointer;
    }

    if (TYPE_IS_SIG(type)) {
        if (!TYPE_IS_PTR(expr->op->type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Cannot access member '%pS' on bare signature '%pT'\n",
                        expr->field, type);
            expr->expr.type = type_get_invalid();
            return false;
        }

        bind = sig_lookup_slot(type->sig.scope, expr->field, &index);
        if (!bind) {
            bind = scope_lookup_local(type->sig.scope, expr->field);
            if (bind && BIND_IS_TYPE(bind)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Type '%pS' cannot be used as a value\n",
                            expr->field);
            } else if (bind && BIND_IS_COMPTIME(bind)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Compile-time member '%pS' is not available through vtable pointer '*%pT'\n",
                            expr->field, type);
            } else {
                TYCHK_ERROR(state, expr->expr.span,
                            "Signature '%pT' has no member named '%pS'\n",
                            type, expr->field);
            }
            expr->expr.type = type_get_invalid();
            return false;
        }

        field_type = checker_binding_type(state, bind, expr->expr.span);
        if (!field_type) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        if (type_is_invalid(field_type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }
        expr->is_let = BIND_IS_LET(bind);
    } else {
        if (!TYPE_IS_STRUCT(type) && !TYPE_IS_SLICE(type) &&
            !TYPE_IS_RANGE(type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Cannot access field '%pS' on non-struct type '%pT'\n",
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
    }

    if (TYPE_IS_PTR(expr->op->type) && type_is_sized(field_type)) {
        if (!checker_resolve_layout(state, field_type)) {
            expr->expr.type = type_get_invalid();
            return false;
        }
        if (!type_is_inhabited(field_type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Cannot access uninhabited field '%pS' of type '%pT' through pointer\n",
                        expr->field, field_type);
            return false;
        }
    }

    /*
     * While slice 'ptr' propagates the inner type, struct access and
     * slice 'len' must coerce the operand explicitly
     */
    if (TYPE_IS_STRUCT(type) || TYPE_IS_SIG(type) ||
        (TYPE_IS_SLICE(type) && expr->field == symbol_len)) {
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
    struct type *type, *item_target, *join;
    size_t i, j;

    // XXX: Allow [] in the future?
    if (expr->args_count == 0) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Empty array literal is not allowed\n");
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
        TYCHK_ERROR(state, expr->args[0]->span,
                    "Array element has unsized type '%pT'\n",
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
         * Coerce all elements up to a common joined or concrete type
         */
        join = checker_join_quals(type, expr->args[i]->type);
        if (!join)
            join = expr->args[i]->type;

        for (j = 0; j <= i; j++) {
            if (!checker_expr_coerce(state, expr->args[j], join)) {
                if (!type_is_invalid(expr->args[j]->type)) {
                    TYCHK_ERROR(state, expr->args[j]->span,
                                "Elements have mismatched types '%pT' and '%pT'\n",
                                expr->args[j]->type, expr->args[i]->type);
                }
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        type = join;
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

    /*
     * Anonymous struct literals
     */
    if (!expr->op) {
        if (target && TYPE_IS_STRUCT(target) && !target->strukt.decl &&
            target->strukt.fields_count == expr->fields_count) {
            for (i = 0; i < expr->fields_count; i++) {
                if (!type_field_lookup(target, expr->fields[i].field->sym,
                                       NULL, NULL)) {
                    target = NULL;
                    break;
                }
            }
        } else {
            target = NULL;
        }

        for (i = 0; i < expr->fields_count; i++) {
            if (expr->fields[i].colon && expr->fields[i].value) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Struct literals use '=', not ':'\n");
                ok = false;
                continue;
            }

            /*
             * Iterate fields to prevent invalid duplicates
             */
            for (j = 0; j < i; j++) {
                if (expr->fields[j].field->sym == expr->fields[i].field->sym) {
                    TYCHK_ERROR(state, expr->fields[i].field->expr.span,
                                "Field '%pS' initialized more than once\n",
                                expr->fields[i].field->sym);
                    ok = false;
                    break;
                }
            }

            if (!expr->fields[i].value) {
                expr->fields[i].value = &expr->fields[i].field->expr;
            }

            field_target = NULL;
            if (target) {
                type_field_lookup(target, expr->fields[i].field->sym,
                                  &field_target, NULL);
            }

            /*
             * Leave untyped literals here and coerce the whole struct later on
             */
            if (!checker_expr(state, expr->fields[i].value, field_target)) {
                expr->fields[i].value->type = type_get_invalid();
                ok = false;
            } else if (!type_is_untyped(expr->fields[i].value->type) &&
                       !type_is_invalid(expr->fields[i].value->type) &&
                       !type_is_sized(expr->fields[i].value->type)) {
                TYCHK_ERROR(state, expr->fields[i].value->span,
                            "Anonymous struct field '%pS' has unsized type '%pT'\n",
                            expr->fields[i].field->sym,
                            expr->fields[i].value->type);
                expr->fields[i].value->type = type_get_invalid();
                ok = false;
            }
        }

        if (ok) {
            scratch_begin(&scratch);
            for (i = 0; i < expr->fields_count; i++) {
                slot = scratch_append(&scratch, sizeof(struct struct_field));
                slot->name = expr->fields[i].field->sym;
                slot->type = expr->fields[i].value->type;
                slot->index = i;
            }
            type = type_get_struct(NULL, NULL, NULL,
                                   scratch_data(&scratch), expr->fields_count,
                                   target ? target->strukt.packed : false);
            scratch_end(&scratch);

            if (!type_is_untyped(type) && !type_try_sizeof(type, NULL)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Struct type is too large\n");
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
        TYCHK_ERROR(state, expr->op->span,
                    "Expected struct type for literal, but got '%pT'\n",
                    type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!state->in_comptime && type_is_comptime(type)) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Compile-time struct '%pT' cannot be constructed at runtime\n",
                    type);
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!checker_resolve_layout(state, type)) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    for (i = 0; i < expr->fields_count; i++) {
        field = NULL;

        if (expr->fields[i].colon && expr->fields[i].value) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Struct literals use '=', not ':'\n");
            ok = false;
            continue;
        }

        for (j = 0; j < i; j++) {
            if (expr->fields[j].field->sym == expr->fields[i].field->sym) {
                TYCHK_ERROR(state, expr->fields[i].field->expr.span,
                            "Field '%pS' initialized more than once\n",
                            expr->fields[i].field->sym);
                ok = false;
                break;
            }
        }

        for (j = 0; j < type->strukt.fields_count; j++) {
            if (type->strukt.fields[j].name == expr->fields[i].field->sym) {
                field = &type->strukt.fields[j];
                break;
            }
        }

        if (!field) {
            TYCHK_ERROR(state, expr->fields[i].field->expr.span,
                        "Struct '%pT' has no field named '%pS'\n",
                        type, expr->fields[i].field->sym);

            if (type->strukt.decl) {
                TYCHK_INFO(state, type->strukt.decl->decl.span,
                           "Struct '%pT' was declared here\n",
                           type);
            }
            ok = false;
            continue;
        }

        // XXX: Maybe customize the error for this?
        if (!expr->fields[i].value) {
            /*
             * Synthesize value if we don't get an explicit expression
             */
            expr->fields[i].value = &expr->fields[i].field->expr;
        }

        if (!checker_expr_typed(state, expr->fields[i].value, field->type, NULL)) {
            if (!type_is_invalid(expr->fields[i].value->type)) {
                TYCHK_ERROR(state, expr->fields[i].value->span,
                            "Field '%pS' type mismatch, got '%pT' instead of '%pT'\n",
                            expr->fields[i].field->sym,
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
                if (expr->fields[i].field->sym == type->strukt.fields[j].name) {
                    field = &type->strukt.fields[j];
                    break;
                }
            }
            if (!field) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot omit uninhabited field '%pS' of type '%pT'\n",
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

    if (!checker_reject_attrs(state, path->attr, "@offset_of field"))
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
        TYCHK_ERROR(state, path->span,
                    "Expected a field name in @offset_of\n");
        return NULL;
    }

    if (!TYPE_IS_STRUCT(type) && !TYPE_IS_SLICE(type) && !TYPE_IS_RANGE(type)) {
        TYCHK_ERROR(state, path->span,
                    "Cannot take field offset of non-struct type '%pT'\n",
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
checker_expr_macro(struct checker *state, struct expr_macro *expr,
                   struct type *target)
{
    struct type *arg, *op_target, *type;
    enum eval_status status;
    unsigned quals;
    size_t offset, bits;
    int64_t count;
    bool neg;

    if (expr->macro.tag != MACRO_INVALID)
        return true;

    if (expr->name == symbol_typeof) {
        TYCHK_ERROR(state, expr->expr.span,
                    "'@%pS' produces a type and cannot be used as a value\n",
                    expr->name);
        return false;
    }

    if (expr->name == symbol_sizeof || expr->name == symbol_alignof) {
        if (expr->body || expr->args_count != 1) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 1 argument and no block\n");
            return false;
        }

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

        if (expr->name == symbol_sizeof) {
            expr->macro.tag = MACRO_SIZEOF;
            expr->macro.value = value_from_u64(type_sizeof(type));
        } else {
            expr->macro.tag = MACRO_ALIGNOF;
            expr->macro.value = value_from_u64(type_alignof(type));
        }

        expr->expr.type = type_get_any_int();
        return true;
    }

    if (expr->name == symbol_countof) {
        if (expr->body || expr->args_count != 1) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 1 argument and no block\n");
            return false;
        }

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
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected an array type, but got '%pT'\n",
                        type);
            return false;
        }

        expr->macro.tag = MACRO_COUNTOF;
        expr->macro.value = value_from_u64(type->array.count);
        expr->expr.type = type_get_any_int();
        return true;
    }

    if (expr->name == symbol_offsetof) {
        if (expr->body || expr->args_count != 2) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 2 arguments: @offset_of(type, field)\n");
            return false;
        }

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (type_is_invalid(type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        offset = 0;
        if (!checker_offset_path(state, type, expr->args[1], &offset))
            return false;

        expr->macro.tag = MACRO_OFFSETOF;
        expr->macro.value = value_from_u64(offset);
        expr->expr.type = type_get_any_int();
        return true;
    }

    if (expr->name == symbol_cast) {
        if (expr->body || expr->args_count != 2) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 2 arguments: @cast(type, expr)\n");
            return false;
        }

        {
            bool saved_ct, ok_cnt;
            saved_ct = state->in_comptime;
            state->in_comptime = true;
            ok_cnt = checker_expr(state, expr->args[1], NULL);
            state->in_comptime = saved_ct;
            if (!ok_cnt)
                return false;
        }

        type = checker_resolve_raw(state, expr->args[0]);
        if (!type)
            return false;

        if (type_is_invalid(type) || type_is_invalid(expr->args[1]->type)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (TYPE_IS_NEVER(expr->args[1]->type)) {
            if (!type_is_scalar(type)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Unsupported non-scalar cast from type '%pT' to '%pT'\n",
                            expr->args[1]->type, type);
                return false;
            }
            expr->macro.tag = MACRO_CAST;
            expr->expr.type = type_get_never(NULL);
            return true;
        }

        if (TYPE_IS_ANY_INT(expr->args[1]->type)) {
            /*
             * For concrete integers and pointers try to coerce them
             * to prevent errors on the overflow of large literals
             */
            op_target = NULL;
            if (TYPE_IS_INT(type) || TYPE_IS_UINT(type) || TYPE_IS_PTR(type)) {
                bits = (TYPE_IS_INT(type) || TYPE_IS_UINT(type))
                     ? 64
                     : type_ptr_bits();
                if (EXPR_IS_UNOP(expr->args[1]) &&
                    EXPR_AS_UNOP(expr->args[1])->unop == UNOP_NEG) {
                    neg = true;
                } else {
                    status = eval_try_ctval(&state->eval, expr->args[1]);
                    if (status == EVAL_ERROR) {
                        expr->expr.type = type_get_invalid();
                        return false;
                    }
                    neg = status == EVAL_OK &&
                          value_is_negative(expr->args[1]->ctval);
                }
                op_target = neg
                          ? type_get_int(NULL, bits)
                          : type_get_uint(NULL, bits);
            }

            if (!checker_expr_coerce(state, expr->args[1], op_target)) {
                if (!type_is_invalid(expr->args[1]->type)) {
                    TYCHK_ERROR(state, expr->args[1]->span,
                                "Cannot coerce argument of @cast to '%pT'\n",
                                type);
                }
                return false;
            }
        } else if (!checker_expr_infer(state, expr->args[1], NULL,
                                       "@cast argument")) {
            return false;
        }

        if (!type_is_scalar(expr->args[1]->type) || !type_is_scalar(type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Unsupported non-scalar cast from type '%pT' to '%pT'\n",
                        expr->args[1]->type, type);
            return false;
        }

        expr->macro.tag = MACRO_CAST;
        expr->expr.type = type;
        return true;
    }

    if (expr->name == symbol_slice) {
        if (expr->body || expr->args_count != 1) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 1 argument: @slice(array)\n");
            return false;
        }

        if (!checker_expr(state, expr->args[0], NULL))
            return false;

        arg = expr->args[0]->type;
        if (type_is_invalid(arg)) {
            expr->expr.type = type_get_invalid();
            return true;
        }

        if (TYPE_IS_ARRAY(arg)) {
            if (!expr_is_mem(expr->args[0])) {
                TYCHK_ERROR(state, expr->args[0]->span,
                            "Cannot slice non-memory array value\n");
                expr->expr.type = type_get_invalid();
                return false;
            }
            if (!checker_check_packed_align(state, expr->expr.span,
                                            expr->args[0], arg->array.item,
                                            "slice")) {
                expr->expr.type = type_get_invalid();
                return false;
            }
            quals = expr_lvalue_quals(expr->args[0]);
            type = arg->array.item;
        } else if (TYPE_IS_PTR(arg) && TYPE_IS_ARRAY(arg->pointer)) {
            quals = arg->quals;
            type = arg->pointer->array.item;
        } else {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected an array or pointer to array, but got '%pT'\n",
                        arg);
            return false;
        }

        expr->macro.tag = MACRO_SLICE;
        expr->expr.type = type_get_slice_qual(NULL, quals, type);
        return true;
    }

    if (expr->name == symbol_null) {
        if (expr->body || expr->args_count > 1) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 0 or 1 argument: @null() or @null(type)\n");
            return false;
        }

        if (expr->args_count == 0) {
            type = (target && TYPE_IS_PTR(target)) ? target : type_get_any();
        } else {
            type = checker_resolve_raw(state, expr->args[0]);
            if (!type)
                return false;

            if (type_is_invalid(type)) {
                expr->expr.type = type_get_invalid();
                return true;
            }

            if (!TYPE_IS_PTR(type)) {
                TYCHK_ERROR(state, expr->args[0]->span,
                            "Expected pointer type in '@null', but got '%pT'\n",
                            type);
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        expr->macro.tag = MACRO_ZERO;
        expr->expr.type = type;
        return true;
    }

    if (expr->name == symbol_zero || expr->name == symbol_undef) {
        if (expr->body || expr->args_count > 1) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 0 or 1 argument: @%pS() or @%pS(type)\n",
                        expr->name, expr->name);
            return false;
        }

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
                TYCHK_ERROR(state, expr->expr.span,
                            "Cannot initialize uninhabited type '%pT'\n",
                            type);
                expr->expr.type = type_get_invalid();
                return false;
            }
        }

        expr->macro.tag = expr->name == symbol_zero
                        ? MACRO_ZERO
                        : MACRO_UNDEF;
        expr->expr.type = type;
        return true;
    }

    if (expr->name == symbol_fill) {
        if (expr->body || expr->args_count < 1 || expr->args_count > 2) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected 1 or 2 arguments: @fill(value) or @fill(value, count)\n");
            return false;
        }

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
                    TYCHK_ERROR(state, expr->args[0]->span,
                                "Array element has unsized type '%pT'\n",
                                type);
                    return false;
                }

                expr->macro.tag = MACRO_FILL;
                expr->expr.type = type_get_any();
                return true;
            }

            if (!TYPE_IS_ARRAY(target)) {
                TYCHK_ERROR(state, expr->expr.span,
                            "Expected array target type for @fill, but got '%pT'\n",
                            target);
                expr->expr.type = type_get_invalid();
                return false;
            }

            if (!checker_expr_typed(state, expr->args[0], target->array.item, NULL)) {
                if (!type_is_invalid(expr->args[0]->type)) {
                    TYCHK_ERROR(state, expr->args[0]->span,
                                "Cannot fill array element of type '%pT' with type '%pT'\n",
                                target->array.item, expr->args[0]->type);
                }
                expr->expr.type = type_get_invalid();
                return false;
            }

            expr->macro.tag = MACRO_FILL;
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

        if (!checker_eval_const(state, expr->args[1], &count))
            return false;

        type = expr->args[0]->type;
        if (TYPE_IS_NEVER(type) && op_target)
            type = op_target;

        type = checker_resolve_array(state, expr->expr.span, type, count);
        if (!type) {
            expr->expr.type = type_get_invalid();
            return false;
        }

        expr->macro.tag = MACRO_FILL;
        expr->expr.type = type;
        return true;
    }

    TYCHK_ERROR(state, expr->expr.span,
                "Unknown builtin macro '@%pS'\n",
                expr->name);
    return false;
}

static bool checker_decl_var(struct checker *state, struct decl_var *decl);

static bool checker_decl_const(struct checker *state, struct decl_const *decl);

static bool
checker_block_item(struct checker *state, struct decl *decl)
{
    struct expr *expr;

    switch (decl->tag) {
        case DECL_VAR:
            return checker_decl_var(state, DECL_AS_VAR(decl));

        case DECL_CONST:
            return checker_decl_const(state, DECL_AS_CONST(decl));

        case DECL_EXPR:
            expr = DECL_AS_EXPR(decl)->expr;
            if (!checker_expr_typed(state, expr, NULL,
                                    "expression statement"))
                return false;

            if (type_is_invalid(expr->type))
                return true;

            if (!type_is_sized(expr->type)) {
                TYCHK_ERROR(state, expr->span,
                            "Expression statement has unsized type '%pT'\n",
                            expr->type);
                expr->type = type_get_invalid();
                return false;
            }
            return true;

        default:
            TYCHK_ERROR(state, decl->span,
                        "Declaration of this kind is not allowed inside blocks\n");
            return false;
    }
}

static bool
checker_expr_block(struct checker *state, struct expr_block *expr)
{
    struct decl *item;
    struct expr *item_expr;
    size_t i, locals;
    bool ok, diverges;

    locals = state->locals_count;
    ok = true;
    diverges = false;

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
        } else if (DECL_IS_VAR(item)) {
            item_expr = DECL_AS_VAR(item)->value;
            if (item_expr && TYPE_IS_NEVER(item_expr->type))
                diverges = true;
        }
    }

    checker_local_pop(state, locals);
    if (!ok) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    expr->expr.type = diverges ? type_get_never(NULL) : type_get_void(NULL);
    return true;
}

static bool
checker_expr_if(struct checker *state, struct expr_if *expr)
{
    bool ok = true;
    bool diverges;

    if (!checker_expr_typed(state, expr->cond, type_get_bool(NULL), NULL)) {
        if (!type_is_invalid(expr->cond->type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Condition must be 'bool', but got '%pT'\n",
                        expr->cond->type);
        }
        ok = false;
    }

    if (!checker_expr(state, expr->b_true, NULL)) {
        ok = false;
    }

    if (expr->b_false && !checker_expr(state, expr->b_false, NULL)) {
        ok = false;
    }

    if (!ok) {
        expr->expr.type = type_get_invalid();
        return false;
    }

    diverges = TYPE_IS_NEVER(expr->cond->type)
            || (TYPE_IS_NEVER(expr->b_true->type) &&
                expr->b_false && TYPE_IS_NEVER(expr->b_false->type));
    expr->expr.type = diverges ? type_get_never(NULL) : type_get_void(NULL);
    return true;
}

static bool
checker_expr_return(struct checker *state, struct expr_return *expr)
{
    if (!state->ret_type) {
        TYCHK_ERROR(state, expr->expr.span,
                    "Cannot use 'return' outside of a procedure\n");
        expr->expr.type = type_get_invalid();
        return false;
    }

    if (!expr->value) {
        if (!checker_cmp(state, state->ret_type, type_get_void(NULL))) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Expected return value of type '%pT'\n",
                        state->ret_type);
            expr->expr.type = type_get_invalid();
            return false;
        }
    } else if (!checker_expr_typed(state, expr->value, state->ret_type, NULL)) {
        if (!type_is_invalid(state->ret_type) &&
            !type_is_invalid(expr->value->type)) {
            TYCHK_ERROR(state, expr->expr.span,
                        "Cannot return type '%pT' from procedure expecting '%pT'\n",
                        expr->value->type, state->ret_type);
        }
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
            TYCHK_ERROR(state, expr->expr.span,
                        "Condition must be 'bool', but got '%pT'\n",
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
        TYCHK_ERROR(state, expr->span,
                    "Cannot break outside of a loop\n");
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
        TYCHK_ERROR(state, expr->span,
                    "Cannot continue outside of a loop\n");
        ok = false;
    }

    expr->type = ok ? type_get_never(NULL) : type_get_invalid();
    return ok;
}

static bool
checker_expr(struct checker *state, struct expr *expr,
             struct type *target)
{
    if (!checker_reject_attrs(state, expr->attr, "expressions")) {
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
            TYCHK_ERROR(state, expr->span,
                        "Anonymous signature cannot be used as a value\n");
            expr->type = type_get_invalid();
            return false;

        case EXPR_MACRO:
            return checker_expr_macro(state, EXPR_AS_MACRO(expr), target);

        case EXPR_BLOCK:
            return checker_expr_block(state, EXPR_AS_BLOCK(expr));

        case EXPR_IF:
            return checker_expr_if(state, EXPR_AS_IF(expr));

        case EXPR_RETURN:
            return checker_expr_return(state, EXPR_AS_RETURN(expr));

        case EXPR_WHILE:
            return checker_expr_while(state, EXPR_AS_WHILE(expr));

        case EXPR_BREAK:
            return checker_expr_break(state, expr);

        case EXPR_CONTINUE:
            return checker_expr_continue(state, expr);

        default:
            unreachable();
    }
}

/*
 * Declarations
 */
static bool checker_register_decl(struct checker *state, struct decl *decl);

static bool checker_register_file(struct checker *state, struct modfile *file);

static bool
checker_register_binding(struct checker *state, struct decl *decl,
                         struct symbol *sym)
{
    struct binding *bind;

    if (sym == symbol_underscore) {
        TYCHK_ERROR(state, decl->span,
                    "Identifier '_' cannot be used as a declaration name\n");
        return false;
    }

    /*
     * Duplicates are reported, but then we push them anyway
     * This way, we can check their inner nodes in the validate step
     */

    bind = scope_lookup_local(state->curr_scope, sym);
    if (!bind)
        return true;

    TYCHK_ERROR(state, decl->span,
                "Redefinition of symbol '%pS'\n", sym);

    if (bind->decl) {
        TYCHK_INFO(state, bind->decl->span,
                   "Symbol '%pS' was originally declared here\n",
                   bind->sym);
    }
    return false;
}

static struct symbol *
checker_import_target(struct checker *state, struct expr *path)
{
    struct expr_access *access;

    if (!checker_reject_attrs(state, path->attr, "imports"))
        return NULL;

    if (EXPR_IS_IDENT(path)) {
        return EXPR_AS_IDENT(path)->sym;
    }

    if (EXPR_IS_ACCESS(path)) {
        access = EXPR_AS_ACCESS(path);

        /*
         * Validate the rest of the subtree before returning
         */
        if (!checker_import_target(state, access->op))
            return NULL;

        return access->field;
    }

    TYCHK_ERROR(state, path->span,
                "Invalid expression in import path\n");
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

    if (!checker_reject_attrs(state, decl->decl.attr, "imports"))
        ok = false;

    extract = EXPR_IS_STRUCT(decl->expr)
            ? EXPR_AS_STRUCT(decl->expr)
            : NULL;
    if (extract && !checker_reject_attrs(state, extract->expr.attr, "imports"))
        ok = false;

    path = extract ? extract->op : decl->expr;
    if (!path) {
        TYCHK_ERROR(state, decl->decl.span,
                    "Expected module path in import\n");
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
        bind = scope_push(state->curr_scope, target, NULL, &decl->decl, 0);
        return ok;
    }

    /*
     * For imports that extract values (import A.B.C {foo = bar; baz})
     * we need to register everything with the respective import_sym
     */
    for (i = 0; i < extract->fields_count; i++) {
        value = extract->fields[i].value;
        local = extract->fields[i].field->sym;
        orig = local;

        if (extract->fields[i].colon) {
            TYCHK_ERROR(state, extract->expr.span,
                        "Import extraction uses '=', not ':'\n");
            ok = false;
            continue;
        }

        if (value) {
            if (!EXPR_IS_IDENT(value)) {
                TYCHK_ERROR(state, value->span,
                            "Extraction alias must be a simple identifier\n");
                ok = false;
                continue;
            }
            if (!checker_reject_attrs(state, value->attr, "imports")) {
                ok = false;
                continue;
            }
            orig = EXPR_AS_IDENT(extract->fields[i].value)->sym;
            if (orig == symbol_underscore) {
                TYCHK_ERROR(state, value->span,
                            "Identifier '_' cannot be imported as a member\n");
                ok = false;
                continue;
            }
        }

        if (local == symbol_underscore) {
            if (value) {
                TYCHK_ERROR(state, extract->fields[i].field->expr.span,
                            "Wildcard import '_' cannot have an alias\n");
                ok = false;
                continue;
            }
            if (extract->fields_count > 1) {
                TYCHK_ERROR(state, extract->fields[i].field->expr.span,
                            "Wildcard import '_' cannot be combined with other items\n");
                ok = false;
                continue;
            }

            bind = scope_push(state->curr_scope, local, NULL, &decl->decl, 0);
            bind->import_sym = local;
            continue;
        }

        if (!checker_register_binding(state, &decl->decl, local)) {
            ok = false;
            continue;
        }

        bind = scope_push(state->curr_scope, local, NULL, &decl->decl, 0);
        bind->import_sym = orig;
    }

    return ok;
}

static bool
checker_decl_var(struct checker *state, struct decl_var *decl)
{
    struct attr *attr;
    bool has_align = false, ok = true;

    for (attr = decl->decl.attr; attr != NULL; attr = attr->next) {
        checker_attr_lookup(state, attr);
        if (attr->def == state->builtin_attrs[ATTR_ALIGN]) {
            if (has_align) {
                TYCHK_ERROR(state, attr->span,
                            "Duplicate attribute '#%pS'\n", attr->name);
                ok = false;
                continue;
            }
            has_align = true;
            if (!checker_attr_align(state, attr, &decl->align))
                ok = false;
        } else {
            TYCHK_ERROR(state, attr->span,
                        "Attribute '#%pS' is not allowed on local variables\n",
                        attr->name);
            ok = false;
        }
    }

    /*
     * The user could have provided an explicit type
     */
    if (decl->type) {
        if (!checker_resolve_type(state, &decl->type)) {
            ok = false;
        } else if (!type_is_invalid(decl->type) && !type_is_sized(decl->type)) {
            TYCHK_ERROR(state, decl->decl.span,
                        "Variable '%pS' has unsized type '%pT', consider using a pointer instead\n",
                        decl->sym, decl->type);
            ok = false;
            decl->type = type_get_invalid();
        }
    }

    if (decl->value) {
        if (!decl->type) {
            if (!checker_expr_typed(state, decl->value, NULL, NULL)) {
                if (!type_is_invalid(decl->value->type)) {
                    TYCHK_ERROR(state, decl->value->span,
                                "Cannot infer type of variable '%pS'\n",
                                decl->sym);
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
            if (!checker_expr_typed(state, decl->value, decl->type, NULL)) {
                if (!type_is_invalid(decl->type) &&
                    !type_is_invalid(decl->value->type)) {
                    TYCHK_ERROR(state, decl->decl.span,
                                "Cannot initialize variable of type '%pT' with type '%pT'\n",
                                decl->type, decl->value->type);
                }
                ok = false;
            } else if (type_is_invalid(decl->value->type)) {
                ok = false;
            }
        }
    } else {
        TYCHK_ERROR(state, decl->decl.span,
                    "Variable '%pS' requires an initializer\n",
                    decl->sym);
        ok = false;

        if (!decl->type) {
            decl->type = type_get_invalid();
        }
    }

    if (!type_is_invalid(decl->type) && !type_is_sized(decl->type)) {
        TYCHK_ERROR(state, decl->decl.span,
                    "Variable '%pS' has unsized type '%pT', consider using a pointer instead\n",
                    decl->sym, decl->type);
        ok = false;
        decl->type = type_get_invalid();
    } else if (!state->in_comptime && !type_is_invalid(decl->type) &&
               type_is_comptime(decl->type)) {
        TYCHK_ERROR(state, decl->decl.span,
                    "Variable '%pS' cannot have compile-time type '%pT' in runtime procedure\n",
                    decl->sym, decl->type);
        ok = false;
        decl->type = type_get_invalid();
    }

    if (!checker_check_var_align(state, decl))
        ok = false;

    // TODO: Allow underscore redefinition? (var _ = ...)
    if (decl->sym != symbol_underscore) {
        decl->slot = checker_local_push(state, decl->sym, decl->type,
                                        decl->is_let);
    }
    return ok;
}

static bool
checker_decl_const(struct checker *state, struct decl_const *decl)
{
    struct value ctval;
    bool ok;

    if (!checker_reject_attrs(state, decl->decl.attr, "local constants"))
        return false;

    ok = checker_eval_const_decl(state, decl, &ctval);
    if (decl->sym != symbol_underscore) {
        checker_local_push(state, decl->sym, decl->type, false);
        state->locals[state->locals_count - 1].ctval = ctval;
        state->locals[state->locals_count - 1].slot = UINT_MAX;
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
        TYCHK_ERROR(state, decl->decl.span,
                    "Module '%pS' has a malformed body\n",
                    decl->sym);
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
    struct decl_var *var;
    struct decl_const *konst;
    size_t i;
    bool ok = true;

    if (!decl->block || !EXPR_IS_BLOCK(decl->block)) {
        TYCHK_ERROR(state, decl->decl.span,
                    "Signature '%pS' has a malformed body\n",
                    decl->sym);
        return false;
    }

    block = EXPR_AS_BLOCK(decl->block);
    for (i = 0; i < block->items_count; i++) {
        item = block->items[i];

        switch (item->tag) {
            case DECL_PROC:
                proc = DECL_AS_PROC(item);
                if (proc->body) {
                    TYCHK_ERROR(state, item->span,
                                "Procedure '%pS' in signature cannot have a body\n",
                                proc->sym);
                    ok = false;
                }
                break;

            case DECL_VAR:
                var = DECL_AS_VAR(item);
                if (!var->type) {
                    TYCHK_ERROR(state, item->span,
                                "Variable '%pS' in signature must have a type\n",
                                var->sym);
                    ok = false;
                    var->type = type_get_invalid();
                }

                if (var->value) {
                    TYCHK_ERROR(state, item->span,
                                "Variable '%pS' in signature cannot have an initializer\n",
                                var->sym);
                    ok = false;
                    var->type = type_get_invalid();
                }
                break;

            case DECL_TYPE:
                break;

            case DECL_CONST:
                konst = DECL_AS_CONST(item);
                if (!konst->value) {
                    TYCHK_ERROR(state, item->span,
                                "Constant '%pS' in signature must have an initializer\n",
                                konst->sym);
                    ok = false;
                    continue;
                }
                break;

            case DECL_STRUCT:
                TYCHK_ERROR(state, item->span,
                            "Struct declarations are not allowed inside signature, use 'type' instead\n");
                ok = false;
                continue;

            case DECL_IMPORT:
                TYCHK_ERROR(state, item->span,
                            "Imports are not allowed inside signature\n");
                ok = false;
                continue;

            default:
                TYCHK_ERROR(state, item->span,
                            "Declaration of this kind is not allowed inside signature\n");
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
        TYCHK_ERROR(state, mod->decl.span,
                    "Nested module '%pS' must have a body\n",
                    mod->sym);
        return false;
    }

    file_mod = DECL_AS_MODULE(state->curr_scope->decl);
    if (mod->sym != file_mod->sym) {
        TYCHK_ERROR(state, mod->decl.span,
                    "Module header '%pS' does not match file module name '%pS'\n",
                    mod->sym, file_mod->sym);
        return false;
    }

    if (!mod->sig) {
        TYCHK_ERROR(state, mod->decl.span,
                    "Module header '%pS' must specify a signature\n",
                    mod->sym);
        return false;
    }

    if (file_mod->sig) {
        TYCHK_ERROR(state, mod->decl.span,
                    "Duplicate signature specification for module '%pS'\n",
                    mod->sym);

        TYCHK_INFO(state, file_mod->decl.span,
                   "Signature for module '%pS' was previously specified here\n",
                   mod->sym);
        return false;
    }

    file_mod->sig = mod->sig;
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
    struct decl_const *konst;
    struct scope *saved, *scope;
    struct binding *bind;
    struct symbol *prefix;
    bool packed, comptime, ok = true;

    switch (decl->tag) {
        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            if (!checker_register_binding(state, decl, proc->sym)) {
                ok = false;
            }

            if (!proc->out) {
                proc->out = type_get_void(NULL);
            }

            if (state->curr_scope->decl &&
                DECL_IS_SIG(state->curr_scope->decl)) {
                /*
                 * Procs inside a signature should not be linked
                 */
                bind = scope_push(state->curr_scope, proc->sym, NULL, decl, 0);
            } else if (!proc->body) {
                bind = scope_push(state->curr_scope, proc->sym, NULL, decl,
                                  BIND_LINKED | BIND_EMIT | BIND_EXTERN);
            } else if (proc->sym == symbol_main) {
                bind = scope_push(state->curr_scope, proc->sym, NULL, decl,
                                  BIND_LINKED | BIND_EMIT | BIND_EXPORT);
            } else {
                bind = scope_push(state->curr_scope, proc->sym, NULL, decl,
                                  BIND_LINKED | BIND_EMIT);
            }

            decl->bind = bind;
            return ok;

        case DECL_STRUCT:
            strukt = DECL_AS_STRUCT(decl);
            if (!checker_struct_attrs(state, decl->attr, "structs", &packed,
                                      &comptime))
                ok = false;
            if (!checker_register_binding(state, decl, strukt->sym)) {
                ok = false;
            }

            if (!strukt->type) {
                strukt->type = type_get_struct(NULL, decl, strukt->sym,
                                               strukt->fields,
                                               strukt->fields_count, packed);
            }

            bind = scope_push(state->curr_scope, strukt->sym,
                              strukt->type, decl,
                              comptime
                              ? (BIND_TYPE | BIND_COMPTIME)
                              : (BIND_TYPE | BIND_LINKED | BIND_EMIT));
            decl->bind = bind;
            return ok;

        case DECL_TYPE:
            d_type = DECL_AS_TYPE(decl);
            if (!checker_struct_attrs(state, decl->attr, "type declarations",
                                      NULL, &comptime))
                ok = false;
            if (!checker_register_binding(state, decl, d_type->sym)) {
                ok = false;
            }

            bind = scope_push(state->curr_scope, d_type->sym, NULL, decl,
                              comptime
                              ? (BIND_TYPE | BIND_COMPTIME)
                              : BIND_TYPE);

            /*
             * If no alias type is given, treat as opaque
             */
            if (!d_type->type) {
                bind->type = type_get_opaque(NULL, bind);

                if (state->curr_scope->decl &&
                    DECL_IS_SIG(state->curr_scope->decl)) {
                    SCOPE_SET_FLAG(state->curr_scope, SCOPE_OPAQUE);
                }
            }
            decl->bind = bind;
            return ok;

        case DECL_MODULE:
            mod = DECL_AS_MODULE(decl);
            if (!checker_reject_attrs(state, decl->attr, "modules"))
                ok = false;

            /*
             * Module declarations without a body get interpreted in a
             * special way to support sealing file-level modules
             */
            if (!mod->block) {
                return checker_seal_file(state, mod) && ok;
            }

            if (!checker_register_binding(state, decl, mod->sym)) {
                ok = false;
            }

            if (!mod->type) {
                /*
                 * File modules are handled in checker_register_file, while
                 * module decls inherit the prefix from the enclosing scope
                 */
                prefix = symbol_mangle(state->curr_scope->prefix, mod->sym);

                scope = scope_make(mod->sym, prefix, state->curr_scope, NULL);
                mod->type = type_get_module(NULL, scope);
                scope->decl = decl;
            }

            bind = scope_push(state->curr_scope, mod->sym, mod->type, decl, 0);
            decl->bind = bind;

            saved = state->curr_scope;
            state->curr_scope = mod->type->module.scope;

            if (!checker_register_module(state, mod)) {
                ok = false;
            }

            state->curr_scope = saved;
            return ok;

        case DECL_SIG:
            sig = DECL_AS_SIG(decl);
            if (!checker_reject_attrs(state, decl->attr, "signatures"))
                ok = false;
            if (!checker_register_binding(state, decl, sig->sym)) {
                ok = false;
            }

            if (!sig->type) {
                /*
                 * Signature declarations always inherit the prefix from their
                 * enclosing scope just like modules
                 */
                prefix = symbol_mangle(state->curr_scope->prefix, sig->sym);

                scope = scope_make(sig->sym, prefix, state->curr_scope, NULL);
                sig->type = type_get_sig(NULL, scope);
                scope->decl = decl;
            }

            bind = scope_push(state->curr_scope, sig->sym, sig->type, decl,
                              BIND_TYPE);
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
            if (!checker_register_binding(state, decl, var->sym)) {
                ok = false;
            }

            if (state->curr_scope->decl &&
                DECL_IS_SIG(state->curr_scope->decl)) {
                /*
                 * Globals inside a signature should not be linked
                 */
                bind = scope_push(state->curr_scope, var->sym, NULL, decl,
                                  var->is_let ? BIND_LET : 0);
            } else {
                bind = scope_push(state->curr_scope, var->sym, NULL, decl,
                                  BIND_LINKED | BIND_EMIT |
                                  (var->is_let ? BIND_LET : 0));
            }

            decl->bind = bind;
            return ok;

        case DECL_CONST:
            konst = DECL_AS_CONST(decl);
            if (!checker_register_binding(state, decl, konst->sym)) {
                ok = false;
            }

            bind = scope_push(state->curr_scope, konst->sym, NULL, decl,
                              BIND_CONST);
            decl->bind = bind;
            return ok;

        case DECL_EXPR:
            // TODO: Allow macro calls here
            TYCHK_ERROR(state, decl->span,
                        "Expressions are not allowed at module scope\n");
            return false;

        default:
            unreachable();
    }
}

static bool
checker_register_file(struct checker *state, struct modfile *file)
{
    struct decl_module *mod;
    struct scope *saved, *scope;
    bool ok;

    if (file->registered)
        return true;

    file->registered = true;

    mod = DECL_AS_MODULE(file->decl);
    if (!mod->type) {
        /*
         * Principal modules calculate their prefix from their file path
         */
        scope = scope_make(mod->sym, file->prefix, state->root_scope, file);
        SCOPE_SET_FLAG(scope, SCOPE_FILE);
        mod->type = type_get_module(NULL, scope);
        scope->decl = file->decl;
    }

    saved = state->curr_scope;
    state->curr_scope = mod->type->module.scope;

    ok = checker_register_module(state, mod);

    state->curr_scope = saved;
    return ok;
}

static bool
checker_ctval_supported(const struct type *type, struct value val)
{
    size_t i;

    switch (val.tag) {
        case VALUE_INTEGER:
        case VALUE_BOOL:
        case VALUE_VOID:
        case VALUE_STRING:
            return true;

        case VALUE_AGGREGATE:
            if (TYPE_IS_ARRAY(type)) {
                for (i = 0; i < val.agg.count; i++) {
                    if (!checker_ctval_supported(type->array.item,
                                                 val.agg.items[i]))
                        return false;
                }
                return true;
            }
            if (TYPE_IS_STRUCT(type)) {
                for (i = 0; i < val.agg.count; i++) {
                    if (!checker_ctval_supported(type->strukt.fields[i].type,
                                                 val.agg.items[i]))
                        return false;
                }
                return true;
            }
            return false;

        default:
            return false;
    }
}

static bool
checker_validate_var_init(struct checker *state, struct decl_var *var,
                          struct expr *init)
{
    struct expr_macro *macro;
    struct expr_array *array;
    struct expr_struct *strukt;
    size_t i;

    /*
     * Fast-path zero, undef, and fill initializers without materializing
     * potentially huge compile-time aggregates
     */
    if (EXPR_IS_MACRO(init)) {
        macro = EXPR_AS_MACRO(init);
        if (macro->macro.tag == MACRO_ZERO ||
            macro->macro.tag == MACRO_UNDEF)
            return true;

        if (macro->macro.tag == MACRO_FILL)
            return checker_validate_var_init(state, var, macro->args[0]);

        if (macro->macro.tag == MACRO_EXPR)
            return checker_validate_var_init(state, var, macro->macro.expr);
    }

    if (EXPR_IS_ARRAY(init)) {
        array = EXPR_AS_ARRAY(init);
        for (i = 0; i < array->args_count; i++) {
            if (!checker_validate_var_init(state, var, array->args[i]))
                return false;
        }
        return true;
    }

    if (EXPR_IS_STRUCT(init)) {
        strukt = EXPR_AS_STRUCT(init);
        for (i = 0; i < strukt->fields_count; i++) {
            if (!checker_validate_var_init(state, var, strukt->fields[i].value))
                return false;
        }
        return true;
    }

    if (EXPR_IS_UNOP(init) && EXPR_AS_UNOP(init)->unop == UNOP_ADDROF &&
        TYPE_IS_MODULE(EXPR_AS_UNOP(init)->op->type))
        return true;

    switch (eval_try_ctval(&state->eval, init)) {
        case EVAL_OK:
            if (checker_ctval_supported(init->type, init->ctval))
                return true;

            TYCHK_ERROR(state, init->span,
                        "Global variable '%pS' has unsupported constant type '%pT'\n",
                        var->sym, init->type);
            break;

        case EVAL_NOT_CONST:
            TYCHK_ERROR(state, init->span,
                        "Global variable '%pS' does not have a constant initializer\n",
                        var->sym);
            break;

        case EVAL_ERROR:
            break;

        default:
            unreachable();
    }

    return false;
}

static bool checker_validate_module(struct checker *state,
                                    struct decl_module *mod);

static bool checker_validate_file(struct checker *state, struct modfile *file);

static bool
checker_validate_decl(struct checker *state, struct decl *decl)
{
    struct decl_module *mod;
    struct decl_proc *proc;
    struct decl_var *var;
    struct proc_arg *ptr;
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

            assert(mod->type && "impossible for nested modules");
            if (!TYPE_IS_MODULE(mod->type)) {
                TYCHK_ERROR(state, decl->span,
                            "Module '%pS' was not registered\n",
                            mod->sym);
                return false;
            }

            return checker_validate_module(state, mod);

        case DECL_VAR:
            var = DECL_AS_VAR(decl);
            if (type_is_invalid(var->type))
                return false;

            if (var->decl.bind && var->decl.bind->scope &&
                var->decl.bind->scope->decl &&
                DECL_IS_SIG(var->decl.bind->scope->decl))
                return true;

            if (BIND_IS_COMPTIME(var->decl.bind)) {
                struct value init_val;
                enum eval_status status;

                if (var->decl.bind->comptime_cell)
                    return true;

                if (!var->value) {
                    TYCHK_ERROR(state, var->decl.span,
                                "Global variable '%pS' requires an initializer\n",
                                var->sym);
                    return false;
                }

                if (!checker_resolve_layout(state, var->type))
                    return false;
                if (!type_is_inhabited(var->type)) {
                    TYCHK_ERROR(state, var->decl.span,
                                "Compile-time variable '%pS' has uninhabited type '%pT'\n",
                                var->sym, var->type);
                    return false;
                }

                checker_local_begin(state, &frame, NULL, true);
                if (!var->value->type &&
                    !checker_expr_typed(state, var->value, var->type, NULL)) {
                    if (!type_is_invalid(var->value->type)) {
                        TYCHK_ERROR(state, var->value->span,
                                    "Cannot initialize variable of type '%pT' with type '%pT'\n",
                                    var->type, var->value->type);
                    }
                    checker_local_end(state, &frame);
                    return false;
                }

                status = eval_comptime_init(&state->eval, var->value,
                                            !BIND_IS_LET(var->decl.bind),
                                            &init_val);
                checker_local_end(state, &frame);

                if (status != EVAL_OK) {
                    if (status == EVAL_NOT_CONST) {
                        TYCHK_ERROR(state, var->value->span,
                                    "Compile-time variable '%pS' does not have a constant initializer\n",
                                    var->sym);
                    }
                    return false;
                }

                var->decl.bind->comptime_cell = eval_cell_alloc(&state->eval,
                                                                NULL, init_val);
                var->decl.bind->comptime_cell->read_only =
                    BIND_IS_LET(var->decl.bind);
                return true;
            }

            if (BIND_IS_EXTERN(var->decl.bind)) {
                if (var->value) {
                    TYCHK_ERROR(state, var->value->span,
                                "External variable '%pS' cannot have an initializer\n",
                                var->sym);
                    return false;
                }
                if (!checker_resolve_layout(state, var->type))
                    return false;
                if (!type_is_inhabited(var->type)) {
                    TYCHK_ERROR(state, var->decl.span,
                                "External variable '%pS' has uninhabited type '%pT'\n",
                                var->sym, var->type);
                    return false;
                }
                return true;
            }

            if (!var->value) {
                TYCHK_ERROR(state, var->decl.span,
                            "Global variable '%pS' requires an initializer\n",
                            var->sym);
                return false;
            }

            checker_local_begin(state, &frame, NULL, false);
            if (!checker_expr_typed(state, var->value, var->type, NULL)) {
                if (!type_is_invalid(var->value->type)) {
                    TYCHK_ERROR(state, var->value->span,
                                "Cannot initialize variable of type '%pT' with type '%pT'\n",
                                var->type, var->value->type);
                }
                checker_local_end(state, &frame);
                return false;
            }

            ok = checker_validate_var_init(state, var, var->value);
            checker_local_end(state, &frame);
            return ok;

        case DECL_PROC:
            proc = DECL_AS_PROC(decl);
            assert(proc->out && "impossible return type");

            // TODO: Validate even extern functions
            if (!proc->body)
                return true;

            checker_local_begin(state, &frame, proc->out,
                                (proc->decl.bind &&
                                 BIND_IS_COMPTIME(proc->decl.bind)) ||
                                (proc->decl.bind &&
                                 type_is_comptime(proc->decl.bind->type)));
            for (i = 0; i < proc->args_count; i++) {
                ptr = &proc->args[i];
                if (ptr->sym != symbol_underscore) {
                    ptr->slot = checker_local_push(state, ptr->sym, ptr->type,
                                                   false);
                }
            }

            ok = checker_expr(state, proc->body, NULL);
            checker_local_end(state, &frame);

            if (ok && !type_is_invalid(proc->out) && !TYPE_IS_VOID(proc->out)
                   && !expr_returns(proc->body)) {
                TYCHK_ERROR(state, decl->span,
                            "Procedure '%pS' does not return a value on all branches\n",
                            proc->sym);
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
    struct modfile *file;
    struct scope *saved;
    bool ok;

    if (bind->validated == VALIDATE_DONE)
        return true;

    if (bind->validated == VALIDATE_INVALID)
        return false;

    if (!bind->decl) {
        bind->validated = VALIDATE_DONE;
        return true;
    }

    if (bind->resolved != RESOLVE_DONE &&
        !checker_resolve_binding_span(state, bind, span)) {
        bind->validated = VALIDATE_INVALID;
        return false;
    }

    if (DECL_IS_IMPORT(bind->decl)) {
        if (!bind->type || type_is_invalid(bind->type)) {
            bind->validated = VALIDATE_INVALID;
            return false;
        }

        ok = true;
        if (bind->orig_decl && bind->orig_decl->bind) {
            ok = checker_validate_binding_span(state, bind->orig_decl->bind,
                                               span);
        } else if (bind->orig_decl && DECL_IS_MODULE(bind->orig_decl)) {
            mod = DECL_AS_MODULE(bind->orig_decl);
            file = (mod->type && TYPE_IS_MODULE(mod->type))
                 ? mod->type->module.scope->file
                 : NULL;
            ok = file
               ? checker_validate_file(state, file)
               : checker_validate_decl(state, bind->orig_decl);
        }

        bind->validated = ok ? VALIDATE_DONE : VALIDATE_INVALID;
        return ok;
    }

    if (bind->validated == VALIDATE_PENDING) {
        if (DECL_IS_MODULE(bind->decl) || DECL_IS_PROC(bind->decl))
            return true;

        TYCHK_ERROR(state, *(span ? span : &bind->decl->span),
                    "Cyclic definition involving symbol '%pS'\n",
                    bind->sym);

        TYCHK_INFO(state, bind->decl->span,
                   "Symbol '%pS' was originally declared here\n",
                   bind->sym);

        bind->validated = VALIDATE_INVALID;
        return false;
    }

    saved = state->curr_scope;
    state->curr_scope = bind->scope;

    bind->validated = VALIDATE_PENDING;
    ok = checker_validate_decl(state, bind->decl);
    if (bind->validated == VALIDATE_INVALID)
        ok = false;
    bind->validated = ok ? VALIDATE_DONE : VALIDATE_INVALID;

    state->curr_scope = saved;
    return ok;
}

bool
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

    scope = mod->type->module.scope;
    saved = state->curr_scope;
    state->curr_scope = scope;

    for (bind = scope->head; bind != NULL; bind = bind->next) {
        if (bind->decl && DECL_IS_IMPORT(bind->decl))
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
    struct decl_module *mod;

    if (file->validated == VALIDATE_DONE ||
        file->validated == VALIDATE_PENDING)
        return true;

    if (file->validated == VALIDATE_INVALID)
        return false;

    file->validated = VALIDATE_PENDING;

    mod = DECL_AS_MODULE(file->decl);
    if (!mod->type || !TYPE_IS_MODULE(mod->type)) {
        TYCHK_ERROR(state, mod->decl.span,
                    "Module '%s' was not registered before validation\n",
                    file->abs_path);
        file->validated = VALIDATE_INVALID;
        return false;
    }

    if (!checker_validate_module(state, mod)) {
        file->validated = VALIDATE_INVALID;
        return false;
    }

    file->validated = VALIDATE_DONE;
    return true;
}

static bool
checker_resolve_file(struct checker *state, struct modfile *file)
{
    struct decl_module *mod;

    if (file->resolved)
        return true;

    file->resolved = true;

    mod = DECL_AS_MODULE(file->decl);
    if (!mod->type) {
        TYCHK_ERROR(state, mod->decl.span,
                     "Module '%s' was not registered before resolution\n",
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

    assert(state->locals_count == 0 && state->locals_base == 0);
    return ok;
}

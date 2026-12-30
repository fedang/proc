#include <stdlib.h>
#include <stdbool.h>
#include <string.h>

#include "type.h"
#include "scope.h"
#include "report.h"
#include "options.h"
#include "arena.h"

#define TYPE_MAKE(sym, _tag, ...) \
    static struct type type_ ## sym = { .tag = _tag, __VA_ARGS__ };

TYPE_MAKE(invalid, TYPE_INVALID)
TYPE_MAKE(any, TYPE_ANY, .traits = TRAIT_UNTYPED | TRAIT_TRIVIAL)
TYPE_MAKE(any_int, TYPE_ANY_INT, .traits = TRAIT_UNTYPED | TRAIT_TRIVIAL)
TYPE_MAKE(void, TYPE_VOID, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(never, TYPE_NEVER)
TYPE_MAKE(bool, TYPE_BOOL, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(expr, TYPE_EXPR, .traits = TRAIT_COMPTIME)
TYPE_MAKE(decl, TYPE_DECL, .traits = TRAIT_COMPTIME)
TYPE_MAKE(range, TYPE_RANGE, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(int, TYPE_INT, .bit_width = 0, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(i8, TYPE_INT, .bit_width = 8, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(i16, TYPE_INT, .bit_width = 16, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(i32, TYPE_INT, .bit_width = 32, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(i64, TYPE_INT, .bit_width = 64, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(uint, TYPE_UINT, .bit_width = 0, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(u8, TYPE_UINT, .bit_width = 8, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(u16, TYPE_UINT, .bit_width = 16, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(u32, TYPE_UINT, .bit_width = 32, .traits = TRAIT_TRIVIAL)
TYPE_MAKE(u64, TYPE_UINT, .bit_width = 64, .traits = TRAIT_TRIVIAL)

static struct type **type_table;
static size_t type_count;
static size_t type_size;

static void *
type_copy_array(const void *items, size_t count, size_t size)
{
    void *copy;

    if (count == 0)
        return NULL;

    copy = arena_alloc(&arena_type, count * size);
    memcpy(copy, items, count * size);
    return copy;
}

/*
 * FNV-1A hash algorithm
 */
static inline uint64_t
hash_mix(uint64_t hash, uint64_t val)
{
    hash ^= val;
    hash *= 1099511628211ULL;
    return hash;
}

static uint32_t
type_hash(const struct type *type)
{
    uint64_t hash = 14695981039346656037ULL;
    size_t i;

    hash = hash_mix(hash, (uint64_t)type->tag);
    hash = hash_mix(hash, (uintptr_t)type->attrs);

    /*
     * Nominal types are identified by their declaration or binding.
     * Their traits and layout are resolved lazily and may change in place
     */
    if (!type_is_nominal(type))
        hash = hash_mix(hash, (uint64_t)type->traits);

    switch (type->tag) {
        case TYPE_VOID:
        case TYPE_NEVER:
        case TYPE_BOOL:
        case TYPE_RANGE:
        case TYPE_EXPR:
        case TYPE_DECL:
            break;

        case TYPE_INT:
        case TYPE_UINT:
            hash = hash_mix(hash, (uint64_t)type->bit_width);
            break;

        case TYPE_PTR:
            hash = hash_mix(hash, (uintptr_t)type->pointer);
            break;

        case TYPE_ARRAY:
            hash = hash_mix(hash, (uintptr_t)type->array.item);
            hash = hash_mix(hash, (uint64_t)type->array.count);
            break;

        case TYPE_SLICE:
            hash = hash_mix(hash, (uintptr_t)type->slice.item);
            break;

        case TYPE_STRUCT:
            hash = hash_mix(hash, (uintptr_t)type->strukt.decl);
            if (!type->strukt.decl) {
                hash = hash_mix(hash, (uint64_t)type->strukt.fields_count);
                for (i = 0; i < type->strukt.fields_count; i++) {
                    hash = hash_mix(hash, (uintptr_t)type->strukt.fields[i].name);
                    hash = hash_mix(hash, (uintptr_t)type->strukt.fields[i].type);
                }
            }
            break;

        case TYPE_PROC:
            hash = hash_mix(hash, (uintptr_t)type->proc.out);
            hash = hash_mix(hash, (uint64_t)type->proc.args_count);
            for (i = 0; i < type->proc.args_count; i++)
                hash = hash_mix(hash, (uintptr_t)type->proc.args[i]);
            break;

        case TYPE_OPAQUE:
            hash = hash_mix(hash, (uintptr_t)type->opaque.bind);
            break;

        case TYPE_SIG:
            hash = hash_mix(hash, (uintptr_t)type->sig.scope);
            break;

        default:
            break;
    }

    return (uint32_t)(hash ^ (hash >> 32));
}

static bool
type_equal(const struct type *t1, const struct type *t2)
{
    size_t i;

    if (t1->tag != t2->tag || t1->attrs != t2->attrs)
        return false;

    if (!type_is_nominal(t1) && !type_is_nominal(t2) &&
        t1->traits != t2->traits) {
        return false;
    }

    switch (t1->tag) {
        case TYPE_VOID:
        case TYPE_NEVER:
        case TYPE_BOOL:
        case TYPE_RANGE:
        case TYPE_EXPR:
        case TYPE_DECL:
            return true;

        case TYPE_INT:
        case TYPE_UINT:
            return t1->bit_width == t2->bit_width;

        case TYPE_PTR:
            return t1->pointer == t2->pointer;

        case TYPE_ARRAY:
            return t1->array.item == t2->array.item
                && t1->array.count == t2->array.count;

        case TYPE_SLICE:
            return t1->slice.item == t2->slice.item;

        case TYPE_STRUCT:
            /*
             * Nominal structs are identified by their declaration
             */
            if (t1->strukt.decl != t2->strukt.decl)
                return false;

            if (t1->strukt.decl)
                return true;

            /*
             * Do a purely structural comparison of the anonymous ones
             */
            if (t1->strukt.fields_count != t2->strukt.fields_count)
                return false;

            for (i = 0; i < t1->strukt.fields_count; i++) {
                if (t1->strukt.fields[i].name != t2->strukt.fields[i].name
                    || t1->strukt.fields[i].type != t2->strukt.fields[i].type) {
                    return false;
                }
            }
            return true;

        case TYPE_PROC:
            if (t1->proc.out != t2->proc.out
                || t1->proc.args_count != t2->proc.args_count) {
                return false;
            }
            for (i = 0; i < t1->proc.args_count; i++) {
                if (t1->proc.args[i] != t2->proc.args[i])
                    return false;
            }
            return true;

        case TYPE_OPAQUE:
            /*
             * Opaque types are identified by their binding
             */
            return t1->opaque.bind == t2->opaque.bind;

        case TYPE_SIG:
            return t1->sig.scope == t2->sig.scope;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", t1->tag);
    }
}

static void
type_grow(size_t size)
{
    struct type **table;
    size_t i, idx;

    table = calloc(size, sizeof(struct type *));
    INVARIANT(table, "Failed to allocate type table");

    for (i = 0; i < type_size; i++) {
        if (!type_table[i])
            continue;

        idx = type_table[i]->hash & (size - 1);
        while (table[idx])
            idx = (idx + 1) & (size - 1);
        table[idx] = type_table[i];
    }

    free(type_table);
    type_table = table;
    type_size = size;
}

static struct type *
type_intern(const struct type *key)
{
    struct type *type;
    uint32_t hash;
    size_t idx;

    if (type_count * 2 >= type_size)
        type_grow(type_size * 2);

    hash = type_hash(key);

    /*
     * Open-addressing hashtable loop
     */
    idx = hash & (type_size - 1);
    while (type_table[idx]) {
        type = type_table[idx];
        if (type->hash == hash && type_equal(type, key))
            return type;
        idx = (idx + 1) & (type_size - 1);
    }

    type = arena_alloc(&arena_type, sizeof(struct type));
    *type = *key;
    type->hash = hash;

    if (TYPE_IS_PROC(type)) {
        type->proc.args = type_copy_array(key->proc.args,
                                          type->proc.args_count,
                                          sizeof(struct type *));
    } else if (TYPE_IS_STRUCT(type) && !type->strukt.decl) {
        type->strukt.fields = type_copy_array(type->strukt.fields,
                                              type->strukt.fields_count,
                                              sizeof(struct struct_field));
    }

    type_table[idx] = type;
    type_count++;
    return type;
}

struct type *
type_get_invalid(void)
{
    return &type_invalid;
}

struct type *
type_get_any(void)
{
    return &type_any;
}

struct type *
type_get_any_int(void)
{
    return &type_any_int;
}

struct type *
type_get_bool(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_BOOL,
        .attrs = attrs,
        .traits = TRAIT_TRIVIAL
    };

    return attrs
        ? type_intern(&key)
        : &type_bool;
}

struct type *
type_get_expr(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_EXPR,
        .traits = TRAIT_COMPTIME,
        .attrs = attrs
    };

    return attrs
        ? type_intern(&key)
        : &type_expr;
}

struct type *
type_get_decl(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_DECL,
        .traits = TRAIT_COMPTIME,
        .attrs = attrs
    };

    return attrs
        ? type_intern(&key)
        : &type_decl;
}

struct type *
type_get_void(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_VOID,
        .attrs = attrs,
        .traits = TRAIT_TRIVIAL
    };

    return attrs
        ? type_intern(&key)
        : &type_void;
}

struct type *
type_get_range(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_RANGE,
        .attrs = attrs,
        .traits = TRAIT_TRIVIAL
    };

    return attrs
        ? type_intern(&key)
        : &type_range;
}

struct type *
type_get_never(struct attr_list *attrs)
{
    struct type key = {
        .tag = TYPE_NEVER,
        .attrs = attrs
    };

    return attrs
        ? type_intern(&key)
        : &type_never;
}

struct type *
type_get_int(struct attr_list *attrs, size_t bit_width)
{
    struct type key = {
        .tag = TYPE_INT,
        .attrs = attrs,
        .bit_width = bit_width,
        .traits = TRAIT_TRIVIAL,
    };

    if (!attrs) {
        switch (bit_width) {
            case 0:
                return &type_int;
            case 8:
                return &type_i8;
            case 16:
                return &type_i16;
            case 32:
                return &type_i32;
            case 64:
                return &type_i64;
            default:
                break;
        }
    }

    return type_intern(&key);
}

struct type *
type_get_uint(struct attr_list *attrs, size_t bit_width)
{
    struct type key = {
        .tag = TYPE_UINT,
        .attrs = attrs,
        .bit_width = bit_width,
        .traits = TRAIT_TRIVIAL,
    };

    if (!attrs) {
        switch (bit_width) {
            case 0:
                return &type_uint;
            case 8:
                return &type_u8;
            case 16:
                return &type_u16;
            case 32:
                return &type_u32;
            case 64:
                return &type_u64;
            default:
                break;
        }
    }

    return type_intern(&key);
}

static int
type_traits_merge(struct type *child, int traits, int propagate, int clear)
{
    int child_mask = child ? child->traits : 0;
    traits |= child_mask & propagate;
    traits &= child_mask | ~clear;
    return traits;
}

struct type *
type_get_ptr(struct attr_list *attrs, struct type *pointer)
{
    struct type key = {
        .tag = TYPE_PTR,
        .attrs = attrs,
        .traits = type_traits_merge(pointer, TRAIT_TRIVIAL,
                                    TRAIT_COMPTIME | TRAIT_UNTYPED, 0),
        .pointer = pointer,
    };

    return type_intern(&key);
}

struct type *
type_get_array(struct attr_list *attrs, struct type *item, size_t count)
{
    struct type key = {
        .tag = TYPE_ARRAY,
        .attrs = attrs,
        .traits = type_traits_merge(item, TRAIT_TRIVIAL,
                                    TRAIT_COMPTIME | TRAIT_UNTYPED,
                                    count == 0 ? 0 : TRAIT_TRIVIAL),
        .array = {
            .item = item,
            .count = count
        },
    };

    return type_intern(&key);
}

struct type *
type_get_slice(struct attr_list *attrs, struct type *item)
{
    struct type key = {
        .tag = TYPE_SLICE,
        .attrs = attrs,
        .traits = type_traits_merge(item, TRAIT_TRIVIAL,
                                    TRAIT_COMPTIME | TRAIT_UNTYPED, 0),
        .slice = {
            .item = item
        },
    };

    return type_intern(&key);
}

struct type *
type_get_struct(struct attr_list *attrs, struct decl *decl, struct symbol *name,
                struct struct_field *fields, size_t fields_count)
{
    struct type key;
    int traits, propagate;
    size_t i;

    traits = TRAIT_TRIVIAL;
    propagate = TRAIT_COMPTIME | (decl ? 0 : TRAIT_UNTYPED);
    for (i = 0; fields && i < fields_count; i++) {
        traits = type_traits_merge(fields[i].type, traits,
                                   propagate, TRAIT_TRIVIAL);
    }

    key = (struct type) {
        .tag = TYPE_STRUCT,
        .attrs = attrs,
        .traits = traits,
        .strukt = {
            .decl = DECL_AS_STRUCT(decl),
            .name = name,
            .fields = fields,
            .fields_count = fields_count,
        },
    };

    INVARIANT(!decl || DECL_IS_STRUCT(decl));
    return type_intern(&key);
}

struct type *
type_get_proc(struct attr_list *attrs, struct type *out,
              struct type **args, size_t args_count)
{
    int traits = 0;
    struct type key;
    size_t i;

    traits = type_traits_merge(out, traits, TRAIT_COMPTIME, 0);
    for (i = 0; args && i < args_count; i++) {
        traits = type_traits_merge(args[i], traits, TRAIT_COMPTIME, 0);
    }

    key = (struct type) {
        .tag = TYPE_PROC,
        .attrs = attrs,
        .traits = traits,
        .proc = {
            .out = out,
            .args = args,
            .args_count = args_count,
        },
    };

    return type_intern(&key);
}

struct type *
type_get_opaque(struct attr_list *attrs, struct binding *bind)
{
    struct type key = {
        .tag = TYPE_OPAQUE,
        .attrs = attrs,
        .opaque = {
            .bind = bind,
        },
    };

    INVARIANT(bind, "Opaque type is missing its binding");
    return type_intern(&key);
}

struct type *
type_get_sig(struct attr_list *attrs, struct scope *scope)
{
    struct type key = {
        .tag = TYPE_SIG,
        .attrs = attrs,
        .sig = {
            .scope = scope
        },
    };

    INVARIANT(scope && (!scope->decl || DECL_IS_SIG(scope->decl) ||
              DECL_IS_MODULE(scope->decl)),
              "Signature scope has an unexpected declaration");
    return type_intern(&key);
}

void
type_refresh_traits(struct type *type)
{
    int traits;
    size_t i;

    INVARIANT(type_is_nominal(type),
              "Cannot refresh traits of a non-nominal type");

    if (!TYPE_IS_STRUCT(type))
        return;

    traits = TRAIT_TRIVIAL;
    for (i = 0; type->strukt.fields && i < type->strukt.fields_count; i++) {
        traits = type_traits_merge(type->strukt.fields[i].type, traits,
                                   TRAIT_COMPTIME, TRAIT_TRIVIAL);
    }
    type->traits = traits;
}

size_t
type_ptr_size(void)
{
    INVARIANT(opts.target, "No target configured");
    return opts.target->word_size;
}

size_t
type_int_size(void)
{
    INVARIANT(opts.target, "No target configured");
    return opts.target->word_size;
}

static bool
type_struct_layout(const struct type *type, size_t index, size_t *out)
{
    size_t i, offset, align, pad, fsize;

    INVARIANT(TYPE_IS_STRUCT(type));
    INVARIANT(index <= type->strukt.fields_count,
              "Struct field index is out of bounds");

    for (i = 0, offset = 0; i < type->strukt.fields_count; i++) {
        align = type_alignof(type->strukt.fields[i].type);
        pad = (align - (offset % align)) % align;
        if (pad > (size_t)INT64_MAX - offset)
            return false;

        offset += pad;
        if (i == index)
            goto done;

        if (!type_try_sizeof(type->strukt.fields[i].type, &fsize))
            return false;

        if (fsize > (size_t)INT64_MAX - offset)
            return false;

        offset += fsize;
    }

    align = type_alignof(type);
    pad = (align - (offset % align)) % align;
    if (pad > (size_t)INT64_MAX - offset)
        return false;

    offset += pad;

done:
    if (out) {
        *out = offset;
    }
    return true;
}

bool
type_try_sizeof(const struct type *type, size_t *out)
{
    size_t size, align;

    switch (type->tag) {
        case TYPE_INVALID:
            /* fall through */

        case TYPE_VOID:
        case TYPE_NEVER:
        case TYPE_EXPR:
        case TYPE_DECL:
            size = 0;
            break;

        case TYPE_BOOL:
            size = 1;
            break;

        case TYPE_INT:
        case TYPE_UINT:
            size = type_bit_width(type) / 8;
            break;

        case TYPE_PTR:
            size = type_ptr_size();
            break;

        case TYPE_ARRAY:
            if (!type_try_sizeof(type->array.item, &size))
                return false;

            if (type->array.count > 0 &&
                size > (size_t)INT64_MAX / type->array.count)
                return false;

            size *= type->array.count;
            break;

        case TYPE_SLICE:
            align = type_int_size();
            size = ROUND_UP(type_ptr_size(), align) + type_int_size();
            break;

        case TYPE_RANGE:
            size = 2 * type_int_size();
            break;

        case TYPE_STRUCT:
            return type_struct_layout(type, type->strukt.fields_count, out);

        case TYPE_OPAQUE:
            if (!type_is_comptime(type))
                return false;
            size = 0;
            break;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }

    if (out)
        *out = size;
    return true;
}

size_t
type_sizeof(const struct type *type)
{
    size_t size;
    bool ok;

    ok = type_try_sizeof(type, &size);
    INVARIANT(ok, "Type size calculation overflowed");
    return size;
}

size_t
type_alignof(const struct type *type)
{
    size_t i, align, max;

    switch (type->tag) {
        case TYPE_INVALID:
            /* fall through */

        case TYPE_VOID:
        case TYPE_NEVER:
        case TYPE_BOOL:
        case TYPE_EXPR:
        case TYPE_DECL:
        case TYPE_OPAQUE:
            return 1;

        case TYPE_INT:
        case TYPE_UINT:
            align = type_bit_width(type) / 8;
            if (opts.target && opts.target->max_int_align > 0 &&
                align > opts.target->max_int_align) {
                align = opts.target->max_int_align;
            }
            return align;

        case TYPE_PTR:
            return type_ptr_size();

        case TYPE_SLICE:
            return type_ptr_size() > type_int_size()
                ? type_ptr_size()
                : type_int_size();

        case TYPE_RANGE:
            return type_int_size();

        case TYPE_ARRAY:
            return type_alignof(type->array.item);

        case TYPE_STRUCT:
            for (i = 0, max = 1; i < type->strukt.fields_count; i++) {
                align = type_alignof(type->strukt.fields[i].type);
                if (align > max)
                    max = align;
            }
            return max;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }
}

size_t
type_offsetof(const struct type *type, unsigned index)
{
    size_t offset;
    bool ok;

    switch (type->tag) {
        case TYPE_SLICE:
            INVARIANT(index < 2, "Slice or range index is out of bounds");
            return index == 0
                 ? 0
                 : ROUND_UP(type_ptr_size(), type_int_size());

        case TYPE_RANGE:
            INVARIANT(index < 2, "Slice or range index is out of bounds");
            return index == 0
                 ? 0
                 : type_int_size();

        case TYPE_STRUCT:
            INVARIANT(index < type->strukt.fields_count,
                      "Struct field index is out of bounds");
            ok = type_struct_layout(type, index, &offset);
            INVARIANT(ok, "Type offset calculation overflowed");
            return offset;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }
}

bool
type_field_lookup(const struct type *type, struct symbol *name,
                  struct type **out_type, unsigned *out_index)
{
    struct type *field_type;
    unsigned index;
    size_t i;

    switch (type->tag) {
        case TYPE_SLICE:
            if (name == symbol_ptr) {
                field_type = type_get_ptr(NULL, type->slice.item);
                index = 0;
            } else if (name == symbol_len) {
                field_type = type_get_int(NULL, 0);
                index = 1;
            } else {
                return false;
            }
            break;

        case TYPE_RANGE:
            if (name == symbol_start) {
                field_type = type_get_int(NULL, 0);
                index = 0;
            } else if (name == symbol_end) {
                field_type = type_get_int(NULL, 0);
                index = 1;
            } else {
                return false;
            }
            break;

        case TYPE_STRUCT:
            for (i = 0; i < type->strukt.fields_count; i++) {
                if (type->strukt.fields[i].name == name) {
                    field_type = type->strukt.fields[i].type;
                    index = type->strukt.fields[i].index;
                    goto found;
                }
            }
            return false;

        default:
            return false;
    }

found:
    if (out_type)
        *out_type = field_type;
    if (out_index)
        *out_index = index;
    return true;
}

static void
scope_format_path(FILE *out, const struct scope *scope)
{
    if (!scope || !scope->parent || !scope->name)
        return;

    if (scope->parent->parent) {
        scope_format_path(out, scope->parent);
        fprintf(out, "%.*s.", (int)scope->name->len, scope->name->str);
    }
}

static void
type_format_named(FILE *out, struct decl *decl, struct symbol *name)
{
    if (decl && decl->bind && decl->bind->scope) {
        scope_format_path(out, decl->bind->scope);
    }
    fprintf(out, "%.*s", (int)name->len, name->str);
}

void
type_format(FILE *out, const struct type *type)
{
    size_t i;

    INVARIANT(type, "Expected a valid type");
    switch (type->tag) {
        case TYPE_INVALID:
            fprintf(out, "<invalid>");
            break;

        case TYPE_BOOL:
            fprintf(out, "bool");
            break;

        case TYPE_EXPR:
            fprintf(out, "expr");
            break;

        case TYPE_DECL:
            fprintf(out, "decl");
            break;

        case TYPE_VOID:
            fprintf(out, "void");
            break;

        case TYPE_NEVER:
            fprintf(out, "never");
            break;

        case TYPE_INT:
            if (type->bit_width)
                fprintf(out, "i%zu", type->bit_width);
            else
                fprintf(out, "int");
            break;

        case TYPE_UINT:
            if (type->bit_width)
                fprintf(out, "u%zu", type->bit_width);
            else
                fprintf(out, "uint");
            break;

        case TYPE_ANY:
            fprintf(out, "<any>");
            break;

        case TYPE_ANY_INT:
            fprintf(out, "<integer>");
            break;

        case TYPE_PTR:
            fprintf(out, "*");
            type_format(out, type->pointer);
            break;

        case TYPE_ARRAY:
            fprintf(out, "[");
            type_format(out, type->array.item);
            fprintf(out, ", %zu]", type->array.count);
            break;

        case TYPE_SLICE:
            fprintf(out, "[");
            type_format(out, type->slice.item);
            fprintf(out, "]");
            break;

        case TYPE_RANGE:
            fprintf(out, "range");
            break;

        case TYPE_OPAQUE:
            if (type->opaque.bind->scope) {
                scope_format_path(out, type->opaque.bind->scope);
            }
            fprintf(out, "%.*s", (int)type->opaque.bind->sym->len,
                    type->opaque.bind->sym->str);
            break;

        case TYPE_STRUCT:
            if (type->strukt.name) {
                type_format_named(out, &type->strukt.decl->decl, type->strukt.name);
            } else {
                fprintf(out, "struct { ");
                for (i = 0; i < type->strukt.fields_count; i++) {
                    if (i > 0)
                        fprintf(out, "; ");

                    fprintf(out, "%.*s: ", (int)type->strukt.fields[i].name->len,
                                           type->strukt.fields[i].name->str);
                    type_format(out, type->strukt.fields[i].type);
                }
                fprintf(out, " }");
            }
            break;

        case TYPE_PROC:
            fprintf(out, "proc(");
            for (i = 0; i < type->proc.args_count; i++) {
                if (i > 0)
                    fprintf(out, ", ");
                type_format(out, type->proc.args[i]);
            }
            fprintf(out, ") -> ");
            type_format(out, type->proc.out);
            break;

        case TYPE_SIG:
            fprintf(out, "<signature>");
            break;

        default:
            IMPOSSIBLE("Unexpected type tag: %d", type->tag);
    }
}

bool
type_is_inhabited(const struct type *type)
{
    size_t i;

    switch (type->tag) {
        case TYPE_NEVER:
            return false;

        case TYPE_ARRAY:
            return type->array.count == 0
                || type_is_inhabited(type->array.item);

        case TYPE_STRUCT:
            for (i = 0; i < type->strukt.fields_count; i++) {
                if (!type_is_inhabited(type->strukt.fields[i].type))
                    return false;
            }
            return true;

        default:
            return true;
    }
}

void
type_push_builtin(struct scope *scope)
{
    struct binding *bind;

#define PUSH(name, init) \
    do { \
        bind = scope_push(scope, symbol_make(#name), \
                          kind_get_type(), NULL, 0); \
        bind->type = (init); \
    } while (false)

    PUSH(i8, type_get_int(NULL, 8));
    PUSH(i16, type_get_int(NULL, 16));
    PUSH(i32, type_get_int(NULL, 32));
    PUSH(i64, type_get_int(NULL, 64));
    PUSH(int, type_get_int(NULL, 0));
    PUSH(u8, type_get_uint(NULL, 8));
    PUSH(u16, type_get_uint(NULL, 16));
    PUSH(u32, type_get_uint(NULL, 32));
    PUSH(u64, type_get_uint(NULL, 64));
    PUSH(uint, type_get_uint(NULL, 0));
    PUSH(bool, type_get_bool(NULL));
    PUSH(expr, type_get_expr(NULL));
    PUSH(decl, type_get_decl(NULL));
    PUSH(void, type_get_void(NULL));
    PUSH(range, type_get_range(NULL));
    PUSH(never, type_get_never(NULL));

#undef PUSH
}

void
type_init(void)
{
    /*
     * Allocate a sensible size for the type table
     */
    type_grow(8192);
}

#ifndef _TYPE_H
#define _TYPE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>

#include "report.h"

#define TYPE_IS_T(x, t)    (((const struct type *)(x))->tag == (t))
#define TYPE_IS_INVALID(x) TYPE_IS_T(x, TYPE_INVALID)
#define TYPE_IS_BOOL(x)    TYPE_IS_T(x, TYPE_BOOL)
#define TYPE_IS_VOID(x)    TYPE_IS_T(x, TYPE_VOID)
#define TYPE_IS_NEVER(x)   TYPE_IS_T(x, TYPE_NEVER)
#define TYPE_IS_RANGE(x)   TYPE_IS_T(x, TYPE_RANGE)
#define TYPE_IS_INT(x)     TYPE_IS_T(x, TYPE_INT)
#define TYPE_IS_UINT(x)    TYPE_IS_T(x, TYPE_UINT)
#define TYPE_IS_ANY(x)     TYPE_IS_T(x, TYPE_ANY)
#define TYPE_IS_ANY_INT(x) TYPE_IS_T(x, TYPE_ANY_INT)
#define TYPE_IS_PTR(x)     TYPE_IS_T(x, TYPE_PTR)
#define TYPE_IS_ARRAY(x)   TYPE_IS_T(x, TYPE_ARRAY)
#define TYPE_IS_SLICE(x)   TYPE_IS_T(x, TYPE_SLICE)
#define TYPE_IS_STRUCT(x)  TYPE_IS_T(x, TYPE_STRUCT)
#define TYPE_IS_PROC(x)    TYPE_IS_T(x, TYPE_PROC)
#define TYPE_IS_OPAQUE(x)  TYPE_IS_T(x, TYPE_OPAQUE)
#define TYPE_IS_SIG(x)     TYPE_IS_T(x, TYPE_SIG)
#define TYPE_IS_EXPR(x)    TYPE_IS_T(x, TYPE_EXPR)
#define TYPE_IS_DECL(x)    TYPE_IS_T(x, TYPE_DECL)

#define TRAIT_COMPTIME (1 << 0)
#define TRAIT_UNTYPED  (1 << 1)
#define TRAIT_TRIVIAL  (1 << 2)

enum type_tag {
    TYPE_INVALID,
    TYPE_BOOL,
    TYPE_VOID,
    TYPE_RANGE,
    TYPE_NEVER,
    TYPE_INT,
    TYPE_UINT,
    TYPE_ANY,
    TYPE_ANY_INT,
    TYPE_PTR,
    TYPE_ARRAY,
    TYPE_SLICE,
    TYPE_STRUCT,
    TYPE_PROC,
    TYPE_OPAQUE,
    TYPE_SIG,
    TYPE_EXPR,
    TYPE_DECL,
};

struct struct_field {
    struct symbol *name;
    struct expr *name_expr;
    struct expr *type_expr;
    struct type *type;
    unsigned index;
};

struct expr;

struct scope;

struct binding;

struct attr_list;

struct decl;

struct type {
    struct attr_list *attrs;
    enum type_tag tag;
    int traits;
    uint32_t hash;
    union {
        size_t bit_width;
        struct type *pointer;
        struct {
            struct type *item;
            size_t count;
        } array;
        struct {
            struct type *item;
        } slice;
        struct {
            struct decl_struct *decl;
            struct symbol *name;
            struct struct_field *fields;
            size_t fields_count;
        } strukt;
        struct {
            struct type *out;
            struct type **args;
            size_t args_count;
        } proc;
        struct {
            struct binding *bind;
        } opaque;
        struct {
            struct scope *scope;
        } sig;
    };
};

size_t type_ptr_size(void);

size_t type_int_size(void);

static inline size_t
type_ptr_bits(void)
{
    return type_ptr_size() * 8;
}

static inline size_t
type_int_bits(void)
{
    return type_int_size() * 8;
}

bool type_try_sizeof(const struct type *type, size_t *out);

size_t type_sizeof(const struct type *type);

size_t type_alignof(const struct type *type);

size_t type_offsetof(const struct type *type, unsigned index);

bool type_field_lookup(const struct type *type, struct symbol *name,
                       struct type **out_type, unsigned *out_index);


bool type_is_inhabited(const struct type *type);

static inline bool
type_is_invalid(const struct type *type)
{
    return TYPE_IS_INVALID(type);
}

static inline bool
type_is_comptime(const struct type *type)
{
    INVARIANT(type);
    return (type->traits & TRAIT_COMPTIME) != 0;
}

static inline bool
type_is_untyped(const struct type *type)
{
    INVARIANT(type);
    return (type->traits & TRAIT_UNTYPED) != 0;
}

static inline bool
type_is_trivial(const struct type *type)
{
    INVARIANT(type);
    return (type->traits & TRAIT_TRIVIAL) != 0;
}

static inline bool
type_is_nominal(const struct type *type)
{
    return TYPE_IS_OPAQUE(type) ||
           (TYPE_IS_STRUCT(type) && type->strukt.decl != NULL);
}

static inline bool
type_is_integer(const struct type *type)
{
    return TYPE_IS_INT(type)
        || TYPE_IS_UINT(type)
        || TYPE_IS_ANY_INT(type);
}

static inline bool
type_is_scalar(const struct type *type)
{
    return type_is_integer(type)
        || TYPE_IS_PTR(type)
        || TYPE_IS_BOOL(type);
}

static inline bool
type_is_ordered(const struct type *type)
{
    return type_is_integer(type)
        || TYPE_IS_PTR(type);
}

static inline bool
type_is_sized(const struct type *type)
{
    return !type_is_invalid(type)
        && !type_is_untyped(type)
        && !TYPE_IS_PROC(type)
        && (!TYPE_IS_OPAQUE(type) || type_is_comptime(type))
        && !TYPE_IS_SIG(type);
}

static inline bool
type_is_zst(const struct type *type)
{
    return type_is_sized(type)
        && type_sizeof(type) == 0;
}

static inline size_t
type_bit_width(const struct type *type)
{
    if (TYPE_IS_BOOL(type))
        return 1;
    if (TYPE_IS_PTR(type))
        return type_ptr_size() * 8;

    INVARIANT(type_is_integer(type));
    INVARIANT(type_is_sized(type));

    return type->bit_width
         ? type->bit_width
         : type_int_size() * 8;
}

static inline bool
type_same(const struct type *t1, const struct type *t2)
{
    /*
     * Types are interned!
     */
    return t1 == t2;
}

struct type *type_get_invalid(void);

struct type *type_get_any(void);

struct type *type_get_any_int(void);

struct type *type_get_bool(struct attr_list *attrs);

struct type *type_get_expr(struct attr_list *attrs);

struct type *type_get_decl(struct attr_list *attrs);

struct type *type_get_void(struct attr_list *attrs);

struct type *type_get_range(struct attr_list *attrs);

struct type *type_get_never(struct attr_list *attrs);

struct type *type_get_int(struct attr_list *attrs, size_t bit_width);

struct type *type_get_uint(struct attr_list *attrs, size_t bit_width);

struct type *type_get_ptr(struct attr_list *attrs, struct type *pointer);

struct type *type_get_array(struct attr_list *attrs, struct type *item, size_t count);

struct type *type_get_slice(struct attr_list *attrs, struct type *item);

struct type *type_get_struct(struct attr_list *attrs, struct decl *decl,
                             struct symbol *name, struct struct_field *fields,
                             size_t fields_count);

struct type *type_get_proc(struct attr_list *attrs, struct type *out,
                           struct type **args, size_t args_count);

struct type *type_get_opaque(struct attr_list *attrs, struct binding *bind);

struct type *type_get_sig(struct attr_list *attrs, struct scope *scope);

void type_refresh_traits(struct type *type);

void type_format(FILE *out, const struct type *type);

void type_push_builtin(struct scope *scope);

void type_init(void);

#endif

#ifndef _TYPE_H
#define _TYPE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>

#define TYPE_IS_T(x, t)    (((const struct type *)(x))->tag == (t))
#define TYPE_IS_INVALID(x) TYPE_IS_T(x, TYPE_INVALID)
#define TYPE_IS_RAW(x)     TYPE_IS_T(x, TYPE_RAW)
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
#define TYPE_IS_MODULE(x)  TYPE_IS_T(x, TYPE_MODULE)
#define TYPE_IS_SIG(x)     TYPE_IS_T(x, TYPE_SIG)

#define TYPE_QUAL_NONE     0U
#define TYPE_QUAL_CONST    (1U << 0)
#define TYPE_QUAL_VOLATILE (1U << 1)

#define TYPE_LIST(X) \
    /* Primitives */ \
    X(i8, type_get_int(NULL, 8)) \
    X(i16, type_get_int(NULL, 16)) \
    X(i32, type_get_int(NULL, 32)) \
    X(i64, type_get_int(NULL, 64)) \
    X(int, type_get_int(NULL, 0)) \
    X(u8, type_get_uint(NULL, 8)) \
    X(u16, type_get_uint(NULL, 16)) \
    X(u32, type_get_uint(NULL, 32)) \
    X(u64, type_get_uint(NULL, 64)) \
    X(uint, type_get_uint(NULL, 0)) \
    X(bool, type_get_bool(NULL)) \
    X(void, type_get_void(NULL)) \
    X(range, type_get_range(NULL)) \
    X(never, type_get_never(NULL)) \
    /* End */

enum type_tag {
    TYPE_INVALID,
    TYPE_RAW,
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
    TYPE_MODULE,
    TYPE_SIG,
};

struct struct_field {
    struct symbol *name;
    struct type *type;
    unsigned index;
};

struct scope;

struct binding;

struct decl;

struct type {
    struct attr *attr;
    enum type_tag tag;
    unsigned quals;
    uint32_t hash;
    union {
        struct expr *raw;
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
            bool packed;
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
        } module;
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

bool type_is_comptime(const struct type *type);

bool type_is_untyped(const struct type *type);

bool type_is_inhabited(const struct type *type);

static inline bool
type_is_invalid(const struct type *type)
{
    assert(!TYPE_IS_RAW(type));
    return TYPE_IS_INVALID(type);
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
        && !TYPE_IS_OPAQUE(type)
        && !TYPE_IS_MODULE(type)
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

    assert(type_is_integer(type) && "integer/scalar only");
    assert(type_is_sized(type) && "no unsized");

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

struct type *type_make_raw(struct expr *raw);

struct type *type_get_invalid(void);

struct type *type_get_any(void);

struct type *type_get_any_int(void);

struct type *type_get_bool(struct attr *attr);

struct type *type_get_void(struct attr *attr);

struct type *type_get_range(struct attr *attr);

struct type *type_get_never(struct attr *attr);

struct type *type_get_int(struct attr *attr, size_t bit_width);

struct type *type_get_uint(struct attr *attr, size_t bit_width);

struct type *type_get_ptr(struct attr *attr, struct type *pointer);

struct type *type_get_ptr_qual(struct attr *attr, unsigned quals,
                               struct type *pointer);

struct type *type_get_array(struct attr *attr, struct type *item, size_t count);

struct type *type_get_slice(struct attr *attr, struct type *item);

struct type *type_get_slice_qual(struct attr *attr, unsigned quals,
                                 struct type *item);

struct type *type_get_struct(struct attr *attr, struct decl *decl,
                             struct symbol *name, struct struct_field *fields,
                             size_t fields_count, bool packed);

struct type *type_get_proc(struct attr *attr, struct type *out,
                           struct type **args, size_t args_count);

struct type *type_get_opaque(struct attr *attr, struct binding *bind);

struct type *type_get_module(struct attr *attr, struct scope *scope);

struct type *type_get_sig(struct attr *attr, struct scope *scope);

void type_format(FILE *out, const struct type *type);

void type_init(void);

#endif

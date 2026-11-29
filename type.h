#ifndef _TYPE_H
#define _TYPE_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdbool.h>
#include <assert.h>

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
    /* End */

enum type_tag {
    TYPE_INVALID,
    TYPE_RAW,
    TYPE_BOOL,
    TYPE_VOID,
    TYPE_RANGE,
    TYPE_INT,
    TYPE_UINT,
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

size_t type_sizeof(const struct type *type);

size_t type_alignof(const struct type *type);

static inline bool
type_is_invalid(const struct type *type)
{
    assert(type->tag != TYPE_RAW);
    return type->tag == TYPE_INVALID;
}

static inline bool
type_is_integer(const struct type *type)
{
    return type->tag == TYPE_INT
        || type->tag == TYPE_UINT
        || type->tag == TYPE_ANY_INT;
}

static inline bool
type_is_scalar(const struct type *type)
{
    return type_is_integer(type)
        || type->tag == TYPE_PTR
        || type->tag == TYPE_BOOL;
}

static inline bool
type_is_ordered(const struct type *type)
{
    return type_is_integer(type)
        || type->tag == TYPE_PTR;
}

static inline bool
type_is_sized(const struct type *type)
{
    return !type_is_invalid(type)
        && type->tag != TYPE_PROC
        && type->tag != TYPE_OPAQUE
        && type->tag != TYPE_MODULE
        && type->tag != TYPE_SIG
        && type->tag != TYPE_ANY_INT;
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
    if (type->tag == TYPE_BOOL)
        return 1;
    if (type->tag == TYPE_PTR)
        return type_ptr_size() * 8;

    assert(type_is_integer(type) && "integer/scalar only");
    assert(type_is_sized(type) && "no unsized");

    return type->bit_width
         ? type->bit_width
         : type_int_size() * 8;
}

struct type *type_make_raw(struct expr *raw);

struct type *type_get_invalid(void);

struct type *type_get_any_int(void);

struct type *type_get_bool(struct attr *attr);

struct type *type_get_void(struct attr *attr);

struct type *type_get_range(struct attr *attr);

struct type *type_get_int(struct attr *attr, size_t bit_width);

struct type *type_get_uint(struct attr *attr, size_t bit_width);

struct type *type_get_ptr(struct attr *attr, struct type *pointer);

struct type *type_get_array(struct attr *attr, struct type *item, size_t count);

struct type *type_get_slice(struct attr *attr, struct type *item);

struct type *type_get_struct(struct attr *attr, struct decl *decl,
                             struct symbol *name, struct struct_field *fields,
                             size_t fields_count);

struct type *type_get_proc(struct attr *attr, struct type *out,
                           struct type **args, size_t args_count);

struct type *type_get_opaque(struct attr *attr, struct binding *bind);

struct type *type_get_module(struct attr *attr, struct scope *scope);

struct type *type_get_sig(struct attr *attr, struct scope *scope);

void type_format(FILE *out, const struct type *type);

void type_init(void);

#endif

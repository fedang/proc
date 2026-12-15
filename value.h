#ifndef _VALUE_H
#define _VALUE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

struct type;
struct eval_cell;
struct value_aggregate;

#define VALUE_IS_T(x, t)        ((x).tag == (t))
#define VALUE_IS_INVALID(x)     VALUE_IS_T(x, VALUE_INVALID)
#define VALUE_IS_INTEGER(x)     VALUE_IS_T(x, VALUE_INTEGER)
#define VALUE_IS_BOOL(x)        VALUE_IS_T(x, VALUE_BOOL)
#define VALUE_IS_VOID(x)        VALUE_IS_T(x, VALUE_VOID)
#define VALUE_IS_STRING(x)      VALUE_IS_T(x, VALUE_STRING)
#define VALUE_IS_AGGREGATE(x)   VALUE_IS_T(x, VALUE_AGGREGATE)
#define VALUE_IS_SLICE(x)       VALUE_IS_T(x, VALUE_SLICE)
#define VALUE_IS_PTR(x)         VALUE_IS_T(x, VALUE_PTR)

enum value_tag {
    VALUE_INVALID,
    VALUE_INTEGER,
    VALUE_BOOL,
    VALUE_VOID,
    VALUE_STRING,
    VALUE_AGGREGATE,
    VALUE_SLICE,
    VALUE_PTR,
};

struct value_integer {
    uint64_t magnitude;
    bool negative;
};

struct value_string {
    const char *data;
    size_t len;
};

struct value_aggregate {
    struct value *items;
    size_t count;
};

struct value_slice {
    struct eval_cell *cell;
    struct value_aggregate *backing;
    size_t offset;
    size_t len;
};

/*
 * Compile-time pointer to a live CTFE storage cell or sub-object slot.
 * Raw integer/null pointer constants (@null, @zero, @cast(*T, addr)) use
 * VALUE_INTEGER so runtime IR lowering handles them uniformly; VALUE_PTR is
 * reserved for pointers to arena-allocated CTFE cells (&local, &s.field,
 * &arr[i], slice.ptr, &comptime_var).
 */
struct value_ptr {
    struct eval_cell *cell;
    struct value *target;
    struct value_aggregate *parent_agg;
    size_t elem_index;
};

struct value {
    enum value_tag tag;
    union {
        struct value_integer integer;
        struct value_string string;
        struct value_aggregate agg;
        struct value_slice slice;
        struct value_ptr ptr;
    };
};

struct eval_cell {
    struct eval_cell *next_in_env;
    uint32_t id;
    bool alive;
    bool read_only;
    struct value slot;
};

static inline struct value
value_make_invalid(void)
{
    return (struct value) {
        .tag = VALUE_INVALID,
    };
}

static inline struct value
value_make_integer(uint64_t val, bool sign)
{
    return (struct value) {
        .tag = VALUE_INTEGER,
        .integer = {
            .magnitude = val,
            .negative = sign && val != 0,
        },
    };
}

static inline struct value
value_make_signed(uint64_t mag, bool neg)
{
    return value_make_integer(mag, neg);
}

static inline struct value
value_make_bool(bool val)
{
    return (struct value) {
        .tag = VALUE_BOOL,
        .integer = {
            .magnitude = val,
            .negative = false,
        },
    };
}

static inline struct value
value_make_void(void)
{
    return (struct value) {
        .tag = VALUE_VOID,
    };
}

static inline struct value
value_make_string(const char *data, size_t len)
{
    return (struct value) {
        .tag = VALUE_STRING,
        .string = {
            .data = data,
            .len = len
        },
    };
}

static inline bool
value_is_negative(struct value val)
{
    return val.integer.negative;
}

static inline bool
value_is_zero(struct value val)
{
    return val.integer.magnitude == 0;
}

static inline uint64_t
value_magnitude(struct value val)
{
    return val.integer.magnitude;
}

static inline uint64_t
value_to_u64(struct value val)
{
    return value_is_negative(val)
         ? (0ULL - value_magnitude(val))
         : value_magnitude(val);
}

static inline int64_t
value_to_i64(struct value val)
{
    uint64_t bits = value_to_u64(val);

    /*
     * Interpret the magnitude as a two's complement bit pattern directly
     */
    if (bits <= INT64_MAX)
        return (int64_t)bits;

    return -(int64_t)(~bits) - 1;
}

static inline struct value
value_from_u64(uint64_t val)
{
    return value_make_integer(val, false);
}

static inline struct value
value_from_i64(int64_t val)
{
    if (val < 0)
        return value_make_integer(0ULL - (uint64_t)val, true);

    return value_make_integer((uint64_t)val, false);
}

static inline struct value
value_negate(struct value val)
{
    return value_make_integer(value_magnitude(val),
                              !value_is_negative(val));
}

static inline struct value
value_make_slice(struct eval_cell *cell, struct value_aggregate *backing,
                 size_t offset, size_t len)
{
    return (struct value) {
        .tag = VALUE_SLICE,
        .slice = {
            .cell = cell,
            .backing = backing,
            .offset = offset,
            .len = len,
        },
    };
}

static inline struct value
value_make_ptr(struct value_ptr ptr)
{
    return (struct value) {
        .tag = VALUE_PTR,
        .ptr = ptr,
    };
}

struct value value_make_aggregate(size_t count, const struct value *items);

bool value_fits_type(struct value val, const struct type *type);

void value_format(FILE *out, const struct value *val);
bool value_equal(struct value v1, struct value v2);

#endif

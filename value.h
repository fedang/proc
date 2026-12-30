#ifndef _VALUE_H
#define _VALUE_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>

#include "cell.h"

struct type;

struct expr;

struct decl;

#define VALUE_IS_T(x, t)        ((x).tag == (t))
#define VALUE_IS_INVALID(x)     VALUE_IS_T(x, VALUE_INVALID)
#define VALUE_IS_INTEGER(x)     VALUE_IS_T(x, VALUE_INTEGER)
#define VALUE_IS_BOOL(x)        VALUE_IS_T(x, VALUE_BOOL)
#define VALUE_IS_VOID(x)        VALUE_IS_T(x, VALUE_VOID)
#define VALUE_IS_STRING(x)      VALUE_IS_T(x, VALUE_STRING)
#define VALUE_IS_AGGREGATE(x)   VALUE_IS_T(x, VALUE_AGGREGATE)
#define VALUE_IS_EXPR(x)        VALUE_IS_T(x, VALUE_EXPR)
#define VALUE_IS_DECL(x)        VALUE_IS_T(x, VALUE_DECL)

enum value_tag {
    VALUE_INVALID,
    VALUE_INTEGER,
    VALUE_BOOL,
    VALUE_VOID,
    VALUE_STRING,
    VALUE_AGGREGATE,
    VALUE_EXPR,
    VALUE_DECL,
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

struct value {
    enum value_tag tag;
    union {
        struct value_integer integer;
        struct value_string string;
        struct value_aggregate agg;
        struct expr *expr;
        struct decl *decl;
    };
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

static inline struct value
value_make_expr(struct expr *expr)
{
    return (struct value) {
        .tag = VALUE_EXPR,
        .expr = expr,
    };
}

static inline struct value
value_make_decl(struct decl *decl)
{
    return (struct value) {
        .tag = VALUE_DECL,
        .decl = decl,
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

struct value value_make_aggregate(size_t count, const struct value *items);

struct value value_zero(const struct type *type);

struct value value_clone(struct value val);

bool value_fits_type(struct value val, const struct type *type);

void value_format(FILE *out, const struct value *val);

#endif

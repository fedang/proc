#include <inttypes.h>
#include <string.h>

#include "arena.h"
#include "value.h"
#include "type.h"
#include "report.h"

struct value
value_make_aggregate(size_t count, const struct value *items)
{
    struct value *copy;

    copy = count ? arena_alloc_zero(&arena_blob, count * sizeof(*copy)) : NULL;
    if (copy && items)
        memcpy(copy, items, count * sizeof(*copy));

    return (struct value) {
        .tag = VALUE_AGGREGATE,
        .agg = {
            .items = copy,
            .count = count,
        },
    };
}

struct value
value_zero(const struct type *type)
{
    struct value out;
    unsigned index;
    size_t i;

    switch (type->tag) {
        case TYPE_BOOL:
            return value_make_bool(false);

        case TYPE_INT:
        case TYPE_UINT:
        case TYPE_PTR:
        case TYPE_ANY_INT:
            return value_from_u64(0);

        case TYPE_VOID:
        case TYPE_NEVER:
        case TYPE_EXPR:
        case TYPE_DECL:
        case TYPE_PROC:
        case TYPE_SIG:
        case TYPE_OPAQUE:
            return value_make_void();

        case TYPE_SLICE:
            return value_make_aggregate(0, NULL);

        case TYPE_RANGE:
            out = value_make_aggregate(2, NULL);
            out.agg.items[0] = value_from_u64(0);
            out.agg.items[1] = value_from_u64(0);
            return out;

        case TYPE_ARRAY:
            out = value_make_aggregate(type->array.count, NULL);
            for (i = 0; i < out.agg.count; i++) {
                out.agg.items[i] = value_zero(type->array.item);
            }
            return out;

        case TYPE_STRUCT:
            out = value_make_aggregate(type->strukt.fields_count, NULL);
            for (i = 0; i < type->strukt.fields_count; i++) {
                index = type->strukt.fields[i].index;
                INVARIANT(index < out.agg.count,
                          "Struct field index is out of bounds");
                out.agg.items[index] =
                    value_zero(type->strukt.fields[i].type);
            }
            return out;

        default:
            return (struct value) {
                .tag = VALUE_INVALID,
            };
    }
}

struct value
value_clone(struct value val)
{
    struct value out;
    size_t i;

    if (!VALUE_IS_AGGREGATE(val))
        return val;

    out = value_make_aggregate(val.agg.count, NULL);
    for (i = 0; i < val.agg.count; i++) {
        out.agg.items[i] = value_clone(val.agg.items[i]);
    }
    return out;
}

bool
value_fits_type(struct value val, const struct type *type)
{
    struct type *item_type;
    unsigned index;
    uint64_t max;
    size_t i, bits;

    switch (val.tag) {
        case VALUE_INTEGER:
            switch (type->tag) {
                case TYPE_INT:
                    bits = type_bit_width(type);
                    max = 1ULL << (bits - 1);
                    return value_is_negative(val)
                         ? value_magnitude(val) <= max
                         : value_magnitude(val) < max;

                case TYPE_UINT:
                    if (value_is_negative(val))
                        return false;

                    bits = type_bit_width(type);
                    return bits >= 64 || value_magnitude(val) < (1ULL << bits);

                case TYPE_ANY_INT:
                    return true;

                default:
                    return false;
            }

        case VALUE_BOOL:
            return TYPE_IS_BOOL(type);

        case VALUE_VOID:
            return TYPE_IS_VOID(type);

        case VALUE_AGGREGATE:
            if (TYPE_IS_STRUCT(type)) {
                if (val.agg.count != type->strukt.fields_count)
                    return false;
                for (i = 0; i < type->strukt.fields_count; i++) {
                    index = type->strukt.fields[i].index;
                    if (index >= val.agg.count ||
                        !value_fits_type(val.agg.items[index],
                                         type->strukt.fields[i].type)) {
                        return false;
                    }
                }
                return true;
            }

            if (TYPE_IS_SLICE(type)) {
                item_type = type->slice.item;
            } else if (TYPE_IS_ARRAY(type)) {
                item_type = type->array.item;
                if (val.agg.count != type->array.count)
                    return false;
            } else if (TYPE_IS_RANGE(type)) {
                item_type = type_get_int(NULL, 0);
                if (val.agg.count != 2)
                    return false;
            } else {
                // XXX
                return false;
            }

            for (i = 0; i < val.agg.count; i++) {
                if (!value_fits_type(val.agg.items[i], item_type))
                    return false;
            }
            return true;

        case VALUE_EXPR:
            return TYPE_IS_EXPR(type);

        case VALUE_DECL:
            return TYPE_IS_DECL(type);

        default:
            return false;
    }
}

void
value_format(FILE *out, const struct value *val)
{
    switch (val->tag) {
        case VALUE_INVALID:
            fprintf(out, "<invalid>");
            break;

        case VALUE_INTEGER:
            fprintf(out, "%s%" PRIu64,
                    value_is_negative(*val) ? "-" : "",
                    value_magnitude(*val));
            break;

        case VALUE_BOOL:
            fprintf(out, "%s", value_is_zero(*val) ? "false" : "true");
            break;

        case VALUE_VOID:
            fprintf(out, "<void>");
            break;

        case VALUE_STRING:
            fputc('"', out);
            fwrite(val->string.data, 1, val->string.len, out);
            fputc('"', out);
            break;

        case VALUE_EXPR:
            fprintf(out, "<expr>");
            break;

        case VALUE_DECL:
            fprintf(out, "<decl>");
            break;

        default:
            IMPOSSIBLE("Unexpected value tag: %d", val->tag);
    }
}

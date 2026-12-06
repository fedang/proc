#include <assert.h>
#include <inttypes.h>
#include <string.h>

#include "value.h"
#include "type.h"

bool
value_fits_type(struct value val, const struct type *type)
{
    uint64_t max;
    size_t bits;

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

        case VALUE_AGGREGATE:
            fprintf(out, "<aggregate[%zu]>", val->agg.count);
            break;

        default:
            assert(false);
    }
}

bool
value_equal(struct value v1, struct value v2)
{
    size_t i;

    if (v1.tag != v2.tag)
        return false;

    switch (v1.tag) {
        case VALUE_VOID:
            return true;

        case VALUE_INTEGER:
            return value_magnitude(v1) == value_magnitude(v2) &&
                   value_is_negative(v1) == value_is_negative(v2);

        case VALUE_BOOL:
            return value_is_zero(v1) == value_is_zero(v2);

        case VALUE_STRING:
            if (v1.string.len != v2.string.len)
                return false;
            return v1.string.len == 0 ||
                   !memcmp(v1.string.data, v2.string.data, v1.string.len);

        case VALUE_AGGREGATE:
            if (v1.agg.count != v2.agg.count)
                return false;
            for (i = 0; i < v1.agg.count; i++) {
                if (!value_equal(v1.agg.items[i], v2.agg.items[i]))
                    return false;
            }
            return true;

        default:
            return false;
    }
}

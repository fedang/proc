#include <inttypes.h>

#include "value.h"
#include "type.h"
#include "report.h"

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

        case VALUE_EXPR:
            return TYPE_IS_EXPR(type);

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

        default:
            IMPOSSIBLE("Unexpected value tag: %d", val->tag);
    }
}

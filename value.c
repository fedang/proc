#include "value.h"
#include "type.h"

bool
value_fits_type(struct value val, const struct type *type)
{
    int64_t i_max, i_min;
    uint64_t u_max;
    size_t bits;

    switch (val.tag) {
        case VALUE_INTEGER:
            switch (type->tag) {
                case TYPE_INT:
                    bits = type_bit_width(type);
                    if (bits >= 64)
                        return true;

                    i_max = (1LL << (bits - 1)) - 1;
                    i_min = -(1LL << (bits - 1));
                    return val.integer >= i_min && val.integer <= i_max;

                case TYPE_UINT:
                    bits = type_bit_width(type);
                    if (bits >= 64)
                        return val.integer >= 0;

                    u_max = (1ULL << bits) - 1;
                    return val.integer >= 0 && (uint64_t)val.integer <= u_max;

                case TYPE_ANY_INT:
                    return true;

                default:
                    return false;
            }

        case VALUE_BOOL:
            return type->tag == TYPE_BOOL;

        case VALUE_VOID:
            return type->tag == TYPE_VOID;

        default:
            return false;
    }
}

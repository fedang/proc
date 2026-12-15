#ifndef _CHECKER_H
#define _CHECKER_H

#include <stddef.h>

#include "type.h"
#include "decl.h"
#include "modcache.h"
#include "scope.h"
#include "eval.h"

enum builtin_attr {
    ATTR_CONST,
    ATTR_VOLATILE,
    ATTR_EXTERN,
    ATTR_EXPORT,
    ATTR_LINK_NAME,
    ATTR_SECTION,
    ATTR_ALIGN,
    ATTR_PACKED,
    ATTR_NOINLINE,
    ATTR_COMPTIME,
    ATTR_COUNT,
};

struct local_var {
    struct symbol *sym;
    struct type *type;
    struct value ctval;
    size_t slot;
    bool is_let;
};

// XXX: Mismatch between checker slot (size_t) and irgen
struct local_frame {
    struct type *ret_type;
    size_t loop_depth;
    size_t locals_base;
    size_t next_slot;
    bool in_comptime;
};

struct checker {
    struct modcache *cache;
    struct eval eval;
    struct scope *root_scope;
    struct binding *builtin_attrs[ATTR_COUNT];
    struct scope *curr_scope;
    bool in_comptime;
    bool in_call_callee;
    struct local_var *locals;
    size_t locals_count;
    size_t locals_size;
    struct type *ret_type;
    size_t loop_depth;
    size_t locals_base;
    size_t next_slot;
    struct binding **links;
    size_t links_count;
    size_t links_size;
};

void checker_init(struct checker *state, struct modcache *cache);

bool checker_validate_binding(struct checker *state, struct binding *bind);

bool checker_modcache(struct checker *state);

#endif

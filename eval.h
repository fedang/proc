#ifndef _EVAL_H
#define _EVAL_H

#include "value.h"
#include "cell.h"
#include "decl.h"
#include "source.h"

enum eval_status {
    EVAL_OK,
    EVAL_NOT_CONST,
    EVAL_EXHAUSTED,
    EVAL_RETURN,
    EVAL_YIELD,
    EVAL_BREAK,
    EVAL_CONTINUE,
    EVAL_ERROR,
};

struct environ {
    struct environ *parent;
    struct cell_ref *slots;
    size_t slots_size;
};

struct eval {
    struct cell_table cells;
    struct environ *env;
    struct value flow;
    unsigned fuel;
    unsigned depth;
    bool strict;
};

void eval_init(struct eval *state);

void eval_env_push(struct eval *state, struct environ *env);

void eval_env_pop(struct eval *state);

void eval_env_bind(struct eval *state, size_t slot, struct value value);

bool eval_env_lookup(struct eval *state, size_t slot, struct cell_ref *out);

enum eval_status eval_body(struct eval *state, struct expr *expr,
                           struct value *out, bool strict);

enum eval_status eval_value(struct eval *state, struct expr *expr,
                            struct value *out, bool strict);

enum eval_status eval_cache_value(struct eval *state, struct expr *expr,
                                  bool strict);

#endif

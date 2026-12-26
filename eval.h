#ifndef _EVAL_H
#define _EVAL_H

#include "value.h"
#include "decl.h"
#include "source.h"

enum eval_status {
    EVAL_OK,
    EVAL_NOT_CONST,
    EVAL_EXHAUSTED,
    EVAL_RETURN,
    EVAL_BREAK,
    EVAL_CONTINUE,
    EVAL_ERROR,
};

struct named {
    struct symbol *sym;
    struct value value;
    unsigned slot;
};

struct environ {
    struct environ *parent;
    struct named *vars;
    size_t vars_count;
    size_t vars_size;
    bool local;
};

struct eval {
    struct environ *env;
    unsigned fuel;
    unsigned depth;
    bool strict;
};

void eval_init(struct eval *state);

void eval_env_push(struct eval *state, struct environ *env, bool local);

void eval_env_pop(struct eval *state);

void eval_env_bind(struct eval *state, struct named var);

struct value *eval_env_lookup(struct eval *state, struct symbol *sym);

enum eval_status eval_value(struct eval *state, struct expr *expr,
                            struct value *out, bool strict);

enum eval_status eval_cache_value(struct eval *state, struct expr *expr,
                                  bool strict);

#endif

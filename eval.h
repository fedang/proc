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
    struct eval_cell *cell;
};

struct environ {
    struct environ *parent;
    struct eval_cell *cells;
    struct named *vars;
    size_t vars_count;
    size_t vars_size;
};

struct checker;

struct eval {
    struct checker *checker;
    struct environ *env;
    struct value ret_val;
    unsigned fuel;
    unsigned depth;
    uint32_t next_cell_id;
    bool allow_mutable_globals;
    bool touched_mutable_global;
};

void eval_init(struct eval *state, struct checker *checker);

struct eval_cell *eval_cell_alloc(struct eval *state, struct environ *owner,
                                  struct value init);

void eval_env_push(struct eval *state, struct environ *env);

void eval_env_pop(struct eval *state);

struct eval_cell *eval_env_bind(struct eval *state, struct symbol *sym,
                                struct value init);

struct eval_cell *eval_env_lookup_cell(struct eval *state, struct symbol *sym);

enum eval_status eval_value_zero(struct eval *state, const struct type *type,
                                 struct value *out);

enum eval_status eval_try_ctval(struct eval *state, struct expr *expr);

enum eval_status eval_comptime_init(struct eval *state, struct expr *expr,
                                    bool allow_mutable_globals,
                                    struct value *out);

enum eval_status eval_run_proc(struct eval *state, struct decl_proc *proc,
                               struct span call_span, struct value *args,
                               size_t args_count, struct value *out);

#endif

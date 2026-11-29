#ifndef _PARSER_H
#define _PARSER_H

#include <stdbool.h>
#include <stddef.h>

#include "token.h"
#include "source.h"
#include "decl.h"

struct parser {
    struct source_map *src_map;
    struct source *src;
    struct token *tokens;
    size_t curr;
    unsigned depth;
    bool error;
    bool aborted;
    bool perfect;
    bool parens;
    bool no_block;
};

void parser_init(struct parser *state, struct source_map *src_map,
                 struct source *src,  struct token *tokens);

bool parser_module(struct parser *state, struct decl **decl);

#endif

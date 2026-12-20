#ifndef _PARSER_H
#define _PARSER_H

#include <stdbool.h>
#include <stddef.h>

#include "token.h"
#include "source.h"
#include "decl.h"

// Preserved
#define PARSER_REJECT  (1 << 0)
#define PARSER_ERROR   (1 << 1)
#define PARSER_ABORT   (1 << 2)
// Dynamic
#define PARSER_PARENS  (1 << 3)
#define PARSER_NOBLOCK (1 << 4)

struct parser {
    struct source *src;
    struct token *tokens;
    size_t curr;
    size_t depth;
    int flags;
};

void parser_init(struct parser *state, struct source *src,
                 struct token *tokens);

bool parser_module(struct parser *state, struct decl **decl);

#endif

#ifndef _LEXER_H
#define _LEXER_H

#include <stddef.h>

#include "token.h"
#include "source.h"
#include "scratch.h"

// TODO: Add a TOKEN_ERROR with the error message

struct lexer {
    struct scratch_frame *scratch;
    struct source *src;
    size_t curr;
    size_t start;
    unsigned line;
    unsigned start_line;
    unsigned prev_line;
    bool error;
};

void lexer_init(struct lexer *state, struct source *src);

bool lexer_tokenize(struct lexer *state, struct scratch_frame *frame,
                    struct token **tokens);

#endif

#include <ctype.h>
#include <stdbool.h>
#include <assert.h>
#include <stdlib.h>

#include "lexer.h"

void
lexer_init(struct lexer *state, struct source *src)
{
    state->src = src;
    state->curr = 0;
    state->start = 0;
    state->line = 1;
    state->start_line = 1;
    state->prev_line = 0;
    state->error = false;
}

static inline bool
lexer_eof(struct lexer *state)
{
    return state->curr >= state->src->len;
}

static inline char
lexer_curr(struct lexer *state)
{
    return lexer_eof(state) ? '\0' : state->src->str[state->curr];
}

static inline char
lexer_peek(struct lexer *state)
{
    return (state->curr + 1 >= state->src->len)
         ? '\0'
         : state->src->str[state->curr + 1];
}

static inline char
lexer_advance(struct lexer *state)
{
    return lexer_eof(state) ? '\0' : state->src->str[state->curr++];
}

static void
lexer_push(struct lexer *state, enum token_tag tag)
{
    struct token *token;

    token = scratch_append(state->scratch, sizeof(struct token));
    token->span.src_id = state->src->src_id;
    token->span.start = state->start;
    token->span.end = state->curr;
    token->span.line = state->start_line;
    token->tag = tag;
    token->same_line = state->start_line == state->prev_line;

    /*
     * Update for same_line tracking
     */
    state->prev_line = state->line;
}

static void
lexer_skip(struct lexer *state)
{
    char c;

    while (true) {
        switch (lexer_curr(state)) {
            case ' ':
            case '\r':
            case '\t':
                lexer_advance(state);
                break;

            case '\n':
                ++state->line;
                lexer_advance(state);
                break;

            case '/':
                if (lexer_peek(state) != '/')
                    return;

                do {
                    c = lexer_advance(state);
                    if (c == '\n') {
                        ++state->line;
                        break;
                    }
                } while (!lexer_eof(state));
                break;

            default:
                return;
        }
    }
}

static void
lexer_sym(struct lexer *state)
{
    while (isalnum((unsigned char)lexer_curr(state))
            || lexer_curr(state) == '_') {
        lexer_advance(state);
    }

    lexer_push(state, TOKEN_SYMBOL);
}

static void
lexer_int(struct lexer *state, char c)
{
    if (c == '0') {
        c = lexer_curr(state);
        if (c == 'o' || c == 'x' || c == 'b')
            lexer_advance(state);
    }

    while (isalnum((unsigned char)lexer_curr(state))) {
        lexer_advance(state);
    }

    lexer_push(state, TOKEN_INT);
}

static void
lexer_string(struct lexer *state)
{
    char c;
    bool valid = false;

    do {
        c = lexer_advance(state);

        if (c == '\n') {
            ++state->line;
        } else if (c == '\\') {
            // TODO: More complex escapes
            if (!lexer_eof(state)) {
                c = lexer_advance(state);
                if (c == '\n') {
                    ++state->line;
                }
            }
        } else if (c == '"') {
            valid = true;
            break;
        }
    } while (!lexer_eof(state));

    if (valid) {
        lexer_push(state, TOKEN_STRING);
    } else {
        // TODO: Unterminated string error
        lexer_push(state, TOKEN_INVALID);
    }
}

#define LEXER_OPEQ(tag) \
    do { \
        if (lexer_curr(state) == '=') { \
            lexer_advance(state); \
            lexer_push(state, tag ## EQ); \
        } else { \
            lexer_push(state, tag); \
        } \
    } while (false)

static void
lexer_next(struct lexer *state)
{
    char c;

    lexer_skip(state);

    state->start = state->curr;
    state->start_line = state->line;

    if (lexer_eof(state))
        return;

    c = lexer_advance(state);

    if (isalpha((unsigned char)c) || c == '_') {
        lexer_sym(state);
        return;
    }

    if (isdigit((unsigned char)c)) {
        lexer_int(state, c);
        return;
    }

    if (c == '"') {
        lexer_string(state);
        return;
    }

    switch (c) {
        case '=':
            LEXER_OPEQ(TOKEN_EQ);
            break;

        case '|':
            if (lexer_curr(state) == '|') {
                lexer_advance(state);
                lexer_push(state, TOKEN_OROR);
            } else {
                LEXER_OPEQ(TOKEN_OR);
            }
            break;

        case '&':
            if (lexer_curr(state) == '&') {
                lexer_advance(state);
                lexer_push(state, TOKEN_ANDAND);
            } else {
                LEXER_OPEQ(TOKEN_AND);
            }
            break;

        case '^':
            LEXER_OPEQ(TOKEN_XOR);
            break;

        case '!':
            LEXER_OPEQ(TOKEN_NOT);
            break;

        case '>':
            if (lexer_curr(state) == '>') {
                lexer_advance(state);
                LEXER_OPEQ(TOKEN_SHR);
            } else {
                LEXER_OPEQ(TOKEN_GT);
            }
            break;

        case '<':
            if (lexer_curr(state) == '<') {
                lexer_advance(state);
                LEXER_OPEQ(TOKEN_SHL);
            } else {
                LEXER_OPEQ(TOKEN_LT);
            }
            break;

        case '+':
            LEXER_OPEQ(TOKEN_PLUS);
            break;

        case '-':
            if (lexer_curr(state) == '>') {
                lexer_advance(state);
                lexer_push(state, TOKEN_ARROW);
            } else {
                LEXER_OPEQ(TOKEN_MINUS);
            }
            break;

        case '*':
            LEXER_OPEQ(TOKEN_STAR);
            break;

        case '/':
            LEXER_OPEQ(TOKEN_SLASH);
            break;

        case '%':
            LEXER_OPEQ(TOKEN_PERC);
            break;

        case '(':
            lexer_push(state, TOKEN_LPAREN);
            break;

        case ')':
            lexer_push(state, TOKEN_RPAREN);
            break;

        case '[':
            lexer_push(state, TOKEN_LBRACK);
            break;

        case ']':
            lexer_push(state, TOKEN_RBRACK);
            break;

        case '{':
            lexer_push(state, TOKEN_LBRACE);
            break;

        case '}':
            lexer_push(state, TOKEN_RBRACE);
            break;

        case ':':
            lexer_push(state, TOKEN_COLON);
            break;

        case ';':
            lexer_push(state, TOKEN_SEMI);
            break;

        case ',':
            lexer_push(state, TOKEN_COMMA);
            break;

        case '.':
            if (lexer_curr(state) == '.') {
                lexer_advance(state);
                lexer_push(state, TOKEN_DOTDOT);
            } else {
                lexer_push(state, TOKEN_DOT);
            }
            break;

        case '#':
            lexer_push(state, TOKEN_HASH);
            break;

        case '@':
            lexer_push(state, TOKEN_AT);
            break;

        default:
            // TODO: Unknown char error
            lexer_push(state, TOKEN_INVALID);
            break;
    }
}

bool
lexer_tokenize(struct lexer *state, struct scratch_frame *frame,
               struct token **tokens)
{
    state->scratch = frame;

    while (!lexer_eof(state)) {
        lexer_next(state);
    }
    lexer_push(state, TOKEN_EOF);

    *tokens = scratch_data(frame);
    return !state->error;
}

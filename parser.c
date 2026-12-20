#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <ctype.h>

#include "parser.h"
#include "report.h"
#include "arena.h"
#include "scratch.h"

#define PARSER_MAX_DEPTH 512

// TODO: Improve flag tracking for recovery

void
parser_init(struct parser *state, struct source *src,
            struct token *tokens)
{
    state->src = src;
    state->tokens = tokens;
    state->curr = 0;
    state->depth = 0;
    state->error = false;
    state->aborted = false;
    state->perfect = true;
    state->parens = false;
    state->no_block = false;
}

static inline struct token *
parser_curr(struct parser *state)
{
    return &state->tokens[state->curr];
}

static inline struct token *
parser_prev(struct parser *state)
{
    assert(state->curr > 0 && "parser_prev of the first token!");
    return &state->tokens[state->curr - 1];
}

static inline bool
parser_eof(struct parser *state)
{
    return parser_curr(state)->tag == TOKEN_EOF;
}

static inline struct token *
parser_next(struct parser *state)
{
    assert(!parser_eof(state) && "oob read forward");
    return &state->tokens[state->curr + 1];
}

static inline void
parser_advance(struct parser *state)
{
    if (!parser_eof(state))
        state->curr++;
}

static inline bool
parser_peek(struct parser *state, enum token_tag tag)
{
    return parser_curr(state)->tag == tag;
}

static inline bool
parser_match(struct parser *state, enum token_tag tag)
{
    if (!parser_peek(state, tag))
        return false;

    parser_advance(state);
    return true;
}

static void
parser_error(struct parser *state, const char *msg)
{
    report_error(&parser_curr(state)->span, "%s\n", msg);

    state->error = true;
    state->perfect = false;
}

static void
parser_error_prev(struct parser *state, const char *msg)
{
    report_error(&parser_prev(state)->span, "%s\n", msg);

    state->error = true;
    state->perfect = false;
}

static inline bool
parser_check(struct parser *state, enum token_tag tag, const char *msg)
{
    if (parser_match(state, tag))
        return true;

    parser_error(state, msg);
    return false;
}

static inline bool
parser_adjacent(struct parser *state)
{
    return parser_prev(state)->span.end == parser_curr(state)->span.start;
}

static bool
parser_enter(struct parser *state)
{
    if (state->aborted)
        return false;

    if (state->depth >= PARSER_MAX_DEPTH) {
        parser_error(state, "Maximum nesting depth exceeded");
        state->aborted = true;
        return false;
    }

    state->depth++;
    return true;
}

static void
parser_leave(struct parser *state)
{
    assert(state->depth > 0 && "unbalanced parser depth");
    state->depth--;
}

static inline bool
parser_same_line(struct parser *state)
{
    return parser_curr(state)->same_line;
}

static bool
parser_check_end(struct parser *state, const char *msg)
{
    if (parser_match(state, TOKEN_SEMI))
        return true;

    if (parser_eof(state))
        return true;

    // XXX: {a;b;} or {a;b}
    if (parser_peek(state, TOKEN_RBRACE))
        return true;

    /*
     * Implicit newline termination
     */
    if (!parser_same_line(state))
        return true;

    parser_error(state, msg);
    return false;
}

static bool
parser_peek_sym(struct parser *state, struct symbol **sym)
{
    struct token *token;

    if (!parser_peek(state, TOKEN_SYMBOL))
        return false;

    token = parser_curr(state);
    *sym = symbol_intern(&state->src->str[token->span.start],
                         token->span.end - token->span.start);
    return true;
}

static enum token_tag
parser_peek_two(struct parser *state)
{
    if (parser_eof(state))
        return TOKEN_EOF;

    return parser_next(state)->tag;
}

static bool
parser_match_sym(struct parser *state, struct symbol **sym)
{
    if (!parser_peek_sym(state, sym))
        return false;

    parser_advance(state);
    return true;
}

static bool
parser_check_sym(struct parser *state, struct symbol **sym, const char *msg)
{
    if (parser_match_sym(state, sym))
        return true;

    parser_error(state, msg);
    return false;
}

static void
parser_sync(struct parser *state)
{
    struct symbol *sym;

    state->error = false;
    state->parens = false;
    state->no_block = false;

    while (!parser_eof(state)) {
        if (parser_peek_sym(state, &sym)) {
            if (sym == symbol_proc || sym == symbol_struct ||
                sym == symbol_type || sym == symbol_var ||
                sym == symbol_let || sym == symbol_import ||
                sym == symbol_module || sym == symbol_sig)
                return;
        }

        parser_advance(state);
    }
}

/*
 * Attributes
 */
static bool parser_expr_prec(struct parser *state, struct expr **expr,
                             unsigned base_prec);

static bool parser_decl(struct parser *state, struct decl **decl);

static bool
parser_expr(struct parser *state, struct expr **expr)
{
    return parser_expr_prec(state, expr, 0);
}

static bool
parser_arguments(struct parser *state, struct scratch_frame *scratch, size_t *args_count)
{
    struct expr *arg, **slot;

    if (!parser_peek(state, TOKEN_RPAREN)) {
        do {
            if (!parser_expr_prec(state, &arg, 0))
                return false;

            slot = scratch_append(scratch, sizeof(struct expr *));
            *slot = arg;
            (*args_count)++;
        } while (parser_match(state, TOKEN_COMMA));
    }

    return parser_check(state, TOKEN_RPAREN, "Expected ')' after argument list");
}

static bool
parser_attrs(struct parser *state, struct attr_list **attrs)
{
    struct attr_list *head, *tail, *node;
    struct scratch_frame path, args;
    struct symbol *name, **slot;
    size_t path_count, args_count;
    bool saved_parens, saved_noblock;
    struct span start;

    head = NULL;
    tail = NULL;

    while (parser_match(state, TOKEN_HASH)) {
        start = parser_prev(state)->span;
        if (!parser_adjacent(state)) {
            parser_error(state,
                         "Expected attribute name immediately after '#'");
            return false;
        }

        if (!parser_check_sym(state, &name,
                              "Expected attribute name after '#'"))
            return false;

        scratch_begin(&path);
        slot = scratch_append(&path, sizeof(struct symbol *));
        *slot = name;
        path_count = 1;

        while (parser_adjacent(state) && parser_peek(state, TOKEN_DOT)) {
            parser_advance(state);
            if (!parser_adjacent(state)) {
                parser_error(state,
                             "Expected attribute name immediately after '.'");
                scratch_end(&path);
                return false;
            }
            if (!parser_check_sym(state, &name,
                                  "Expected attribute name after '.'")) {
                scratch_end(&path);
                return false;
            }
            slot = scratch_append(&path, sizeof(struct symbol *));
            *slot = name;
            path_count++;
        }

        args_count = 0;
        scratch_begin(&args);

        if (parser_adjacent(state) && parser_match(state, TOKEN_LPAREN)) {
            saved_parens = state->parens;
            saved_noblock = state->no_block;
            state->parens = true;
            state->no_block = false;

            if (!parser_arguments(state, &args, &args_count)) {
                state->parens = saved_parens;
                state->no_block = saved_noblock;
                scratch_end(&args);
                scratch_end(&path);
                return false;
            }

            state->parens = saved_parens;
            state->no_block = saved_noblock;
        }

        node = attr_list_make(span_merge(start, parser_prev(state)->span),
                         scratch_data(&path), path_count,
                         scratch_data(&args), args_count);
        scratch_end(&args);
        scratch_end(&path);

        if (tail)
            tail->next = node;
        else
            head = node;
        tail = node;
    }

    *attrs = head;
    return true;
}

/*
 * Types
 */
// TODO: Parse types as normal expr and reinterpret them later
static bool
parser_type(struct parser *state, struct type **type)
{
    struct expr *expr;
    bool saved_noblock;

    saved_noblock = state->no_block;
    state->no_block = true;

    /*
     * Parse types as expressions at precedence 13 (prefix & postfix)
     */
    if (!parser_expr_prec(state, &expr, 13)) {
        state->no_block = saved_noblock;
        return false;
    }

    state->no_block = saved_noblock;

    *type = type_make_raw(expr);
    return true;
}


/*
 * Expressions
 */
static bool
parser_expr_strict(struct parser *state, struct expr **expr)
{
    bool ok, saved = state->no_block;

    state->no_block = true;
    ok = parser_expr_prec(state, expr, 0);
    state->no_block = saved;
    return ok;
}

static bool
parser_expr_block(struct parser *state, struct expr **expr)
{
    struct scratch_frame scratch;
    struct decl **slot, *item;
    size_t items_count;
    bool saved_parens, saved_noblock;
    struct span start;

    if (!parser_enter(state))
        return false;

    start = parser_prev(state)->span;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = false;
    state->no_block = false;

    items_count = 0;
    scratch_begin(&scratch);

    while (!parser_eof(state)) {
        if (parser_peek(state, TOKEN_RBRACE))
            break;

        if (!parser_decl(state, &item))
            goto fail;

        slot = scratch_append(&scratch, sizeof(struct decl *));
        *slot = item;
        items_count++;
    }

    if (!parser_check(state, TOKEN_RBRACE, "Expected '}' after block body"))
        goto fail;

    state->parens = saved_parens;
    state->no_block = saved_noblock;

    *expr = expr_make_block(items_count);
    if (items_count > 0) {
        memcpy(EXPR_AS_BLOCK(*expr)->items, scratch_data(&scratch),
               items_count * sizeof(struct decl *));
    }
    expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    scratch_end(&scratch);
    parser_leave(state);
    return true;

fail:
    state->parens = saved_parens;
    state->no_block = saved_noblock;
    scratch_end(&scratch);
    parser_leave(state);
    return false;
}

static bool
parser_expr_return(struct parser *state, struct expr **expr)
{
    struct expr *value;
    struct span start;
    enum token_tag tag;

    start = parser_prev(state)->span;
    tag = parser_curr(state)->tag;

    value = NULL;
    if (parser_same_line(state)
            && tag != TOKEN_COMMA
            && tag != TOKEN_SEMI
            && tag != TOKEN_RPAREN
            && tag != TOKEN_RBRACK
            && tag != TOKEN_RBRACE) {
        if (!parser_expr(state, &value))
            return false;
    }

    *expr = expr_make_return(value);
    expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_expr_if(struct parser *state, struct expr **expr)
{
    struct symbol *sym;
    struct expr *cond;
    struct expr *t_branch, *f_branch;
    struct span start;

    if (!parser_enter(state))
        return false;

    start = parser_prev(state)->span;

    if (!parser_expr_strict(state, &cond))
        goto fail;

    if (!parser_check(state, TOKEN_LBRACE, "Expected '{' after if condition"))
        goto fail;

    if (!parser_expr_block(state, &t_branch))
        goto fail;

    f_branch = NULL;
    if (parser_peek_sym(state, &sym) && sym == symbol_else) {
        parser_advance(state);

        /*
         * Desugar the 'else if' in another expr_if node
         */
        if (parser_peek_sym(state, &sym) && sym == symbol_if) {
            parser_advance(state);

            if (!parser_expr_if(state, &f_branch))
                goto fail;
        } else {
            if (!parser_check(state, TOKEN_LBRACE, "Expected '{' or 'if' after else"))
                goto fail;

            if (!parser_expr_block(state, &f_branch))
                goto fail;
        }
    }

    *expr = expr_make_if(cond, t_branch, f_branch);
    expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    parser_leave(state);
    return true;

fail:
    parser_leave(state);
    return false;
}

static bool
parser_expr_while(struct parser *state, struct expr **expr)
{
    struct expr *cond;
    struct expr *body;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_expr_strict(state, &cond))
        return false;

    if (!parser_check(state, TOKEN_LBRACE, "Expected '{' after while condition"))
        return false;

    if (!parser_expr_block(state, &body))
        return false;

    *expr = expr_make_while(cond, body);
    expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_integer(struct parser *state, uint64_t *value)
{
    unsigned start, end;
    size_t len, i;
    int digit, base;
    const char *str;

    start = parser_prev(state)->span.start;
    end = parser_prev(state)->span.end;
    len = end - start;
    str = &state->src->str[start];

    base = 10;
    *value = 0;

    if (len >= 2 && str[0] == '0') {
        if (str[1] == 'x') {
            base = 16;
        } else if (str[1] == 'o') {
            base = 8;
        } else if (str[1] == 'b') {
            base = 2;
        } else {
            parser_error_prev(state, "Malformed integer literal");
            return false;
        }

        len -= 2;
        str += 2;

        if (len == 0) {
            parser_error_prev(state, "Missing digits after integer prefix");
            return false;
        }
    }

    for (i = 0; i < len; i++) {
        digit = -1;
        if (isdigit((unsigned char)str[i])) {
            digit = str[i] - '0';
        } else if (isupper((unsigned char)str[i])) {
            digit = str[i] - 'A' + 10;
        } else if (islower((unsigned char)str[i])) {
            digit = str[i] - 'a' + 10;
        }

        if (digit < 0 || digit >= base) {
            parser_error_prev(state, "Invalid digit in integer literal");
            return false;
        }

        if (*value > (UINT64_MAX - (uint64_t)digit) / (uint64_t)base) {
            parser_error_prev(state, "Integer literal out of range");
            return false;
        }

        *value *= (uint64_t)base;
        *value += (uint64_t)digit;
    }

    // TODO: Handle unsigned literals as well
    return true;
}

static bool
parser_escape_string(struct parser *state, struct value_string *string)
{
    const char *start;
    struct span span;
    size_t i, j, len;
    char c, *buf;

    span = parser_prev(state)->span;
    start = &state->src->str[span.start];
    len = (span.end - span.start) - 2;
    buf = arena_alloc(&arena_blob, len + 1);

    for (i = 0, j = 0; j < len; ++j) {
        c = start[j + 1];

        if (c == '\\' && j + 1 < len) {
            j++;
            c = start[j + 1];

            switch (c) {
                case 'n':
                    buf[i++] = '\n';
                    break;
                case 't':
                    buf[i++] = '\t';
                    break;
                case 'r':
                    buf[i++] = '\r';
                    break;
                case '0':
                    buf[i++] = '\0';
                    break;
                case '\\':
                    buf[i++] = '\\';
                    break;
                case '"':
                    buf[i++] = '"';
                    break;
                default:
                    buf[i++] = c;
                    break;
            }
        } else {
            buf[i++] = c;
        }
    }
    buf[i] = '\0';

    string->data = buf;
    string->len = i;
    return true;
}

static bool
parser_expr_struct(struct parser *state, struct expr *op, struct expr **expr)
{
    struct expr *lhs, *rhs;
    struct scratch_frame scratch;
    struct struct_init *slot;
    struct symbol *field;
    bool saved_parens, saved_noblock, colon;
    size_t fields_count;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = true;
    state->no_block = false;

    fields_count = 0;
    scratch_begin(&scratch);

    while (!parser_match(state, TOKEN_RBRACE)) {
        if (!parser_check_sym(state, &field, "Expected field name"))
            goto fail;

        lhs = expr_make_ident(field);
        expr_set_span(lhs, parser_prev(state)->span);

        rhs = NULL;
        colon = parser_peek(state, TOKEN_COLON);

        if (parser_match(state, TOKEN_EQ) || parser_match(state, TOKEN_COLON)) {
            if (!parser_expr(state, &rhs))
                goto fail;

            if (!parser_check_end(state, "Expected newline or ';' after field assignment"))
                goto fail;
        } else {
            if (!parser_check_end(state, "Expected separator or terminator after field name"))
                goto fail;
        }

        slot = scratch_append(&scratch, sizeof(struct struct_init));
        slot->field = EXPR_AS_IDENT(lhs);
        slot->value = rhs;
        slot->colon = colon;
        fields_count++;
    }

    state->parens = saved_parens;
    state->no_block = saved_noblock;

    *expr = expr_make_struct(op, fields_count);
    if (fields_count > 0) {
        memcpy(EXPR_AS_STRUCT(*expr)->fields, scratch_data(&scratch),
               fields_count * sizeof(struct struct_init));
    }
    scratch_end(&scratch);
    return true;

fail:
    state->parens = saved_parens;
    state->no_block = saved_noblock;
    scratch_end(&scratch);
    return false;
}

static bool
parser_expr_array(struct parser *state, struct expr **expr)
{
    struct scratch_frame scratch;
    struct expr **slot, *op;
    bool ok, saved_parens, saved_noblock;
    size_t items_count;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = true;
    state->no_block = false;

    ok = true;
    items_count = 0;
    scratch_begin(&scratch);

    if (!parser_match(state, TOKEN_RBRACK)) {
        do {
            if (parser_peek(state, TOKEN_RBRACK))
                break;

            if (!parser_expr_prec(state, &op, 0)) {
                ok = false;
                goto done;
            }

            slot = scratch_append(&scratch, sizeof(struct expr *));
            *slot = op;
            items_count++;
        } while (parser_match(state, TOKEN_COMMA));

        if (!parser_check(state, TOKEN_RBRACK, "Expected ']' after array")) {
            ok = false;
            goto done;
        }
    }

    *expr = expr_make_array(items_count);
    if (items_count > 0) {
        memcpy(EXPR_AS_ARRAY(*expr)->args, scratch_data(&scratch),
               items_count * sizeof(struct expr *));
    }

done:
    state->parens = saved_parens;
    state->no_block = saved_noblock;
    scratch_end(&scratch);
    return ok;
}

static bool
parser_expr_macro(struct parser *state, struct expr **expr)
{
    struct scratch_frame scratch;
    struct expr *body;
    struct symbol *sym;
    bool saved_parens, saved_noblock;
    size_t args_count;

    if (!parser_check_sym(state, &sym, "Expected macro name after '@'"))
        return false;

    args_count = 0;
    scratch_begin(&scratch);

    if (parser_match(state, TOKEN_LPAREN)) {
        saved_parens = state->parens;
        saved_noblock = state->no_block;
        state->parens = true;
        state->no_block = false;

        if (!parser_arguments(state, &scratch, &args_count)) {
            state->parens = saved_parens;
            state->no_block = saved_noblock;
            goto fail;
        }

        state->parens = saved_parens;
        state->no_block = saved_noblock;
    }

    body = NULL;
    if (!state->no_block && parser_same_line(state) &&
        parser_match(state, TOKEN_LBRACE)) {
        if (!parser_expr_block(state, &body))
            goto fail;
    }

    *expr = expr_make_macro(sym, body, args_count);
    if (args_count > 0) {
        memcpy(EXPR_AS_MACRO(*expr)->args, scratch_data(&scratch),
               args_count * sizeof(struct expr *));
    }
    scratch_end(&scratch);
    return true;

fail:
    scratch_end(&scratch);
    return false;
}

static bool
parser_expr_simple(struct parser *state, struct expr **expr)
{
    uint64_t value;
    struct attr_list *attr;
    struct expr *op;
    struct symbol *sym;
    struct value_string string;
    bool saved_parens, saved_noblock;
    struct span start;

    start = parser_curr(state)->span;

    if (parser_peek(state, TOKEN_HASH)) {
        if (!parser_attrs(state, &attr))
            return false;

        if (!parser_expr_prec(state, expr, 13))
            return false;

        expr_set_attrs(*expr, attr_list_concat(attr, (*expr)->attrs));
        goto done;
    }

    if (parser_match(state, TOKEN_INT)) {
        if (!parser_integer(state, &value))
            return false;

        *expr = expr_make_literal();
        expr_set_ctval(*expr, value_from_u64(value));
        goto done;
    }

    if (parser_match(state, TOKEN_STRING)) {
        if (!parser_escape_string(state, &string))
            return false;

        *expr = expr_make_literal();
        expr_set_ctval(*expr, value_make_string(string.data, string.len));
        goto done;
    }

    if (parser_peek(state, TOKEN_LBRACE)) {
        if (state->no_block) {
            parser_error(state, "Block expression is not allowed in this context");
            return false;
        }

        /*
         * Parse as a full-fledged block, not as a struct literal
         */
        parser_advance(state);
        return parser_expr_block(state, expr);
    }

    if (parser_match_sym(state, &sym)) {
        /*
         * Expression statements
         */
        if (sym == symbol_return)
            return parser_expr_return(state, expr);

        if (sym == symbol_if)
            return parser_expr_if(state, expr);

        if (sym == symbol_while)
            return parser_expr_while(state, expr);

        if (sym == symbol_break) {
            *expr = expr_make_break();
            goto done;
        }

        if (sym == symbol_continue) {
            *expr = expr_make_continue();
            goto done;
        }

        /*
         * Literals
         */
        if (sym == symbol_struct) {
            if (!parser_check(state, TOKEN_LBRACE, "Expected '{' after 'struct'"))
                return false;

            if (!parser_expr_struct(state, NULL, expr))
                return false;
        } else if (sym == symbol_sig) {
            if (!parser_check(state, TOKEN_LBRACE, "Expected '{' after 'sig'"))
                return false;

            if (!parser_expr_block(state, &op))
                return false;

            *expr = expr_make_sig(op);
        } else if (sym == symbol_true || sym == symbol_false) {
            *expr = expr_make_literal();
            expr_set_ctval(*expr, value_make_bool(sym == symbol_true));
        } else {
            // TODO: Check for disallowed keywords?
            *expr = expr_make_ident(sym);
        }
        goto done;
    }

    if (parser_match(state, TOKEN_LBRACK)) {
        if (!parser_expr_array(state, expr))
            return false;
        goto done;
    }

    if (parser_match(state, TOKEN_AT)) {
        if (!parser_expr_macro(state, expr))
            return false;
        goto done;
    }

    if (parser_match(state, TOKEN_MINUS)) {
        if (!parser_expr_prec(state, &op, 13))
            return false;

        *expr = expr_make_unop(op, UNOP_NEG);
        goto done;
    }

    if (parser_match(state, TOKEN_NOT)) {
        if (!parser_expr_prec(state, &op, 13))
            return false;

        *expr = expr_make_unop(op, UNOP_NOT);
        goto done;
    }

    if (parser_match(state, TOKEN_STAR)) {
        if (!parser_expr_prec(state, &op, 13))
            return false;

        *expr = expr_make_unop(op, UNOP_DEREF);
        goto done;
    }

    if (parser_match(state, TOKEN_AND)) {
        if (!parser_expr_prec(state, &op, 13))
            return false;

        *expr = expr_make_unop(op, UNOP_ADDROF);
        goto done;
    }

    // '(' expr ')'
    if (parser_match(state, TOKEN_LPAREN)) {
        saved_parens = state->parens;
        saved_noblock = state->no_block;
        state->parens = true;
        state->no_block = false;

        if (!parser_expr_prec(state, expr, 0)) {
            state->parens = saved_parens;
            state->no_block = saved_noblock;
            return false;
        }

        if (!parser_check(state, TOKEN_RPAREN, "Expected ')' after expr")) {
            state->parens = saved_parens;
            state->no_block = saved_noblock;
            return false;
        }

        state->parens = saved_parens;
        state->no_block = saved_noblock;

        // Do not merge the span containing parenthesis
        return true;
    }

    parser_error(state, "Expected expression");
    return false;

done:
    expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_expr_call(struct parser *state, struct expr *op, struct expr **expr)
{
    struct scratch_frame scratch;
    bool saved_parens, saved_noblock;
    size_t args_count;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = true;
    state->no_block = false;

    args_count = 0;
    scratch_begin(&scratch);
    if (!parser_arguments(state, &scratch, &args_count))
        goto fail;

    *expr = expr_make_call(op, args_count);
    if (args_count > 0) {
        memcpy(EXPR_AS_CALL(*expr)->args, scratch_data(&scratch),
               args_count * sizeof(struct expr *));
    }

    state->parens = saved_parens;
    state->no_block = saved_noblock;
    scratch_end(&scratch);
    return true;

fail:
    state->parens = saved_parens;
    state->no_block = saved_noblock;
    scratch_end(&scratch);
    return false;
}

static bool
parser_expr_index(struct parser *state, struct expr *op, struct expr **expr)
{
    struct expr *rhs;
    bool saved_parens, saved_noblock;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = true;
    state->no_block = false;

    if (!parser_expr_prec(state, &rhs, 0))
        goto fail;

    if (!parser_check(state, TOKEN_RBRACK, "Expected ']' after index"))
        goto fail;

    state->parens = saved_parens;
    state->no_block = saved_noblock;

    *expr = expr_make_index(op, rhs);
    return true;

fail:
    state->parens = saved_parens;
    state->no_block = saved_noblock;
    return false;
}

static inline unsigned
parser_token_prec(enum token_tag tag)
{
    static const unsigned prec_table[TOKEN_EOF] = {
        [TOKEN_EQ] = 1,
        [TOKEN_ANDEQ] = 1,
        [TOKEN_OREQ] = 1,
        [TOKEN_XOREQ] = 1,
        [TOKEN_SHLEQ] = 1,
        [TOKEN_SHREQ] = 1,
        [TOKEN_PLUSEQ] = 1,
        [TOKEN_MINUSEQ] = 1,
        [TOKEN_STAREQ] = 1,
        [TOKEN_SLASHEQ] = 1,
        [TOKEN_PERCEQ] = 1,
        [TOKEN_DOTDOT] = 2,
        [TOKEN_OROR] = 3,
        [TOKEN_ANDAND] = 4,
        [TOKEN_OR] = 5,
        [TOKEN_XOR] = 6,
        [TOKEN_AND] = 7,
        [TOKEN_EQEQ] = 8,
        [TOKEN_NOTEQ] = 8,
        [TOKEN_LT] = 9,
        [TOKEN_GT] = 9,
        [TOKEN_LTEQ] = 9,
        [TOKEN_GTEQ] = 9,
        [TOKEN_SHL] = 10,
        [TOKEN_SHR] = 10,
        [TOKEN_PLUS] = 11,
        [TOKEN_MINUS] = 11,
        [TOKEN_STAR] = 12,
        [TOKEN_SLASH] = 12,
        [TOKEN_PERC] = 12,
        [TOKEN_ARROW] = 13,
        [TOKEN_LPAREN] = 14,
        [TOKEN_LBRACE] = 14,
        [TOKEN_LBRACK] = 14,
        [TOKEN_DOT] = 14,
    };
    return prec_table[tag];
}

static inline enum binop_tag
parser_token_binop(enum token_tag tag)
{
    static const enum binop_tag binop_table[TOKEN_EOF] = {
        [TOKEN_OR] = BINOP_OR,
        [TOKEN_AND] = BINOP_AND,
        [TOKEN_OROR] = BINOP_BOOL_OR,
        [TOKEN_ANDAND] = BINOP_BOOL_AND,
        [TOKEN_XOR] = BINOP_XOR,
        [TOKEN_EQ] = BINOP_SET,
        [TOKEN_GT] = BINOP_GT,
        [TOKEN_LT] = BINOP_LT,
        [TOKEN_SHL] = BINOP_SHL,
        [TOKEN_SHR] = BINOP_SHR,
        [TOKEN_PLUS] = BINOP_ADD,
        [TOKEN_MINUS] = BINOP_SUB,
        [TOKEN_STAR] = BINOP_MUL,
        [TOKEN_SLASH] = BINOP_DIV,
        [TOKEN_PERC] = BINOP_MOD,
        [TOKEN_EQEQ] = BINOP_EQ,
        [TOKEN_NOTEQ] = BINOP_NOTEQ,
        [TOKEN_GTEQ] = BINOP_GTEQ,
        [TOKEN_LTEQ] = BINOP_LTEQ,
        [TOKEN_OREQ] = BINOP_OR_SET,
        [TOKEN_ANDEQ] = BINOP_AND_SET,
        [TOKEN_XOREQ] = BINOP_XOR_SET,
        [TOKEN_SHLEQ] = BINOP_SHL_SET,
        [TOKEN_SHREQ] = BINOP_SHR_SET,
        [TOKEN_PLUSEQ] = BINOP_ADD_SET,
        [TOKEN_MINUSEQ] = BINOP_SUB_SET,
        [TOKEN_STAREQ] = BINOP_MUL_SET,
        [TOKEN_SLASHEQ] = BINOP_DIV_SET,
        [TOKEN_PERCEQ] = BINOP_MOD_SET,
        [TOKEN_ARROW] = BINOP_ARROW,
        [TOKEN_DOTDOT] = BINOP_RANGE,
    };
    return binop_table[tag];
}

static bool
parser_expr_attr(struct parser *state, struct expr **expr,
                 struct attr_list *attr, unsigned base_prec)
{
    struct expr *rhs;
    struct symbol *field;
    enum token_tag op_tag;
    unsigned prec;
    struct span start;

    if (!parser_enter(state))
        return false;

    if (attr) {
        start = attr->span;
        if (!parser_expr_prec(state, expr, 13))
            goto fail;

        expr_set_attrs(*expr, attr_list_concat(attr, (*expr)->attrs));
        expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    } else {
        start = parser_curr(state)->span;
        if (!parser_expr_simple(state, expr))
            goto fail;
    }

    while (true) {
        if (!state->parens && !parser_same_line(state))
            break;

        op_tag = parser_curr(state)->tag;
        if (op_tag == TOKEN_EOF)
            break;

        prec = parser_token_prec(op_tag);
        if (prec < base_prec || prec == 0)
            break;

        if (op_tag == TOKEN_LBRACE && state->no_block)
            break;

        parser_advance(state);

        /*
         * Special cases
         */
        if (op_tag == TOKEN_LPAREN) {
            if (!parser_expr_call(state, *expr, expr))
                goto fail;

            expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
            continue;
        }

        if (op_tag == TOKEN_LBRACK) {
            if (!parser_expr_index(state, *expr, expr))
                goto fail;

            expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
            continue;
        }

        if (op_tag == TOKEN_LBRACE) {
            if (!parser_expr_struct(state, *expr, expr))
                goto fail;

            expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
            continue;
        }

        if (op_tag == TOKEN_DOT) {
            // TODO: Make this accept arbitrary expression and then check for expr_ident?
            if (!parser_check_sym(state, &field, "Expected field name after '.'"))
                goto fail;

            *expr = expr_make_access(*expr, field);
            expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
            continue;
        }

        /*
         * Assignment and arrow operators are right associative
         */
        if (prec != 1 && prec != 13) {
            prec++;
        }

        if (!parser_expr_prec(state, &rhs, prec))
            goto fail;

        *expr = expr_make_binop(*expr, rhs, parser_token_binop(op_tag));
        expr_set_span(*expr, span_merge(start, parser_prev(state)->span));
    }

    parser_leave(state);
    return true;

fail:
    parser_leave(state);
    return false;
}

static bool
parser_expr_prec(struct parser *state, struct expr **expr, unsigned base_prec)
{
    return parser_expr_attr(state, expr, NULL, base_prec);
}

/*
 * Declarations
 */
static bool
parser_decl_proc(struct parser *state, struct decl **decl)
{
    struct symbol *sym, *arg_sym;
    struct type *out, *arg_type;
    struct expr *body;
    struct scratch_frame scratch;
    struct proc_arg *slot;
    size_t args_count;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected procedure name"))
        return false;

    if (!parser_check(state, TOKEN_LPAREN, "Expected '(' after function name"))
        return false;

    args_count = 0;
    scratch_begin(&scratch);

    if (!parser_match(state, TOKEN_RPAREN)) {
        do {
            if (!parser_check_sym(state, &arg_sym, "Expected arg name"))
                goto fail;

            if (!parser_check(state, TOKEN_COLON, "Expected ':' after arg name"))
                goto fail;

            arg_type = NULL;
            if (!parser_type(state, &arg_type))
                goto fail;

            slot = scratch_append(&scratch, sizeof(struct proc_arg));
            memset(slot, 0, sizeof(struct proc_arg));
            slot->sym = arg_sym;
            slot->type = arg_type;
            args_count++;
        } while (parser_match(state, TOKEN_COMMA));

        if (!parser_check(state, TOKEN_RPAREN, "Expected ')' after function args"))
            goto fail;
    }

    out = NULL;
    if (parser_match(state, TOKEN_COLON)) {
        if (!parser_type(state, &out))
            goto fail;
    }

    body = NULL;
    if (parser_match(state, TOKEN_LBRACE)) {
        if (!parser_expr_block(state, &body))
            goto fail;

        if (!parser_check_end(state, "Expected newline or ';' after declaration"))
            goto fail;
    } else {
        if (!parser_check_end(state, "Expected '{' or termination after proc signature"))
            goto fail;
    }

    *decl = decl_make_proc(sym, out, scratch_data(&scratch), args_count, body);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    scratch_end(&scratch);
    return true;

fail:
    scratch_end(&scratch);
    return false;
}

static bool
parser_decl_struct(struct parser *state, struct decl **decl)
{
    struct symbol *sym, *field_sym;
    struct type *field_type;
    struct scratch_frame scratch;
    struct struct_field *slot;
    size_t fields_count;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected structure name"))
        return false;

    if (!parser_check(state, TOKEN_LBRACE, "Expected '{' after structure"))
        return false;

    fields_count = 0;
    scratch_begin(&scratch);

    while (!parser_match(state, TOKEN_RBRACE)) {
        if (!parser_check_sym(state, &field_sym, "Expected field name"))
            goto fail;

        if (!parser_check(state, TOKEN_COLON, "Expected ':' after field name"))
            goto fail;

        field_type = NULL;
        if (!parser_type(state, &field_type))
            goto fail;

        slot = scratch_append(&scratch, sizeof(struct struct_field));
        slot->name = field_sym;
        slot->type = field_type;
        slot->index = fields_count++;

        if (!parser_check_end(state, "Expected newline or ';' after field"))
            goto fail;
    }

    if (!parser_check_end(state, "Expected newline or ';' after declaration"))
        goto fail;

    *decl = decl_make_struct(sym, scratch_data(&scratch), fields_count);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    scratch_end(&scratch);
    return true;

fail:
    scratch_end(&scratch);
    return false;
}

static bool
parser_decl_type(struct parser *state, struct decl **decl)
{
    struct symbol *sym;
    struct type *type;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected type name"))
        return false;

    type = NULL;
    if (parser_match(state, TOKEN_EQ)) {
        if (!parser_type(state, &type))
            return false;
    }

    if (!parser_check_end(state, "Expected newline or ';' after declaration"))
        return false;

    *decl = decl_make_type(sym, type);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_decl_module(struct parser *state, struct decl **decl)
{
    struct symbol *sym;
    struct type *sig;
    struct expr *block;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected module name"))
        return false;

    // module name [: sig] [ { ... } ]

    sig = NULL;
    if (parser_match(state, TOKEN_COLON)) {
        if (!parser_type(state, &sig))
            return false;
    }

    block = NULL;
    if (parser_match(state, TOKEN_LBRACE)) {
        if (!parser_expr_block(state, &block))
            return false;
    }

    if (!parser_check_end(state, "Expected newline or ';' after declaration"))
        return false;

    *decl = decl_make_module(sym, sig, block);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_decl_sig(struct parser *state, struct decl **decl)
{
    struct symbol *sym;
    struct expr *block;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected signature name"))
        return false;

    block = NULL;
    if (parser_match(state, TOKEN_LBRACE)) {
        if (!parser_expr_block(state, &block))
            return false;
    }

    if (!parser_check_end(state, "Expected newline or ';' after declaration"))
        return false;

    *decl = decl_make_sig(sym, block);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_decl_import(struct parser *state, struct decl **decl)
{
    struct expr *expr;
    bool saved_parens, saved_noblock;
    struct span start;

    start = parser_prev(state)->span;

    saved_parens = state->parens;
    saved_noblock = state->no_block;
    state->parens = false;
    state->no_block = false;

    if (!parser_expr(state, &expr)) {
        state->parens = saved_parens;
        state->no_block = saved_noblock;
        return false;
    }

    state->parens = saved_parens;
    state->no_block = saved_noblock;

    if (!parser_check_end(state, "Expected newline or ';' after declaration"))
        return false;

    *decl = decl_make_import(expr);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_decl_attr(struct parser *state, struct decl **decl)
{
    struct symbol *sym;
    struct scratch_frame scratch;
    size_t args_count;
    bool saved_parens, saved_noblock;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &sym, "Expected attribute name"))
        return false;

    args_count = 0;
    scratch_begin(&scratch);

    if (parser_match(state, TOKEN_LPAREN)) {
        saved_parens = state->parens;
        saved_noblock = state->no_block;
        state->parens = true;
        state->no_block = false;

        if (!parser_arguments(state, &scratch, &args_count)) {
            state->parens = saved_parens;
            state->no_block = saved_noblock;
            scratch_end(&scratch);
            return false;
        }

        state->parens = saved_parens;
        state->no_block = saved_noblock;
    }

    if (!parser_check_end(state, "Expected newline or ';' after declaration")) {
        scratch_end(&scratch);
        return false;
    }

    *decl = decl_make_attr(sym, scratch_data(&scratch), args_count);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    scratch_end(&scratch);
    return true;
}

static bool
parser_decl_var(struct parser *state, struct decl **decl,
                bool mutable)
{
    struct symbol *name;
    struct type *type;
    struct expr *value;
    struct span start;

    start = parser_prev(state)->span;

    if (!parser_check_sym(state, &name, "Expected variable name"))
        return false;

    type = NULL;
    if (parser_match(state, TOKEN_COLON)) {
        if (!parser_type(state, &type))
            return false;
    }

    value = NULL;
    if (parser_match(state, TOKEN_EQ)) {
        if (!parser_expr(state, &value))
            return false;
    }

    if (!parser_check_end(state, "Expected newline or ';' after statement"))
        return false;

    *decl = decl_make_var(name, type, value, mutable);
    decl_set_span(*decl, span_merge(start, parser_prev(state)->span));
    return true;
}

static bool
parser_decl(struct parser *state, struct decl **decl)
{
    struct attr_list *attrs;
    struct symbol *sym;
    struct expr *expr;
    bool ok;

    attrs = NULL;
    if (parser_peek(state, TOKEN_HASH) && !parser_attrs(state, &attrs))
        return false;

    if (parser_peek_sym(state, &sym)) {
        if (sym == symbol_proc) {
            parser_advance(state);
            ok = parser_decl_proc(state, decl);
        } else if (sym == symbol_struct &&
                   parser_peek_two(state) != TOKEN_LBRACE) {
            /*
             * There is a slight ambiguity with struct literals expressions
             *
             * struct { ... } vs struct Sym { ... }
             */
            parser_advance(state);
            ok = parser_decl_struct(state, decl);
        } else if (sym == symbol_type) {
            parser_advance(state);
            ok = parser_decl_type(state, decl);
        } else if (sym == symbol_module) {
            parser_advance(state);
            ok = parser_decl_module(state, decl);
        } else if (sym == symbol_sig) {
            if (parser_peek_two(state) == TOKEN_LBRACE)
                goto expr;

            parser_advance(state);
            ok = parser_decl_sig(state, decl);
        } else if (sym == symbol_import) {
            parser_advance(state);
            ok = parser_decl_import(state, decl);
        } else if (sym == symbol_attr) {
            parser_advance(state);
            ok = parser_decl_attr(state, decl);
        } else if (sym == symbol_var || sym == symbol_let) {
            parser_advance(state);
            ok = parser_decl_var(state, decl, sym == symbol_var);
        } else {
            goto expr;
        }

        if (ok && attrs) {
            decl_set_attrs(*decl, attrs);
            decl_set_span(*decl, span_merge(attrs->span, (*decl)->span));
        }
        return ok;
    }

    // TODO: Ambiguity between decl (optional) bodies and unrelated expr blocks
expr:
    if (!parser_expr_attr(state, &expr, attrs, 0))
        return false;

    if (!parser_check_end(state, "Expected newline or ';' after expression"))
        return false;

    *decl = decl_make_expr(expr);
    decl_set_span(*decl, expr->span);
    return true;
}

bool
parser_module(struct parser *state, struct decl **decl)
{
    struct expr *block;
    size_t items_count;
    struct scratch_frame scratch;
    struct decl **slot, *item;
    struct span span;

    span = parser_curr(state)->span;

    items_count = 0;
    scratch_begin(&scratch);

    while (!parser_eof(state) && !state->aborted) {
        if (parser_decl(state, &item)) {
            slot = scratch_append(&scratch, sizeof(struct decl *));
            *slot = item;
            items_count++;
        } else {
            parser_sync(state);
        }
    }

    if (state->curr) {
        span = span_merge(span, parser_prev(state)->span);
    }

    /*
     * Simulate parser_expr_block and create the block manually
     */
    block = expr_make_block(items_count);
    if (items_count > 0) {
        memcpy(EXPR_AS_BLOCK(block)->items, scratch_data(&scratch),
               items_count * sizeof(struct decl *));
    }
    scratch_end(&scratch);
    expr_set_span(block, span);

    *decl = decl_make_module(NULL, NULL, block);
    decl_set_span(*decl, span);
    return state->perfect;
}

// SPDX-License-Identifier: MIT
#include "parser.h"
#include "constants.h"
#include "ast/ast.h"
#include "analysis/move_check.h"
#include "plugins/plugin_manager.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "analysis/const_fold.h"
#include "utils/utils.h"
#include "ast/primitives.h"

// A dimension written `[]`: a slice, not an array.
#define SLICE_DIM (-1)

static Type *parse_type_formal_impl(ParserContext *ctx, Lexer *l)
{
    int is_restrict = 0;
    int is_const = 0;

    if (lexer_peek(l).kind == TOK_IDENT)
    {
        if (lexer_peek(l).len == 8 && strncmp(lexer_peek(l).start, "restrict", 8) == 0)
        {
            lexer_next(l); // eat restrict
            is_restrict = 1;
        }
        else if (lexer_peek(l).len == 5 && strncmp(lexer_peek(l).start, "const", 5) == 0)
        {
            lexer_next(l); // eat const
            is_const = 1;
        }
    }

    if (lexer_peek(l).kind == TOK_OP && lexer_peek(l).start[0] == '*')
    {
        type_parse_error(ctx, lexer_peek(l),
                         "Zen C uses postfix pointers (e.g. 'Type*'). Prefix pointer "
                         "syntax ('*Type') is not supported.");
        return NULL;
    }

    Type *t = NULL;

    // Example: fn(int, int) -> int
    if (lexer_peek(l).kind == TOK_IDENT && strncmp(lexer_peek(l).start, "fn", 2) == 0 &&
        lexer_peek(l).len == 2)
    {
        lexer_next(l); // eat 'fn'

        int star_count = 0;
        while (lexer_peek(l).kind == TOK_OP && lexer_peek(l).start[0] == '*')
        {
            Token st = lexer_peek(l);
            int valid = 1;
            for (size_t i = 0; i < st.len; i++)
            {
                if (st.start[i] != '*')
                {
                    valid = 0;
                }
            }
            if (!valid)
            {
                break;
            }
            lexer_next(l);
            star_count += (int)(st.len);
        }

        Type *fn_type = type_new(TYPE_FUNCTION);
        fn_type->is_raw = (star_count > 0);
        if (fn_type->is_raw)
        {
            fn_type->traits.has_drop = 0;
        }
        fn_type->is_varargs = 0;

        Type *wrapped = fn_type;
        for (int i = 1; i < star_count; i++)
        {
            wrapped = type_new_ptr(wrapped);
        }

        if (ctx->is_speculative && lexer_peek(l).kind != TOK_LPAREN)
        {
            return NULL;
        }
        z_parse_expect(l, TOK_LPAREN, "Expected '(' for function type");

        // Parse Arguments
        fn_type->count = 0;
        fn_type->args = NULL;

        while (lexer_peek(l).kind != TOK_RPAREN)
        {
            if (lexer_peek(l).kind == TOK_ELLIPSIS)
            {
                lexer_next(l);
                fn_type->is_varargs = 1;
                break;
            }

            Type *arg = parse_type_formal(ctx, l);
            if (!arg)
            {
                break;
            }
            fn_type->count++;
            fn_type->args = xrealloc(fn_type->args, sizeof(Type *) * (size_t)(fn_type->count));
            fn_type->args[fn_type->count - 1] = arg;

            if (lexer_peek(l).kind == TOK_COMMA)
            {
                lexer_next(l);
            }
            else
            {
                break;
            }
        }
        if (ctx->is_speculative && lexer_peek(l).kind != TOK_RPAREN)
        {
            return NULL;
        }
        z_parse_expect(l, TOK_RPAREN, "Expected ')' after function args");

        // Parse Return Type (-> Type)
        if (lexer_peek(l).kind == TOK_ARROW)
        {
            lexer_next(l); // eat ->
            fn_type->inner = parse_type_formal(ctx, l);
            if (!fn_type->inner)
            {
                return NULL;
            }
        }
        else
        {
            fn_type->inner = type_new(TYPE_VOID);
        }

        t = wrapped;
    }
    else
    {
        // Handles: int, Struct, Generic<T>, [Slice], (Tuple)
        t = parse_type_base(ctx, l);
        if (!t)
        {
            return NULL;
        }
    }

    // Handles: T*, T**, etc.
    while (lexer_peek(l).kind == TOK_OP && lexer_peek(l).start[0] == '*')
    {
        Token st = lexer_peek(l);
        int valid = 1;
        for (size_t i = 0; i < st.len; i++)
        {
            if (st.start[i] != '*')
            {
                valid = 0;
            }
        }
        if (!valid)
        {
            break;
        }

        lexer_next(l); // consume '*' or '**'
        // A leading `const` is the base type's, as in C: `const char*` points to const
        // chars and can itself point elsewhere (type_from_string_helper reads it so too).
        if (is_const)
        {
            t->is_const = 1;
            is_const = 0;
        }
        for (size_t i = 0; i < st.len; i++)
        {
            t = type_new_ptr(t);
        }
    }

    int *dims = NULL;
    // The size of each dimension as written: one that names a declaration further down waits
    // (array_size_or_wait).
    ASTNode **dim_sizes = NULL;
    Token *dim_tokens = NULL;
    Lexer *dim_starts = NULL;
    int dims_cap = 0;
    int dims_count = 0;

    while (lexer_peek(l).kind == TOK_LBRACKET)
    {
        lexer_next(l);

        if (dims_count == dims_cap)
        {
            dims_cap = dims_cap == 0 ? 4 : dims_cap * 2;
            dims = xrealloc(dims, sizeof(int) * (size_t)(dims_cap));
            dim_sizes = xrealloc(dim_sizes, sizeof(ASTNode *) * (size_t)(dims_cap));
            dim_tokens = xrealloc(dim_tokens, sizeof(Token) * (size_t)(dims_cap));
            dim_starts = xrealloc(dim_starts, sizeof(Lexer) * (size_t)(dims_cap));
        }
        dim_sizes[dims_count] = NULL;

        if (lexer_peek(l).kind == TOK_RBRACKET)
        {
            lexer_next(l);
            dims[dims_count++] = SLICE_DIM;
            continue;
        }

        Token size_token = lexer_peek(l);
        dim_starts[dims_count] = *l;
        ASTNode *size_expr = parse_constant_expression(ctx, l);
        if (!size_expr)
        {
            type_parse_error(ctx, lexer_peek(l), "Expected array size expression");
            return NULL;
        }
        int size = 0;
        int known = array_size_now(ctx, size_expr, &size);
        if (known == 0)
        {
            dim_sizes[dims_count] = size_expr;
            dim_tokens[dims_count] = size_token;
        }
        else if (known < 0)
        {
            // Use lexer token for error location — the parsed expression's token
            // may have a corrupted start position from malformed input.
            if (ctx->config->misra_mode)
            {
                type_parse_error(ctx, lexer_peek(l), "MISRA Rule 18.8");
                return NULL;
            }
            else
            {
                type_parse_error(ctx, lexer_peek(l),
                                 "Array size must be a known compile-time constant integer");
                return NULL;
            }
        }

        if (lexer_next(l).kind != TOK_RBRACKET)
        {
            type_parse_error(ctx, lexer_peek(l), "Expected ']' in array type");
            return NULL;
        }

        dims[dims_count++] = size;
    }

    for (int i = dims_count - 1; i >= 0; i--)
    {
        if (dims[i] == SLICE_DIM)
        {
            t = instantiate_slice(ctx, t, lexer_peek(l));
            continue;
        }
        Type *arr = type_new(TYPE_ARRAY);
        arr->inner = t;
        arr->array_size = dims[i];
        if (dim_sizes[i])
        {
            if (!ctx->is_speculative)
            {
                wait_for_constant(ctx, dim_sizes[i], arr, NULL, dim_tokens[i], &dim_starts[i]);
            }
        }
        t = arr;
    }

    if (dims)
    {
        zfree(dims);
        zfree(dim_sizes);
        zfree(dim_tokens);
    }

    if (is_restrict)
    {
        t->is_restrict = 1;
    }
    if (is_const)
    {
        t->is_const = 1;
    }

    return t;
}

// The depth guard wraps the whole parse, so no return path can leave it raised: the
// language server keeps one parser context for a session and recovers from errors.
Type *parse_type_formal(ParserContext *ctx, Lexer *l)
{
    RECURSION_GUARD(ctx, l, type_new(TYPE_UNKNOWN));
    Type *t = parse_type_formal_impl(ctx, l);
    RECURSION_EXIT(ctx);
    return t;
}

Type *probe_type(ParserContext *ctx, Lexer *look)
{
    int saved = ctx->is_speculative;
    ctx->is_speculative = 1;
    Type *t = parse_type_formal(ctx, look);
    ctx->is_speculative = saved;
    return t;
}

// SPDX-License-Identifier: MIT

#include "parser.h"
#include "constants.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "ast/ast.h"
#include "utils/format_expr.h"
#include "plugins/plugin_manager.h"
#include "zen/zen_facts.h"
#include "zprep_plugin.h"
#include "analysis/move_check.h"

static void check_assignment_condition(ASTNode *cond)
{
    if (!cond)
    {
        return;
    }
    if (cond->kind == NODE_EXPR_BINARY)
    {
        if (cond->binary.op == OP_ASSIGN)
        {
            zwarn_at(cond->token, "Assignment in condition");
            fprintf(stderr, COLOR_CYAN "   = note: " COLOR_RESET "Did you mean '=='?\n");
        }
    }
}

ASTNode *parse_loop(ParserContext *ctx, Lexer *l)
{
    Token tk = lexer_next(l);
    ctx->cg.loop_depth++;
    ASTNode *b = parse_block(ctx, l);
    ctx->cg.loop_depth--;
    ASTNode *n = ast_create(NODE_LOOP);
    n->token = tk;
    n->loop_stmt.body = b;
    return n;
}

ASTNode *parse_if(ParserContext *ctx, Lexer *l)
{
    Token if_token = lexer_next(l);
    ASTNode *cond = parse_expression(ctx, l);
    check_assignment_condition(cond);

    ASTNode *then_b = NULL;
    if (lexer_peek(l).kind == TOK_LBRACE)
    {
        then_b = parse_block(ctx, l);
    }
    else
    {
        if (ctx->config->misra_mode)
        {
            zerror_at(lexer_peek(l), "MISRA Rule 15.6");
        }
        enter_scope(ctx);
        ASTNode *s = parse_statement(ctx, l);
        exit_scope(ctx);
        then_b = ast_create(NODE_BLOCK);
        then_b->block.statements = s;
    }

    ASTNode *else_b = NULL;
    skip_comments(l);
    if (lexer_peek(l).kind == TOK_IDENT && strncmp(lexer_peek(l).start, "else", 4) == 0)
    {
        lexer_next(l);
        if (lexer_peek(l).kind == TOK_IDENT && strncmp(lexer_peek(l).start, "if", 2) == 0)
        {
            else_b = parse_if(ctx, l);
        }
        else if (lexer_peek(l).kind == TOK_LBRACE)
        {
            else_b = parse_block(ctx, l);
        }
        else
        {
            if (ctx->config->misra_mode)
            {
                zerror_at(lexer_peek(l), "MISRA Rule 15.6");
            }
            enter_scope(ctx);
            ASTNode *s = parse_statement(ctx, l);
            exit_scope(ctx);
            else_b = ast_create(NODE_BLOCK);
            else_b->block.statements = s;
        }
    }
    ASTNode *n = ast_create(NODE_IF);
    n->token = if_token;
    n->if_stmt.condition = cond;
    n->if_stmt.then_body = then_b;
    n->if_stmt.else_body = else_b;
    return n;
}

ASTNode *parse_while(ParserContext *ctx, Lexer *l)
{
    Token tk = lexer_next(l);
    ctx->cg.loop_depth++;
    ASTNode *cond = parse_expression(ctx, l);
    check_assignment_condition(cond);
    if (!cond)
    {
        zpanic_at(lexer_peek(l), "Expected condition expression");
        return ast_create(NODE_BLOCK);
    }

    if (cond->kind == NODE_EXPR_LITERAL &&
        (cond->literal.kind == LITERAL_INT || cond->literal.kind == LITERAL_BOOL) &&
        cond->literal.int_val == 1)
    {
        if (ctx->hook_zen_trigger)
        {
            ctx->hook_zen_trigger(TRIGGER_WHILE_TRUE, cond->token, ctx->config);
        }
    }
    ASTNode *body;
    if (lexer_peek(l).kind == TOK_LBRACE)
    {
        body = parse_block(ctx, l);
    }
    else
    {
        if (ctx->config->misra_mode)
        {
            zerror_at(lexer_peek(l), "MISRA Rule 15.6: compound-statement body");
        }
        body = parse_statement(ctx, l);
    }
    ctx->cg.loop_depth--;
    ASTNode *n = ast_create(NODE_WHILE);
    n->token = tk;
    n->while_stmt.condition = cond;
    n->while_stmt.body = body;
    return n;
}

// The text of the token `t`.
static char *token_text(Token t)
{
    char *text = xmalloc((size_t)t.len + 1);
    strncpy(text, t.start, (size_t)t.len);
    text[t.len] = 0;
    return text;
}

// The body of a `for ... in`: a block, or a statement on its own (a MISRA error), which becomes
// one.
static ASTNode *parse_for_in_body(ParserContext *ctx, Lexer *l)
{
    if (lexer_peek(l).kind == TOK_LBRACE)
    {
        return parse_block(ctx, l);
    }
    if (ctx->config->misra_mode)
    {
        zerror_at(lexer_peek(l), "MISRA Rule 15.6: compound-statement body");
    }
    ASTNode *statement = parse_statement(ctx, l);
    if (statement && statement->kind != NODE_BLOCK)
    {
        ASTNode *block = ast_create(NODE_BLOCK);
        block->token = statement->token;
        block->block.statements = statement;
        return block;
    }
    return statement;
}

// `for x in a..b` (a range, `step s` after it), or `for x in items` and `for x in &items` over a
// collection; `for i, x in ...` also counts the turns in `i`. The parser only reads it: what
// `items` is, and how the loop walks it, is the typechecker's to tell (NODE_FOR_EACH), and the
// loop is written by lower.
ASTNode *parse_for(ParserContext *ctx, Lexer *l)
{
    Token for_token = lexer_next(l);
    ctx->cg.loop_depth++;

    if (lexer_peek(l).kind == TOK_IDENT)
    {
        Lexer saved_lexer = *l;
        Token var = lexer_next(l);

        char *index_name = NULL;
        Token index_tok = {0}; // `i` of `for i, x in ...`.
        if (lexer_peek(l).kind == TOK_COMMA)
        {
            lexer_next(l);
            index_tok = var;
            index_name = token_text(var);
            var = lexer_next(l);
        }

        Token in_tok = lexer_next(l);
        if (in_tok.kind == TOK_IDENT && in_tok.len == 2 && strncmp(in_tok.start, "in", 2) == 0)
        {
            char *var_name = token_text(var);
            ASTNode *start_expr = parse_expression(ctx, l);
            ZenTokenType next_tok = lexer_peek(l).kind;
            ASTNode *n;
            if (next_tok == TOK_DOTDOT || next_tok == TOK_DOTDOT_LT || next_tok == TOK_DOTDOT_EQ)
            {
                lexer_next(l);
                n = ast_create(NODE_FOR_RANGE);
                n->for_range.var_name = var_name;
                n->for_range.var_token = var;
                n->for_range.start = start_expr;
                n->for_range.end = parse_expression(ctx, l);
                n->for_range.is_inclusive = next_tok == TOK_DOTDOT_EQ;
                n->for_range.index_name = index_name;
                n->for_range.index_token = index_tok;
                // `step` and one operand: a value, or a negated one (`step -1`, the loop goes
                // down).
                if (lexer_peek(l).kind == TOK_IDENT && lexer_peek(l).len == 4 &&
                    strncmp(lexer_peek(l).start, "step", 4) == 0)
                {
                    lexer_next(l);
                    n->for_range.step = parse_expr_prec(ctx, l, PREC_UNARY);
                }
            }
            else
            {
                n = ast_create(NODE_FOR_EACH);
                n->for_each.var_name = var_name;
                n->for_each.var_token = var;
                n->for_each.index_name = index_name;
                n->for_each.index_token = index_tok;
                if (start_expr->kind == NODE_EXPR_UNARY && start_expr->unary.op == OP_ADDRESS)
                {
                    n->for_each.by_address = 1;
                    start_expr = start_expr->unary.operand;
                }
                n->for_each.iterable = start_expr;
            }
            n->token = for_token;

            // The names the loop declares: their types are the typechecker's to tell.
            enter_scope(ctx);
            add_symbol_with_token(
                ctx, var_name,
                n->kind == NODE_FOR_RANGE ? type_new(TYPE_I32) : type_new(TYPE_UNKNOWN), var, 0);
            if (index_name)
            {
                add_symbol_with_token(ctx, index_name, type_new(TYPE_I32), index_tok, 0);
            }
            ASTNode *body = parse_for_in_body(ctx, l);
            exit_scope(ctx);
            if (n->kind == NODE_FOR_RANGE)
            {
                n->for_range.body = body;
            }
            else
            {
                n->for_each.body = body;
            }
            ctx->cg.loop_depth--;
            return n;
        }
        *l = saved_lexer;
    }

    enter_scope(ctx);
    if (lexer_peek(l).kind == TOK_LPAREN)
    {
        lexer_next(l);
    }

    ASTNode *init = NULL;
    if (lexer_peek(l).kind != TOK_SEMICOLON)
    {
        if (lexer_peek(l).kind == TOK_IDENT && strncmp(lexer_peek(l).start, "let", 3) == 0)
        {
            init = parse_var_decl(ctx, l, 0);
        }
        else
        {
            init = parse_expression(ctx, l);
            if (lexer_peek(l).kind == TOK_SEMICOLON)
            {
                lexer_next(l);
            }
        }
    }
    else
    {
        lexer_next(l);
    }

    ASTNode *cond = NULL;
    if (lexer_peek(l).kind != TOK_SEMICOLON)
    {
        cond = parse_expression(ctx, l);
    }
    else
    {
        ASTNode *always = ast_create(NODE_EXPR_LITERAL);
        always->literal.kind = LITERAL_BOOL;
        always->literal.int_val = 1;
        always->type_info = type_new(TYPE_BOOL);
        always->token = for_token;
        cond = always;
    }
    if (lexer_peek(l).kind == TOK_SEMICOLON)
    {
        lexer_next(l);
    }

    ASTNode *step = NULL;
    if (lexer_peek(l).kind != TOK_RPAREN && lexer_peek(l).kind != TOK_LBRACE)
    {
        step = parse_expression(ctx, l);
    }

    if (lexer_peek(l).kind == TOK_RPAREN)
    {
        lexer_next(l);
    }

    ASTNode *body;
    if (lexer_peek(l).kind == TOK_LBRACE)
    {
        body = parse_block(ctx, l);
    }
    else
    {
        if (ctx->config->misra_mode)
        {
            zerror_at(lexer_peek(l), "MISRA Rule 15.6: compound-statement body");
        }
        body = parse_statement(ctx, l);
    }
    exit_scope(ctx);

    ASTNode *n = ast_create(NODE_FOR);
    n->token = for_token;
    n->for_stmt.init = init;
    n->for_stmt.condition = cond;
    n->for_stmt.step = step;
    n->for_stmt.body = body;
    ctx->cg.loop_depth--;
    return n;
}

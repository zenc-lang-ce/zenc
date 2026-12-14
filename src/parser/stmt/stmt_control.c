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

// The return type of `method` on the struct `t` is or points to; NULL if it has none.
static Type *method_return_type(ParserContext *ctx, Type *t, const char *method)
{
    while (t && t->kind == TYPE_POINTER)
    {
        t = t->inner;
    }
    if (!t || !t->name)
    {
        return NULL;
    }
    FuncSig *sig = find_func(ctx, mangle_method_symbol(type_def_name(t), NULL, method));
    return sig ? sig->ret_type : NULL;
}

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

// A node of kind `kind` at the token `at`.
static ASTNode *node_at(NodeType kind, Token at)
{
    ASTNode *node = ast_create(kind);
    node->token = at;
    return node;
}

// A reference to the variable `name`, of type `type`.
static ASTNode *variable_at(const char *name, Type *type, Token at)
{
    ASTNode *node = node_at(NODE_EXPR_VAR, at);
    node->var_ref.name = xstrdup(name);
    node->type_info = type;
    return node;
}

// The integer constant `value`.
static ASTNode *integer_at(unsigned long long value, Token at)
{
    ASTNode *node = node_at(NODE_EXPR_LITERAL, at);
    node->literal.kind = LITERAL_INT;
    node->literal.int_val = value;
    char digits[32];
    snprintf(digits, sizeof(digits), "%llu", value);
    node->literal.string_val = xstrdup(digits);
    return node;
}

// `let name: type = value;`
static ASTNode *declaration_at(const char *name, Type *type, ASTNode *value, Token at)
{
    ASTNode *node = node_at(NODE_VAR_DECL, at);
    node->var_decl.name = xstrdup(name);
    node->type_info = type;
    node->var_decl.type_info = type;
    node->var_decl.init_expr = value;
    return node;
}

// `target.field`.
static ASTNode *field_at(ASTNode *target, const char *field, Token at)
{
    ASTNode *node = node_at(NODE_EXPR_MEMBER, at);
    node->member.target = target;
    node->member.field = xstrdup(field);
    return node;
}

// `(type)value`.
static ASTNode *cast_at(ASTNode *value, Type *type, Token at)
{
    ASTNode *node = node_at(NODE_EXPR_CAST, at);
    node->cast.expr = value;
    node->type_info = type;
    return node;
}

// `for x in items { body }`, where `items` is an array or a slice, is a loop over the indices of
// its elements, in which `x` is the element (`let x = items[i];`), or its address with
// `for x in &items`; `for i, x in items` also binds the index. It needs nothing of the standard
// library, and an element that cannot be copied out of `items` is the error `let x = items[i];`
// gives. The names it declares are numbered, so a loop inside another hides none of the outer's.
static ASTNode *parse_for_over_elements(ParserContext *ctx, Lexer *l, Token var,
                                        const char *var_name, const char *index_name,
                                        Token index_tok, ASTNode *items, int by_address)
{
    Token at = items->token;
    Type *items_type = items->type_info;
    int is_array = items_type->kind == TYPE_ARRAY;
    Type *element = is_array ? items_type->inner : slice_element(items_type);
    Type *data_type = type_new_ptr(element);
    Type *usize = type_new(TYPE_USIZE);

    int id = ctx->cg.tmp_counter++;
    char data_name[48];
    char position_name[48];
    snprintf(data_name, sizeof(data_name), "__zc_for_data_%d", id);
    snprintf(position_name, sizeof(position_name), "__zc_for_i_%d", id);

    // What the loop reads: the address of the first element, and how many there are. A slice is
    // read once.
    ASTNode *slice_decl = NULL;
    ASTNode *data_value;
    ASTNode *count;
    if (is_array)
    {
        ASTNode *address = node_at(NODE_EXPR_UNARY, at);
        address->unary.op = OP_ADDRESS;
        address->unary.operand = items;
        data_value = cast_at(address, data_type, at);
        count = integer_at((unsigned long long)items_type->array_size, at);
    }
    else
    {
        char slice_name[48];
        snprintf(slice_name, sizeof(slice_name), "__zc_for_slice_%d", id);
        slice_decl = declaration_at(slice_name, items_type, items, at);
        data_value = field_at(variable_at(slice_name, items_type, at), "data", at);
        count = field_at(variable_at(slice_name, items_type, at), "len", at);
    }
    ASTNode *data_decl = declaration_at(data_name, data_type, data_value, at);

    // `let x = data[i];`, or `let x = &data[i];`.
    ASTNode *element_value = node_at(NODE_EXPR_INDEX, at);
    element_value->index.array = variable_at(data_name, data_type, at);
    element_value->index.index = variable_at(position_name, usize, at);
    element_value->index.index_count = 1;
    Type *var_type = element;
    if (by_address)
    {
        ASTNode *address = node_at(NODE_EXPR_UNARY, at);
        address->unary.op = OP_ADDRESS;
        address->unary.operand = element_value;
        element_value = address;
        var_type = data_type;
    }
    ASTNode *var_decl = declaration_at(var_name, var_type, element_value, var);

    ASTNode *index_decl = NULL;
    if (index_name)
    {
        Type *i32 = type_new(TYPE_I32);
        index_decl = declaration_at(
            index_name, i32, cast_at(variable_at(position_name, usize, at), i32, at), index_tok);
    }

    enter_scope(ctx);
    add_symbol_with_token(ctx, var_name, var_type, var, 0);
    if (index_name)
    {
        add_symbol_with_token(ctx, index_name, type_new(TYPE_I32), index_tok, 0);
    }
    ASTNode *body = parse_statement(ctx, l);
    if (body && body->kind != NODE_BLOCK)
    {
        ASTNode *block = node_at(NODE_BLOCK, body->token);
        block->block.statements = body;
        body = block;
    }
    exit_scope(ctx);

    ASTNode *loop_body = node_at(NODE_BLOCK, at);
    var_decl->next = body;
    if (index_decl)
    {
        index_decl->next = var_decl;
        loop_body->block.statements = index_decl;
    }
    else
    {
        loop_body->block.statements = var_decl;
    }

    ASTNode *below = node_at(NODE_EXPR_BINARY, at);
    below->binary.op = OP_LT;
    below->binary.left = variable_at(position_name, usize, at);
    below->binary.right = count;
    ASTNode *advance = node_at(NODE_EXPR_UNARY, at);
    advance->unary.op = OP_PRE_INC;
    advance->unary.operand = variable_at(position_name, usize, at);

    ASTNode *loop = node_at(NODE_FOR, at);
    loop->for_stmt.init = declaration_at(position_name, usize, integer_at(0, at), at);
    loop->for_stmt.condition = below;
    loop->for_stmt.step = advance;
    loop->for_stmt.body = loop_body;

    ASTNode *outer = node_at(NODE_BLOCK, at);
    data_decl->next = loop;
    if (slice_decl)
    {
        slice_decl->next = data_decl;
        outer->block.statements = slice_decl;
    }
    else
    {
        outer->block.statements = data_decl;
    }
    return outer;
}

ASTNode *parse_for(ParserContext *ctx, Lexer *l)
{
    Token for_token = lexer_next(l);
    ctx->cg.loop_depth++;

    if (lexer_peek(l).kind == TOK_IDENT)
    {
        Lexer saved_lexer = *l;
        Token var = lexer_next(l);

        char *enum_idx_name = NULL;
        Token val_tok = {0};
        Token index_tok = {0}; // `i` of `for i, x in ...`.
        if (lexer_peek(l).kind == TOK_COMMA)
        {
            lexer_next(l);
            val_tok = lexer_next(l);
            enum_idx_name = xmalloc(var.len + 1);
            strncpy(enum_idx_name, var.start, var.len);
            enum_idx_name[var.len] = 0;
            index_tok = var;
            var = val_tok;
        }

        Token in_tok = lexer_next(l);

        if (in_tok.kind == TOK_IDENT && strncmp(in_tok.start, "in", 2) == 0)
        {
            ASTNode *start_expr = parse_expression(ctx, l);
            Token tk = lexer_peek(l);
            ZenTokenType next_tok = tk.kind;
            if (next_tok == TOK_DOTDOT || next_tok == TOK_DOTDOT_LT || next_tok == TOK_DOTDOT_EQ)
            {
                int is_inclusive = 0;
                if (next_tok == TOK_DOTDOT || next_tok == TOK_DOTDOT_LT)
                {
                    lexer_next(l);
                }
                else if (next_tok == TOK_DOTDOT_EQ)
                {
                    is_inclusive = 1;
                    lexer_next(l);
                }

                if (1)
                {
                    ASTNode *end_expr = parse_expression(ctx, l);

                    ASTNode *n = ast_create(NODE_FOR_RANGE);
                    n->token = for_token;
                    n->for_range.var_name = xmalloc(var.len + 1);
                    strncpy(n->for_range.var_name, var.start, var.len);
                    n->for_range.var_name[var.len] = 0;
                    n->for_range.var_token = var;
                    n->for_range.start = start_expr;
                    n->for_range.end = end_expr;
                    n->for_range.is_inclusive = is_inclusive;

                    // `step` and one operand: a value, or a negated one (`step -1`, the loop
                    // goes down).
                    if (lexer_peek(l).kind == TOK_IDENT &&
                        strncmp(lexer_peek(l).start, "step", 4) == 0)
                    {
                        lexer_next(l);
                        n->for_range.step = parse_expr_prec(ctx, l, PREC_UNARY);
                    }

                    enter_scope(ctx);
                    add_symbol_with_token(ctx, n->for_range.var_name, type_new(TYPE_I32), var, 0);
                    if (enum_idx_name)
                    {
                        add_symbol_with_token(ctx, enum_idx_name, type_new(TYPE_I32), index_tok, 0);
                    }

                    ASTNode *user_body = NULL;
                    if (lexer_peek(l).kind == TOK_LBRACE)
                    {
                        user_body = parse_block(ctx, l);
                    }
                    else
                    {
                        if (ctx->config->misra_mode)
                        {
                            zerror_at(lexer_peek(l), "MISRA Rule 15.6: compound-statement body");
                        }
                        user_body = parse_statement(ctx, l);
                    }
                    exit_scope(ctx);

                    if (enum_idx_name)
                    {
                        ASTNode *idx_decl = ast_create(NODE_VAR_DECL);
                        idx_decl->token = tk;
                        idx_decl->var_decl.name = xstrdup("__zc_enum_idx");
                        idx_decl->type_info = type_new(TYPE_I32);
                        idx_decl->var_decl.type_info = idx_decl->type_info;
                        ASTNode *zero_lit = ast_create(NODE_EXPR_LITERAL);
                        zero_lit->literal.kind = LITERAL_INT;
                        zero_lit->literal.int_val = 0;
                        zero_lit->literal.string_val = xstrdup("0");
                        idx_decl->var_decl.init_expr = zero_lit;

                        ASTNode *idx_bind = ast_create(NODE_VAR_DECL);
                        idx_bind->token = index_tok;
                        idx_bind->var_decl.name = enum_idx_name;
                        idx_bind->type_info = type_new(TYPE_I32);
                        idx_bind->var_decl.type_info = idx_bind->type_info;
                        ASTNode *idx_ref = ast_create(NODE_EXPR_VAR);
                        idx_ref->var_ref.name = xstrdup("__zc_enum_idx");
                        idx_bind->var_decl.init_expr = idx_ref;

                        ASTNode *idx_inc = ast_create(NODE_EXPR_UNARY);
                        idx_inc->unary.op = OP_PRE_INC;
                        ASTNode *idx_ref2 = ast_create(NODE_EXPR_VAR);
                        idx_ref2->var_ref.name = xstrdup("__zc_enum_idx");
                        idx_inc->unary.operand = idx_ref2;

                        ASTNode *new_body = ast_create(NODE_BLOCK);
                        idx_bind->next = user_body;
                        if (user_body && user_body->kind == NODE_BLOCK)
                        {
                            ASTNode *last = user_body->block.statements;
                            if (last)
                            {
                                while (last->next)
                                {
                                    last = last->next;
                                }
                                last->next = idx_inc;
                            }
                            idx_bind->next = user_body->block.statements;
                            user_body->block.statements = idx_bind;
                            new_body = user_body;
                        }
                        else
                        {
                            if (user_body)
                            {
                                user_body->next = idx_inc;
                            }
                            idx_bind->next = user_body;
                            new_body->block.statements = idx_bind;
                        }

                        n->for_range.body = new_body;

                        ASTNode *outer = ast_create(NODE_BLOCK);
                        idx_decl->next = n;
                        outer->block.statements = idx_decl;
                        ctx->cg.loop_depth--;
                        return outer;
                    }
                    else
                    {
                        n->for_range.body = user_body;
                        ctx->cg.loop_depth--;
                        return n;
                    }
                }
            }
            else
            {
                char *var_name = xmalloc(var.len + 1);
                strncpy(var_name, var.start, var.len);
                var_name[var.len] = 0;

                ASTNode *obj_expr = start_expr;
                char *iter_method = "iterator";

                if (obj_expr->kind == NODE_EXPR_UNARY && obj_expr->unary.op == OP_ADDRESS)
                {
                    obj_expr = obj_expr->unary.operand;
                    iter_method = "iter_ref";
                }

                if ((obj_expr->type_info && obj_expr->type_info->kind == TYPE_ARRAY &&
                     obj_expr->type_info->array_size > 0) ||
                    slice_element(obj_expr->type_info))
                {
                    ASTNode *loop =
                        parse_for_over_elements(ctx, l, var, var_name, enum_idx_name, index_tok,
                                                obj_expr, strcmp(iter_method, "iter_ref") == 0);
                    ctx->cg.loop_depth--;
                    return loop;
                }

                ASTNode *it_decl = ast_create(NODE_VAR_DECL);
                it_decl->token = tk;
                it_decl->var_decl.name = xstrdup("__it");

                ASTNode *call_iter = ast_create(NODE_EXPR_CALL);
                ASTNode *memb_iter = ast_create(NODE_EXPR_MEMBER);
                memb_iter->member.target = obj_expr;
                memb_iter->member.field = xstrdup(iter_method);
                memb_iter->token = tk;
                call_iter->token = tk;
                call_iter->call.callee = memb_iter;
                call_iter->call.args = NULL;
                call_iter->call.count = 0;

                it_decl->var_decl.init_expr = call_iter;

                ASTNode *while_loop = ast_create(NODE_FOR);
                ASTNode *true_lit = ast_create(NODE_EXPR_LITERAL);
                true_lit->literal.kind = LITERAL_INT;
                true_lit->literal.int_val = 1;
                true_lit->literal.string_val = xstrdup("1");
                true_lit->token = tk;
                while_loop->token = tk;
                while_loop->for_stmt.condition = true_lit;

                ASTNode *loop_body = ast_create(NODE_BLOCK);
                loop_body->token = tk;
                ASTNode *stmts_head = NULL;
                ASTNode *stmts_tail = NULL;

#define APPEND_STMT(node)                                                                          \
    if (!stmts_head)                                                                               \
    {                                                                                              \
        stmts_head = node;                                                                         \
        stmts_tail = node;                                                                         \
    }                                                                                              \
    else                                                                                           \
    {                                                                                              \
        stmts_tail->next = node;                                                                   \
        stmts_tail = node;                                                                         \
    }

                // The types of the loop's variables follow the iteration protocol: `iterator()`
                // (or `iter_ref()`), then `next()` on it, then `unwrap()` on what that gives.
                Type *iter_type = method_return_type(ctx, obj_expr->type_info, iter_method);
                Type *option_type = method_return_type(ctx, iter_type, "next");
                Type *elem_type = method_return_type(ctx, option_type, "unwrap");

                ASTNode *opt_decl = ast_create(NODE_VAR_DECL);
                opt_decl->token = tk;
                opt_decl->var_decl.name = xstrdup("__opt");

                ASTNode *call_next = ast_create(NODE_EXPR_CALL);
                ASTNode *memb_next = ast_create(NODE_EXPR_MEMBER);
                ASTNode *it_ref = ast_create(NODE_EXPR_VAR);
                it_ref->var_ref.name = xstrdup("__it");
                it_ref->type_info = iter_type;
                memb_next->member.target = it_ref;
                memb_next->member.field = xstrdup("next");
                memb_next->token = tk;
                call_next->token = tk;
                call_next->call.callee = memb_next;

                opt_decl->var_decl.init_expr = call_next;
                APPEND_STMT(opt_decl);

                ASTNode *call_is_none = ast_create(NODE_EXPR_CALL);
                ASTNode *memb_is_none = ast_create(NODE_EXPR_MEMBER);
                ASTNode *opt_ref1 = ast_create(NODE_EXPR_VAR);
                opt_ref1->var_ref.name = xstrdup("__opt");
                opt_ref1->type_info = option_type;
                memb_is_none->member.target = opt_ref1;
                memb_is_none->member.field = xstrdup("is_none");
                memb_is_none->token = tk;
                call_is_none->token = tk;
                call_is_none->call.callee = memb_is_none;
                call_is_none->call.args = NULL;
                call_is_none->call.count = 0;

                ASTNode *if_break = ast_create(NODE_IF);
                if_break->token = tk;
                if_break->if_stmt.condition = call_is_none;

                ASTNode *break_blk = ast_create(NODE_BLOCK);
                break_blk->block.statements = ast_create(NODE_BREAK);
                break_blk->block.statements->token = tk;

                if_break->if_stmt.then_body = break_blk;
                if_break->if_stmt.else_body = NULL;
                APPEND_STMT(if_break);

                ASTNode *user_var_decl = ast_create(NODE_VAR_DECL);
                user_var_decl->token = var;
                user_var_decl->var_decl.name = var_name;
                user_var_decl->type_info = elem_type;
                user_var_decl->var_decl.type_info = elem_type;

                ASTNode *call_unwrap = ast_create(NODE_EXPR_CALL);
                ASTNode *memb_unwrap = ast_create(NODE_EXPR_MEMBER);
                ASTNode *opt_ref2 = ast_create(NODE_EXPR_VAR);
                opt_ref2->var_ref.name = xstrdup("__opt");
                opt_ref2->type_info = option_type;
                memb_unwrap->member.target = opt_ref2;
                memb_unwrap->member.field = xstrdup("unwrap");
                memb_unwrap->token = tk;
                call_unwrap->token = tk;
                call_unwrap->call.callee = memb_unwrap;
                call_unwrap->call.args = NULL;
                call_unwrap->call.count = 0;

                user_var_decl->var_decl.init_expr = call_unwrap;

                if (enum_idx_name)
                {
                    ASTNode *idx_bind = ast_create(NODE_VAR_DECL);
                    idx_bind->token = index_tok;
                    idx_bind->var_decl.name = enum_idx_name;
                    idx_bind->type_info = type_new(TYPE_I32);
                    idx_bind->var_decl.type_info = idx_bind->type_info;
                    ASTNode *idx_ref = ast_create(NODE_EXPR_VAR);
                    idx_ref->var_ref.name = xstrdup("__zc_enum_idx");
                    idx_bind->var_decl.init_expr = idx_ref;
                    APPEND_STMT(idx_bind);
                }

                APPEND_STMT(user_var_decl);

                enter_scope(ctx);
                add_symbol_with_token(ctx, var_name, elem_type, var, 0);
                if (enum_idx_name)
                {
                    add_symbol_with_token(ctx, enum_idx_name, type_new(TYPE_I32), index_tok, 0);
                }

                ASTNode *stmt = parse_statement(ctx, l);
                ASTNode *user_body_node = stmt;
                if (stmt && stmt->kind != NODE_BLOCK)
                {
                    ASTNode *blk = ast_create(NODE_BLOCK);
                    blk->block.statements = stmt;
                    user_body_node = blk;
                }
                exit_scope(ctx);

                APPEND_STMT(user_body_node);

                if (enum_idx_name)
                {
                    ASTNode *idx_inc = ast_create(NODE_EXPR_UNARY);
                    idx_inc->unary.op = OP_PRE_INC;
                    ASTNode *idx_ref3 = ast_create(NODE_EXPR_VAR);
                    idx_ref3->var_ref.name = xstrdup("__zc_enum_idx");
                    idx_inc->unary.operand = idx_ref3;
                    while_loop->for_stmt.step = idx_inc;
                }

                loop_body->block.statements = stmts_head;
                while_loop->for_stmt.body = loop_body;

                ASTNode *outer_block = ast_create(NODE_BLOCK);

                ASTNode *enum_idx_decl_node = NULL;
                if (enum_idx_name)
                {
                    enum_idx_decl_node = ast_create(NODE_VAR_DECL);
                    enum_idx_decl_node->token = tk;
                    enum_idx_decl_node->var_decl.name = xstrdup("__zc_enum_idx");
                    enum_idx_decl_node->type_info = type_new(TYPE_I32);
                    enum_idx_decl_node->var_decl.type_info = enum_idx_decl_node->type_info;
                    ASTNode *zero_lit = ast_create(NODE_EXPR_LITERAL);
                    zero_lit->literal.kind = LITERAL_INT;
                    zero_lit->literal.int_val = 0;
                    zero_lit->literal.string_val = xstrdup("0");
                    enum_idx_decl_node->var_decl.init_expr = zero_lit;
                }

                if (enum_idx_decl_node)
                {
                    enum_idx_decl_node->next = it_decl;
                    it_decl->next = while_loop;
                    outer_block->block.statements = enum_idx_decl_node;
                }
                else
                {
                    it_decl->next = while_loop;
                    outer_block->block.statements = it_decl;
                }

                ctx->cg.loop_depth--;
                return outer_block;
            }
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

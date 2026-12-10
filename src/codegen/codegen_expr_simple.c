// SPDX-License-Identifier: MIT
#include "../parser/parser.h"

#include "codegen.h"
#include "zprep.h"
#include "../constants.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../plugins/plugin_manager.h"
#include "ast.h"
#include "zprep_plugin.h"
#include "codegen_internal.h"

void handle_expr_sizeof(ParserContext *ctx, ASTNode *node)
{
    if (node->size_of.target_type_info)
    {
        char *mapped = c_type_spelling(ctx, node->size_of.target_type_info);
        EMIT(ctx, "sizeof(%s)", mapped);
        zfree(mapped);
    }
    else
    {
        EMIT(ctx, "sizeof(");
        codegen_expression(ctx, node->size_of.expr);
        EMIT(ctx, ")");
    }
}

void handle_typeof(ParserContext *ctx, ASTNode *node)
{
    if (node->size_of.target_type_info)
    {
        char *mapped = c_type_spelling(ctx, node->size_of.target_type_info);
        EMIT(ctx, "typeof(%s)", mapped);
        zfree(mapped);
    }
    else
    {
        EMIT(ctx, "typeof(");
        codegen_expression(ctx, node->size_of.expr);
        EMIT(ctx, ")");
    }
}

void handle_expr_unary(ParserContext *ctx, ASTNode *node)
{
    if (node->unary.temp_id > 0)
    {
        // A temporary that the enclosing call materialised (see handle_expr_call).
        EMIT(ctx, "(&_z_temp_%d)", node->unary.temp_id - 1);
    }
    else if (node->unary.op == OP_ADDRESS_RVALUE)
    {
        emit_rvalue_address(ctx, node->unary.operand);
    }
    else if (node->unary.op == OP_POST_INC)
    {
        EMIT(ctx, "(");
        codegen_expression(ctx, node->unary.operand);
        EMIT(ctx, "++)");
    }
    else if (node->unary.op == OP_POST_DEC)
    {
        EMIT(ctx, "(");
        codegen_expression(ctx, node->unary.operand);
        EMIT(ctx, "--)");
    }
    else
    {
        EMIT(ctx, "(%s", operator_spelling(node->unary.op));
        codegen_expression(ctx, node->unary.operand);
        EMIT(ctx, ")");
    }
}

static void emit_brace_list(ParserContext *ctx, ASTNode *node);

void emit_member(ParserContext *ctx, ASTNode *value)
{
    if (value->kind == NODE_EXPR_ARRAY_LITERAL)
    {
        emit_brace_list(ctx, value);
    }
    else
    {
        codegen_expression_with_move(ctx, value);
    }
}

// The brace list of an array literal, as C writes it to initialize an array.
static void emit_brace_list(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "{");
    ASTNode *elem = node->array_literal.elements;
    int first_arr = 1;
    while (elem)
    {
        if (!first_arr)
        {
            EMIT(ctx, ", ");
        }
        emit_member(ctx, elem);
        elem = elem->next;
        first_arr = 0;
    }
    EMIT(ctx, "}");
}

void emit_initializer(ParserContext *ctx, ASTNode *value)
{
    if (value->kind == NODE_EXPR_ARRAY_LITERAL)
    {
        emit_brace_list(ctx, value);
    }
    else
    {
        codegen_expression(ctx, value);
    }
}

// An array literal as an expression: an argument, a ternary's branch, what an index applies to.
// C writes a brace list only to initialize a declaration (emit_initializer), so here the
// elements go in an array of their own, which lives as long as the enclosing block in C (a
// compound literal) and until the end of the full expression in C++ (_z_rval).
void handle_expr_array_literal(ParserContext *ctx, ASTNode *node)
{
    Type *type = resolve_alias(node->type_info);
    Type *elem = type ? type->inner : NULL;
    if (!elem || !has_c_spelling(elem))
    {
        emit_brace_list(ctx, node);
        return;
    }
    if (ctx->config->use_cpp)
    {
        char *array = c_declaration(ctx, type, "");
        EMIT(ctx, "(*_z_rval<%s>(", array);
        emit_brace_list(ctx, node);
        EMIT(ctx, "))");
        zfree(array);
        return;
    }
    // `int32_t[]`: C counts the elements itself. In parentheses, so that the commas of the
    // elements do not split the argument of a macro.
    char *array = c_declaration(ctx, elem, "[]");
    EMIT(ctx, "((%s)", array);
    emit_brace_list(ctx, node);
    EMIT(ctx, ")");
    zfree(array);
}

void handle_expr_tuple_literal(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "(%s){", c_type_spelling(ctx, node->type_info));
    ASTNode *tup_elem = node->tuple_literal.elements;
    int first_tup = 1;
    while (tup_elem)
    {
        if (!first_tup)
        {
            EMIT(ctx, ", ");
        }
        emit_member(ctx, tup_elem);
        tup_elem = tup_elem->next;
        first_tup = 0;
    }
    EMIT(ctx, "}");
}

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
    if (value->kind == NODE_EXPR_ARRAY_LITERAL && is_array_initializer(value))
    {
        emit_brace_list(ctx, value);
    }
    else
    {
        codegen_expression_with_move(ctx, value);
    }
}

// A member of a brace list that is an array to copy: zeros, until the copy.
static void emit_member_to_copy(ParserContext *ctx)
{
    EMIT(ctx, ctx->config->use_cpp ? "{}" : "{0}");
}

// The brace list of an array literal, as C writes it to initialize an array.
static void emit_brace_list(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "{");
    Type *type = resolve_alias(node->type_info);
    ASTNode *elem = node->array_literal.elements;
    int first_arr = 1;
    while (elem)
    {
        if (!first_arr)
        {
            EMIT(ctx, ", ");
        }
        if (type && copies_array(type->inner, elem))
        {
            emit_member_to_copy(ctx);
        }
        else
        {
            emit_member(ctx, elem);
        }
        elem = elem->next;
        first_arr = 0;
    }
    EMIT(ctx, "}");
}

void emit_initializer(ParserContext *ctx, ASTNode *value)
{
    if (value->kind == NODE_EXPR_ARRAY_LITERAL && is_array_initializer(value))
    {
        emit_brace_list(ctx, value);
    }
    else
    {
        codegen_expression(ctx, value);
    }
}

// An array literal with elements that are arrays to copy, as an expression. The array is made
// with zeros in their place, and each memcpy stores one and gives back the array, as a pointer to
// its first element:
//   (*(int32_t (*)[2][2])((int32_t (*)[2])memcpy((int32_t[2][2]){{0}, {3, 4}} + 0, a, size) - 0))
static void emit_array_with_copies(ParserContext *ctx, ASTNode *node, Type *type)
{
    char *whole = c_declaration(ctx, type_new_ptr(type), "");
    char *first = c_declaration(ctx, type_new_ptr(type->inner), "");
    char *array = c_declaration(ctx, type, "");
    char *size = c_declaration(ctx, type->inner, "");
    EMIT(ctx, "(*(%s)", whole);
    for (ASTNode *elem = node->array_literal.elements; elem; elem = elem->next)
    {
        if (copies_array(type->inner, elem))
        {
            EMIT(ctx, "((%s)memcpy(", first);
        }
    }
    EMIT(ctx, ctx->config->use_cpp ? "(*_z_rval<%s>(" : "((%s)", array);
    emit_brace_list(ctx, node);
    EMIT(ctx, ctx->config->use_cpp ? "))" : ")");
    int index = 0;
    for (ASTNode *elem = node->array_literal.elements; elem; elem = elem->next, index++)
    {
        if (copies_array(type->inner, elem))
        {
            EMIT(ctx, " + %d, ", index);
            emit_array_value(ctx, elem);
            EMIT(ctx, ", sizeof(%s)) - %d)", size, index);
        }
    }
    EMIT(ctx, ")");
    zfree(whole);
    zfree(first);
    zfree(array);
    zfree(size);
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
    if (!is_array_initializer(node))
    {
        emit_array_with_copies(ctx, node, type);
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

// Whether the value `index` of a tuple of type `type` is an array to copy.
static int tuple_copies_array(Type *type, int index, ASTNode *value)
{
    return type && type->kind == TYPE_TUPLE && index < type->count &&
           copies_array(type->args[index], value);
}

void emit_tuple(ParserContext *ctx, Type *type, ASTNode *elements)
{
    Type *tuple = resolve_alias(type);
    int copies = 0;
    int index = 0;
    for (ASTNode *elem = elements; elem; elem = elem->next)
    {
        copies |= tuple_copies_array(tuple, index++, elem);
    }
    EMIT(ctx, copies ? "({ %s _z_made = {" : "(%s){", c_type_spelling(ctx, type));
    index = 0;
    for (ASTNode *elem = elements; elem; elem = elem->next, index++)
    {
        if (index > 0)
        {
            EMIT(ctx, ", ");
        }
        if (tuple_copies_array(tuple, index, elem))
        {
            emit_member_to_copy(ctx);
        }
        else
        {
            emit_member(ctx, elem);
        }
    }
    EMIT(ctx, "}");
    if (!copies)
    {
        return;
    }
    index = 0;
    for (ASTNode *elem = elements; elem; elem = elem->next, index++)
    {
        if (tuple_copies_array(tuple, index, elem))
        {
            EMIT(ctx, "; memcpy(_z_made.v%d, ", index);
            emit_array_value(ctx, elem);
            EMIT(ctx, ", sizeof(_z_made.v%d))", index);
        }
    }
    EMIT(ctx, "; _z_made; })");
}

void handle_expr_tuple_literal(ParserContext *ctx, ASTNode *node)
{
    emit_tuple(ctx, node->type_info, node->tuple_literal.elements);
}

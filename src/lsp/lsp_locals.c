// SPDX-License-Identifier: MIT
#include "lsp_locals.h"
#include "analysis/typecheck.h"
#include <string.h>

Type *lsp_loop_variable_type(ParserContext *ctx, ASTNode *loop)
{
    if (loop->for_each.walk.element_type || !ctx || !loop->for_each.iterable)
    {
        return loop->for_each.walk.element_type;
    }
    MissingMethod missing;
    return for_each_walk(ctx, loop->for_each.iterable->type_info, loop->for_each.by_address,
                         &missing)
        .element_type;
}

static LSPLocal local_of(const char *name, Type *type, Token token)
{
    LSPLocal local = {name, type, token, 0};
    return local;
}

// The locals the statement `node` declares, into `out`, in source order; returns how many. Without
// `ctx`, the variable of a `for x in items` has a type only after the check.
static int declared_locals(ParserContext *ctx, ASTNode *node, LSPLocal out[2])
{
    switch (node->kind)
    {
    case NODE_VAR_DECL:
    case NODE_CONST:
        if (!node->var_decl.name)
        {
            return 0;
        }
        out[0] = local_of(node->var_decl.name,
                          node->var_decl.type_info ? node->var_decl.type_info : node->type_info,
                          node->token);
        out[0].is_constant = node->kind == NODE_CONST;
        return 1;
    case NODE_FOR_RANGE:
    {
        // The variable has the type of the start, as the typechecker declares it.
        int count = 0;
        if (node->for_range.index_name)
        {
            out[count++] = local_of(node->for_range.index_name, type_new(TYPE_I32),
                                    node->for_range.index_token);
        }
        Type *start = node->for_range.start ? node->for_range.start->type_info : NULL;
        out[count++] =
            local_of(node->for_range.var_name, type_is_known(start) ? start : type_new(TYPE_I32),
                     node->for_range.var_token);
        return count;
    }
    case NODE_FOR_EACH:
    {
        int count = 0;
        if (node->for_each.index_name)
        {
            out[count++] =
                local_of(node->for_each.index_name, type_new(TYPE_I32), node->for_each.index_token);
        }
        out[count++] = local_of(node->for_each.var_name, lsp_loop_variable_type(ctx, node),
                                node->for_each.var_token);
        return count;
    }
    default:
        return 0;
    }
}

// The first local called `name` in the list starting at `node`, children included, in source
// order, into `*out`.
static int find_local(ParserContext *ctx, ASTNode *node, const char *name, LSPLocal *out)
{
    for (; node; node = node->next)
    {
        LSPLocal declared[2];
        int count = declared_locals(ctx, node, declared);
        for (int i = 0; i < count; i++)
        {
            if (declared[i].name && strcmp(declared[i].name, name) == 0)
            {
                *out = declared[i];
                return 1;
            }
        }

        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            if (find_local(ctx, *children.slots[i], name, out))
            {
                return 1;
            }
        }
    }
    return 0;
}

int lsp_find_local(ParserContext *ctx, ASTNode *func, const char *name, LSPLocal *out)
{
    if (!func || !func->func.body)
    {
        return 0;
    }

    // Also check params!
    if (func->func.param_names && func->func.arg_types)
    {
        for (int i = 0; i < func->func.count; i++)
        {
            if (strcmp(func->func.param_names[i], name) == 0)
            {
                return 0; // Args handled by the caller's symbol resolution path
            }
        }
    }

    return find_local(ctx, func->func.body, name, out);
}

// Every loop statement, where break and continue make sense.
static int is_loop(NodeType kind)
{
    return kind == NODE_WHILE || kind == NODE_FOR || kind == NODE_FOR_RANGE ||
           kind == NODE_FOR_EACH || kind == NODE_LOOP;
}

static int has_loop_before(ASTNode *node, int line)
{
    for (; node; node = node->next)
    {
        // Approximate line check (Zen C AST stores line numbers in tokens)
        if (node->token.line > 0 && node->token.line <= line && is_loop(node->kind))
        {
            return 1;
        }

        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            if (has_loop_before(*children.slots[i], line))
            {
                return 1;
            }
        }
    }
    return 0;
}

int lsp_has_loop_before(ASTNode *func, int line)
{
    return func && has_loop_before(func->func.body, line);
}

static void for_each_local(ASTNode *node, int line,
                           void (*found)(const LSPLocal *local, void *data), void *data)
{
    for (; node; node = node->next)
    {
        LSPLocal declared[2];
        int count = declared_locals(NULL, node, declared);
        for (int i = 0; i < count; i++)
        {
            if (declared[i].name && declared[i].token.line > 0 &&
                declared[i].token.line - 1 <= line)
            {
                found(&declared[i], data);
            }
        }
        if (node->kind == NODE_LAMBDA)
        {
            continue;
        }
        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            for_each_local(*children.slots[i], line, found, data);
        }
    }
}

void lsp_for_each_local(ASTNode *func, int line, void (*found)(const LSPLocal *local, void *data),
                        void *data)
{
    if (func && func->kind == NODE_FUNCTION)
    {
        for_each_local(func->func.body, line, found, data);
    }
}

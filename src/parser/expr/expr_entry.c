// SPDX-License-Identifier: MIT
#include "parser.h"
#include "constants.h"
#include "expr_internal.h"
#include "ast/ast.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// A whole expression, which ends at a ternary's `:` (`in_then`) or does not: one inside brackets,
// an argument, a statement.
static ASTNode *parse_whole_expression(ParserContext *ctx, Lexer *l, int in_then)
{
    int saved = ctx->in_ternary_then;
    ctx->in_ternary_then = in_then;
    ASTNode *n = parse_expr_prec(ctx, l, PREC_NONE);
    ctx->in_ternary_then = saved;
    // Return a safe sentinel instead of NULL — eliminates null-deref crashes
    // across all ~150 call sites without needing individual NULL checks.
    if (!n)
    {
        n = ast_create(NODE_ERRONEOUS);
        n->token = lexer_peek(l);
    }
    return n;
}

ASTNode *parse_expression(ParserContext *ctx, Lexer *l)
{
    return parse_whole_expression(ctx, l, 0);
}

ASTNode *parse_ternary_then(ParserContext *ctx, Lexer *l)
{
    return parse_whole_expression(ctx, l, 1);
}

ASTNode *parse_constant_expression(ParserContext *ctx, Lexer *l)
{
    int saved = ctx->in_constant_expression;
    ctx->in_constant_expression = 1;
    ASTNode *n = parse_expression(ctx, l);
    ctx->in_constant_expression = saved;
    return n;
}

// The binary operator `t` writes, or OP_NONE. The lexer gives some operators a kind of their own
// (`<`, `??`, `|>`, `and`); the others are TOK_OP, told apart by their text.
OperatorKind binary_operator_of_token(Token t)
{
    switch (t.kind)
    {
    case TOK_LANGLE:
        return OP_LT;
    case TOK_RANGLE:
        return OP_GT;
    case TOK_AND:
        return OP_AND;
    case TOK_OR:
        return OP_OR;
    case TOK_QQ:
        return OP_COALESCE;
    case TOK_QQ_EQ:
        return OP_COALESCE_ASSIGN;
    case TOK_PIPE:
        return OP_PIPE;
    case TOK_OP:
        return binary_operator_from_text(t.start, t.len);
    default:
        return OP_NONE;
    }
}

Precedence get_token_precedence(Token t)
{
    if (t.kind == TOK_INT || t.kind == TOK_FLOAT || t.kind == TOK_STRING || t.kind == TOK_IDENT ||
        t.kind == TOK_FSTRING)
    {
        return PREC_NONE;
    }

    if (t.kind == TOK_QUESTION)
    {
        return PREC_CALL;
    }

    if (t.kind == TOK_ARROW)
    {
        return PREC_CALL;
    }

    if (t.kind == TOK_Q_DOT)
    {
        return PREC_CALL;
    }

    OperatorKind op = binary_operator_of_token(t);
    if (op != OP_NONE)
    {
        return (Precedence)operator_info(op)->precedence;
    }

    if ((t.kind == TOK_OP && is_token(t, ".")) || t.kind == TOK_LBRACKET || t.kind == TOK_LPAREN)
    {
        return PREC_CALL;
    }

    return PREC_NONE;
}

// Helper to check if a variable name is in a list.
static int is_in_list(const char *name, char **list, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (0 == strcmp(name, list[i]))
        {
            return 1;
        }
    }
    return 0;
}

// Appends a copy of `name` to the list.
static void add_name(char ***list, int *count, const char *name)
{
    *list = xrealloc(*list, sizeof(char *) * (size_t)(*count + 1));
    (*list)[*count] = xstrdup(name);
    (*count)++;
}

// Recursively find all variable references in an expression/statement.
void find_var_refs(ASTNode *node, char ***refs, int *ref_count)
{
    if (!node)
    {
        return;
    }

    if (node->kind == NODE_EXPR_VAR)
    {
        add_name(refs, ref_count, node->var_ref.name);
    }

    // The expressions of an f-string are not children (ast_children() leaves them out).
    if (node->kind == NODE_EXPR_FSTRING)
    {
        ASTNode *part = node->fstring.parts;
        while (part)
        {
            find_var_refs(part->fstring_part.expr, refs, ref_count);
            part = part->next;
        }
        return;
    }

    // A nested lambda was analyzed when it was parsed: from outside it needs what it
    // captures, not the names in its body (its own parameters among them).
    if (node->kind == NODE_LAMBDA)
    {
        for (int i = 0; i < node->lambda.capture_count; i++)
        {
            add_name(refs, ref_count, node->lambda.captured_vars[i]);
        }
        return;
    }

    // A comptime block runs while compiling: the names in it (yield among them) are not
    // variables the lambda uses at run time.
    if (node->kind == NODE_COMPTIME)
    {
        return;
    }

    ASTChildren children = ast_children(node);
    for (int i = 0; i < children.count; i++)
    {
        for (ASTNode *child = *children.slots[i]; child; child = child->next)
        {
            find_var_refs(child, refs, ref_count);
        }
    }
}

// Helper to find variable declarations in a subtree
static void find_declared_vars(ASTNode *node, char ***decls, int *count)
{
    if (!node)
    {
        return;
    }

    if (node->kind == NODE_VAR_DECL)
    {
        add_name(decls, count, node->var_decl.name);
    }

    if (node->kind == NODE_MATCH_CASE)
    {
        if (node->match_case.binding_names)
        {
            for (int i = 0; i < node->match_case.binding_count; i++)
            {
                if (node->match_case.binding_names[i])
                {
                    add_name(decls, count, node->match_case.binding_names[i]);
                }
            }
        }
    }

    // The variable of `for i in ...`, and the index of `for i, x in ...`.
    if (node->kind == NODE_FOR_RANGE && node->for_range.var_name)
    {
        add_name(decls, count, node->for_range.var_name);
    }
    if (node->kind == NODE_FOR_RANGE && node->for_range.index_name)
    {
        add_name(decls, count, node->for_range.index_name);
    }
    if (node->kind == NODE_FOR_EACH && node->for_each.var_name)
    {
        add_name(decls, count, node->for_each.var_name);
    }
    if (node->kind == NODE_FOR_EACH && node->for_each.index_name)
    {
        add_name(decls, count, node->for_each.index_name);
    }

    // The names of `let (a, b) = ...`.
    if (node->kind == NODE_DESTRUCT_VAR)
    {
        for (int i = 0; i < node->destruct.count; i++)
        {
            if (node->destruct.names[i])
            {
                add_name(decls, count, node->destruct.names[i]);
            }
        }
    }

    // The locals of a nested lambda are its own, and those of a comptime block live while
    // compiling.
    if (node->kind == NODE_LAMBDA || node->kind == NODE_COMPTIME)
    {
        return;
    }

    ASTChildren children = ast_children(node);
    for (int i = 0; i < children.count; i++)
    {
        for (ASTNode *child = *children.slots[i]; child; child = child->next)
        {
            find_declared_vars(child, decls, count);
        }
    }
}

// Analyze lambda body to find captured variables.
void analyze_lambda_captures(ParserContext *ctx, ASTNode *lambda)
{
    if (!lambda || lambda->kind != NODE_LAMBDA)
    {
        return;
    }

    char **all_refs = NULL;
    int num_refs = 0;
    find_var_refs(lambda->lambda.body, &all_refs, &num_refs);

    char **local_decls = NULL;
    int num_local_decls = 0;
    find_declared_vars(lambda->lambda.body, &local_decls, &num_local_decls);

    // Each capture is an explicit one or a name used in the body: that bounds the lists
    // (+1 so a lambda that captures nothing does not ask for 0 bytes).
    size_t max_captures = (size_t)lambda->lambda.explicit_capture_count + (size_t)num_refs + 1;
    char **captures = xmalloc(sizeof(char *) * max_captures);
    Type **captured_types_info = xmalloc(sizeof(Type *) * max_captures);
    int *capture_modes = xmalloc(sizeof(int) * max_captures);
    int capture_count = 0;

    for (int i = 0; i < lambda->lambda.explicit_capture_count; i++)
    {
        const char *var_name = lambda->lambda.explicit_captures[i];
        if (!is_in_list(var_name, captures, capture_count))
        {
            captures[capture_count] = xstrdup(var_name);
            capture_modes[capture_count] = lambda->lambda.explicit_capture_modes[i];

            Type *t = find_symbol_type_info(ctx, var_name);
            captured_types_info[capture_count] = t;
            capture_count++;
        }
    }

    for (int i = 0; i < num_refs; i++)
    {
        const char *var_name = all_refs[i];

        if (is_in_list(var_name, lambda->lambda.param_names, lambda->lambda.count))
        {
            continue;
        }

        if (is_in_list(var_name, local_decls, num_local_decls))
        {
            continue;
        }

        if (is_in_list(var_name, captures, capture_count))
        {
            continue;
        }

        if (strcmp(var_name, "printf") == 0 || strcmp(var_name, "malloc") == 0 ||
            strcmp(var_name, "strcmp") == 0 || strcmp(var_name, "free") == 0 ||
            strcmp(var_name, "sprintf") == 0 || strcmp(var_name, "snprintf") == 0 ||
            strcmp(var_name, "fprintf") == 0 || strcmp(var_name, "stderr") == 0 ||
            strcmp(var_name, "stdout") == 0 || strcmp(var_name, "strcat") == 0 ||
            strcmp(var_name, "strcpy") == 0 || strcmp(var_name, "strlen") == 0 ||
            strcmp(var_name, "Vec_new") == 0 || strcmp(var_name, "Vec_push") == 0 ||
            strcmp(var_name, "NULL") == 0)
        {
            continue;
        }

        if (zmap_get(&ctx->func_registry, var_name))
        {
            continue;
        }

        Scope *s = ctx->current_scope;
        int is_local = 0;
        int is_found = 0;
        while (s)
        {
            ZenSymbol *cur = s->symbols;
            while (cur)
            {
                if (0 == strcmp(cur->name, var_name))
                {
                    is_found = 1;
                    if (s->parent != NULL)
                    {
                        is_local = 1;
                    }
                    break;
                }
                cur = cur->next;
            }
            if (is_found)
            {
                break;
            }
            s = s->parent;
        }

        // Only a local variable of an enclosing scope is captured. A global is reached
        // directly, and a name found in no scope is not a variable outside the lambda: a C
        // macro, or a local that a comptime block in the body declares.
        if (!is_found || !is_local)
        {
            continue;
        }

        int found = 0;
        for (int j = 0; j < capture_count; j++)
        {
            if (strcmp(var_name, captures[j]) == 0)
            {
                found = 1;
                break;
            }
        }
        if (found)
        {
            continue;
        }

        captures[capture_count] = xstrdup(var_name);
        capture_modes[capture_count] = lambda->lambda.default_capture_mode;

        Type *t = find_symbol_type_info(ctx, var_name);
        captured_types_info[capture_count] = t;
        capture_count++;
    }

    lambda->lambda.captured_vars = captures;
    lambda->lambda.captured_types_info = captured_types_info;
    lambda->lambda.capture_modes = capture_modes;
    lambda->lambda.capture_count = capture_count;

    if (local_decls)
    {
        for (int i = 0; i < num_local_decls; i++)
        {
            zfree(local_decls[i]);
        }
        zfree(local_decls);
    }
    for (int i = 0; i < num_refs; i++)
    {
        zfree(all_refs[i]);
    }
    zfree(all_refs);
}

// SPDX-License-Identifier: MIT
// Unit tests of the typechecker (src/analysis/typecheck*.c), on programs analyzed as zc build
// analyzes them: the types it gives to the nodes.
#include "unit_parse.h"
#include "parser/parser.h"
#include <string.h>
#include "unit_test.h"

static ASTNode *function_named(ASTNode *root, const char *name)
{
    for (ASTNode *n = root ? root->root.children : NULL; n; n = n->next)
    {
        if (n->kind == NODE_FUNCTION && strcmp(n->func.name, name) == 0)
        {
            return n;
        }
    }
    return NULL;
}

// The first statement of the function `name`.
static ASTNode *first_statement(ASTNode *root, const char *name)
{
    ASTNode *f = function_named(root, name);
    return f && f->func.body ? f->func.body->block.statements : NULL;
}

static const char *type_of(ASTNode *node)
{
    return node && node->type_info ? type_to_string(node->type_info) : "<none>";
}

UTEST(typecheck, if_value_as_an_argument_of_a_call_statement_has_a_type)
{
    ASTNode *root = analyze_source("fn g(n: int) {} "
                                   "fn f(c: bool) { g(if c { 1 } else { 2 }); }");
    ASTNode *call = first_statement(root, "f");
    ASSERT_TRUE(call && call->kind == NODE_EXPR_CALL);
    EXPECT_STREQ("i32", type_of(call->call.args));
}

UTEST(typecheck, match_value_as_an_argument_of_a_call_statement_has_a_type)
{
    ASTNode *root = analyze_source("fn g(n: int) {} "
                                   "fn f(k: int) { g(match k { 0 => 1, _ => 2 }); }");
    ASTNode *call = first_statement(root, "f");
    ASSERT_TRUE(call && call->kind == NODE_EXPR_CALL);
    EXPECT_STREQ("i32", type_of(call->call.args));
}

UTEST(typecheck, if_value_matched_by_a_match_statement_has_a_type)
{
    ASTNode *root = analyze_source("fn g(n: int) {} "
                                   "fn f(c: bool) { match if c { 1 } else { 2 } { "
                                   "1 => g(1), _ => g(2) } }");
    ASTNode *match = first_statement(root, "f");
    ASSERT_TRUE(match && match->kind == NODE_MATCH);
    EXPECT_STREQ("i32", type_of(match->match_stmt.expr));
}

UTEST(typecheck, if_statement_with_an_else_if_is_no_value)
{
    ASTNode *root = analyze_source("fn g(n: int) {} "
                                   "fn f(c: bool, d: bool) { if c { g(1); } else if d { g(2); } }");
    ASTNode *stmt = first_statement(root, "f");
    ASSERT_TRUE(stmt && stmt->kind == NODE_IF);
    EXPECT_STREQ("<none>", type_of(stmt));
    EXPECT_STREQ("<none>", type_of(stmt->if_stmt.else_body));
}

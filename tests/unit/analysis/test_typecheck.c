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

// The `for` of the function `name`, the statement after its first `let`.
static ASTNode *second_statement(ASTNode *root, const char *name)
{
    ASTNode *first = first_statement(root, name);
    return first ? first->next : NULL;
}

UTEST(typecheck, for_over_an_array_walks_its_elements)
{
    ASTNode *root =
        analyze_source("fn f(a: int[3]) -> int { let s = 0; for x in a { s = s + x; } return s; }");
    ASTNode *loop = second_statement(root, "f");
    ASSERT_TRUE(loop && loop->kind == NODE_FOR_EACH);
    EXPECT_EQ(FOR_EACH_ELEMENTS, loop->for_each.walk.form);
    EXPECT_STREQ("i32", type_to_string(loop->for_each.walk.element_type));
}

UTEST(typecheck, for_by_address_over_a_slice_gives_pointers_to_its_elements)
{
    ASTNode *root = analyze_source(
        "fn f(a: [int]) -> int { let s = 0; for x in &a { s = s + *x; } return s; }");
    ASTNode *loop = second_statement(root, "f");
    ASSERT_TRUE(loop && loop->kind == NODE_FOR_EACH);
    EXPECT_EQ(FOR_EACH_ELEMENTS, loop->for_each.walk.form);
    EXPECT_STREQ("i32*", type_to_string(loop->for_each.walk.element_type));
}

UTEST(typecheck, for_over_an_iterator_resolves_the_methods_of_the_protocol)
{
    ASTNode *root = analyze_source("struct Maybe { v: int; } "
                                   "impl Maybe { fn is_none(self) -> bool { return self.v < 0; } "
                                   "fn unwrap(self) -> int { return self.v; } } "
                                   "struct It { n: int; } "
                                   "impl It { fn next(self) -> Maybe { return Maybe { v: 0 }; } } "
                                   "struct C { n: int; } "
                                   "impl C { fn iterator(self) -> It { return It { n: 1 }; } } "
                                   "fn f(c: C) -> int { let s = 0; for x in c { s = s + x; } "
                                   "return s; }");
    ASTNode *loop = second_statement(root, "f");
    ASSERT_TRUE(loop && loop->kind == NODE_FOR_EACH);
    EXPECT_EQ(FOR_EACH_ITERATOR, loop->for_each.walk.form);
    EXPECT_STREQ("i32", type_to_string(loop->for_each.walk.element_type));
    ASSERT_TRUE(loop->for_each.walk.iterator.sig && loop->for_each.walk.next.sig &&
                loop->for_each.walk.is_none.sig && loop->for_each.walk.unwrap.sig);
    EXPECT_STREQ("C__iterator", loop->for_each.walk.iterator.sig->name);
    EXPECT_STREQ("Maybe__unwrap", loop->for_each.walk.unwrap.sig->name);
}

UTEST(typecheck, compound_assignment_stays_one_node_with_the_type_of_its_place)
{
    ASTNode *root = analyze_source("fn f(a: u8[3], i: usize) -> u8 { a[i] += 2; return a[0]; }");
    ASTNode *assignment = first_statement(root, "f");
    ASSERT_TRUE(assignment && assignment->kind == NODE_EXPR_BINARY);
    EXPECT_EQ(OP_ADD_ASSIGN, assignment->binary.op);
    EXPECT_EQ(NODE_EXPR_INDEX, assignment->binary.left->kind);
    EXPECT_STREQ("u8", type_of(assignment));
}

UTEST(typecheck, compound_assignment_with_an_operand_that_does_not_fit_is_an_error)
{
    EXPECT_TRUE(analyze_source("fn f() -> int { let x = 1; x += \"a\"; return x; }") == NULL);
}

UTEST(typecheck, compound_assignment_reads_its_place)
{
    // `s += 1` reads `s`: a value moved out of it cannot be read.
    EXPECT_TRUE(analyze_source("struct R { n: int; } impl Drop for R { fn drop(self) {} } "
                               "fn take(r: R) {} "
                               "fn f() -> int { let x = 1; let r = R { n: 1 }; take(r); "
                               "r.n += 1; return x; }") == NULL);
}

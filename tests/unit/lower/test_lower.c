// SPDX-License-Identifier: MIT
// Unit tests of src/lower/lower.c: each test analyzes a program, lowers it and compares the body
// of its function `f`, printed back as Zen C on one line, with the plain statements lower must
// leave.
#include "unit_parse.h"
#include "lower/lower.h"
#include "parser/parser.h"
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "unit_test.h"

typedef struct
{
    char text[4096];
    size_t len;
} Printed;

static void put(Printed *out, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out->text + out->len, sizeof(out->text) - out->len, fmt, args);
    va_end(args);
    if (n > 0)
    {
        out->len += (size_t)n;
        if (out->len >= sizeof(out->text))
        {
            out->len = sizeof(out->text) - 1;
        }
    }
}

static void print_statement(Printed *out, ASTNode *node);

static void print_expression(Printed *out, ASTNode *node)
{
    if (!node)
    {
        put(out, "<null>");
        return;
    }
    switch (node->kind)
    {
    case NODE_EXPR_LITERAL:
        if (node->literal.kind == LITERAL_STRING)
        {
            put(out, "\"%s\"", node->literal.string_val);
        }
        else if (node->literal.kind == LITERAL_BOOL)
        {
            put(out, node->literal.int_val ? "true" : "false");
        }
        else
        {
            put(out, "%llu", node->literal.int_val);
        }
        break;
    case NODE_EXPR_VAR:
        put(out, "%s", node->var_ref.name);
        break;
    case NODE_IMPLICIT_CONVERSION:
        print_expression(out, node->conversion.expr);
        break;
    case NODE_EXPR_BINARY:
        print_expression(out, node->binary.left);
        put(out, " %s ", operator_spelling(node->binary.op));
        print_expression(out, node->binary.right);
        break;
    case NODE_EXPR_UNARY:
        put(out, "%s", operator_spelling(node->unary.op));
        print_expression(out, node->unary.operand);
        break;
    case NODE_TERNARY:
        print_expression(out, node->ternary.cond);
        put(out, " ? ");
        print_expression(out, node->ternary.true_expr);
        put(out, " : ");
        print_expression(out, node->ternary.false_expr);
        break;
    case NODE_EXPR_CALL:
        print_expression(out, node->call.callee);
        put(out, "(");
        for (ASTNode *arg = node->call.args; arg; arg = arg->next)
        {
            print_expression(out, arg);
            put(out, arg->next ? ", " : "");
        }
        put(out, ")");
        break;
    case NODE_EXPR_MEMBER:
        print_expression(out, node->member.target);
        put(out, ".%s", node->member.field);
        break;
    case NODE_EXPR_INDEX:
        print_expression(out, node->index.array);
        put(out, "[");
        print_expression(out, node->index.index);
        put(out, "]");
        break;
    case NODE_EXPR_ARRAY_LITERAL:
        put(out, "[");
        for (ASTNode *e = node->array_literal.elements; e; e = e->next)
        {
            print_expression(out, e);
            put(out, e->next ? ", " : "");
        }
        put(out, "]");
        break;
    case NODE_IF:
    case NODE_BLOCK:
    case NODE_MATCH:
        print_statement(out, node);
        break;
    default:
        put(out, "<%s>", ast_kind_name(node->kind));
        break;
    }
}

static void print_block(Printed *out, ASTNode *block)
{
    put(out, "{ ");
    if (block && block->kind == NODE_BLOCK)
    {
        for (ASTNode *s = block->block.statements; s; s = s->next)
        {
            print_statement(out, s);
            put(out, " ");
        }
    }
    else if (block)
    {
        print_statement(out, block);
        put(out, " ");
    }
    put(out, "}");
}

static void print_statement(Printed *out, ASTNode *node)
{
    switch (node->kind)
    {
    case NODE_BLOCK:
        print_block(out, node);
        break;
    case NODE_VAR_DECL:
    {
        Type *t = node->var_decl.type_info ? node->var_decl.type_info : node->type_info;
        put(out, "let %s: %s", node->var_decl.name, t ? type_to_string(t) : "?");
        if (node->var_decl.init_expr)
        {
            put(out, " = ");
            print_expression(out, node->var_decl.init_expr);
        }
        put(out, ";");
        break;
    }
    case NODE_RETURN:
        put(out, "return");
        if (node->ret.value)
        {
            put(out, " ");
            print_expression(out, node->ret.value);
        }
        put(out, ";");
        break;
    case NODE_IF:
        put(out, "if ");
        print_expression(out, node->if_stmt.condition);
        put(out, " ");
        print_block(out, node->if_stmt.then_body);
        if (node->if_stmt.else_body)
        {
            put(out, " else ");
            print_block(out, node->if_stmt.else_body);
        }
        break;
    case NODE_BREAK:
        put(out, "break;");
        break;
    case NODE_WHILE:
        put(out, "while ");
        print_expression(out, node->while_stmt.condition);
        put(out, " ");
        print_block(out, node->while_stmt.body);
        break;
    case NODE_MATCH:
        put(out, "match ");
        print_expression(out, node->match_stmt.expr);
        put(out, " { ");
        for (ASTNode *c = node->match_stmt.cases; c; c = c->next)
        {
            for (MatchPattern *p = c->match_case.patterns; p; p = p->next)
            {
                if (p->kind == PATTERN_LITERAL)
                {
                    print_expression(out, p->value);
                }
                else if (p->kind == PATTERN_NAME)
                {
                    put(out, "%s", p->name.name);
                }
                else
                {
                    put(out, "_");
                }
                put(out, p->next ? " || " : "");
            }
            for (int i = 0; i < c->match_case.binding_count; i++)
            {
                put(out, i ? ", %s" : "(%s", c->match_case.binding_names[i]);
                put(out, i + 1 == c->match_case.binding_count ? ")" : "");
            }
            put(out, " => ");
            print_block(out, c->match_case.body);
            put(out, " ");
        }
        put(out, "}");
        break;
    default:
        print_expression(out, node);
        put(out, ";");
        break;
    }
}

static ASTNode *function_named(ASTNode *root, const char *name)
{
    for (ASTNode *n = root->root.children; n; n = n->next)
    {
        if (n->kind == NODE_FUNCTION && strcmp(n->func.name, name) == 0)
        {
            return n;
        }
    }
    return NULL;
}

static Printed printed;

// Analyzes and lowers `src`, and prints the body of its function `f`.
static const char *lowered(const char *src)
{
    memset(&printed, 0, sizeof(printed));
    ASTNode *root = analyze_source(src);
    if (!root)
    {
        return "<analysis failed>";
    }
    lower_program(parse_source_context(), root);
    ASTNode *f = function_named(root, "f");
    if (!f)
    {
        return "<no function f>";
    }
    print_block(&printed, f->func.body);
    return printed.text;
}

UTEST(lower, if_value_of_a_let_is_assigned_in_each_branch)
{
    EXPECT_STREQ("{ let x: i32; if c { x = 1; } else { x = 2; } return x; }",
                 lowered("fn f(c: bool) -> int { let x = if c { 1 } else { 2 }; return x; }"));
}

UTEST(lower, statements_before_the_value_stay_in_their_branch)
{
    EXPECT_STREQ("{ let x: i32; if c { let y: i32 = 3; x = y; } else { x = 2; } return x; }",
                 lowered("fn f(c: bool) -> int { let x = if c { let y = 3; y } else { 2 }; "
                         "return x; }"));
}

UTEST(lower, if_value_in_a_branch_assigns_the_same_variable)
{
    EXPECT_STREQ("{ let x: i32; if c { if d { x = 1; } else { x = 2; } } else { x = 3; } "
                 "return x; }",
                 lowered("fn f(c: bool, d: bool) -> int { "
                         "let x = if c { if d { 1 } else { 2 } } else { 3 }; return x; }"));
}

UTEST(lower, else_if_chain_assigns_the_variable_in_every_branch)
{
    EXPECT_STREQ("{ let x: i32; if c { x = 1; } else { if d { x = 2; } else { x = 3; } } "
                 "return x; }",
                 lowered("fn f(c: bool, d: bool) -> int { "
                         "let x = if c { 1 } else if d { 2 } else { 3 }; return x; }"));
}

UTEST(lower, if_value_as_an_argument_is_a_variable_declared_before_the_statement)
{
    EXPECT_STREQ("{ let _z_value_0: i32; if c { _z_value_0 = 1; } else { _z_value_0 = 2; } "
                 "return g(_z_value_0); }",
                 lowered("fn g(n: int) -> int { return n; } "
                         "fn f(c: bool) -> int { return g(if c { 1 } else { 2 }); }"));
}

UTEST(lower, if_value_assigned_to_a_variable_is_assigned_in_each_branch)
{
    EXPECT_STREQ("{ let x: i32 = 0; if c { x = 1; } else { x = 2; } return x; }",
                 lowered("fn f(c: bool) -> int { let x = 0; x = if c { 1 } else { 2 }; "
                         "return x; }"));
}

UTEST(lower, if_statement_is_left_as_it_is)
{
    EXPECT_STREQ("{ if c { g(1); } return 0; }",
                 lowered("fn g(n: int) -> int { return n; } "
                         "fn f(c: bool) -> int { if c { g(1); } return 0; }"));
}

UTEST(lower, if_value_without_braces_is_lowered_as_with_them)
{
    EXPECT_STREQ("{ let _z_value_0: i32; if c { _z_value_0 = 1; } else { _z_value_0 = 2; } "
                 "return g(_z_value_0); }",
                 lowered("fn g(n: int) -> int { return n; } "
                         "fn f(c: bool) -> int { return g(if (c) 1 else 2); }"));
}

UTEST(lower, match_value_of_a_let_is_assigned_in_each_arm)
{
    EXPECT_STREQ("{ let x: i32; match k { 0 => { x = 1; } _ => { x = 2; } } return x; }",
                 lowered("fn f(k: int) -> int { let x = match k { 0 => 1, _ => 2 }; return x; }"));
}

UTEST(lower, match_arm_that_returns_assigns_nothing)
{
    EXPECT_STREQ("{ let x: i32; match k { 0 => { x = 1; } _ => { return 0; } } return x; }",
                 lowered("fn f(k: int) -> int { let x = match k { 0 => 1, _ => return 0 }; "
                         "return x; }"));
}

UTEST(lower, match_value_as_an_argument_is_a_variable_declared_before_the_statement)
{
    EXPECT_STREQ("{ let _z_value_0: i32; match k { 0 => { _z_value_0 = 1; } _ => { "
                 "_z_value_0 = 2; } } return g(_z_value_0); }",
                 lowered("fn g(n: int) -> int { return n; } "
                         "fn f(k: int) -> int { return g(match k { 0 => 1, _ => 2 }); }"));
}

UTEST(lower, match_with_an_if_value_in_an_arm_assigns_the_same_variable)
{
    EXPECT_STREQ("{ let x: i32; match k { 0 => { if c { x = 1; } else { x = 2; } } _ => { x = 3; } "
                 "} return x; }",
                 lowered("fn f(k: int, c: bool) -> int { "
                         "let x = match k { 0 => if c { 1 } else { 2 }, _ => 3 }; return x; }"));
}

UTEST(lower, if_value_in_the_condition_of_an_if_value_is_declared_first)
{
    EXPECT_STREQ("{ let _z_value_0: bool; if c { _z_value_0 = d; } else { _z_value_0 = false; } "
                 "let x: i32; if _z_value_0 { x = 1; } else { x = 2; } return x; }",
                 lowered("fn f(c: bool, d: bool) -> int { "
                         "let x = if (if c { d } else { false }) { 1 } else { 2 }; return x; }"));
}

UTEST(lower, if_value_on_the_right_of_and_is_evaluated_only_when_the_left_is_true)
{
    EXPECT_STREQ("{ let _z_value_0: bool = c; if _z_value_0 { if d { _z_value_0 = true; } else { "
                 "_z_value_0 = false; } } return _z_value_0; }",
                 lowered("fn f(c: bool, d: bool) -> bool { "
                         "return c && (if d { true } else { false }); }"));
}

UTEST(lower, if_value_on_the_right_of_or_is_evaluated_only_when_the_left_is_false)
{
    EXPECT_STREQ("{ let _z_value_0: bool = c; if !_z_value_0 { if d { _z_value_0 = true; } else { "
                 "_z_value_0 = false; } } return _z_value_0; }",
                 lowered("fn f(c: bool, d: bool) -> bool { "
                         "return c || (if d { true } else { false }); }"));
}

UTEST(lower, and_without_values_to_lower_is_left_as_it_is)
{
    EXPECT_STREQ("{ return c && d; }",
                 lowered("fn f(c: bool, d: bool) -> bool { return c && d; }"));
}

UTEST(lower, ternary_with_an_if_value_in_a_branch_becomes_an_if_value)
{
    EXPECT_STREQ(
        "{ let _z_value_0: i32; if c { if d { _z_value_0 = 1; } else { _z_value_0 = 2; } } "
        "else { _z_value_0 = 3; } return g(_z_value_0); }",
        lowered("fn g(n: int) -> int { return n; } "
                "fn f(c: bool, d: bool) -> int { "
                "return g(c ? (if d { 1 } else { 2 }) : 3); }"));
}

UTEST(lower, ternary_without_values_to_lower_is_left_as_it_is)
{
    EXPECT_STREQ("{ return c ? 1 : 2; }", lowered("fn f(c: bool) -> int { return c ? 1 : 2; }"));
}

UTEST(lower, if_value_in_a_while_condition_is_evaluated_on_every_turn)
{
    EXPECT_STREQ("{ while true { let _z_value_0: bool; if c { _z_value_0 = true; } else { "
                 "_z_value_0 = false; } if !_z_value_0 { break; } return 1; } return 0; }",
                 lowered("fn f(c: bool) -> int { "
                         "while (if c { true } else { false }) { return 1; } return 0; }"));
}

UTEST(lower, while_without_values_to_lower_is_left_as_it_is)
{
    EXPECT_STREQ("{ while c { return 1; } return 0; }",
                 lowered("fn f(c: bool) -> int { while c { return 1; } return 0; }"));
}

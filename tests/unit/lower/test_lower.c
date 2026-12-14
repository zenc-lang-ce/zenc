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
static void print_block(Printed *out, ASTNode *node);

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
        put(out, node->unary.operand->kind == NODE_EXPR_BINARY ? "(" : "");
        print_expression(out, node->unary.operand);
        put(out, node->unary.operand->kind == NODE_EXPR_BINARY ? ")" : "");
        break;
    case NODE_TERNARY:
        print_expression(out, node->ternary.cond);
        put(out, " ? ");
        print_expression(out, node->ternary.true_expr);
        put(out, " : ");
        print_expression(out, node->ternary.false_expr);
        break;
    case NODE_EXPR_STRUCT_INIT:
        put(out, "%s{", node->type_info ? type_to_string(node->type_info) : "?");
        for (ASTNode *f = node->struct_init.fields; f; f = f->next)
        {
            put(out, "%s: ", f->var_decl.name);
            print_expression(out, f->var_decl.init_expr);
            put(out, f->next ? ", " : "");
        }
        put(out, "}");
        break;
    case NODE_TRY:
        print_expression(out, node->try_stmt.expr);
        put(out, "?");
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
    case NODE_EXPR_TUPLE_LITERAL:
        put(out, "(");
        for (ASTNode *e = node->tuple_literal.elements; e; e = e->next)
        {
            print_expression(out, e);
            put(out, e->next ? ", " : "");
        }
        // A tuple of one element, as a reader tells it from parentheses: `(a,)`.
        put(out, node->tuple_literal.elements && !node->tuple_literal.elements->next ? ",)" : ")");
        break;
    case NODE_EXPR_CAST:
        put(out, "(%s)", type_to_string(node->type_info));
        print_expression(out, node->cast.expr);
        break;
    case NODE_LAMBDA:
        put(out, "(");
        for (int i = 0; i < node->lambda.count; i++)
        {
            put(out, i ? ", %s" : "%s", node->lambda.param_names[i]);
        }
        put(out, ") => ");
        print_block(out, node->lambda.body);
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
    case NODE_CONTINUE:
        put(out, "continue;");
        break;
    case NODE_FOR_RANGE:
        put(out, "for %s in ", node->for_range.var_name);
        print_expression(out, node->for_range.start);
        put(out, node->for_range.is_inclusive ? "..=" : "..");
        print_expression(out, node->for_range.end);
        if (node->for_range.step)
        {
            put(out, " step ");
            print_expression(out, node->for_range.step);
        }
        put(out, " ");
        print_block(out, node->for_range.body);
        break;
    case NODE_DESTRUCT_VAR:
        put(out, "let (");
        for (int i = 0; i < node->destruct.count; i++)
        {
            put(out, i ? ", %s" : "%s", node->destruct.names[i]);
        }
        put(out, ") = ");
        print_expression(out, node->destruct.init_expr);
        put(out, ";");
        break;
    case NODE_DEFER:
        put(out, "defer ");
        print_statement(out, node->defer_stmt.stmt);
        break;
    case NODE_ASSERT:
        put(out, "assert(");
        print_expression(out, node->assert_stmt.condition);
        put(out, ");");
        break;
    case NODE_FOR:
        put(out, "for (");
        if (node->for_stmt.init)
        {
            print_statement(out, node->for_stmt.init);
            put(out, " ");
        }
        else
        {
            put(out, "; ");
        }
        if (node->for_stmt.condition)
        {
            print_expression(out, node->for_stmt.condition);
        }
        put(out, "; ");
        if (node->for_stmt.step)
        {
            print_expression(out, node->for_stmt.step);
        }
        put(out, ") ");
        print_block(out, node->for_stmt.body);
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

// Analyzes and lowers `src`, and prints the body of the method `name` of an instance of a generic
// impl.
static const char *lowered_instance_method(const char *src, const char *name)
{
    memset(&printed, 0, sizeof(printed));
    ASTNode *root = analyze_source(src);
    if (!root)
    {
        return "<analysis failed>";
    }
    ParserContext *ctx = parse_source_context();
    lower_program(ctx, root);
    for (ASTNode *n = ctx->instantiated_funcs; n; n = n->next)
    {
        for (ASTNode *m = n->kind == NODE_IMPL ? n->impl.methods : NULL; m; m = m->next)
        {
            if (m->kind == NODE_FUNCTION && strcmp(m->func.name, name) == 0)
            {
                print_block(&printed, m->func.body);
                return printed.text;
            }
        }
    }
    return "<no instance method>";
}

// Analyzes and lowers `src`, and prints the return type of its function `f` and its body.
static const char *lowered_with_return_type(const char *src)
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
    put(&printed, "-> %s ", type_to_string(f->func.ret_type_info));
    print_block(&printed, f->func.body);
    return printed.text;
}

// Whether lowering registered the tuple named `name` (its struct is then defined in the C).
static int registered_tuple(const char *name)
{
    for (TupleType *t = parse_source_context()->used_tuples; t; t = t->next)
    {
        if (strcmp(t->name, name) == 0)
        {
            return 1;
        }
    }
    return 0;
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

static const char *DROP_TYPE = "struct D { a: int; } "
                               "impl Drop for D { fn drop(self) {} } "
                               "impl D { fn get(self) -> int { return self.a; } } "
                               "fn make() -> D { return D{a: 7}; } ";

static const char *with_drop_type(const char *rest)
{
    static char src[2048];
    snprintf(src, sizeof(src), "%s%s", DROP_TYPE, rest);
    return src;
}

UTEST(lower, field_of_a_call_result_with_drop_is_read_from_a_variable)
{
    EXPECT_STREQ("{ { let _z_value_0: D = make(); return _z_value_0.a; } }",
                 lowered(with_drop_type("fn f() -> int { return make().a; }")));
}

UTEST(lower, field_of_a_struct_literal_with_drop_is_read_from_a_variable)
{
    EXPECT_STREQ("{ { let _z_value_0: D = D{a: 8}; return _z_value_0.a; } }",
                 lowered(with_drop_type("fn f() -> int { return D{a: 8}.a; }")));
}

UTEST(lower, method_on_a_call_result_with_drop_is_called_on_a_variable)
{
    EXPECT_STREQ("{ { let _z_value_0: D = make(); return D__get(&_z_value_0); } }",
                 lowered(with_drop_type("fn f() -> int { return make().get(); }")));
}

UTEST(lower, method_on_a_ternary_value_is_called_on_a_variable)
{
    EXPECT_STREQ("{ let _z_value_0: P = c ? a : b; return _z_value_0.get(); }",
                 lowered("struct P { x: int; } impl P { fn get(self) -> int { return self.x; } } "
                         "fn f(c: bool, a: P, b: P) -> int { return (c ? a : b).get(); }"));
}

UTEST(lower, field_of_a_call_result_without_drop_is_left_as_it_is)
{
    EXPECT_STREQ("{ return make().x; }",
                 lowered("struct P { x: int; } fn make() -> P { return P{x: 1}; } "
                         "fn f() -> int { return make().x; }"));
}

UTEST(lower, method_on_a_variable_is_left_as_it_is)
{
    EXPECT_STREQ("{ return D__get(&d); }",
                 lowered(with_drop_type("fn f(d: D) -> int { return d.get(); }")));
}

UTEST(lower, method_on_a_call_result_without_drop_is_called_on_a_variable)
{
    EXPECT_STREQ(
        "{ let _z_value_0: P = make(); return P__get(&_z_value_0); }",
        lowered("struct P { x: int; } impl P { fn get(self) -> int { return self.x; } } "
                "fn make() -> P { return P{x: 1}; } fn f() -> int { return make().get(); }"));
}

UTEST(lower, temporary_with_drop_of_a_let_lives_until_the_end_of_the_statement)
{
    EXPECT_STREQ("{ let x: i32; { let _z_value_0: D = make(); x = _z_value_0.a; } return x; }",
                 lowered(with_drop_type("fn f() -> int { let x = make().a; return x; }")));
}

UTEST(lower, temporary_with_drop_of_a_statement_lives_until_its_end)
{
    EXPECT_STREQ("{ { let _z_value_0: D = make(); take(_z_value_0.a); } return 0; }",
                 lowered(with_drop_type("fn take(n: int) {} "
                                        "fn f() -> int { take(make().a); return 0; }")));
}

UTEST(lower, if_value_in_an_assert_is_evaluated_before_it)
{
    EXPECT_STREQ(
        "{ let _z_value_0: i32; if c { _z_value_0 = 1; } else { _z_value_0 = 2; } "
        "assert(g(_z_value_0) == 1); return 0; }",
        lowered(
            "fn g(n: int) -> int { return n; } "
            "fn f(c: bool) -> int { assert(g(if c { 1 } else { 2 }) == 1, \"m\"); return 0; }"));
}

UTEST(lower, if_value_in_the_initializer_of_a_for_is_evaluated_before_it)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; let _z_value_0: i32; if c { _z_value_0 = 1; } else { _z_value_0 = 2; } "
        "for (let i: i32 = _z_value_0; i < 6; i = i + 1) { s = s + i; } return s; }",
        lowered(
            "fn f(c: bool) -> int { let s = 0; "
            "for (let i = if c { 1 } else { 2 }; i < 6; i = i + 1) { s = s + i; } return s; }"));
}

UTEST(lower, if_value_in_an_expression_lambda_is_lowered_in_its_body)
{
    EXPECT_STREQ(
        "{ let g: fn(i32) -> i32 = (x) => { let _z_value_0: i32; "
        "if x > 0 { _z_value_0 = x; } else { _z_value_0 = 0 - x; } return _z_value_0; }; return "
        "g(n); }",
        lowered(
            "fn f(n: int) -> int { let g: fn(int) -> int = (x) => if x > 0 { x } else { 0 - x }; "
            "return g(n); }"));
}

UTEST(lower, if_value_in_a_deferred_statement_is_lowered_in_it)
{
    EXPECT_STREQ("{ let t: i32 = 0; defer { let _z_value_0: i32; if c { _z_value_0 = 1; } else { "
                 "_z_value_0 = 2; } "
                 "t = t + _z_value_0; } return 0; }",
                 lowered("fn f(c: bool) -> int { let t = 0; defer { t = t + (if c { 1 } else { 2 "
                         "}); } return 0; }"));
}

UTEST(lower, if_value_in_a_destructuring_let_is_evaluated_before_it)
{
    EXPECT_STREQ(
        "{ let _z_value_0: i32; if c { _z_value_0 = 1; } else { _z_value_0 = 2; } "
        "let (a, b) = (_z_value_0, 3); return a + b; }",
        lowered("fn f(c: bool) -> int { let (a, b) = (if c { 1 } else { 2 }, 3); return a + b; }"));
}

UTEST(lower, temporary_with_drop_of_a_destructuring_let_keeps_the_names_visible)
{
    EXPECT_STREQ(
        "{ let _z_value_0: D = make(); let (x, y) = (_z_value_0.a, 2); return x + y; }",
        lowered(with_drop_type("fn f() -> int { let (x, y) = (make().a, 2); return x + y; }")));
}

UTEST(lower, end_of_a_range_is_read_once_before_the_loop)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; let _z_value_0: i32 = n; for i in 0.._z_value_0 { s = s + i; } return "
        "s; }",
        lowered("fn f(n: int) -> int { let s = 0; for i in 0..n { s = s + i; } return s; }"));
}

UTEST(lower, literal_bounds_of_a_range_are_left_as_they_are)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; for i in 0..=10 step 2 { s = s + i; } return s; }",
        lowered("fn f() -> int { let s = 0; for i in 0..=10 step 2 { s = s + i; } return s; }"));
}

UTEST(lower, negated_step_of_a_range_is_read_once_and_still_counts_down)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; let _z_value_0: i32 = k; for i in 10..0 step -_z_value_0 { s = s + i; } "
        "return s; }",
        lowered(
            "fn f(k: int) -> int { let s = 0; for i in 10..0 step -k { s = s + i; } return s; }"));
}

UTEST(lower, if_value_in_the_end_of_a_range_is_evaluated_once_before_the_loop)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; let _z_value_0: i32; if c { _z_value_0 = 3; } else { _z_value_0 = 4; } "
        "for i in 0.._z_value_0 { s = s + i; } return s; }",
        lowered("fn f(c: bool) -> int { let s = 0; for i in 0..if c { 3 } else { 4 } { s = s + i; "
                "} return s; }"));
}

UTEST(lower, if_value_in_the_condition_of_a_for_is_evaluated_at_the_start_of_every_turn)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; for (let i: i32 = 0; true; i = i + 1) { let _z_value_0: i32; "
        "if c { _z_value_0 = 3; } else { _z_value_0 = 4; } if !(i < _z_value_0) { break; } s = s + "
        "i; } return s; }",
        lowered(
            "fn f(c: bool) -> int { let s = 0; "
            "for (let i = 0; i < if c { 3 } else { 4 }; i = i + 1) { s = s + i; } return s; }"));
}

UTEST(lower, if_value_in_the_step_of_a_for_runs_at_the_start_of_every_turn_but_the_first)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; let _z_value_0: bool = false; for (let i: i32 = 0; true; ) { "
        "if _z_value_0 { let _z_value_1: i32; if c { _z_value_1 = 1; } else { _z_value_1 = 2; } i "
        "= i + _z_value_1; } "
        "_z_value_0 = true; if !(i < 6) { break; } s = s + i; } return s; }",
        lowered(
            "fn f(c: bool) -> int { let s = 0; "
            "for (let i = 0; i < 6; i = i + if c { 1 } else { 2 }) { s = s + i; } return s; }"));
}

UTEST(lower, method_of_an_instance_of_a_generic_impl_is_lowered)
{
    EXPECT_STREQ("{ let x: i32; if self.big { x = 10; } else { x = 1; } return x; }",
                 lowered_instance_method("struct H<T> { v: T; big: bool; } "
                                         "impl H<T> { fn pick(self) -> int { "
                                         "let x = if self.big { 10 } else { 1 }; return x; } } "
                                         "fn f(h: H<int>) -> int { return h.pick(); }",
                                         "pick"));
}

UTEST(lower, function_returning_an_array_returns_a_tuple_holding_it)
{
    EXPECT_STREQ(
        "-> Tuple__int32_t_3_ { let a: i32[3] = [1, 2, 3]; return (a,); }",
        lowered_with_return_type("fn f() -> int[3] { let a: int[3] = [1, 2, 3]; return a; }"));
}

UTEST(lower, array_literal_returned_by_a_function_goes_into_the_tuple)
{
    EXPECT_STREQ("-> Tuple__int32_t_2_ { return ([n, n],); }",
                 lowered_with_return_type("fn f(n: int) -> int[2] { return [n, n]; }"));
}

UTEST(lower, call_of_a_function_returning_an_array_reads_the_array_from_the_tuple)
{
    EXPECT_STREQ("{ let v: i32[2] = g().0; return v[0] + g().0[1]; }",
                 lowered("fn g() -> int[2] { return [3, 4]; } "
                         "fn f() -> int { let v = g(); return v[0] + g()[1]; }"));
}

UTEST(lower, method_returning_an_array_is_read_from_the_tuple_too)
{
    EXPECT_STREQ("{ return P__pair(&p).0[1]; }",
                 lowered("struct P { a: int; } "
                         "impl P { fn pair(self) -> int[2] { return [self.a, self.a + 1]; } } "
                         "fn f(p: P) -> int { return p.pair()[1]; }"));
}

UTEST(lower, lambda_returning_an_array_returns_a_tuple_holding_it)
{
    EXPECT_STREQ("{ let g: fn() -> i32[2] = () => { return ([n, n],); }; return g().0[1]; }",
                 lowered("fn f(n: int) -> int { let g: fn() -> int[2] = () => [n, n]; "
                         "return g()[1]; }"));
}

UTEST(lower, closure_parameter_returning_an_array_registers_its_tuple)
{
    // Not called: its type alone names the tuple in the prototype of f.
    lowered("fn f(g: fn() -> int[5]) -> int { return 0; }");
    EXPECT_TRUE(registered_tuple("Tuple__int32_t_5_"));
    EXPECT_STREQ("{ return g().0[0]; }",
                 lowered("fn f(g: fn() -> int[3]) -> int { return g()[0]; }"));
}

UTEST(lower, field_returning_an_array_registers_its_tuple)
{
    lowered("struct S { g: fn*() -> int[4]; } fn f(s: S) -> int { return 0; }");
    EXPECT_TRUE(registered_tuple("Tuple__int32_t_4_"));
}

UTEST(lower, for_over_an_array_walks_its_elements_by_index)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: i32* = (i32*)a; for (let _z_value_1: usize = 0; "
        "_z_value_1 < 3; ++_z_value_1) { let x: i32 = _z_value_0[_z_value_1]; { s = s + x; } "
        "} } return s; }",
        lowered("fn f(a: int[3]) -> int { let s = 0; for x in a { s = s + x; } return s; }"));
}

UTEST(lower, for_with_an_index_over_an_array_binds_the_position)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: i32* = (i32*)a; for (let _z_value_1: usize = 0; "
        "_z_value_1 < 3; ++_z_value_1) { let i: i32 = (i32)_z_value_1; let x: i32* = "
        "&_z_value_0[_z_value_1]; { s = s + i; } } } return s; }",
        lowered("fn f(a: int[3]) -> int { let s = 0; for i, x in &a { s = s + i; } return s; }"));
}

UTEST(lower, for_over_an_array_that_is_no_place_holds_it_first)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: i32[2] = g().0; let _z_value_1: i32* = "
        "(i32*)_z_value_0; for (let _z_value_2: usize = 0; _z_value_2 < 2; ++_z_value_2) { "
        "let x: i32 = _z_value_1[_z_value_2]; { s = s + x; } } } return s; }",
        lowered("fn g() -> int[2] { return [3, 4]; } "
                "fn f() -> int { let s = 0; for x in g() { s = s + x; } return s; }"));
}

UTEST(lower, for_over_an_iterator_calls_the_methods_the_typechecker_found)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: It = c.iterator(); for (; true; ) { let "
        "_z_value_1: Maybe = _z_value_0.next(); if _z_value_1.is_none() { break; } let x: i32 "
        "= _z_value_1.unwrap(); { s = s + x; } } } return s; }",
        lowered("struct Maybe { v: int; } "
                "impl Maybe { fn is_none(self) -> bool { return self.v < 0; } "
                "fn unwrap(self) -> int { return self.v; } } "
                "struct It { n: int; } "
                "impl It { fn next(self) -> Maybe { self.n = self.n - 1; "
                "return Maybe { v: self.n }; } } "
                "struct C { n: int; } "
                "impl C { fn iterator(self) -> It { return It { n: self.n }; } } "
                "fn f(c: C) -> int { let s = 0; for x in c { s = s + x; } return s; }"));
}

UTEST(lower, for_over_an_iterable_that_is_no_place_holds_it_for_the_whole_loop)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: C = make(); let _z_value_1: It = "
        "_z_value_0.iterator(); for (let _z_value_2: i32 = 0; true; ++_z_value_2) { let "
        "_z_value_3: Maybe = _z_value_1.next(); if _z_value_3.is_none() { break; } let i: i32 "
        "= _z_value_2; let x: i32 = _z_value_3.unwrap(); { s = s + i; } } } return s; }",
        lowered("struct Maybe { v: int; } "
                "impl Maybe { fn is_none(self) -> bool { return self.v < 0; } "
                "fn unwrap(self) -> int { return self.v; } } "
                "struct It { n: int; } "
                "impl It { fn next(self) -> Maybe { self.n = self.n - 1; "
                "return Maybe { v: self.n }; } } "
                "struct C { n: int; } "
                "impl C { fn iterator(self) -> It { return It { n: self.n }; } } "
                "fn make() -> C { return C { n: 3 }; } "
                "fn f() -> int { let s = 0; for i, x in make() { s = s + i; } return s; }"));
}

UTEST(lower, index_of_a_range_moves_on_before_the_body_so_continue_keeps_it)
{
    EXPECT_STREQ(
        "{ let s: i32 = 0; { let _z_value_0: i32 = 0; for x in 10..15 { let i: i32 = "
        "_z_value_0; _z_value_0 = _z_value_0 + 1; { if x == 12 { continue; } s = s + i; } } } "
        "return s; }",
        lowered("fn f() -> int { let s = 0; "
                "for i, x in 10..15 { if x == 12 { continue; } s = s + i; } return s; }"));
}

UTEST(lower, compound_assignment_that_c_writes_is_left_as_it_is)
{
    // C reads the place of `a[next()] += 5` once.
    EXPECT_STREQ("{ a[next()] += 5; return a[0]; }",
                 lowered("fn next() -> usize { return 1; } "
                         "fn f(a: int[3]) -> int { a[next()] += 5; return a[0]; }"));
}

UTEST(lower, power_assignment_to_a_variable_is_the_assignment_of_the_power)
{
    EXPECT_STREQ("{ let x: i32 = 3; x = x ** 2; return x; }",
                 lowered("fn f() -> int { let x = 3; x **= 2; return x; }"));
}

UTEST(lower, power_assignment_to_another_place_reads_its_address_once)
{
    EXPECT_STREQ("{ let _z_value_0: i32* = &a[next()]; *_z_value_0 = *_z_value_0 ** 2; return "
                 "a[1]; }",
                 lowered("fn next() -> usize { return 1; } "
                         "fn f(a: int[3]) -> int { a[next()] **= 2; return a[1]; }"));
}

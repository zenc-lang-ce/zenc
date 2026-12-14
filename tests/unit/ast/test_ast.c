// SPDX-License-Identifier: MIT
// Unit tests of src/ast/ast.c.
#include "ast/ast.h"
#include "arena.h"
#include "unit_test.h"

UTEST(ast_children, if_gives_condition_then_else_in_order)
{
    ASTNode *node = ast_create(NODE_IF);
    ASTChildren c = ast_children(node);
    ASSERT_EQ(3, c.count);
    ASSERT_TRUE(c.slots[0] == &node->if_stmt.condition);
    ASSERT_TRUE(c.slots[1] == &node->if_stmt.then_body);
    ASSERT_TRUE(c.slots[2] == &node->if_stmt.else_body);
}

UTEST(ast_children, a_slot_can_replace_the_child)
{
    ASTNode *node = ast_create(NODE_IF);
    ASTNode *cond = ast_create(NODE_EXPR_VAR);
    ASTChildren c = ast_children(node);
    *c.slots[0] = cond;
    ASSERT_TRUE(node->if_stmt.condition == cond);
}

UTEST(ast_children, import_does_not_enter_the_module)
{
    ASTNode *node = ast_create(NODE_IMPORT);
    node->import_stmt.module_root = ast_create(NODE_FUNCTION);
    ASSERT_EQ(0, ast_children(node).count);
}

UTEST(ast_children, comptime_gives_body_and_generated)
{
    ASTNode *node = ast_create(NODE_COMPTIME);
    ASTChildren c = ast_children(node);
    ASSERT_EQ(2, c.count);
    ASSERT_TRUE(c.slots[0] == &node->comptime.body);
    ASSERT_TRUE(c.slots[1] == &node->comptime.generated);
}

UTEST(ast_children, a_leaf_has_none)
{
    ASSERT_EQ(0, ast_children(ast_create(NODE_EXPR_LITERAL)).count);
}

UTEST(ast_children, null_has_none)
{
    ASSERT_EQ(0, ast_children(NULL).count);
}

UTEST(ast_children, no_kind_has_more_than_the_maximum)
{
    for (int kind = NODE_ROOT; kind <= NODE_ERRONEOUS; kind++)
    {
        ASTChildren c = ast_children(ast_create((NodeType)kind));
        ASSERT_LE(c.count, AST_MAX_CHILDREN);
    }
}

// A tuple of two elements: an int and a pointer to a struct.
static Type *int_and_point_pointer(TypeKind first)
{
    Type *point = type_new(TYPE_STRUCT);
    point->name = "Point";
    Type **elements = xmalloc(sizeof(Type *) * 2);
    elements[0] = type_new(first);
    elements[1] = type_new_ptr(point);
    return type_new_tuple(elements, 2);
}

UTEST(type_tuple, is_named_after_its_elements_in_c)
{
    Type *tuple = int_and_point_pointer(TYPE_I32);
    ASSERT_STREQ("Tuple__int32_t__PointPtr", type_to_c_string(tuple, 0));
    ASSERT_STREQ("Tuple__int32_t__PointPtr", type_to_string(tuple));
}

UTEST(type_tuple, equals_a_tuple_of_the_same_elements)
{
    ASSERT_TRUE(type_eq(int_and_point_pointer(TYPE_I32), int_and_point_pointer(TYPE_I32)));
}

UTEST(type_tuple, differs_from_one_whose_element_is_another_integer)
{
    // type_eq lets an int stand for a u8, but the two tuples are different C structs.
    ASSERT_FALSE(type_eq(int_and_point_pointer(TYPE_I32), int_and_point_pointer(TYPE_U8)));
}

UTEST(float_holds_integer_type, an_integer_that_fits_the_significand)
{
    ASSERT_TRUE(float_holds_integer_type(type_new(TYPE_F64), type_new(TYPE_I32)));
    ASSERT_TRUE(float_holds_integer_type(type_new(TYPE_F64), type_new(TYPE_U32)));
    ASSERT_TRUE(float_holds_integer_type(type_new(TYPE_F32), type_new(TYPE_I16)));
    ASSERT_TRUE(float_holds_integer_type(type_new(TYPE_F32), type_new(TYPE_U16)));
}

UTEST(float_holds_integer_type, not_an_integer_wider_than_the_significand)
{
    ASSERT_FALSE(float_holds_integer_type(type_new(TYPE_F64), type_new(TYPE_I64)));
    ASSERT_FALSE(float_holds_integer_type(type_new(TYPE_F64), type_new(TYPE_U64)));
    ASSERT_FALSE(float_holds_integer_type(type_new(TYPE_F32), type_new(TYPE_I32)));
    ASSERT_FALSE(float_holds_integer_type(type_new(TYPE_F32), type_new(TYPE_U32)));
}

UTEST(float_holds_integer_type, sees_through_an_alias)
{
    Type *alias = type_new(TYPE_ALIAS);
    alias->inner = type_new(TYPE_I64);
    ASSERT_FALSE(float_holds_integer_type(type_new(TYPE_F64), alias));
}

UTEST(float_holds_integer, a_value_up_to_two_to_the_significand)
{
    ASSERT_TRUE(float_holds_integer(type_new(TYPE_F32), 0));
    ASSERT_TRUE(float_holds_integer(type_new(TYPE_F32), 16777216));
    ASSERT_TRUE(float_holds_integer(type_new(TYPE_F32), -16777216));
    ASSERT_TRUE(float_holds_integer(type_new(TYPE_F64), 9007199254740992LL));
}

UTEST(float_holds_integer, not_a_value_past_two_to_the_significand)
{
    ASSERT_FALSE(float_holds_integer(type_new(TYPE_F32), 16777217));
    ASSERT_FALSE(float_holds_integer(type_new(TYPE_F32), -16777217));
    ASSERT_FALSE(float_holds_integer(type_new(TYPE_F64), 9007199254740993LL));
}

UTEST(function_result_type, a_fixed_size_array_is_a_tuple_holding_it)
{
    Type *array = type_new_array(type_new(TYPE_I32), 3);
    Type *result = function_result_type(array);
    ASSERT_EQ(TYPE_TUPLE, result->kind);
    ASSERT_EQ(1, result->count);
    ASSERT_TRUE(result->args[0] == array);
    ASSERT_STREQ("Tuple__int32_t_3_", type_to_c_string(result, 0));
}

UTEST(function_result_type, another_type_is_left_as_it_is)
{
    Type *integer = type_new(TYPE_I32);
    ASSERT_TRUE(function_result_type(integer) == integer);
}

UTEST(type_function, pointer_to_one_returning_an_array_returns_the_tuple_in_c)
{
    Type *fn = type_new(TYPE_FUNCTION);
    fn->is_raw = 1;
    fn->inner = type_new_array(type_new(TYPE_I32), 3);
    ASSERT_STREQ("Tuple__int32_t_3_ (*f)()", type_to_c_declaration_with(fn, "f", 0, NULL, NULL));
}

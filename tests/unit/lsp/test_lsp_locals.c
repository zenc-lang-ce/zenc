// SPDX-License-Identifier: MIT
// Unit tests of src/lsp/lsp_locals.c. Lines are those of the source, starting at 1.
#include "lsp/lsp_locals.h"
#include "unit_parse.h"
#include <string.h>
#include "unit_test.h"

// The function called `name` in the program parsed from `src`.
static ASTNode *function_in(const char *src, const char *name)
{
    ASTNode *root = parse_source(src);
    ASTNode *node = root && root->kind == NODE_ROOT ? root->root.children : root;
    for (; node; node = node->next)
    {
        if (node->kind == NODE_FUNCTION && strcmp(node->func.name, name) == 0)
        {
            return node;
        }
    }
    return NULL;
}

// Whether `func` has a local called `name`.
static int found(ASTNode *func, const char *name)
{
    LSPLocal local;
    return lsp_find_local(parse_source_context(), func, name, &local);
}

// The type of the local `name` of `func`, as written: "" when it has none.
static const char *type_of_local(ASTNode *func, const char *name)
{
    LSPLocal local;
    if (!lsp_find_local(parse_source_context(), func, name, &local) || !local.type)
    {
        return "";
    }
    return type_to_string(local.type);
}

UTEST(lsp_find_local, a_let_in_the_body)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    let v = 5;\n"
                                "}\n",
                                "main");
    LSPLocal local;
    ASSERT_TRUE(lsp_find_local(parse_source_context(), func, "v", &local));
    ASSERT_STREQ("v", local.name);
}

UTEST(lsp_find_local, a_let_inside_if)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    if !(1 > 2) {\n"
                                "        let v = 5;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(found(func, "v"));
}

UTEST(lsp_find_local, a_let_inside_a_match_case)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    match 1 {\n"
                                "        _ => {\n"
                                "            let v = 5;\n"
                                "        },\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(found(func, "v"));
}

UTEST(lsp_find_local, a_let_inside_loop)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    loop {\n"
                                "        let v = 5;\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(found(func, "v"));
}

UTEST(lsp_find_local, a_parameter_is_left_to_the_caller)
{
    ASTNode *func = function_in("fn take(v: int) {\n"
                                "    let w = v;\n"
                                "}\n",
                                "take");
    ASSERT_FALSE(found(func, "v"));
}

UTEST(lsp_find_local, a_missing_name)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    let v = 5;\n"
                                "}\n",
                                "main");
    ASSERT_FALSE(found(func, "w"));
}

UTEST(lsp_find_local, the_variable_of_a_for_over_an_array_has_the_element_type)
{
    // Without a check, as in a file that does not parse: the walk is told from the type the
    // parser gave the array.
    ASTNode *func = function_in("fn main() {\n"
                                "    let a: int[3] = [1, 2, 3];\n"
                                "    for i, x in a {\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_STREQ("i32", type_of_local(func, "x"));
    ASSERT_STREQ("i32", type_of_local(func, "i"));
}

UTEST(lsp_find_local, the_variable_of_a_for_by_address_points_to_the_element)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    let a: int[3] = [1, 2, 3];\n"
                                "    for x in &a {\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_STREQ("i32*", type_of_local(func, "x"));
}

UTEST(lsp_find_local, the_variables_of_a_range)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    for i, x in 0..3 {\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_STREQ("i32", type_of_local(func, "x"));
    ASSERT_STREQ("i32", type_of_local(func, "i"));
}

UTEST(lsp_has_loop_before, a_loop_in_the_body)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    loop {\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(lsp_has_loop_before(func, 3));
}

UTEST(lsp_has_loop_before, a_loop_inside_if)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    if !(1 > 2) {\n"
                                "        loop {\n"
                                "            break;\n"
                                "        }\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(lsp_has_loop_before(func, 4));
}

UTEST(lsp_has_loop_before, a_loop_after_the_line)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    let v = 5;\n"
                                "    loop {\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_FALSE(lsp_has_loop_before(func, 2));
}

UTEST(lsp_has_loop_before, no_loop)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    let v = 5;\n"
                                "}\n",
                                "main");
    ASSERT_FALSE(lsp_has_loop_before(func, 3));
}

UTEST(lsp_has_loop_before, a_for_in_loop)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    for i in 0..3 {\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(lsp_has_loop_before(func, 3));
}

UTEST(lsp_has_loop_before, a_for_range_loop)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    for _ in 0..3 {\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(lsp_has_loop_before(func, 3));
}

UTEST(lsp_has_loop_before, a_while_loop)
{
    ASTNode *func = function_in("fn main() {\n"
                                "    while 1 > 0 {\n"
                                "        break;\n"
                                "    }\n"
                                "}\n",
                                "main");
    ASSERT_TRUE(lsp_has_loop_before(func, 3));
}

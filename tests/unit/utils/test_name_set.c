// SPDX-License-Identifier: MIT
// Unit tests of name_set_add (src/utils/zmap_types.h), the set of names that codegen and the
// redefinition check keep of what they emitted or saw: a name with a qualifier (a `@cfg`
// condition, a kind) is one entry, and the same name with another qualifier, or none, another.
#include "parser/parser.h"
#include "unit_test.h"

UTEST(name_set, a_name_is_added_once)
{
    zmap_FileSet set = {0};
    ASSERT_EQ(name_set_add(&set, "count", NULL), 1);
    ASSERT_EQ(name_set_add(&set, "count", NULL), 0);
    ASSERT_EQ(name_set_add(&set, "other", NULL), 1);
}

UTEST(name_set, qualifiers_tell_entries_of_a_name_apart)
{
    zmap_FileSet set = {0};
    ASSERT_EQ(name_set_add(&set, "g", NULL), 1);
    ASSERT_EQ(name_set_add(&set, "g", "defined(A)"), 1);
    ASSERT_EQ(name_set_add(&set, "g", "!defined(A)"), 1);
    ASSERT_EQ(name_set_add(&set, "g", ""), 1);
    ASSERT_EQ(name_set_add(&set, "g", "defined(A)"), 0);
    ASSERT_EQ(name_set_add(&set, "g", NULL), 0);
    ASSERT_EQ(name_set_add(&set, "g", ""), 0);
}

// The qualifier is no suffix of the name: neither runs into the other.
UTEST(name_set, a_qualifier_does_not_extend_the_name)
{
    zmap_FileSet set = {0};
    ASSERT_EQ(name_set_add(&set, "ab", "c"), 1);
    ASSERT_EQ(name_set_add(&set, "a", "bc"), 1);
    ASSERT_EQ(name_set_add(&set, "abc", NULL), 1);
}

// SPDX-License-Identifier: MIT
// Unit tests of the registry of enum variants (src/parser/utils/utils_symbol.c):
// find_enum_variant, find_enum_variant_of and enum_variants_of answer from indexes beside
// ctx->enum_variants, as a walk of the list, newest first, would.
#include "unit_parse.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "unit_test.h"

// A variant written alone is the one registered last of that name, whatever its enum.
UTEST(enum_variants, a_bare_variant_is_the_one_registered_last)
{
    parse_source("");
    ParserContext *ctx = parse_source_context();
    register_enum_variant(ctx, "None", "Slot", 0);
    register_enum_variant(ctx, "None", "Attribute", 1);
    EnumVariantReg *found = find_enum_variant(ctx, "None");
    ASSERT_TRUE(found != NULL);
    ASSERT_STREQ(found->enum_name, "Attribute");
    ASSERT_TRUE(find_enum_variant(ctx, "Missing") == NULL);
}

// A variant named with its enum is that enum's, though other enums have one of the name.
UTEST(enum_variants, a_qualified_variant_is_its_enums)
{
    parse_source("");
    ParserContext *ctx = parse_source_context();
    register_enum_variant(ctx, "None", "Slot", 3);
    register_enum_variant(ctx, "None", "Attribute", 7);
    EnumVariantReg *slot = find_enum_variant_of(ctx, "Slot", "None");
    ASSERT_TRUE(slot != NULL);
    ASSERT_EQ(slot->tag_id, 3);
    ASSERT_STREQ(slot->enum_name, "Slot");
    ASSERT_TRUE(find_enum_variant_of(ctx, "Slot", "Some") == NULL);
    ASSERT_TRUE(find_enum_variant_of(ctx, "Other", "None") == NULL);
    ASSERT_TRUE(find_enum_variant_of(ctx, NULL, "None") == NULL);
    // The key joins the two names: no enum and variant run into another pair.
    register_enum_variant(ctx, "c", "ab", 1);
    ASSERT_TRUE(find_enum_variant_of(ctx, "a", "bc") == NULL);
}

// An enum's variants come in the order of ctx->enum_variants, and only its own.
UTEST(enum_variants, the_variants_of_an_enum_are_in_list_order)
{
    parse_source("");
    ParserContext *ctx = parse_source_context();
    register_enum_variant(ctx, "Red", "Color", 0);
    register_enum_variant(ctx, "Up", "Way", 0);
    register_enum_variant(ctx, "Green", "Color", 1);
    register_enum_variant(ctx, "Blue", "Color", 2);
    const char *expected[] = {"Blue", "Green", "Red"};
    int count = 0;
    for (EnumVariantReg *r = enum_variants_of(ctx, "Color"); r; r = r->next_of_enum)
    {
        ASSERT_LT(count, 3);
        ASSERT_STREQ(r->variant_name, expected[count]);
        count++;
    }
    ASSERT_EQ(count, 3);
    ASSERT_TRUE(enum_variants_of(ctx, "Missing") == NULL);
}

// The variants of a parsed enum are registered under it.
UTEST(enum_variants, a_parsed_enum_registers_its_variants)
{
    parse_source("enum Shape { Circle, Square }\nenum Other { Square }\n");
    ParserContext *ctx = parse_source_context();
    ASSERT_TRUE(find_enum_variant_of(ctx, "Shape", "Circle") != NULL);
    ASSERT_TRUE(find_enum_variant_of(ctx, "Shape", "Square") != NULL);
    ASSERT_TRUE(find_enum_variant_of(ctx, "Other", "Circle") == NULL);
    int count = 0;
    for (EnumVariantReg *r = enum_variants_of(ctx, "Shape"); r; r = r->next_of_enum)
    {
        count++;
    }
    ASSERT_EQ(count, 2);
}

// A program of many enums, each with the same variant names, looks up each variant: a lookup
// must not walk every variant of every enum. 20,000 enums take milliseconds when each lookup
// costs the same, and seconds when each walks the list.
UTEST(enum_variants, lookups_among_many_enums_take_constant_time)
{
    parse_source("");
    ParserContext *ctx = parse_source_context();
    enum
    {
        ENUM_COUNT = 20000
    };
    static char names[ENUM_COUNT][24];
    for (int i = 0; i < ENUM_COUNT; i++)
    {
        snprintf(names[i], sizeof(names[i]), "Enum_%d", i);
        register_enum_variant(ctx, "Ok", names[i], 0);
        register_enum_variant(ctx, "Err", names[i], 1);
    }
    int found = 0;
    clock_t start = clock();
    for (int i = 0; i < ENUM_COUNT; i++)
    {
        EnumVariantReg *r = find_enum_variant_of(ctx, names[i], "Err");
        found += r && strcmp(r->enum_name, names[i]) == 0;
        found += enum_variants_of(ctx, names[i]) != NULL;
    }
    double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
    ASSERT_EQ(found, 2 * ENUM_COUNT);
    ASSERT_LT(seconds, 1.0);
}

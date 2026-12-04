// SPDX-License-Identifier: MIT
// Unit tests of src/utils/utils.c.
#include "utils/utils.h"
#include "parser/parser.h"
#include "utils/cmd.h"
#include <string.h>
#include "unit_test.h"

UTEST(str_join, several_parts)
{
    const char *parts[] = {"a", "b", "c", NULL};
    char out[32];
    str_join(out, sizeof(out), parts, ", ");
    ASSERT_STREQ("a, b, c", out);
}

UTEST(str_join, one_part_has_no_separator)
{
    const char *parts[] = {"only", NULL};
    char out[32];
    str_join(out, sizeof(out), parts, ", ");
    ASSERT_STREQ("only", out);
}

UTEST(str_join, no_parts_gives_an_empty_string)
{
    char out[8] = "junk";
    str_join(out, sizeof(out), NULL, ", ");
    ASSERT_STREQ("", out);
}

UTEST(str_join, truncates_to_the_buffer)
{
    const char *parts[] = {"abc", "def", NULL};
    char out[6];
    str_join(out, sizeof(out), parts, "-");
    ASSERT_STREQ("abc-d", out);
}

UTEST(str_appendf, appends_one_after_another)
{
    char out[32];
    size_t used = 0;
    ASSERT_TRUE(str_appendf(out, sizeof(out), &used, "fn %s(", "f"));
    ASSERT_TRUE(str_appendf(out, sizeof(out), &used, "%d, %d)", 1, 2));
    ASSERT_STREQ("fn f(1, 2)", out);
    ASSERT_EQ((size_t)10, used);
}

UTEST(str_appendf, cuts_to_the_buffer_and_stops_there)
{
    char out[8];
    size_t used = 0;
    ASSERT_FALSE(str_appendf(out, sizeof(out), &used, "%s", "abcdefghij"));
    ASSERT_STREQ("abcdefg", out);
    ASSERT_EQ((size_t)7, used);
    // A full buffer stays as it is: `used` cannot run past the end.
    ASSERT_FALSE(str_appendf(out, sizeof(out), &used, "%s", "xyz"));
    ASSERT_STREQ("abcdefg", out);
    ASSERT_EQ((size_t)7, used);
}

// Runs scan_build_directives on `src` with a fresh compiler, whose flags the test then reads.
static ZenCompiler *scan(const char *src)
{
    static ZenCompiler compiler;
    static ParserContext ctx;
    memset(&compiler, 0, sizeof(compiler));
    memset(&ctx, 0, sizeof(ctx));
    ctx.compiler = &compiler;
    ctx.config = &compiler.config;
    scan_build_directives(&ctx, src);
    return &compiler;
}

UTEST(scan_build_directives, include_adds_one_flag_per_path)
{
    ZenCompiler *c = scan("//> include: /opt/a/include   /opt/b/inc\n");
    ASSERT_STREQ("-I/opt/a/include -I/opt/b/inc", c->cflags);
}

UTEST(scan_build_directives, lib_adds_one_flag_per_path)
{
    ZenCompiler *c = scan("//> lib: /opt/a/lib /opt/b/lib\n");
    ASSERT_STREQ("-L/opt/a/lib -L/opt/b/lib", c->link_flags);
}

UTEST(scan_build_directives, framework_adds_one_flag_per_name)
{
    ZenCompiler *c = scan("//> framework:  Cocoa\tMetal\n");
    ASSERT_STREQ("-framework Cocoa -framework Metal", c->link_flags);
}

UTEST(scan_build_directives, a_path_longer_than_the_flags_is_cut_safely)
{
    char src[2100];
    int n = snprintf(src, sizeof(src), "//> include: /");
    memset(src + n, 'a', 2000);
    snprintf(src + n + 2000, sizeof(src) - (size_t)n - 2000, "\n");
    ZenCompiler *c = scan(src);
    ASSERT_LT(strlen(c->cflags), sizeof(c->cflags));
    ASSERT_EQ(0, strncmp(c->cflags, "-I/aaa", 6));
}

UTEST(xmalloc, costs_its_size_and_one_header)
{
    // The size is kept once, in the 16 bytes before the block that xrealloc reads; it was kept
    // twice, in 32.
    size_t before = g_arena.total_alloc;
    char *p = xmalloc(100);
    ASSERT_TRUE(p != NULL);
    ASSERT_EQ(before + 100 + 16, g_arena.total_alloc);
}

UTEST(xrealloc, keeps_the_contents)
{
    char *p = xmalloc(4);
    memcpy(p, "abc", 4);
    char *q = xrealloc(p, 64);
    ASSERT_STREQ("abc", q);
    ASSERT_TRUE(xrealloc(q, 8) == q);
}

UTEST(xcalloc, gives_zeroed_memory)
{
    int *values = xcalloc(8, sizeof(int));
    for (int i = 0; i < 8; i++)
    {
        ASSERT_EQ(0, values[i]);
    }
}

// The flags in `flags`, split as the command that runs the C compiler splits them, joined
// with '|'.
static void split_flags(const char *flags, char *out, size_t size)
{
    ArgList args;
    arg_list_init(&args);
    arg_list_add_from_string(&args, flags);
    out[0] = '\0';
    for (size_t i = 0; i < args.count; i++)
    {
        if (i > 0)
        {
            strncat(out, "|", size - strlen(out) - 1);
        }
        strncat(out, args.args[i], size - strlen(out) - 1);
    }
    arg_list_free(&args);
}

UTEST(append_flag, a_flag_with_spaces_stays_one_argument)
{
    char flags[256] = "-Wall";
    char split[256];
    append_flag(flags, sizeof(flags), "-I", "my dir");
    append_flag(flags, sizeof(flags), "-DGREETING=\"hello world\"", NULL);
    append_flag(flags, sizeof(flags), "-I", "C:\\my dir\\");
    append_flag(flags, sizeof(flags), "-O2", NULL);
    split_flags(flags, split, sizeof(split));
    ASSERT_STREQ("-Wall|-Imy dir|-DGREETING=\"hello world\"|-IC:\\my dir\\|-O2", split);
}

UTEST(append_flag_list, keeps_several_flags_apart)
{
    char flags[256] = "";
    char split[256];
    append_flag_list(flags, sizeof(flags), "-lm -lpthread");
    append_flag_list(flags, sizeof(flags), "-framework Cocoa");
    split_flags(flags, split, sizeof(split));
    ASSERT_STREQ("-lm|-lpthread|-framework|Cocoa", split);
}

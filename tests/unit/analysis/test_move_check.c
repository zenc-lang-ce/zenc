// SPDX-License-Identifier: MIT
// Unit tests of the move states of src/analysis/move_check.c: a state finds the entry of a
// path, in itself or in its parents, both while its list is short and once it is long enough
// to be indexed by name, and so does a clone of it.
#include "unit_parse.h"
#include "analysis/move_check.h"
#include <stdio.h>
#include <string.h>
#include <time.h>
#include "unit_test.h"

// A state with `count` paths `prefix_<i>` moved: move_state_merge_into marks each one moved in
// its target.
static MoveState *moved_paths(MoveState *parent, const char *prefix, int count)
{
    MoveState *src = move_state_create(NULL);
    for (int i = 0; i < count; i++)
    {
        char name[32];
        snprintf(name, sizeof(name), "%s_%d", prefix, i);
        MoveEntry *e = xcalloc(1, sizeof(MoveEntry));
        e->symbol_name = xstrdup(name);
        e->status = MOVE_STATE_MOVED;
        e->next = src->entries;
        src->entries = e;
    }
    MoveState *target = move_state_create(parent);
    // Something already in the target, so the merge marks it instead of cloning the source.
    MoveEntry *first = xcalloc(1, sizeof(MoveEntry));
    first->symbol_name = xstrdup("first");
    first->status = MOVE_STATE_VALID;
    target->entries = first;
    target->count = 1;
    move_state_merge_into(&target, src);
    return target;
}

static int all_moved(MoveState *state, const char *prefix, int count)
{
    for (int i = 0; i < count; i++)
    {
        char name[32];
        snprintf(name, sizeof(name), "%s_%d", prefix, i);
        if (get_move_status(state, name) != MOVE_STATE_MOVED)
        {
            return 0;
        }
    }
    return 1;
}

// A short state (walked) and a long one (indexed) answer alike.
UTEST(move_state, finds_moved_paths_in_short_and_long_states)
{
    int sizes[] = {3, 31, 32, 33, 500};
    for (int k = 0; k < 5; k++)
    {
        MoveState *state = moved_paths(NULL, "p", sizes[k]);
        ASSERT_EQ(state->count, sizes[k] + 1);
        ASSERT_TRUE(all_moved(state, "p", sizes[k]));
        ASSERT_EQ(get_move_status(state, "first"), MOVE_STATE_VALID);
        ASSERT_EQ(get_move_status(state, "missing"), MOVE_STATE_VALID);
    }
}

// A path is found in the parent of a state, and the state's own entry of it comes first.
UTEST(move_state, a_state_sees_its_parents_entries)
{
    MoveState *parent = moved_paths(NULL, "outer", 100);
    MoveState *child = moved_paths(parent, "inner", 40);
    ASSERT_TRUE(all_moved(child, "outer", 100));
    ASSERT_TRUE(all_moved(child, "inner", 40));
    ASSERT_EQ(get_move_status(parent, "inner_0"), MOVE_STATE_VALID);
}

// A clone has the entries of its source, indexed anew: marking one of them in the clone
// leaves the source as it was.
UTEST(move_state, a_clone_is_indexed_apart_from_its_source)
{
    MoveState *state = moved_paths(NULL, "p", 64);
    MoveState *clone = move_state_clone(state);
    ASSERT_EQ(clone->count, state->count);
    ASSERT_TRUE(all_moved(clone, "p", 64));

    // A path marked valid again (a reassignment) is found with its new status.
    ParserContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.move_state = clone;
    ZenSymbol sym;
    memset(&sym, 0, sizeof(sym));
    sym.name = "p_10";
    mark_symbol_valid(&ctx, &sym, NULL);
    ASSERT_EQ(get_move_status(clone, "p_10"), MOVE_STATE_VALID);
    ASSERT_EQ(get_move_status(state, "p_10"), MOVE_STATE_MOVED);
    ASSERT_EQ(clone->count, state->count);
}

// At the top level a state tracks every global, each one marked valid as it is declared:
// marking must not walk the ones before. 30,000 take milliseconds when each costs the same,
// and seconds when each walks the list.
UTEST(move_state, marking_many_paths_takes_linear_time)
{
    enum
    {
        PATH_COUNT = 30000
    };
    ParserContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.move_state = move_state_create(NULL);
    static char names[PATH_COUNT][24];
    ZenSymbol sym;
    memset(&sym, 0, sizeof(sym));
    clock_t start = clock();
    for (int i = 0; i < PATH_COUNT; i++)
    {
        snprintf(names[i], sizeof(names[i]), "global_%d", i);
        sym.name = names[i];
        mark_symbol_valid(&ctx, &sym, NULL);
    }
    double seconds = (double)(clock() - start) / CLOCKS_PER_SEC;
    ASSERT_EQ(ctx.move_state->count, PATH_COUNT);
    ASSERT_LT(seconds, 1.0);
}

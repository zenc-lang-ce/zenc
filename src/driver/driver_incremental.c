// SPDX-License-Identifier: MIT
// zc build --incremental: the C split into units (codegen_units.c) in a cache directory beside
// the output, and only the units whose text changed compiled again.
//
//   <output>.zc-cache/
//     zc-program.h, <unit>.c   the C of the last build, one file per unit
//     <unit>.o                 their objects
//     units.txt                the units of the last build: one that is gone is deleted
//     command.txt              the command that compiled them: another one compiles them all
//     new/                     where codegen writes; a file replaces the cached one if it differs
//
// A unit is compiled again when its text changed, when the header changed (every unit includes
// it), when the command changed, or when its object is missing (its last compilation failed).

#include "driver.h"
#include "../parser/parser.h"
#include "../codegen/codegen.h"
#include "../utils/cmd.h"
#include "../utils/colors.h"
#include "../platform/os.h"
#include <stdio.h>
#include <string.h>

const char *incremental_obstacle(ZenCompiler *compiler)
{
    CompilerConfig *cfg = &compiler->config;
    if (cfg->use_cpp || cfg->use_cuda || cfg->use_objc)
    {
        return "the C++, CUDA and Objective-C backends";
    }
    if (cfg->misra_mode)
    {
        return "--misra";
    }
    if (cfg->split_dir)
    {
        return "--split-c";
    }
    return NULL;
}

char *incremental_cache_dir(const char *outfile)
{
    size_t size = strlen(outfile) + sizeof(".zc-cache");
    char *dir = xmalloc(size);
    snprintf(dir, size, "%s.zc-cache", outfile);
    return dir;
}

static char *path_in(const char *dir, const char *name, const char *ext)
{
    size_t size = strlen(dir) + strlen(name) + strlen(ext) + 2;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/%s%s", dir, name, ext);
    return path;
}

// The whole content of `path` (`*len` bytes), or NULL when it cannot be read.
static char *read_whole_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f)
    {
        return NULL;
    }
    size_t cap = 1 << 16;
    char *buf = xmalloc(cap);
    *len = 0;
    size_t n;
    while ((n = fread(buf + *len, 1, cap - *len, f)) > 0)
    {
        *len += n;
        if (*len == cap)
        {
            cap *= 2;
            buf = xrealloc(buf, cap);
        }
    }
    fclose(f);
    return buf;
}

static int write_whole_file(const char *path, const char *text)
{
    FILE *f = fopen(path, "wb");
    if (!f)
    {
        return 0;
    }
    fputs(text, f);
    fclose(f);
    return 1;
}

// Whether the files `a` and `b` exist and hold the same bytes, read a chunk at a time.
static int same_contents(const char *a, const char *b)
{
    FILE *fa = fopen(a, "rb");
    FILE *fb = fa ? fopen(b, "rb") : NULL;
    int same = fa && fb;
    static char chunk_a[1 << 16];
    static char chunk_b[1 << 16];
    while (same)
    {
        size_t na = fread(chunk_a, 1, sizeof(chunk_a), fa);
        size_t nb = fread(chunk_b, 1, sizeof(chunk_b), fb);
        same = na == nb && memcmp(chunk_a, chunk_b, na) == 0;
        if (na == 0)
        {
            break;
        }
    }
    if (fa)
    {
        fclose(fa);
    }
    if (fb)
    {
        fclose(fb);
    }
    return same;
}

// Moves `fresh` over `cached` when their contents differ, or deletes it. 1 when `cached` changed.
static int replace_if_different(const char *fresh, const char *cached)
{
    if (same_contents(fresh, cached))
    {
        remove(fresh);
        return 0;
    }
    z_rename_replace(fresh, cached);
    return 1;
}

static int file_exists(const char *path)
{
    FILE *f = fopen(path, "rb");
    if (f)
    {
        fclose(f);
    }
    return f != NULL;
}

// The command a unit is compiled with, with the unit and its object left out: what decides
// whether the cached objects still serve.
static char *unit_command_text(ZenCompiler *compiler)
{
    ArgList args;
    arg_list_init(&args);
    build_unit_compile_arg_list(&args, "<object>", "<unit>", compiler);
    size_t size = 1;
    for (size_t i = 0; i < args.count; i++)
    {
        size += strlen(args.args[i]) + 1;
    }
    char *text = xmalloc(size);
    text[0] = '\0';
    for (size_t i = 0; i < args.count; i++)
    {
        strcat(text, args.args[i]);
        strcat(text, "\n");
    }
    arg_list_free(&args);
    return text;
}

static void print_command(ArgList *args)
{
    printf(COLOR_BOLD COLOR_BLUE "     Command" COLOR_RESET);
    for (size_t k = 0; k < args->count; k++)
    {
        printf(" %s", args->args[k]);
    }
    printf("\n");
}

int incremental_build(ZenCompiler *compiler, ParserContext *ctx, const char *outfile)
{
    char *cache = incremental_cache_dir(outfile);
    char *fresh_dir = path_in(cache, "new", "");
    int header_changed = replace_if_different(path_in(fresh_dir, "zc-program", ".h"),
                                              path_in(cache, "zc-program", ".h"));

    char *command = unit_command_text(compiler);
    size_t old_len = 0;
    char *old_command = read_whole_file(path_in(cache, "command", ".txt"), &old_len);
    int command_changed =
        !old_command || old_len != strlen(command) || memcmp(old_command, command, old_len) != 0;

    // The units of the last build that this one does not have.
    size_t units_len = 0;
    char *old_units = read_whole_file(path_in(cache, "units", ".txt"), &units_len);
    if (old_units)
    {
        old_units = xrealloc(old_units, units_len + 1);
        old_units[units_len] = '\0';
        for (char *line = strtok(old_units, "\n"); line; line = strtok(NULL, "\n"))
        {
            int kept = 0;
            for (CodegenUnit *unit = ctx->cg.split_units; unit && !kept; unit = unit->next)
            {
                kept = strcmp(unit->name, line) == 0;
            }
            if (!kept)
            {
                remove(path_in(cache, line, ".c"));
                remove(path_in(cache, line, ".c.o"));
            }
        }
    }

    int unit_count = 0;
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next)
    {
        unit_count++;
    }
    const char **objects = xmalloc(sizeof(char *) * (size_t)(unit_count + 1));
    char ***commands = xmalloc(sizeof(char **) * (size_t)(unit_count + 1));
    ArgList *command_lists = xcalloc((size_t)unit_count + 1, sizeof(ArgList));
    int stale = 0;
    size_t names_size = 1;
    int u = 0;
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next, u++)
    {
        char *source = path_in(cache, unit->name, ".c");
        objects[u] = path_in(cache, unit->name, ".c.o");
        int changed = replace_if_different(path_in(fresh_dir, unit->name, ".c"), source);
        names_size += strlen(unit->name) + 1;
        if (changed || header_changed || command_changed || !file_exists(objects[u]))
        {
            remove(objects[u]); // a failed compilation must not leave the old object
            arg_list_init(&command_lists[stale]);
            build_unit_compile_arg_list(&command_lists[stale], objects[u], source, compiler);
            commands[stale] = command_lists[stale].args;
            stale++;
        }
    }

    char *names = xmalloc(names_size);
    names[0] = '\0';
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next)
    {
        strcat(names, unit->name);
        strcat(names, "\n");
    }
    write_whole_file(path_in(cache, "units", ".txt"), names);
    write_whole_file(path_in(cache, "command", ".txt"), command);

    if (compiler->config.verbose)
    {
        printf(COLOR_BOLD COLOR_GREEN "   Compiling" COLOR_RESET " %d of %d units in %s\n", stale,
               unit_count, cache);
        for (int i = 0; i < stale; i++)
        {
            print_command(&command_lists[i]);
        }
    }
    int failed = z_run_commands((char *const *const *)commands, stale, z_cpu_count(), NULL);
    for (int i = 0; i < stale; i++)
    {
        arg_list_free(&command_lists[i]);
    }
    if (failed)
    {
        return 1;
    }

    ArgList link;
    arg_list_init(&link);
    build_link_arg_list(&link, outfile, objects, (size_t)unit_count, compiler);
    if (compiler->config.verbose)
    {
        print_command(&link);
    }
    int ret = arg_run(&link);
    arg_list_free(&link);
    return ret != 0;
}

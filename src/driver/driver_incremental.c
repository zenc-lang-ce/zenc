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
//
// Before the analysis, incremental_choose_clean_units decides which units codegen need not write
// again (their cached C serves), from what modules.txt and instances.txt say of the last build:
//   modules.txt     per module: its unit, the hash of its text and of its interface (its text
//                   without the bodies of its functions and tests, BodyExtent)
//   instances.txt   per unit of instances: the hash of the instances it holds
//   identity.txt    the compiler (version, size and date of its binary) and its command
// A module's unit is clean when its text did not change; an instance unit, when its instances
// are the same. Nothing is clean when an interface changed (a body may use what changed), a
// module came or went, or the identity changed. Both files are written after a build succeeds.

#include "driver.h"
#include "../parser/parser.h"
#include "../codegen/codegen.h"
#include "../utils/cmd.h"
#include "../utils/colors.h"
#include "../platform/os.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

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

static uint64_t hash_bytes(const char *data, size_t len, uint64_t hash)
{
    for (size_t i = 0; i < len; i++)
    {
        hash = (hash ^ (unsigned char)data[i]) * 1099511628211ULL; // FNV-1a
    }
    return hash;
}

static uint64_t hash_text(const char *text)
{
    return hash_bytes(text, strlen(text), 14695981039346656037ULL);
}

static int compare_extents(const void *a, const void *b)
{
    const BodyExtent *x = *(const BodyExtent *const *)a;
    const BodyExtent *y = *(const BodyExtent *const *)b;
    return (x->start > y->start) - (x->start < y->start);
}

// The hash of what other modules see of `source`: its text without its private bodies.
static uint64_t interface_hash(ParserContext *ctx, ParsedSource *source)
{
    int count = 0;
    for (BodyExtent *e = ctx->body_extents; e; e = e->next)
    {
        count += e->text == source->text;
    }
    BodyExtent **extents = xmalloc(sizeof(BodyExtent *) * (size_t)(count + 1));
    int n = 0;
    for (BodyExtent *e = ctx->body_extents; e; e = e->next)
    {
        if (e->text == source->text)
        {
            extents[n++] = e;
        }
    }
    qsort(extents, (size_t)n, sizeof(BodyExtent *), compare_extents);
    uint64_t hash = 14695981039346656037ULL;
    int at = 0;
    for (int i = 0; i < n; i++)
    {
        if (extents[i]->start > at)
        {
            hash = hash_bytes(source->text + at, (size_t)(extents[i]->start - at), hash);
        }
        if (extents[i]->end > at)
        {
            at = extents[i]->end;
        }
    }
    return hash_bytes(source->text + at, strlen(source->text + at), hash);
}

// The compiler that wrote the cache and how it compiles: another one writes another C.
static char *compiler_identity(ZenCompiler *compiler)
{
    char exe[MAX_PATH_SIZE];
    z_get_executable_file(exe, sizeof(exe));
    struct stat st;
    long long size = 0;
    long long mtime = 0;
    if (stat(exe, &st) == 0)
    {
        size = (long long)st.st_size;
        mtime = (long long)st.st_mtime;
    }
    char *command = unit_command_text(compiler);
    size_t len = strlen(command) + 128;
    char *identity = xmalloc(len);
    snprintf(identity, len, "%s %lld %lld\n%s", ZEN_VERSION, size, mtime, command);
    return identity;
}

// The fingerprints of this build, kept for incremental_build to save once it succeeds.
static char *pending_modules;
static char *pending_instances;
static char *pending_identity;

static void add_instance(char ***units, uint64_t **hashes, int *count, const char *unit,
                         const char *name)
{
    int i = 0;
    while (i < *count && strcmp((*units)[i], unit) != 0)
    {
        i++;
    }
    if (i == *count)
    {
        *units = xrealloc(*units, sizeof(char *) * (size_t)(*count + 1));
        *hashes = xrealloc(*hashes, sizeof(uint64_t) * (size_t)(*count + 1));
        (*units)[i] = xstrdup(unit);
        (*hashes)[i] = 0;
        (*count)++;
    }
    (*hashes)[i] += hash_text(name); // a sum: the order the instances come in does not matter
}

// Whether `line` (`<unit> <hash>...`) is in `table`, the text of a manifest.
static int manifest_has(const char *table, const char *line)
{
    size_t len = strlen(line);
    for (const char *p = table; p && *p;)
    {
        const char *end = strchr(p, '\n');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (n == len && strncmp(p, line, len) == 0)
        {
            return 1;
        }
        p = end ? end + 1 : p + n;
    }
    return 0;
}

static int count_lines(const char *text)
{
    int n = 0;
    for (const char *p = text; p && *p; p++)
    {
        n += *p == '\n';
    }
    return n;
}

void incremental_choose_clean_units(ZenCompiler *compiler, ParserContext *ctx, const char *outfile)
{
    char *cache = incremental_cache_dir(outfile);
    ctx->cg.clean_units = NULL;
    ctx->cg.clean_unit_count = 0;

    // This build's modules: `<unit> <text hash> <interface hash>`.
    size_t size = 1;
    int module_count = 0;
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next)
    {
        size += strlen(module_unit(ctx, s->path)) + 48;
        module_count++;
    }
    char *modules = xmalloc(size);
    modules[0] = '\0';
    char **module_lines = xmalloc(sizeof(char *) * (size_t)(module_count + 1));
    char **module_units = xmalloc(sizeof(char *) * (size_t)(module_count + 1));
    int m = 0;
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next, m++)
    {
        char line[1024];
        snprintf(line, sizeof(line), "%s %016llx %016llx", module_unit(ctx, s->path),
                 (unsigned long long)hash_text(s->text),
                 (unsigned long long)interface_hash(ctx, s));
        module_lines[m] = xstrdup(line);
        module_units[m] = xstrdup(module_unit(ctx, s->path));
        strcat(modules, line);
        strcat(modules, "\n");
    }

    // The instances of each instance unit, and the tuples, which every one of them may hold.
    char **inst_units = NULL;
    uint64_t *inst_hashes = NULL;
    int inst_count = 0;
    for (ASTNode *fn = ctx->instantiated_funcs; fn; fn = fn->next)
    {
        const char *name = fn->kind == NODE_FUNCTION     ? function_c_name(fn)
                           : fn->kind == NODE_IMPL       ? type_impl_name(fn->impl.target)
                           : fn->kind == NODE_IMPL_TRAIT ? type_impl_name(fn->impl_trait.target)
                                                         : "?";
        add_instance(&inst_units, &inst_hashes, &inst_count, declaration_unit(ctx, fn), name);
    }
    for (ASTNode *st = ctx->instantiated_structs; st; st = st->next)
    {
        add_instance(&inst_units, &inst_hashes, &inst_count, declaration_unit(ctx, st),
                     declared_type_c_name(st));
    }
    uint64_t tuples = 0;
    for (TupleType *tup = ctx->used_tuples; tup; tup = tup->next)
    {
        tuples += hash_text(type_mangle_spelling(tup->type));
    }
    char *instances = xmalloc((size_t)inst_count * 64 + 1);
    instances[0] = '\0';
    for (int i = 0; i < inst_count; i++)
    {
        char line[128];
        snprintf(line, sizeof(line), "%s %016llx\n", inst_units[i],
                 (unsigned long long)(inst_hashes[i] + tuples));
        strcat(instances, line);
    }

    pending_modules = modules;
    pending_instances = instances;
    pending_identity = compiler_identity(compiler);

    size_t len = 0;
    char *old_identity = read_whole_file(path_in(cache, "identity", ".txt"), &len);
    if (old_identity)
    {
        old_identity = xrealloc(old_identity, len + 1);
        old_identity[len] = '\0';
    }
    char *old_modules = read_whole_file(path_in(cache, "modules", ".txt"), &len);
    if (old_modules)
    {
        old_modules = xrealloc(old_modules, len + 1);
        old_modules[len] = '\0';
    }
    char *old_instances = read_whole_file(path_in(cache, "instances", ".txt"), &len);
    if (old_instances)
    {
        old_instances = xrealloc(old_instances, len + 1);
        old_instances[len] = '\0';
    }
    if (!old_identity || !old_modules || !old_instances ||
        strcmp(old_identity, pending_identity) != 0 || count_lines(old_modules) != module_count ||
        ctx->config->extra_files.length > 0)
    {
        return;
    }

    // Every module must have the same interface; then a module whose text is the same, and an
    // instance unit with the same instances, need not be written again.
    char **clean = xmalloc(sizeof(char *) * (size_t)(module_count + inst_count + 1));
    int clean_count = 0;
    for (int i = 0; i < module_count; i++)
    {
        char unit[512];
        unsigned long long text_hash = 0;
        unsigned long long iface_hash = 0;
        sscanf(module_lines[i], "%511s %llx %llx", unit, &text_hash, &iface_hash);
        int same_interface = 0;
        for (const char *p = old_modules; *p && !same_interface;)
        {
            char old_unit[512];
            unsigned long long old_text = 0;
            unsigned long long old_iface = 0;
            if (sscanf(p, "%511s %llx %llx", old_unit, &old_text, &old_iface) == 3)
            {
                same_interface = strcmp(old_unit, unit) == 0 && old_iface == iface_hash;
            }
            const char *end = strchr(p, '\n');
            p = end ? end + 1 : p + strlen(p);
        }
        if (!same_interface)
        {
            return; // an interface changed, or a module is new: everything is written
        }
        if (manifest_has(old_modules, module_lines[i]) &&
            file_exists(path_in(cache, module_units[i], ".c")))
        {
            clean[clean_count++] = module_units[i];
        }
    }
    for (int i = 0; i < inst_count; i++)
    {
        char line[128];
        snprintf(line, sizeof(line), "%s %016llx", inst_units[i],
                 (unsigned long long)(inst_hashes[i] + tuples));
        if (manifest_has(old_instances, line) && file_exists(path_in(cache, inst_units[i], ".c")))
        {
            clean[clean_count++] = inst_units[i];
        }
    }
    ctx->cg.clean_units = clean;
    ctx->cg.clean_unit_count = clean_count;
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
        // A clean unit was not written again: its cached C serves.
        int changed =
            !unit->clean && replace_if_different(path_in(fresh_dir, unit->name, ".c"), source);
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
        printf(COLOR_BOLD COLOR_GREEN "   Compiling" COLOR_RESET
                                      " %d of %d units in %s (%d not written again)\n",
               stale, unit_count, cache, ctx->cg.clean_unit_count);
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
        remove(path_in(cache, "identity", ".txt")); // the next build writes every unit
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
    if (ret != 0)
    {
        remove(path_in(cache, "identity", ".txt"));
        return 1;
    }
    if (pending_identity)
    {
        write_whole_file(path_in(cache, "modules", ".txt"), pending_modules);
        write_whole_file(path_in(cache, "instances", ".txt"), pending_instances);
        write_whole_file(path_in(cache, "identity", ".txt"), pending_identity);
    }
    return 0;
}

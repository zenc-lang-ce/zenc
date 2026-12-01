// SPDX-License-Identifier: MIT
// zc build --incremental: the C split into units (codegen_units.c) in a cache directory beside
// the output, and only the units whose text changed compiled again.
//
//   <output>.zc-cache/
//     zc-types.h, <unit>.h,    the C of the last build: the header of types, the header of
//     <unit>.c                 prototypes and the file of each unit (codegen_units.c)
//     <unit>.o                 their objects
//     units.txt                the units of the last build: one that is gone is deleted
//     command.txt              the command that compiled them: another one compiles them all
//     files.txt                the hash of each unit and header of prototypes: codegen writes them
//                              in memory, and only those whose hash changed are written here
//     new/                     where codegen writes the header of types; it replaces the cached
//                              one if it differs
//
// A unit is compiled again when its text changed, when a header it includes changed, when the
// command changed, or when its object is missing (its last compilation failed).
//
// Before the analysis, incremental_choose_clean_units decides which units codegen need not write
// again (their cached C serves), from what modules.txt and instances.txt say of the last build:
//   modules.txt     per module: its unit, the hash of its text and of its interface (its text
//                   without the bodies of its functions and tests, BodyExtent)
//   instances.txt   per unit of instances: the hash of the instances it holds
//   identity.txt    the compiler (version, size and date of its binary), its command and what
//                   changes its diagnostics (--json, -W...)
//   <unit>.warnings the warnings the analysis and codegen gave for that unit, printed again
//                   when the unit is clean (the first line counts them)
// A module's unit is clean when its text did not change and it sees no module whose interface
// changed (a body may use what changed); an instance unit, when its instances are the same and
// no interface changed. Nothing is clean when a module is gone, when a module with an impl for
// a type of another module changed its interface, or when the identity changed. The manifest
// files are written after a build succeeds.

#include "driver.h"
#include "../parser/parser.h"
#include "../codegen/codegen.h"
#include "../utils/cmd.h"
#include "../utils/colors.h"
#include "../platform/os.h"
#include "../diagnostics/diagnostics.h"
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

const char *incremental_obstacle(ZenCompiler *compiler, ParserContext *ctx)
{
    CompilerConfig *cfg = &compiler->config;
    // The C of `raw` blocks and included headers goes to every unit: one definition with
    // external linkage there would be defined once per unit.
    if (ctx->c_external_definition)
    {
        size_t size =
            strlen(ctx->c_external_definition) + strlen(ctx->c_external_definition_file) + 128;
        char *reason = xmalloc(size);
        snprintf(reason, size,
                 "`%s`, which C code defines with external linkage at %s:%d (make it static, or "
                 "move it to a .c file)",
                 ctx->c_external_definition, ctx->c_external_definition_file,
                 ctx->c_external_definition_line);
        return reason;
    }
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

static uint64_t hash_bytes(const char *data, size_t len, uint64_t hash)
{
    for (size_t i = 0; i < len; i++)
    {
        hash = (hash ^ (unsigned char)data[i]) * 1099511628211ULL; // FNV-1a
    }
    return hash;
}

// Appends `line` and a newline to the growing text `*out`.
static void append_line(char **out, size_t *cap, const char *line)
{
    size_t need = strlen(*out) + strlen(line) + 2;
    if (need > *cap)
    {
        while (*cap < need)
        {
            *cap *= 2;
        }
        *out = xrealloc(*out, *cap);
    }
    strcat(*out, line);
    strcat(*out, "\n");
}

// The line of `files.txt` for `name` + `ext` in `table`, or NULL.
static const char *file_line(const char *table, const char *name, const char *ext)
{
    size_t name_len = strlen(name);
    size_t ext_len = strlen(ext);
    for (const char *p = table; p && *p;)
    {
        const char *end = strchr(p, '\n');
        if (strncmp(p, name, name_len) == 0 && strncmp(p + name_len, ext, ext_len) == 0 &&
            p[name_len + ext_len] == ' ')
        {
            return p;
        }
        p = end ? end + 1 : p + strlen(p);
    }
    return NULL;
}

// A clean unit keeps the line its file had.
static void keep_file_line(const char *name, const char *ext, const char *old_files, char **files,
                           size_t *cap)
{
    const char *line = file_line(old_files, name, ext);
    if (line)
    {
        const char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line) : strlen(line);
        char *copy = xmalloc(n + 1);
        memcpy(copy, line, n);
        copy[n] = '\0';
        append_line(files, cap, copy);
    }
}

// Writes `text` to `<cache>/<name><ext>` unless the last build wrote the same (its hash in
// `old_files`, and the file is there). 1 when it wrote it.
static int save_if_changed(const char *cache, const char *name, const char *ext, const char *text,
                           size_t length, const char *old_files, char **files, size_t *cap)
{
    char line[600];
    snprintf(line, sizeof(line), "%s%s %016llx", name, ext,
             (unsigned long long)hash_bytes(text ? text : "", length, 14695981039346656037ULL));
    append_line(files, cap, line);
    const char *old = file_line(old_files, name, ext);
    size_t line_len = strlen(line);
    char *path = path_in(cache, name, ext);
    if (old && strncmp(old, line, line_len) == 0 && (old[line_len] == '\n' || !old[line_len]) &&
        file_exists(path))
    {
        return 0;
    }
    FILE *f = fopen(path, "wb");
    if (f)
    {
        fwrite(text, 1, length, f);
        fclose(f);
    }
    return 1;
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
    size_t len = strlen(command) + 192;
    char *identity = xmalloc(len);
    CompilerConfig *cfg = &compiler->config;
    snprintf(identity, len, "%s %lld %lld\njson=%d mask=%llx werror=%d quiet=%d\n%s", ZEN_VERSION,
             size, mtime, compiler->diag_consumer == diag_render_json,
             (unsigned long long)cfg->diag_mask, cfg->warn_as_errors, cfg->quiet, command);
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

// The warnings of this build, by unit.
typedef struct RecordedWarnings
{
    char *unit;
    char *text;
    size_t len;
    int count;
    struct RecordedWarnings *next;
} RecordedWarnings;

static RecordedWarnings *recorded;
static ParserContext *recording_ctx;
static ZenCompiler *recording_compiler;
static DiagConsumer outer_consumer;
static void *outer_data;
static const char *checking_instance_unit; ///< The instance unit being analyzed, or NULL.

static RecordedWarnings *recorded_for(const char *unit)
{
    for (RecordedWarnings *r = recorded; r; r = r->next)
    {
        if (strcmp(r->unit, unit) == 0)
        {
            return r;
        }
    }
    RecordedWarnings *r = xcalloc(1, sizeof(RecordedWarnings));
    r->unit = xstrdup(unit);
    r->next = recorded;
    recorded = r;
    return r;
}

// Prints `d` as the build prints it, and keeps the text for its unit: the one codegen writes,
// the instance unit being analyzed, or else the module of its file.
static void record_diagnostic(void *data, const ZenDiagnostic *d)
{
    (void)data;
    FILE *tmp = z_tmpfile();
    DiagConsumer render = outer_consumer ? outer_consumer : diag_render_text;
    if (!tmp)
    {
        render(outer_data, d);
        return;
    }
    render(tmp, d);
    long size = ftell(tmp);
    if (size < 0)
    {
        fclose(tmp);
        render(outer_data, d);
        return;
    }
    rewind(tmp);
    char *text = xmalloc((size_t)size + 1);
    size_t n = fread(text, 1, (size_t)size, tmp);
    fclose(tmp);
    fwrite(text, 1, n, stderr);
    if (d->is_error)
    {
        return; // a build with errors saves nothing
    }
    ParserContext *ctx = recording_ctx;
    const char *unit = ctx->cg.current_unit     ? ctx->cg.current_unit
                       : checking_instance_unit ? checking_instance_unit
                                                : module_unit(ctx, d->token.file);
    RecordedWarnings *r = recorded_for(unit);
    r->text = xrealloc(r->text, r->len + n + 1);
    memcpy(r->text + r->len, text, n);
    r->len += n;
    r->text[r->len] = '\0';
    r->count++;
}

void incremental_start_recording(ZenCompiler *compiler, ParserContext *ctx)
{
    // Only a renderer (JSON or text) is wrapped: another consumer (the REPL's) counts by itself.
    if (compiler->diag_consumer && compiler->diag_consumer != diag_render_json)
    {
        return;
    }
    recording_ctx = ctx;
    recording_compiler = compiler;
    outer_consumer = compiler->diag_consumer;
    outer_data = compiler->diag_consumer_data;
    compiler->diag_consumer = record_diagnostic;
    compiler->diag_consumer_data = NULL;
}

static void stop_recording(void)
{
    if (recording_compiler)
    {
        recording_compiler->diag_consumer = outer_consumer;
        recording_compiler->diag_consumer_data = outer_data;
    }
}

int incremental_skips_declaration(ParserContext *ctx, ASTNode *node)
{
    const char *unit = declaration_unit(ctx, node);
    checking_instance_unit = strncmp(unit, "zc-inst-", 8) == 0 ? unit : NULL;
    return cg_unit_is_clean(ctx, unit);
}

// Prints again the warnings the last build gave for the clean units.
static void replay_warnings(ZenCompiler *compiler, ParserContext *ctx, const char *cache)
{
    for (int i = 0; i < ctx->cg.clean_unit_count; i++)
    {
        size_t len = 0;
        char *text = read_whole_file(path_in(cache, ctx->cg.clean_units[i], ".warnings"), &len);
        if (!text || len == 0)
        {
            continue;
        }
        text = xrealloc(text, len + 1);
        text[len] = '\0';
        char *body = strchr(text, '\n');
        if (!body)
        {
            continue;
        }
        compiler->warning_count += (int)strtol(text, NULL, 10);
        fputs(body + 1, stderr);
    }
}

// Saves the warnings of each unit this build wrote, for a later build that finds it clean.
static void save_warnings(ParserContext *ctx, const char *cache)
{
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next)
    {
        if (unit->clean)
        {
            continue;
        }
        char *path = path_in(cache, unit->name, ".warnings");
        RecordedWarnings *r = NULL;
        for (RecordedWarnings *w = recorded; w && !r; w = w->next)
        {
            r = strcmp(w->unit, unit->name) == 0 ? w : NULL;
        }
        if (!r)
        {
            remove(path);
            continue;
        }
        FILE *f = fopen(path, "wb");
        if (f)
        {
            fprintf(f, "%d\n", r->count);
            fwrite(r->text, 1, r->len, f);
            fclose(f);
        }
    }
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
    const char **module_paths = xmalloc(sizeof(char *) * (size_t)(module_count + 1));
    int m = 0;
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next, m++)
    {
        char line[1024];
        snprintf(line, sizeof(line), "%s %016llx %016llx", module_unit(ctx, s->path),
                 (unsigned long long)hash_text(s->text),
                 (unsigned long long)interface_hash(ctx, s));
        module_lines[m] = xstrdup(line);
        module_units[m] = xstrdup(module_unit(ctx, s->path));
        module_paths[m] = s->path;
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
        strcmp(old_identity, pending_identity) != 0 || ctx->config->extra_files.length > 0)
    {
        return;
    }

    // A module that is gone may have been seen by any other: everything is written.
    for (const char *p = old_modules; *p;)
    {
        char old_unit[512];
        if (sscanf(p, "%511s", old_unit) == 1)
        {
            int still = 0;
            for (int i = 0; i < module_count && !still; i++)
            {
                still = strcmp(module_units[i], old_unit) == 0;
            }
            if (!still)
            {
                return;
            }
        }
        const char *end = strchr(p, '\n');
        p = end ? end + 1 : p + strlen(p);
    }

    // The modules whose interface changed (or that are new).
    int *interface_changed = xcalloc((size_t)module_count + 1, sizeof(int));
    int any_interface_changed = 0;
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
        interface_changed[i] = !same_interface;
        any_interface_changed |= !same_interface;
    }

    // An impl for a type of another module acts where nothing imports it (a method, a trait
    // conversion): when its module's interface changed, everything is written.
    for (StructRef *ref = ctx->parsed_impls_list; ref && any_interface_changed; ref = ref->next)
    {
        ASTNode *impl = ref->node;
        if (!impl || (impl->kind != NODE_IMPL && impl->kind != NODE_IMPL_TRAIT))
        {
            continue;
        }
        Type *target = impl->kind == NODE_IMPL ? impl->impl.target : impl->impl_trait.target;
        const char *file = impl->kind == NODE_IMPL ? impl->impl.target_token.file
                                                   : impl->impl_trait.target_token.file;
        ASTNode *type_decl = target ? find_struct_def(ctx, type_impl_name(target)) : NULL;
        const char *unit = module_unit(ctx, file);
        if (type_decl && strcmp(module_unit(ctx, type_decl->token.file), unit) == 0)
        {
            continue; // an impl beside its type
        }
        for (int i = 0; i < module_count; i++)
        {
            if (interface_changed[i] && strcmp(module_units[i], unit) == 0)
            {
                return;
            }
        }
    }

    // Clean: a module with the same text that sees no module whose interface changed (imports
    // are transitive: file_sees follows them), and an instance unit with the same instances when
    // no interface changed.
    char **clean = xmalloc(sizeof(char *) * (size_t)(module_count + inst_count + 1));
    int clean_count = 0;
    for (int i = 0; i < module_count; i++)
    {
        int dirty = interface_changed[i] || !manifest_has(old_modules, module_lines[i]) ||
                    !file_exists(path_in(cache, module_units[i], ".c"));
        if (!dirty && any_interface_changed)
        {
            const char **seen = NULL;
            int seen_count = files_seen_from(ctx, module_paths[i], &seen);
            for (int j = 0; j < module_count && !dirty; j++)
            {
                for (int k = 0; k < seen_count && interface_changed[j] && !dirty; k++)
                {
                    dirty = strcmp(seen[k], module_paths[j]) == 0;
                }
            }
        }
        if (!dirty)
        {
            clean[clean_count++] = module_units[i];
        }
    }
    for (int i = 0; i < inst_count; i++)
    {
        char line[128];
        snprintf(line, sizeof(line), "%s %016llx", inst_units[i],
                 (unsigned long long)(inst_hashes[i] + tuples));
        if (!any_interface_changed && manifest_has(old_instances, line) &&
            file_exists(path_in(cache, inst_units[i], ".c")))
        {
            clean[clean_count++] = inst_units[i];
        }
    }
    ctx->cg.clean_units = clean;
    ctx->cg.clean_unit_count = clean_count;
    replay_warnings(compiler, ctx, cache);
}

int incremental_build(ZenCompiler *compiler, ParserContext *ctx, const char *outfile)
{
    stop_recording();
    char *cache = incremental_cache_dir(outfile);
    char *fresh_dir = path_in(cache, "new", "");
    // The headers whose text changed: the units that include one are compiled again.
    int header_count = 1;
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        header_count++;
    }
    const char **changed_headers = xmalloc(sizeof(char *) * (size_t)(header_count + 1));
    int changed_header_count = 0;
    if (replace_if_different(path_in(fresh_dir, "zc-types", ".h"),
                             path_in(cache, "zc-types", ".h")))
    {
        changed_headers[changed_header_count++] = "zc-types";
    }
    // The units and headers of prototypes are in memory: written when their hash changed.
    size_t files_len = 0;
    char *old_files = read_whole_file(path_in(cache, "files", ".txt"), &files_len);
    if (old_files)
    {
        old_files = xrealloc(old_files, files_len + 1);
        old_files[files_len] = '\0';
    }
    size_t files_cap = 256;
    char *files = xmalloc(files_cap);
    files[0] = '\0';
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        if (save_if_changed(cache, h->name, ".h", h->text, h->length, old_files, &files,
                            &files_cap))
        {
            changed_headers[changed_header_count++] = h->name;
        }
    }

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
                remove(path_in(cache, line, ".h"));
                remove(path_in(cache, line, ".warnings"));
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
        int changed = unit->clean
                          ? (keep_file_line(unit->name, ".c", old_files, &files, &files_cap), 0)
                          : save_if_changed(cache, unit->name, ".c", unit->text, unit->length,
                                            old_files, &files, &files_cap);
        names_size += strlen(unit->name) + 1;
        int sees_change = 0;
        for (int i = 0; i < unit->include_count && !sees_change; i++)
        {
            for (int k = 0; k < changed_header_count && !sees_change; k++)
            {
                sees_change = strcmp(unit->includes[i], changed_headers[k]) == 0;
            }
        }
        if (changed || sees_change || command_changed || !file_exists(objects[u]))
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
    write_whole_file(path_in(cache, "files", ".txt"), files);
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
        save_warnings(ctx, cache);
        write_whole_file(path_in(cache, "modules", ".txt"), pending_modules);
        write_whole_file(path_in(cache, "instances", ".txt"), pending_instances);
        write_whole_file(path_in(cache, "identity", ".txt"), pending_identity);
    }
    return 0;
}

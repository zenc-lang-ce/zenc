// SPDX-License-Identifier: MIT
// The C split into units (--split-c DIR): a header of types, zc-types.h, with what every unit
// needs (types, the small functions as `static inline`, the drop glue), a header of prototypes per
// module and per group of generic instances (`<unit>.h`: its functions, `extern` globals and
// vtables), and one file per module and per group of instances. A unit includes zc-types.h, the
// prototypes of the modules it may call (those it sees through its imports, the standard
// library, and those with an impl for another module's type) and those of the instances: a
// signature that changes recompiles only the units that may call it. Codegen writes as it
// does for one file; before each declaration it says where it goes (cg_use_unit), so each file
// keeps the order the declarations have in one file. With one file, nothing here does anything.
// The units and the headers of prototypes are written in memory: --split-c saves them all
// (cg_save_split_files), --incremental only those that changed.

#include "codegen.h"
#include "../parser/parser.h"
#include "../platform/os.h"
#include <stdint.h>
#include <string.h>

enum
{
    INSTANCE_UNITS = 8 ///< Generic instances are spread over this many units, by their name.
};

int cg_is_split(ParserContext *ctx)
{
    return ctx->config->split_dir != NULL;
}

const char *header_definition_prefix(ParserContext *ctx)
{
    return cg_is_split(ctx) ? "static inline " : "";
}

static void cg_write_to(ParserContext *ctx, FILE *file);

// A file of the split C written in memory (a temporary file on Windows and in the APE build,
// whose C libraries do not declare open_memstream); close_split_text gives its text.
#if ZC_OS_WINDOWS || defined(__COSMOPOLITAN__)
#define SPLIT_TEXT_IN_TMPFILE 1
#else
#define SPLIT_TEXT_IN_TMPFILE 0
#endif

static FILE *open_split_text(char **text, size_t *length)
{
#if SPLIT_TEXT_IN_TMPFILE
    *text = NULL;
    *length = 0;
    return z_tmpfile();
#else
    return open_memstream(text, length);
#endif
}

static void close_split_text(FILE *file, char **text, size_t *length)
{
#if SPLIT_TEXT_IN_TMPFILE
    long size = ftell(file);
    if (size < 0)
    {
        zfatal("could not read back the C written to a temporary file");
        size = 0;
    }
    rewind(file);
    *text = xmalloc((size_t)size + 1);
    *length = fread(*text, 1, (size_t)size, file);
    (*text)[*length] = '\0';
#else
    (void)text; // open_memstream fills them when the file closes
    (void)length;
#endif
    fclose(file);
}

static char *split_path(ParserContext *ctx, const char *name, const char *ext)
{
    size_t size = strlen(ctx->config->split_dir) + strlen(name) + strlen(ext) + 2;
    char *path = xmalloc(size);
    snprintf(path, size, "%s/%s%s", ctx->config->split_dir, name, ext);
    return path;
}

static void open_prototype_header(ParserContext *ctx, const char *name)
{
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        if (strcmp(h->name, name) == 0)
        {
            return;
        }
    }
    CodegenHeader *h = xcalloc(1, sizeof(CodegenHeader));
    h->name = xstrdup(name);
    h->file = open_split_text(&h->text, &h->length);
    if (!h->file)
    {
        zfatal("could not write the header '%s'", name);
    }
    fprintf(h->file, "#pragma once\n");
    h->next = ctx->cg.split_headers;
    ctx->cg.split_headers = h;
}

void cg_begin_split(ParserContext *ctx)
{
    if (!cg_is_split(ctx))
    {
        return;
    }
    ctx->cg.split_header = ctx->cg.emitter.file;
    ctx->cg.split_units = NULL;
    ctx->cg.split_headers = NULL;
    // Every header a unit may include exists, even empty.
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next)
    {
        open_prototype_header(ctx, module_unit(ctx, s->path));
    }
    for (int i = 0; i < INSTANCE_UNITS; i++)
    {
        char name[24]; // "zc-inst-" and any int
        snprintf(name, sizeof(name), "zc-inst-%d", i);
        open_prototype_header(ctx, name);
    }
}

void cg_use_prototypes(ParserContext *ctx, const char *unit)
{
    if (!cg_is_split(ctx))
    {
        return;
    }
    open_prototype_header(ctx, unit);
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        if (strcmp(h->name, unit) == 0)
        {
            cg_write_to(ctx, h->file);
            ctx->cg.current_unit = NULL;
            return;
        }
    }
}

int cg_has_foreign_impl(ParserContext *ctx, const char *unit)
{
    if (!ctx->cg.foreign_impls_known)
    {
        ctx->cg.foreign_impls_known = 1;
        for (StructRef *ref = ctx->parsed_impls_list; ref; ref = ref->next)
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
            const char *impl_unit = module_unit(ctx, file);
            if (type_decl && strcmp(module_unit(ctx, type_decl->token.file), impl_unit) == 0)
            {
                continue; // beside its type
            }
            ctx->cg.foreign_impl_units =
                xrealloc(ctx->cg.foreign_impl_units,
                         sizeof(char *) * (size_t)(ctx->cg.foreign_impl_unit_count + 1));
            ctx->cg.foreign_impl_units[ctx->cg.foreign_impl_unit_count++] = xstrdup(impl_unit);
        }
    }
    for (int i = 0; i < ctx->cg.foreign_impl_unit_count; i++)
    {
        if (strcmp(ctx->cg.foreign_impl_units[i], unit) == 0)
        {
            return 1;
        }
    }
    return 0;
}

// The headers the unit `unit` includes (CodegenUnit.includes).
static void unit_includes(ParserContext *ctx, CodegenUnit *unit)
{
    int capacity = 2 + INSTANCE_UNITS;
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next)
    {
        capacity++;
    }
    unit->includes = xmalloc(sizeof(char *) * (size_t)capacity);
    unit->include_count = 0;
    unit->includes[unit->include_count++] = "zc-types";

    // The module of the unit, when it is one: the file it sees from.
    const char *own_path = NULL;
    for (ParsedSource *s = ctx->parsed_sources; s && !own_path; s = s->next)
    {
        if (strcmp(module_unit(ctx, s->path), unit->name) == 0)
        {
            own_path = s->path;
        }
    }
    const char **seen = NULL;
    int seen_count = own_path ? files_seen_from(ctx, own_path, &seen) : 0;
    for (ParsedSource *s = ctx->parsed_sources; s; s = s->next)
    {
        const char *name = module_unit(ctx, s->path);
        int sees = 0;
        for (int i = 0; i < seen_count && !sees; i++)
        {
            sees = strcmp(seen[i], s->path) == 0;
        }
        int calls =
            !own_path || strncmp(name, "std__", 5) == 0 || sees || cg_has_foreign_impl(ctx, name);
        int known = 0;
        for (int i = 0; i < unit->include_count && !known; i++)
        {
            known = strcmp(unit->includes[i], name) == 0;
        }
        if (calls && !known)
        {
            unit->includes[unit->include_count++] = (char *)name;
        }
    }
    for (int i = 0; i < INSTANCE_UNITS; i++)
    {
        unit->includes[unit->include_count++] = (char *)instance_unit_name(i);
    }
}

// Writes from now on to `file`. Only between top-level declarations: the indentation is 0.
static void cg_write_to(ParserContext *ctx, FILE *file)
{
    if (ctx->cg.emitter.file != file)
    {
        ctx->cg.emitter.file = file;
        forget_source_mapping(); // a #line written in another file says nothing here
    }
}

void cg_use_header(ParserContext *ctx)
{
    if (cg_is_split(ctx))
    {
        cg_write_to(ctx, ctx->cg.split_header);
        ctx->cg.current_unit = NULL;
    }
}

void cg_use_unit(ParserContext *ctx, const char *unit)
{
    if (!cg_is_split(ctx))
    {
        return;
    }
    ctx->cg.current_unit = unit;
    CodegenUnit *found = ctx->cg.split_units;
    while (found && strcmp(found->name, unit) != 0)
    {
        found = found->next;
    }
    if (!found && cg_unit_is_clean(ctx, unit))
    {
        found = xcalloc(1, sizeof(CodegenUnit));
        found->name = xstrdup(unit);
        found->clean = 1;
        unit_includes(ctx, found);
        found->next = ctx->cg.split_units;
        ctx->cg.split_units = found;
    }
    if (found && found->clean)
    {
        // Its cached C serves: what is written for it goes nowhere.
        if (!ctx->cg.split_sink)
        {
            ctx->cg.split_sink = fopen(z_is_windows() ? "NUL" : "/dev/null", "wb");
        }
        cg_write_to(ctx, ctx->cg.split_sink);
        return;
    }
    if (!found)
    {
        found = xcalloc(1, sizeof(CodegenUnit));
        found->name = xstrdup(unit);
        FILE *file = open_split_text(&found->text, &found->length);
        if (!file)
        {
            zfatal("could not write the unit '%s'", unit);
        }
        found->file = file;
        unit_includes(ctx, found);
        for (int i = 0; i < found->include_count; i++)
        {
            fprintf(file, "#include \"%s.h\"\n", found->includes[i]);
        }
        found->next = ctx->cg.split_units;
        ctx->cg.split_units = found;
    }
    cg_write_to(ctx, found->file);
}

void cg_end_split(ParserContext *ctx)
{
    if (!cg_is_split(ctx))
    {
        return;
    }
    cg_write_to(ctx, ctx->cg.split_header);
    ctx->cg.current_unit = NULL;
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next)
    {
        if (unit->file)
        {
            close_split_text(unit->file, &unit->text, &unit->length);
        }
        unit->file = NULL;
    }
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        if (h->file)
        {
            close_split_text(h->file, &h->text, &h->length);
        }
        h->file = NULL;
    }
    if (ctx->cg.split_sink)
    {
        fclose(ctx->cg.split_sink);
        ctx->cg.split_sink = NULL;
    }
}

const char *module_unit(ParserContext *ctx, const char *file)
{
    return module_tag(ctx, file ? file : ctx->config->input_file);
}

const char *program_unit(ParserContext *ctx)
{
    return module_unit(ctx, ctx->config->input_file);
}

const char *instance_unit_name(int index)
{
    char *name = xmalloc(16);
    snprintf(name, 16, "zc-inst-%d", index);
    return name;
}

const char *instance_unit(const char *instance_c_name)
{
    uint32_t hash = 2166136261u; // FNV-1a: the same name always lands in the same unit
    for (const char *c = instance_c_name; *c; c++)
    {
        hash = (hash ^ (unsigned char)*c) * 16777619u;
    }
    return instance_unit_name((int)(hash % INSTANCE_UNITS));
}

// Whether `t` (or what it points to) is an instance of a generic type: `Vec<int>`.
static int is_instance_type(Type *t)
{
    while (t && t->kind == TYPE_POINTER)
    {
        t = t->inner;
    }
    return t && (t->kind == TYPE_STRUCT || t->kind == TYPE_ENUM) && t->count > 0 && t->args;
}

static const char *type_unit(ParserContext *ctx, Type *t, const char *file)
{
    while (t && t->kind == TYPE_POINTER)
    {
        t = t->inner;
    }
    return is_instance_type(t) ? instance_unit(type_impl_name(t)) : module_unit(ctx, file);
}

const char *declaration_unit(ParserContext *ctx, ASTNode *node)
{
    switch (node->kind)
    {
    case NODE_FUNCTION:
        if (node->func.instance_arg_count > 0)
        {
            return instance_unit(function_c_name(node));
        }
        return type_unit(ctx, node->func.impl_target, node->token.file);
    // An impl's own token is not where it is written; its target's name is.
    case NODE_IMPL:
        return type_unit(ctx, node->impl.target, node->impl.target_token.file);
    case NODE_IMPL_TRAIT:
        return type_unit(ctx, node->impl_trait.target, node->impl_trait.target_token.file);
    case NODE_STRUCT:
    case NODE_ENUM:
        // A tuple's struct comes from no file: like an instance, it is everybody's.
        if (!node->token.file || is_instance_type(node->type_info))
        {
            return instance_unit(declared_type_c_name(node));
        }
        return module_unit(ctx, node->token.file);
    default:
        return module_unit(ctx, node->token.file);
    }
}

int cg_unit_is_clean(ParserContext *ctx, const char *unit)
{
    for (int i = 0; i < ctx->cg.clean_unit_count; i++)
    {
        if (strcmp(ctx->cg.clean_units[i], unit) == 0)
        {
            return 1;
        }
    }
    return 0;
}

int cg_declaration_is_clean(ParserContext *ctx, ASTNode *node)
{
    return ctx->cg.clean_unit_count > 0 && cg_unit_is_clean(ctx, declaration_unit(ctx, node));
}

static void save_split_file(ParserContext *ctx, const char *name, const char *ext, const char *text,
                            size_t length)
{
    char *path = split_path(ctx, name, ext);
    FILE *file = fopen(path, "wb");
    if (!file)
    {
        zfatal("could not write '%s'", path);
        return;
    }
    fwrite(text, 1, length, file);
    fclose(file);
}

void cg_save_split_files(ParserContext *ctx)
{
    for (CodegenUnit *unit = ctx->cg.split_units; unit; unit = unit->next)
    {
        if (unit->text)
        {
            save_split_file(ctx, unit->name, ".c", unit->text, unit->length);
        }
    }
    for (CodegenHeader *h = ctx->cg.split_headers; h; h = h->next)
    {
        save_split_file(ctx, h->name, ".h", h->text, h->length);
    }
}

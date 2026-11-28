// SPDX-License-Identifier: MIT
// The C split into units (--split-c DIR): a header, zc-program.h, with what every unit needs
// (types, prototypes, `extern` globals, the small functions as `static inline`), and one file per
// module and per group of generic instances, each including the header. Codegen writes as it
// does for one file; before each declaration it says where it goes (cg_use_unit), so each file
// keeps the order the declarations have in one file. With one file, nothing here does anything.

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

void cg_begin_split(ParserContext *ctx)
{
    if (cg_is_split(ctx))
    {
        ctx->cg.split_header = ctx->cg.emitter.file;
        ctx->cg.split_units = NULL;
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
        size_t size = strlen(ctx->config->split_dir) + strlen(unit) + 4;
        char *path = xmalloc(size);
        snprintf(path, size, "%s/%s.c", ctx->config->split_dir, unit);
        FILE *file = fopen(path, "wb");
        if (!file)
        {
            zfatal("could not write '%s'", path);
        }
        fprintf(file, "#include \"zc-program.h\"\n");
        found = xcalloc(1, sizeof(CodegenUnit));
        found->name = xstrdup(unit);
        found->file = file;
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
            fclose(unit->file);
        }
        unit->file = NULL;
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

const char *instance_unit(const char *instance_c_name)
{
    uint32_t hash = 2166136261u; // FNV-1a: the same name always lands in the same unit
    for (const char *c = instance_c_name; *c; c++)
    {
        hash = (hash ^ (unsigned char)*c) * 16777619u;
    }
    char *name = xmalloc(16);
    snprintf(name, 16, "zc-inst-%u", (unsigned)(hash % INSTANCE_UNITS));
    return name;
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

// SPDX-License-Identifier: MIT

#include "../ast/ast.h"
#include "../constants.h"
#include "../parser/parser.h"
#include "../zprep.h"
#include "codegen.h"
#include "compat.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../platform/misra.h"
#include "codegen_internal.h"

int enum_has_payload(ASTNode *node)
{
    ASTNode *v = node->enm.variants;
    while (v)
    {
        if (v->variant.payload)
        {
            return 1;
        }
        v = v->next;
    }
    return 0;
}

// A payload-less enum: a C enum plus one constructor per variant. It depends on
// no other type, so it is emitted before anything that could use it (tagged
// enum constructors, generic instantiations such as Vec<Kind>, aliases...).
void emit_simple_enum(ParserContext *ctx, ASTNode *node)
{
    const char *final_name = node->link_name ? node->link_name : declared_type_c_name(node);
    if (node->cfg_condition)
    {
        EMIT(ctx, "#if %s\n", node->cfg_condition);
    }
    EMIT(ctx, "typedef enum { ");
    ASTNode *v = node->enm.variants;
    while (v)
    {
        EMIT(ctx, "%s_Tag = %d, ", mangle_variant_symbol(final_name, v->variant.name),
             v->variant.tag_id);
        v = v->next;
    }
    EMIT(ctx, "} %s;\n\n", final_name);
    v = node->enm.variants;
    while (v)
    {
        char *vsym = mangle_variant_symbol(final_name, v->variant.name);
        EMIT(ctx, "static inline %s %s() { return %s_Tag; }\n", final_name, vsym, vsym);
        v = v->next;
    }
    EMIT(ctx, "\n");
    if (node->cfg_condition)
    {
        EMIT(ctx, "#endif\n");
    }
}

// tcc ignores attributes on a struct, so `packed` and `aligned(N)` would change nothing. It honors
// #pragma pack and _Alignas on a member, which lay the struct out as the attributes do in gcc and
// clang too. tcc can't combine them: inside the pack, a member's alignment is capped at 1, so a
// struct both @packed and @align(N) gets alignment 1 there (the typechecker warns of it).
static int is_array_type(Type *t)
{
    Type *resolved = resolve_alias(t);
    return resolved && resolved->kind == TYPE_ARRAY;
}

// Whether a variant's payload, or one of the values of a tuple payload, is an array: its
// constructor receives a pointer for it, and cannot initialize the member from that.
static int payload_holds_array(Type *payload)
{
    if (payload->kind != TYPE_TUPLE)
    {
        return is_array_type(payload);
    }
    for (int i = 0; i < payload->count; i++)
    {
        if (is_array_type(payload->args[i]))
        {
            return 1;
        }
    }
    return 0;
}

// In a variant's constructor, stores a parameter in `_res`: the payload itself (`index` < 0,
// parameter `v`) or the value `index` of a tuple payload (parameter `_<index>`). An array is
// copied, as C assigns none.
static void emit_payload_store(ParserContext *ctx, Type *t, const char *variant, int index)
{
    const char *name = c_name(ctx, variant);
    char value[16] = "";
    char param[16] = "v";
    if (index >= 0)
    {
        snprintf(value, sizeof(value), ".v%d", index);
        snprintf(param, sizeof(param), "_%d", index);
    }
    if (is_array_type(t))
    {
        EMIT(ctx, "memcpy(_res.data.%s%s, %s, sizeof(_res.data.%s%s)); ", name, value, param, name,
             value);
    }
    else
    {
        EMIT(ctx, "_res.data.%s%s = %s; ", name, value, param);
    }
}

static int needs_tcc_layout(ParserContext *ctx, ASTNode *node)
{
    return (node->strct.is_packed || node->strct.align > 1) &&
           z_path_match_compiler(ctx->config->cc, "tcc");
}

// Emit struct and enum definitions.
static void emit_struct_defs_internal(ParserContext *ctx, ASTNode *node, VisitedModules **visited,
                                      int depth, int filter_type)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_struct_defs (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_struct_defs_internal(ctx, node->import_stmt.module_root, visited, depth + 1,
                                          filter_type);
            }
            node = node->next;
            continue;
        }

        if (node->kind == NODE_ROOT)
        {
            if (node->root.children != node)
            { // Basic cycle check
                emit_struct_defs_internal(ctx, node->root.children, visited, depth + 1,
                                          filter_type);
            }
            node = node->next;
            continue;
        }
        ASTNode *v;
        if (node->kind == NODE_STRUCT && node->strct.is_template)
        {
            node = node->next;
            continue;
        }
        if (node->kind == NODE_ENUM && node->enm.is_template)
        {
            node = node->next;
            continue;
        }
        if (filter_type == NODE_ENUM && node->kind != NODE_ENUM)
        {
            node = node->next;
            continue;
        }
        if (filter_type == NODE_STRUCT && node->kind != NODE_STRUCT)
        {
            node = node->next;
            continue;
        }
        if (node->kind == NODE_STRUCT)
        {
            if (node->strct.is_incomplete)
            {
                // Forward declaration - no body needed (typedef handles it)
                node = node->next;
                continue;
            }

            if (node->strct.crepr_c_type)
            {
                // @crepr("C.kind.name") — use the C type directly via typedef.
                // Fields are documentation only; the C compiler resolves field access
                // against the actual C struct through the typedef.
                if (node->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", node->cfg_condition);
                }
                EMIT(ctx, "typedef %s %s;\n\n", node->strct.crepr_c_type,
                     declared_type_c_name(node));
                if (node->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
                node = node->next;
                continue;
            }

            if (node->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", node->cfg_condition);
            }

            if (node->type_info && node->type_info->kind == TYPE_VECTOR)
            {
                char *inner_c = c_type_spelling(ctx, node->type_info->inner);
                EMIT(ctx, "typedef ZC_SIMD(%s, %d) %s;\n", inner_c, node->type_info->array_size,
                     declared_type_c_name(node));
                zfree(inner_c);
                if (node->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
                node = node->next;
                continue;
            }

            int tcc_layout = needs_tcc_layout(ctx, node);
            if (tcc_layout && node->strct.is_packed)
            {
                EMIT(ctx, "#pragma pack(push, 1)\n");
            }

            if (node->strct.is_union)
            {
                EMIT(ctx, "union");
            }
            else
            {
                EMIT(ctx, "struct");
            }

            int has_any_attr = node->strct.is_packed || node->strct.align ||
                               node->strct.is_export || node->strct.attributes;
            if (has_any_attr)
            {
                EMIT(ctx, " __attribute__((");
                int first_attr = 1;
                if (node->strct.is_packed)
                {
                    EMIT(ctx, "packed");
                    first_attr = 0;
                }
                if (node->strct.align)
                {
                    if (!first_attr)
                    {
                        EMIT(ctx, ", ");
                    }
                    EMIT(ctx, "aligned(%d)", node->strct.align);
                    first_attr = 0;
                }
                if (node->strct.is_export)
                {
                    if (!first_attr)
                    {
                        EMIT(ctx, ", ");
                    }
                    EMIT(ctx, "visibility(\"default\")");
                    first_attr = 0;
                }
                if (node->strct.attributes)
                {
                    Attribute *custom = node->strct.attributes;
                    while (custom)
                    {
                        if (!first_attr)
                        {
                            EMIT(ctx, ", ");
                        }
                        EMIT(ctx, "%s", custom->name);
                        if (custom->count > 0)
                        {
                            EMIT(ctx, "(");
                            for (int i = 0; i < custom->count; i++)
                            {
                                if (i > 0)
                                {
                                    EMIT(ctx, ", ");
                                }
                                EMIT(ctx, "%s", custom->args[i]);
                            }
                            EMIT(ctx, ")");
                        }
                        first_attr = 0;
                        custom = custom->next;
                    }
                }
                EMIT(ctx, "))");
            }

            if (declared_type_c_name(node))
            {
                EMIT(ctx, " %s", node->link_name ? node->link_name : declared_type_c_name(node));
            }

            EMIT(ctx, " {");
            EMIT(ctx, "\n");
            emitter_indent(&ctx->cg.emitter);
            if (node->strct.fields)
            {
                codegen_walker(ctx, node->strct.fields);
            }
            else
            {
                // C requires at least one member in a struct.
                EMIT(ctx, "char _placeholder;\n");
            }
            if (tcc_layout && !node->strct.is_packed)
            {
                // Last, so positional initializers still match the fields.
                EMIT(ctx, "_Alignas(%d) char _z_align[0];\n", node->strct.align);
            }
            emitter_dedent(&ctx->cg.emitter);
            EMIT(ctx, "}");

            EMIT(ctx, ";\n\n");
            if (tcc_layout && node->strct.is_packed)
            {
                EMIT(ctx, "#pragma pack(pop)\n");
            }
            if (node->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }
        else if (node->kind == NODE_ENUM)
        {
            // Payload-less enums are emitted up front by print_type_defs: they
            // depend on nothing and everything else may use them.
            if (!enum_has_payload(node))
            {
                node = node->next;
                continue;
            }

            const char *final_name = node->link_name ? node->link_name : declared_type_c_name(node);
            if (node->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", node->cfg_condition);
            }

            EMIT(ctx, "typedef enum { ");
            v = node->enm.variants;
            while (v)
            {
                EMIT(ctx, "%s_Tag = %d, ", mangle_variant_symbol(final_name, v->variant.name),
                     v->variant.tag_id);
                v = v->next;
            }
            EMIT(ctx, "} %s_Tag;\n", final_name);
            EMIT(ctx, "struct %s { %s_Tag tag; union { ", final_name, final_name);
            v = node->enm.variants;
            while (v)
            {
                if (v->variant.payload)
                {
                    emit_c_decl(ctx, v->variant.payload, c_name(ctx, v->variant.name));
                    EMIT(ctx, "; ");
                }
                v = v->next;
            }
            EMIT(ctx, "} data; };\n\n");

            v = node->enm.variants;
            while (v)
            {
                char *vsym = mangle_variant_symbol(final_name, v->variant.name);
                if (v->variant.payload)
                {
                    Type *pt = v->variant.payload;
                    if (pt->kind == TYPE_TUPLE)
                    {
                        EMIT(ctx, "%s%s %s(", header_definition_prefix(ctx), final_name, vsym);
                        emit_variant_constructor_params(ctx, pt);
                        EMIT(ctx, ") {\n");
                        int i = pt->count;
                        emitter_indent(&ctx->cg.emitter);
                        if (ctx->config->use_cpp)
                        {
                            EMIT(ctx, "%s _res = {}; _res.tag = %s_Tag; ", final_name, vsym);
                            for (int j = 0; j < i; j++)
                            {
                                emit_payload_store(ctx, pt->args[j], v->variant.name, j);
                            }
                            emitter_dedent(&ctx->cg.emitter);
                            EMIT(ctx, "return _res; }\n");
                        }
                        else if (payload_holds_array(pt))
                        {
                            EMIT(ctx, "%s _res = {0}; _res.tag = %s_Tag; ", final_name, vsym);
                            for (int j = 0; j < i; j++)
                            {
                                emit_payload_store(ctx, pt->args[j], v->variant.name, j);
                            }
                            emitter_dedent(&ctx->cg.emitter);
                            EMIT(ctx, "return _res; }\n");
                        }
                        else
                        {
                            EMIT(ctx, "return (%s){.tag=%s_Tag, .data.%s={", final_name, vsym,
                                 c_name(ctx, v->variant.name));
                            for (int j = 0; j < i; j++)
                            {
                                EMIT(ctx, ".v%d=_%d%s", j, j, (j == i - 1) ? "" : ", ");
                            }
                            emitter_dedent(&ctx->cg.emitter);
                            EMIT(ctx, "}}; }\n");
                        }
                    }
                    else
                    {
                        EMIT(ctx, "%s%s %s(", header_definition_prefix(ctx), final_name, vsym);
                        emit_variant_constructor_param(ctx, pt, "v");
                        if (payload_holds_array(pt))
                        {
                            EMIT(ctx, ") { %s _res = {%s}; _res.tag=%s_Tag; ", final_name,
                                 ctx->config->use_cpp ? "" : "0", vsym);
                            emit_payload_store(ctx, pt, v->variant.name, -1);
                            EMIT(ctx, "return _res; }\n");
                        }
                        else if (ctx->config->use_cpp)
                        {
                            EMIT(ctx,
                                 ") { %s _res = {}; _res.tag=%s_Tag; "
                                 "_res.data.%s=v; return _res; }\n",
                                 final_name, vsym, c_name(ctx, v->variant.name));
                        }
                        else
                        {
                            EMIT(ctx, ") { return (%s){.tag=%s_Tag, .data.%s=v}; }\n", final_name,
                                 vsym, c_name(ctx, v->variant.name));
                        }
                    }
                }
                else
                {
                    if (ctx->config->use_cpp)
                    {
                        EMIT(ctx, "%s%s %s() { %s _res = {}; _res.tag=%s_Tag; return _res; }\n",
                             header_definition_prefix(ctx), final_name, vsym, final_name, vsym);
                    }
                    else
                    {
                        EMIT(ctx, "%s%s %s() { return (%s){.tag=%s_Tag}; }\n",
                             header_definition_prefix(ctx), final_name, vsym, final_name, vsym);
                    }
                }
                v = v->next;
            }
            if (node->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }

        node = node->next;
    }
}

void emit_struct_defs(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    if (visited)
    {
        emit_struct_defs_internal(ctx, node, visited, 0, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_struct_defs_internal(ctx, node, &local_visited, 0, 0);
    }
}

// A type of a trait method, with `Self` (also written `self`) standing for `self`: `void*` in the
// vtable, the trait itself in its wrappers.
static Type *trait_method_type(ParserContext *ctx, Type *t, Type *self)
{
    Type **args = xmalloc(sizeof(Type *) * 2);
    args[0] = self;
    args[1] = self;
    static char *self_names[] = {"Self", "self"};
    Bindings b = bindings_new(self_names, 2, args, 2);
    return replace_type_formal(ctx, t, &b, NULL, NULL);
}

// Whether a trait method returns `Self` (also written `self`).
static int returns_self(ASTNode *m)
{
    return type_is_generic_param(m->func.ret_type_info, "Self") ||
           type_is_generic_param(m->func.ret_type_info, "self");
}

// Whether a parameter of a trait method is its receiver.
static int is_self_param(ASTNode *m, int i)
{
    return m->func.param_names && m->func.param_names[i] &&
           strcmp(m->func.param_names[i], "self") == 0;
}

// The parameters of a trait method after its receiver, spelled in C from their Types and with
// `Self` standing for `self`: "int32_t n, void* other". Empty when there are none.
static char *trait_method_params(ParserContext *ctx, ASTNode *m, Type *self)
{
    char *out = xstrdup("");
    for (int i = 0; i < m->func.count; i++)
    {
        if (is_self_param(m, i))
        {
            continue;
        }
        const char *name =
            (m->func.param_names && m->func.param_names[i]) ? m->func.param_names[i] : "";
        Type *t = (m->func.arg_types && m->func.arg_types[i])
                      ? trait_method_type(ctx, m->func.arg_types[i], self)
                      : type_new_ptr(type_new(TYPE_VOID));
        char *param = c_declaration(ctx, t, name);
        size_t size = strlen(out) + strlen(param) + 3;
        char *next = xmalloc(size);
        snprintf(next, size, "%s%s%s", out, out[0] ? ", " : "", param);
        zfree(param);
        out = next;
    }
    return out;
}

// The names of the parameters of a trait method after its receiver, to pass them on: "n, other".
static char *trait_method_arg_names(ASTNode *m)
{
    char *out = xstrdup("");
    for (int i = 0; i < m->func.count; i++)
    {
        if (is_self_param(m, i) || !m->func.param_names || !m->func.param_names[i])
        {
            continue;
        }
        size_t size = strlen(out) + strlen(m->func.param_names[i]) + 3;
        char *next = xmalloc(size);
        snprintf(next, size, "%s%s%s", out, out[0] ? ", " : "", m->func.param_names[i]);
        out = next;
    }
    return out;
}

// Emit trait definitions.
static void emit_trait_defs_internal(ParserContext *ctx, ASTNode *node, VisitedModules **visited,
                                     int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_trait_defs (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_trait_defs_internal(ctx, node->import_stmt.module_root, visited, depth + 1);
            }
            node = node->next;
            continue;
        }
        if (node->kind == NODE_TRAIT)
        {
            if (node->trait.generic_param_count > 0)
            {
                node = node->next;
                continue;
            }
            if (node->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", node->cfg_condition);
            }
            EMIT(ctx, "typedef struct %s_VTable {\n", node->trait.name);
            emitter_indent(&ctx->cg.emitter);
            Type *erased_self = type_new_ptr(type_new(TYPE_VOID));
            ASTNode *m = node->trait.methods;
            while (m)
            {
                size_t field_size = strlen(m->func.name) + 4;
                char *field = xmalloc(field_size);
                snprintf(field, field_size, "(*%s)", m->func.name);
                char *after = emit_function_head(
                    ctx, trait_method_type(ctx, m->func.ret_type_info, erased_self), field);
                zfree(field);

                // The receiver is always `void* self` (const for a const self), whether or not
                // the method takes one.
                Type *self_type = (m->func.count > 0 && is_self_param(m, 0) && m->func.arg_types)
                                      ? m->func.arg_types[0]
                                      : NULL;
                // `const self` marks what self points to (parse_and_convert_args).
                int is_const_self = self_type && self_type->kind == TYPE_POINTER &&
                                    self_type->inner && self_type->inner->is_const;
                char *params = trait_method_params(ctx, m, erased_self);
                EMIT(ctx, "%svoid* self%s%s", is_const_self ? "const " : "", params[0] ? ", " : "",
                     params);
                EMIT(ctx, ")%s;\n", after);
                zfree(after);
                m = m->next;
            }
            emitter_dedent(&ctx->cg.emitter);
            EMIT(ctx, "} %s_VTable;\n", node->trait.name);
            EMIT(ctx, "typedef struct %s { void *self; %s_VTable *vtable; } %s;\n",
                 node->trait.name, node->trait.name, node->trait.name);

            if (node->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
            EMIT(ctx, "\n");
        }
        node = node->next;
    }
}

void emit_trait_defs(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    if (visited)
    {
        emit_trait_defs_internal(ctx, node, visited, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_trait_defs_internal(ctx, node, &local_visited, 0);
    }
}

// Emit trait wrapper functions.
static void emit_trait_wrappers_internal(ParserContext *ctx, ASTNode *node,
                                         VisitedModules **visited, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_trait_wrappers (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_trait_wrappers_internal(ctx, node->import_stmt.module_root, visited,
                                             depth + 1);
            }
            node = node->next;
            continue;
        }
        if (node->kind == NODE_TRAIT)
        {
            if (node->trait.generic_param_count > 0)
            {
                node = node->next;
                continue;
            }
            if (node->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", node->cfg_condition);
            }
            Type *trait_type = type_new(TYPE_STRUCT);
            trait_type->name = xstrdup(node->trait.name);
            ASTNode *m = node->trait.methods;
            while (m)
            {
                const char *orig = m->func.is_method ? m->func.name : NULL;
                int is_const_self = (m->func.count > 0 && m->func.arg_types &&
                                     m->func.arg_types[0] && m->func.arg_types[0]->is_const);
                EMIT(ctx, "%s", header_definition_prefix(ctx));
                char *after = emit_function_head(
                    ctx, trait_method_type(ctx, m->func.ret_type_info, trait_type),
                    mangle_method_symbol(node->trait.name, NULL, orig));
                EMIT(ctx, "%s%s* self", is_const_self ? "const " : "", node->trait.name);

                char *params = trait_method_params(ctx, m, trait_type);
                if (params[0])
                {
                    EMIT(ctx, ", %s", params);
                }
                EMIT(ctx, ")%s {\n", after);
                zfree(after);
                emitter_indent(&ctx->cg.emitter);

                int ret_is_self = returns_self(m);
                if (ret_is_self)
                {
                    EMIT(ctx, "void* res = self->vtable->%s(self->self", orig);
                }
                else
                {
                    EMIT(ctx, "return self->vtable->%s(self->self", orig);
                }

                char *arg_names = trait_method_arg_names(m);
                if (arg_names[0])
                {
                    EMIT(ctx, ", %s", arg_names);
                }
                EMIT(ctx, ");\n");

                if (ret_is_self)
                {
                    EMIT(ctx, "return (%s){.self = res, .vtable = self->vtable};\n",
                         node->trait.name);
                }
                emitter_dedent(&ctx->cg.emitter);
                EMIT(ctx, "}\n\n");
                m = m->next;
            }
            if (node->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
            EMIT(ctx, "\n");
        }
        node = node->next;
    }
}

void emit_trait_wrappers(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    if (visited)
    {
        emit_trait_wrappers_internal(ctx, node, visited, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_trait_wrappers_internal(ctx, node, &local_visited, 0);
    }
}

// Emit global variables

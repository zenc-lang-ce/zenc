// SPDX-License-Identifier: MIT

#include "../ast/ast.h"
#include "../constants.h"
#include "../parser/parser.h"
#include "../zprep.h"
#include "codegen.h"
#include "compat.h"
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../platform/misra.h"
#include "codegen_internal.h"

// Writes the global `let` or `def` `node`: its definition, or, with `as_extern`, the `extern`
// declaration the header of a split C gives the other units.
static void emit_global(ParserContext *ctx, ASTNode *node, int as_extern)
{
    if (node->cfg_condition)
    {
        EMIT(ctx, "#if %s\n", node->cfg_condition);
    }
    // `static` replaces ZC_GLOBAL, which is already `static` with ZC_STATIC_PLUGIN.
    if (as_extern)
    {
        EMIT(ctx, "extern ");
    }
    else if (node->var_decl.is_static && !cg_is_split(ctx))
    {
        EMIT(ctx, "static ");
    }
    else
    {
        EMIT(ctx, "ZC_GLOBAL ");
    }
    if (node->var_decl.is_thread_local)
    {
        EMIT(ctx, "_Thread_local ");
    }
    char *declared = node_c_type(ctx, node);
    if (node->kind == NODE_CONST)
    {
        // A `def` is const. The type it is written with may say so already: a value that
        // names another `def` (`LATE * 2`) has that `def`'s const type, and C++ rejects
        // `const const`. A pointer's const is its target's, not the `def`'s.
        Type *written = declared                   ? node->type_info
                        : node->var_decl.init_expr ? node->var_decl.init_expr->type_info
                                                   : NULL;
        int already_const = written && written->is_const && written->kind != TYPE_POINTER;
        EMIT(ctx, "__attribute__((unused)) %s", already_const ? "" : "const ");
    }
    if (declared)
    {
        emit_var_decl_type(ctx, node->type_info, variable_c_name(node));
    }
    else
    {
        char *inferred = NULL;
        if (node->var_decl.init_expr)
        {
            inferred = node_c_type(ctx, node->var_decl.init_expr);
        }

        if (inferred)
        {
            emit_var_decl_type(ctx, node->var_decl.init_expr->type_info, variable_c_name(node));
        }
        else if (as_extern && node->var_decl.init_expr)
        {
            // An `extern` cannot be `__auto_type`: the type of its value, without its value.
            EMIT(ctx, "__typeof__((");
            codegen_expression(ctx, node->var_decl.init_expr);
            EMIT(ctx, ")) %s", c_name(ctx, variable_c_name(node)));
        }
        else
        {
            emit_auto_declaration(ctx, node->var_decl.init_expr,
                                  c_name(ctx, variable_c_name(node)));
        }
        if (inferred)
        {
            zfree(inferred);
        }
    }
    // A `def` of an integer type is its value: the C does not depend on the order of the
    // constants it names (`def M = N * 2;` before `def N = 4;`).
    ZenSymbol *constant =
        node->kind == NODE_CONST ? find_symbol_entry(ctx, variable_c_name(node)) : NULL;
    // The type the C declares it with: the written one, or its value's.
    Type *c_type = declared                   ? node->type_info
                   : node->var_decl.init_expr ? node->var_decl.init_expr->type_info
                                              : NULL;
    if (as_extern)
    {
        // The header declares it; its module's unit gives the value.
    }
    else if (constant && constant->is_def && constant->is_const_value && c_type &&
             is_integer_type(c_type) && !is_boolean_type(c_type))
    {
        long long value = constant->const_int_val;
        if (value < 0 && is_unsigned_type(c_type))
        {
            EMIT(ctx, " = %lluULL", (unsigned long long)value); // Above LLONG_MAX.
        }
        else if (value == LLONG_MIN)
        {
            EMIT(ctx, " = (-9223372036854775807LL - 1)"); // No literal is LLONG_MIN.
        }
        else
        {
            EMIT(ctx, " = %lld", value);
        }
    }
    else if (node->var_decl.init_expr)
    {
        EMIT(ctx, " = ");
        char *tname =
            declared
                ? declared
                : (node->var_decl.init_expr ? node_c_type(ctx, node->var_decl.init_expr) : NULL);
        Type *init_type = declared ? node->type_info : node->var_decl.init_expr->type_info;
        if (ctx->config->use_cpp && tname && init_type &&
            (get_inner_type(init_type)->kind == TYPE_POINTER || is_enum_type(ctx, init_type)))
        {
            EMIT(ctx, "(%s)(", tname);
            codegen_expression(ctx, node->var_decl.init_expr);
            EMIT(ctx, ")");
        }
        else
        {
            codegen_expression(ctx, node->var_decl.init_expr);
        }
        if (tname)
        {
            zfree(tname);
        }
    }
    else
    {
        // A global without a value is zeroed explicitly. Without an initializer it is a
        // tentative definition, which some C compilers emit as a common symbol, with an
        // alignment the linker derives from its size (Apple's clang and ld).
        const char *zero = zero_initializer(ctx, node->type_info);
        EMIT(ctx, " = %s", zero ? zero : (ctx->config->use_cpp ? "{}" : "{0}"));
    }
    EMIT(ctx, ";\n");
    // A global with Drop has a drop flag: assigning to it drops the old value.
    if (node->kind == NODE_VAR_DECL)
    {
        Type *t = node->type_info            ? node->type_info
                  : node->var_decl.init_expr ? node->var_decl.init_expr->type_info
                                             : NULL;
        ASTNode *def = named_type_def(ctx, t);
        if (def && def->type_info && def->type_info->traits.has_drop)
        {
            if (as_extern)
            {
                EMIT(ctx, "extern int __z_drop_flag_%s;\n", variable_c_name(node));
            }
            else
            {
                EMIT(ctx, "int __z_drop_flag_%s = %d;\n", variable_c_name(node),
                     node->var_decl.init_expr ? 1 : 0);
            }
        }
    }
    if (node->cfg_condition)
    {
        EMIT(ctx, "#endif\n");
    }
}

static void emit_globals_internal(ParserContext *ctx, ASTNode *node, VisitedModules **visited,
                                  int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_globals (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_globals_internal(ctx, node->import_stmt.module_root, visited, depth + 1);
            }
            node = node->next;
            continue;
        }
        if (node->kind == NODE_VAR_DECL || node->kind == NODE_CONST)
        {
            // Split, the definition goes to its module's unit and the header declares it. A
            // `static` one too: the instances of its module's generics are in other units.
            if (cg_is_split(ctx))
            {
                cg_use_prototypes(ctx, module_unit(ctx, node->token.file));
                emit_global(ctx, node, 1);
                cg_use_unit(ctx, module_unit(ctx, node->token.file));
            }
            emit_global(ctx, node, 0);
            cg_use_header(ctx);
        }
        node = node->next;
    }
}

void emit_globals(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    ctx->cg.current_func_ret_type_info = NULL;
    ctx->cg.current_lambda = NULL;
    if (visited)
    {
        emit_globals_internal(ctx, node, visited, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_globals_internal(ctx, node, &local_visited, 0);
        free_visited_modules(local_visited);
    }
}

// Emit function prototypes
typedef struct EmittedProto
{
    char *name;
    char *cfg;
    struct EmittedProto *next;
} EmittedProto;

static void emit_protos_internal(ParserContext *ctx, ASTNode *node, VisitedModules **visited,
                                 EmittedProto **emitted, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_protos (ctx, circular imports?)");
    }
    ASTNode *f = node;
    while (f)
    {
        if (f->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, f->import_stmt.path))
            {
                mark_module_visited(visited, f->import_stmt.path);
                emit_protos_internal(ctx, f->import_stmt.module_root, visited, emitted, depth + 1);
            }
            f = f->next;
            continue;
        }

        // Split, each prototype goes to the header of its unit.
        if (f->kind == NODE_FUNCTION || f->kind == NODE_IMPL || f->kind == NODE_IMPL_TRAIT)
        {
            cg_use_prototypes(ctx, declaration_unit(ctx, f));
        }

        if (f->kind == NODE_FUNCTION)
        {
            if (function_c_name(f) && !f->func.body)
            {
                if (strncmp(function_c_name(f), "_z_", 3) == 0)
                {
                    f = f->next;
                    continue;
                }
                // The preamble's headers declare it already: another prototype could clash.
                if (is_preamble_c_function(ctx, function_c_name(f)))
                {
                    f = f->next;
                    continue;
                }
            }

            if (f->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", f->cfg_condition);
            }
            if (function_c_name(f))
            {
                int already_emitted = 0;
                for (EmittedProto *ep = *emitted; ep; ep = ep->next)
                {
                    if (strcmp(ep->name, function_c_name(f)) == 0 &&
                        ((ep->cfg == NULL && f->cfg_condition == NULL) ||
                         (ep->cfg && f->cfg_condition && strcmp(ep->cfg, f->cfg_condition) == 0)))
                    {
                        already_emitted = 1;
                        break;
                    }
                }
                if (!already_emitted)
                {
                    EmittedProto *ep = xmalloc(sizeof(EmittedProto));
                    ep->name = xstrdup(function_c_name(f));
                    ep->cfg = f->cfg_condition ? xstrdup(f->cfg_condition) : NULL;
                    ep->next = *emitted;
                    *emitted = ep;
                    if (ctx->config->use_cpp && f->func.is_extern)
                    {
                        EMIT(ctx, "extern \"C\" ");
                    }
                    prototype_span_begin(ctx, f, NULL);
                    emit_func_signature(ctx, f, NULL);
                    EMIT(ctx, ";\n");
                    prototype_span_end(ctx);
                }
            }
            if (f->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }
        else if (f->kind == NODE_IMPL)
        {
            // An impl of a template is emitted with each instance.
            if (impl_on_template(ctx, f))
            {
                f = f->next;
                continue;
            }
            if (f->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", f->cfg_condition);
            }
            ASTNode *m = f->impl.methods;
            while (m)
            {
                if (m->func.generic_param_count > 0)
                {
                    m = m->next;
                    continue;
                }
                if (m->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", m->cfg_condition);
                }
                prototype_span_begin(ctx, m, function_c_name(m));
                emit_func_signature(ctx, m, function_c_name(m));
                EMIT(ctx, ";\n");
                prototype_span_end(ctx);
                if (m->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }

                zfree(proto);
                m = m->next;
            }
            if (f->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }
        else if (f->kind == NODE_IMPL_TRAIT)
        {
            if (impl_on_template(ctx, f))
            {
                f = f->next;
                continue;
            }

            if (f->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", f->cfg_condition);
            }
            ASTNode *m = f->impl_trait.methods;
            while (m)
            {
                if (m->func.generic_param_count > 0)
                {
                    m = m->next;
                    continue;
                }
                if (m->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", m->cfg_condition);
                }
                prototype_span_begin(ctx, m, NULL);
                emit_func_signature(ctx, m, NULL);
                EMIT(ctx, ";\n");
                prototype_span_end(ctx);
                if (m->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
                m = m->next;
            }
            if (f->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }
        else if (f->kind == NODE_ROOT)
        {
            emit_protos_internal(ctx, f->root.children, visited, emitted, depth + 1);
        }
        f = f->next;
    }
}

void emit_protos(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    EmittedProto *emitted = NULL;
    if (visited)
    {
        emit_protos_internal(ctx, node, visited, &emitted, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_protos_internal(ctx, node, &local_visited, &emitted, 0);
    }
    cg_use_header(ctx);
    while (emitted)
    {
        EmittedProto *next = emitted->next;
        zfree(emitted->name);
        zfree(emitted->cfg);
        zfree(emitted);
        emitted = next;
    }
}

// Emit VTable instances for trait implementations.
void emit_impl_vtables(ParserContext *ctx)
{
    StructRef *ref = ctx->parsed_impls_list;
    struct
    {
        char *trait;
        char *strct;
    } *emitted = NULL;
    int count = 0;
    int capacity = 0;

    while (ref)
    {
        ASTNode *node = ref->node;
        if (node && node->kind == NODE_IMPL_TRAIT)
        {
            char *trait = node->impl_trait.trait_name;

            // Filter generic traits (VTables for them are not emitted): the trait the
            // typechecker resolved (impl_trait.trait).
            ASTNode *trait_def = node->impl_trait.trait;
            int is_generic_trait = trait_def && trait_def->trait.generic_param_count > 0;
            if (is_generic_trait)
            {
                ref = ref->next;
                continue;
            }

            char *strct = type_impl_name(node->impl_trait.target);

            if (impl_on_template(ctx, node))
            {
                ref = ref->next;
                continue;
            }

            // Check duplication
            int dup = 0;
            for (int i = 0; i < count; i++)
            {
                if (strcmp(emitted[i].trait, trait) == 0 && strcmp(emitted[i].strct, strct) == 0)
                {
                    dup = 1;
                    break;
                }
            }
            if (dup)
            {
                ref = ref->next;
                continue;
            }

            if (count >= capacity)
            {
                capacity = capacity ? capacity * 2 : 64;
                emitted = xrealloc(emitted, sizeof(*emitted) * (size_t)capacity);
            }

            emitted[count].trait = trait;
            emitted[count].strct = strct;
            count++;

            if (0 == strcmp(trait, "Copy") || 0 == strcmp(trait, "Eq") ||
                0 == strcmp(trait, "Drop") || 0 == strcmp(trait, "Clone") ||
                0 == strcmp(trait, "Iterable"))
            {
                // Marker trait or statically-dispatched trait, no runtime vtable needed
                ref = ref->next;
                continue;
            }

            // Split, its impl's unit defines it and the header declares it.
            if (cg_is_split(ctx))
            {
                cg_use_prototypes(ctx, declaration_unit(ctx, node));
                EMIT(ctx, "extern %s_VTable %s;\n", trait, mangle_vtable_symbol(strct, trait));
                cg_use_unit(ctx, declaration_unit(ctx, node));
            }
            EMIT(ctx, "%s_VTable %s = {", trait, mangle_vtable_symbol(strct, trait));

            ASTNode *m = node->impl_trait.methods;
            while (m)
            {
                const char *method = m->func.is_method ? m->func.name : NULL;
                EMIT(ctx, ".%s = (__typeof__(((%s_VTable*)0)->%s))%s", method, trait, method,
                     function_c_name(m));
                if (m->next)
                {
                    EMIT(ctx, ", ");
                }
                m = m->next;
            }
            EMIT(ctx, "};\n");
            cg_use_header(ctx);
        }
        ref = ref->next;
    }
}

// Emit test functions and runner. Returns number of tests emitted.
int emit_tests_and_runner(ParserContext *ctx, ASTNode *node)
{
    ASTNode *cur = node;
    int test_count = 0;
    cg_use_unit(ctx, program_unit(ctx));
    while (cur)
    {
        if (cur->kind == NODE_TEST)
        {
            if (cur->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", cur->cfg_condition);
            }
            EMIT(ctx, "static int %s() {\n", test_c_name(ctx, cur));
            EMIT(ctx, "fprintf(stderr, \"  TEST: %%s ... \", \"%s\");\n", cur->test_stmt.name);
            EMIT(ctx, "int _zc_before = _zc_test_failures;\n");
            int saved = ctx->cg.defer_count;
            Type *saved_ret = ctx->cg.current_func_ret_type_info;
            ctx->cg.current_func_ret_type_info = type_new(TYPE_VOID);
            codegen_walker(ctx, cur->test_stmt.body);
            ctx->cg.current_func_ret_type_info = saved_ret;
            // Run defers
            emit_defers_down_to(ctx, saved);
            ctx->cg.defer_count = saved;
            EMIT(ctx, "if (_zc_before == _zc_test_failures) { fprintf(stderr, \"OK\\n\"); } "
                      "else { fprintf(stderr, \"FAIL\\n\"); }\n");
            EMIT(ctx, "return _zc_test_failures - _zc_before;\n");
            EMIT(ctx, "}\n");
            if (cur->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
            test_count++;
        }
        cur = cur->next;
    }
    if (test_count > 0)
    {
        EMIT(ctx, "\nint _z_run_tests() {\n");
        emitter_indent(&ctx->cg.emitter);
        EMIT(ctx, "int _zc_total = 0;\n");
        EMIT(ctx, "_zc_in_test = 1;\n");
        cur = node;
        while (cur)
        {
            if (cur->kind == NODE_TEST)
            {
                if (cur->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", cur->cfg_condition);
                }
                EMIT(ctx, "_zc_total += %s();\n", test_c_name(ctx, cur));
                if (cur->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
            }
            cur = cur->next;
        }
        EMIT(ctx, "_zc_in_test = 0;\n");
        EMIT(ctx, "fprintf(stderr, \"\\n%%d test(s) failed\\n\", _zc_total);\n");
        EMIT(ctx, "return _zc_total;\n");
        emitter_dedent(&ctx->cg.emitter);
        EMIT(ctx, "}\n\n");
    }
    cg_use_header(ctx);
    return test_count;
}

// Emit type definitions-
void print_type_defs(ParserContext *ctx, ASTNode *nodes)
{
    if (!ctx->config->is_freestanding && !ctx->config->misra_mode)
    {
        EMIT(ctx, "typedef char* string;\n");

        EMIT(ctx, "typedef struct { void **data; int len; int cap; } Vec;\n");
        EMIT(ctx, "#define Vec_new() (Vec){.data=0, .len=0, .cap=0}\n");

        if (ctx->config->use_cpp)
        {
            EMIT(ctx, "static __attribute__((unused)) void _z_vec_push(Vec *v, void *item) { "
                      "if(v->len >= v->cap) { v->cap "
                      "= v->cap?v->cap*2:8; v->data = static_cast<void**>(realloc(v->data, "
                      "(size_t)v->cap "
                      "* sizeof(void*))); } v->data[v->len++] = item; }\n");
            EMIT(ctx,
                 "static inline __attribute__((unused)) Vec _z_make_vec(int count, ...) { Vec v = "
                 "{0}; v.cap = (count > 8 ? "
                 "count : 8); v.data = static_cast<void**>(malloc((size_t)v.cap * sizeof(void*))); "
                 "v.len = "
                 "0; va_list args; va_start(args, count); for(int i=0; i<count; i++) { "
                 "v.data[v.len++] = va_arg(args, void*); } va_end(args); return v; }\n");
        }
        else
        {
            EMIT(ctx, "static __attribute__((unused)) void _z_vec_push(Vec *v, void *item) { "
                      "if(v->len >= v->cap) { v->cap "
                      "= v->cap?v->cap*2:8; v->data = z_realloc(v->data, (size_t)v->cap * "
                      "sizeof(void*)); "
                      "} v->data[v->len++] = item; }\n");
            EMIT(ctx,
                 "static inline __attribute__((unused)) Vec _z_make_vec(int count, ...) { Vec "
                 "v = {0}; v.cap = (count "
                 "> 8 ? count : 8); v.data = z_malloc((size_t)v.cap * sizeof(void*)); v.len = 0; "
                 "va_list args; va_start(args, count); for(int i=0; i<count; i++) { "
                 "v.data[v.len++] = va_arg(args, void*); } va_end(args); return v; }\n");
        }
        EMIT(ctx, "#define Vec_push(v, i) _z_vec_push(&(v), (void*)(uintptr_t)(i))\n");
        // Each a[i] calls _z_check_bounds where it is written, so the macro gives
        // __FILE__ and __LINE__ of that Zen C line (from the #line directives).
        EMIT(ctx, "static inline long _z_check_bounds_at(long index, long limit, const char *file, "
                  "int line) { if(index < 0 || index >= limit) { fprintf(stderr, \"%%s:%%d: Index "
                  "out of bounds: %%ld (limit %%ld)\\n\", file, line, index, limit); exit(1); } "
                  "return index; }\n"
                  "#define _z_check_bounds(index, limit) _z_check_bounds_at((index), (limit), "
                  "__FILE__, __LINE__)\n");
    }
    else
    {
        EMIT(ctx, "static inline long _z_check_bounds(long index, long limit) { if((index < 0) || "
                  "(index >= limit)) { __builtin_trap(); } return index; }\n");
    }

    ASTNode *local = nodes;
    while (local)
    {
        if (local->kind == NODE_STRUCT && !local->strct.is_template)
        {
            if (local->type_info && local->type_info->kind == TYPE_VECTOR)
            {
                // For vectors, we emit a custom typedef in emit_struct_defs.
                // Standard 'typedef struct Name Name' would conflict.
            }
            else if (declared_type_c_name(local) && !local->strct.crepr_c_type)
            {
                const char *final_name =
                    local->link_name ? local->link_name : declared_type_c_name(local);
                const char *keyword = local->strct.is_union ? "union" : "struct";
                EMIT(ctx, "typedef %s %s %s;\n", keyword, final_name, final_name);
            }
        }
        if (local->kind == NODE_ENUM && !local->enm.is_template && declared_type_c_name(local))
        {
            const char *final_name =
                local->link_name ? local->link_name : declared_type_c_name(local);

            // Only forward-declare as struct if it's an ADT-style enum (has payloads)
            int has_payload = 0;
            ASTNode *v = local->enm.variants;
            while (v)
            {
                if (v->variant.payload)
                {
                    has_payload = 1;
                    break;
                }
                v = v->next;
            }

            if (has_payload)
            {
                EMIT(ctx, "typedef struct %s %s;\n", final_name, final_name);
            }
            else
            {
                emit_simple_enum(ctx, local);
            }
        }

        local = local->next;
    }
    EMIT(ctx, "\n");

    // Tuple structs (`Tuple__...`) are part of the topologically sorted list:
    // their forward typedef comes from the loop above and their body from
    // emit_struct_defs, after the types they contain.

    // End of type definitions
}

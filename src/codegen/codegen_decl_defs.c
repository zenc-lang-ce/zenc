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

// Emit includes and type aliases (and top-level comments)

int is_module_visited(VisitedModules *visited, const char *path)
{
    while (visited)
    {
        if (strcmp(visited->path, path) == 0)
        {
            return 1;
        }
        visited = visited->next;
    }
    return 0;
}

void mark_module_visited(VisitedModules **visited, const char *path)
{
    VisitedModules *node = xmalloc(sizeof(VisitedModules));
    node->path = path;
    node->next = *visited;
    *visited = node;
}

void free_visited_modules(VisitedModules *visited)
{
    // NO-OP: We use arena allocation (xmalloc) for VisitedModules.
    // Arena is reset globally, single nodes must not be zfree()d.
    (void)visited;
}

static void emit_includes_and_aliases_internal(ParserContext *ctx, ASTNode *node,
                                               VisitedModules **visited, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_includes_and_aliases (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_includes_and_aliases_internal(ctx, node->import_stmt.module_root, visited,
                                                   depth + 1);
            }
            node = node->next;
            continue;
        }
        if (node->kind == NODE_INCLUDE)
        {
            if (node->include.path)
            {
                if (node->include.is_system)
                {
                    EMIT(ctx, "#include <%s>\n", node->include.path);
                }
                else
                {
                    EMIT(ctx, "#include \"%s\"\n", node->include.path);
                }
            }
        }
        else if (node->kind == NODE_AST_COMMENT)
        {
            EMIT(ctx, "%s\n", node->comment.content);
        }
        node = node->next;
    }
}

void emit_includes_and_aliases(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    if (visited)
    {
        emit_includes_and_aliases_internal(ctx, node, visited, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_includes_and_aliases_internal(ctx, node, &local_visited, 0);
    }
}

// Emit type aliases (after struct defs so the aliased types exist)
// `typedef <type> <alias>;`, with the alias where a declaration puts its name: inside a function
// pointer type (`int (*)(int)`), and before the brackets of an array (`int32_t Row[3]`).
static void emit_alias_typedef(ParserContext *ctx, Type *type, const char *alias)
{
    EMIT(ctx, "typedef ");
    emit_c_decl(ctx, type, c_name(ctx, alias));
    EMIT(ctx, ";\n");
}

static void emit_type_aliases_internal(ParserContext *ctx, ASTNode *node, VisitedModules **visited,
                                       int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in emit_type_aliases (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_type_aliases_internal(ctx, node->import_stmt.module_root, visited, depth + 1);
            }
        }
        else if (node->kind == NODE_TYPE_ALIAS)
        {
            if (node->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", node->cfg_condition);
            }
            emit_alias_typedef(ctx, node->type_info, node->type_alias.alias);
            if (node->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
        }
        node = node->next;
    }
}

void emit_type_aliases(ParserContext *ctx, ASTNode *node, VisitedModules **visited)
{
    if (visited)
    {
        emit_type_aliases_internal(ctx, node, visited, 0);
    }
    else
    {
        VisitedModules *local_visited = NULL;
        emit_type_aliases_internal(ctx, node, &local_visited, 0);
    }
}

void emit_global_aliases(ParserContext *ctx)
{
    // An alias written in Zen C is emitted with its declaration (emit_type_aliases, which keeps
    // its @cfg); here only those that have none: the names of C structs and unions read from
    // headers, which are registered without a file.
    for (TypeAlias *ta = ctx->type_aliases; ta; ta = ta->next)
    {
        if (!ta->defined_in_file)
        {
            emit_alias_typedef(ctx, ta->type_info, ta->alias);
        }
    }
}

// Emit enum constructor prototypes
void emit_enum_protos(ParserContext *ctx, ASTNode *node)
{
    while (node)
    {
        if (node->kind == NODE_ENUM && !node->enm.is_template)
        {
            // Only emit prototypes for ADT-style enums (with payloads)
            int has_payload = 0;
            ASTNode *v_ptr = node->enm.variants;
            while (v_ptr)
            {
                if (v_ptr->variant.payload)
                {
                    has_payload = 1;
                    break;
                }
                v_ptr = v_ptr->next;
            }

            if (has_payload)
            {
                const char *final_name =
                    node->link_name ? node->link_name : declared_type_c_name(node);
                if (node->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", node->cfg_condition);
                }
                ASTNode *v = node->enm.variants;
                while (v)
                {
                    if (v->variant.payload)
                    {
                        Type *pt = v->variant.payload;
                        if (pt->kind == TYPE_TUPLE)
                        {
                            EMIT(ctx, "%s%s %s(", header_definition_prefix(ctx), final_name,
                                 mangle_variant_symbol(final_name, v->variant.name));
                            emit_variant_constructor_params(ctx, pt);
                            EMIT(ctx, ");\n");
                        }
                        else
                        {
                            EMIT(ctx, "%s%s %s(", header_definition_prefix(ctx), final_name,
                                 mangle_variant_symbol(final_name, v->variant.name));
                            emit_variant_constructor_param(ctx, v->variant.payload, "v");
                            EMIT(ctx, ");\n");
                        }
                    }
                    else
                    {
                        EMIT(ctx, "%s%s %s();\n", header_definition_prefix(ctx), final_name,
                             mangle_variant_symbol(final_name, v->variant.name));
                    }
                    v = v->next;
                }
                if (node->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
            }
        }
        node = node->next;
    }
}

// Emit lambda definitions.
// Collect the set of C type strings produced by `return <expr>;` in a lambda body.
// Emits one field of a closure context struct: the captured value, or a pointer to it when it is
// captured by reference (`int32_t* x`, `int32_t (*a)[3]`, `int32_t (**f)(int32_t)`).
static void emit_lambda_ctx_field(ParserContext *ctx, Type *type, const char *name, int by_ref)
{
    if (!type)
    {
        EMIT(ctx, by_ref ? "int* %s;\n" : "int %s;\n", name);
        return;
    }
    emit_c_decl(ctx, by_ref ? type_new_ptr(type) : type, name);
    EMIT(ctx, ";\n");
}

// Gives the lambdas in `list` (and in what each node holds) the owner `owner` and the next
// numbers, in source order.
static void number_lambdas(ASTNode *owner, ASTNode *list, int *count)
{
    for (ASTNode *node = list; node; node = node->next)
    {
        if (node->kind == NODE_LAMBDA)
        {
            node->lambda.owner = owner;
            node->lambda.number = (*count)++;
        }
        else if (node->kind == NODE_EXPR_FSTRING)
        {
            for (ASTNode *part = node->fstring.parts; part; part = part->next)
            {
                number_lambdas(owner, part->fstring_part.expr, count);
            }
        }
        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            number_lambdas(owner, *children.slots[i], count);
        }
    }
}

// The lambdas of a function: in its default values, then in its body. A call takes a copy of a
// default value (copy_default_value), whose lambdas belong to the caller.
static void number_function_lambdas(ASTNode *fn)
{
    int count = 0;
    for (int i = 0; fn->func.default_values && i < fn->func.count; i++)
    {
        number_lambdas(fn, fn->func.default_values[i], &count);
    }
    number_lambdas(fn, fn->func.body, &count);
}

// The lambdas of a function, or of each method of an impl.
static void number_declaration_lambdas(ASTNode *decl)
{
    if (decl->kind == NODE_FUNCTION)
    {
        number_function_lambdas(decl);
        return;
    }
    if (decl->kind != NODE_IMPL && decl->kind != NODE_IMPL_TRAIT)
    {
        return;
    }
    ASTNode *methods = decl->kind == NODE_IMPL ? decl->impl.methods : decl->impl_trait.methods;
    for (ASTNode *method = methods; method; method = method->next)
    {
        if (method->kind == NODE_FUNCTION)
        {
            number_function_lambdas(method);
        }
    }
}

static int same_file(const char *a, const char *b)
{
    return a == b || (a && b && strcmp(a, b) == 0);
}

// Numbers the tests of `nodes` and of the modules they import, each among the tests of its file
// (the tests of other modules do not move it), and names their lambdas. The program runs the
// tests of `nodes` only; the others are numbered so their lambdas have an owner.
static void name_tests(ASTNode *nodes, VisitedModules **visited, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in name_tests (circular imports?)");
    }
    for (ASTNode *node = nodes; node; node = node->next)
    {
        if (node->kind == NODE_IMPORT && node->import_stmt.module_root &&
            !is_module_visited(*visited, node->import_stmt.path))
        {
            mark_module_visited(visited, node->import_stmt.path);
            name_tests(node->import_stmt.module_root, visited, depth + 1);
        }
        if (node->kind != NODE_TEST)
        {
            continue;
        }
        node->test_stmt.number = 0;
        for (ASTNode *before = nodes; before != node; before = before->next)
        {
            if (before->kind == NODE_TEST &&
                same_file(before->test_stmt.filename, node->test_stmt.filename))
            {
                node->test_stmt.number++;
            }
        }
        int count = 0;
        number_lambdas(node, node->test_stmt.body, &count);
    }
}

void name_lambdas(ParserContext *ctx, ASTNode *nodes)
{
    // Named again on each codegen, on the declarations themselves (codegen works on copies).
    for (LambdaRef *ref = ctx->global_lambdas; ref; ref = ref->next)
    {
        ref->node->lambda.owner = NULL;
    }

    VisitedModules *visited = NULL;
    name_tests(nodes, &visited, 0);
    for (ASTNode *fn = ctx->instantiated_funcs; fn; fn = fn->next)
    {
        number_declaration_lambdas(fn);
    }
    for (StructRef *ref = ctx->parsed_funcs_list; ref; ref = ref->next)
    {
        number_declaration_lambdas(ref->node);
    }
    for (StructRef *ref = ctx->parsed_impls_list; ref; ref = ref->next)
    {
        number_declaration_lambdas(ref->node);
    }
    for (StructRef *ref = ctx->parsed_globals_list; ref; ref = ref->next)
    {
        ASTNode *global = ref->node;
        if (global && (global->kind == NODE_VAR_DECL || global->kind == NODE_CONST))
        {
            int count = 0;
            number_lambdas(global, global->var_decl.init_expr, &count);
        }
    }

    // A lambda no function, test or global holds keeps a number of the whole program.
    int orphans = 0;
    for (LambdaRef *ref = ctx->global_lambdas; ref; ref = ref->next)
    {
        if (!ref->node->lambda.owner)
        {
            ref->node->lambda.number = orphans++;
        }
    }
}

char *test_c_name(ParserContext *ctx, ASTNode *test)
{
    char *tag = module_tag(ctx, test->test_stmt.filename);
    int len = snprintf(NULL, 0, "_z_test__%s_%d", tag, test->test_stmt.number);
    char *out = xmalloc((size_t)len + 1);
    snprintf(out, (size_t)len + 1, "_z_test__%s_%d", tag, test->test_stmt.number);
    return out;
}

char *lambda_c_name(ParserContext *ctx, ASTNode *lambda)
{
    ASTNode *owner = lambda->lambda.owner;
    const char *owner_name = "_z_orphan";
    if (owner && owner->kind == NODE_FUNCTION)
    {
        owner_name = func_c_name(ctx, owner, NULL);
    }
    else if (owner && owner->kind == NODE_TEST)
    {
        owner_name = test_c_name(ctx, owner);
    }
    else if (owner)
    {
        owner_name = c_name(ctx, owner->var_decl.name);
    }
    return mangle_lambda_symbol(owner_name, lambda->lambda.number);
}

void emit_lambda_defs(ParserContext *ctx)
{
    LambdaRef *cur = ctx->global_lambdas;
    while (cur)
    {
        ASTNode *node = cur->node;
        char *name = lambda_c_name(ctx, node);
        // Split, it goes with the code that holds it: only that code names it.
        ASTNode *owner = node->lambda.owner;
        const char *unit = !owner                         ? program_unit(ctx)
                           : owner->kind == NODE_FUNCTION ? declaration_unit(ctx, owner)
                                                          : module_unit(ctx, owner->token.file);
        cg_use_unit(ctx, unit);
        if (cg_unit_is_clean(ctx, unit))
        {
            cur = cur->next; // --incremental: the cached C of its unit has it
            continue;
        }
        int saved_defer = ctx->cg.defer_count;
        ctx->cg.defer_count = 0;

        if (node->lambda.capture_count > 0)
        {
            EMIT(ctx, "struct %s_Ctx {\n", name);
            emitter_indent(&ctx->cg.emitter);
            for (int i = 0; i < node->lambda.capture_count; i++)
            {
                int by_ref = node->lambda.capture_modes && node->lambda.capture_modes[i] == 1;
                emit_lambda_ctx_field(ctx, node->lambda.captured_types_info[i],
                                      c_name(ctx, node->lambda.captured_vars[i]), by_ref);
                if (!by_ref && capture_needs_drop(ctx, node, i))
                {
                    EMIT(ctx, "int __z_drop_flag_%s;\n", node->lambda.captured_vars[i]);
                }
            }
            emitter_dedent(&ctx->cg.emitter);
            EMIT(ctx, "};\n\n");

            // Generate Drop function for the closure context
            EMIT(ctx, "static void %s_drop(void* _ctx) {\n", name);
            emitter_indent(&ctx->cg.emitter);
            EMIT(ctx, "struct %s_Ctx* ctx = (struct %s_Ctx*)_ctx;\n", name, name);

            for (int i = 0; i < node->lambda.capture_count; i++)
            {
                if (node->lambda.capture_modes && node->lambda.capture_modes[i] == 0 &&
                    capture_needs_drop(ctx, node, i))
                {
                    const char *flag = node->lambda.captured_vars[i];
                    const char *var = c_name(ctx, flag);
                    Type *captured = node->lambda.captured_types_info[i];
                    if (is_owning_closure(captured))
                    {
                        EMIT(ctx,
                             "if (ctx->__z_drop_flag_%s && ctx->%s.drop) "
                             "ctx->%s.drop(ctx->%s.ctx);\n",
                             flag, var, var, var);
                    }
                    else
                    {
                        EMIT(ctx, "if (ctx->__z_drop_flag_%s) %s__Drop__glue(&ctx->%s);\n", flag,
                             drop_glue_name(captured), var);
                    }
                }
            }

            EMIT(ctx, "free(_ctx);\n");
            emitter_dedent(&ctx->cg.emitter);
            EMIT(ctx, "}\n\n");
        }

        // A return type or a parameter type nothing told is `void*`.
        Type *void_pointer = type_new_ptr(type_new(TYPE_VOID));
        Type *ret = node->type_info->inner;
        char *after =
            emit_function_head(ctx, (ret && ret->kind != TYPE_UNKNOWN) ? ret : void_pointer, name);

        if (!node->lambda.is_bare)
        {
            EMIT(ctx, "void* _ctx");
        }

        for (int i = 0; i < node->lambda.count; i++)
        {
            if (!node->lambda.is_bare || i > 0)
            {
                EMIT(ctx, ", ");
            }

            Type *param = node->type_info->args[i];
            emit_c_decl(ctx, (param && param->kind != TYPE_UNKNOWN) ? param : void_pointer,
                        c_name(ctx, node->lambda.param_names[i]));
        }
        EMIT(ctx, ")%s {\n", after);
        zfree(after);
        emitter_indent(&ctx->cg.emitter);

        if (node->lambda.capture_count > 0)
        {
            EMIT(ctx, "struct %s_Ctx* ctx = (struct %s_Ctx*)_ctx;\n", name, name);
        }

        ctx->cg.current_lambda = node;
        if (node->lambda.body && node->lambda.body->kind == NODE_BLOCK)
        {
            if (node->lambda.is_expression && node->type_info->inner &&
                node->type_info->inner->kind != TYPE_VOID)
            {
                ASTNode *stmt = node->lambda.body->block.statements;
                while (stmt)
                {
                    if (stmt->next == NULL)
                    {
                        if (stmt->kind != NODE_RETURN)
                        {
                            EMIT(ctx, "return ");
                        }
                        codegen_node_single(ctx, stmt);
                    }
                    else
                    {
                        codegen_node_single(ctx, stmt);
                    }
                    stmt = stmt->next;
                }
            }
            else
            {
                codegen_walker(ctx, node->lambda.body->block.statements);
            }
        }
        else if (node->lambda.body)
        {
            if (node->type_info->inner && node->type_info->inner->kind != TYPE_VOID &&
                node->lambda.body->kind != NODE_RETURN)
            {
                EMIT(ctx, "return ");
            }
            codegen_node_single(ctx, node->lambda.body);
            EMIT(ctx, ";\n");
        }
        ctx->cg.current_lambda = NULL;

        emit_defers_down_to(ctx, 0);

        emitter_dedent(&ctx->cg.emitter);
        EMIT(ctx, "}\n\n");

        ctx->cg.defer_count = saved_defer;
        cur = cur->next;
    }
    cg_use_header(ctx);
}

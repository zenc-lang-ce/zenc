// SPDX-License-Identifier: MIT
#include "../parser/parser.h"

#include "../ast/ast.h"
#include "../constants.h"
#include "../zprep.h"
#include "codegen.h"
#include "codegen_internal.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "analysis/drop_traits.h"

// The C names of the types a struct or enum holds by value (its fields, or its
// variants' payloads): topo_sort_structs orders it after each struct or enum of those names.
typedef struct
{
    int count;
    char **names;
} NodeDeps;

// Adds what `t` holds by value: itself, or an array's elements. An opaque alias holds what it
// names; a pointer holds nothing.
static void node_deps_add(NodeDeps *deps, Type *t)
{
    t = resolve_alias(t);
    while (t && t->kind == TYPE_ARRAY && t->array_size > 0)
    {
        t = resolve_alias(t->inner);
    }
    if (!t || t->kind == TYPE_POINTER || t->kind == TYPE_FUNCTION)
    {
        return;
    }
    deps->names = xrealloc(deps->names, (size_t)(deps->count + 1) * sizeof(char *));
    deps->names[deps->count++] = type_mangle_spelling(t);
}

static void node_deps_build(ASTNode *node, NodeDeps *deps)
{
    memset(deps, 0, sizeof(*deps));
    if (node->kind == NODE_STRUCT)
    {
        for (ASTNode *field = node->strct.fields; field; field = field->next)
        {
            if (field->kind == NODE_FIELD)
            {
                node_deps_add(deps, field->type_info);
            }
        }
    }
    else if (node->kind == NODE_ENUM)
    {
        for (ASTNode *variant = node->enm.variants; variant; variant = variant->next)
        {
            if (variant->kind == NODE_ENUM_VARIANT && variant->variant.payload)
            {
                node_deps_add(deps, variant->variant.payload);
            }
        }
    }
}

static int count_sortable_nodes_internal(ASTNode *head, VisitedModules **visited, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in count_sortable_nodes (circular imports?)");
    }
    int count = 0;
    ASTNode *n = head;
    while (n)
    {
        if (n->kind == NODE_STRUCT || n->kind == NODE_ENUM || n->kind == NODE_TRAIT)
        {
            count++;
        }
        else if (n->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, n->import_stmt.path))
            {
                mark_module_visited(visited, n->import_stmt.path);
                count +=
                    count_sortable_nodes_internal(n->import_stmt.module_root, visited, depth + 1);
            }
        }
        else if (n->kind == NODE_ROOT)
        {
            // Avoid same-root recursion if children == head
            if (n->root.children != head)
            {
                count += count_sortable_nodes_internal(n->root.children, visited, depth + 1);
            }
        }
        n = n->next;
    }
    return count;
}

static int count_sortable_nodes(ASTNode *head)
{
    VisitedModules *visited = NULL;
    int count = count_sortable_nodes_internal(head, &visited, 0);
    free_visited_modules(visited);
    return count;
}

static void collect_sortable_nodes_internal(ASTNode *head, ASTNode **nodes, int *idx,
                                            VisitedModules **visited, int depth)
{
    if (depth > 1024)
    {
        zfatal("Infinite recursion detected in collect_sortable_nodes (circular imports?)");
    }
    ASTNode *n = head;
    while (n)
    {
        if (n->kind == NODE_STRUCT || n->kind == NODE_ENUM || n->kind == NODE_TRAIT)
        {
            nodes[(*idx)++] = n;
        }
        else if (n->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, n->import_stmt.path))
            {
                mark_module_visited(visited, n->import_stmt.path);
                collect_sortable_nodes_internal(n->import_stmt.module_root, nodes, idx, visited,
                                                depth + 1);
            }
        }
        else if (n->kind == NODE_ROOT)
        {
            // Avoid same-root recursion if children == head
            if (n->root.children != head)
            {
                collect_sortable_nodes_internal(n->root.children, nodes, idx, visited, depth + 1);
            }
        }
        n = n->next;
    }
}

static void collect_sortable_nodes(ASTNode *head, ASTNode **nodes, int *idx)
{
    VisitedModules *visited = NULL;
    collect_sortable_nodes_internal(head, nodes, idx, &visited, 0);
    free_visited_modules(visited);
}

// The C struct of a tuple: a field `v0`, `v1`... for each element.
static ASTNode *tuple_struct(Type *tuple)
{
    ASTNode *def = ast_create(NODE_STRUCT);
    def->strct.name = type_mangle_spelling(tuple);
    def->type_info = tuple;
    ASTNode *tail = NULL;
    for (int i = 0; i < tuple->count; i++)
    {
        ASTNode *field = ast_create(NODE_FIELD);
        char name[32];
        snprintf(name, sizeof(name), "v%d", i);
        field->field.name = xstrdup(name);
        field->type_info = tuple->args[i];
        if (tail)
        {
            tail->next = field;
        }
        else
        {
            def->strct.fields = field;
        }
        tail = field;
    }
    return def;
}

// A struct or enum by its C name, to find the types of a name by binary search.
typedef struct
{
    const char *name;
    int index;
} SortName;

static int sort_name_cmp(const void *a, const void *b)
{
    const SortName *x = a;
    const SortName *y = b;
    int by_name = strcmp(x->name, y->name);
    if (by_name != 0)
    {
        return by_name;
    }
    return (x->index > y->index) - (x->index < y->index);
}

// The first of the `count` names equal to `name`, or NULL.
static const SortName *sort_name_find(const SortName *names, int count, const char *name)
{
    int lo = 0;
    int hi = count;
    while (lo < hi)
    {
        int mid = lo + (hi - lo) / 2;
        if (strcmp(names[mid].name, name) < 0)
        {
            lo = mid + 1;
        }
        else
        {
            hi = mid;
        }
    }
    return lo < count && strcmp(names[lo].name, name) == 0 ? &names[lo] : NULL;
}

// A node by the pass it is emitted in, then its place in the list.
typedef struct
{
    int pass;
    int index;
} SortSlot;

static int sort_slot_cmp(const void *a, const void *b)
{
    const SortSlot *x = a;
    const SortSlot *y = b;
    if (x->pass != y->pass)
    {
        return (x->pass > y->pass) - (x->pass < y->pass);
    }
    return (x->index > y->index) - (x->index < y->index);
}

// Topologically sort a list of struct/enum nodes.
//
// The order is that of a scan repeated until nothing changes: each pass goes through the
// nodes in their order and emits a trait at once, and a struct or enum once every other
// struct or enum it holds by value (NodeDeps) has been emitted. What is left (a cycle, or
// what holds one) goes last, in order.
//
// The scan compares every node with every other, on every pass. The same order comes from
// the pass each node is emitted in: a node goes in the first pass after each type it holds
// has gone, or in the same pass when that type comes before it in the list. So
//
//     pass(i) = max(1, pass(d) + (d > i ? 1 : 0) for each type d that i holds)
//
// worked out in dependency order (Kahn's algorithm); then the nodes in (pass, index) order.
static ASTNode *topo_sort_structs(ASTNode *head)
{
    if (!head)
    {
        return NULL;
    }

    // Count all nodes (structs + enums + traits).
    int count = count_sortable_nodes(head);
    if (count <= 0)
    {
        return head;
    }

    ASTNode **nodes = xmalloc((size_t)count * sizeof(ASTNode *));
    int idx = 0;
    collect_sortable_nodes(head, nodes, &idx);

    // The structs and enums by C name. A trait is no type a field holds.
    SortName *names = xmalloc((size_t)count * sizeof(SortName));
    int name_count = 0;
    for (int j = 0; j < count; j++)
    {
        const char *name = declared_type_c_name(nodes[j]);
        if (name)
        {
            names[name_count].name = name;
            names[name_count].index = j;
            name_count++;
        }
    }
    qsort(names, (size_t)name_count, sizeof(SortName), sort_name_cmp);

    // The edges d -> i (i holds d), each once.
    int *need_count = xcalloc((size_t)count, sizeof(int));
    int **needed_by = xcalloc((size_t)count, sizeof(int *));
    int *needed_by_count = xcalloc((size_t)count, sizeof(int));
    int *needed_by_cap = xcalloc((size_t)count, sizeof(int));
    int *seen = xmalloc((size_t)count * sizeof(int)); // the last i that holds d
    for (int j = 0; j < count; j++)
    {
        seen[j] = -1;
    }
    for (int i = 0; i < count; i++)
    {
        if (nodes[i]->kind == NODE_TRAIT)
        {
            continue; // Traits have no dependencies, emitted at once.
        }
        NodeDeps deps;
        node_deps_build(nodes[i], &deps);
        for (int k = 0; k < deps.count; k++)
        {
            const SortName *end = names + name_count;
            for (const SortName *n = sort_name_find(names, name_count, deps.names[k]);
                 n && n < end && strcmp(n->name, deps.names[k]) == 0; n++)
            {
                int d = n->index;
                if (d == i || seen[d] == i)
                {
                    continue;
                }
                seen[d] = i;
                need_count[i]++;
                if (needed_by_count[d] == needed_by_cap[d])
                {
                    needed_by_cap[d] = needed_by_cap[d] ? needed_by_cap[d] * 2 : 4;
                    needed_by[d] = xrealloc(needed_by[d], sizeof(int) * (size_t)needed_by_cap[d]);
                }
                needed_by[d][needed_by_count[d]++] = i;
            }
        }
    }

    // Kahn's algorithm, working out each node's pass as its last dependency is met.
    int *pass = xmalloc((size_t)count * sizeof(int));
    int *ready = xmalloc((size_t)count * sizeof(int));
    int ready_head = 0;
    int ready_tail = 0;
    for (int i = 0; i < count; i++)
    {
        pass[i] = 1;
        if (need_count[i] == 0)
        {
            ready[ready_tail++] = i;
        }
    }
    while (ready_head < ready_tail)
    {
        int d = ready[ready_head++];
        for (int n = 0; n < needed_by_count[d]; n++)
        {
            int i = needed_by[d][n];
            int p = pass[d] + (d > i ? 1 : 0);
            if (p > pass[i])
            {
                pass[i] = p;
            }
            if (--need_count[i] == 0)
            {
                ready[ready_tail++] = i;
            }
        }
    }

    // The emitted nodes by (pass, index); then the rest (cycles), in order.
    SortSlot *slots = xmalloc((size_t)count * sizeof(SortSlot));
    int slot_count = 0;
    for (int i = 0; i < count; i++)
    {
        if (need_count[i] == 0)
        {
            slots[slot_count].pass = pass[i];
            slots[slot_count].index = i;
            slot_count++;
        }
    }
    qsort(slots, (size_t)slot_count, sizeof(SortSlot), sort_slot_cmp);
    for (int i = 0; i < count; i++)
    {
        if (need_count[i] != 0)
        {
            slots[slot_count].pass = 0;
            slots[slot_count].index = i;
            slot_count++;
        }
    }

    // Now build the linked list in the correct order.
    for (int i = 0; i + 1 < slot_count; i++)
    {
        nodes[slots[i].index]->next = nodes[slots[i + 1].index];
    }
    nodes[slots[slot_count - 1].index]->next = NULL;
    ASTNode *result = nodes[slots[0].index];

    zfree(nodes);
    zfree(names);
    zfree(need_count);
    zfree(needed_by);
    zfree(needed_by_count);
    zfree(needed_by_cap);
    zfree(seen);
    zfree(pass);
    zfree(ready);
    zfree(slots);
    return result;
}

// Helper structure for tracking emitted content to prevent duplicates
typedef struct EmittedContent
{
    char *content;
    struct EmittedContent *next;
} EmittedContent;

// Check if content has already been emitted
static int is_content_emitted(EmittedContent *list, const char *content)
{
    while (list)
    {
        if (strcmp(list->content, content) == 0)
        {
            return 1;
        }
        list = list->next;
    }
    return 0;
}

// Mark content as emitted
static void mark_content_emitted(EmittedContent **list, const char *content)
{
    EmittedContent *node = xmalloc(sizeof(EmittedContent));
    node->content = xstrdup(content);
    node->next = *list;
    *list = node;
}

// Free emitted content list
static void free_emitted_list(EmittedContent *list)
{
    while (list)
    {
        EmittedContent *next = list->next;
        zfree(list->content);
        zfree(list);
        list = next;
    }
}

static void emit_raw_statements_internal(ParserContext *ctx, ASTNode *node,
                                         VisitedModules **visited, int depth, int preproc_only,
                                         EmittedContent **emitted_raw)
{
    if (depth > 1024)
    {
        zfatal(
            "Infinite recursion detected in emit_raw_statements_internal (ctx, circular imports?)");
    }
    while (node)
    {
        if (node->kind == NODE_IMPORT)
        {
            if (!is_module_visited(*visited, node->import_stmt.path))
            {
                mark_module_visited(visited, node->import_stmt.path);
                emit_raw_statements_internal(ctx, node->import_stmt.module_root, visited, depth + 1,
                                             preproc_only, emitted_raw);
            }
            node = node->next;
            continue;
        }
        else if (node->kind == NODE_ROOT)
        {
            emit_raw_statements_internal(ctx, node->root.children, visited, depth + 1, preproc_only,
                                         emitted_raw);
            node = node->next;
            continue;
        }

        if ((node->kind == NODE_RAW_STMT || node->kind == NODE_PREPROC_DIRECTIVE) &&
            node->raw_stmt.content)
        {
            const char *content = node->raw_stmt.content;
            while (*content == ' ' || *content == '\t' || *content == '\n')
            {
                content++;
            }

            int is_preproc = (*content == '#');

            if ((preproc_only && is_preproc) || (!preproc_only && !is_preproc))
            {
                if (!is_content_emitted(*emitted_raw, node->raw_stmt.content))
                {
                    EMIT(ctx, "%s\n", node->raw_stmt.content);
                    mark_content_emitted(emitted_raw, node->raw_stmt.content);
                }
            }
        }
        node = node->next;
    }
}

// The Zen C name of the struct or enum node `s`.
static const char *type_node_name(ASTNode *s)
{
    return s->kind == NODE_ENUM ? declared_type_c_name(s) : declared_type_c_name(s);
}

// The name of the struct or enum node `s` in C: its `@link_name`, if it has one.
static const char *struct_c_type(ASTNode *s)
{
    return s->link_name ? s->link_name : type_node_name(s);
}

// Whether the struct node `s` gets a drop glue: a struct with Drop, or the struct of a tuple that
// holds a value that needs dropping.
static int struct_has_drop_glue(ParserContext *ctx, ASTNode *s)
{
    if (s->kind == NODE_ENUM)
    {
        return s->type_info && !s->enm.is_template && s->type_info->traits.has_drop;
    }
    if (s->kind != NODE_STRUCT || !s->type_info || s->strct.is_template)
    {
        return 0;
    }
    if (s->type_info->kind == TYPE_TUPLE)
    {
        return type_needs_drop(ctx, s->type_info);
    }
    return s->type_info->traits.has_drop;
}

static void emit_auto_drop_glues(ParserContext *ctx, ASTNode *structs)
{
    ASTNode *s = structs;
    while (s)
    {
        if (struct_has_drop_glue(ctx, s))
        {
            const char *sname = type_node_name(s);
            // Split, its type's unit defines it and the header declares it (_z_drop names it).
            if (cg_is_split(ctx))
            {
                if (s->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", s->cfg_condition);
                }
                EMIT(ctx, "void %s__Drop__glue(%s *self);\n", sname, struct_c_type(s));
                if (s->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
                cg_use_unit(ctx, declaration_unit(ctx, s));
            }
            if (s->cfg_condition)
            {
                EMIT(ctx, "#if %s\n", s->cfg_condition);
            }
            EMIT(ctx, "// Auto-Generated RAII Glue for %s\n", sname);
            EMIT(ctx, "void %s__Drop__glue(%s *self) {\n", sname, struct_c_type(s));

            // The type's own `impl Drop` (traits.declares_drop) runs before its fields' drops.
            char *drop_method = mangle_method_symbol(sname, "Drop", "drop");
            if (s->type_info->traits.declares_drop)
            {
                EMIT(ctx, "    %s(self);\n", drop_method);
            }

            if (s->kind == NODE_ENUM && enum_has_payload(s))
            {
                // The payload of the active variant.
                EMIT(ctx, "    switch (self->tag) {\n");
                for (ASTNode *v = s->enm.variants; v; v = v->next)
                {
                    if (v->kind != NODE_ENUM_VARIANT || !type_needs_drop(ctx, v->variant.payload))
                    {
                        continue;
                    }
                    char lvalue[MAX_SHORT_MSG_LEN];
                    snprintf(lvalue, sizeof(lvalue), "self->data.%s", c_name(ctx, v->variant.name));
                    EMIT(ctx, "    case %s_Tag: %s break;\n",
                         mangle_variant_symbol(struct_c_type(s), v->variant.name),
                         drop_value_stmt(v->variant.payload, lvalue, 0));
                }
                EMIT(ctx, "    default: break;\n    }\n");
            }

            ASTNode *field = s->kind == NODE_STRUCT ? s->strct.fields : NULL;
            while (field)
            {
                Type *ft = field->type_info;
                const char *f = field->field.name;
                if (is_owning_closure(ft))
                {
                    EMIT(ctx, "    if (self->%s.drop) self->%s.drop(self->%s.ctx);\n", f, f, f);
                }
                else if (ft &&
                         (((ft->kind == TYPE_STRUCT || ft->kind == TYPE_ENUM) && ft->name) ||
                          ft->kind == TYPE_TUPLE) &&
                         type_needs_drop(ctx, ft))
                {
                    EMIT(ctx, "    %s__Drop__glue(&self->%s);\n", drop_glue_name(ft), f);
                }
                else if (ft && ft->kind == TYPE_ARRAY && type_needs_drop(ctx, ft))
                {
                    char lvalue[MAX_SHORT_MSG_LEN];
                    snprintf(lvalue, sizeof(lvalue), "self->%s", f);
                    EMIT(ctx, "    %s\n", drop_value_stmt(ft, lvalue, 0));
                }
                field = field->next;
            }
            EMIT(ctx, "}\n\n");
            if (s->cfg_condition)
            {
                EMIT(ctx, "#endif\n");
            }
            EMIT(ctx, "\n");
            cg_use_header(ctx);
        }
        s = s->next;
    }
}

static void emit_generic_drop_macro(ParserContext *ctx, ASTNode *structs)
{
    (void)ctx;
    if (ctx->config->use_cpp && !ctx->config->use_cuda)
    {
        EMIT(ctx, "// Global Generic Drop Dispatch (C++ Overloads)\n");
        EMIT(ctx, "#ifdef __cplusplus\n");
        EMIT(ctx, "} // end extern \"C\"\n");
        EMIT(ctx, "template<typename T> inline void _z_drop(T& x) { (void)x; }\n");
        EMIT(ctx, "template<typename T> inline void _z_drop(T* x) { (void)x; }\n");

        ASTNode *s = structs;
        while (s)
        {
            if (struct_has_drop_glue(ctx, s))
            {
                if (s->cfg_condition)
                {
                    EMIT(ctx, "#if %s\n", s->cfg_condition);
                }
                const char *sname = type_node_name(s);
                const char *ctype = struct_c_type(s);
                EMIT(ctx, "inline void _z_drop(%s& x) { %s__Drop__glue(&x); }\n", ctype, sname);
                EMIT(ctx, "inline void _z_drop(%s* x) { if(x) %s__Drop__glue(x); }\n", ctype,
                     sname);
                if (s->cfg_condition)
                {
                    EMIT(ctx, "#endif\n");
                }
            }
            s = s->next;
        }
        EMIT(ctx, "extern \"C\" {\n");
        EMIT(ctx, "#endif\n\n");
    }
    else
    {
        EMIT(ctx, "// Global Generic Drop Dispatch\n");
        EMIT(ctx, "#define _z_drop(x) _Generic((x)");

        ASTNode *s = structs;
        while (s)
        {
            if (struct_has_drop_glue(ctx, s))
            {
                const char *sname = type_node_name(s);
                EMIT(ctx, ", \\\n    %s: %s__Drop__glue((void*)&(x))", struct_c_type(s), sname);
            }
            s = s->next;
        }

        EMIT(ctx, ", \\\n    default: (void)0)\n\n");
    }
}

// Walk the AST and replace NODE_COMPTIME nodes with their generated children.
// This must run before codegen so that emitted declarations (structs, functions)
// appear in the root children list.
static void flatten_comptime_nodes(ASTNode *node);

// In the list whose head is at `pp`, puts in place of each NODE_COMPTIME that generated
// code the code it generated, and flattens under every other node.
static void flatten_comptime_list(ASTNode **pp)
{
    while (*pp)
    {
        if ((*pp)->kind == NODE_COMPTIME && (*pp)->comptime.generated)
        {
            ASTNode *gen = (*pp)->comptime.generated;
            ASTNode *gen_last = gen;
            while (gen_last->next)
            {
                gen_last = gen_last->next;
            }
            gen_last->next = (*pp)->next;
            // Look at the same place again: the generated code may start with a comptime.
            *pp = gen;
        }
        else
        {
            flatten_comptime_nodes(*pp);
            pp = &(*pp)->next;
        }
    }
}

static void flatten_comptime_nodes(ASTNode *node)
{
    // The body of a comptime block is interpreted, not emitted.
    if (!node || node->kind == NODE_COMPTIME)
    {
        return;
    }

    ASTChildren children = ast_children(node);
    for (int i = 0; i < children.count; i++)
    {
        flatten_comptime_list(children.slots[i]);
    }
}

// Main entry point for code generation.
void codegen_c_program(ParserContext *ctx, ASTNode *node)
{
    // Flatten any NODE_COMPTIME blocks into their generated AST nodes
    if (node)
    {
        flatten_comptime_nodes(node);
    }

    if (!node)
    {
        return;
    }
    if (node->kind == NODE_ROOT)
    {
        ctx->current_scope = ctx->global_scope;
        ASTNode *kids = node->root.children;
        while (kids && kids->kind == NODE_ROOT)
        {
            kids = kids->root.children;
        }

        ctx->cg.current_func_ret_type_info = NULL;
        ctx->cg.current_lambda = NULL;
        VisitedModules *visited = NULL;
        cg_begin_split(ctx);

        if (!ctx->cg.skip_preamble)
        {
            emit_preamble(ctx);
        }

        for (size_t i = 0; i < ctx->config->cfg_defines.length; i++)
        {
            EMIT(ctx, "#ifndef ZC_CFG_%s\n#define ZC_CFG_%s 1\n#endif\n",
                 ctx->config->cfg_defines.data[i], ctx->config->cfg_defines.data[i]);
        }

        emit_includes_and_aliases(ctx, kids, &visited);
        if (ctx->config->use_cpp && !ctx->config->use_cuda && !ctx->config->use_objc)
        {
            EMIT(ctx, "\n#ifdef __cplusplus\nextern \"C\" {\n#endif\n");
        }

        if (ctx->cg.hoist_out)
        {
            long pos = ftell(ctx->cg.hoist_out);
            if (pos < 0)
            {
                pos = 0;
            }
            rewind(ctx->cg.hoist_out);
            char buf[4096];
            size_t n;
            while (ctx->cg.hoist_out && (n = fread(buf, 1, sizeof(buf), ctx->cg.hoist_out)) > 0)
            {
                emitter_write(&(ctx)->cg.emitter, buf, 1 * n);
            }
            fseek(ctx->cg.hoist_out, pos, SEEK_SET);
        }

        ASTNode *merged = NULL;
        ASTNode *merged_tail = NULL;

        ASTNode *s = ctx->instantiated_structs;
        while (s)
        {
            ASTNode *copy = xmalloc(sizeof(ASTNode));
            *copy = *s;
            copy->next = NULL;
            if (!merged)
            {
                merged = copy;
                merged_tail = copy;
            }
            else
            {
                merged_tail->next = copy;
                merged_tail = copy;
            }
            s = s->next;
        }

        StructRef *sr = ctx->parsed_structs_list;
        while (sr)
        {
            if (sr->node)
            {
                ASTNode *copy = xmalloc(sizeof(ASTNode));
                *copy = *sr->node;
                copy->next = NULL;
                if (!merged)
                {
                    merged = copy;
                    merged_tail = copy;
                }
                else
                {
                    merged_tail->next = copy;
                    merged_tail = copy;
                }
            }
            sr = sr->next;
        }

        StructRef *er = ctx->parsed_enums_list;
        while (er)
        {
            if (er->node)
            {
                ASTNode *copy = xmalloc(sizeof(ASTNode));
                *copy = *er->node;
                copy->next = NULL;
                if (!merged)
                {
                    merged = copy;
                    merged_tail = copy;
                }
                else
                {
                    merged_tail->next = copy;
                    merged_tail = copy;
                }
            }
            er = er->next;
        }

        // A top-level struct or enum is merged unless one of its kind and C name already is.
        zmap_FileSet merged_types = {0};
        for (ASTNode *m = merged; m; m = m->next)
        {
            if ((m->kind == NODE_STRUCT || m->kind == NODE_ENUM) && declared_type_c_name(m))
            {
                name_set_add(&merged_types, declared_type_c_name(m),
                             m->kind == NODE_STRUCT ? "struct" : "enum");
            }
        }
        for (ASTNode *k = kids; k; k = k->next)
        {
            if (k->kind != NODE_STRUCT && k->kind != NODE_ENUM)
            {
                continue;
            }
            const char *type_name = declared_type_c_name(k);
            if (type_name &&
                !name_set_add(&merged_types, type_name, k->kind == NODE_STRUCT ? "struct" : "enum"))
            {
                continue;
            }
            ASTNode *copy = xmalloc(sizeof(ASTNode));
            *copy = *k;
            copy->next = NULL;
            if (!merged)
            {
                merged = copy;
                merged_tail = copy;
            }
            else
            {
                merged_tail->next = copy;
                merged_tail = copy;
            }
        }

        // The structs of the tuples the program uses take part in the ordering: a tuple holding a
        // struct by value must come after it, and an enum carrying a tuple after the tuple. Two
        // tuples registered apart may be one now (`(Num, int)` read before `alias Num = int`).
        zvec_Text emitted_tuples = {0};
        for (TupleType *tup = ctx->used_tuples; tup; tup = tup->next)
        {
            char *name = type_mangle_spelling(tup->type);
            int seen = 0;
            for (size_t i = 0; i < emitted_tuples.length && !seen; i++)
            {
                seen = strcmp(emitted_tuples.data[i], name) == 0;
            }
            if (seen)
            {
                continue;
            }
            zvec_push_Text(&emitted_tuples, name);
            ASTNode *def = tuple_struct(tup->type);
            if (!merged)
            {
                merged = def;
            }
            else
            {
                merged_tail->next = def;
            }
            merged_tail = def;
        }

        // Topologically sort.
        ASTNode *sorted = topo_sort_structs(merged);

        print_type_defs(ctx, sorted);
        emit_global_aliases(ctx);

        visited = NULL;
        emit_type_aliases(ctx, kids, &visited);

        // Tagged-enum constructor prototypes name their payload types: they go
        // after the payload-less enums (print_type_defs) and the aliases.
        if (!ctx->config->use_cpp)
        {
            emit_enum_protos(ctx, sorted);
        }

        visited = NULL;
        emit_trait_defs(ctx, kids, &visited);

        // Track emitted raw statements to prevent duplicates
        EmittedContent *emitted_raw = NULL;

        // First pass: emit ONLY preprocessor directives before struct defs
        VisitedModules *raw_visited_1 = NULL;
        emit_raw_statements_internal(ctx, kids, &raw_visited_1, 0, 1, &emitted_raw);

        if (sorted)
        {
            emit_struct_defs(ctx, sorted, &visited);
        }

        // Second pass: emit non-preprocessor raw statements after struct defs. Split, every unit
        // sees them, as it sees the types: a definition with external linkage there makes
        // --incremental build one unit (incremental_obstacle).
        cg_use_header(ctx);
        VisitedModules *raw_visited_2 = NULL;
        emit_raw_statements_internal(ctx, kids, &raw_visited_2, 0, 0, &emitted_raw);

        // Emit type aliases was here (moved up)

        ASTNode *merged_globals = NULL; // Head

        // A global is merged unless one of its C name and @cfg condition already is: `@cfg(X)
        // let g` and `@cfg(not(X)) let g` are alternatives.
        zmap_FileSet merged_global_names = {0};
        for (StructRef *struct_ref = ctx->parsed_globals_list; struct_ref;
             struct_ref = struct_ref->next)
        {
            ASTNode *global = struct_ref->node;
            if (!global)
            {
                continue;
            }
            if ((global->kind == NODE_VAR_DECL || global->kind == NODE_CONST) &&
                global->var_decl.name && variable_c_name(global) &&
                !name_set_add(&merged_global_names, variable_c_name(global), global->cfg_condition))
            {
                continue;
            }
            ASTNode *copy = xmalloc(sizeof(ASTNode));
            *copy = *global;
            copy->next = merged_globals;
            merged_globals = copy;
        }

        ASTNode *merged_funcs = NULL;
        ASTNode *merged_funcs_tail = NULL;

        if (ctx->instantiated_funcs)
        {
            ASTNode *fn_node = ctx->instantiated_funcs;
            while (fn_node)
            {
                ASTNode *copy = xmalloc(sizeof(ASTNode));
                *copy = *fn_node;
                copy->next = NULL;
                if (!merged_funcs)
                {
                    merged_funcs = copy;
                    merged_funcs_tail = copy;
                }
                else
                {
                    merged_funcs_tail->next = copy;
                    merged_funcs_tail = copy;
                }
                fn_node = fn_node->next;
            }
        }

        if (ctx->parsed_funcs_list)
        {
            StructRef *fn_ref = ctx->parsed_funcs_list;
            while (fn_ref)
            {
                ASTNode *copy = xmalloc(sizeof(ASTNode));
                *copy = *fn_ref->node;
                copy->next = NULL;
                if (!merged_funcs)
                {
                    merged_funcs = copy;
                    merged_funcs_tail = copy;
                }
                else
                {
                    merged_funcs_tail->next = copy;
                    merged_funcs_tail = copy;
                }
                fn_ref = fn_ref->next;
            }
        }

        if (ctx->parsed_impls_list)
        {
            StructRef *impl_ref = ctx->parsed_impls_list;
            while (impl_ref)
            {
                ASTNode *copy = xmalloc(sizeof(ASTNode));
                *copy = *impl_ref->node;
                copy->next = NULL;
                if (!merged_funcs)
                {
                    merged_funcs = copy;
                    merged_funcs_tail = copy;
                }
                else
                {
                    merged_funcs_tail->next = copy;
                    merged_funcs_tail = copy;
                }
                impl_ref = impl_ref->next;
            }
        }

        name_lambdas(ctx, kids);

        visited = NULL;
        emit_trait_wrappers(ctx, kids, &visited);

        visited = NULL;
        emit_protos(ctx, merged_funcs, &visited);

        visited = NULL;
        emit_globals(ctx, merged_globals, &visited);

        emit_impl_vtables(ctx);
        emit_auto_drop_glues(ctx, sorted);
        emit_generic_drop_macro(ctx, sorted);

        emit_lambda_defs(ctx);

        int test_count = emit_tests_and_runner(ctx, kids);

        emit_function_bodies(ctx, merged_funcs);

        int has_user_main = 0;
        ASTNode *chk = merged_funcs;
        while (chk)
        {
            if (chk->kind == NODE_FUNCTION && strcmp(function_c_name(chk), "main") == 0)
            {
                has_user_main = 1;
                break;
            }
            chk = chk->next;
        }

        cg_use_unit(ctx, program_unit(ctx));
        if (cg_is_split(ctx))
        {
            EMIT(ctx, "\nint _zc_test_failures = 0;\nint _zc_in_test = 0;\n");
        }
        if (!has_user_main && test_count > 0)
        {
            EMIT(ctx, "\nint main() { return _z_run_tests(); }\n");
        }

        if (ctx->config->use_cpp && !ctx->config->use_cuda && !ctx->config->use_objc)
        {
            EMIT(ctx, "\n#ifdef __cplusplus\n}\n#endif\n");
        }

        cg_end_split(ctx);

        // Clean up emitted content tracking list
        free_emitted_list(emitted_raw);
        free_visited_modules(visited);
    }
}

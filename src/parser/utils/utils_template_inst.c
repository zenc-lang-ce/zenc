// SPDX-License-Identifier: MIT
#include "plugins/plugin_manager.h"
#include "parser.h"
#include "utils/format_expr.h"
#include "utils/colors.h"
#include "utils/utils.h"
#include "constants.h"
#include "ast/primitives.h"
#include <ctype.h>
#include "analysis/const_fold.h"
#include <stdlib.h>
#include <string.h>

// The instance of a generic whose C name is `name`, or NULL.
Instantiation *find_instantiation(ParserContext *ctx, const char *name)
{
    Instantiation **found = name && ctx->instantiations_by_name.hash_func
                                ? zmap_get(&ctx->instantiations_by_name, name)
                                : NULL;
    return found ? *found : NULL;
}

GenericTemplate *find_generic_template(ParserContext *ctx, const char *name)
{
    for (GenericTemplate *gt = ctx->templates; gt; gt = gt->next)
    {
        if (strcmp(gt->name, name) == 0)
        {
            return gt;
        }
    }
    return NULL;
}

// Whether an instance's arguments still name a generic parameter (`Vec<T>` inside its
// template): it is instantiated once the parameter is bound.
static int args_name_generic(ParserContext *ctx, Type **args, int count)
{
    for (int i = 0; i < count; i++)
    {
        if (type_is_generic_dependent(ctx, args[i]))
        {
            return 1;
        }
    }
    return 0;
}

static void instantiate_generic(ParserContext *ctx, const char *tpl, Type **args, int count,
                                Token token);
static void trigger_node_instantiations(ParserContext *ctx, ASTNode *node);

// How deep an instance's type arguments may nest. A template that names a bigger instance of itself
// (`next: Node<Node<T>>*` in `Node<T>`, a call of `f<T*>` in `f<T>`) asks for instances without
// end, each one level deeper; no program writes types this deep by hand.
#define MAX_INSTANCE_NESTING 64

// How many levels the type `t` nests (pointers, arrays and type arguments), counted up to `limit`.
static int type_nesting(Type *t, int limit)
{
    if (!t || limit <= 0)
    {
        return 0;
    }
    int deepest = type_nesting(t->inner, limit - 1);
    for (int i = 0; t->args && i < t->count; i++)
    {
        int depth = type_nesting(t->args[i], limit - 1);
        deepest = depth > deepest ? depth : deepest;
    }
    return 1 + deepest;
}

// Whether the instance of `name` with `args` nests deeper than MAX_INSTANCE_NESTING (an error).
static int instance_nests_too_deep(const char *name, Type **args, int count, Token token)
{
    for (int i = 0; i < count; i++)
    {
        if (type_nesting(args[i], MAX_INSTANCE_NESTING + 1) > MAX_INSTANCE_NESTING)
        {
            zpanic_at(token,
                      "The instance of '%s' nests its types more than %d deep: the template "
                      "names a bigger instance of itself",
                      name, MAX_INSTANCE_NESTING);
            return 1;
        }
    }
    return 0;
}

void instantiate_type(ParserContext *ctx, Type *instance, Token token)
{
    if (!instance || (instance->kind != TYPE_STRUCT && instance->kind != TYPE_ENUM) ||
        instance->count == 0 || !instance->args ||
        args_name_generic(ctx, instance->args, instance->count))
    {
        return;
    }
    // A lookahead only asks whether a type is written there. What it read may not be one: in
    // `(f<int>())`, `f` is a generic function, which is no template to instantiate.
    if (ctx->is_speculative)
    {
        return;
    }
    // While declarations are read, an instance waits for them: its template, its arguments, the
    // structs its template uses and its impls may all be declared further down.
    if (!ctx->declarations_read)
    {
        PendingInstance *p = xcalloc(1, sizeof(PendingInstance));
        p->type = instance;
        p->token = token;
        if (ctx->pending_instances_tail)
        {
            ctx->pending_instances_tail->next = p;
        }
        else
        {
            ctx->pending_instances = p;
        }
        ctx->pending_instances_tail = p;
        return;
    }
    instantiate_generic(ctx, instance->name, instance->args, instance->count, token);
}

void resolve_pending_instances(ParserContext *ctx)
{
    PendingInstance *p = ctx->pending_instances;
    ctx->pending_instances = NULL;
    ctx->pending_instances_tail = NULL;
    for (; p; p = p->next)
    {
        instantiate_type(ctx, p->type, p->token);
    }
}

static void trigger_type_instantiation(ParserContext *ctx, Type *t)
{
    if (!t)
    {
        return;
    }

    if ((t->kind == TYPE_STRUCT || t->kind == TYPE_ENUM) && t->count > 0 && t->args && t->name)
    {
        if (find_generic_template(ctx, t->name))
        {
            Token no_token = {0};
            instantiate_type(ctx, t, no_token);
        }
    }

    // Recursive scan
    trigger_type_instantiation(ctx, t->inner);
    if (t->args)
    {
        for (int i = 0; i < t->count; i++)
        {
            trigger_type_instantiation(ctx, t->args[i]);
        }
    }
}

static void trigger_instantiations(ParserContext *ctx, ASTNode *node)
{
    // The siblings in a loop, the children by recursion: one call per sibling took a stack frame
    // per statement of a body.
    for (; node; node = node->next)
    {
        trigger_node_instantiations(ctx, node);
    }
}

static void trigger_node_instantiations(ParserContext *ctx, ASTNode *node)
{
    // Process type information
    if (node->type_info)
    {
        trigger_type_instantiation(ctx, node->type_info);
    }

    // Process current node
    if (node->kind == NODE_EXPR_SIZEOF)
    {
        trigger_type_instantiation(ctx, node->size_of.target_type_info);
    }
    else if (node->kind == NODE_EXPR_VAR && node->var_ref.instance.name)
    {
        instantiate_function(ctx, node->var_ref.instance, node->token);
    }

    ASTChildren children = ast_children(node);
    for (int i = 0; i < children.count; i++)
    {
        trigger_instantiations(ctx, *children.slots[i]);
    }
}

// A function copied for an instance before the body of `template_function` was read: it gets
// its copy of the body in copy_instance_bodies.
static void remember_body_copy(ParserContext *ctx, ASTNode *instance, ASTNode *template_function,
                               Bindings bindings, const char *template_name,
                               const char *instance_name)
{
    if (template_function->func.body || instance->kind != NODE_FUNCTION)
    {
        return;
    }
    BodyCopy *c = xcalloc(1, sizeof(BodyCopy));
    c->instance = instance;
    c->template_function = template_function;
    c->bindings = bindings;
    c->template_name = template_name;
    c->instance_name = instance_name;
    c->next = ctx->body_copies;
    ctx->body_copies = c;
}

void copy_instance_bodies(ParserContext *ctx)
{
    while (ctx->body_copies)
    {
        // Taken out first: the generics the body names may copy more functions.
        BodyCopy *c = ctx->body_copies;
        ctx->body_copies = c->next;
        c->instance->func.body = copy_ast_replacing(
            ctx, c->template_function->func.body, &c->bindings, c->template_name, c->instance_name);
        trigger_instantiations(ctx, c->instance->func.body);
    }
}

char *function_instance_name(FunctionInstance instance)
{
    char **args = xmalloc(sizeof(char *) * (size_t)instance.count);
    for (int i = 0; i < instance.count; i++)
    {
        args[i] = type_mangle_spelling(instance.args[i]);
    }
    return mangle_generic_name(instance.name, args, instance.count);
}

char *instantiate_function(ParserContext *ctx, FunctionInstance instance, Token token)
{
    GenericFuncTemplate *tpl = find_func_template(ctx, instance.name);
    if (!tpl)
    {
        return NULL;
    }

    char *mangled = function_instance_name(instance);
    if (args_name_generic(ctx, instance.args, instance.count) || find_func(ctx, mangled))
    {
        return mangled;
    }
    if (instance_nests_too_deep(instance.name, instance.args, instance.count, token))
    {
        return NULL;
    }

    Bindings b =
        bindings_new(tpl->generic_params, tpl->generic_param_count, instance.args, instance.count);
    ASTNode *new_fn = copy_ast_replacing(ctx, tpl->func_node, &b, NULL, NULL);
    if (!new_fn || new_fn->kind != NODE_FUNCTION)
    {
        return NULL;
    }

    // The copy keeps the template's written name; its C name adds the type arguments.
    new_fn->func.instance_args = instance.args;
    new_fn->func.instance_arg_count = instance.count;
    new_fn->func.generic_params = NULL;
    new_fn->func.generic_param_count = 0;

    // The instances the copy's signature names (`-> Triple<X, Y, Z>`).
    trigger_type_instantiation(ctx, new_fn->func.ret_type_info);
    for (int i = 0; i < new_fn->func.count; i++)
    {
        trigger_type_instantiation(ctx, new_fn->func.arg_types[i]);
    }

    remember_body_copy(ctx, new_fn, tpl->func_node, b, NULL, NULL);
    add_instantiated_func(ctx, new_fn);

    register_function(ctx, ctx->global_scope, new_fn, mangled, new_fn->func.is_export);

    trigger_instantiations(ctx, new_fn->func.body);

    return mangled;
}

// The type a value gives the template's parameter `param`, for a struct literal's field or a
// function's parameter of the type `field`: the value's type for a `T` field, its element for
// `[T]`, its target for `T*`.
Type *generic_arg_from_value(Type *field, Type *value, const char *param)
{
    Type *given = NULL;
    if (field && value && type_is_generic_param(field, param))
    {
        given = value;
    }
    else if (field && value && (field->kind == TYPE_ARRAY || field->kind == TYPE_POINTER) &&
             value->kind == field->kind && type_is_generic_param(field->inner, param))
    {
        given = value->inner;
    }
    if (given && given->lifetime_depth != 0)
    {
        // Where this value points is not part of the type every use of the instance shares.
        given = type_clone(given);
        given->lifetime_depth = 0;
    }
    return given;
}

int instantiate_generic_call(ParserContext *ctx, ASTNode *call)
{
    ASTNode *callee = call->call.callee;
    GenericFuncTemplate *tpl = find_func_template(ctx, callee->var_ref.name);
    if (!tpl || !tpl->func_node || tpl->generic_param_count != 1 || !tpl->func_node->func.arg_types)
    {
        return 0;
    }

    Type *inferred = NULL;
    ASTNode *arg = call->call.args;
    for (int i = 0; i < tpl->func_node->func.count && arg && !inferred; i++, arg = arg->next)
    {
        Type *actual = arg->type_info;
        if (!actual && arg->kind == NODE_EXPR_VAR)
        {
            actual = find_symbol_type_info(ctx, arg->var_ref.name);
        }
        inferred = generic_arg_from_value(tpl->func_node->func.arg_types[i], actual,
                                          tpl->generic_params[0]);
    }
    if (!inferred)
    {
        return 0;
    }

    FunctionInstance instance = {callee->var_ref.name, xmalloc(sizeof(Type *)), 1};
    instance.args[0] = inferred;
    char *mangled = instantiate_function(ctx, instance, call->token);
    if (!mangled)
    {
        return 0;
    }
    // The callee is the instance from here on.
    callee->var_ref.name = mangled;
    callee->var_ref.instance = instance;
    FuncSig *sig = find_func(ctx, mangled);
    if (sig)
    {
        call->definition_token = sig->decl_token;
        call->type_info = sig->ret_type ? sig->ret_type : type_new(TYPE_VOID);
    }
    return 1;
}

int instantiate_struct_literal(ParserContext *ctx, ASTNode *literal, Token token)
{
    GenericTemplate *tpl = find_generic_template(ctx, literal->struct_init.struct_name);
    if (!tpl || !tpl->struct_node || tpl->struct_node->kind != NODE_STRUCT ||
        tpl->struct_node->strct.generic_param_count == 0)
    {
        return 0;
    }

    Type *inferred = NULL;
    for (ASTNode *init = literal->struct_init.fields; init && !inferred; init = init->next)
    {
        ASTNode *field = tpl->struct_node->strct.fields;
        while (field && !(field->kind == NODE_FIELD && field->field.name && init->var_decl.name &&
                          strcmp(field->field.name, init->var_decl.name) == 0))
        {
            field = field->next;
        }
        if (field && init->var_decl.init_expr)
        {
            inferred = generic_arg_from_value(field->type_info, init->var_decl.init_expr->type_info,
                                              tpl->struct_node->strct.generic_params[0]);
        }
    }
    if (!inferred)
    {
        return 0;
    }

    Type *instance = type_new(TYPE_STRUCT);
    instance->name = literal->struct_init.struct_name;
    instance->args = xmalloc(sizeof(Type *));
    instance->args[0] = inferred;
    instance->count = 1;
    instantiate_type(ctx, instance, token);
    literal->type_info = instance;
    literal->struct_init.struct_name = type_def_name(instance);
    return 1;
}

void register_template(ParserContext *ctx, const char *name, ASTNode *node)
{
    GenericTemplate *t = xcalloc(1, sizeof(GenericTemplate));
    t->name = xstrdup(name);
    t->struct_node = node;
    t->next = ctx->templates;
    ctx->templates = t;
}

static ASTNode *copy_fields_replacing(ParserContext *ctx, ASTNode *fields, const Bindings *b)
{
    ASTNode *head = NULL;
    ASTNode **tail = &head;
    for (; fields; fields = fields->next)
    {
        ASTNode *n = ast_create(NODE_FIELD);
        n->token = fields->token; // Declared in the template.
        n->field.name = xstrdup(fields->field.name);

        // Replace formal types (Deep Copy)
        n->type_info = replace_type_formal(ctx, fields->type_info, b, NULL, NULL);

        // The instances the field's type names (`Node<T>*`).
        trigger_type_instantiation(ctx, n->type_info);

        *tail = n;
        tail = &n->next;
    }
    return head;
}

void instantiate_methods(ParserContext *ctx, GenericImplTemplate *it,
                         const char *mangled_struct_name, Type **args, int count)
{
    ASTNode *backup_next = it->impl_node->next;
    it->impl_node->next = NULL; // Break link to isolate node

    Bindings b = bindings_new(it->generic_params, it->generic_param_count, args, count);
    ASTNode *new_impl =
        copy_ast_replacing(ctx, it->impl_node, &b, it->struct_name, mangled_struct_name);

    it->impl_node->next = backup_next; // Restore

    ASTNode *meth = NULL;
    ASTNode *template_meth = NULL;
    const char *trait_name = NULL;
    Type *target = type_new_instance(it->struct_name, args, count);

    if (new_impl->kind == NODE_IMPL)
    {
        new_impl->impl.target = target;
        meth = new_impl->impl.methods;
        template_meth = it->impl_node->impl.methods;
    }
    else if (new_impl->kind == NODE_IMPL_TRAIT)
    {
        new_impl->impl_trait.target = target;
        trait_name = new_impl->impl_trait.trait_name;
        meth = new_impl->impl_trait.methods;
        template_meth = it->impl_node->impl_trait.methods;
    }

    while (meth && template_meth)
    {
        remember_body_copy(ctx, meth, template_meth, b, it->struct_name, mangled_struct_name);

        // The instance's name for the method: `Vec__int32_t__push`, `Wrap__int32_t__Show__show`.
        meth->func.trait_name = trait_name;
        meth->func.impl_target = target;
        register_function(ctx, ctx->global_scope, meth, function_c_name(meth),
                          meth->func.is_export);

        // The instances the method's return type names (`-> Option<T>`).
        trigger_type_instantiation(ctx, meth->func.ret_type_info);

        trigger_instantiations(ctx, meth->func.body);

        meth = meth->next;
        template_meth = template_meth->next;
    }
    add_instantiated_func(ctx, new_impl);
}

static void register_enum_constructor(ParserContext *ctx, const char *m, const char *var_name,
                                      int tag_id, Type *payload, Token token, int is_export)
{
    char *mangled_var = mangle_variant_symbol(m, var_name);
    register_enum_variant(ctx, var_name, m, tag_id);

    Type *ret_t = type_new_enum(m);

    if (payload)
    {
        Type **at = xmalloc(sizeof(Type *));
        at[0] = payload;
        register_func(ctx, ctx->global_scope, mangled_var, 1, NULL, at, ret_t, 0, NULL,
                      xstrdup(var_name), token, is_export);
    }
    else
    {
        register_func(ctx, ctx->global_scope, mangled_var, 0, NULL, NULL, ret_t, 0, NULL,
                      xstrdup(var_name), token, is_export);
    }
    zfree(mangled_var);
}

// The bindings of the parameters a struct or enum template declares to `args`.
static Bindings template_bindings(ASTNode *def, Type **args, int count)
{
    if (def->kind == NODE_ENUM)
    {
        return bindings_new(def->enm.generic_params, def->enm.generic_param_count, args, count);
    }
    return bindings_new(def->strct.generic_params, def->strct.generic_param_count, args, count);
}

// Instantiates the template `tpl` with `args`: its struct or enum, the constructors of its
// variants, and the methods of the generic impls registered so far (the later ones are
// instantiated when they are registered).
static void instantiate_generic(ParserContext *ctx, const char *tpl, Type **args, int count,
                                Token token)
{
    Type instance = {0};
    instance.kind = TYPE_STRUCT;
    instance.name = (char *)tpl;
    instance.args = args;
    instance.count = count;
    char *m = type_def_name(&instance);
    if (find_instantiation(ctx, m))
    {
        return;
    }
    if (instance_nests_too_deep(tpl, args, count, token))
    {
        return;
    }

    GenericTemplate *t = find_generic_template(ctx, tpl);
    if (!t)
    {
        zpanic_at(token, "Unknown generic: %s", tpl);
        return; // fault tolerance: zpanic_at returned, bail out
    }

    // Registered before the copy, which may name the instance again (`Node<T>*`).
    Instantiation *ni = xcalloc(1, sizeof(Instantiation));
    ni->name = xstrdup(m);
    ni->template_name = xstrdup(tpl);
    ni->args = args;
    ni->count = count;
    ni->next = ctx->instantiations;
    ctx->instantiations = ni;
    if (!ctx->instantiations_by_name.hash_func)
    {
        ctx->instantiations_by_name = zmap_init(InstantiationByName, zmap_hash_cstr, zmap_cmp_cstr);
    }
    zmap_put(&ctx->instantiations_by_name, ni->name, ni);

    Bindings b = template_bindings(t->struct_node, args, count);
    ASTNode *copy = NULL;

    if (t->struct_node->kind == NODE_STRUCT)
    {
        ASTNode *i = ast_create(NODE_STRUCT);
        i->strct.name = xstrdup(m);
        i->strct.is_template = 0;
        i->strct.is_export = t->struct_node->strct.is_export;

        // Copy type attributes (e.g. has_drop)
        i->type_info = type_new(TYPE_STRUCT);
        i->type_info->name = xstrdup(m);
        if (t->struct_node->type_info)
        {
            i->type_info->traits = t->struct_node->type_info->traits;
            i->type_info->is_restrict = t->struct_node->type_info->is_restrict;
        }
        i->strct.is_packed = t->struct_node->strct.is_packed;
        i->strct.is_union = t->struct_node->strct.is_union;
        i->strct.align = t->struct_node->strct.align;
        i->strct.fields = copy_fields_replacing(ctx, t->struct_node->strct.fields, &b);
        copy = i;
        register_struct_def(ctx, m, i);
    }
    else if (t->struct_node->kind == NODE_ENUM)
    {
        ASTNode *i = ast_create(NODE_ENUM);
        i->enm.name = xstrdup(m);
        i->enm.is_template = 0;
        i->enm.is_export = t->struct_node->enm.is_export;

        // Copy type attributes (e.g. has_drop)
        i->type_info = type_new_enum(m);
        if (t->struct_node->type_info)
        {
            i->type_info->traits = t->struct_node->type_info->traits;
        }

        ASTNode *h = 0, *tl = 0;
        ASTNode *v = t->struct_node->enm.variants;
        while (v)
        {
            ASTNode *nv = ast_create(NODE_ENUM_VARIANT);
            nv->token = v->token; // Declared in the template.
            nv->variant.name = xstrdup(v->variant.name);
            nv->variant.tag_id = v->variant.tag_id;
            nv->variant.payload_count = v->variant.payload_count;
            nv->variant.payload = replace_type_formal(ctx, v->variant.payload, &b, NULL, NULL);

            // Declared where the template declares the variant, not where it is instantiated.
            register_enum_constructor(ctx, m, nv->variant.name, nv->variant.tag_id,
                                      nv->variant.payload, v->token.line > 0 ? v->token : token,
                                      i->enm.is_export);

            if (!h)
            {
                h = nv;
            }
            else
            {
                tl->next = nv;
            }
            tl = nv;
            v = v->next;
        }
        i->enm.variants = h;
        copy = i;
        register_struct_def(ctx, m, i);
    }

    ni->struct_node = copy;
    if (copy)
    {
        register_named_type(ctx, m, copy);
        copy->next = ctx->instantiated_structs;
        ctx->instantiated_structs = copy;
    }

    for (GenericImplTemplate *it = ctx->impl_templates; it; it = it->next)
    {
        if (strcmp(it->struct_name, tpl) == 0)
        {
            instantiate_methods(ctx, it, m, args, count);
        }
    }
}

// SPDX-License-Identifier: MIT
#include "../utils/colors.h"
#include "typecheck_internal.h"
#include "../constants.h"

#include "typecheck.h"
#include "comptime_interpreter.h"
#include "diagnostics/diagnostics.h"
#include "move_check.h"
#include "platform/misra.h"
#include <ctype.h>
#include <string.h>
#include "analysis/drop_traits.h"
#include "analysis/declaration_checks.h"

// External helpers from parser

// ** Internal Helpers **

// The type a match looks at: its subject's, through aliases and pointers (a `ref` match).

// Type of the binding of an Option or Result case. They are structs in the standard library,
// as codegen reads them: Some and Ok bind the field `val`, Err binds `err`.
static Type *option_result_binding_type(ASTNode *def, const char *variant, int count)
{
    const char *field_name = NULL;
    if (strcmp(variant, "Some") == 0 || strcmp(variant, "Ok") == 0)
    {
        field_name = "val";
    }
    else if (strcmp(variant, "Err") == 0)
    {
        field_name = "err";
    }
    if (!field_name || count != 1)
    {
        return NULL;
    }
    for (ASTNode *field = def->strct.fields; field; field = field->next)
    {
        if (field->kind == NODE_FIELD && field->field.name &&
            strcmp(field->field.name, field_name) == 0)
        {
            return field->type_info;
        }
    }
    return NULL;
}

// What a `return` in `from`, a function or a lambda, must give: the name of its return type
// ("void" when it returns nothing) and the type itself (NULL when unknown).
static void return_target(ParserContext *ctx, ASTNode *from, const char **name, Type **type)
{
    if (from->kind == NODE_LAMBDA)
    {
        Type *fn = get_inner_type(from->type_info);
        *type = (fn && fn->kind == TYPE_FUNCTION) ? fn->inner : NULL;
        *name = *type ? zen_c_type_spelling(ctx, *type) : NULL;
        return;
    }
    *name = zen_c_type_spelling(ctx, from->func.ret_type_info);
    *type = from->func.ret_type_info;
}

// The patterns of a match. Each value (`5`, `'a'..='z'`) is checked as an expression. Each name
// gets the enum variant it stands for (MatchPattern.variant): in the enum its scope names
// (`Light::Red`), else in the matched value's enum (`Red` in a match on a `Light`), else, when
// that type is not known, the first variant of that name. A name that is none is a constant.
static void check_patterns(TypeChecker *tc, ASTNode *match, int depth)
{
    ParserContext *ctx = tc->pctx;
    Type *subject = match_subject_type(match->match_stmt.expr->type_info);
    for (ASTNode *c = match->match_stmt.cases; c; c = c->next)
    {
        for (MatchPattern *p = c->match_case.patterns; p; p = p->next)
        {
            check_node(tc, p->value, depth + 1);
            check_node(tc, p->range_start, depth + 1);
            check_node(tc, p->range_end, depth + 1);
            if (p->kind != PATTERN_NAME)
            {
                continue;
            }
            Type *owner = NULL;
            EnumVariantReg *reg = NULL;
            if (p->name.scope)
            {
                reg = find_enum_variant_of(ctx, p->name.scope, p->name.name);
            }
            else if (subject && subject->kind != TYPE_UNKNOWN &&
                     (reg = find_enum_variant_of(ctx, type_def_name(subject), p->name.name)))
            {
                owner = subject;
            }
            else
            {
                reg = find_enum_variant(ctx, p->name.name);
            }
            if (reg)
            {
                p->variant.owner = owner ? owner : type_new_enum(reg->enum_name);
                p->variant.member = p->name.name;
                p->variant.token = p->name_token;
            }
        }
    }
}

static int members_known(ParserContext *ctx, Type *t);

// The method `name` of the type `receiver` is or points to, as find_method_sig.
static FuncSig *method_signature(ParserContext *ctx, Type *receiver, const char *name,
                                 const char **owner_out)
{
    if (!receiver)
    {
        return NULL;
    }
    const char *base = type_impl_name(receiver->kind == TYPE_POINTER ? receiver->inner : receiver);
    const char *owner = NULL;
    char *method = NULL;
    if (!base || !find_method_call_target(ctx, base, name, &owner, &method))
    {
        return NULL;
    }
    char *mangled = mangle_method_symbol(owner, NULL, method);
    FuncSig *sig = find_func(ctx, mangled);
    zfree(mangled);
    zfree(method);
    if (owner_out)
    {
        *owner_out = owner;
    }
    return sig;
}

FuncSig *find_method_sig(TypeChecker *tc, Type *receiver, const char *name, const char **owner_out)
{
    return method_signature(tc->pctx, receiver, name, owner_out);
}

static MethodRef method_of(ParserContext *ctx, Type *receiver, const char *name)
{
    MethodRef method = {0};
    method.sig = method_signature(ctx, receiver, name, &method.owner);
    return method;
}

// Whether the methods of `t` can be looked up: it is no struct or enum of C, nor a trait.
static int has_methods_to_look_up(ParserContext *ctx, Type *t)
{
    Type *value = t->kind == TYPE_POINTER ? get_inner_type(t->inner) : t;
    return !(value && (value->kind == TYPE_STRUCT || value->kind == TYPE_ENUM)) ||
           members_known(ctx, value);
}

ForEachWalk for_each_walk(ParserContext *ctx, Type *items, int by_address, MissingMethod *missing)
{
    ForEachWalk walk = {0};
    *missing = (MissingMethod){0};
    Type *t = items ? resolve_alias(items) : NULL;
    if (!type_is_known(t) || !has_methods_to_look_up(ctx, t))
    {
        return walk;
    }
    Type *element = t->kind == TYPE_ARRAY && t->array_size > 0 ? t->inner : slice_element(t);
    if (element)
    {
        walk.form = FOR_EACH_ELEMENTS;
        walk.element_type = by_address ? type_new_ptr(element) : element;
        return walk;
    }

    const char *start = by_address ? "iter_ref" : "iterator";
    MethodRef iterator = method_of(ctx, t, start);
    if (!iterator.sig)
    {
        *missing = (MissingMethod){start, t};
        return walk;
    }
    MethodRef next = method_of(ctx, iterator.sig->ret_type, "next");
    if (!next.sig)
    {
        *missing = (MissingMethod){"next", iterator.sig->ret_type};
        return walk;
    }
    Type *option = next.sig->ret_type;
    MethodRef is_none = method_of(ctx, option, "is_none");
    MethodRef unwrap = method_of(ctx, option, "unwrap");
    if (!is_none.sig || !unwrap.sig)
    {
        *missing = (MissingMethod){is_none.sig ? "unwrap" : "is_none", option};
        return walk;
    }
    walk.form = FOR_EACH_ITERATOR;
    walk.element_type = unwrap.sig->ret_type;
    walk.iterator = iterator;
    walk.next = next;
    walk.is_none = is_none;
    walk.unwrap = unwrap;
    return walk;
}

// The type of the member `node` that no field or method gave one: that of its receiver when the
// receiver's is unknown, from C when the receiver is a type of C (a struct of a header), and not
// worked out otherwise.
static Type *member_of_unknown_type(TypeChecker *tc, ASTNode *node)
{
    Type *receiver = node->member.target ? node->member.target->type_info : NULL;
    Type *t = get_inner_type(receiver);
    if (t && t->kind == TYPE_POINTER && t->inner)
    {
        t = get_inner_type(t->inner);
    }
    if (!t || t->kind == TYPE_UNKNOWN)
    {
        return type_new_unknown_of(t, NULL);
    }
    // A typedef of a header is an alias of the struct it names.
    t = resolve_alias(t);
    ASTNode *def = named_type_def(tc->pctx, t);
    int is_c_type = (t->kind == TYPE_STRUCT || t->kind == TYPE_ENUM) &&
                    (!def || (def->kind == NODE_STRUCT &&
                              (def->strct.is_incomplete || def->strct.crepr_c_type)));
    return type_new_unknown(is_c_type ? UNKNOWN_FROM_C : UNKNOWN_NOT_WORKED_OUT);
}

int has_all_members_known(TypeChecker *tc, Type *t)
{
    return members_known(tc->pctx, t);
}

static int members_known(ParserContext *ctx, Type *t)
{
    t = t ? get_inner_type(t) : NULL;
    if (!t || (t->kind != TYPE_STRUCT && t->kind != TYPE_ENUM) || !t->name ||
        type_is_generic_dependent(ctx, t))
    {
        return 0;
    }
    const char *name = type_def_name(t);
    ASTNode *def = find_struct_def(ctx, name);
    if (!def || is_trait(ctx, name))
    {
        return 0;
    }
    if (def->kind == NODE_ENUM)
    {
        return !def->enm.is_template;
    }
    return def->kind == NODE_STRUCT && !def->strct.is_template && !def->strct.is_incomplete &&
           !def->strct.crepr_c_type;
}

// The method `member` names, by the rule codegen calls it by (find_method_call_target): the
// type's own, one of a trait it implements, or one of a struct it mixes in. The member keeps it
// (member.method). Its type becomes the method's when `replaces_field` (a call of `value.name`
// where a field has the name too: codegen calls the method, as `opt.is_some()` of Option), or
// when it has none; a copy of a template comes with its type.
void resolve_member_method(TypeChecker *tc, ASTNode *member, int replaces_field)
{
    Type *receiver = member->member.target ? member->member.target->type_info : NULL;
    const char *owner = NULL;
    FuncSig *sig = find_method_sig(tc, receiver, member->member.field, &owner);
    if (sig)
    {
        member->member.method = sig;
        member->member.method_owner = owner;
        if (!member->type_info || replaces_field)
        {
            member->type_info = sig->ret_type;
        }
    }
}

// Type of the `index`-th of `count` bindings of a match case, read from the
// payload of the variant the pattern names. NULL when it cannot be told (not an
// enum, unknown variant, unresolved generic): the caller keeps UNSAFE_ANY.
static Type *match_binding_type(TypeChecker *tc, Type *scrutinee, MatchPattern *patterns, int index,
                                int count)
{
    Type *t = match_subject_type(scrutinee);
    // Bindings come from a single variant: `A || B` gives them no type.
    const char *variant = (patterns && patterns->kind == PATTERN_NAME && !patterns->next)
                              ? patterns->name.name
                              : NULL;
    if (!t || !t->name || !variant)
    {
        return NULL;
    }
    ASTNode *def = named_type_def(tc->pctx, t);
    if (def && def->kind == NODE_STRUCT &&
        (type_is_instance_of(t, "Option") || type_is_instance_of(t, "Result")))
    {
        return option_result_binding_type(def, variant, count);
    }
    if (!def || def->kind != NODE_ENUM)
    {
        return NULL;
    }
    ASTNode *v = def->enm.variants;
    while (v)
    {
        if (v->kind == NODE_ENUM_VARIANT && v->variant.name &&
            strcmp(v->variant.name, variant) == 0)
        {
            Type *payload = v->variant.payload;
            if (!payload)
            {
                return NULL;
            }
            if (count == 1)
            {
                return payload;
            }
            // Several bindings destructure a tuple payload: one per element.
            return payload->kind == TYPE_TUPLE && index < payload->count ? payload->args[index]
                                                                         : NULL;
        }
        v = v->next;
    }
    return NULL;
}

// The type of the field `name` of the struct `t`, or NULL.
static Type *struct_field_type(ParserContext *ctx, Type *t, const char *name)
{
    t = resolve_alias(t);
    ASTNode *def = (t && t->kind == TYPE_STRUCT && t->name) ? named_type_def(ctx, t) : NULL;
    if (!def || def->kind != NODE_STRUCT)
    {
        return NULL;
    }
    for (ASTNode *field = def->strct.fields; field; field = field->next)
    {
        if (field->kind == NODE_FIELD && field->field.name && strcmp(field->field.name, name) == 0)
        {
            return field->type_info;
        }
    }
    return NULL;
}

// What `x?` gives: the value an Option or Result holds (the `val` field of the standard
// library's, the payload of an enum's `Ok` or `Some`), or NULL.
static Type *try_value_type(ParserContext *ctx, Type *t)
{
    t = resolve_alias(t);
    if (!t || !t->name)
    {
        return NULL;
    }
    // An enum by its declaration: the kind of a Type does not tell one from a struct (a value of a
    // user's enum may have TYPE_STRUCT).
    ASTNode *def = named_type_def(ctx, t);
    if (!def || def->kind != NODE_ENUM)
    {
        return t->kind == TYPE_STRUCT ? struct_field_type(ctx, t, "val") : NULL;
    }
    for (ASTNode *variant = def->enm.variants; variant; variant = variant->next)
    {
        if (variant->variant.name && (strcmp(variant->variant.name, "Ok") == 0 ||
                                      strcmp(variant->variant.name, "Some") == 0))
        {
            return variant->variant.payload;
        }
    }
    return NULL;
}

// The type of the i-th name a destructuring declaration gives: its explicit type, or that of
// what it takes from the value: a tuple's element, a struct's field, or what a guard unwraps
// (`let Some(x) = opt else ...`).
static Type *destructured_type(ParserContext *ctx, ASTNode *node, int i)
{
    if (node->destruct.type_infos && node->destruct.type_infos[i])
    {
        return node->destruct.type_infos[i];
    }
    Type *value = node->destruct.init_expr ? node->destruct.init_expr->type_info : NULL;
    if (node->destruct.is_guard)
    {
        return strcmp(node->destruct.guard_variant, "Err") == 0
                   ? struct_field_type(ctx, value, "err")
                   : try_value_type(ctx, value);
    }
    if (node->destruct.is_struct_destruct)
    {
        return struct_field_type(ctx, value,
                                 node->destruct.field_names ? node->destruct.field_names[i]
                                                            : node->destruct.names[i]);
    }
    return value && value->kind == TYPE_TUPLE && i < value->count ? value->args[i] : NULL;
}

// tcc can't make a packed struct more aligned: it honors @packed only through #pragma pack, which
// caps a member's alignment at 1 (codegen_decl_struct.c). The C written for tcc then has another
// layout than the source asks for, so say so.
static void check_struct_layout_for_tcc(TypeChecker *tc, ASTNode *node)
{
    if (!node->strct.is_packed || node->strct.align <= 1 ||
        !z_path_match_compiler(tc->pctx->config->cc, "tcc"))
    {
        return;
    }
    char msg[256];
    snprintf(msg, sizeof(msg),
             "tcc can't make a @packed struct more aligned: '%s' will have alignment 1, not %d, "
             "when tcc compiles it",
             node->strct.name ? node->strct.name : "(anonymous)", node->strct.align);
    tc_warning(tc, node->token, msg);
}

// A part of a value made of parts, `part` (a branch of an `if` or an arm of a `match` used as
// values, an element of an array literal), against the type of the whole, `*type`: the type the
// context expects, or else that of the first part that has one. Every other part must fit it,
// and a constant takes it. Only the type is compared here: the whole points where its deepest
// part points (pointing_as_deep_as), and whether that outlives the place that stores it is
// checked there, once.
static void check_part(TypeChecker *tc, Type **type, ASTNode *part)
{
    Type *t = part ? part->type_info : NULL;
    if (!t || t->kind == TYPE_VOID || t->kind == TYPE_UNKNOWN)
    {
        return;
    }
    if (!*type)
    {
        *type = t;
        return;
    }
    Type *place = *type;
    Type *resolved = resolve_alias(place);
    if (resolved->kind == TYPE_POINTER || resolved->kind == TYPE_ARRAY)
    {
        place = type_clone(resolved);
        place->lifetime_depth = resolve_alias(t)->lifetime_depth;
    }
    check_type_compatibility(tc, place, t, part->token, part, 0);
}

// The deepest scope any of the parts checked so far points into: `deepest`, or `part`'s.
static int deeper_of(int deepest, ASTNode *part)
{
    Type *t = part ? part->type_info : NULL;
    return t && t->lifetime_depth > deepest ? t->lifetime_depth : deepest;
}

// `type`, pointing into the scope at `depth` (a value made of parts points where its deepest
// part does). A copy when that changes it: the type may be the context's or a part's.
static Type *pointing_as_deep_as(Type *type, int depth)
{
    if (!type || depth <= type->lifetime_depth)
    {
        return type;
    }
    Type *copy = type_clone(type);
    copy->lifetime_depth = depth;
    return copy;
}

// The type of `if` used as a value, made of the values of its two branches (check_part).
static void check_if_value(TypeChecker *tc, ASTNode *node, Type *expected)
{
    ASTNode *values[] = {branch_value(node->if_stmt.then_body),
                         branch_value(node->if_stmt.else_body)};
    Type *type = type_is_concrete(expected) ? expected : NULL;
    int deepest = 0;
    for (int i = 0; i < 2; i++)
    {
        check_part(tc, &type, values[i]);
        deepest = deeper_of(deepest, values[i]);
    }
    node->type_info = pointing_as_deep_as(type, deepest);
}

// The type of `match` used as a value, made of the values of its arms (check_part). An arm that
// leaves with `return`, or is a block of statements, gives none.
static void check_match_value(TypeChecker *tc, ASTNode *node, Type *expected)
{
    Type *type = type_is_concrete(expected) ? expected : NULL;
    int deepest = 0;
    for (ASTNode *mcase = node->match_stmt.cases; mcase; mcase = mcase->next)
    {
        ASTNode *value = branch_value(mcase->match_case.body);
        check_part(tc, &type, value);
        deepest = deeper_of(deepest, value);
    }
    node->type_info = pointing_as_deep_as(type, deepest);
}

// The type the elements of an array literal are expected to have, where the literal is expected
// to be of type `expected`: an array's elements, a slice's, or what a pointer points to.
static Type *expected_element(Type *expected)
{
    Type *resolved = resolve_alias(expected);
    if (!type_is_concrete(resolved))
    {
        return NULL;
    }
    if (resolved->kind == TYPE_ARRAY)
    {
        return resolved->inner;
    }
    Type *element = slice_element(resolved);
    if (!element)
    {
        element = pointee_of(resolved);
    }
    return element && resolve_alias(element)->kind != TYPE_VOID ? element : NULL;
}

// An array literal: each element checked expecting the element type of the array the context
// expects, and the literal an array of that type (check_part); without one, of the type of its
// first element.
static void check_array_literal(TypeChecker *tc, ASTNode *node, Type *expected, int depth)
{
    misra_check_initializer_side_effects(tc->pctx, node);
    Type *element = expected_element(expected);
    int count = 0;
    for (ASTNode *elem = node->array_literal.elements; elem; elem = elem->next)
    {
        tc->expected_type = element;
        check_node(tc, elem, depth + 1);
        check_move_for_rvalue(tc, elem);
        count++;
    }
    Type *type = element;
    int deepest = 0;
    for (ASTNode *elem = node->array_literal.elements; elem; elem = elem->next)
    {
        check_part(tc, &type, elem);
        deepest = deeper_of(deepest, elem);
    }
    node->type_info = type_new_array(type ? type : type_new(TYPE_UNKNOWN), count);
    node->type_info->lifetime_depth = deepest;
}

void check_node(TypeChecker *tc, ASTNode *node, int depth)
{
    if (!node || !tc)
    {
        return;
    }
    // The expected type is this expression's, not its operands'; so is being a statement (an
    // `if` or `match` that is one gives no value): its parts are not.
    Type *expected = tc->expected_type;
    tc->expected_type = NULL;
    int is_statement = tc->is_stmt_context;
    tc->is_stmt_context = 0;
    RECURSION_GUARD_TOKEN(tc->pctx, node->token, );
    if (depth > 1024)
    {
        tc_error(tc, node->token, "Expression too deep", NULL, NULL);
        RECURSION_EXIT(tc->pctx);
        return;
    }

    // --incremental: the code of a module that did not change was checked by the last build.
    if (tc->pctx->skips_declaration &&
        (node->kind == NODE_FUNCTION || node->kind == NODE_IMPL || node->kind == NODE_IMPL_TRAIT ||
         node->kind == NODE_TEST) &&
        tc->pctx->skips_declaration(tc->pctx, node))
    {
        RECURSION_EXIT(tc->pctx);
        return;
    }

    // What the parser could not tell (an operand of `x * 2` in a lambda whose parameter takes its
    // type later) is not a type the context gave: the checker works it out.
    if (node->type_info && node->type_info->kind == TYPE_UNKNOWN &&
        node->kind >= NODE_EXPR_BINARY && node->kind <= NODE_EXPR_SLICE)
    {
        node->type_info = NULL;
    }
    switch (node->kind)
    {
    case NODE_ROOT:
    {
        ASTNode *child = node->root.children;
        while (child)
        {
            check_node(tc, child, depth + 1);
            child = child->next;
        }
    }
    break;
    case NODE_BLOCK:
        check_block(tc, node, depth + 1);
        break;
    case NODE_VAR_DECL:
        check_var_decl(tc, node, depth + 1);
        break;
    case NODE_CONST:
        check_def(tc, node, depth + 1);
        break;
    case NODE_FUNCTION:
        check_function(tc, node, depth + 1);
        break;
    case NODE_TRAIT:
        tc_check_trait(tc, node, depth + 1);
        break;
    case NODE_IMPL:
        tc_check_impl(tc, node, depth + 1);
        break;
    case NODE_IMPL_TRAIT:
        tc_check_impl_trait(tc, node, depth + 1);
        break;
    case NODE_IMPORT:
    {
        // The module's nodes, a list as at the root of the program. The standard library is
        // checked for what checking gives the AST (types, implicit `&` and `*`), but its
        // diagnostics are not the program's.
        int in_std = tc_file_in_std(tc, node->import_stmt.path);
        int prev_suppress = tc->pctx->suppress_errors;
        int prev_silent = tc->pctx->silent_warnings;
        tc->pctx->suppress_errors = prev_suppress || in_std;
        tc->pctx->silent_warnings = prev_silent || in_std;
        for (ASTNode *child = node->import_stmt.module_root; child; child = child->next)
        {
            check_node(tc, child, depth + 1);
        }
        tc->pctx->suppress_errors = prev_suppress;
        tc->pctx->silent_warnings = prev_silent;
    }
    break;
    case NODE_EXPR_VAR:
        check_expr_var(tc, node);
        break;
    case NODE_EXPR_LITERAL:
        check_expr_literal(tc, node);
        break;
    case NODE_RETURN:
        tc->func_return_count++;
        if (node->ret.value)
        {
            if (tc->returns_from)
            {
                // A returned lambda takes the return type (`return x => x + n;`).
                const char *ret_name = NULL;
                Type *ret_type = NULL;
                return_target(tc->pctx, tc->returns_from, &ret_name, &ret_type);
                tc->expected_type = ret_type;
            }
            check_node(tc, node->ret.value, depth + 1);
            // Only this move rule applies to a returned value for now: what returning an index
            // or a dereference does is left to the memory model.
            check_match_binding_move(tc, node->ret.value);
        }
        // Check the returned value against the function or lambda the `return` belongs to
        if (tc->returns_from)
        {
            const char *ret_type = NULL;
            Type *ret_type_info = NULL;
            return_target(tc->pctx, tc->returns_from, &ret_type, &ret_type_info);
            int func_is_void = !ret_type || strcmp(ret_type, "void") == 0;

            if (func_is_void && node->ret.value)
            {
                tc_error(tc, node->token, "Return with value in void function", NULL, NULL);
            }
            else if (!func_is_void && !node->ret.value)
            {
                char msg[MAX_SHORT_MSG_LEN];
                const char *rule = tc->pctx->config->misra_mode ? "MISRA Rule 2.1: " : "";
                snprintf(msg, sizeof(msg), "%sReturn without value in function returning '%s'",
                         rule, ret_type);
                tc_error(tc, node->token, msg, NULL, NULL);
            }
            else if (node->ret.value && ret_type_info)
            {
                apply_implicit_struct_pointer_conversions(tc, &node->ret.value, ret_type_info);
                settle_returned_self(tc, &node->ret.value, ret_type_info);
                check_type_compatibility(tc, ret_type_info, node->ret.value->type_info, node->token,
                                         node->ret.value, 0);
            }
        }
        tc->is_unreachable = 1;
        break;

    // Control flow with nested nodes.
    case NODE_IF:
    {
        check_node(tc, node->if_stmt.condition, depth + 1);

        // Validate condition is boolean-compatible
        if (node->if_stmt.condition && type_is_known(node->if_stmt.condition->type_info))
        {
            Type *cond_type = resolve_alias(node->if_stmt.condition->type_info);
            if (tc->pctx->config->misra_mode)
            {
                misra_check_condition_boolean(tc->pctx, node->if_stmt.condition->type_info,
                                              node->if_stmt.condition->token);
                int inv;
                if (is_expression_invariant(tc, node->if_stmt.condition, &inv))
                {
                    misra_check_invariant_condition(tc->pctx, node->if_stmt.condition->token);
                }
            }
            else if (cond_type->kind != TYPE_BOOL && !is_integer_type(cond_type) &&
                     cond_type->kind != TYPE_POINTER && cond_type->kind != TYPE_STRING)
            {
                const char *hints[] = {"If conditions must be boolean, integer, or pointer", NULL};
                tc_error(tc, node->if_stmt.condition->token, "Condition must be a truthy type",
                         hints, NULL);
            }
        }

        MoveState *initial_state = tc->pctx->move_state;
        int initial_unreachable = tc->is_unreachable;

        misra_check_compound_body(tc->pctx, node->if_stmt.then_body, "if");
        if (node->if_stmt.else_body)
        {
            if (node->if_stmt.else_body->kind == NODE_IF)
            {
                misra_check_terminal_else(tc->pctx, node);
            }
            else
            {
                misra_check_compound_body(tc->pctx, node->if_stmt.else_body, "else");
            }
        }

        if (initial_state)
        {
            tc->pctx->move_state = move_state_clone(initial_state);
        }
        // A branch of a statement is one too: an `else if` gives no value.
        tc->is_stmt_context = is_statement;
        check_node(tc, node->if_stmt.then_body, depth + 1);
        MoveState *after_then = tc->pctx->move_state;
        int then_unreachable = tc->is_unreachable;

        MoveState *after_else = NULL;
        int else_unreachable = initial_unreachable;
        tc->is_unreachable = initial_unreachable; // Reset for else branch

        if (node->if_stmt.else_body)
        {
            if (initial_state)
            {
                tc->pctx->move_state = move_state_clone(initial_state);
            }
            tc->is_stmt_context = is_statement;
            check_node(tc, node->if_stmt.else_body, depth + 1);
            after_else = tc->pctx->move_state;
            else_unreachable = tc->is_unreachable;
        }

        tc->pctx->move_state = initial_state;

        if (initial_state)
        {
            MoveState *merge_a = then_unreachable ? NULL : after_then;
            MoveState *merge_b =
                else_unreachable ? NULL : (node->if_stmt.else_body ? after_else : initial_state);

            // Only merge reachable paths
            move_state_merge(initial_state, merge_a, merge_b);

            if (after_then)
            {
                move_state_free(after_then);
            }
            if (after_else)
            {
                move_state_free(after_else);
            }
        }

        tc->is_unreachable = then_unreachable && else_unreachable;
        if (!is_statement)
        {
            check_if_value(tc, node, expected);
        }
        break;
    }
    case NODE_MATCH:
    {
        int match_is_value = !is_statement;
        check_node(tc, node->match_stmt.expr, depth + 1);
        check_patterns(tc, node, depth);
        misra_check_match_stmt(tc->pctx, node);
        // Visit each match case
        {
            MoveState *match_initial_state = tc->pctx->move_state;
            MoveState *merged_state = NULL;
            int match_initial_unreachable = tc->is_unreachable;
            int all_unreachable = 1;

            ASTNode *mcase = node->match_stmt.cases;
            int has_default = 0;
            int clause_count = 0;
            (void)clause_count;

            while (mcase)
            {
                if (mcase->kind == NODE_MATCH_CASE)
                {
                    if (mcase->match_case.is_default)
                    {
                        has_default = 1;
                    }
                    clause_count++;

                    if (match_initial_state)
                    {
                        tc->pctx->move_state = move_state_clone(match_initial_state);
                    }
                    tc->is_unreachable = match_initial_unreachable;

                    tc_enter_scope(tc);
                    if (mcase->match_case.binding_count > 0)
                    {
                        for (int i = 0; i < mcase->match_case.binding_count; i++)
                        {
                            char *bname = mcase->match_case.binding_names[i];
                            if (bname)
                            {
                                Type *bt = match_binding_type(tc, node->match_stmt.expr->type_info,
                                                              mcase->match_case.patterns, i,
                                                              mcase->match_case.binding_count);
                                if (!bt)
                                {
                                    bt = type_new(TYPE_UNSAFE_ANY);
                                }
                                int is_ref = mcase->match_case.binding_refs &&
                                             mcase->match_case.binding_refs[i];
                                if (is_ref)
                                {
                                    bt = type_new_ptr(bt);
                                }
                                ZenSymbol *sym = tc_declare_local(
                                    tc, bname, bt, mcase->match_case.binding_tokens[i], 0, NULL, 0);
                                if (sym && !is_ref)
                                {
                                    // Bound by value, the binding is a copy of the payload: the
                                    // matched value still owns it, and drops it.
                                    sym->is_borrowed = 1;
                                }
                            }
                        }
                    }

                    tc->is_stmt_context = is_statement;
                    check_node(tc, mcase->match_case.body, depth + 1);
                    tc_exit_scope(tc);

                    // MISRA Rule 16.3: An unconditional break or return shall terminate every
                    // switch-clause
                    if (tc->pctx->config->misra_mode && !tc->is_unreachable &&
                        mcase->match_case.body && mcase->match_case.body->kind == NODE_BLOCK &&
                        mcase->match_case.body->block.statements)
                    {
                        tc_error(tc, mcase->token,
                                 "MISRA Rule 16.3: match case must end in break or return", NULL,
                                 NULL);
                    }

                    if (!tc->is_unreachable)
                    {
                        all_unreachable = 0;
                        if (tc->pctx->move_state)
                        {
                            move_state_merge_into(&merged_state, tc->pctx->move_state);
                        }
                    }

                    if (tc->pctx->move_state && tc->pctx->move_state != match_initial_state)
                    {
                        move_state_free(tc->pctx->move_state);
                    }
                }
                mcase = mcase->next;
            }

            // A value no arm takes goes past the match: then the code after it is reachable
            // whatever the arms do. A match on every variant of an enum has none, as one with
            // `_`.
            const char *missing =
                has_default
                    ? NULL
                    : match_missing_variant(tc->pctx, node, node->match_stmt.expr->type_info);
            if (missing)
            {
                all_unreachable = 0;
                if (match_initial_state)
                {
                    move_state_merge_into(&merged_state, match_initial_state);
                }

                if (strcmp(missing, "_") == 0 && !tc->pctx->config->misra_mode)
                {
                    const char *hints[] = {"Add a default '_' case to handle all possibilities",
                                           NULL};
                    tc_error(tc, node->token, "Match may not be exhaustive (no default case)",
                             hints, NULL);
                }
                else if (strcmp(missing, "_") != 0)
                {
                    char msg[MAX_ERROR_MSG_LEN];
                    snprintf(msg, sizeof(msg), "Match is not exhaustive: missing variant '%s'",
                             missing);
                    const char *hints[] = {"Add a case for it, or a default '_' case", NULL};
                    tc_error(tc, node->token, msg, hints, NULL);
                }
            }

            if (match_initial_state && merged_state)
            {
                tc->pctx->move_state = merged_state;
            }
            else if (!merged_state)
            {
                tc->pctx->move_state = match_initial_state;
            }

            tc->is_unreachable = all_unreachable;
        }
        if (match_is_value)
        {
            check_match_value(tc, node, expected);
        }
        else
        {
            // As a statement it still has the type of its first arm that gives one: it may be the
            // last statement of a block whose value is read (a branch of an `if` with a value).
            for (ASTNode *mcase = node->match_stmt.cases; mcase && !node->type_info;
                 mcase = mcase->next)
            {
                Type *arm = mcase->match_case.body ? mcase->match_case.body->type_info : NULL;
                if (arm && arm->kind != TYPE_VOID && arm->kind != TYPE_UNKNOWN)
                {
                    node->type_info = arm;
                }
            }
        }
        break;
    }
    case NODE_STRUCT:
    case NODE_ENUM:
    case NODE_TYPE_ALIAS:
        if (node->kind == NODE_STRUCT)
        {
            misra_check_reserved_identifier(tc->pctx, declared_type_c_name(node), node->token);
            misra_check_struct_decl(tc->pctx, node);
            check_struct_layout_for_tcc(tc, node);
            if (node->strct.is_union)
            {
                misra_check_union(tc->pctx, node->token);
            }
        }
        else if (node->kind == NODE_ENUM)
        {
            misra_check_reserved_identifier(tc->pctx, declared_type_c_name(node), node->token);
        }
        else if (node->kind == NODE_TYPE_ALIAS)
        {
            misra_check_reserved_identifier(tc->pctx, node->type_alias.alias, node->token);
        }
        break;
    case NODE_WHILE:
    case NODE_FOR:
        check_loop_passes(tc, node, depth + 1);
        break;
    case NODE_EXPR_BINARY:
        if (!is_statement && is_assignment_operator(node->binary.op))
        {
            misra_check_assignment_result_used(tc->pctx, node->token);
        }
        check_expr_binary(tc, node, depth + 1);
        break;
    case NODE_EXPR_UNARY:
        check_expr_unary(tc, node, depth + 1);
        break;
    case NODE_EXPR_CALL:
        check_expr_call(tc, node, depth + 1);
        // Rule 17.7: Unused return values
        if (tc->pctx->config->misra_mode && is_statement && node->type_info)
        {
            misra_check_function_return_usage(tc->pctx, node);
        }
        break;
    case NODE_EXPR_INDEX:
        check_node(tc, node->index.array, depth + 1);
        check_node(tc, node->index.index, depth + 1);

        if (node->index.array->type_info)
        {
            Type *t = node->index.array->type_info;
            int is_ptr = 0;
            if (t->kind == TYPE_POINTER && t->inner && t->inner->kind == TYPE_STRUCT)
            {
                t = t->inner;
                is_ptr = 1;
            }

            // Pointers must use direct array indexing (base[i]), not the
            // get operator overload: taking the address of the
            // overload's return value is not an lvalue. This matches the
            // parser/codegen policy ("Pointers should use array indexing by
            // default, not operator overload").
            // A slice is indexed directly, although `Slice<T>` has a `get`.
            // The operator overload `get` (index_method, the one rule for it).
            if (!is_ptr && index_method(tc->pctx, t, "get"))
            {
                ASTNode *array = node->index.array;
                ASTNode *idx = node->index.index;

                // The node becomes the call it stands for and keeps `v[i]` as written, for
                // what shows the program's own form (F7: elaborate without losing it).
                ASTNode *written = ast_turn_into(node, NODE_EXPR_CALL);
                node->call.written = written;

                ASTNode *callee = ast_create(NODE_EXPR_MEMBER);
                callee->token = node->token;
                callee->member.target = array;
                callee->member.field = xstrdup("get");
                callee->member.is_pointer_access = is_ptr;

                node->call.callee = callee;
                node->call.args = idx;
                idx->next = written->index.extra_indices; // `v[i, j]` is `get(v, i, j)`

                check_expr_call(tc, node, depth + 1);
                break;
            }
            // The overload lookup above looks through a pointer to a struct;
            // the element type comes from the array/pointer type itself.
            if (is_ptr)
            {
                t = node->index.array->type_info;
            }
            if (slice_element(t))
            {
                node->type_info = type_clone(slice_element(t));
                node->type_info->lifetime_depth = node->index.array->type_info->lifetime_depth;
            }
            else if (t->kind == TYPE_ARRAY || t->kind == TYPE_POINTER ||
                     vector_type_of(tc->pctx, t))
            {
                Type *vector = vector_type_of(tc->pctx, t);
                // Propagate lifetime from array/slice to the indexed element
                node->type_info = type_clone(vector ? vector->inner : t->inner);
                if (node->type_info && node->index.array->type_info)
                {
                    node->type_info->lifetime_depth = node->index.array->type_info->lifetime_depth;
                }
            }
        }

        // Validate index is integer
        if (node->index.index && type_is_known(node->index.index->type_info))
        {
            if (!is_integer_type(node->index.index->type_info))
            {
                const char *hints[] = {"Array indices must be integers", NULL};
                tc_error(tc, node->index.index->token, "Non-integer array index", hints, NULL);
            }
        }
        break;
    case NODE_EXPR_MEMBER:
    {
        int is_callee = tc->is_callee;
        tc->is_callee = 0; // Its target is not what the call calls.
        if (node->member.field && strcmp(node->member.field, "forget") == 0)
        {
            // .forget() is a consuming operation: it is valid on a value that
            // was already moved into a container (e.g. `vec.push(x); x.forget();`),
            // so the use-after-move report is suppressed for the receiver.
            tc->is_forget_receiver = 1;
            check_node(tc, node->member.target, depth + 1);
            tc->is_forget_receiver = 0;
        }
        else
        {
            check_node(tc, node->member.target, depth + 1);
        }
        if (node->member.target && node->member.target->type_info)
        {
            // Not for `?.` (is_pointer_access 2), which tests its target for null.
            if (node->member.is_pointer_access != 2)
            {
                node->member.target = deref_to_one_pointer(node->member.target);
            }
            else
            {
                // Which level `?.` would test is not decided, and the C emitted for it is not
                // valid. Reported in a build too, which would otherwise fail in the C compiler.
                Type *t = get_inner_type(node->member.target->type_info);
                Type *pointee = t && t->kind == TYPE_POINTER ? get_inner_type(t->inner) : NULL;
                if (pointee && pointee->kind == TYPE_POINTER)
                {
                    const char *hints[] = {
                        "Dereference it first: `(*p)?.field` tests the pointer `p` points to",
                        NULL};
                    tc_error(tc, node->token, "'?.' on a pointer to a pointer is not supported",
                             hints, NULL);
                }
            }
            // An opaque alias shows its fields in the file that defines it.
            const char *file = node->token.file;
            Type *target_type = type_seen_from(node->member.target->type_info, file);
            // `p.field` reads through the pointer (deref_to_one_pointer left at most one).
            int through_pointer = target_type->kind == TYPE_POINTER && target_type->inner;
            if (through_pointer)
            {
                target_type = type_seen_from(target_type->inner, file);
            }
            Type *tuple = tuple_of(node->member.target->type_info);
            Type *element = tuple ? tuple_element_type(tuple, node->member.field) : NULL;
            int is_field = element != NULL; // Else, a method.
            if (element)
            {
                node->type_info = type_clone(element);
                node->type_info->lifetime_depth = node->member.target->type_info->lifetime_depth;
            }
            else if ((target_type->kind == TYPE_STRUCT || target_type->kind == TYPE_ENUM) &&
                     target_type->name)
            {
                if (tc->pctx->config->misra_mode)
                {
                    ZenSymbol *struct_sym =
                        symbol_lookup_kind(tc->pctx->global_scope, target_type->name, SYM_STRUCT);
                    if (struct_sym)
                    {
                        tc_symbol_use(tc, struct_sym)->is_dereferenced = 1;
                    }
                }
                ASTNode *struct_def = named_type_def(tc->pctx, target_type);
                if (struct_def && struct_def->kind == NODE_ENUM)
                {
                    // The member of an enum value is its tag, a constant of a C `enum`: an int.
                    if (strcmp(node->member.field, "tag") == 0)
                    {
                        is_field = 1;
                        node->type_info = type_new(TYPE_C_INT);
                    }
                    // With a payload, its C struct has the union of the payloads too: `data`,
                    // one member per variant (`r.data.Some`). It has no Zen C type.
                    else if (strcmp(node->member.field, "data") == 0 &&
                             !is_simple_enum(tc->pctx, type_def_name(target_type)))
                    {
                        is_field = 1;
                        node->type_info = type_new_unknown(UNKNOWN_FROM_C);
                    }
                }
                else if (struct_def)
                {
                    ASTNode *field = struct_def->strct.fields;
                    while (field)
                    {
                        if (field->kind == NODE_FIELD && field->field.name &&
                            strcmp(field->field.name, node->member.field) == 0)
                        {
                            // Propagate lifetime from struct container to the member access result
                            is_field = 1;
                            node->type_info = type_clone(field->type_info);
                            // Through a pointer the field is not in the container: it keeps
                            // its own depth (where escape analysis looks is its own question).
                            if (node->type_info && !through_pointer)
                            {
                                // Depth must be at least that of the container.
                                // (If field itself is static/global, it will be 0, but container's
                                // depth will override)
                                node->type_info->lifetime_depth =
                                    node->member.target->type_info->lifetime_depth;
                            }
                            break;
                        }
                        field = field->next;
                    }
                }
            }

            if (!is_field)
            {
                resolve_member_method(tc, node, 0);
                // A call reports the method it does not find (report_call_of_no_method).
                if (!node->member.method && !is_callee && has_all_members_known(tc, target_type))
                {
                    // As written: an opaque alias by its name, not the type it stands for.
                    Type *written = get_inner_type(node->member.target->type_info);
                    if (written->kind == TYPE_POINTER && written->inner)
                    {
                        written = get_inner_type(written->inner);
                    }
                    char *t_str = zen_c_type_spelling(tc->pctx, written);
                    char msg[MAX_SHORT_MSG_LEN];
                    snprintf(msg, sizeof(msg), "'%s' has no field or method '%s'", t_str,
                             node->member.field);
                    // The C compiler would reject the member too: a build stops here.
                    tc_error(tc, node->token, msg, NULL, NULL);
                    node->type_info = type_new_unknown(UNKNOWN_REPORTED);
                }
            }
        }
        if (!node->type_info)
        {
            node->type_info = member_of_unknown_type(tc, node);
        }

        if (!tc->is_assign_lhs)
        {
            check_use_validity(tc, node);
        }
        break;
    }
    case NODE_TRY:
        check_node(tc, node->try_stmt.expr, depth + 1);
        if (!node->type_info && node->try_stmt.expr)
        {
            node->type_info = try_value_type(tc->pctx, node->try_stmt.expr->type_info);
        }
        break;
    case NODE_DEFER:
    {
        // The deferred statement runs when the scope ends, not here: a `panic` in it does not
        // make the code after the `defer` unreachable.
        int prev_unreachable = tc->is_unreachable;
        tc->is_stmt_context = 1;
        check_node(tc, node->defer_stmt.stmt, depth + 1);
        tc->is_unreachable = prev_unreachable;
        break;
    }
    case NODE_EXPECT:
    case NODE_ASSERT:
        misra_check_assertion(tc->pctx, node->token);
        // Check assert/expect condition
        {
            check_node(tc, node->assert_stmt.condition, depth + 1);
        }
        if (node->assert_stmt.condition && type_is_known(node->assert_stmt.condition->type_info))
        {
            Type *cond_type = resolve_alias(node->assert_stmt.condition->type_info);
            if (tc->pctx->config->misra_mode)
            {
                misra_check_condition_boolean(tc->pctx, node->assert_stmt.condition->type_info,
                                              node->assert_stmt.condition->token);
            }
            else if (cond_type->kind != TYPE_BOOL && !is_integer_type(cond_type) &&
                     cond_type->kind != TYPE_POINTER && cond_type->kind != TYPE_STRING)
            {
                const char *hints[] = {
                    "Assert/expect conditions must be boolean, integer, or pointer", NULL};
                tc_error(tc, node->assert_stmt.condition->token,
                         "Assert/expect condition must be a truthy type", hints, NULL);
            }
        }
        // A message that interpolates is code too: its expressions are checked.
        check_node(tc, node->assert_stmt.message_fstring, depth + 1);
        break;
    case NODE_TEST:
    {
        misra_check_test(tc->pctx, node->token);
        MoveState *prev_move_state = tc->pctx->move_state;
        tc->pctx->move_state = move_state_create(NULL);

        // A test is a C function of its own: its locals get C names in it.
        CFunctionLocals *prev_c_function = tc_enter_c_function(tc, node);
        check_node(tc, node->test_stmt.body, depth + 1);
        tc_leave_c_function(tc, prev_c_function);

        move_state_free(tc->pctx->move_state);
        tc->pctx->move_state = prev_move_state;
        break;
    }

    case NODE_IMPLICIT_CONVERSION:
        // The conversion keeps the type it was given; its expression is checked again as written.
        check_node(tc, node->conversion.expr, depth + 1);
        break;
    case NODE_EXPR_CAST:
        // An array viewed as a slice (view_array_as_slice) is expected to be of the slice's
        // elements, as it was where the slice was expected, so a second check gives the same type.
        if (node->type_info && slice_element(resolve_alias(node->type_info)))
        {
            tc->expected_type = node->type_info;
        }
        check_node(tc, node->cast.expr, depth + 1);
        // Could add cast safety checks here (e.g., narrowing, pointer-to-int)
        if (node->cast.expr && node->cast.expr->type_info && node->type_info)
        {
            Type *source_type = resolve_alias(node->cast.expr->type_info);
            Type *target_type = node->type_info;

            if (tc->pctx->config->misra_mode && target_type)
            {
                misra_check_cast(tc->pctx, target_type, source_type, node->token,
                                 is_composite_expression(node->cast.expr));
                misra_check_pointer_conversion(tc->pctx, target_type, source_type, node->token);
                misra_check_void_ptr_cast(tc->pctx, target_type, source_type, node->token);
                if (target_type->kind == TYPE_POINTER)
                {
                    misra_check_null_pointer_constant(tc->pctx, node, node->token);
                }
            }

            // Warn on pointer-to-integer casts (potential data loss)
            if (source_type->kind == TYPE_POINTER)
            {
                TypeKind target = target_type->kind;
                if (target == TYPE_I8 || target == TYPE_I16 || target == TYPE_U8 ||
                    target == TYPE_U16)
                {
                    const char *hints[] = {"Pointer-to-small-integer casts may lose address bits",
                                           NULL};
                    tc_error(tc, node->token, "Potentially unsafe pointer cast", hints, NULL);
                }
            }
            mark_type_as_used(tc, target_type);
        }
        // A cast points where its operand points.
        if (node->type_info && node->cast.expr && node->cast.expr->type_info &&
            node->cast.expr->type_info->lifetime_depth != node->type_info->lifetime_depth)
        {
            node->type_info = type_clone(node->type_info);
            node->type_info->lifetime_depth = node->cast.expr->type_info->lifetime_depth;
        }
        break;
    case NODE_EXPR_ARRAY_LITERAL:
        check_array_literal(tc, node, expected, depth);
        break;
    case NODE_EXPR_TUPLE_LITERAL:
    {
        misra_check_initializer_side_effects(tc->pctx, node);
        ASTNode *elem = node->tuple_literal.elements;
        while (elem)
        {
            check_node(tc, elem, depth + 1);
            check_move_for_rvalue(tc, elem);
            elem = elem->next;
        }
    }
    break;
    case NODE_EXPR_STRUCT_INIT:
        misra_check_initializer_side_effects(tc->pctx, node);
        check_struct_init(tc, node, depth + 1);
        break;
    case NODE_LOOP:
        check_loop_passes(tc, node, depth + 1);
        break;
    case NODE_TERNARY:
        check_node(tc, node->ternary.cond, depth + 1);
        // Each branch is the whole's value: it is expected to be of the whole's type.
        tc->expected_type = expected;
        check_node(tc, node->ternary.true_expr, depth + 1);
        tc->expected_type = expected;
        check_node(tc, node->ternary.false_expr, depth + 1);
        // Validate condition
        if (node->ternary.cond && type_is_known(node->ternary.cond->type_info))
        {
            Type *t = node->ternary.cond->type_info;
            if (tc->pctx->config->misra_mode)
            {
                misra_check_condition_boolean(tc->pctx, node->ternary.cond->type_info,
                                              node->ternary.cond->token);
                int inv;
                if (is_expression_invariant(tc, node->ternary.cond, &inv))
                {
                    misra_check_invariant_condition(tc->pctx, node->ternary.cond->token);
                }
            }
            else if (t->kind != TYPE_BOOL && !is_integer_type(t) && t->kind != TYPE_POINTER)
            {
                tc_error(tc, node->ternary.cond->token, "Ternary condition must be truthy", NULL,
                         NULL);
            }
        }
        // Validate branch compatibility
        if (node->ternary.true_expr && node->ternary.false_expr)
        {
            Type *t1 = node->ternary.true_expr->type_info;
            Type *t2 = node->ternary.false_expr->type_info;
            if (t1 && t2)
            {
                // The type of both branches: for integers, the one C computes in. The other
                // branch must convert to it (check_type_compatibility reports it if not).
                Type *result =
                    (is_integer_type(t1) && is_integer_type(t2))
                        ? integer_operation_type(node->ternary.true_expr, node->ternary.false_expr)
                        : t1;
                Type *other = (result == t1) ? t2 : t1;
                if (check_type_compatibility(tc, result, other, node->token, NULL, 0))
                {
                    node->type_info = result;
                }
            }
        }
        break;
    case NODE_ASM:
        for (int i = 0; i < node->asm_stmt.output_count; i++)
        {
            ZenSymbol *sym = tc_lookup(tc, node->asm_stmt.outputs[i]);
            if (!sym)
            {
                char msg[MAX_SHORT_MSG_LEN];
                if (tc->pctx->config->misra_mode)
                {
                    snprintf(msg, sizeof(msg),
                             "Undefined output variable in inline assembly: '%s' (MISRA Rule 17.3)",
                             node->asm_stmt.outputs[i]);
                }
                else
                {
                    snprintf(msg, sizeof(msg), "Undefined output variable in inline assembly: '%s'",
                             node->asm_stmt.outputs[i]);
                }
                tc_error(tc, node->token, msg, NULL, NULL);
            }
            else if (sym->type_info)
            {
                int width = get_asm_register_size(sym->type_info);
                if (width > node->asm_stmt.register_size)
                {
                    node->asm_stmt.register_size = width;
                }
            }
        }
        for (int i = 0; i < node->asm_stmt.input_count; i++)
        {
            ZenSymbol *sym = tc_lookup(tc, node->asm_stmt.inputs[i]);
            if (!sym)
            {
                char msg[MAX_SHORT_MSG_LEN];
                if (tc->pctx->config->misra_mode)
                {
                    snprintf(msg, sizeof(msg),
                             "Undefined input variable in inline assembly: '%s' (MISRA Rule 17.3)",
                             node->asm_stmt.inputs[i]);
                }
                else
                {
                    snprintf(msg, sizeof(msg), "Undefined input variable in inline assembly: '%s'",
                             node->asm_stmt.inputs[i]);
                }
                tc_error(tc, node->token, msg, NULL, NULL);
            }
            else if (sym->type_info)
            {
                int width = get_asm_register_size(sym->type_info);
                if (width > node->asm_stmt.register_size)
                {
                    node->asm_stmt.register_size = width;
                }
            }
        }
        if (node->asm_stmt.register_size > 64)
        {
            char msg[MAX_SHORT_MSG_LEN];
            snprintf(msg, sizeof(msg),
                     "Unsupported register size is required in inline assembly: %i bits",
                     node->asm_stmt.register_size);
            tc_error(tc, node->token, msg, NULL, NULL);
        }
        break;
    case NODE_LAMBDA:
        // A lambda takes the function type its context expects before it is checked:
        // check_expr_lambda reads the types of its parameters from it.
        if (expected && get_inner_type(expected)->kind == TYPE_FUNCTION)
        {
            node->type_info = expected;
        }
        check_expr_lambda(tc, node, depth + 1);
        break;
    case NODE_EXPR_SIZEOF:
        if (node->size_of.expr)
        {
            check_node(tc, node->size_of.expr, depth + 1);

            if (tc->pctx->config->misra_mode && tc_expr_has_side_effects(node->size_of.expr))
            {
                misra_check_side_effects_sizeof(tc->pctx, node->size_of.expr);
            }
        }
        node->type_info = type_new(TYPE_I32);
        break;
    case NODE_FOR_RANGE:
    case NODE_FOR_EACH:
        check_loop_passes(tc, node, depth + 1);
        break;
    case NODE_EXPR_SLICE:
        // Check slice target and indices
        check_node(tc, node->slice.array, depth + 1);
        check_node(tc, node->slice.start, depth + 1);
        check_node(tc, node->slice.end, depth + 1);
        break;
    case NODE_DESTRUCT_VAR:
        if (node->destruct.init_expr)
        {
            check_node(tc, node->destruct.init_expr, depth + 1);
        }
        if (node->destruct.else_block)
        {
            check_node(tc, node->destruct.else_block, depth + 1);
        }
        for (int i = 0; i < node->destruct.count; i++)
        {
            tc_declare_local(tc, node->destruct.names[i], destructured_type(tc->pctx, node, i),
                             node->token, 0, &node->destruct.init_expr, 1);
        }
        break;
    case NODE_BREAK:
        if (tc->loop_break_count > 0)
        {
            misra_check_iteration_termination(tc->pctx, node->token);
        }
        tc->loop_break_count++;
        for (LoopFrame *loop = tc->current_loop; loop; loop = loop->outer)
        {
            const char *target = node->break_stmt.target_label;
            if (!target || (loop->label && strcmp(loop->label, target) == 0))
            {
                loop->has_break = 1;
                break;
            }
        }

        if (tc->rechecking)
        {
            // No-op
        }
        else if (tc->pctx->move_state)
        {
            move_state_merge_into(&tc->loop_break_state, tc->pctx->move_state);
        }
        tc->is_unreachable = 1;
        break;
    case NODE_GOTO:
        if (tc->pctx->config->misra_mode)
        {
            ZenSymbol *lbl = tc_lookup(tc, node->goto_stmt.label_name);
            if (lbl && lbl->decl_token.line != 0)
            {
                misra_check_goto_constraint(tc->pctx, node->token, lbl->decl_token);
            }
        }
        misra_check_goto(tc->pctx, node->token);
        tc->is_unreachable = 1;
        break;

    case NODE_CONTINUE:
        if (tc->pctx->move_state)
        {
            move_state_merge_into(&tc->loop_continue_state, tc->pctx->move_state);
        }
        tc->is_unreachable = 1;
        break;
    case NODE_VA_START:
    case NODE_VA_END:
    case NODE_VA_COPY:
    case NODE_VA_ARG:
        misra_check_stdarg(tc->pctx, node->token);
        break;

    case NODE_RAW_STMT:
        misra_check_raw_block(tc->pctx, node->token);
        break;
    case NODE_EXPR_FSTRING:
    {
        misra_check_fstring(tc->pctx, node->token);
        // The `{...}` expressions are code: they are checked as any other.
        for (ASTNode *part = node->fstring.parts; part; part = part->next)
        {
            if (part->fstring_part.expr)
            {
                check_node(tc, part->fstring_part.expr, depth + 1);
            }
        }
        break;
    }
    case NODE_PREPROC_DIRECTIVE:
        // Rule Zen 1.4 is already handled by parser_audit_preprocessor
        break;
    case NODE_PLUGIN:
        misra_check_plugin_block(tc->pctx, node->token);
        break;
    case NODE_LABEL:
        if (tc->pctx->config->misra_mode)
        {
            ZenSymbol *lbl =
                symbol_add(tc->pctx->current_scope, node->label_stmt.label_name, SYM_LABEL);
            if (lbl)
            {
                lbl->decl_token = node->token;
            }
        }
        break;
    case NODE_COMPTIME:
    {
        // The body runs in the comptime interpreter, with its own rules (`+` joins strings) and
        // its own errors; only the code it yields is program code to check. The comptime blocks
        // in that code go on with what this one left of the limits.
        if (tc->pctx->comptime_nesting == 0)
        {
            tc->pctx->comptime_steps = 0;
            tc->pctx->comptime_memory = 0;
        }
        char *output =
            interpret_comptime(tc->pctx, node->comptime.body, tc->pctx->current_filename);
        if (!output)
        {
            break;
        }

        // Parse generated source code
        if (output[0])
        {
            if (node->comptime.in_block)
            {
                // Inside a function the output is statements, not declarations.
                size_t len = strlen(output);
                char *wrapped = xmalloc(len + 5);
                snprintf(wrapped, len + 5, "{ %s }", output);
                Lexer out_l;
                lexer_init(&out_l, wrapped, tc->pctx->config, tc->pctx->current_filename);
                ASTNode *block = parse_block(tc->pctx, &out_l);
                node->comptime.generated = block ? block->block.statements : NULL;
            }
            else
            {
                Lexer out_l;
                lexer_init(&out_l, output, tc->pctx->config, tc->pctx->current_filename);
                node->comptime.generated = parse_program_nodes(tc->pctx, &out_l);
            }

            // Type-check generated nodes
            tc->pctx->comptime_nesting++;
            ASTNode *gen = node->comptime.generated;
            while (gen)
            {
                check_node(tc, gen, depth + 1);
                gen = gen->next;
            }
            tc->pctx->comptime_nesting--;
        }
        zfree(output);
        break;
    }

    default:
        break;
    }
    RECURSION_EXIT(tc->pctx);
}

static void infer_node_lifetime(TypeChecker *tc, ASTNode *node)
{
    if (!node || node->kind != NODE_FUNCTION)
    {
        return;
    }

    FuncSig *fsig = find_func(tc->pctx, function_c_name(node));
    if (!fsig)
    {
        return;
    }

    // Default to local argument scope (depth 1)
    int inferred_depth = 1;
    int ptr_param_count = 0;
    int self_depth = -1;
    int elide_idx = -1;

    for (int i = 0; i < fsig->total_args; i++)
    {
        Type *t = (fsig->arg_types && fsig->arg_types[i]) ? fsig->arg_types[i] : NULL;
        if (t && t->kind == TYPE_POINTER)
        {
            ptr_param_count++;
            // Parameters are always at least depth 1 (argument scope)
            if (t->lifetime_depth == 0)
            {
                t->lifetime_depth = 1;
            }

            if (node->func.param_names && node->func.param_names[i] &&
                strcmp(node->func.param_names[i], "self") == 0)
            {
                self_depth = t->lifetime_depth;
                elide_idx = i;
            }
        }
    }

    if (self_depth != -1)
    {
        inferred_depth = self_depth;
    }
    else if (ptr_param_count == 1)
    {
        for (int i = 0; i < fsig->total_args; i++)
        {
            Type *t = (fsig->arg_types && fsig->arg_types[i]) ? fsig->arg_types[i] : NULL;
            if (t && t->kind == TYPE_POINTER)
            {
                inferred_depth = t->lifetime_depth;
                elide_idx = i;
                break;
            }
        }
    }

    node->func.elide_from_idx = elide_idx;
    fsig->elide_from_idx = elide_idx;

    // Update the return type depth in the signature
    if (fsig->ret_type && fsig->ret_type->kind == TYPE_POINTER)
    {
        fsig->ret_type->lifetime_depth = inferred_depth;
    }

    // Also update AST node if types are already resolved there
    if (node->func.ret_type_info && node->func.ret_type_info->kind == TYPE_POINTER)
    {
        node->func.ret_type_info->lifetime_depth = inferred_depth;
    }
}

static void check_program_prepass(TypeChecker *tc, ASTNode *root, int depth)
{
    if (!root || root->kind != NODE_ROOT)
    {
        return;
    }
    RECURSION_GUARD_TOKEN(tc->pctx, root->token, );

    if (depth > 64)
    {
        RECURSION_EXIT(tc->pctx);
        return;
    }

    ASTNode *n = root->root.children;
    while (n)
    {
        if (n->kind == NODE_ROOT)
        {
            check_program_prepass(tc, n, depth + 1);
        }
        else if (n->kind == NODE_FUNCTION)
        {
            infer_node_lifetime(tc, n);
        }
        else if (n->kind == NODE_IMPL)
        {
            ASTNode *method = n->impl.methods;
            while (method)
            {
                if (method->kind == NODE_FUNCTION)
                {
                    infer_node_lifetime(tc, method);
                }
                method = method->next;
            }
        }
        else if (n->kind == NODE_IMPL_TRAIT)
        {
            ASTNode *method = n->impl_trait.methods;
            while (method)
            {
                if (method->kind == NODE_FUNCTION)
                {
                    infer_node_lifetime(tc, method);
                }
                method = method->next;
            }
        }
        else if (n->kind == NODE_IMPORT)
        {
            // Imports are conceptually ROOTs of their own module
            check_program_prepass(tc, n->import_stmt.module_root, depth + 1);
        }
        n = n->next;
    }
    RECURSION_EXIT(tc->pctx);
}

// The std modules the compiler loaded on its own, which are not in the tree.
static void check_implicit_std_imports(TypeChecker *tc)
{
    for (ASTNode *import = tc->pctx->implicit_std_imports; import; import = import->next)
    {
        check_node(tc, import, 0);
    }
}

// The instances of generic functions and impls, which are not in the tree. Checking one can
// instantiate more, which add_instantiated_func puts at the head of the list: what is checked is
// always the list from `checked` on, and the new ones are those before it.
static void check_new_instantiations(TypeChecker *tc, ASTNode *checked)
{
    while (tc->pctx->instantiated_funcs != checked)
    {
        ASTNode *newest = tc->pctx->instantiated_funcs;
        for (ASTNode *inst = newest; inst != checked; inst = inst->next)
        {
            check_node(tc, inst, 0);
        }
        checked = newest;
    }
}

static void check_instantiations(TypeChecker *tc, ASTNode *checked, const char *file)
{
    check_new_instantiations(tc, checked);
    // The instances whose body is in `file` are checked again even when they are below the mark:
    // instantiate_function() reuses the copy a previous parse made, so a re-parsed file adds no
    // new instance for the ones it already had.
    ASTNode *after_new = tc->pctx->instantiated_funcs;
    for (ASTNode *inst = checked; inst; inst = inst->next)
    {
        if (file && inst->token.file && strcmp(inst->token.file, file) == 0)
        {
            check_node(tc, inst, 0);
        }
    }
    // Checking those can instantiate more.
    check_new_instantiations(tc, after_new);
}

// ** Entry Point **

int analyze_program(ParserContext *ctx, ASTNode *root)
{
    propagate_drop_traits(ctx);
    if (!validate_types(ctx) || !validate_definitions(ctx, root))
    {
        return -1;
    }
    int result = check_program(ctx, root);
    if (result == 0 && ctx->config->check_twice)
    {
        result = check_program(ctx, root);
    }
    return result;
}

int check_program(ParserContext *ctx, ASTNode *root)
{
    return check_program_since(ctx, root, NULL, NULL);
}

int check_program_since(ParserContext *ctx, ASTNode *root, ASTNode *instantiations_checked,
                        const char *file)
{
    TypeChecker tc = {0};
    tc.pctx = ctx;
    ctx->current_scope = ctx->global_scope;

    if (!ctx->move_state)
    {
        ctx->move_state = move_state_create(NULL);
    }

    check_program_prepass(&tc, root, 0);

    check_node(&tc, root, 0);
    check_implicit_std_imports(&tc);
    check_instantiations(&tc, instantiations_checked, file);
    check_uncalled_lambdas(&tc, NULL);

    if (ctx->move_state)
    {
        move_state_free(ctx->move_state);
        ctx->move_state = NULL;
    }

    if (tc.pctx->config->misra_mode)
    {
        misra_audit_unused_symbols(tc.pctx, &tc);
        misra_audit_block_scope(tc.pctx, &tc);
        misra_audit_identifier_uniqueness(tc.pctx);
    }

    if (ctx->compiler->error_count > 0)
    {
        fprintf(stderr,
                COLOR_BOLD COLOR_RED "     error" COLOR_RESET
                                     ": semantic analysis found %d error%s\n",
                ctx->compiler->error_count, ctx->compiler->error_count == 1 ? "" : "s");
        return 1;
    }

    return 0;
}

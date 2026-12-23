// SPDX-License-Identifier: MIT
#include "drop_traits.h"
#include "typecheck_internal.h"
#include "../utils/utils.h"
#include <ctype.h>

// Reports `value.method()` when the struct or enum of `value`, declared in Zen C, has no such
// method: there is no function for codegen to call. Reported in a build too, which would
// otherwise fail in the C compiler, on the mangled name.
// Whether a value of type `t` can be called: a function, a pointer to one, or a type the compiler
// cannot judge (unknown, generic, or a struct or enum that only C declares).
static int value_is_callable(TypeChecker *tc, Type *t)
{
    Type *r = resolve_alias(t);
    if (!r)
    {
        return 1;
    }
    switch (r->kind)
    {
    case TYPE_FUNCTION:
    case TYPE_UNKNOWN:
    case TYPE_GENERIC:
    case TYPE_UNSAFE_ANY:
        return 1;
    case TYPE_POINTER:
    {
        Type *pointee = resolve_alias(r->inner);
        return !pointee || pointee->kind == TYPE_FUNCTION || pointee->kind == TYPE_UNKNOWN ||
               pointee->kind == TYPE_GENERIC;
    }
    case TYPE_STRUCT:
    case TYPE_ENUM:
        return named_type_def(tc->pctx, r) == NULL;
    default:
        return 0;
    }
}

// `value.name(...)` that calls nothing: no method of that name (find_method_call_target found
// none), not a trait's, and no field that holds a function. Codegen would name a method that does
// not exist. A receiver the compiler cannot judge (unknown, generic, a template, a C struct) is
// let through, and so is the `len` of an array.
static void report_call_of_no_method(TypeChecker *tc, ASTNode *callee)
{
    if (callee->member.method)
    {
        return;
    }
    Type *receiver = callee->member.target ? callee->member.target->type_info : NULL;
    if (receiver && receiver->kind == TYPE_POINTER)
    {
        receiver = receiver->inner;
    }
    Type *t = receiver ? get_inner_type(receiver) : NULL;
    if (!t || t->kind == TYPE_UNKNOWN || t->kind == TYPE_GENERIC ||
        type_is_generic_dependent(tc->pctx, t))
    {
        return;
    }
    if (t->kind == TYPE_ARRAY && strcmp(callee->member.field, "len") == 0)
    {
        return;
    }
    if (t->kind == TYPE_STRUCT || t->kind == TYPE_ENUM)
    {
        // A value of a trait calls through its table; a generic one is named for each instance.
        const char *name = t->name ? type_def_name(t) : NULL;
        ASTNode *def = name ? find_struct_def(tc->pctx, name) : NULL;
        if (!def || is_trait(tc->pctx, name) ||
            (def->kind == NODE_STRUCT && def->strct.is_template) ||
            (def->kind == NODE_ENUM && def->enm.is_template))
        {
            return;
        }
    }
    Type *field = callee->type_info;
    int has_field = field && field->kind != TYPE_UNKNOWN;
    if (has_field && value_is_callable(tc, field))
    {
        return;
    }
    char *spelled = zen_c_type_spelling(tc->pctx, t);
    char msg[MAX_SHORT_MSG_LEN];
    snprintf(msg, sizeof(msg), "No method '%s' on '%s'", callee->member.field, spelled);
    zfree(spelled);
    char hint[MAX_SHORT_MSG_LEN];
    const char *hints[] = {hint, NULL};
    if (has_field)
    {
        char *field_type = zen_c_type_spelling(tc->pctx, field);
        snprintf(hint, sizeof(hint), "'%s' is a field of type '%s', which cannot be called",
                 callee->member.field, field_type);
        zfree(field_type);
    }
    tc_ctrl_flow_error(tc, callee->token, msg, has_field ? hints : NULL);
}

// A call whose callee is a value (a variable, a field read through an expression, the result of
// a call) of a type that cannot be called, such as an `i32`: C would reject it.
static void report_call_of_value(TypeChecker *tc, ASTNode *callee)
{
    ZenSymbol *sym = callee->kind == NODE_EXPR_VAR ? callee->var_ref.symbol : NULL;
    if (sym && (sym->kind == SYM_STRUCT || sym->kind == SYM_ENUM))
    {
        return; // `Point()` and `Enum::Variant()` build a value.
    }
    Type *t = callee->type_info;
    if (!t || value_is_callable(tc, t))
    {
        return;
    }
    char *spelled = zen_c_type_spelling(tc->pctx, t);
    char msg[MAX_SHORT_MSG_LEN];
    if (callee->kind == NODE_EXPR_VAR)
    {
        snprintf(msg, sizeof(msg), "Cannot call '%s', a value of type '%s'", callee->var_ref.name,
                 spelled);
    }
    else
    {
        snprintf(msg, sizeof(msg), "Cannot call a value of type '%s'", spelled);
    }
    zfree(spelled);
    tc_ctrl_flow_error(tc, callee->token, msg, NULL);
}

// Warning W701 (`-Wstyle`): an argument of printf, sprintf, fprintf or dprintf that does not
// match its conversion in a literal format. It runs once the arguments are checked, when each one
// has its type.
static void check_format_string(TypeChecker *tc, ASTNode *call)
{
    Token t = call->token;
    if (tc_file_in_std(tc, t.file))
    {
        return;
    }
    ASTNode *callee = call->call.callee;
    if (callee->kind != NODE_EXPR_VAR)
    {
        return;
    }

    char *fname = callee->var_ref.name;
    if (!fname)
    {
        return;
    }

    if (strcmp(fname, "printf") != 0 && strcmp(fname, "sprintf") != 0 &&
        strcmp(fname, "fprintf") != 0 && strcmp(fname, "dprintf") != 0)
    {
        return;
    }

    int fmt_idx = 0;
    if (strcmp(fname, "fprintf") == 0 || strcmp(fname, "sprintf") == 0 ||
        strcmp(fname, "dprintf") == 0)
    {
        fmt_idx = 1;
    }

    ASTNode *args = call->call.args;
    ASTNode *fmt_arg = args;
    for (int i = 0; i < fmt_idx; i++)
    {
        if (!fmt_arg)
        {
            return;
        }
        fmt_arg = fmt_arg->next;
    }
    if (!fmt_arg)
    {
        return;
    }

    if (fmt_arg->kind != NODE_EXPR_LITERAL || fmt_arg->literal.kind != LITERAL_STRING)
    {
        return;
    }

    const char *fmt = fmt_arg->literal.string_val;

    ASTNode *curr_arg = fmt_arg->next;
    int arg_num = fmt_idx + 2;

    for (int i = 0; fmt[i]; i++)
    {
        if (fmt[i] == '%')
        {
            i++;
            if (fmt[i] == 0)
            {
                break;
            }
            if (fmt[i] == '%')
            {
                continue;
            }

            // Flags.
            while (fmt[i] == '-' || fmt[i] == '+' || fmt[i] == ' ' || fmt[i] == '#' ||
                   fmt[i] == '0')
            {
                i++;
            }

            // Width.
            while (isdigit((unsigned char)fmt[i]))
            {
                i++;
            }

            if (fmt[i] == '*')
            {
                i++;
                if (!curr_arg)
                {
                    warn_format_string(t, arg_num, "width(int)", "missing");
                }
                else
                {
                    /* check int */
                    curr_arg = curr_arg->next;
                    arg_num++;
                }
            }

            // Precision.
            if (fmt[i] == '.')
            {
                i++;
                while (isdigit((unsigned char)fmt[i]))
                {
                    i++;
                }

                if (fmt[i] == '*')
                {
                    i++;
                    if (!curr_arg)
                    {
                        warn_format_string(t, arg_num, "precision(int)", "missing");
                    }
                    else
                    {
                        /* check int */
                        curr_arg = curr_arg->next;
                        arg_num++;
                    }
                }
            }

            // Length.
            if (fmt[i] == 'h' || fmt[i] == 'l' || fmt[i] == 'L' || fmt[i] == 'z' || fmt[i] == 'j' ||
                fmt[i] == 't')
            {
                if (fmt[i] == 'h' && fmt[i + 1] == 'h')
                {
                    i++;
                }
                else if (fmt[i] == 'l' && fmt[i + 1] == 'l')
                {
                    i++;
                }
                i++;
            }

            char spec = fmt[i];

            if (!curr_arg)
            {
                warn_format_string(t, arg_num, "argument", "missing");
                continue;
            }

            // What printf reads is the C value, and an alias is a typedef there, also an opaque
            // one: the conversion is checked against the type under the aliases. The warning
            // names the type as written.
            Type *written = curr_arg->type_info;
            char *got_type = written ? zen_c_type_spelling(tc->pctx, written) : "?";
            Type *vt = resolve_alias(written);

            if (spec == 'd' || spec == 'i' || spec == 'u' || spec == 'x' || spec == 'X' ||
                spec == 'o')
            {
                // An enum written as a type has the kind of a struct, so its definition decides.
                if (vt && !is_integer_type(vt) && !is_simple_enum(tc->pctx, vt->name))
                {
                    warn_format_string(t, arg_num, "integer", got_type);
                }
            }
            else if (spec == 's')
            {
                if (vt && vt->kind != TYPE_STRING && vt->kind != TYPE_POINTER &&
                    vt->kind != TYPE_ARRAY)
                {
                    warn_format_string(t, arg_num, "string", got_type);
                }
            }
            else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' ||
                     spec == 'G')
            {
                if (vt && !is_float_type(vt))
                {
                    warn_format_string(t, arg_num, "float", got_type);
                }
            }
            else if (spec == 'p')
            {
                if (vt && vt->kind != TYPE_POINTER && vt->kind != TYPE_ARRAY &&
                    vt->kind != TYPE_STRING)
                {
                    warn_format_string(t, arg_num, "pointer", got_type);
                }
            }

            curr_arg = curr_arg->next;
            arg_num++;
        }
    }
}

// Backward inference: the unknown type `unknown` (a lambda's parameter without a type) becomes
// `known`, in place, for every node that shares it. Not when `known` holds `unknown` itself (a
// lambda passed to itself, `f(f)`): the type would contain itself, and every walk of it (its
// spelling in a message) would never end; it stays unknown.
static void infer_unknown(Type *unknown, Type *known)
{
    if (!type_refers_to(known, unknown))
    {
        *unknown = *known;
    }
}

// The deepest that an argument given to a parameter written as a type parameter (`val: T`)
// points, or 0. The receiver of `value.method()` is parameter 0.
static int type_param_args_depth(ASTNode *call, ASTNode *decl)
{
    if (!decl || decl->kind != NODE_FUNCTION || !decl->func.arg_is_type_param)
    {
        return 0;
    }
    int deepest = 0;
    int i = call->call.callee && call->call.callee->kind == NODE_EXPR_MEMBER ? 1 : 0;
    for (ASTNode *a = call->call.args; a && i < decl->func.count; a = a->next, i++)
    {
        if (decl->func.arg_is_type_param[i] && a->type_info &&
            a->type_info->lifetime_depth > deepest)
        {
            deepest = a->type_info->lifetime_depth;
        }
    }
    return deepest;
}

// Whether `decl` is a function whose first parameter is `self`.
static int has_self(ASTNode *decl)
{
    return decl && decl->kind == NODE_FUNCTION && decl->func.count > 0 && decl->func.param_names &&
           decl->func.param_names[0] && strcmp(decl->func.param_names[0], "self") == 0;
}

// The value a method is called on: `v` of `v.m()`, or of `&v` given to its `self`. NULL when the
// function has no `self`.
static ASTNode *call_receiver(ASTNode *call, ASTNode *decl)
{
    if (!has_self(decl))
    {
        return NULL;
    }
    if (call->call.callee && call->call.callee->kind == NODE_EXPR_MEMBER)
    {
        return call->call.callee->member.target;
    }
    ASTNode *arg = call->call.args;
    if (arg && arg->kind == NODE_EXPR_UNARY && arg->unary.op == OP_ADDRESS)
    {
        return arg->unary.operand;
    }
    return arg;
}

// Whether `place` is reached from the variable `root`: `root`, `root.f`, `root[i]`, `(*root).f`.
static int reached_from(ASTNode *place, const char *root)
{
    while (place)
    {
        switch (place->kind)
        {
        case NODE_EXPR_MEMBER:
            place = place->member.target;
            break;
        case NODE_EXPR_INDEX:
            place = place->index.array;
            break;
        case NODE_EXPR_UNARY:
            if (place->unary.op != OP_DEREF)
            {
                return 0;
            }
            place = place->unary.operand;
            break;
        case NODE_EXPR_VAR:
            return place->var_ref.name && strcmp(place->var_ref.name, root) == 0;
        default:
            return 0;
        }
    }
    return 0;
}

// The variables of a method's body that hold what one of its parameters was given: the
// parameter, and the locals it is copied to as it is (`let t = val;`, `t = val;`).
typedef struct
{
    const char **names;
    int count;
} Holders;

static int is_holder(const Holders *h, const char *name)
{
    for (int i = 0; name && i < h->count; i++)
    {
        if (strcmp(h->names[i], name) == 0)
        {
            return 1;
        }
    }
    return 0;
}

// Whether `expr` is a holder itself (`t` of `let u = t;`), not a value computed from one.
static int is_holder_var(ASTNode *expr, const Holders *h)
{
    return expr && expr->kind == NODE_EXPR_VAR && is_holder(h, expr->var_ref.name);
}

// Adds to `h` the locals of `node` (with the statements after it) a holder is copied to. 1 when
// one was added.
static int add_copies(ASTNode *node, Holders *h, const char *self)
{
    int added = 0;
    for (; node; node = node->next)
    {
        const char *to = NULL;
        if (node->kind == NODE_VAR_DECL && is_holder_var(node->var_decl.init_expr, h))
        {
            to = node->var_decl.name;
        }
        else if (node->kind == NODE_EXPR_BINARY && node->binary.op == OP_ASSIGN &&
                 node->binary.left && node->binary.left->kind == NODE_EXPR_VAR &&
                 is_holder_var(node->binary.right, h))
        {
            to = node->binary.left->var_ref.name;
        }
        if (to && strcmp(to, self) != 0 && !is_holder(h, to))
        {
            h->names = xrealloc(h->names, sizeof(char *) * (size_t)(h->count + 1));
            h->names[h->count++] = to;
            added = 1;
        }
        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            added |= add_copies(*children.slots[i], h, self);
        }
    }
    return added;
}

// The type of `place`, reached from `self` in the body of the method `decl`, which may not be
// checked yet: its own type once checked, else read from `self`'s type and the fields.
static Type *place_type(TypeChecker *tc, ASTNode *decl, ASTNode *place)
{
    if (!place || place->type_info)
    {
        return place ? place->type_info : NULL;
    }
    Type *holder = NULL;
    switch (place->kind)
    {
    case NODE_EXPR_VAR:
        return decl->func.arg_types ? decl->func.arg_types[0] : NULL;
    case NODE_EXPR_MEMBER:
    {
        ASTNode *field = find_struct_field(tc->pctx, place_type(tc, decl, place->member.target),
                                           place->member.field);
        return field ? field->type_info : NULL;
    }
    case NODE_EXPR_INDEX:
        holder = place_type(tc, decl, place->index.array);
        break;
    case NODE_EXPR_UNARY:
        holder = place_type(tc, decl, place->unary.operand);
        break;
    default:
        return NULL;
    }
    holder = get_inner_type(holder);
    return holder && (holder->kind == TYPE_POINTER || holder->kind == TYPE_ARRAY) ? holder->inner
                                                                                  : NULL;
}

static int keeps_in_receiver(TypeChecker *tc, ASTNode *decl, int index);

// The function `call` calls, in the body of `decl`, which may not be checked yet.
static ASTNode *called_function(TypeChecker *tc, ASTNode *decl, ASTNode *call)
{
    ASTNode *callee = call->call.callee;
    FuncSig *sig = NULL;
    if (callee && callee->kind == NODE_EXPR_VAR)
    {
        sig = find_func(tc->pctx, callee->var_ref.name);
    }
    else if (callee && callee->kind == NODE_EXPR_MEMBER)
    {
        sig = callee->member.method
                  ? callee->member.method
                  : find_method_sig(tc, place_type(tc, decl, callee->member.target),
                                    callee->member.field, NULL);
    }
    return sig && sig->decl && sig->decl->kind == NODE_FUNCTION ? sig->decl : NULL;
}

// How many functions deep `carries` follows a value given to a function that returns it.
#define CARRIES_MAX_DEPTH 8

static int returns_param(TypeChecker *tc, ASTNode *decl, int index, int depth);

// Whether the value of `expr`, in the body of `decl`, is what a holder holds: the holder itself,
// or a literal that holds it (`S { f: val }`, `[val]`), or the result of a function that returns
// what it is given (`Some(val)`). A value computed from a holder (`self.value == val`) is not.
static int carries(TypeChecker *tc, ASTNode *decl, ASTNode *expr, const Holders *h, int depth)
{
    if (!expr)
    {
        return 0;
    }
    switch (expr->kind)
    {
    case NODE_EXPR_VAR:
        return is_holder(h, expr->var_ref.name);
    case NODE_IMPLICIT_CONVERSION:
        return carries(tc, decl, expr->conversion.expr, h, depth);
    case NODE_FIELD_INIT:
        return carries(tc, decl, expr->var_decl.init_expr, h, depth);
    case NODE_EXPR_STRUCT_INIT:
    case NODE_EXPR_ARRAY_LITERAL:
    case NODE_EXPR_TUPLE_LITERAL:
    {
        ASTNode *part = expr->kind == NODE_EXPR_STRUCT_INIT     ? expr->struct_init.fields
                        : expr->kind == NODE_EXPR_ARRAY_LITERAL ? expr->array_literal.elements
                                                                : expr->tuple_literal.elements;
        for (; part; part = part->next)
        {
            if (carries(tc, decl, part, h, depth))
            {
                return 1;
            }
        }
        return 0;
    }
    case NODE_EXPR_CALL:
    {
        ASTNode *called = depth < CARRIES_MAX_DEPTH ? called_function(tc, decl, expr) : NULL;
        int i = expr->call.callee && expr->call.callee->kind == NODE_EXPR_MEMBER ? 1 : 0;
        for (ASTNode *a = expr->call.args; called && a && i < called->func.count; a = a->next, i++)
        {
            if (carries(tc, decl, a, h, depth) && returns_param(tc, called, i, depth + 1))
            {
                return 1;
            }
        }
        return 0;
    }
    default:
        return 0;
    }
}

// Adds to `h` the locals of `node` (with the statements after it) a holder is copied to.
static void add_all_copies(ASTNode *body, Holders *h, const char *self)
{
    while (add_copies(body, h, self))
    {
    }
}

// Whether `node` (with the statements after it), in the body of `decl`, returns what a holder
// holds.
static int returns_held(TypeChecker *tc, ASTNode *decl, ASTNode *node, const Holders *h, int depth)
{
    for (; node; node = node->next)
    {
        if (node->kind == NODE_RETURN && carries(tc, decl, node->ret.value, h, depth))
        {
            return 1;
        }
        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            if (returns_held(tc, decl, *children.slots[i], h, depth))
            {
                return 1;
            }
        }
    }
    return 0;
}

// Whether the function `decl` returns what its parameter `index` is given, in a value that holds
// it (`fn Some(v: T) -> Option<T> { return Option<T> { val: v }; }`).
static int returns_param(TypeChecker *tc, ASTNode *decl, int index, int depth)
{
    if (index < 0 || index >= decl->func.count || !decl->func.param_names ||
        !decl->func.param_names[index])
    {
        return 0;
    }
    Holders h = {xmalloc(sizeof(char *)), 1};
    h.names[0] = decl->func.param_names[index];
    add_all_copies(decl->func.body, &h, "");
    return returns_held(tc, decl, decl->func.body, &h, depth);
}

// Whether `call`, in the body of the method `decl`, gives what a holder holds to a method that
// keeps it in a value reached from `self` (`self.push(val)`, `self.items.add(val)`).
static int passes_to_keeper(TypeChecker *tc, ASTNode *decl, ASTNode *call, const Holders *h)
{
    ASTNode *called = called_function(tc, decl, call);
    ASTNode *receiver = call_receiver(call, called);
    if (!receiver || !reached_from(receiver, decl->func.param_names[0]))
    {
        return 0;
    }
    int i = call->call.callee->kind == NODE_EXPR_MEMBER ? 1 : 0;
    for (ASTNode *a = call->call.args; a && i < called->func.count; a = a->next, i++)
    {
        if (i > 0 && carries(tc, decl, a, h, 0) && keeps_in_receiver(tc, called, i))
        {
            return 1;
        }
    }
    return 0;
}

// Whether `node` (with the statements after it), in the body of the method `decl`, keeps what a
// holder holds in a value reached from `self`: it is assigned there (as it is, or in a value that
// holds it), or given to a method of such a value that keeps it.
static int keeps_held(TypeChecker *tc, ASTNode *decl, ASTNode *node, const Holders *h)
{
    for (; node; node = node->next)
    {
        if (node->kind == NODE_EXPR_BINARY && node->binary.op == OP_ASSIGN &&
            reached_from(node->binary.left, decl->func.param_names[0]) &&
            carries(tc, decl, node->binary.right, h, 0))
        {
            return 1;
        }
        if (node->kind == NODE_EXPR_CALL && passes_to_keeper(tc, decl, node, h))
        {
            return 1;
        }
        ASTChildren children = ast_children(node);
        for (int i = 0; i < children.count; i++)
        {
            if (keeps_held(tc, decl, *children.slots[i], h))
            {
                return 1;
            }
        }
    }
    return 0;
}

// Whether the body of the method `decl` keeps what its parameter `param` is given in `self`.
static int keeps_param(TypeChecker *tc, ASTNode *decl, const char *param)
{
    Holders h = {xmalloc(sizeof(char *)), 1};
    h.names[0] = param;
    add_all_copies(decl->func.body, &h, decl->func.param_names[0]);
    return keeps_held(tc, decl, decl->func.body, &h);
}

// Whether the method `decl` keeps the value given to its parameter `index` in its receiver, as
// its body says, read once per function. A function without a body keeps nothing, and neither
// does a call back into a method whose body is being read.
static int keeps_in_receiver(TypeChecker *tc, ASTNode *decl, int index)
{
    if (!has_self(decl) || index <= 0 || index >= decl->func.count)
    {
        return 0;
    }
    if (!decl->func.keeps_in_receiver)
    {
        if (decl->func.keeps_being_read)
        {
            return 0;
        }
        decl->func.keeps_being_read = 1;
        char *keeps = xcalloc((size_t)decl->func.count, 1);
        for (int i = 1; i < decl->func.count; i++)
        {
            keeps[i] =
                decl->func.param_names[i] && keeps_param(tc, decl, decl->func.param_names[i]);
        }
        decl->func.keeps_in_receiver = keeps;
        decl->func.keeps_being_read = 0;
    }
    return decl->func.keeps_in_receiver[index];
}

// Where the value a method is called on lives: where the receiver points when it is a pointer
// (`c` of type `Cell*`), else where the receiver itself is stored (`c`, `(*c)`, `c.inner`,
// `cs[0]`).
static int receiver_storage_depth(TypeChecker *tc, ASTNode *receiver)
{
    Type *t = get_inner_type(receiver->type_info);
    if (t && t->kind == TYPE_POINTER)
    {
        return receiver->type_info->lifetime_depth;
    }
    return tc_storage_depth(tc, receiver);
}

// Checks `value` for its type alone, to infer a generic parameter from it: the caller checks it
// again, against the instance, and that check reports and moves.
static void check_for_type(TypeChecker *tc, ASTNode *value, int depth)
{
    if (!value || value->kind == NODE_LAMBDA) // A lambda waits for the type of its parameter.
    {
        return;
    }
    MoveState *before = tc->pctx->move_state;
    int prev_rechecking = tc->rechecking;
    int prev_unreachable = tc->is_unreachable;
    tc->pctx->move_state = before ? move_state_clone(before) : NULL;
    tc->rechecking = 1;
    check_node(tc, value, depth + 1);
    tc->rechecking = prev_rechecking;
    tc->is_unreachable = prev_unreachable;
    if (tc->pctx->move_state)
    {
        move_state_free(tc->pctx->move_state);
    }
    tc->pctx->move_state = before;
}

void resolve_generic_use(TypeChecker *tc, ASTNode *node, int depth)
{
    ParserContext *ctx = tc->pctx;
    int is_call = node->kind == NODE_EXPR_CALL;
    if (is_call)
    {
        ASTNode *callee = node->call.callee;
        if (!callee || callee->kind != NODE_EXPR_VAR || tc_lookup(tc, callee->var_ref.name) ||
            find_func(ctx, callee->var_ref.name) || !find_func_template(ctx, callee->var_ref.name))
        {
            return;
        }
        for (ASTNode *arg = node->call.args; arg; arg = arg->next)
        {
            check_for_type(tc, arg, depth);
        }
    }
    else
    {
        if (node->type_info || !find_generic_template(ctx, node->struct_init.struct_name))
        {
            return;
        }
        for (ASTNode *field = node->struct_init.fields; field; field = field->next)
        {
            check_for_type(tc, field->var_decl.init_expr, depth);
        }
    }

    // Every declaration has been read: the types the instance names are made at once.
    ASTNode *structs_before = ctx->instantiated_structs;
    int prev_read = ctx->declarations_read;
    ctx->declarations_read = 1;
    if (is_call)
    {
        instantiate_generic_call(ctx, node);
    }
    else
    {
        instantiate_struct_literal(ctx, node, node->token);
    }
    ctx->declarations_read = prev_read;
    if (ctx->instantiated_structs != structs_before)
    {
        propagate_drop_traits(ctx);
    }
}

void check_expr_call(TypeChecker *tc, ASTNode *node, int depth)
{
    resolve_generic_use(tc, node, depth);

    int prev_callee = tc->is_callee;
    tc->is_callee = node->call.callee && node->call.callee->kind == NODE_EXPR_VAR;
    check_node(tc, node->call.callee, depth + 1);
    tc->is_callee = prev_callee;

    // `value.name(...)` where a field is named so too calls the method, as codegen does, unless the
    // field is a function to call.
    ASTNode *callee = node->call.callee;
    if (callee && callee->kind == NODE_EXPR_MEMBER && !callee->member.method &&
        !(callee->type_info && get_inner_type(callee->type_info)->kind == TYPE_FUNCTION))
    {
        resolve_member_method(tc, callee, 1);
    }

    const char *func_name = NULL;
    FuncSig *sig = NULL;

    // Check if the function exists (for simple direct calls)
    if (node->call.callee && node->call.callee->kind == NODE_EXPR_VAR)
    {
        func_name = node->call.callee->var_ref.name;

        // Look up function signature
        sig = find_func(tc->pctx, func_name);
        node->call.function = sig;

        if (tc->pctx->config->misra_mode)
        {
            Token t = node->call.callee->token;
            if (t.line == 0)
            {
                t = node->token;
            }
            misra_check_banned_function(tc->pctx, func_name, t);
        }

        if (tc->pctx->config->misra_mode && tc->current_func)
        {
            if (strcmp(func_name, function_c_name(tc->current_func)) == 0)
            {
                Token t = node->call.callee->token;
                if (t.line == 0)
                {
                    t = node->token;
                }
                misra_check_recursion(tc->pctx, t);
            }
        }

        if (!sig)
        {
            // A variant without a payload called as `Enum::Variant()`: it has no constructor
            // function, and check_expr_var already gave the callee the enum's type.
            Type *callee_type = node->call.callee->type_info;
            if (callee_type && callee_type->kind == TYPE_ENUM)
            {
                node->type_info = node->call.callee->type_info;
                return;
            }

            // panic() is the compiler's own: codegen calls __zenc_panic, which does not return.
            // So the flow ends here, as after a function marked @noreturn.
            if (strcmp(func_name, "panic") == 0)
            {
                check_node(tc, node->call.args, depth + 1);
                node->type_info = type_new(TYPE_VOID);
                tc->is_unreachable = 1;
                return;
            }

            // Check if it's a built-in macro injected by the compiler
            if (strcmp(func_name, "_z_str") == 0)
            {
                // _z_str is the preamble's format of a value (PRINT_CONVERSIONS)
                check_node(tc, node->call.args, depth + 1); // Still check the argument
                node->type_info = type_new(TYPE_STRING);
                return;
            }

            // Check local scope first, then global symbols
            ZenSymbol *sym = tc_lookup(tc, func_name);

            // A C function, undeclared or one of the built-ins: the return type its header
            // declares, when it is known.
            if ((!sym || !sym->is_local) && should_suppress_undef_warning(tc->pctx, func_name))
            {
                Type *c_return = c_function_return_type(tc->pctx, func_name);
                if (c_return)
                {
                    node->type_info = c_return;
                }
            }
        }
    }
    else if (node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER)
    {
        if (node->call.callee->type_info && node->call.callee->type_info->name)
        {
            func_name = node->call.callee->type_info->name;
            sig = find_func(tc->pctx, func_name);
        }

        // Trait method resolution fallback
        if (!sig && node->call.callee->member.target && node->call.callee->member.target->type_info)
        {
            Type *target_type = get_inner_type(node->call.callee->member.target->type_info);
            if (target_type->name && is_trait(tc->pctx, type_def_name(target_type)))
            {
                ASTNode *trait_def = find_trait_def(tc->pctx, type_def_name(target_type));
                if (trait_def)
                {
                    ASTNode *method = trait_def->trait.methods;
                    while (method)
                    {
                        if (strcmp(function_c_name(method), node->call.callee->member.field) == 0)
                        {
                            // Correctly resolve return type for trait method
                            node->type_info = method->func.ret_type_info;
                            break;
                        }
                        method = method->next;
                    }
                }
            }
        }
        report_call_of_no_method(tc, node->call.callee);
    }
    if (node->call.callee && node->call.callee->kind != NODE_EXPR_MEMBER && !sig)
    {
        report_call_of_value(tc, node->call.callee);
    }

    // `a.f(...)` calls a method, which takes `a` as its first argument, unless `f` is a field
    // holding a function pointer: that call passes only the arguments written.
    Type *member_type = node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER
                            ? get_inner_type(node->call.callee->type_info)
                            : NULL;
    int calls_field = member_type && !sig && member_type->kind == TYPE_FUNCTION;
    int passes_receiver = member_type && !calls_field;
    if (calls_field && !func_name)
    {
        func_name = node->call.callee->member.field;
    }

    // Count arguments
    int count = 0;
    ASTNode *arg = node->call.args;
    while (arg)
    {
        count++;
        arg = arg->next;
    }
    if (passes_receiver)
    {
        count++;
    }

    // Enforce @pure constraint
    if (tc->current_func && tc->current_func->func.pure)
    {
        if (!sig || !sig->decl || !sig->decl->func.pure)
        {
            // Allow _z_str? Wait, _z_str is a compiler macro, it's not strictly "pure", but it's
            // safe.
            if (!func_name || strcmp(func_name, "_z_str") != 0)
            {
                char msg[MAX_SHORT_MSG_LEN];
                snprintf(msg, sizeof(msg),
                         "Pure function '%s' cannot call non-pure or dynamic function '%s'",
                         tc->current_func->func.name, func_name ? func_name : "unknown");
                const char *hints[] = {
                    "Mark the called function as @pure, or remove @pure from the caller", NULL};
                tc_error_with_hints(tc, node->call.callee->token, msg, hints);
            }
        }
    }

    // Validate argument count, against the registered function or, for a closure or function
    // pointer held in a variable, against the parameters of its type.
    int min_args = -1;
    int max_args = 0;
    int is_varargs = 0;
    Type *callee_type = node->call.callee ? node->call.callee->type_info : NULL;
    if (sig)
    {
        max_args = sig->total_args;
        is_varargs = sig->is_varargs;
        min_args = sig->total_args;
        if (sig->default_values)
        {
            min_args = 0;
            for (int i = 0; i < sig->total_args; i++)
            {
                if (!sig->default_values[i])
                {
                    min_args++;
                }
            }
        }
    }
    else if (node->call.callee && (node->call.callee->kind == NODE_EXPR_VAR || calls_field) &&
             callee_type && get_inner_type(callee_type)->kind == TYPE_FUNCTION)
    {
        callee_type = get_inner_type(callee_type);
        min_args = max_args = callee_type->count;
        is_varargs = callee_type->is_varargs;
    }

    if (min_args >= 0 && count < min_args)
    {
        char msg[MAX_SHORT_MSG_LEN];
        snprintf(msg, sizeof(msg), "Too few arguments: '%s' expects at least %d, got %d", func_name,
                 min_args, count);

        const char *hints[] = {"Check the function signature for required parameters", NULL};
        tc_ctrl_flow_error(tc, node->token, msg, hints);
    }
    else if (min_args >= 0 && count > max_args && !is_varargs)
    {
        char msg[MAX_SHORT_MSG_LEN];
        snprintf(msg, sizeof(msg), "Too many arguments: '%s' expects %d, got %d", func_name,
                 max_args, count);

        const char *hints[] = {
            "Remove extra arguments or check if you meant to call a different function", NULL};
        tc_ctrl_flow_error(tc, node->token, msg, hints);
    }

    // Check argument types
    arg = node->call.args;
    int sig_arg_idx = 0;

    // For member calls, the first signature argument is the receiver
    if (passes_receiver)
    {
        if (sig && sig->total_args > 0 && sig->arg_types && sig->arg_types[0])
        {
            Type *expected_rec = sig->arg_types[0];
            Type *actual_rec = node->call.callee->member.target->type_info;

            // Allow T to T* for method receivers
            if (expected_rec->kind == TYPE_POINTER && actual_rec &&
                actual_rec->kind != TYPE_POINTER && type_eq(expected_rec->inner, actual_rec))
            {
                // OK: Compiler will take address
            }
            else
            {
                check_type_compatibility(tc, expected_rec, actual_rec, node->call.callee->token,
                                         NULL, 1);
            }
        }
        sig_arg_idx = 1;
    }

    // Method calls are lowered to direct calls with the receiver as the first
    // argument. .forget() is allowed on an already-moved receiver, so suppress
    // the use-after-move report for that call's arguments.
    size_t fn_len = func_name ? strlen(func_name) : 0;
    int forget_receiver_arg =
        func_name && ((fn_len >= 8 && strcmp(func_name + fn_len - 8, "__forget") == 0) ||
                      strcmp(func_name, "forget") == 0);
    if (forget_receiver_arg && node->call.callee && node->call.callee->kind != NODE_EXPR_MEMBER &&
        node->call.args)
    {
        tc->is_forget_receiver = 1;
    }

    while (arg)
    {
        Type *expected = NULL;
        if (sig && sig_arg_idx < sig->total_args && sig->arg_types && sig->arg_types[sig_arg_idx])
        {
            expected = sig->arg_types[sig_arg_idx];
        }
        else if (!sig && node->call.callee->type_info)
        {
            Type *callee_t = get_inner_type(node->call.callee->type_info);
            if (callee_t->kind == TYPE_FUNCTION && sig_arg_idx < callee_t->count && callee_t->args)
            {
                expected = callee_t->args[sig_arg_idx];
            }
        }

        // Propagate expected type to lambda for inference
        if (arg->kind == NODE_LAMBDA && expected)
        {
            arg->type_info = expected;
        }

        check_node(tc, arg, depth + 1);

        // Validate type against signature
        Type *actual = arg->type_info;
        if (expected && actual)
        {
            Type *e_resolved = get_inner_type(expected);
            Type *a_resolved = get_inner_type(actual);

            if (e_resolved->kind == TYPE_UNKNOWN && a_resolved->kind != TYPE_UNKNOWN)
            {
                // Backward type inference: we passed an actual type to a lambda taking unknown
                infer_unknown(e_resolved, a_resolved);
            }
            else if (e_resolved->kind == TYPE_FUNCTION && a_resolved->kind == TYPE_FUNCTION)
            {
                for (int j = 0; j < e_resolved->count && j < a_resolved->count; j++)
                {
                    if (a_resolved->args && a_resolved->args[j] &&
                        a_resolved->args[j]->kind == TYPE_UNKNOWN && e_resolved->args &&
                        e_resolved->args[j] && e_resolved->args[j]->kind != TYPE_UNKNOWN)
                    {
                        infer_unknown(a_resolved->args[j], e_resolved->args[j]);
                    }
                }
                if (a_resolved->inner && a_resolved->inner->kind == TYPE_UNKNOWN &&
                    e_resolved->inner)
                {
                    infer_unknown(a_resolved->inner, e_resolved->inner);
                }
            }

            // Rule 17.5: Array parameter sizes must match.
            if (tc->pctx->config->misra_mode && e_resolved->kind == TYPE_ARRAY &&
                a_resolved->kind == TYPE_ARRAY)
            {
                if (e_resolved->array_size != a_resolved->array_size)
                {
                    misra_check_array_param_size(tc->pctx, e_resolved->array_size,
                                                 a_resolved->array_size, arg->token);
                }
            }

            check_type_compatibility(tc, expected, actual, arg->token, arg, 1);
        }

        // If argument is passed by VALUE, check if it can be moved.
        check_move_for_rvalue(tc, arg);

        arg = arg->next;
        sig_arg_idx++;
    }
    tc->is_forget_receiver = 0;

    // The arguments may have given a lambda the types of its parameters: its body waited for them.
    check_called_lambdas(tc);

    // Propagate return type from function signature
    if (sig && sig->ret_type)
    {
        // The call's own copy: its depth is set below, and the parser may have left the
        // signature's return type itself here, which every call and `return` shares.
        node->type_info = type_clone(node->type_info ? node->type_info : sig->ret_type);

        // Apply Lifetime Elision
        if (sig->elide_from_idx != -1 && node->type_info->kind == TYPE_POINTER)
        {
            // Written `-> T`, the result is a value of type T, which the parameter written as a
            // pointer points to: it points where that value does, not into it.
            ASTNode *decl = sig->decl && sig->decl->kind == NODE_FUNCTION ? sig->decl : NULL;
            int returns_held = decl && decl->func.ret_is_type_param &&
                               !(decl->func.arg_is_type_param &&
                                 decl->func.arg_is_type_param[sig->elide_from_idx]);
            int target_depth = 0; // Default to escaping if not found
            if (node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER &&
                sig->elide_from_idx == 0)
            {
                // `self` is the receiver's address: the result may point into the receiver
                // (where it lives) or where the receiver points.
                ASTNode *receiver = node->call.callee->member.target;
                if (receiver->type_info)
                {
                    target_depth = returns_held ? tc_held_depth(receiver->type_info)
                                                : receiver->type_info->lifetime_depth;
                    Type *receiver_type = get_inner_type(receiver->type_info);
                    int lives_at = tc_storage_depth(tc, receiver);
                    if (!returns_held && receiver_type->kind != TYPE_POINTER &&
                        lives_at > target_depth)
                    {
                        target_depth = lives_at;
                    }
                }
            }
            else
            {
                int current_idx =
                    (node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER) ? 1 : 0;
                ASTNode *a = node->call.args;
                while (a)
                {
                    if (current_idx == sig->elide_from_idx)
                    {
                        if (returns_held)
                        {
                            target_depth = tc_held_depth(a->type_info);
                        }
                        else if (a->type_info)
                        {
                            target_depth = a->type_info->lifetime_depth;
                        }
                        break;
                    }
                    current_idx++;
                    a = a->next;
                }
            }
            node->type_info->lifetime_depth = target_depth;
        }
        else
        {
            // Function results always have depth 0 (static/heap/escaping) by default
            node->type_info->lifetime_depth = 0;
        }

        // A generic given a value of type T may keep it in what it returns (`Some(v: T) ->
        // Option<T>`) or give it back (`unwrap_or(self, def_val: T) -> T`): the result points as
        // deep as that value. A method whose body keeps it in its receiver (`self.f = val`)
        // stores it there, as `receiver.f = val` does: checked here, and one reported here is not
        // reported again where the receiver is read back.
        int given = type_param_args_depth(node, sig->decl);
        if (given > 0)
        {
            ASTNode *receiver = call_receiver(node, sig->decl);
            int lives_at = receiver ? receiver_storage_depth(tc, receiver) : 0;
            int kept = 0;
            int stored = 1;
            int i = node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER ? 1 : 0;
            for (ASTNode *a = node->call.args; receiver && a && i < sig->decl->func.count;
                 a = a->next, i++)
            {
                if (sig->decl->func.arg_is_type_param[i] && a->type_info &&
                    keeps_in_receiver(tc, sig->decl, i))
                {
                    if (a->type_info->lifetime_depth > kept)
                    {
                        kept = a->type_info->lifetime_depth;
                    }
                    if (!tc_check_stored_depth(tc, lives_at, a->type_info, a->token))
                    {
                        stored = 0;
                    }
                }
            }
            if (stored && kept > 0)
            {
                tc_keeps_as_deep(tc, receiver, kept);
            }
            if (given > node->type_info->lifetime_depth)
            {
                node->type_info->lifetime_depth = given;
            }
        }
    }
    else if (!node->type_info && node->call.callee && node->call.callee->type_info)
    {
        Type *callee_t = get_inner_type(node->call.callee->type_info);
        if (callee_t->kind == TYPE_FUNCTION && callee_t->inner)
        {
            node->type_info = callee_t->inner;
        }
        else if (node->call.callee->kind == NODE_EXPR_MEMBER && callee_t->kind != TYPE_UNKNOWN)
        {
            // A method call: checking the member already gave it the method's return type.
            node->type_info = type_clone(node->call.callee->type_info);
        }
    }

    // Rule 17.7: Unused return values
    if (tc->pctx->config->misra_mode && tc->is_stmt_context && node->type_info)
    {
        misra_check_function_return_usage(tc->pctx, node);
    }

    // Rule 13.2: Side effect collision detection in arguments
    ASTNode *receiver = (node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER)
                            ? node->call.callee->member.target
                            : NULL;
    check_all_args_side_effects(tc, receiver, node->call.args, node->token);

    check_format_string(tc, node);

    // A function marked @noreturn ends the flow here, as `return` does: the code after the call
    // is unreachable, and a function with a value needs no `return` after it.
    if (sig && sig->decl && sig->decl->func.noreturn)
    {
        tc->is_unreachable = 1;
    }

    // Evaluation order check: function call arguments should not have conflicting side effects
    if (tc->pctx->config->misra_mode)
    {
        misra_check_evaluation_order(tc->pctx, node);
    }
}

// STATEMENT / BLOCK CHECKERS

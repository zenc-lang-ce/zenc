// SPDX-License-Identifier: MIT
#include "lower.h"
#include "../parser/parser.h"
#include "../analysis/drop_traits.h"
#include <stdio.h>
#include <string.h>

typedef struct
{
    ParserContext *ctx;
    int next_value; ///< The number of the next variable that holds a value (`_z_value_<n>`).
    ASTNode **visited_modules;
    int visited_count;
    int visited_capacity;
} Lowering;

// Statements to put before the statement being lowered, in order.
typedef struct
{
    ASTNode *head;
    ASTNode *tail;
    int holds_drop; ///< One of them declares a variable whose value needs dropping.
} Statements;

static void append(Statements *list, ASTNode *stmt)
{
    stmt->next = NULL;
    if (list->tail)
    {
        list->tail->next = stmt;
    }
    else
    {
        list->head = stmt;
    }
    list->tail = stmt;
}

static void lower_block(Lowering *l, ASTNode *block);
static void lower_expression(Lowering *l, ASTNode **slot, Statements *before);
static void expand_compound_assignment(Lowering *l, ASTNode *node, Statements *before);

// Whether `node` is a compound assignment that C has no operator for: `x **= y`, `x ??= y`.
static int is_assignment_without_c_operator(ASTNode *node)
{
    return node->kind == NODE_EXPR_BINARY &&
           (node->binary.op == OP_POW_ASSIGN || node->binary.op == OP_COALESCE_ASSIGN);
}

// An `if` or a `match` written where a value is expected: in an expression, not as a statement.
static int is_value_branching(ASTNode *node)
{
    return node && (node->kind == NODE_IF || node->kind == NODE_MATCH);
}

// The last statement of a branch is its value, unless it leaves (`return`, `break`...) or has no
// value (a call of a function that returns nothing, `assert`).
static int gives_value(ASTNode *last)
{
    switch (last->kind)
    {
    case NODE_RETURN:
    case NODE_BREAK:
    case NODE_CONTINUE:
    case NODE_GOTO:
    case NODE_ASSERT:
    case NODE_EXPECT:
        return 0;
    default:
        return !last->type_info || last->type_info->kind != TYPE_VOID;
    }
}

// Whether the `if` or `match` `node` has a type a variable can be declared with. The analysis
// gives one to every `if` or `match` with a value; one without is left to codegen as it is.
static int has_value_type(ASTNode *node)
{
    Type *t = node->type_info;
    return t && t->kind != TYPE_UNKNOWN && t->kind != TYPE_VOID;
}

// Whether `value` is an `if` or `match` with a value that can assign a variable in its branches
// directly, instead of through one of its own.
static int assigns_in_place(ASTNode *value)
{
    return is_value_branching(value) && has_value_type(value);
}

static ASTNode *make_node(NodeType kind, ASTNode *like)
{
    ASTNode *node = ast_create(kind);
    node->token = like->token;
    node->line = like->line;
    return node;
}

// A reference to the variable `decl` declares. A local that hides another has the C name the
// typechecker gave it (local_c_name_at): the reference carries it, as one the program writes.
static ASTNode *reference_to(Lowering *l, ASTNode *decl, ASTNode *like)
{
    ASTNode *ref = make_node(NODE_EXPR_VAR, like);
    ref->var_ref.name = decl->var_decl.name;
    ref->type_info = decl->var_decl.type_info;
    const char *renamed = local_c_name_at(l->ctx, decl->token.start, decl->var_decl.name);
    if (renamed)
    {
        ZenSymbol *sym = xcalloc(1, sizeof(ZenSymbol));
        sym->name = decl->var_decl.name;
        sym->link_name = (char *)renamed;
        sym->type_info = decl->var_decl.type_info;
        ref->var_ref.symbol = sym;
    }
    return ref;
}

static ASTNode *assignment(ASTNode *target, ASTNode *value)
{
    ASTNode *assign = make_node(NODE_EXPR_BINARY, value);
    assign->binary.op = OP_ASSIGN;
    assign->binary.left = target;
    assign->binary.right = value;
    assign->type_info = target->type_info;
    return assign;
}

static ASTNode *copy_reference(ASTNode *ref)
{
    ASTNode *copy = ast_create(NODE_EXPR_VAR);
    *copy = *ref;
    copy->next = NULL;
    return copy;
}

static void assign_in_branches(Lowering *l, ASTNode *branching, ASTNode *target);

// Makes the branch `body` assign its value to `target`: its last statement becomes `target =
// value`, or, when the value is itself an `if` or a `match`, that one assigns in its branches.
// Returns the body, a block if it was a bare value.
static ASTNode *assign_in_branch(Lowering *l, ASTNode *body, ASTNode *target)
{
    if (!body)
    {
        return NULL;
    }
    if (body->kind != NODE_BLOCK)
    {
        if (is_value_branching(body))
        {
            assign_in_branches(l, body, target);
            return body;
        }
        ASTNode *block = make_node(NODE_BLOCK, body);
        block->block.statements = body;
        body->next = NULL;
        body = block;
    }
    ASTNode **link = &body->block.statements;
    while (*link && (*link)->next)
    {
        link = &(*link)->next;
    }
    ASTNode *last = *link;
    if (last && is_value_branching(last))
    {
        assign_in_branches(l, last, target);
    }
    else if (last && gives_value(last))
    {
        ASTNode *assign = assignment(copy_reference(target), last);
        assign->next = NULL;
        *link = assign;
    }
    lower_block(l, body);
    return body;
}

// Makes each branch of the `if` or `match` `branching` assign its value to `target`, so that it
// is a statement.
static void assign_in_branches(Lowering *l, ASTNode *branching, ASTNode *target)
{
    if (branching->kind == NODE_IF)
    {
        branching->if_stmt.then_body = assign_in_branch(l, branching->if_stmt.then_body, target);
        branching->if_stmt.else_body = assign_in_branch(l, branching->if_stmt.else_body, target);
    }
    else
    {
        for (ASTNode *c = branching->match_stmt.cases; c; c = c->next)
        {
            c->match_case.body = assign_in_branch(l, c->match_case.body, target);
        }
    }
    branching->type_info = NULL;
}

// Lowers what the `if` or `match` `branching` evaluates before choosing a branch (its condition,
// or the value it matches) into `before`: it is evaluated once, before the branches.
static void lower_choice(Lowering *l, ASTNode *branching, Statements *before)
{
    if (branching->kind == NODE_IF)
    {
        lower_expression(l, &branching->if_stmt.condition, before);
    }
    else
    {
        lower_expression(l, &branching->match_stmt.expr, before);
    }
}

// Turns the `if` or `match` with a value in `*slot` into a variable declared before the
// statement, and a statement that assigns it in each branch; `*slot` reads the variable.
static void hoist_value(Lowering *l, ASTNode **slot, Statements *before)
{
    ASTNode *branching = *slot;
    char name[32];
    snprintf(name, sizeof(name), "_z_value_%d", l->next_value++);
    ASTNode *decl = make_node(NODE_VAR_DECL, branching);
    decl->var_decl.name = xstrdup(name);
    decl->var_decl.type_info = branching->type_info;
    decl->type_info = branching->type_info;
    ASTNode *ref = reference_to(l, decl, branching);
    ASTNode *next = branching->next;
    lower_choice(l, branching, before);
    append(before, decl);
    before->holds_drop |= type_needs_drop(l->ctx, decl->type_info);
    assign_in_branches(l, branching, ref);
    append(before, branching);
    ref->next = next;
    *slot = ref;
}

static int is_known_value_type(Type *t)
{
    return t && t->kind != TYPE_UNKNOWN && t->kind != TYPE_VOID;
}

// A value that no variable holds, used where it needs one: the receiver of a method, which takes
// its address (`&_rval`, or a method called on a value that has none), or a value with Drop whose
// field is read, which must be dropped once read.
static int needs_variable(Lowering *l, ASTNode *node)
{
    switch (node->kind)
    {
    case NODE_EXPR_UNARY:
        return node->unary.op == OP_ADDRESS_RVALUE &&
               is_known_value_type(node->unary.operand->type_info);
    case NODE_EXPR_MEMBER:
        return !node->member.is_pointer_access && !expr_has_address(l->ctx, node->member.target) &&
               is_known_value_type(node->member.target->type_info) &&
               type_needs_drop(l->ctx, node->member.target->type_info);
    case NODE_EXPR_CALL:
        return node->call.callee && node->call.callee->kind == NODE_EXPR_MEMBER &&
               node->call.callee->member.method && !node->call.callee->member.is_pointer_access &&
               !expr_has_address(l->ctx, node->call.callee->member.target) &&
               is_known_value_type(node->call.callee->member.target->type_info);
    default:
        return 0;
    }
}

// Whether the expression `node` holds what lower turns into statements (an `if` or `match` with a
// value, a value that needs a variable), anywhere in it (also where it runs only sometimes). Not
// inside a lambda: its body is lowered on its own.
static int needs_lowering(Lowering *l, ASTNode *node)
{
    if (!node)
    {
        return 0;
    }
    if (needs_variable(l, node))
    {
        return 1;
    }
    switch (node->kind)
    {
    case NODE_IF:
    case NODE_MATCH:
        return has_value_type(node);
    case NODE_IMPLICIT_CONVERSION:
        return needs_lowering(l, node->conversion.expr);
    case NODE_EXPR_BINARY:
        return is_assignment_without_c_operator(node) || needs_lowering(l, node->binary.left) ||
               needs_lowering(l, node->binary.right);
    case NODE_EXPR_UNARY:
        return needs_lowering(l, node->unary.operand);
    case NODE_EXPR_CALL:
        if (needs_lowering(l, node->call.callee))
        {
            return 1;
        }
        for (ASTNode *arg = node->call.args; arg; arg = arg->next)
        {
            if (needs_lowering(l, arg))
            {
                return 1;
            }
        }
        return 0;
    case NODE_EXPR_MEMBER:
        return needs_lowering(l, node->member.target);
    case NODE_EXPR_INDEX:
        return needs_lowering(l, node->index.array) || needs_lowering(l, node->index.index);
    case NODE_EXPR_CAST:
        return needs_lowering(l, node->cast.expr);
    case NODE_TERNARY:
        return needs_lowering(l, node->ternary.cond) ||
               needs_lowering(l, node->ternary.true_expr) ||
               needs_lowering(l, node->ternary.false_expr);
    case NODE_TRY:
        return needs_lowering(l, node->try_stmt.expr);
    case NODE_EXPR_ARRAY_LITERAL:
    case NODE_EXPR_TUPLE_LITERAL:
        for (ASTNode *e = node->kind == NODE_EXPR_ARRAY_LITERAL ? node->array_literal.elements
                                                                : node->tuple_literal.elements;
             e; e = e->next)
        {
            if (needs_lowering(l, e))
            {
                return 1;
            }
        }
        return 0;
    case NODE_EXPR_STRUCT_INIT:
        for (ASTNode *f = node->struct_init.fields; f; f = f->next)
        {
            if (f->kind == NODE_FIELD_INIT && needs_lowering(l, f->var_decl.init_expr))
            {
                return 1;
            }
        }
        return 0;
    default:
        return 0;
    }
}

static Type *bool_type(ASTNode *like)
{
    return like->type_info && like->type_info->kind == TYPE_BOOL ? like->type_info
                                                                 : type_new(TYPE_BOOL);
}

static ASTNode *block_of(ASTNode *stmt)
{
    ASTNode *block = make_node(NODE_BLOCK, stmt);
    stmt->next = NULL;
    block->block.statements = stmt;
    return block;
}

static ASTNode *negation(ASTNode *operand)
{
    ASTNode *not = make_node(NODE_EXPR_UNARY, operand);
    not->unary.op = OP_NOT;
    not->unary.operand = operand;
    not->type_info = bool_type(operand);
    return not;
}

// `a && b` (or `a || b`) whose right holds a value to lower: the right runs only when the left
// lets it, so it becomes a variable that holds the left and an `if` that assigns it the right.
//
//     a && b   ->   let _z_value_0: bool = a; if _z_value_0 { _z_value_0 = b; }
static void lower_short_circuit(Lowering *l, ASTNode **slot, Statements *before)
{
    ASTNode *node = *slot;
    char name[32];
    snprintf(name, sizeof(name), "_z_value_%d", l->next_value++);
    ASTNode *decl = make_node(NODE_VAR_DECL, node);
    decl->var_decl.name = xstrdup(name);
    decl->var_decl.type_info = bool_type(node);
    decl->type_info = decl->var_decl.type_info;
    decl->var_decl.init_expr = node->binary.left;
    append(before, decl);

    ASTNode *ref = reference_to(l, decl, node);
    ASTNode *cond = copy_reference(ref);
    ASTNode *branch = make_node(NODE_IF, node);
    branch->if_stmt.condition = node->binary.op == OP_AND ? cond : negation(cond);
    branch->if_stmt.then_body = block_of(assignment(copy_reference(ref), node->binary.right));
    lower_block(l, branch->if_stmt.then_body);
    append(before, branch);

    ref->next = node->next;
    *slot = ref;
}

// `let _z_value_<n>: type = value;`, a variable of lower's own.
static ASTNode *new_variable(Lowering *l, Type *type, ASTNode *value, ASTNode *like)
{
    char name[32];
    snprintf(name, sizeof(name), "_z_value_%d", l->next_value++);
    ASTNode *decl = make_node(NODE_VAR_DECL, like);
    decl->var_decl.name = xstrdup(name);
    decl->var_decl.type_info = type;
    decl->type_info = type;
    decl->var_decl.init_expr = value;
    return decl;
}

// Puts the value in `*slot` into a variable declared before the statement, which `*slot` reads.
static void hold_in_variable(Lowering *l, ASTNode **slot, Statements *before)
{
    ASTNode *value = *slot;
    ASTNode *next = value->next;
    value->next = NULL;
    ASTNode *decl = new_variable(l, value->type_info, value, value);
    ASTNode *ref = reference_to(l, decl, value);
    ref->next = next;
    append(before, decl);
    before->holds_drop |= type_needs_drop(l->ctx, value->type_info);
    *slot = ref;
}

// `c ? a : b` whose branches hold a value to lower is the `if` with a value it stands for.
static void ternary_to_if(ASTNode *node)
{
    ASTNode *cond = node->ternary.cond;
    ASTNode *then_value = node->ternary.true_expr;
    ASTNode *else_value = node->ternary.false_expr;
    node->kind = NODE_IF;
    memset(&node->root, 0, sizeof(ASTNode) - offsetof(ASTNode, root));
    node->if_stmt.condition = cond;
    node->if_stmt.then_body = block_of(then_value);
    node->if_stmt.else_body = block_of(else_value);
}

// Lowers the expression in `*slot`: an `if` or `match` with a value in it is evaluated before the
// statement, into `before`. Where a part is evaluated only sometimes (the right of `&&`, a branch
// of `?:`) or more than once, it is left as it is: evaluating it before would change when.
static void lower_expression(Lowering *l, ASTNode **slot, Statements *before)
{
    ASTNode *node = *slot;
    if (!node || !before)
    {
        return;
    }
    switch (node->kind)
    {
    case NODE_IF:
    case NODE_MATCH:
        if (has_value_type(node))
        {
            hoist_value(l, slot, before);
        }
        break;
    case NODE_IMPLICIT_CONVERSION:
        lower_expression(l, &node->conversion.expr, before);
        break;
    case NODE_EXPR_BINARY:
        lower_expression(l, &node->binary.left, before);
        if (node->binary.op != OP_AND && node->binary.op != OP_OR)
        {
            lower_expression(l, &node->binary.right, before);
        }
        else if (needs_lowering(l, node->binary.right))
        {
            lower_short_circuit(l, slot, before);
        }
        if (is_assignment_without_c_operator(node))
        {
            expand_compound_assignment(l, node, before);
        }
        break;
    case NODE_EXPR_UNARY:
        lower_expression(l, &node->unary.operand, before);
        if (needs_variable(l, node))
        {
            // `&_rval make()`: the address of a variable that holds it.
            hold_in_variable(l, &node->unary.operand, before);
            node->unary.op = OP_ADDRESS;
            node->unary.owns_temp = 0;
        }
        break;
    case NODE_EXPR_CALL:
        if (needs_variable(l, node))
        {
            lower_expression(l, &node->call.callee->member.target, before);
            hold_in_variable(l, &node->call.callee->member.target, before);
        }
        else
        {
            lower_expression(l, &node->call.callee, before);
        }
        for (ASTNode **arg = &node->call.args; *arg; arg = &(*arg)->next)
        {
            lower_expression(l, arg, before);
        }
        break;
    case NODE_EXPR_MEMBER:
        lower_expression(l, &node->member.target, before);
        if (needs_variable(l, node))
        {
            hold_in_variable(l, &node->member.target, before);
        }
        break;
    case NODE_EXPR_INDEX:
        lower_expression(l, &node->index.array, before);
        lower_expression(l, &node->index.index, before);
        break;
    case NODE_EXPR_CAST:
        lower_expression(l, &node->cast.expr, before);
        break;
    case NODE_TERNARY:
        lower_expression(l, &node->ternary.cond, before);
        if ((needs_lowering(l, node->ternary.true_expr) ||
             needs_lowering(l, node->ternary.false_expr)) &&
            has_value_type(node))
        {
            ternary_to_if(node);
            hoist_value(l, slot, before);
        }
        break;
    case NODE_TRY:
        lower_expression(l, &node->try_stmt.expr, before);
        break;
    case NODE_EXPR_ARRAY_LITERAL:
        for (ASTNode **e = &node->array_literal.elements; *e; e = &(*e)->next)
        {
            lower_expression(l, e, before);
        }
        break;
    case NODE_EXPR_TUPLE_LITERAL:
        for (ASTNode **e = &node->tuple_literal.elements; *e; e = &(*e)->next)
        {
            lower_expression(l, e, before);
        }
        break;
    case NODE_EXPR_STRUCT_INIT:
        for (ASTNode *f = node->struct_init.fields; f; f = f->next)
        {
            if (f->kind == NODE_FIELD_INIT)
            {
                lower_expression(l, &f->var_decl.init_expr, before);
            }
        }
        break;
    case NODE_LAMBDA:
        // Its body runs when it is called: lowered on its own. The body of `(x) => e` is the
        // block `{ return e; }`.
        lower_block(l, node->lambda.body);
        break;
    default:
        break;
    }
}

static ASTNode *bool_literal(ASTNode *like, int value)
{
    ASTNode *literal = make_node(NODE_EXPR_LITERAL, like);
    literal->literal.kind = LITERAL_BOOL;
    literal->literal.int_val = value ? 1U : 0U;
    literal->type_info = bool_type(like);
    return literal;
}

// Puts the statements of `start` at the start of the body in `*body`, which becomes a block.
static void put_at_start_of_body(ASTNode **body, Statements *start, ASTNode *loop)
{
    if (!*body || (*body)->kind != NODE_BLOCK)
    {
        ASTNode *block = make_node(NODE_BLOCK, loop);
        block->block.statements = *body;
        *body = block;
    }
    start->tail->next = (*body)->block.statements;
    (*body)->block.statements = start->head;
}

// A loop condition that holds a value to lower (of a `while` or a `for`): it runs on every turn,
// so it goes at the start of the body, which it leaves when it is false. A `continue` in a
// `for` still runs its step, then the start of the body.
//
//     while c { body }   ->   while true { ...; if !c { break; } body }
static void lower_loop_condition(Lowering *l, ASTNode **condition, ASTNode **body, ASTNode *loop)
{
    Statements start = {0};
    ASTNode *cond = *condition;
    lower_expression(l, &cond, &start);
    ASTNode *leave = make_node(NODE_IF, cond);
    leave->if_stmt.condition = negation(cond);
    leave->if_stmt.then_body = block_of(make_node(NODE_BREAK, cond));
    append(&start, leave);
    put_at_start_of_body(body, &start, loop);
    *condition = bool_literal(cond, 1);
}

// The step of a `for` that holds a value to lower: it runs after every turn, also after a
// `continue`. It goes at the start of the body, on every turn but the first, and the condition,
// which runs after it, goes there with it:
//
//     for (init; c; s) { body }
//     ->   let first_done = false;
//          for (init; true; ) { if first_done { s } first_done = true; if !c { break; } body }
static void lower_loop_step(Lowering *l, ASTNode *loop, Statements *before)
{
    if (loop->for_stmt.condition)
    {
        lower_loop_condition(l, &loop->for_stmt.condition, &loop->for_stmt.body, loop);
    }
    ASTNode *step = loop->for_stmt.step;
    char name[32];
    snprintf(name, sizeof(name), "_z_value_%d", l->next_value++);
    ASTNode *flag = make_node(NODE_VAR_DECL, step);
    flag->var_decl.name = xstrdup(name);
    flag->var_decl.type_info = bool_type(step);
    flag->type_info = flag->var_decl.type_info;
    flag->var_decl.init_expr = bool_literal(step, 0);
    append(before, flag);

    ASTNode *ref = reference_to(l, flag, step);
    ASTNode *steps = make_node(NODE_IF, step);
    steps->if_stmt.condition = ref;
    steps->if_stmt.then_body = block_of(step);
    lower_block(l, steps->if_stmt.then_body);
    Statements start = {0};
    append(&start, steps);
    append(&start, assignment(copy_reference(ref), bool_literal(step, 1)));
    put_at_start_of_body(&loop->for_stmt.body, &start, loop);
    loop->for_stmt.step = NULL;
}

// Lowers the expression in `*slot` and makes it read once, before the statement: into a variable,
// unless it is a literal or lowering already put it into one.
static void read_once(Lowering *l, ASTNode **slot, Statements *before)
{
    if (!*slot)
    {
        return;
    }
    ASTNode *written = *slot;
    lower_expression(l, slot, before);
    if (*slot == written && written->kind != NODE_EXPR_LITERAL &&
        is_known_value_type(written->type_info))
    {
        hold_in_variable(l, slot, before);
    }
}

// --- `for x in items` and the index of `for i, x in a..b` -----------------------------------

static ASTNode *typed_node(NodeType kind, Type *type, ASTNode *like)
{
    ASTNode *node = make_node(kind, like);
    node->type_info = type;
    return node;
}

static ASTNode *integer_literal(unsigned long long value, Type *type, ASTNode *like)
{
    ASTNode *literal = typed_node(NODE_EXPR_LITERAL, type, like);
    literal->literal.kind = LITERAL_INT;
    literal->literal.int_val = value;
    return literal;
}

static ASTNode *cast_to(Type *type, ASTNode *value)
{
    ASTNode *cast = typed_node(NODE_EXPR_CAST, type, value);
    cast->cast.expr = value;
    return cast;
}

static ASTNode *binary(OperatorKind op, ASTNode *left, ASTNode *right, Type *type)
{
    ASTNode *node = typed_node(NODE_EXPR_BINARY, type, left);
    node->binary.op = op;
    node->binary.left = left;
    node->binary.right = right;
    return node;
}

static ASTNode *unary(OperatorKind op, ASTNode *operand, Type *type)
{
    ASTNode *node = typed_node(NODE_EXPR_UNARY, type, operand);
    node->unary.op = op;
    node->unary.operand = operand;
    return node;
}

static ASTNode *field_of(ASTNode *target, const char *field, Type *type)
{
    ASTNode *member = typed_node(NODE_EXPR_MEMBER, type, target);
    member->member.target = target;
    member->member.field = (char *)field;
    return member;
}

// `receiver.name()`, calling the method the typechecker resolved.
static ASTNode *method_call(MethodRef method, const char *name, ASTNode *receiver)
{
    ASTNode *callee = field_of(receiver, name, method.sig->ret_type);
    callee->member.method = method.sig;
    callee->member.method_owner = method.owner;
    ASTNode *call = typed_node(NODE_EXPR_CALL, method.sig->ret_type, receiver);
    call->call.callee = callee;
    return call;
}

// `let name: type = value;`, a variable the program names where `at` is: the typechecker gave its
// C name there (tc_declare_local).
static ASTNode *program_variable(const char *name, Token at, Type *type, ASTNode *value)
{
    ASTNode *decl = typed_node(NODE_VAR_DECL, type, value);
    decl->token = at;
    decl->var_decl.name = (char *)name;
    decl->var_decl.type_info = type;
    decl->var_decl.init_expr = value;
    return decl;
}

static ASTNode *block_of_statements(Statements *list, ASTNode *like)
{
    ASTNode *block = make_node(NODE_BLOCK, like);
    block->block.statements = list->head;
    return block;
}

// Turns `stmt` into the block `statements`, in its place.
static void replace_with_block(ASTNode *stmt, Statements *statements)
{
    ASTNode *block = block_of_statements(statements, stmt);
    block->next = stmt->next;
    *stmt = *block;
}

// The value `items` is read from: itself when it is a place, read where it is; else a variable
// that holds it until the end of the loop (`for x in make()`).
static ASTNode *read_items(Lowering *l, ASTNode *items, Statements *outer)
{
    if (expr_has_address(l->ctx, items))
    {
        return items;
    }
    ASTNode *held = new_variable(l, items->type_info, items, items);
    append(outer, held);
    return reference_to(l, held, items);
}

// `for x in items` over an array or a slice: by the index of each element.
//   { let data: T* = (T*)items; for (let n: usize = 0; n < N; ++n) { let x = data[n]; body } }
// A slice is held in a variable, and its `data` and `len` read; `x` is `&data[n]` by address.
// Returns the loop; `index` gets the value of `i` of `for i, x in`, `element` that of `x`.
static ASTNode *walk_elements(Lowering *l, ASTNode *stmt, Statements *outer, ASTNode **index,
                              ASTNode **element)
{
    ASTNode *items = stmt->for_each.iterable;
    Type *t = resolve_alias(items->type_info);
    int is_array = t->kind == TYPE_ARRAY && t->array_size > 0;
    Type *data_type = type_new_ptr(is_array ? t->inner : slice_element(t));
    Type *usize = type_new(TYPE_USIZE);

    ASTNode *data_value;
    ASTNode *count;
    if (is_array)
    {
        // The array decays to a pointer to its first element, also when it is a parameter.
        data_value = cast_to(data_type, read_items(l, items, outer));
        count = integer_literal((unsigned long long)t->array_size, usize, items);
    }
    else
    {
        ASTNode *slice = new_variable(l, items->type_info, items, items);
        append(outer, slice);
        data_value = field_of(reference_to(l, slice, items), "data", data_type);
        count = field_of(reference_to(l, slice, items), "len", usize);
    }
    ASTNode *data = new_variable(l, data_type, data_value, items);
    append(outer, data);

    ASTNode *position = new_variable(l, usize, integer_literal(0, usize, items), items);
    ASTNode *loop = make_node(NODE_FOR, stmt);
    loop->for_stmt.init = position;
    loop->for_stmt.condition =
        binary(OP_LT, reference_to(l, position, items), count, bool_type(items));
    loop->for_stmt.step = unary(OP_PRE_INC, reference_to(l, position, items), usize);

    *index = cast_to(type_new(TYPE_I32), reference_to(l, position, items));
    ASTNode *at = typed_node(NODE_EXPR_INDEX, data_type->inner, items);
    at->index.array = reference_to(l, data, items);
    at->index.index = reference_to(l, position, items);
    at->index.index_count = 1;
    *element = stmt->for_each.by_address ? unary(OP_ADDRESS, at, data_type) : at;
    return loop;
}

// `for x in items` by the iteration protocol, with the methods the typechecker found:
//   { let it = items.iterator(); for (;;) { let o = it.next(); if o.is_none() { break; }
//     let x = o.unwrap(); body } }
// `i` of `for i, x in` counts in the loop's step, which a `continue` runs too.
static ASTNode *walk_iterator(Lowering *l, ASTNode *stmt, Statements *outer, Statements *turn,
                              ASTNode **index, ASTNode **element)
{
    ASTNode *items = stmt->for_each.iterable;
    MethodRef start = stmt->for_each.walk.iterator;
    ASTNode *iterator =
        new_variable(l, start.sig->ret_type,
                     method_call(start, stmt->for_each.by_address ? "iter_ref" : "iterator",
                                 read_items(l, items, outer)),
                     items);
    append(outer, iterator);

    ASTNode *loop = make_node(NODE_FOR, stmt);
    loop->for_stmt.condition = bool_literal(items, 1);
    if (stmt->for_each.index_name)
    {
        Type *i32 = type_new(TYPE_I32);
        ASTNode *count = new_variable(l, i32, integer_literal(0, i32, items), items);
        loop->for_stmt.init = count;
        loop->for_stmt.step = unary(OP_PRE_INC, reference_to(l, count, items), i32);
        *index = reference_to(l, count, items);
    }

    MethodRef next = stmt->for_each.walk.next;
    ASTNode *option = new_variable(
        l, next.sig->ret_type, method_call(next, "next", reference_to(l, iterator, items)), items);
    append(turn, option);
    ASTNode *stop = make_node(NODE_IF, items);
    stop->if_stmt.condition =
        method_call(stmt->for_each.walk.is_none, "is_none", reference_to(l, option, items));
    ASTNode *leave = make_node(NODE_BREAK, items);
    stop->if_stmt.then_body = block_of_statements(&(Statements){leave, leave, 0}, items);
    append(turn, stop);
    *element = method_call(stmt->for_each.walk.unwrap, "unwrap", reference_to(l, option, items));
    return loop;
}

// `x op= y`, for an operator that C has no compound assignment for, written as `x = x op y`. A
// place other than a variable is read once, through a pointer to it declared before the statement:
// `let p = &place; *p = *p op y;`.
static void expand_compound_assignment(Lowering *l, ASTNode *node, Statements *before)
{
    ASTNode *place = node->binary.left;
    Type *type = place->type_info;
    ASTNode *target = place;
    ASTNode *read;
    if (place->kind == NODE_EXPR_VAR)
    {
        read = make_node(NODE_EXPR_VAR, place);
        *read = *place;
        read->next = NULL;
    }
    else
    {
        Type *pointer_type = type_new_ptr(type);
        ASTNode *pointer =
            new_variable(l, pointer_type, unary(OP_ADDRESS, place, pointer_type), place);
        append(before, pointer);
        target = unary(OP_DEREF, reference_to(l, pointer, place), type);
        read = unary(OP_DEREF, reference_to(l, pointer, place), type);
    }
    node->binary.left = target;
    node->binary.right =
        binary(operator_info(node->binary.op)->compound, read, node->binary.right, type);
    node->binary.op = OP_ASSIGN;
}

// `for x in items` (NODE_FOR_EACH) becomes, in its place, the block that walks `items` as the
// typechecker told (check_for_each_header). `items` is read once, before the loop.
static void lower_for_each(Lowering *l, ASTNode *stmt)
{
    if (stmt->for_each.walk.form == FOR_EACH_UNRESOLVED)
    {
        zpanic_at(stmt->token, "internal error: a `for ... in` reached lowering without the "
                               "typechecker telling how it walks its value");
    }
    Statements outer = {0};
    Statements turn = {0};
    ASTNode *index = NULL;
    ASTNode *element = NULL;
    ASTNode *loop = stmt->for_each.walk.form == FOR_EACH_ELEMENTS
                        ? walk_elements(l, stmt, &outer, &index, &element)
                        : walk_iterator(l, stmt, &outer, &turn, &index, &element);
    loop->for_stmt.loop_label = stmt->for_each.loop_label;
    if (stmt->for_each.index_name)
    {
        append(&turn, program_variable(stmt->for_each.index_name, stmt->for_each.index_token,
                                       type_new(TYPE_I32), index));
    }
    append(&turn, program_variable(stmt->for_each.var_name, stmt->for_each.var_token,
                                   stmt->for_each.walk.element_type, element));
    append(&turn, stmt->for_each.body);
    loop->for_stmt.body = block_of_statements(&turn, stmt);
    append(&outer, loop);
    replace_with_block(stmt, &outer);
    lower_block(l, stmt);
}

// `for i, x in a..b`: `i` counts the turns. It moves on at the start of each turn, as soon as it
// is read, so a `continue` keeps it:
//   { let n: i32 = 0; for x in a..b { let i = n; n = n + 1; body } }
static void count_range_turns(Lowering *l, ASTNode *stmt)
{
    Type *i32 = type_new(TYPE_I32);
    ASTNode *count = new_variable(l, i32, integer_literal(0, i32, stmt), stmt);
    Statements turn = {0};
    append(&turn, program_variable(stmt->for_range.index_name, stmt->for_range.index_token, i32,
                                   reference_to(l, count, stmt)));
    append(&turn,
           assignment(reference_to(l, count, stmt), binary(OP_ADD, reference_to(l, count, stmt),
                                                           integer_literal(1, i32, stmt), i32)));
    append(&turn, stmt->for_range.body);

    ASTNode *range = make_node(NODE_FOR_RANGE, stmt);
    *range = *stmt;
    range->next = NULL;
    range->for_range.index_name = NULL;
    range->for_range.body = block_of_statements(&turn, stmt);
    Statements outer = {0};
    append(&outer, count);
    append(&outer, range);
    replace_with_block(stmt, &outer);
}

// Lowers the statement `stmt`. The statements its values need go into `before`.
static void lower_statement(Lowering *l, ASTNode *stmt, Statements *before)
{
    switch (stmt->kind)
    {
    case NODE_VAR_DECL:
    {
        ASTNode *init = stmt->var_decl.init_expr;
        if (assigns_in_place(init))
        {
            if (!stmt->var_decl.type_info)
            {
                stmt->var_decl.type_info = init->type_info;
            }
            stmt->var_decl.init_expr = NULL;
            stmt->type_info = stmt->var_decl.type_info;
            lower_choice(l, init, before);
            ASTNode *copy = make_node(NODE_VAR_DECL, stmt);
            *copy = *stmt;
            copy->next = NULL;
            // The declaration goes first, and the statement takes the `if` or `match`.
            append(before, copy);
            assign_in_branches(l, init, reference_to(l, copy, init));
            ASTNode *next = stmt->next;
            *stmt = *init;
            stmt->next = next;
            return;
        }
        lower_expression(l, &stmt->var_decl.init_expr, before);
        break;
    }
    case NODE_EXPR_BINARY:
        if (stmt->binary.op == OP_ASSIGN && stmt->binary.left->kind == NODE_EXPR_VAR &&
            assigns_in_place(stmt->binary.right))
        {
            ASTNode *target = stmt->binary.left;
            ASTNode *branching = stmt->binary.right;
            lower_choice(l, branching, before);
            assign_in_branches(l, branching, target);
            ASTNode *next = stmt->next;
            *stmt = *branching;
            stmt->next = next;
            return;
        }
        lower_expression(l, (ASTNode **)&stmt, before);
        break;
    case NODE_RETURN:
        lower_expression(l, &stmt->ret.value, before);
        break;
    case NODE_IF:
        lower_expression(l, &stmt->if_stmt.condition, before);
        lower_block(l, stmt->if_stmt.then_body);
        lower_block(l, stmt->if_stmt.else_body);
        break;
    case NODE_MATCH:
        lower_expression(l, &stmt->match_stmt.expr, before);
        for (ASTNode *c = stmt->match_stmt.cases; c; c = c->next)
        {
            lower_block(l, c->match_case.body);
        }
        break;
    case NODE_BLOCK:
        lower_block(l, stmt);
        break;
    case NODE_WHILE:
        if (needs_lowering(l, stmt->while_stmt.condition))
        {
            lower_loop_condition(l, &stmt->while_stmt.condition, &stmt->while_stmt.body, stmt);
        }
        lower_block(l, stmt->while_stmt.body);
        break;
    case NODE_FOR:
        // The initializer runs once, before the loop; the condition and the step on every turn.
        if (stmt->for_stmt.init && stmt->for_stmt.init->kind == NODE_VAR_DECL)
        {
            lower_expression(l, &stmt->for_stmt.init->var_decl.init_expr, before);
        }
        else if (stmt->for_stmt.init)
        {
            lower_expression(l, &stmt->for_stmt.init, before);
        }
        lower_block(l, stmt->for_stmt.body);
        if (needs_lowering(l, stmt->for_stmt.step))
        {
            lower_loop_step(l, stmt, before);
        }
        else if (needs_lowering(l, stmt->for_stmt.condition))
        {
            lower_loop_condition(l, &stmt->for_stmt.condition, &stmt->for_stmt.body, stmt);
        }
        break;
    case NODE_FOR_EACH:
        lower_for_each(l, stmt);
        break;
    case NODE_FOR_RANGE:
        if (stmt->for_range.index_name)
        {
            count_range_turns(l, stmt);
            lower_block(l, stmt);
            break;
        }
        {
            // The bounds and the step are read once, before the loop, in the order they are
            // written (as comptime runs it): the body may change what they read. A negated step
            // keeps its `-`, which says the loop counts down (for_range_counts_down).
            ASTNode *step = stmt->for_range.step;
            read_once(l, &stmt->for_range.start, before);
            read_once(l, &stmt->for_range.end, before);
            if (step && step->kind == NODE_EXPR_UNARY && step->unary.op == OP_NEG)
            {
                read_once(l, &step->unary.operand, before);
            }
            else
            {
                read_once(l, &stmt->for_range.step, before);
            }
            lower_block(l, stmt->for_range.body);
            break;
        }
    case NODE_LOOP:
        lower_block(l, stmt->loop_stmt.body);
        break;
    case NODE_DESTRUCT_VAR:
        lower_expression(l, &stmt->destruct.init_expr, before);
        lower_block(l, stmt->destruct.else_block);
        break;
    case NODE_ASSERT:
    case NODE_EXPECT:
        // The condition always runs; the message only when it fails, so it is left as it is.
        lower_expression(l, &stmt->assert_stmt.condition, before);
        break;
    case NODE_DEFER:
        // It runs when the scope ends: what it needs goes inside it, not before it.
        lower_block(l, stmt->defer_stmt.stmt);
        break;
    default:
        lower_expression(l, (ASTNode **)&stmt, before);
        break;
    }
}

// Whether the statement `stmt` can go into a block of its own: not when a name it declares must
// be seen past it and cannot be declared outside the block (a static, a destructuring `let`).
// A plain `let` can: it is declared outside and the block assigns it (scope_to_statement).
static int can_take_a_scope(ASTNode *stmt)
{
    return !(stmt->kind == NODE_VAR_DECL && stmt->var_decl.is_static) &&
           stmt->kind != NODE_DESTRUCT_VAR;
}

// The variables in `before` that hold a value with Drop live until the end of the statement
// `stmt` (at `*link`), as the values they hold would: the statement and they go into a block of
// their own. A declaration stays outside it, and the block assigns it:
//
//     let x = make().a;   ->   let x: int; { let _z_value_0: D = make(); x = _z_value_0.a; }
//
// Returns the last node that takes the place of `stmt` in its list.
static ASTNode *scope_to_statement(Lowering *l, ASTNode **link, ASTNode *stmt, Statements *before)
{
    ASTNode *next = stmt->next;
    ASTNode *declared = NULL;
    if (stmt->kind == NODE_VAR_DECL && stmt->var_decl.init_expr)
    {
        ASTNode *init = stmt->var_decl.init_expr;
        if (!stmt->var_decl.type_info)
        {
            stmt->var_decl.type_info = init->type_info;
        }
        stmt->type_info = stmt->var_decl.type_info;
        stmt->var_decl.init_expr = NULL;
        declared = stmt;
        stmt = assignment(reference_to(l, declared, init), init);
    }
    append(before, stmt);
    ASTNode *scope = make_node(NODE_BLOCK, stmt);
    scope->block.statements = before->head;
    scope->next = next;
    if (declared)
    {
        declared->next = scope;
        *link = declared;
    }
    else
    {
        *link = scope;
    }
    return scope;
}

// Lowers each statement of `block` (a NODE_BLOCK, or a single statement as the body of a branch
// or a loop), putting before it the statements its values need.
static void lower_block(Lowering *l, ASTNode *block)
{
    if (!block)
    {
        return;
    }
    if (block->kind != NODE_BLOCK)
    {
        // A bare `if` as an `else` body: what its condition needs must stay inside the `else`.
        Statements before = {0};
        lower_statement(l, block, &before);
        if (before.head)
        {
            ASTNode *inner = make_node(block->kind, block);
            *inner = *block;
            inner->next = NULL;
            append(&before, inner);
            block->kind = NODE_BLOCK;
            memset(&block->root, 0, sizeof(ASTNode) - offsetof(ASTNode, root));
            block->block.statements = before.head;
        }
        return;
    }
    ASTNode **link = &block->block.statements;
    while (*link)
    {
        ASTNode *stmt = *link;
        Statements before = {0};
        lower_statement(l, stmt, &before);
        if (before.holds_drop && can_take_a_scope(stmt))
        {
            stmt = scope_to_statement(l, link, stmt, &before);
        }
        else if (before.head)
        {
            before.tail->next = stmt;
            *link = before.head;
        }
        link = &stmt->next;
    }
}

// C cannot return an array: a function that returns a fixed-size array returns, in C, a tuple of
// one element holding it (function_result_type). Its `return e` becomes `return (e,)` and each call
// `g()` becomes `g().0`, so code generation copies the array as it copies any array in a tuple. The
// same holds for a lambda and for a value of function type (`fn() -> int[3]`, `fn*`).

static int is_fixed_size_array(Type *t)
{
    t = resolve_alias(t);
    return t && t->kind == TYPE_ARRAY && t->array_size > 0;
}

// The tuple a function returning `ret` returns in C, registered so that its struct is defined, or
// NULL when it returns no array.
static Type *returned_tuple(Lowering *l, Type *ret)
{
    if (!is_fixed_size_array(ret))
    {
        return NULL;
    }
    Type *tuple = function_result_type(ret);
    register_tuple(l->ctx, tuple);
    return tuple;
}

// Registers the tuples that the function types in `t` return: the C of a parameter, a field or a
// variable of type `fn() -> int[3]` names one.
static void register_returned_tuples(Lowering *l, Type *t, int depth)
{
    if (!t || depth > 16)
    {
        return;
    }
    if (t->kind == TYPE_FUNCTION)
    {
        returned_tuple(l, t->inner);
    }
    register_returned_tuples(l, t->inner, depth + 1);
    for (int i = 0; i < t->count; i++)
    {
        register_returned_tuples(l, t->args[i], depth + 1);
    }
}

static void return_arrays_in_tuples(Lowering *l, ASTNode **slot, Type *returned);

// `returned` is the tuple the function or lambda of `*slot` returns, or NULL when it returns no
// array.
static void return_array_in_tuple(Lowering *l, ASTNode **slot, Type *returned)
{
    ASTNode *node = *slot;
    register_returned_tuples(l, node->type_info, 0);
    if (node->kind == NODE_VAR_DECL)
    {
        register_returned_tuples(l, node->var_decl.type_info, 0);
    }
    // A lambda returns from its own body: a `return` there is not the function's.
    Type *inside = returned;
    if (node->kind == NODE_LAMBDA)
    {
        inside = node->type_info && node->type_info->kind == TYPE_FUNCTION
                     ? returned_tuple(l, node->type_info->inner)
                     : NULL;
    }
    ASTChildren children = ast_children(node);
    for (int i = 0; i < children.count; i++)
    {
        return_arrays_in_tuples(l, children.slots[i], inside);
    }
    if (node->kind == NODE_EXPR_FSTRING)
    {
        for (ASTNode *part = node->fstring.parts; part; part = part->next)
        {
            return_arrays_in_tuples(l, &part->fstring_part.expr, inside);
        }
    }

    if (node->kind == NODE_RETURN && returned && node->ret.value)
    {
        ASTNode *tuple = make_node(NODE_EXPR_TUPLE_LITERAL, node->ret.value);
        tuple->tuple_literal.elements = node->ret.value;
        tuple->type_info = returned;
        node->ret.value = tuple;
    }
    else if (node->kind == NODE_EXPR_CALL && is_fixed_size_array(node->type_info))
    {
        ASTNode *element = make_node(NODE_EXPR_MEMBER, node);
        element->member.target = node;
        element->member.field = "0";
        element->type_info = node->type_info;
        element->next = node->next;
        node->next = NULL;
        node->type_info = returned_tuple(l, node->type_info);
        *slot = element;
    }
}

static void return_arrays_in_tuples(Lowering *l, ASTNode **slot, Type *returned)
{
    for (; *slot; slot = &(*slot)->next)
    {
        return_array_in_tuple(l, slot, returned);
    }
}

// Registers the tuples the signature of the function `fn` names.
static void register_signature_tuples(Lowering *l, ASTNode *fn)
{
    for (int i = 0; fn->func.arg_types && i < fn->func.count; i++)
    {
        register_returned_tuples(l, fn->func.arg_types[i], 0);
    }
    register_returned_tuples(l, fn->func.ret_type_info, 0);
}

// Lowers the body of the function `fn` and, when it returns a fixed-size array, makes it return a
// tuple holding it.
static void lower_function(Lowering *l, ASTNode *fn)
{
    lower_block(l, fn->func.body);
    register_signature_tuples(l, fn);
    Type *returned = returned_tuple(l, fn->func.ret_type_info);
    if (returned)
    {
        fn->func.ret_type_info = returned;
    }
    if (fn->func.body)
    {
        return_arrays_in_tuples(l, &fn->func.body, returned);
    }
}

static int visit_module(Lowering *l, ASTNode *root)
{
    for (int i = 0; i < l->visited_count; i++)
    {
        if (l->visited_modules[i] == root)
        {
            return 0;
        }
    }
    if (l->visited_count == l->visited_capacity)
    {
        l->visited_capacity = l->visited_capacity ? l->visited_capacity * 2 : 16;
        l->visited_modules =
            xrealloc(l->visited_modules, sizeof(ASTNode *) * (size_t)l->visited_capacity);
    }
    l->visited_modules[l->visited_count++] = root;
    return 1;
}

static void lower_declarations(Lowering *l, ASTNode *node)
{
    for (; node; node = node->next)
    {
        switch (node->kind)
        {
        case NODE_ROOT:
            if (visit_module(l, node))
            {
                lower_declarations(l, node->root.children);
            }
            break;
        case NODE_IMPORT:
            if (node->import_stmt.module_root)
            {
                lower_declarations(l, node->import_stmt.module_root);
            }
            break;
        case NODE_FUNCTION:
            lower_function(l, node);
            break;
        case NODE_STRUCT:
            for (ASTNode *field = node->strct.fields; field; field = field->next)
            {
                register_returned_tuples(l, field->type_info, 0);
            }
            break;
        case NODE_TRAIT:
            for (ASTNode *method = node->trait.methods; method; method = method->next)
            {
                if (method->kind == NODE_FUNCTION)
                {
                    register_signature_tuples(l, method);
                }
            }
            break;
        case NODE_VAR_DECL:
            register_returned_tuples(l, node->var_decl.type_info, 0);
            break;
        case NODE_IMPL:
            lower_declarations(l, node->impl.methods);
            break;
        case NODE_IMPL_TRAIT:
            lower_declarations(l, node->impl_trait.methods);
            break;
        case NODE_TEST:
            lower_block(l, node->test_stmt.body);
            return_arrays_in_tuples(l, &node->test_stmt.body, NULL);
            break;
        default:
            break;
        }
    }
}

void lower_program(ParserContext *ctx, ASTNode *root)
{
    Lowering l = {0};
    l.ctx = ctx;
    lower_declarations(&l, root);
    // The instances of generic functions, and of generic impls with their methods.
    lower_declarations(&l, ctx->instantiated_funcs);
    lower_declarations(&l, ctx->instantiated_structs);
}

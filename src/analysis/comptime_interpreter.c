// SPDX-License-Identifier: MIT
#include "comptime_interpreter.h"
#include "const_fold.h"
#include "../diagnostics/diagnostics.h"
#include <string.h>
#include <stdlib.h>
#include <stdio.h>

// Max comptime execution steps
#define MAX_STEPS 1000000
// Max recursion depth for @comptime fn calls
#define MAX_RECURSION 64
// Max yield buffer
#define MAX_YIELD (1024 * 1024)
// Max memory the values of a comptime block take (with the blocks the code it yields holds): the
// arena keeps every allocation until the end, so it is what they add up to
#define MAX_MEMORY (64 * 1024 * 1024)

// Tagged value type
typedef enum
{
    VAL_NULL,
    VAL_INT,
    VAL_BOOL,
    VAL_STRING,
    VAL_ARRAY
} CValType;

typedef struct CValue
{
    CValType kind;
    union
    {
        int64_t i;
        int b;
        char *s;
        struct
        {
            struct CValue *data;
            size_t len;
        } arr;
    } as;
} CValue;

static const CValue val_null = {VAL_NULL, {0}};

// Scope entry
typedef struct CScope
{
    char *name;
    CValue value;
    struct CScope *next;
} CScope;

// How control leaves the statement being run: to the next one, or out of the bodies around it up
// to the loop a `break` or `continue` names, or out of the function a `return` ends.
typedef enum
{
    FLOW_NEXT,
    FLOW_BREAK,
    FLOW_CONTINUE,
    FLOW_RETURN
} CFlow;

// Interpreter state
typedef struct
{
    ParserContext *pctx;
    CScope *scope;
    char *yield_buf;
    size_t yield_cap;
    size_t yield_len;
    const char *source_file;
    int step_count;
    size_t memory; ///< What the values have taken, up to MAX_MEMORY.
    Token at;      ///< The statement being run, where a limit is reported.
    int rec_depth;
    int error_happened;
    CFlow flow;
    const char *flow_label; ///< The label of the loop a `break` or `continue` names; NULL for the
                            ///< innermost one.
    CValue return_value;    ///< The value of the `return` leaving the function.
} CInterp;

static void val_free(CValue *v);

static CScope *scope_push(CScope *head, const char *name, CValue val)
{
    CScope *e = xmalloc(sizeof(CScope));
    e->name = xstrdup(name);
    e->value = val;
    e->next = head;
    return e;
}

static void scope_pop(CScope **head)
{
    if (!*head)
    {
        return;
    }
    CScope *tmp = *head;
    *head = (*head)->next;
    val_free(&tmp->value);
    zfree(tmp->name);
    zfree(tmp);
}

// Pops the variables declared since the scope was `mark`.
static void scope_pop_to(CScope **head, CScope *mark)
{
    while (*head && *head != mark)
    {
        scope_pop(head);
    }
}

static void scope_pop_all(CScope **head)
{
    while (*head)
    {
        scope_pop(head);
    }
}

static CValue *scope_find(CScope *head, const char *name)
{
    for (CScope *e = head; e; e = e->next)
    {
        if (strcmp(e->name, name) == 0)
        {
            return &e->value;
        }
    }
    return NULL;
}

// Counts `bytes` more against the memory of the block; 0, with the error, when they do not fit.
static int take_memory(CInterp *ci, size_t bytes)
{
    if (bytes > MAX_MEMORY - ci->memory)
    {
        if (!ci->error_happened)
        {
            zerror_at(ci->at, "comptime: memory limit exceeded (%d MiB)", MAX_MEMORY >> 20);
        }
        ci->error_happened = 1;
        return 0;
    }
    ci->memory += bytes;
    return 1;
}

static CValue val_string(CInterp *ci, const char *s)
{
    s = s ? s : "";
    if (!take_memory(ci, strlen(s) + 1))
    {
        return val_null;
    }
    CValue v = {VAL_STRING, {0}};
    v.as.s = xstrdup(s);
    return v;
}

// The value of a string literal: its characters (string_literal_text).
static CValue string_literal_value(CInterp *ci, ASTNode *node)
{
    char *text = string_literal_text(node);
    if (!take_memory(ci, strlen(text) + 1))
    {
        return val_null;
    }
    CValue v = {VAL_STRING, {0}};
    v.as.s = text;
    return v;
}

static void val_free(CValue *v)
{
    if (!v)
    {
        return;
    }
    if (v->kind == VAL_STRING)
    {
        zfree(v->as.s);
        v->as.s = NULL;
    }
    else if (v->kind == VAL_ARRAY)
    {
        for (size_t k = 0; k < v->as.arr.len; k++)
        {
            val_free(&v->as.arr.data[k]);
        }
        zfree(v->as.arr.data);
        v->as.arr.data = NULL;
        v->as.arr.len = 0;
    }
}

// Deep copy a CValue so that assigning or reading an array element does not
// alias the storage of another value. Scalars copy by value; strings and
// arrays allocate fresh storage.
static CValue val_new_array(CInterp *ci, size_t len)
{
    if (!take_memory(ci, len > MAX_MEMORY / sizeof(CValue) ? MAX_MEMORY + (size_t)1
                                                           : (len ? len : 1) * sizeof(CValue)))
    {
        return val_null;
    }
    CValue v = {VAL_ARRAY, {0}};
    v.as.arr.len = len;
    v.as.arr.data = xcalloc(len ? len : 1, sizeof(CValue));
    return v;
}

static CValue val_deep_copy(CInterp *ci, const CValue *v)
{
    if (!v)
    {
        return val_null;
    }
    if (v->kind == VAL_STRING)
    {
        return val_string(ci, v->as.s);
    }
    if (v->kind == VAL_ARRAY)
    {
        CValue out = val_new_array(ci, v->as.arr.len);
        for (size_t k = 0; k < v->as.arr.len && !ci->error_happened; k++)
        {
            out.as.arr.data[k] = val_deep_copy(ci, &v->as.arr.data[k]);
        }
        return out;
    }
    return *v;
}

static void yield_append(CInterp *ci, const char *s)
{
    if (!s)
    {
        return;
    }
    size_t len = strlen(s);
    if (ci->yield_len + len + 1 > ci->yield_cap)
    {
        size_t new_cap = ci->yield_cap ? ci->yield_cap * 2 : 4096;
        while (ci->yield_len + len + 1 > new_cap)
        {
            new_cap *= 2;
        }
        if (new_cap > MAX_YIELD)
        {
            zerror_at(TOKEN_UNKNOWN, "comptime yield buffer exceeded max size (1 MiB)");
            ci->error_happened = 1;
            return;
        }
        if (!take_memory(ci, new_cap - ci->yield_cap))
        {
            return;
        }
        ci->yield_buf = xrealloc(ci->yield_buf, new_cap);
        ci->yield_cap = new_cap;
    }
    memcpy(ci->yield_buf + ci->yield_len, s, (size_t)(len));
    ci->yield_len += len;
    ci->yield_buf[ci->yield_len] = 0;
}

// Forward declarations
static CValue eval_expr(CInterp *ci, ASTNode *node);
static void exec_stmt(CInterp *ci, ASTNode *node);
static void exec_body(CInterp *ci, ASTNode *body);
static void exec_assign_index(CInterp *ci, ASTNode *node);
static CValue call_builtin(CInterp *ci, const char *name, ASTNode *args);
static CValue call_comptime_fn(CInterp *ci, ASTNode *fn_node, ASTNode *args);

static CValue eval_literal(CInterp *ci, ASTNode *node)
{
    (void)ci;
    CValue v = {VAL_NULL, {0}};
    switch (node->literal.kind)
    {
    case LITERAL_INT:
        v.kind = VAL_INT;
        v.as.i = (int64_t)node->literal.int_val;
        break;
    case LITERAL_FLOAT:
        v.kind = VAL_INT;
        v.as.i = (int64_t)node->literal.float_val;
        break;
    case LITERAL_STRING:
    case LITERAL_RAW_STRING:
        v = string_literal_value(ci, node);
        break;
    case LITERAL_CHAR:
        v.kind = VAL_INT;
        v.as.i = (int64_t)node->literal.int_val;
        break;
    case LITERAL_BOOL:
        v.kind = VAL_BOOL;
        v.as.b = node->literal.int_val != 0;
        break;
    default:
        v = val_null;
        break;
    }
    return v;
}

static CValue eval_var(CInterp *ci, ASTNode *node)
{
    const char *name = node->var_ref.name;
    if (!name)
    {
        return val_null;
    }

    // Builtin variables
    if (strcmp(name, "__COMPTIME_TARGET__") == 0)
    {
        return val_string(ci, z_get_system_name());
    }
    if (strcmp(name, "__COMPTIME_FILE__") == 0)
    {
        return val_string(ci, ci->source_file ? ci->source_file : "");
    }

    CValue *found = scope_find(ci->scope, name);
    if (!found)
    {
        zerror_at(node->token, "comptime: undefined variable '%s'", name);
        ci->error_happened = 1;
        return val_null;
    }
    CValue v;
    if (found->kind == VAL_STRING)
    {
        v = val_string(ci, found->as.s);
    }
    else if (found->kind == VAL_ARRAY)
    {
        // Deep copy so reads never alias the scope's array storage.
        v = val_deep_copy(ci, found);
    }
    else
    {
        memcpy(&v, found, sizeof(CValue));
    }
    return v;
}

static int64_t eval_int(CInterp *ci, ASTNode *node)
{
    CValue v = eval_expr(ci, node);
    if (ci->error_happened)
    {
        return 0;
    }
    if (v.kind != VAL_INT)
    {
        zerror_at(node->token, "comptime: expected integer expression");
        ci->error_happened = 1;
        val_free(&v);
        return 0;
    }
    int64_t r = v.as.i;
    val_free(&v);
    return r;
}

static CValue eval_binary(CInterp *ci, ASTNode *node)
{
    CValue left = eval_expr(ci, node->binary.left);
    if (ci->error_happened)
    {
        return val_null;
    }

    OperatorKind kind = node->binary.op;
    if (kind == OP_NONE)
    {
        val_free(&left);
        return val_null;
    }
    const char *op = operator_spelling(kind);
    OperatorClass op_class = operator_class(kind);

    // Handle string concat with +
    if (left.kind == VAL_STRING && kind == OP_ADD)
    {
        CValue right = eval_expr(ci, node->binary.right);
        if (ci->error_happened)
        {
            val_free(&left);
            val_free(&right);
            return val_null;
        }
        if (right.kind != VAL_STRING)
        {
            zerror_at(node->token, "comptime: cannot concatenate string with non-string");
            ci->error_happened = 1;
            val_free(&left);
            val_free(&right);
            return val_null;
        }
        size_t sz = strlen(left.as.s) + strlen(right.as.s) + 1;
        if (!take_memory(ci, sz))
        {
            val_free(&left);
            val_free(&right);
            return val_null;
        }
        char *buf = xmalloc(sz);
        snprintf(buf, sz, "%s%s", left.as.s, right.as.s);
        val_free(&left);
        val_free(&right);
        CValue r = {VAL_STRING, {0}};
        r.as.s = buf;
        return r;
    }

    CValue right = eval_expr(ci, node->binary.right);
    if (ci->error_happened)
    {
        val_free(&left);
        val_free(&right);
        return val_null;
    }

    // Logical operators work on bools; arithmetic/comparison on ints
    if (op_class == OPERATOR_LOGICAL)
    {
        int a = 0, b = 0;
        if (left.kind == VAL_BOOL)
        {
            a = left.as.b;
        }
        else if (left.kind == VAL_INT)
        {
            a = left.as.i != 0;
        }
        if (right.kind == VAL_BOOL)
        {
            b = right.as.b;
        }
        else if (right.kind == VAL_INT)
        {
            b = right.as.i != 0;
        }
        val_free(&left);
        val_free(&right);
        CValue r = {VAL_BOOL, {.b = (kind == OP_AND) ? (a && b) : (a || b)}};
        return r;
    }

    if (left.kind != VAL_INT)
    {
        zerror_at(node->token, "comptime: operator '%s' requires integer operands", op);
        ci->error_happened = 1;
        val_free(&left);
        val_free(&right);
        return val_null;
    }
    if (right.kind != VAL_INT)
    {
        zerror_at(node->token, "comptime: operator '%s' requires integer operands", op);
        ci->error_happened = 1;
        val_free(&left);
        val_free(&right);
        return val_null;
    }

    long long folded = 0;
    FoldResult result =
        fold_int_binary(kind, (long long)left.as.i, (long long)right.as.i, 0, &folded);
    CValue r = {VAL_INT, {0}};
    switch (result)
    {
    case FOLD_OK:
        if (op_class == OPERATOR_COMPARISON)
        {
            r.kind = VAL_BOOL;
            r.as.b = folded != 0;
        }
        else
        {
            r.as.i = (int64_t)folded;
        }
        break;
    case FOLD_DIVISION_BY_ZERO:
        zerror_at(node->token,
                  kind == OP_DIV ? "comptime: division by zero" : "comptime: modulo by zero");
        ci->error_happened = 1;
        break;
    case FOLD_OVERFLOW:
        zerror_at(node->token, "comptime: integer overflow in '%s'", op);
        ci->error_happened = 1;
        break;
    case FOLD_SHIFT_RANGE:
        zerror_at(node->token, "comptime: shift amount out of range (0 to 63)");
        ci->error_happened = 1;
        break;
    case FOLD_UNSUPPORTED:
    default:
        zerror_at(node->token, "comptime: unsupported binary operator '%s'", op);
        ci->error_happened = 1;
        break;
    }
    val_free(&left);
    val_free(&right);
    return ci->error_happened ? val_null : r;
}

static CValue eval_unary(CInterp *ci, ASTNode *node)
{
    OperatorKind kind = node->unary.op;
    if (kind == OP_NONE)
    {
        return val_null;
    }
    if (kind == OP_NOT)
    {
        CValue v = eval_expr(ci, node->unary.operand);
        if (ci->error_happened)
        {
            return val_null;
        }
        if (v.kind == VAL_INT)
        {
            v.as.b = !v.as.i;
            v.kind = VAL_BOOL;
        }
        else if (v.kind == VAL_BOOL)
        {
            v.as.b = !v.as.b;
        }
        return v;
    }

    // The other unary operators are integer operators: fold_int_unary computes them, as constant
    // folding does, and says which ones it knows.
    CValue v = eval_expr(ci, node->unary.operand);
    if (ci->error_happened)
    {
        val_free(&v);
        return val_null;
    }
    const char *op = operator_spelling(kind);
    if (v.kind != VAL_INT)
    {
        zerror_at(node->token, "comptime: operator '%s' requires an integer operand", op);
        ci->error_happened = 1;
        val_free(&v);
        return val_null;
    }
    long long folded = 0;
    if (fold_int_unary(kind, (long long)v.as.i, &folded) != FOLD_OK)
    {
        zerror_at(node->token, "comptime: unsupported unary operator '%s'", op);
        ci->error_happened = 1;
        return val_null;
    }
    v.as.i = (int64_t)folded;
    return v;
}

static CValue eval_call(CInterp *ci, ASTNode *node)
{
    const char *name = NULL;
    if (node->call.callee && node->call.callee->kind == NODE_EXPR_VAR)
    {
        name = node->call.callee->var_ref.name;
    }
    if (!name)
    {
        zerror_at(node->token, "comptime: cannot call indirect expressions");
        ci->error_happened = 1;
        return val_null;
    }

    // Try builtins first
    if (strcmp(name, "yield") == 0 || strcmp(name, "code") == 0 ||
        strcmp(name, "compile_error") == 0 || strcmp(name, "compile_warn") == 0)
    {
        return call_builtin(ci, name, node->call.args);
    }

    // A @comptime function
    FuncSig *sig = find_func(ci->pctx, name);
    if (sig && sig->decl && sig->decl->kind == NODE_FUNCTION && sig->decl->func.is_comptime)
    {
        return call_comptime_fn(ci, sig->decl, node->call.args);
    }

    zerror_at(node->token, "comptime: undefined function '%s'", name);
    ci->error_happened = 1;
    return val_null;
}

static CValue call_builtin(CInterp *ci, const char *name, ASTNode *args)
{
    // Evaluate first argument
    CValue arg = {VAL_NULL, {0}};
    if (args && args->type_info && args->type_info->kind == TYPE_STRING)
    {
        // For string-typed args, we need the compile-time value
        if (args->kind == NODE_EXPR_LITERAL || args->kind == NODE_EXPR_VAR)
        {
            arg = eval_expr(ci, args);
        }
        else if (args->kind == NODE_EXPR_BINARY && args->binary.op == OP_ADD)
        {
            arg = eval_expr(ci, args); // string concat
        }
        else if (args->kind == NODE_EXPR_CALL)
        {
            arg = eval_expr(ci, args); // function return value
        }
        else
        {
            zerror_at(args->token, "comptime: argument to '%s' must be a compile-time constant",
                      name);
            ci->error_happened = 1;
            return val_null;
        }
    }
    else if (args)
    {
        arg = eval_expr(ci, args);
    }

    if (ci->error_happened)
    {
        val_free(&arg);
        return val_null;
    }

    if (strcmp(name, "yield") == 0 || strcmp(name, "code") == 0)
    {
        char int_buf[32];
        const char *s = "";
        if (arg.kind == VAL_STRING)
        {
            s = arg.as.s ? arg.as.s : "";
        }
        else if (arg.kind == VAL_INT)
        {
            snprintf(int_buf, sizeof(int_buf), "%lld", (long long)arg.as.i);
            s = int_buf;
        }
        yield_append(ci, s);
        val_free(&arg);
        return val_null;
    }

    if (strcmp(name, "compile_error") == 0)
    {
        const char *msg = (arg.kind == VAL_STRING && arg.as.s) ? arg.as.s : "comptime error";
        zerror_at(TOKEN_UNKNOWN, "comptime error: %s", msg);
        ci->error_happened = 1;
        val_free(&arg);
        return val_null;
    }

    if (strcmp(name, "compile_warn") == 0)
    {
        const char *msg = (arg.kind == VAL_STRING && arg.as.s) ? arg.as.s : "comptime warning";
        fprintf(stderr, "comptime warning: %s\n", msg);
        val_free(&arg);
        return val_null;
    }

    val_free(&arg);
    return val_null;
}

static CValue call_comptime_fn(CInterp *ci, ASTNode *fn_node, ASTNode *args)
{
    if (ci->rec_depth >= MAX_RECURSION)
    {
        zerror_at(fn_node->token, "comptime: recursion depth limit exceeded");
        ci->error_happened = 1;
        return val_null;
    }

    // Save scope
    CScope *saved_scope = ci->scope;
    ci->scope = NULL;
    ci->rec_depth++;

    // Bind args to params
    ASTNode *arg = args;
    for (int i = 0; i < fn_node->func.count && arg; i++, arg = arg->next)
    {
        CValue val = eval_expr(ci, arg);
        if (ci->error_happened)
        {
            break;
        }
        if (fn_node->func.param_names && fn_node->func.param_names[i])
        {
            ci->scope = scope_push(ci->scope, fn_node->func.param_names[i], val);
        }
        else
        {
            val_free(&val);
        }
    }

    // Execute body, up to its end or a `return` anywhere in it
    if (!ci->error_happened && fn_node->func.body)
    {
        exec_body(ci, fn_node->func.body);
    }
    CValue ret = val_null;
    if (ci->flow == FLOW_RETURN && !ci->error_happened)
    {
        ret = ci->return_value;
    }
    ci->return_value = val_null;
    ci->flow = FLOW_NEXT;
    ci->flow_label = NULL;

    scope_pop_all(&ci->scope);
    ci->scope = saved_scope;
    ci->rec_depth--;
    return ret;
}

static CValue eval_index(CInterp *ci, ASTNode *node)
{
    int64_t idx = eval_int(ci, node->index.index);
    if (ci->error_happened)
    {
        return val_null;
    }
    // An array variable is read where it is; only another expression is evaluated to a copy.
    CValue copy = val_null;
    CValue *arr = node->index.array && node->index.array->kind == NODE_EXPR_VAR &&
                          node->index.array->var_ref.name
                      ? scope_find(ci->scope, node->index.array->var_ref.name)
                      : NULL;
    if (!arr)
    {
        copy = eval_expr(ci, node->index.array);
        if (ci->error_happened)
        {
            val_free(&copy);
            return val_null;
        }
        arr = &copy;
    }
    if (arr->kind != VAL_ARRAY)
    {
        val_free(&copy);
        zerror_at(node->token, "comptime: cannot index a non-array value");
        ci->error_happened = 1;
        return val_null;
    }
    if (idx < 0 || (uint64_t)idx >= arr->as.arr.len)
    {
        zerror_at(node->token, "comptime: array index %lld out of bounds (length %zu)",
                  (long long)idx, arr->as.arr.len);
        ci->error_happened = 1;
        val_free(&copy);
        return val_null;
    }
    CValue elem = val_deep_copy(ci, &arr->as.arr.data[idx]);
    val_free(&copy);
    return elem;
}

static CValue eval_expr(CInterp *ci, ASTNode *node)
{
    if (ci->step_count++ > MAX_STEPS)
    {
        zerror_at(node ? node->token : TOKEN_UNKNOWN,
                  "comptime: step limit exceeded (possible infinite loop)");
        ci->error_happened = 1;
        return val_null;
    }
    if (!node || ci->error_happened)
    {
        return val_null;
    }

    switch (node->kind)
    {
    case NODE_EXPR_LITERAL:
        return eval_literal(ci, node);
    case NODE_EXPR_VAR:
        return eval_var(ci, node);
    case NODE_EXPR_BINARY:
        return eval_binary(ci, node);
    case NODE_EXPR_UNARY:
        return eval_unary(ci, node);
    case NODE_EXPR_CALL:
        return eval_call(ci, node);
    case NODE_EXPR_INDEX:
        return eval_index(ci, node);
    case NODE_EXPR_CAST:
        // Casts are transparent in the comptime value model.
        return eval_expr(ci, node->cast.expr);
    case NODE_IMPLICIT_CONVERSION:
        // So are the typechecker's implicit conversions (a @comptime fn is also checked).
        return eval_expr(ci, node->conversion.expr);
    case NODE_EXPR_MEMBER:
        // Simple member access not supported yet
        zerror_at(node->token, "comptime: member access not supported yet");
        ci->error_happened = 1;
        return val_null;
    default:
        zerror_at(node->token, "comptime: unsupported expression type %d", (int)node->kind);
        ci->error_happened = 1;
        return val_null;
    }
}

static void exec_let(CInterp *ci, ASTNode *node)
{
    const char *name = node->var_decl.name;
    if (!name)
    {
        return;
    }
    CValue val = val_null;
    if (node->var_decl.init_expr)
    {
        val = eval_expr(ci, node->var_decl.init_expr);
        if (ci->error_happened)
        {
            return;
        }
    }
    else if (node->var_decl.type_info && node->var_decl.type_info->kind == TYPE_ARRAY &&
             node->var_decl.type_info->array_size > 0)
    {
        // Materialize a zero-initialized fixed-size array (e.g. let fib: long[20];)
        val = val_new_array(ci, (size_t)node->var_decl.type_info->array_size);
    }
    ci->scope = scope_push(ci->scope, name, val);
}

static void exec_assign(CInterp *ci, ASTNode *node)
{
    if (!node->binary.left)
    {
        zerror_at(node->token, "comptime: assignment target must be a variable");
        ci->error_happened = 1;
        return;
    }
    if (node->binary.left->kind == NODE_EXPR_INDEX)
    {
        exec_assign_index(ci, node);
        return;
    }
    if (node->binary.left->kind != NODE_EXPR_VAR)
    {
        zerror_at(node->token, "comptime: assignment target must be a variable");
        ci->error_happened = 1;
        return;
    }
    const char *name = node->binary.left->var_ref.name;
    CValue *existing = scope_find(ci->scope, name);
    if (!existing)
    {
        zerror_at(node->token, "comptime: undefined variable '%s'", name);
        ci->error_happened = 1;
        return;
    }
    CValue new_val = eval_expr(ci, node->binary.right);
    if (ci->error_happened)
    {
        return;
    }
    val_free(existing);
    *existing = new_val;
}

// Assign to an array element (left side of '=' is a NODE_EXPR_INDEX).
// Writes directly into the scope's array storage so the mutation persists.
static void exec_assign_index(CInterp *ci, ASTNode *node)
{
    ASTNode *lhs = node->binary.left;
    if (!lhs->index.array || lhs->index.array->kind != NODE_EXPR_VAR)
    {
        zerror_at(node->token, "comptime: can only assign to an element of an array variable");
        ci->error_happened = 1;
        return;
    }
    const char *name = lhs->index.array->var_ref.name;
    CValue *existing = scope_find(ci->scope, name);
    if (!existing)
    {
        zerror_at(node->token, "comptime: undefined variable '%s'", name);
        ci->error_happened = 1;
        return;
    }
    if (existing->kind != VAL_ARRAY)
    {
        zerror_at(node->token, "comptime: cannot index a non-array value");
        ci->error_happened = 1;
        return;
    }
    int64_t idx = eval_int(ci, lhs->index.index);
    if (ci->error_happened)
    {
        return;
    }
    if (idx < 0 || (uint64_t)idx >= existing->as.arr.len)
    {
        zerror_at(node->token, "comptime: array index %lld out of bounds (length %zu)",
                  (long long)idx, existing->as.arr.len);
        ci->error_happened = 1;
        return;
    }
    CValue new_val = eval_expr(ci, node->binary.right);
    if (ci->error_happened)
    {
        return;
    }
    CValue *slot = existing->as.arr.data + idx;
    val_free(slot);
    *slot = new_val;
}

// Whether the statements being run must stop: an error, or a `break`, `continue` or `return` on
// its way out.
static int stops(CInterp *ci)
{
    return ci->error_happened || ci->flow != FLOW_NEXT;
}

// The statements of a body (a block, or one statement), in a scope of their own: the variables it
// declares end with it.
static void exec_body(CInterp *ci, ASTNode *body)
{
    CScope *mark = ci->scope;
    if (body && body->kind == NODE_BLOCK)
    {
        for (ASTNode *s = body->block.statements; s && !stops(ci); s = s->next)
        {
            exec_stmt(ci, s);
        }
    }
    else
    {
        exec_stmt(ci, body);
    }
    scope_pop_to(&ci->scope, mark);
}

// After a run of the body of the loop labelled `label` (NULL without one): whether the loop ends.
// A `break` or `continue` of this loop (without a label, or with its label) stops here; another
// one, a `return` or an error goes on out.
static int loop_ends(CInterp *ci, const char *label)
{
    if (ci->error_happened)
    {
        return 1;
    }
    if ((ci->flow == FLOW_BREAK || ci->flow == FLOW_CONTINUE) &&
        (!ci->flow_label || (label && strcmp(ci->flow_label, label) == 0)))
    {
        int ends = ci->flow == FLOW_BREAK;
        ci->flow = FLOW_NEXT;
        ci->flow_label = NULL;
        return ends;
    }
    return ci->flow != FLOW_NEXT;
}

static void exec_if(CInterp *ci, ASTNode *node)
{
    CValue cond = eval_expr(ci, node->if_stmt.condition);
    if (ci->error_happened)
    {
        val_free(&cond);
        return;
    }
    int truthy = (cond.kind == VAL_INT && cond.as.i) || (cond.kind == VAL_BOOL && cond.as.b);
    val_free(&cond);
    if (truthy)
    {
        exec_body(ci, node->if_stmt.then_body);
    }
    else if (node->if_stmt.else_body)
    {
        exec_body(ci, node->if_stmt.else_body);
    }
}

static void exec_stmt(CInterp *ci, ASTNode *node)
{
    if (!node || ci->error_happened)
    {
        return;
    }
    if (ci->step_count++ > MAX_STEPS)
    {
        zerror_at(node->token, "comptime: step limit exceeded (possible infinite loop)");
        ci->error_happened = 1;
        return;
    }
    ci->at = node->token;
    switch (node->kind)
    {
    case NODE_ASSERT:
    case NODE_EXPECT:
    {
        CValue cv = eval_expr(ci, node->assert_stmt.condition);
        int truthy = (cv.kind == VAL_INT && cv.as.i) || (cv.kind == VAL_BOOL && cv.as.b);
        val_free(&cv);
        if (!truthy)
        {
            const char *msg =
                node->assert_stmt.message ? node->assert_stmt.message : "comptime assertion failed";
            zerror_at(node->token, "comptime: %s", msg);
            ci->error_happened = 1;
        }
        break;
    }
    case NODE_VAR_DECL:
        exec_let(ci, node);
        break;
    case NODE_EXPR_BINARY:
        if (node->binary.op == OP_ASSIGN)
        {
            exec_assign(ci, node);
        }
        else if (is_assignment_operator(node->binary.op))
        {
            // `x op= y` runs as `x = x op y`.
            ASTNode operation = *node;
            operation.binary.op = operator_info(node->binary.op)->compound;
            ASTNode assignment = *node;
            assignment.binary.op = OP_ASSIGN;
            assignment.binary.right = &operation;
            exec_assign(ci, &assignment);
        }
        else
        {
            eval_expr(ci, node);
        }
        break;
    case NODE_EXPR_CALL:
    case NODE_EXPR_VAR:
    case NODE_EXPR_LITERAL:
    case NODE_EXPR_UNARY:
        eval_expr(ci, node);
        break;
    case NODE_IF:
        exec_if(ci, node);
        break;
    case NODE_BLOCK:
        exec_body(ci, node);
        break;
    case NODE_FOR:
    {
        // for (init; cond; step) body: what `init` declares ends with the loop
        CScope *mark = ci->scope;
        if (node->for_stmt.init)
        {
            exec_stmt(ci, node->for_stmt.init);
        }
        while (!ci->error_happened)
        {
            CValue cv = val_null;
            if (node->for_stmt.condition)
            {
                cv = eval_expr(ci, node->for_stmt.condition);
                int truthy = (cv.kind == VAL_INT && cv.as.i) || (cv.kind == VAL_BOOL && cv.as.b);
                val_free(&cv);
                if (!truthy)
                {
                    break;
                }
            }
            exec_body(ci, node->for_stmt.body);
            if (loop_ends(ci, node->for_stmt.loop_label))
            {
                break;
            }
            if (node->for_stmt.step)
            {
                exec_stmt(ci, node->for_stmt.step);
            }
        }
        scope_pop_to(&ci->scope, mark);
        break;
    }
    case NODE_FOR_RANGE:
    {
        int64_t start = node->for_range.start ? eval_int(ci, node->for_range.start) : 0;
        int64_t end = node->for_range.end ? eval_int(ci, node->for_range.end) : 0;
        int64_t step = node->for_range.step ? eval_int(ci, node->for_range.step) : 1;
        if (ci->error_happened)
        {
            break;
        }
        // As the generated C runs it: up to `end`, or down to it with a negated step, adding the
        // step each time. A next value past what an i64 holds is past the end too.
        int inclusive = node->for_range.is_inclusive;
        int down = for_range_counts_down(node);
        for (int64_t i = start;
             down ? (inclusive ? i >= end : i > end) : (inclusive ? i <= end : i < end);)
        {
            if (ci->step_count++ > MAX_STEPS)
            {
                zerror_at(node->token, "comptime: step limit exceeded in for-range loop");
                ci->error_happened = 1;
                break;
            }
            // The loop variable, in a scope of its own around the body's
            CScope *mark = ci->scope;
            if (node->for_range.var_name)
            {
                CValue iv = {VAL_INT, {.i = i}};
                ci->scope = scope_push(ci->scope, node->for_range.var_name, iv);
            }
            exec_body(ci, node->for_range.body);
            scope_pop_to(&ci->scope, mark);
            if (loop_ends(ci, node->for_range.loop_label))
            {
                break;
            }
            if (step > 0 ? i > INT64_MAX - step : i < INT64_MIN - step)
            {
                break;
            }
            i += step;
        }
        break;
    }
    case NODE_WHILE:
    {
        while (!ci->error_happened)
        {
            CValue cv = eval_expr(ci, node->while_stmt.condition);
            int truthy = (cv.kind == VAL_INT && cv.as.i) || (cv.kind == VAL_BOOL && cv.as.b);
            val_free(&cv);
            if (!truthy)
            {
                break;
            }
            exec_body(ci, node->while_stmt.body);
            if (loop_ends(ci, node->while_stmt.loop_label))
            {
                break;
            }
        }
        break;
    }
    case NODE_LOOP:
    {
        while (!ci->error_happened)
        {
            if (ci->step_count++ > MAX_STEPS)
            {
                break;
            }
            exec_body(ci, node->loop_stmt.body);
            if (loop_ends(ci, node->loop_stmt.loop_label))
            {
                break;
            }
        }
        break;
    }
    case NODE_BREAK:
        ci->flow = FLOW_BREAK;
        ci->flow_label = node->break_stmt.target_label;
        break;
    case NODE_CONTINUE:
        ci->flow = FLOW_CONTINUE;
        ci->flow_label = node->continue_stmt.target_label;
        break;
    case NODE_RETURN:
    {
        CValue value = node->ret.value ? eval_expr(ci, node->ret.value) : val_null;
        if (ci->error_happened)
        {
            val_free(&value);
            break;
        }
        ci->return_value = value;
        ci->flow = FLOW_RETURN;
        break;
    }
    case NODE_FOR_EACH:
        zerror_at(node->token, "comptime: `for ... in` over a collection is not supported; "
                               "use a range (`for i in 0..n`)");
        ci->error_happened = 1;
        break;
    default:
        // Skip unsupported statement types silently (they may be comptime-only constructs)
        break;
    }
}

char *interpret_comptime(ParserContext *ctx, ASTNode *body, const char *source_file)
{
    CInterp ci;
    memset(&ci, 0, sizeof(ci));
    ci.pctx = ctx;
    ci.source_file = source_file;
    ci.yield_buf = NULL;
    ci.yield_cap = 0;
    ci.yield_len = 0;
    // What the block that yielded this one, if any, left of the limits (comptime_steps).
    ci.step_count = ctx->comptime_steps;
    ci.memory = ctx->comptime_memory;

    // Execute body statements; a `return` ends the block
    for (ASTNode *stmt = body; stmt && !stops(&ci); stmt = stmt->next)
    {
        exec_stmt(&ci, stmt);
    }

    // Finalize yield buffer
    char *result = ci.yield_buf ? ci.yield_buf : xstrdup("");

    // Cleanup
    scope_pop_all(&ci.scope);
    ctx->comptime_steps = ci.step_count;
    ctx->comptime_memory = ci.memory;

    if (ci.error_happened)
    {
        if (result != ci.yield_buf)
        {
            zfree(result);
        }
        zfree(ci.yield_buf);
        return NULL;
    }

    return result;
}

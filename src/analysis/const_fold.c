// SPDX-License-Identifier: MIT
#include "../constants.h"
#include "analysis/const_fold.h"
#include "../parser/parser.h"
#include "../ast/symbols.h"
#include <limits.h>
#include <string.h>
#include <stdio.h>

FoldResult fold_int_binary(OperatorKind op, long long left, long long right, int is_unsigned,
                           long long *out)
{
    unsigned long long uleft = (unsigned long long)left;
    unsigned long long uright = (unsigned long long)right;
    // +, -, * and << work on the unsigned bits: a signed overflow is undefined
    // in C, an unsigned one wraps around.
    switch (op)
    {
    case OP_ADD:
        *out = (long long)((unsigned long long)left + (unsigned long long)right);
        return FOLD_OK;
    case OP_SUB:
        *out = (long long)((unsigned long long)left - (unsigned long long)right);
        return FOLD_OK;
    case OP_MUL:
        *out = (long long)((unsigned long long)left * (unsigned long long)right);
        return FOLD_OK;
    case OP_DIV:
    case OP_MOD:
        if (right == 0)
        {
            return FOLD_DIVISION_BY_ZERO;
        }
        if (is_unsigned)
        {
            *out = (long long)(op == OP_DIV ? uleft / uright : uleft % uright);
            return FOLD_OK;
        }
        if (left == LLONG_MIN && right == -1)
        {
            return FOLD_OVERFLOW;
        }
        *out = op == OP_DIV ? left / right : left % right;
        return FOLD_OK;
    case OP_SHL:
    case OP_SHR:
        if (right < 0 || right >= 64)
        {
            return FOLD_SHIFT_RANGE;
        }
        // An unsigned value shifts in zeros; a signed one, its sign.
        *out = op == OP_SHL  ? (long long)(uleft << right)
               : is_unsigned ? (long long)(uleft >> right)
                             : left >> right;
        return FOLD_OK;
    case OP_BIT_AND:
        *out = left & right;
        return FOLD_OK;
    case OP_BIT_OR:
        *out = left | right;
        return FOLD_OK;
    case OP_BIT_XOR:
        *out = left ^ right;
        return FOLD_OK;
    case OP_EQ:
        *out = (left == right);
        return FOLD_OK;
    case OP_NE:
        *out = (left != right);
        return FOLD_OK;
    case OP_LT:
        *out = is_unsigned ? (uleft < uright) : (left < right);
        return FOLD_OK;
    case OP_GT:
        *out = is_unsigned ? (uleft > uright) : (left > right);
        return FOLD_OK;
    case OP_LE:
        *out = is_unsigned ? (uleft <= uright) : (left <= right);
        return FOLD_OK;
    case OP_GE:
        *out = is_unsigned ? (uleft >= uright) : (left >= right);
        return FOLD_OK;
    case OP_AND:
        *out = (left && right);
        return FOLD_OK;
    case OP_OR:
        *out = (left || right);
        return FOLD_OK;
    default:
        return FOLD_UNSUPPORTED;
    }
}

// Whether C computes the binary operation `node` on unsigned operands: an operand of an unsigned
// type at least as wide as an int (a narrower one is promoted to int, which is signed), the left
// one alone for a shift.
static int unsigned_operation(ASTNode *node)
{
    ASTNode *operands[] = {node->binary.left, node->binary.right};
    int count = (node->binary.op == OP_SHL || node->binary.op == OP_SHR) ? 1 : 2;
    for (int i = 0; i < count; i++)
    {
        Type *t = operands[i] ? resolve_alias(operands[i]->type_info) : NULL;
        if (t && is_unsigned_type(t) && integer_type_width(t) >= 32)
        {
            return 1;
        }
    }
    return 0;
}

FoldResult fold_int_unary(OperatorKind op, long long operand, long long *out)
{
    switch (op)
    {
    case OP_NEG:
        *out = (long long)(0ULL - (unsigned long long)operand); // -LLONG_MIN overflows
        return FOLD_OK;
    case OP_PLUS:
        *out = +operand;
        return FOLD_OK;
    case OP_BIT_NOT:
        *out = ~operand;
        return FOLD_OK;
    case OP_NOT:
        *out = !operand;
        return FOLD_OK;
    default:
        return FOLD_UNSUPPORTED;
    }
}

int eval_const_int_expr(ASTNode *node, ParserContext *ctx, long long *out_val)
{
    if (!node)
    {
        return 0;
    }

    switch (node->kind)
    {
    case NODE_IMPLICIT_CONVERSION:
        // The value of the expression converted: whether it fits its new type is the caller's
        // question (check_integer_conversion).
        return eval_const_int_expr(node->conversion.expr, ctx, out_val);

    case NODE_EXPR_LITERAL:
        if (node->literal.kind == LITERAL_INT || node->literal.kind == LITERAL_BOOL)
        {
            *out_val = (long long int)(node->literal.int_val);
            return 1;
        }
        return 0;

    case NODE_EXPR_VAR:
    {
        ZenSymbol *sym = find_symbol_entry(ctx, node->var_ref.name);
        if (sym)
        {
            // A variable or parameter is not a constant. If an enum variant has the same name,
            // the variable hides it: the expression does not take the variant's value.
            if (!sym->is_const_value)
            {
                return 0;
            }
            sym->is_used = 1;
            *out_val = sym->const_int_val;
            return 1;
        }
        // Check for enum variants
        TypeMember *variant = &node->var_ref.variant;
        EnumVariantReg *ev =
            variant->member
                ? find_enum_variant_of(ctx, type_def_name(variant->owner), variant->member)
                : find_enum_variant(ctx, node->var_ref.name);
        if (ev && !ev->tag_pending)
        {
            *out_val = (long long)ev->tag_id;
            return 1;
        }
        break;
    }

    case NODE_EXPR_BINARY:
    {
        long long left, right;
        if (!eval_const_int_expr(node->binary.left, ctx, &left))
        {
            return 0;
        }
        if (!eval_const_int_expr(node->binary.right, ctx, &right))
        {
            return 0;
        }

        return fold_int_binary(node->binary.op, left, right, unsigned_operation(node), out_val) ==
               FOLD_OK;
    }

    case NODE_EXPR_UNARY:
    {
        long long operand;
        if (!eval_const_int_expr(node->unary.operand, ctx, &operand))
        {
            return 0;
        }

        return fold_int_unary(node->unary.op, operand, out_val) == FOLD_OK;
    }

    default:
        return 0;
    }
    return 0; // For warning.
}

// Whether the folded value `value` of the constant expression `node`, negative as a long long, is
// a value of 2^63 or more (`0xFFFFFFFFFFFFFFFF`) rather than a negative one (`-5`): a literal is
// never negative (`-5` is a negation), and a constant of an unsigned type keeps its declared type.
// Another expression is read as signed; a literal's own type is not a guide, since it takes the
// type of its context (the `5` of `let x: u32 = -5` is a u32).
int const_int_is_huge(ASTNode *node, long long value)
{
    while (node && node->kind == NODE_IMPLICIT_CONVERSION)
    {
        node = node->conversion.expr;
    }
    if (value >= 0 || !node)
    {
        return 0;
    }
    Type *t = resolve_alias(node->type_info);
    return node->kind == NODE_EXPR_LITERAL ||
           (node->kind == NODE_EXPR_VAR && t && is_unsigned_type(t));
}

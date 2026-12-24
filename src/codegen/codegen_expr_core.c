// SPDX-License-Identifier: MIT
#include "../parser/parser.h"

#include "codegen.h"
#include "zprep.h"
#include "../constants.h"
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../plugins/plugin_manager.h"
#include "ast.h"
#include "zprep_plugin.h"
#include "codegen_internal.h"

// Emit literal expression (int, float, string, char, bool, null)
static void codegen_literal_expr(ParserContext *ctx, ASTNode *node)
{
    if (node->literal.kind == LITERAL_STRING || node->literal.kind == LITERAL_RAW_STRING)
    {
        EMIT(ctx, "\"");
        for (int i = 0; node->literal.string_val[i]; i++)
        {
            char c = node->literal.string_val[i];
            if (node->literal.kind == LITERAL_RAW_STRING)
            {
                if (c == '\\')
                {
                    EMIT(ctx, "\\\\");
                }
                else if (c == '"')
                {
                    EMIT(ctx, "\\\"");
                }
                else if (c == '\n')
                {
                    EMIT(ctx, "\\n");
                }
                else if (c == '\r')
                {
                    EMIT(ctx, "\\r");
                }
                else if (c == '\t')
                {
                    EMIT(ctx, "\\t");
                }
                else
                {
                    EMIT(ctx, "%c", c);
                }
            }
            else
            {
                EMIT(ctx, "%c", c);
            }
        }
        EMIT(ctx, "\"");
    }
    else if (node->literal.kind == LITERAL_CHAR)
    {
        if (node->literal.int_val > 127)
        {
            EMIT(ctx, "%u", (unsigned int)node->literal.int_val);
        }
        else
        {
            EMIT(ctx, "%s", node->literal.string_val);
        }
    }
    else if (node->literal.kind == LITERAL_FLOAT)
    {
        char buf[64];
        // An f32 (`0.1f`) is written as one: without its suffix, C computes in double.
        int is_f32 = node->type_info && node->type_info->kind == TYPE_F32;
        snprintf(buf, sizeof(buf), is_f32 ? "%.9g" : "%.17g", node->literal.float_val);
        if (!strchr(buf, '.') && !strchr(buf, 'e') && !strchr(buf, 'E'))
        {
            strcat(buf, ".0");
        }
        EMIT(ctx, is_f32 ? "%sf" : "%s", buf);
    }
    else if (node->literal.kind == LITERAL_BOOL)
    {
        EMIT(ctx, "%s", node->literal.int_val ? "true" : "false");
    }
    else if (node->literal.kind == LITERAL_NULL)
    {
        // The macro of <stddef.h>, which every preamble (MISRA, freestanding) includes.
        EMIT(ctx, "%s", ctx->config->use_cpp ? "nullptr" : "NULL");
    }
    else // LITERAL_INT
    {
        if (node->literal.int_val > 9223372036854775807ULL)
        {
            EMIT(ctx, "%lluULL", (unsigned long long)node->literal.int_val);
        }
        else
        {
            EMIT(ctx, "%lld", (long long)node->literal.int_val);
        }
    }
}

#if FF_COMPATIBILITY_0_5
// 0.5.1 read `Enum_Variant` as `Enum::Variant`, and `Enum_Variant_Tag` as its tag. Writes
// that C name and returns 1 when `name` is one of them: the part before the first `_` is an
// enum and the rest is one of its variants, or a variant and `_Tag`. Any other name with a
// `_` (`let Color_max`) is its own.
int emit_legacy_variant_name(ParserContext *ctx, const char *name)
{
    const char *underscore = strchr(name, '_');
    if (!underscore || underscore == name || strstr(name, "__"))
    {
        return 0;
    }
    char *enum_name = xstrdup(name);
    enum_name[underscore - name] = 0;
    ASTNode *def = find_struct_def(ctx, enum_name);
    if (!def || def->kind != NODE_ENUM)
    {
        return 0;
    }
    const char *rest = underscore + 1;
    size_t rest_len = strlen(rest);
    for (ASTNode *v = def->enm.variants; v; v = v->next)
    {
        size_t vlen = strlen(v->variant.name);
        if (strncmp(rest, v->variant.name, vlen) == 0 &&
            (rest[vlen] == 0 || (rest_len == vlen + 4 && strcmp(rest + vlen, "_Tag") == 0)))
        {
            emit_mangled_name(ctx, enum_name, rest);
            return 1;
        }
    }
    return 0;
}
#endif

// Emit variable reference expression
static void codegen_var_expr(ParserContext *ctx, ASTNode *node)
{
    if (ctx->cg.current_lambda)
    {
        for (int i = 0; i < ctx->cg.current_lambda->lambda.capture_count; i++)
        {
            if (strcmp(node->var_ref.name, ctx->cg.current_lambda->lambda.captured_vars[i]) == 0)
            {
                if (ctx->cg.current_lambda->lambda.capture_modes &&
                    ctx->cg.current_lambda->lambda.capture_modes[i] == 1)
                {
                    EMIT(ctx, "(*ctx->%s)", c_name(ctx, node->var_ref.name));
                }
                else
                {
                    EMIT(ctx, "ctx->%s", c_name(ctx, node->var_ref.name));
                }
                return;
            }
        }
    }

    const char *name = node->var_ref.name;
    const TypeMember *variant = &node->var_ref.variant;
    const char *enum_c_name =
        variant->member ? link_name_of(ctx, type_def_name(variant->owner)) : NULL;
    if (enum_c_name)
    {
        // A variant of an enum with @link_name: C names it after the enum's C name.
        EMIT(ctx, "%s", mangle_variant_symbol(enum_c_name, variant->member));
    }
#if FF_COMPATIBILITY_0_5
    else if (emit_legacy_variant_name(ctx, name))
    {
        return;
    }
#endif
    else
    {
        // The name the parser resolved: a local, a function, `Type__method`, `Enum__Variant`.
        // The symbol the typechecker resolved the name to (var_ref.symbol): its C name.
        ZenSymbol *sym = node->var_ref.symbol;
        EMIT(ctx, "%s", sym && sym->link_name ? sym->link_name : c_name(ctx, name));
    }

    // A variant of a plain enum is its constant, valid anywhere C wants one (a global's value, a
    // `case`). One of an enum with payloads is a call to its constructor, unless the parent
    // NODE_EXPR_CALL adds the ().
    if (is_plain_enum_variant(ctx, node))
    {
        EMIT(ctx, "_Tag");
    }
    else if (!g_emitting_callee && variant->member &&
             find_enum_variant_of(ctx, type_def_name(variant->owner), variant->member))
    {
        EMIT(ctx, "()");
    }
}

int is_plain_enum_variant(ParserContext *ctx, ASTNode *node)
{
    if (node->kind != NODE_EXPR_VAR || !node->var_ref.variant.member)
    {
        return 0;
    }
    const char *enum_name = type_def_name(node->var_ref.variant.owner);
    return find_enum_variant_of(ctx, enum_name, node->var_ref.variant.member) &&
           is_simple_enum(ctx, enum_name);
}

// Emit lambda expression
static void codegen_lambda_expr(ParserContext *ctx, ASTNode *node)
{
    if (node->lambda.is_bare)
    {
        EMIT(ctx, "%s", lambda_c_name(ctx, node));
        return;
    }

    if (node->lambda.capture_count > 0)
    {
        char *name = lambda_c_name(ctx, node);
        int lid = node->lambda.number; // `_z_ctx_<lid>`: unique in the function it is written in
        if (ctx->config->use_cpp)
        {
            EMIT(ctx,
                 "({ struct %s_Ctx *_z_ctx_%d = (struct %s_Ctx*)malloc(sizeof(struct %s_Ctx));\n",
                 name, lid, name, name);
        }
        else
        {
            EMIT(ctx, "({ struct %s_Ctx *_z_ctx_%d = malloc(sizeof(struct %s_Ctx));\n", name, lid,
                 name);
        }
        for (int i = 0; i < node->lambda.capture_count; i++)
        {
            if (node->lambda.capture_modes && node->lambda.capture_modes[i] == 1)
            {
                int found = 0;
                if (ctx->cg.current_lambda)
                {
                    for (int k = 0; k < ctx->cg.current_lambda->lambda.capture_count; k++)
                    {
                        if (strcmp(node->lambda.captured_vars[i],
                                   ctx->cg.current_lambda->lambda.captured_vars[k]) == 0)
                        {
                            if (ctx->cg.current_lambda->lambda.capture_modes &&
                                ctx->cg.current_lambda->lambda.capture_modes[k] == 1)
                            {
                                const char *cap = c_name(ctx, node->lambda.captured_vars[i]);
                                EMIT(ctx, "_z_ctx_%d->%s = ctx->%s;\n", lid, cap, cap);
                            }
                            else
                            {
                                const char *cap = c_name(ctx, node->lambda.captured_vars[i]);
                                EMIT(ctx, "_z_ctx_%d->%s = &ctx->%s;\n", lid, cap, cap);
                            }
                            found = 1;
                            break;
                        }
                    }
                }
                if (!found)
                {
                    // The context's field has the variable's name; the variable, where the
                    // lambda is written, may have another C name (local_c_name_at).
                    const char *cap = c_name(ctx, node->lambda.captured_vars[i]);
                    const char *outer =
                        local_decl_c_name(ctx, node->token, node->lambda.captured_vars[i]);
                    EMIT(ctx, "_z_ctx_%d->%s = &%s;\n", lid, cap, outer);
                }
            }
            else
            {
                Type *captured = node->lambda.captured_types_info[i];
                const char *cap_name = c_name(ctx, node->lambda.captured_vars[i]);
                int is_array = is_fixed_size_array(captured);
                if (is_array)
                {
                    // An array cannot be assigned in C: copy its bytes.
                    EMIT(ctx, "memcpy(&_z_ctx_%d->%s, &", lid, cap_name);
                }
                else
                {
                    EMIT(ctx, "_z_ctx_%d->%s = ", lid, cap_name);
                }

                // The variable as it is named where the lambda is written: a temporary node, which
                // codegen reads and frees here.
                ASTNode *var_node = ast_create(NODE_EXPR_VAR);
                var_node->var_ref.name =
                    xstrdup(local_decl_flag_name(ctx, node->token, node->lambda.captured_vars[i]));
                var_node->token = node->token;

                // A capture with no type is an `int`, as its context field is.
                var_node->type_info = captured ? captured : type_new(TYPE_C_INT);

                codegen_expression_with_move(ctx, var_node);

                ast_free(var_node);

                if (is_array)
                {
                    EMIT(ctx, ", sizeof(_z_ctx_%d->%s));\n", lid, cap_name);
                }
                else
                {
                    EMIT(ctx, ";\n");
                }

                if (capture_needs_drop(ctx, node, i))
                {
                    EMIT(ctx, "_z_ctx_%d->__z_drop_flag_%s = 1;\n", lid,
                         node->lambda.captured_vars[i]);
                }
            }
        }
        if (ctx->config->use_cpp)
        {
            EMIT(ctx, "z_closure_T _cl = {(void*)%s, _z_ctx_%d, %s_drop}; _cl; })", name, lid,
                 name);
        }
        else
        {
            EMIT(ctx, "(z_closure_T){.func = %s, .ctx = _z_ctx_%d, .drop = %s_drop}; })", name, lid,
                 name);
        }
    }
    else
    {
        if (ctx->config->use_cpp)
        {
            EMIT(ctx, "(z_closure_T){ (void*)%s, NULL, NULL }", lambda_c_name(ctx, node));
        }
        else
        {
            EMIT(ctx, "((z_closure_T){.func = (void*)%s, .ctx = NULL, .drop = NULL})",
                 lambda_c_name(ctx, node));
        }
    }
}

void handle_expr_match(ParserContext *ctx, ASTNode *node)
{
    codegen_match_internal(ctx, node, 1);
}

void handle_expr_var(ParserContext *ctx, ASTNode *node)
{
    codegen_var_expr(ctx, node);
}

void handle_lambda(ParserContext *ctx, ASTNode *node)
{
    codegen_lambda_expr(ctx, node);
}

void handle_expr_literal(ParserContext *ctx, ASTNode *node)
{
    codegen_literal_expr(ctx, node);
}

void emit_raw_with_captures(ParserContext *ctx, const char *content)
{
    // The emitter writes a pending indentation even for an empty string, which would leave
    // spaces on an otherwise empty line: emit nothing for nothing.
    if (!ctx->cg.current_lambda)
    {
        if (*content)
        {
            EMIT(ctx, "%s", content);
        }
        return;
    }

    Lexer l;
    lexer_init(&l, content, ctx->config, ctx->current_filename);
    Token t;
    int last_pos = 0;
    while ((t = lexer_next(&l)).kind != TOK_EOF)
    {
        int current_tok_start = (int)(t.start - content);
        for (int i = last_pos; i < current_tok_start; i++)
        {
            EMIT(ctx, "%c", content[i]);
        }

        if (t.kind == TOK_IDENT)
        {
            char *name = token_strdup(t);
            int captured = -1;
            if (ctx->cg.current_lambda->lambda.captured_vars)
            {
                for (int i = 0; i < ctx->cg.current_lambda->lambda.capture_count; i++)
                {
                    if (strcmp(name, ctx->cg.current_lambda->lambda.captured_vars[i]) == 0)
                    {
                        captured = i;
                        break;
                    }
                }
            }

            if (captured != -1)
            {
                if (ctx->cg.current_lambda->lambda.capture_modes &&
                    ctx->cg.current_lambda->lambda.capture_modes[captured] == 1)
                {
                    EMIT(ctx, "(*ctx->%s)", name);
                }
                else
                {
                    EMIT(ctx, "ctx->%s", name);
                }
            }
            else
            {
                EMIT(ctx, "%.*s", (int)(t.len), t.start);
            }
            zfree(name);
        }
        else
        {
            EMIT(ctx, "%.*s", (int)(t.len), t.start);
        }
        last_pos = current_tok_start + (int)(t.len);
    }
    if (content[last_pos])
    {
        EMIT(ctx, "%s", content + last_pos);
    }
}

void handle_raw_stmt(ParserContext *ctx, ASTNode *node)
{
    emit_raw_with_captures(ctx, node->raw_stmt.content);
}

void handle_ast_comment(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "%s\n", node->comment.content);
}

// Error-recovered node from fault-tolerant (LSP/REPL) parsing: emit a C
// comment so the recovered source is visibly incomplete rather than silently
// producing wrong output.
void handle_erroneous(ParserContext *ctx, ASTNode *node)
{
    (void)node;
    EMIT(ctx, "/* <error-recovered> */\n");
}

void handle_ternary(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "((");
    codegen_expression(ctx, node->ternary.cond);
    EMIT(ctx, ") ? (");
    codegen_expression(ctx, node->ternary.true_expr);
    EMIT(ctx, ") : (");
    codegen_expression(ctx, node->ternary.false_expr);
    EMIT(ctx, "))");
}

void handle_va_start(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "va_start(");
    codegen_expression(ctx, node->va_start_args.ap);
    EMIT(ctx, ", ");
    codegen_expression(ctx, node->va_start_args.last_arg);
    EMIT(ctx, ")");
}

void handle_va_end(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "va_end_args(");
    codegen_expression(ctx, node->va_end_args.ap);
    EMIT(ctx, ")");
}

void handle_va_copy(ParserContext *ctx, ASTNode *node)
{
    EMIT(ctx, "va_copy(");
    codegen_expression(ctx, node->va_copy_args.dest);
    EMIT(ctx, ", ");
    codegen_expression(ctx, node->va_copy_args.src);
    EMIT(ctx, ")");
}

void handle_va_arg(ParserContext *ctx, ASTNode *node)
{
    char *type_str = c_type_spelling(ctx, node->va_arg_val.type_info);
    EMIT(ctx, "va_arg(");
    codegen_expression(ctx, node->va_arg_val.ap);
    EMIT(ctx, ", %s)", type_str);
    zfree(type_str);
}

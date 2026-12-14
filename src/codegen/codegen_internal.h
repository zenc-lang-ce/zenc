// SPDX-License-Identifier: MIT
#ifndef CODEGEN_INTERNAL_H
#define CODEGEN_INTERNAL_H

// Cross-file declarations for codegen/*.c

// VisitedModules for tracking module cycles during emit
struct VisitedModules
{
    const char *path;
    struct VisitedModules *next;
};
int is_module_visited(struct VisitedModules *visited, const char *path);
void mark_module_visited(struct VisitedModules **visited, const char *path);
void free_visited_modules(struct VisitedModules *visited);

// Typedefs for dispatch tables
typedef void (*CodegenHandler)(ParserContext *ctx, ASTNode *node);
typedef void (*ExprHandler)(ParserContext *ctx, ASTNode *node);

// From codegen_stmt_handlers.c
void handle_node_ast_comment(ParserContext *ctx, ASTNode *node);
void handle_node_match(ParserContext *ctx, ASTNode *node);
void handle_node_assert(ParserContext *ctx, ASTNode *node);
void handle_node_expect(ParserContext *ctx, ASTNode *node);
void handle_node_defer(ParserContext *ctx, ASTNode *node);
void handle_node_comptime(ParserContext *ctx, ASTNode *node);
void handle_node_block(ParserContext *ctx, ASTNode *node);
void handle_node_impl(ParserContext *ctx, ASTNode *node);
void handle_node_function(ParserContext *ctx, ASTNode *node);
void handle_node_impl_trait(ParserContext *ctx, ASTNode *node);
void handle_node_destruct_var(ParserContext *ctx, ASTNode *node);
void handle_node_var_decl(ParserContext *ctx, ASTNode *node);
void handle_node_const(ParserContext *ctx, ASTNode *node);
void handle_node_field(ParserContext *ctx, ASTNode *node);
void handle_node_if(ParserContext *ctx, ASTNode *node);
void handle_node_while(ParserContext *ctx, ASTNode *node);

// From codegen_expr_core.c
void handle_expr_match(ParserContext *ctx, ASTNode *node);
void handle_expr_var(ParserContext *ctx, ASTNode *node);
void handle_lambda(ParserContext *ctx, ASTNode *node);
void handle_expr_literal(ParserContext *ctx, ASTNode *node);
// Emits C text as it is; inside a lambda, the names the lambda captures become ctx->name, or
// (*ctx->name) when captured by reference.
void emit_raw_with_captures(ParserContext *ctx, const char *content);
void handle_raw_stmt(ParserContext *ctx, ASTNode *node);
void handle_ast_comment(ParserContext *ctx, ASTNode *node);
void handle_erroneous(ParserContext *ctx, ASTNode *node);
void handle_ternary(ParserContext *ctx, ASTNode *node);

// From codegen_fstring.c
// Writes an f-string: as a value (built in a buffer) when `stream` is NULL, else each piece
// straight to `stream` ("stdout", "stderr"), followed by a newline if `newline`. The value
// is built in one `static char[8192]` per place it is emitted, not per evaluation, so two
// results of the same f-string share their contents (#339); a longer text is cut.
void emit_fstring(ParserContext *ctx, ASTNode *node, const char *stream, int newline);
void handle_expr_fstring(ParserContext *ctx, ASTNode *node);
// RFC 0001: a statement `println(f"...")` calling the println of std/io.zc (also print, eprint
// and eprintln) writes each piece of the f-string straight to the stream, as the old keyword
// did: the output is the same as building the string and printing it, without the buffer of
// an f-string value or its size limit. Returns 0, emitting nothing, for any other node.
int emit_direct_print(ParserContext *ctx, ASTNode *node);
void handle_va_start(ParserContext *ctx, ASTNode *node);
void handle_va_end(ParserContext *ctx, ASTNode *node);
void handle_va_copy(ParserContext *ctx, ASTNode *node);
void handle_va_arg(ParserContext *ctx, ASTNode *node);

// From codegen_expr_handlers.c
void handle_expr_sizeof(ParserContext *ctx, ASTNode *node);
void handle_typeof(ParserContext *ctx, ASTNode *node);
void handle_expr_cast(ParserContext *ctx, ASTNode *node);
void handle_implicit_conversion(ParserContext *ctx, ASTNode *node);
void handle_embed(ParserContext *ctx, ASTNode *node);
void handle_expr_unary(ParserContext *ctx, ASTNode *node);
void handle_expr_array_literal(ParserContext *ctx, ASTNode *node);
void handle_expr_tuple_literal(ParserContext *ctx, ASTNode *node);
void handle_expr_member(ParserContext *ctx, ASTNode *node);
void handle_expr_index(ParserContext *ctx, ASTNode *node);
void handle_expr_slice(ParserContext *ctx, ASTNode *node);
void handle_try_expr(ParserContext *ctx, ASTNode *node);
void handle_plugin(ParserContext *ctx, ASTNode *node);
void handle_expr_struct_init(ParserContext *ctx, ASTNode *node);
void handle_expr_binary(ParserContext *ctx, ASTNode *node);
void handle_expr_call(ParserContext *ctx, ASTNode *node);
/**
 * @brief An `if`, a `match` or a block with a value never reaches codegen: lower turns it into
 *        statements (src/lower/). One that does is an internal error, or a value outside a
 *        function, which lower cannot reach (a global's, #676).
 */
void handle_unlowered_value(ParserContext *ctx, ASTNode *node);
void handle_reflection(ParserContext *ctx, ASTNode *node);

// From codegen_stmt.c
void codegen_loop_enter(ParserContext *ctx, const char *label);
void codegen_loop_body(ParserContext *ctx, ASTNode *body, const char *label, int misra_wrap);
void codegen_loop_exit(ParserContext *ctx, const char *label);
void emit_defers_down_to(ParserContext *ctx, int boundary);
void emit_function_exit_begin(ParserContext *ctx, ASTNode *value);
void emit_function_exit_end(ParserContext *ctx, ASTNode *value);

// From codegen_stmt_match.c

// From codegen.c
extern int g_emitting_callee;

#endif

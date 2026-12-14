// SPDX-License-Identifier: MIT

#ifndef ZC_ALLOW_INTERNAL
#error "lsp/lsp_locals.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef LSP_LOCALS_H
#define LSP_LOCALS_H

#include "parser.h"

// Searches in the body of a function, used by completion. They only read the AST.

/** A local of a function: declared by a `let` or a `def`, or the variable or index of a loop. */
typedef struct LSPLocal
{
    const char *name;
    Type *type;      ///< NULL when not known.
    Token token;     ///< Where it is declared.
    int is_constant; ///< A `def`.
} LSPLocal;

/**
 * @brief The first local called `name` in the body of `func`, into `*out`; 0 if none.
 *
 * Also 0 when `name` is one of the parameters of `func`: the caller resolves those.
 */
int lsp_find_local(ParserContext *ctx, ASTNode *func, const char *name, LSPLocal *out);

/**
 * @brief The type of the variable of the `for x in items` `loop`: the one the check told, or,
 *        where the check did not run (a file that does not parse), the one for_each_walk tells
 *        from the type the parser gave `items`. NULL when neither is known.
 */
Type *lsp_loop_variable_type(ParserContext *ctx, ASTNode *loop);

/**
 * @brief Whether a loop (while, for, for-in, loop) starts in the body of
 *        `func` at or before `line`.
 *
 * `line` is compared with the line of the loop's token as it is.
 */
int lsp_has_loop_before(ASTNode *func, int line);

/**
 * @brief Calls `found` with each local of the body of `func` declared at or before `line`
 *        (0-based), in the bodies of its statements too, in source order.
 *
 * Not in the body of a lambda: its locals are not the function's.
 */
void lsp_for_each_local(ASTNode *func, int line, void (*found)(const LSPLocal *local, void *data),
                        void *data);

#endif

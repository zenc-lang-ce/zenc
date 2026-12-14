// SPDX-License-Identifier: MIT
#ifndef LOWER_H
#ifndef ZC_ALLOW_INTERNAL
#error "lower/lower.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define LOWER_H

#include "ast/ast.h"

typedef struct ParserContext ParserContext;

/**
 * @brief Rewrites what C has no direct form for into plain statements, after the analysis and
 *        before codegen, so codegen only writes what the tree says.
 *
 * An `if` or `match` with a value becomes a variable declared before the statement that uses
 * the value, and a statement that assigns it in each branch:
 *
 *     let x = if c { 1 } else { 2 };   →   let x: int; if c { x = 1; } else { x = 2; }
 *
 * The nodes it makes have their types: nothing is checked again.
 */
void lower_program(ParserContext *ctx, ASTNode *root);

#endif

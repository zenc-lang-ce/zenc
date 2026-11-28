// SPDX-License-Identifier: MIT

#ifndef ZC_ALLOW_INTERNAL
#error "driver/driver.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef DRIVER_H
#define DRIVER_H

#include "../compiler.h"

/**
 * @brief Orchestrates the compilation process based on the provided configuration.
 *
 * @param compiler The compiler instance to use.
 * @return int 0 on success, non-zero on failure.
 */
int driver_run(ZenCompiler *compiler);

/**
 * @brief Performs the actual compilation steps (parse, analyze, codegen).
 *
 * @param compiler The compiler instance.
 * @return int 0 on success, non-zero on failure.
 */
int driver_compile(ZenCompiler *compiler);

/**
 * @brief Handles the transpilation process.
 *
 * @param compiler The compiler instance.
 * @return int 0 on success, non-zero on failure.
 */
int driver_transpile(ZenCompiler *compiler);

struct ParserContext;

/**
 * @brief With --incremental, why this build cannot split its C (another backend, MISRA...);
 *        NULL when it can.
 */
const char *incremental_obstacle(ZenCompiler *compiler);

/** @brief The directory of the split C and its objects: `<outfile>.zc-cache`. */
char *incremental_cache_dir(const char *outfile);

/**
 * @brief Before the analysis (--incremental): compares each module with the last build of
 *        `outfile` and lists in ctx->cg.clean_units the units this build need not write again.
 *        All of them are written when an interface changed, a module came or went, or the
 *        compiler or its command changed.
 */
void incremental_choose_clean_units(ZenCompiler *compiler, struct ParserContext *ctx,
                                    const char *outfile);

/**
 * @brief After codegen wrote the units in `<cache>/new` (--incremental): keeps the units whose
 *        text did not change, compiles the others in parallel, and links them into `outfile`.
 * @return 0 on success; 1 when the C compiler or the linker failed.
 */
int incremental_build(ZenCompiler *compiler, struct ParserContext *ctx, const char *outfile);

#endif // DRIVER_H

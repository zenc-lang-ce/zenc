// SPDX-License-Identifier: MIT
#ifndef CMD_H
#ifndef ZC_ALLOW_INTERNAL
#error "utils/cmd.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define CMD_H

#include <stddef.h>
#include "../compat/c23_compat.h"

typedef struct CompilerConfig CompilerConfig;
typedef struct ZenCompiler ZenCompiler;

typedef struct
{
    char **args;
    size_t count;
    size_t cap;
} ArgList;

/**
 * @brief Print compiler library search paths
 */
void print_search_paths(CompilerConfig *cfg);

/**
 * @brief Print compiler version
 */
void print_version(void);

/**
 * @brief Print compiler usage string
 */
void print_usage(void);
void print_command_help(const char *command);

/**
 * @brief Print one help line: the option, then its description aligned in a column
 */
void print_help_item(const char *option, const char *description);

/**
 * @brief Initialize a new argument list
 * @param list The list to initialize
 */
void arg_list_init(ArgList *list);

/**
 * @brief Add an argument to the list
 * @param list The list to add to
 * @param arg The argument to add (will be duplicated)
 */
void arg_list_add(ArgList *list, const char *arg);

/**
 * @brief Add a formatted argument to the list
 * @param list The list to add to
 * @param fmt The format string
 * @param ... The arguments to format
 */
ZEN_FORMAT_PRINTF(2, 3) void arg_list_add_fmt(ArgList *list, const char *fmt, ...);

/**
 * @brief Free the argument list
 * @param list The list to free
 */
void arg_list_free(ArgList *list);

/**
 * @brief Run the argument list securely
 * @param list The list to run
 * @return Exit code
 */
int arg_run(ArgList *list);

/**
 * @brief Add arguments from a space-separated string to the list
 * @param list The list to add to
 * @param str The string to parse
 */
void arg_list_add_from_string(ArgList *list, const char *str);

/**
 * @brief The command that compiles the generated C `temp_source_file` into `outfile`. Returns 1
 *        when it builds a whole program (it then defines ZC_WHOLE_PROGRAM): nothing but the
 *        generated C can call the program's functions.
 */
int build_compile_arg_list(ArgList *list, const char *outfile, const char *temp_source_file,
                           ZenCompiler *compiler);
/**
 * @brief The command that compiles one unit of a split C (`unit`) into `object`, with the flags
 *        and include paths of build_compile_arg_list (--incremental).
 */
void build_unit_compile_arg_list(ArgList *list, const char *object, const char *unit,
                                 ZenCompiler *compiler);
/**
 * @brief The command that links `objects` and the program's own C files into `outfile`, with the
 *        libraries of build_compile_arg_list (--incremental).
 */
void build_link_arg_list(ArgList *list, const char *outfile, const char *const *objects,
                         size_t object_count, ZenCompiler *compiler);

#endif

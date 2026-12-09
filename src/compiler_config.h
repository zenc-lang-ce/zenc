// SPDX-License-Identifier: MIT
#ifndef COMPILER_CONFIG_H
#define COMPILER_CONFIG_H

/**
 * @file compiler_config.h
 * @brief Compiler configuration structs — no OS/platform dependency.
 *
 * This is the minimal header for CompilerConfig and ZenCompiler.
 * It does NOT include platform/os.h or utils/colors.h.
 * Use compiler.h (which includes this) when you also need globals.
 */

#include <stdint.h>
#include <stddef.h>
#include "utils/zvec.h"
#include "utils/zalloc.h"

ZVEC_GENERATE_IMPL(char *, Str)

#ifndef ZEN_VERSION
#define ZEN_VERSION "0.1.0"
#endif

enum
{
    MAX_FLAGS_SIZE = 1024,
    MAX_PATH_SIZE = 1024,
    MAX_PATTERN_SIZE = 1024
};

typedef struct CompilerConfig
{
    char *input_file;
    zvec_Str extra_files;
    zvec_Str run_args; // Arguments for the program of `zc run` and `zc debug`
    zvec_Str c_files;
    char *output_file;

    int mode_run;
    int mode_debug;
    int debug_info; // Pass -g to the C compiler (`zc -g`, `zc debug`)
    int mode_check;
    int check_twice; ///< --check-twice (tests): run the typechecker a second time on the same tree.
    int mode_transpile;
    int emit_c;
    int verbose;
    int quiet;
    int mode_doc;
    int is_freestanding;
    int use_cpp;
    int use_cuda;
    int use_objc;
    int mode_lsp;
    int use_typecheck;
    int warn_as_errors;
    int no_suppress_warnings;
    int prune_unused; ///< --prune-unused: a whole program leaves out what nothing reaches.
    /// --split-c DIR: the C goes to DIR, split into a header and one file per module
    /// (codegen_units.c); NULL for one file.
    const char *split_dir;
    /// --depfile FILE: where to write the files the compilation read, as a Make rule
    /// (utils/depfile.c); NULL for none.
    const char *depfile;
    zvec_Str depfile_inputs; ///< What depfile_note was given, with repeats.
    /// --incremental: zc build splits the C into units in a cache beside the output and compiles
    /// again only the units whose text changed (driver_incremental.c).
    int incremental;
    int misra_mode;
    int misra_output; ///< 1 = prefer MISRA-conforming generated C.
    uint64_t diag_mask;

    int keep_comments;
    int recursive_doc;

    char gcc_flags[4096];
    char cc[256];

    char **c_function_whitelist;
    char **c_type_whitelist;

    zvec_Str cfg_defines;
    zvec_Str include_paths;

    char *root_path;
    char *input_dir;
    int std_locked;
    char std_root[MAX_PATH_SIZE];
    const char *backend_name;
    zvec_Str backend_opts;
} CompilerConfig;

/// The modes that only read the program and never build it (`zc check`, the language
/// server, `zc doc`): they must not run code that comes with the program, such as plugins.
static inline int config_is_analysis_only(const CompilerConfig *cfg)
{
    return cfg->mode_check || cfg->mode_lsp || cfg->mode_doc;
}

struct ZenDiagnostic;
typedef struct ZenCompiler
{
    CompilerConfig config;
    int error_count;
    int warning_count;
    char link_flags[1024];
    char cflags[1024];
    double start_time;

    /// Receives the diagnostics of this compilation; NULL prints them as text.
    void (*diag_consumer)(void *data, const struct ZenDiagnostic *d);
    void *diag_consumer_data; ///< Passed back to diag_consumer.
} ZenCompiler;

#endif // COMPILER_CONFIG_H

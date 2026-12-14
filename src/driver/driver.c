// SPDX-License-Identifier: MIT
#include "driver.h"
#include "../parser/parser.h"
#include "../codegen/codegen.h"
#include "../codegen/compat.h"
#include "../analysis/typecheck.h"
#include "../analysis/move_check.h"
#include "../lower/lower.h"
#include "../analysis/const_fold.h"
#include "../utils/cmd.h"
#include "../utils/utils.h"
#include "../utils/depfile.h"
#if ZC_HAS_PLUGINS
#include "../plugins/plugin_manager.h"
#endif
#include "../utils/colors.h"
#include "../platform/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !ZC_OS_WINDOWS
#include <sys/wait.h>
#endif

// Forward declarations (most are in headers — only keep what's not in headers)

// Defines `name` for @cfg(...), unless the command line already did.
static void add_cfg_define(ZenCompiler *compiler, const char *name)
{
    for (size_t i = 0; i < compiler->config.cfg_defines.length; i++)
    {
        if (strcmp(compiler->config.cfg_defines.data[i], name) == 0)
        {
            return;
        }
    }
    zvec_push_Str(&compiler->config.cfg_defines, xstrdup(name));
}

// The file the C compiler wrote for `-o outfile`. On Windows gcc and clang add .exe to a name
// without an extension and tcc does not, so the file that is there says which: NAME.exe if it
// exists, in `buf`, so a file named like the output without .exe is not taken instead.
static const char *program_file(const char *outfile, char *buf, size_t size)
{
    if (z_is_windows())
    {
        snprintf(buf, size, "%s.exe", outfile);
        if (access(buf, F_OK) == 0)
        {
            return buf;
        }
    }
    return outfile;
}

// Writes --depfile's file, once every input has been read. `target` is the file zc was asked
// for, which the build system knows. Returns non-zero, with the error reported, if it could
// not.
static int write_depfile(ZenCompiler *compiler, const char *target)
{
    if (!compiler->config.depfile || depfile_write(&compiler->config, target) == 0)
    {
        return 0;
    }
    zerror_at(TOKEN_UNKNOWN, "could not write the dependency file '%s'", compiler->config.depfile);
    return 1;
}

int driver_run(ZenCompiler *compiler)
{
    // Backend detection for @cfg purposes
    if (z_path_match_compiler(compiler->config.cc, "tcc"))
    {
        add_cfg_define(compiler, "__TINYC__");
    }
    else if (z_path_match_compiler(compiler->config.cc, "clang"))
    {
        add_cfg_define(compiler, "__clang__");
    }
    else if (z_path_match_compiler(compiler->config.cc, "zig"))
    {
        add_cfg_define(compiler, "__ZIG__");
    }
    else if (z_path_match_compiler(compiler->config.cc, "filcc"))
    {
        add_cfg_define(compiler, "__FILCC__");
    }

    // The host OS for @cfg(...), by the name that `__COMPTIME_TARGET__` and the `//>` build
    // directives use (z_get_system_name): `linux`, `windows` or `macos`. On macOS `apple` too,
    // the name std/sync.zc and older programs use.
    add_cfg_define(compiler, z_get_system_name());
#if ZC_OS_MACOS
    add_cfg_define(compiler, "apple");
#endif

    init_builtins();

#if ZC_HAS_PLUGINS
#ifndef ZC_NO_PLUGINS
    zptr_plugin_mgr_init();
#endif
#endif

    load_all_configs(&compiler->config);

    int result = driver_compile(compiler);

#if ZC_HAS_PLUGINS
#ifndef ZC_NO_PLUGINS
    if (compiler->config.verbose)
    {
        printf(COLOR_BOLD COLOR_CYAN "   Cleaning up" COLOR_RESET " plugins...\n");
        fflush(stdout);
    }
    zptr_plugin_mgr_cleanup();
#endif
#endif

    return result;
}

// How many of the functions a whole program could leave out it left out (--prune-unused), and
// with -v which ones.
static void report_pruned_functions(const ZenCompiler *compiler, const ParserContext *ctx)
{
    int pruned = ctx->cg.left_out_body_count;
    int total = pruned + ctx->cg.written_body_count;
    if (compiler->config.quiet || total == 0)
    {
        return;
    }
    printf(COLOR_BOLD COLOR_GREEN "      Pruned" COLOR_RESET " %d of %d functions (%d%%)\n", pruned,
           total, pruned * 100 / total);
    if (compiler->config.verbose)
    {
        for (int i = 0; i < pruned; i++)
        {
            printf("             %s\n", ctx->cg.left_out_bodies[i]);
        }
    }
}

// Compiles the program in `ctx`, which compile_program prepared.
static int compile_in_context(ZenCompiler *compiler, ParserContext *ctx)
{
    // Set runtime hooks based on configuration
    if (ctx->config->misra_mode)
    {
        extern void misra_check_identifier_collision(Token tok, const char *name1,
                                                     const char *name2, int limit);
        extern void misra_check_preprocessor_expression_parser(ParserContext * ctx, Token tok,
                                                               const char *expression);
        extern void misra_check_standard_macro_name(Token tok, const char *name);

        ctx->hook_check_identifier_collision = misra_check_identifier_collision;
        ctx->hook_check_preprocessor_expr = misra_check_preprocessor_expression_parser;
        ctx->hook_check_standard_macro_name = misra_check_standard_macro_name;
    }

    // Plugin hooks
#if ZC_HAS_PLUGINS
    ctx->hook_find_plugin = (void *(*)(const char *))zptr_find_plugin;
    ctx->hook_plugin_init_api =
        (void (*)(void *, const char *, int, CompilerConfig *))zptr_init_api;
#endif

    char *src = load_file(compiler->config.input_file, ctx->current_filename, &compiler->config);
    if (!src)
    {
        fprintf(stderr, COLOR_BOLD COLOR_RED "error" COLOR_RESET ": could not read file '%s'\n",
                compiler->config.input_file);
        return 1;
    }
    record_parsed_source(ctx, compiler->config.input_file, src);

    scan_file_build_directives(ctx, src, compiler->config.input_file);

    Lexer l;
    lexer_init(&l, src, ctx->config, ctx->current_filename);

    compiler->start_time = z_get_monotonic_time();

    if (!compiler->config.quiet)
    {
        printf(COLOR_BOLD COLOR_GREEN "   Compiling" COLOR_RESET " %s...\n",
               compiler->config.input_file);
        fflush(stdout);
    }

    begin_primary_file(ctx, compiler->config.input_file);
    ASTNode *root = parse_program(ctx, &l);
    if (!root)
    {
        return 1;
    }

    // Handle extra files
    if (compiler->config.extra_files.length > 0)
    {
        char *primary_real = realpath(compiler->config.input_file, NULL);
        if (primary_real)
        {
            mark_file_imported(ctx, primary_real);
            libc_free(primary_real);
        }

        for (size_t ef = 0; ef < compiler->config.extra_files.length; ef++)
        {
            const char *extra_path = compiler->config.extra_files.data[ef];
            char *real_path = realpath(extra_path, NULL);
            const char *path = real_path ? real_path : extra_path;

            const char *ext = (char *)strrchr(path, '.');
            if (ext && ZC_IS_BACKEND_EXT(ext))
            {
                zvec_push_Str(&compiler->config.c_files, xstrdup(path));
                if (real_path)
                {
                    libc_free(real_path);
                }
                continue;
            }

            if (is_file_imported(ctx, path))
            {
                if (real_path)
                {
                    libc_free(real_path);
                }
                continue;
            }
            mark_file_imported(ctx, path);

            char *extra_src = load_file(path, ctx->current_filename, &compiler->config);
            if (extra_src)
            {
                record_parsed_source(ctx, path, extra_src);
            }
            if (!extra_src)
            {
                zerror_at(TOKEN_UNKNOWN, "could not read file '%s'", extra_path);
                if (real_path)
                {
                    libc_free(real_path);
                }
                return 1;
            }

            if (compiler->config.verbose)
            {
                printf(COLOR_BOLD COLOR_GREEN "   Compiling" COLOR_RESET " %s\n", extra_path);
                fflush(stdout);
            }

            scan_file_build_directives(ctx, extra_src, extra_path);
            Lexer extra_l;
            lexer_init(&extra_l, extra_src, ctx->config, ctx->current_filename);
            ASTNode *extra_root = parse_program_nodes(ctx, &extra_l);

            if (extra_root)
            {
                ASTNode *tail = root->root.children;
                if (!tail)
                {
                    root->root.children = extra_root;
                }
                else
                {
                    while (tail->next)
                    {
                        tail = tail->next;
                    }
                    tail->next = extra_root;
                }
            }
            if (real_path)
            {
                libc_free(real_path);
            }
        }
    }

    // Process @link directives
    // (Handled during parsing phase — NODE_LINK is collected there)

    // --incremental: the units the last build compiled from modules that did not change; the
    // analysis and codegen skip their code (driver_incremental.c).
    const CodegenBackend *planned_backend = codegen_get_backend(compiler->config.backend_name);
    if (compiler->config.incremental && !compiler->config.mode_transpile &&
        !compiler->config.mode_check && (!planned_backend || planned_backend->needs_cc) &&
        !incremental_obstacle(compiler, ctx))
    {
        const char *planned_output = compiler->config.output_file;
        if (!planned_output)
        {
            char *base = z_basename(compiler->config.input_file);
            planned_output = z_strip_ext(base);
        }
        incremental_choose_clean_units(compiler, ctx, planned_output);
        ctx->skips_declaration = incremental_skips_declaration;
        incremental_start_recording(compiler, ctx);
    }

    // `zc check` and `zc build` run the same analysis, and its errors stop both.
    int tc_result = 0;
    if (!compiler->config.mode_doc)
    {
        if (compiler->config.verbose)
        {
            printf(COLOR_BOLD COLOR_GREEN "   Analyzing" COLOR_RESET " %s\n",
                   compiler->config.input_file);
            fflush(stdout);
        }
        tc_result = analyze_program(ctx, root);
        if (tc_result < 0 || (tc_result != 0 && !compiler->config.mode_check))
        {
            return 1;
        }
    }

    if (compiler->config.mode_check)
    {
        if (compiler->config.depfile)
        {
            zwarn("--depfile has no effect with zc check, which writes nothing to depend on");
        }
        if (tc_result != 0 || compiler->error_count > 0)
        {
            fprintf(stderr,
                    COLOR_BOLD COLOR_RED "       Check" COLOR_RESET " failed with %d errors\n",
                    compiler->error_count);
            return 1;
        }
        return 0;
    }

    // Determine output file extension from backend
    const CodegenBackend *backend = codegen_get_backend(compiler->config.backend_name);

    // The backends that write C (and its dialects) get the tree lowered to plain statements; the
    // others (lisp, json, dot, ast-dump) read it as it was written.
    if (!backend || backend->needs_cc)
    {
        lower_program(ctx, root);
    }
    const char *ext_p = backend ? backend->extension : ".c";
    char temp_source_buf[1024];

    if (!compiler->config.output_file)
    {
        char *base = z_basename(compiler->config.input_file);
        char *stripped = z_strip_ext(base);
        zfree(base);
        if (compiler->config.mode_transpile)
        {
            char *with_ext = xmalloc(strlen(stripped) + strlen(ext_p) + 1);
            sprintf(with_ext, "%s%s", stripped, ext_p); /* safe */
            compiler->config.output_file = with_ext;
        }
        else
        {
            compiler->config.output_file = stripped;
        }
    }

    if (compiler->config.output_file)
    {
        size_t out_len = strlen(compiler->config.output_file);
        size_t ext_len = strlen(ext_p);
        // Without --emit-c the C file is a temporary: it must not take the name
        // of a C file of the user (foo.zc next to its own foo.c).
        if (!compiler->config.emit_c ||
            (out_len >= ext_len &&
             strcmp(compiler->config.output_file + out_len - ext_len, ext_p) == 0))
        {
            snprintf(temp_source_buf, sizeof(temp_source_buf), "%s.tmp%s",
                     compiler->config.output_file, ext_p);
        }
        else
        {
            snprintf(temp_source_buf, sizeof(temp_source_buf), "%s%s", compiler->config.output_file,
                     ext_p);
        }
    }
    else
    {
        snprintf(temp_source_buf, sizeof(temp_source_buf), "out%s", ext_p);
    }

    // The command that compiles the C, decided before writing it: when it builds a whole program,
    // codegen writes only the function bodies the program reaches.
    const char *outfile = compiler->config.output_file ? compiler->config.output_file
                                                       : (z_is_windows() ? "a.exe" : "a.out");
    ArgList compile_args;
    arg_list_init(&compile_args);
    int compiles_c = !compiler->config.mode_transpile && (!backend || backend->needs_cc);
    if (compiler->config.prune_unused && !compiles_c)
    {
        zwarn("--prune-unused has no effect when zc does not compile the C it writes");
    }
    int whole_program =
        compiles_c && build_compile_arg_list(&compile_args, outfile, temp_source_buf, compiler);

    // --incremental: the C split into units in a cache beside the output (driver_incremental.c).
    // The units call each other's functions, so it is not one whole program.
    int incremental = 0;
    if (compiler->config.incremental && compiles_c)
    {
        const char *obstacle = incremental_obstacle(compiler, ctx);
        if (obstacle)
        {
            zwarn("--incremental has no effect with %s", obstacle);
        }
        else
        {
            if (whole_program)
            {
                zwarn("--prune-unused has no effect with --incremental");
            }
            incremental = 1;
            whole_program = 0;
            char *fresh_dir = xmalloc(strlen(outfile) + 32);
            sprintf(fresh_dir, "%s.zc-cache/new", outfile); /* safe */
            z_make_directories(fresh_dir);
            compiler->config.split_dir = fresh_dir;
            snprintf(temp_source_buf, sizeof(temp_source_buf), "%s/zc-types.h", fresh_dir);
        }
    }
    ctx->cg.emit_reached_only = whole_program;

    // --split-c DIR: the header is the file written; codegen opens the units beside it.
    const char *split_dir = incremental ? NULL : compiler->config.split_dir;
    if (split_dir)
    {
        if (!compiler->config.mode_transpile || compiler->config.use_cpp ||
            compiler->config.use_cuda || compiler->config.use_objc || compiler->config.misra_mode ||
            (backend && !backend->needs_cc))
        {
            zerror_at(TOKEN_UNKNOWN, "--split-c works only with `zc transpile` and the C backend");
            return 1;
        }
        z_make_directories(split_dir);
        snprintf(temp_source_buf, sizeof(temp_source_buf), "%s/zc-types.h", split_dir);
    }

    // Readable too: emit_function_bodies reads back what it has written, at the offsets ftell
    // gave while writing. Binary, so that those offsets are the bytes fread returns: in text
    // mode (Windows), every "\n" is written as "\r\n" but read back as one byte.
    FILE *out_f = fopen(temp_source_buf, "w+b");
    if (!out_f)
    {
        perror("fopen temp output");
        return 1;
    }
    emitter_init_file(&ctx->cg.emitter, out_f);
    codegen_node(ctx, root);
    fclose(out_f);

    // A recoverable error found while generating code (e.g. a string as the arm of a match
    // statement, RFC 0001) fails the build like one found while parsing.
    if (compiler->error_count > 0)
    {
        remove(temp_source_buf);
        return 1;
    }

    if (compiler->config.mode_transpile)
    {
        // The target is the C, or the types header with --split-c.
        if (write_depfile(compiler, split_dir ? temp_source_buf : compiler->config.output_file))
        {
            remove(temp_source_buf);
            return 1;
        }
        if (split_dir)
        {
            cg_save_split_files(ctx);
            return 0;
        }
        if (z_rename_replace(temp_source_buf, compiler->config.output_file) != 0)
        {
            perror("rename output");
            return 1;
        }
        return 0;
    }

    // Skip C compilation for backends that don't need it (e.g. AST dump)
    if (backend && !backend->needs_cc)
    {
        if (write_depfile(compiler, outfile))
        {
            remove(temp_source_buf);
            return 1;
        }
        if (compiler->config.output_file &&
            strcmp(temp_source_buf, compiler->config.output_file) != 0)
        {
            z_rename_replace(temp_source_buf, compiler->config.output_file);
        }
        else if (!compiler->config.emit_c)
        {
            remove(temp_source_buf);
        }
        return 0;
    }

    // Compile C
    if (incremental)
    {
        arg_list_free(&compile_args);
        if (incremental_build(compiler, ctx, outfile) != 0)
        {
            return 1;
        }
    }
    else
    {
        if (whole_program)
        {
            remove_unused_prototypes(ctx, temp_source_buf);
            report_pruned_functions(compiler, ctx);
        }

        if (compiler->config.verbose)
        {
            printf(COLOR_BOLD COLOR_BLUE "     Command" COLOR_RESET);
            for (size_t k = 0; k < compile_args.count; k++)
            {
                printf(" %s", compile_args.args[k]);
            }
            printf("\n");
        }

        int ret = arg_run(&compile_args);
        arg_list_free(&compile_args);

        if (!compiler->config.emit_c)
        {
            remove(temp_source_buf);
        }
        if (ret != 0)
        {
            return 1;
        }
    }

    // The program depends on the C files it was compiled with too: those of `@link` and of the
    // command line. Its target is the file the C compiler wrote.
    if (compiler->config.depfile)
    {
        char program_buf[1024];
        for (size_t cf = 0; cf < compiler->config.c_files.length; cf++)
        {
            depfile_note(&compiler->config, compiler->config.c_files.data[cf]);
        }
        if (write_depfile(compiler, program_file(outfile, program_buf, sizeof(program_buf))))
        {
            return 1;
        }
    }

    // Run if needed
    if (compiler->config.mode_run)
    {
        ArgList run_args;
        arg_list_init(&run_args);
        char exe_path[1024];
        const char *program = program_file(outfile, exe_path, sizeof(exe_path));
        if (!z_is_windows() && program[0] != '/')
        {
            snprintf(exe_path, sizeof(exe_path), "./%s", outfile);
        }
        else if (program != exe_path)
        {
            snprintf(exe_path, sizeof(exe_path), "%s", program);
        }

        arg_list_add(&run_args, exe_path);
        for (size_t ra = 0; ra < compiler->config.run_args.length; ra++)
        {
            arg_list_add(&run_args, compiler->config.run_args.data[ra]);
        }
        if (!compiler->config.quiet)
        {
            printf(COLOR_BOLD COLOR_GREEN "     Running" COLOR_RESET " %s\n", exe_path);
        }

        int run_ret = arg_run(&run_args);
        arg_list_free(&run_args);
        remove(exe_path);

#if defined(WIFEXITED) && defined(WEXITSTATUS)
        return WIFEXITED(run_ret) ? WEXITSTATUS(run_ret) : run_ret;
#else
        return run_ret;
#endif
    }

    double end_time = z_get_monotonic_time();
    if (!compiler->config.quiet)
    {
        printf(COLOR_BOLD COLOR_GREEN "    Finished" COLOR_RESET
                                      " build in %.2fs with %d errors and %d warnings\n",
               end_time - compiler->start_time, compiler->error_count, compiler->warning_count);
    }

    return 0;
}

static int compile_program(ZenCompiler *compiler)
{
    // The counts are per compilation: the build fails when error_count is not 0 (see
    // check_program), so a previous compilation of the same compiler must not leave any.
    compiler->error_count = 0;
    compiler->warning_count = 0;

    ParserContext ctx;
    parser_context_init(&ctx, compiler, compiler->config.input_file);

    // The file that collects hoisted code is closed here, whichever way the compilation ends:
    // driver_compile may run again in the same process.
    ctx.cg.hoist_out = z_tmpfile();
    if (!ctx.cg.hoist_out)
    {
        perror("tmpfile for hoisting");
        return 1;
    }
    int result = compile_in_context(compiler, &ctx);
    fclose(ctx.cg.hoist_out);
    ctx.cg.hoist_out = NULL;
    return result;
}

int driver_compile(ZenCompiler *compiler)
{
    int result = compile_program(compiler);
    // The parser context lived on compile_program's stack: unregister it, so that a
    // diagnostic emitted after the compilation does not reach freed memory.
    diag_set_parser_ctx(NULL);
    token_set_parser_ctx(NULL);
    return result;
}

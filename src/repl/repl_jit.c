// SPDX-License-Identifier: MIT
/**
 * @file repl_jit.c
 * @brief JIT execution implementation using LibTCC.
 */

#include "repl_jit.h"
#include "repl_state.h"
#include "../platform/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(ZC_HAS_JIT) && ZC_HAS_JIT
/* TCC Error Handler */
static void tcc_error_handler(void *opaque, const char *msg)
{
    (void)opaque;
    fprintf(stderr, "\033[1;31mtcc error:\033[0m %s\n", msg);
}

int repl_jit_execute(const char *c_code, CompilerConfig *cfg)
{
    TCCState *s = tcc_new();
    if (!s)
    {
        fprintf(stderr, "Could not create TCC state\n");
        return 1;
    }

    tcc_set_error_func(s, NULL, tcc_error_handler);
    tcc_set_output_type(s, TCC_OUTPUT_MEMORY);

    // libtcc can't run thread-local storage in memory: an old one doesn't know _Thread_local, a
    // newer one refuses it ("not supported with -run"). The standard library has some
    // (_z_str_rune in std/core.zc), so here it is plain static storage, which the threads of a
    // program share if it starts any.
    tcc_define_symbol(s, "_Thread_local", "");

    /* Add standard include paths if available */
    if (cfg->root_path)
    {
        char path[MAX_PATH_LEN];
        snprintf(path, sizeof(path), "%s/std/include", cfg->root_path);
        tcc_add_include_path(s, path);
    }

    /* Add common system header paths */
    tcc_add_include_path(s, "/usr/local/include");
    tcc_add_include_path(s, "/usr/include");

    /* Compile the code */
    if (tcc_compile_string(s, c_code) == -1)
    {
        tcc_delete(s);
        return 1;
    }

    /* Get main function and execute */
    char *argv[] = {"zrepl", NULL};
    if (tcc_run(s, 1, argv) == -1)
    {
        tcc_delete(s);
        return 1;
    }

    tcc_delete(s);
    return 0;
}
#else
int repl_jit_execute(const char *c_code, CompilerConfig *cfg)
{
    (void)cfg;
    /* Fallback for systems without libtcc: write to tmp, compile and run */
    const char *tmp_c = ".repl_fallback.c";
    const char *tmp_exe = ".repl_fallback.exe";

    FILE *f = fopen(tmp_c, "w");
    if (!f)
    {
        return 1;
    }
    fprintf(f, "%s", c_code);
    fclose(f);

#ifdef _WIN32
    /* The generated C uses the Zen runtime preamble plus C runtime functions. */
    char *compile_argv[] = {"gcc", (char *)tmp_c, "-o", (char *)tmp_exe, "-lm", NULL};
    char *run_argv[] = {".\\.repl_fallback.exe", NULL};
#else
    char *compile_argv[] = {"cc", (char *)tmp_c, "-o", (char *)tmp_exe, "-lm", NULL};
    char *run_argv[] = {"./.repl_fallback.exe", NULL};
#endif

    /* Without a shell, as `cc ... && ./program` was. */
    int res = z_run_command(compile_argv);
    if (res == 0)
    {
        res = z_run_command(run_argv);
    }

    /* Cleanup */
    remove(tmp_c);
    remove(tmp_exe);

    return res;
}
#endif

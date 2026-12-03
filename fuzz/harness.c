#include "zprep.h"
#include "parser/parser.h"
#include "analysis/typecheck.h"
#include "ast/ast.h"
#include "diagnostics/diagnostics.h"
#include "plugins/plugin_manager.h"
#include "zen/zen_facts.h"
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>

static ZenCompiler compiler;
extern Type *curr_func_ret;

static int initialized = 0;

static void free_everything(void)
{
    zptr_plugin_mgr_cleanup();
    zvec_free_Str(&compiler.config.include_paths);
    zvec_free_Str(&compiler.config.cfg_defines);
    zvec_free_Str(&compiler.config.c_files);
    zvec_free_Str(&compiler.config.extra_files);
    zvec_free_Str(&compiler.config.backend_opts);
    zarena_free(&g_arena);
}

// LibFuzzer entry point — called by the fuzzer runtime
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

static void initialize(void)
{
    if (initialized)
        return;

    memset(&compiler, 0, sizeof(compiler));
    compiler.config.mode_check = 1;
    compiler.config.use_typecheck = 1;
    compiler.config.quiet = 1;

    zarena_init(&g_arena);

    init_builtins();

    atexit(free_everything);

    initialized = 1;
}

__attribute__((used)) int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (size == 0)
        return 0;

    initialize();

    compiler.error_count = 0;
    compiler.warning_count = 0;
    // Each input's build directives start afresh (they accumulated, and overflowed the
    // buffers into the diagnostic consumer's pointer after a few thousand inputs).
    compiler.link_flags[0] = '\0';
    compiler.cflags[0] = '\0';

    char *src = zarena_alloc_zero(&g_arena, size + 1);
    if (!src)
        return 0;
    memcpy(src, data, size);
    src[size] = '\0';

    ParserContext ctx;
    parser_context_init(&ctx, &compiler, "fuzz_input.zc");

    // Reset persistent parser globals that would otherwise dangle into the
    // reset arena between inputs.
    curr_func_ret = NULL;

    scan_build_directives(&ctx, src);

    // Enable fault tolerance so zpanic_at returns instead of exit()-ing
    ctx.is_fault_tolerant = 1;
    ctx.had_error = 0;

    ctx.cg.hoist_out = fopen("/dev/null", "w");
    if (!ctx.cg.hoist_out)
    {
        zarena_reset(&g_arena);
        return 0;
    }

    Lexer l;
    lexer_init(&l, src, ctx.config, ctx.current_filename);

    ASTNode *root = parse_program(&ctx, &l);

    if (root)
    {
        // The analysis zc runs between parsing and codegen, through its one entry point.
        analyze_program(&ctx, root);
        ast_free(root);
    }
    // The context's lists outside the arena (the headers of `include <x.h>`).
    string_list_free(&ctx.c_system_includes);

    fclose(ctx.cg.hoist_out);
    zarena_reset(&g_arena);

    // Reset config vectors (free system-heap buffers, clear pointers)
    zvec_free_Str(&compiler.config.include_paths);
    zvec_free_Str(&compiler.config.cfg_defines);
    zvec_free_Str(&compiler.config.c_files);
    zvec_free_Str(&compiler.config.extra_files);
    zvec_free_Str(&compiler.config.backend_opts);

    return 0;
}

// AFL++/standalone entry point.
// This main() is used by AFL builds (which define __AFL_HAVE_MANUAL_CONTROL)
// and manual testing. The libFuzzer build (-fsanitize=fuzzer) provides its own main().
#if defined(__AFL_HAVE_MANUAL_CONTROL)
int main(int argc, char **argv)
{
    unsigned char buf[1048576];
    ssize_t len;

    if (argc > 1)
    {
        // AFL @@ mode: read from file
        int fd = open(argv[1], O_RDONLY);
        if (fd < 0)
            return 1;
        len = read(fd, buf, sizeof(buf));
        close(fd);
    }
    else
    {
        // stdin mode (AFL pipe, or manual testing)
        len = read(STDIN_FILENO, buf, sizeof(buf));
    }

    if (len > 0)
    {
        LLVMFuzzerTestOneInput(buf, (size_t)len);
    }

    return 0;
}
#endif

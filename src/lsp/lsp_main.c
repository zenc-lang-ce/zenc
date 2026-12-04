// SPDX-License-Identifier: MIT
#include "json_rpc.h"
#include "lsp_main.h"
#include "lsp_project.h"
#include "lsp_analysis.h"
#include "../constants.h"
#include "../platform/os.h"
#include "zprep.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if ZC_OS_WINDOWS
#include <fcntl.h>
#endif

#ifndef LSP_REBUILD_MIN_GROWTH
#define LSP_REBUILD_MIN_GROWTH ((size_t)64 << 20)
#endif

int g_lsp_request_is_readonly = 1;
int g_lsp_definition_link_support = 0;

#ifndef _WIN32
// The process that started the server, normally the editor.
static pid_t g_client_pid = 0;
#endif

int lsp_client_gone(void)
{
#ifndef _WIN32
    // When the editor dies, the system gives the server another parent (init, launchd...).
    return g_client_pid != 0 && getppid() != g_client_pid;
#else
    return 0;
#endif
}

// Simple Main Loop for LSP.
int lsp_main(ZenCompiler *compiler, int argc, char **argv)
{
    CompilerConfig *cfg = &compiler->config;
    lsp_set_compiler(compiler);
#ifndef _WIN32
    g_client_pid = getppid();
#endif

    int verbose = 0;
    for (int i = 1; i < argc; i++)
    {
        if (strcmp(argv[i], "--verbose") == 0 || strcmp(argv[i], "-v") == 0)
        {
            verbose = 1;
        }
    }

#if ZC_OS_WINDOWS
    // In text mode the C runtime reads "\r\n" as "\n" and writes "\n" as "\r\n": the end of
    // the headers would never be found, and Content-Length would not count what is sent.
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif

    // Redirect stderr to the null device unless --verbose is passed.
    // This prevents the stderr pipe buffer from filling up and blocking the
    // LSP's main loop, which previously caused "cannot resume dead coroutine"
    // errors in Neovim's RPC client.
    if (!verbose)
    {
#if ZC_OS_WINDOWS
        const char *null_device = "NUL";
#else
        const char *null_device = "/dev/null";
#endif
        // If it cannot be reopened, stderr stays as it is.
        (void)!freopen(null_device, "w", stderr);
    }

    cfg->mode_lsp = 1;
    compiler->diag_consumer = lsp_diagnose_consumer;
    fprintf(stderr, "zls: zc-lsp %s\n", ZEN_VERSION);

    // root_path (where std/ is found) was set by z_compiler_setup, which looks for std.zc in
    // the executable's directory and its parents.

    // Everything the project allocates goes above this mark, so a rebuild can rewind to it.
    ZarenaMark base_mark = zarena_save(&g_arena);
    size_t base_total = g_arena.total_alloc;
    ZenCompiler base_compiler = *compiler;

    while (1)
    {
        // Read headers
        // A long, as strtol gives it: a value past its range is LONG_MAX, which the limit below
        // rejects. Cut to an int, 4294967306 became 10, and the body was read short.
        long content_len = 0;
        char line[MAX_MANGLED_NAME_LEN];
        while (fgets(line, sizeof(line), stdin))
        {
            if (0 == strcmp(line, "\r\n"))
            {
                break; // End of headers
            }
            if (0 == strncmp(line, "Content-Length: ", 16))
            {
                content_len = strtol(line + 16, NULL, 10);
            }
        }

        if (content_len <= 0)
        {
            if (feof(stdin))
            {
                break;
            }
            continue;
        }

        if (content_len > 10 * 1024 * 1024)
        {
            fprintf(stderr, "zls: Content-Length too large (%ld)\n", content_len);
            break;
        }

        // Read body (use libc malloc/free to avoid arena leak for long-running LSP).
        char *body = (char *)libc_malloc((size_t)content_len + 1);
        if (!body || fread(body, 1, (size_t)content_len, stdin) != (size_t)content_len)
        {
            fprintf(stderr, "zls: Error reading body\n");
            libc_free(body);
            break;
        }
        body[content_len] = 0;

        // Save arena mark before processing. For read-only requests (hover,
        // goto-def, etc.) we restore the mark after, preventing the arena from
        // growing unboundedly. Write requests (didOpen, didChange, etc.)
        // modify persistent project data and keep the arena growth.
        ZarenaMark arena_mark = zarena_save(&g_arena);
        g_lsp_request_is_readonly = 1;

        // Process JSON-RPC.
        lsp_handle_message(body);

        if (g_lsp_request_is_readonly)
        {
            zarena_restore(&g_arena, arena_mark);
        }
        else if (g_project)
        {
            // Each write request re-parses its document and the previous parse stays in
            // the arena. Once that garbage outgrows the project itself (and the minimum),
            // rebuild from scratch: rebuilding costs about as much as the initial
            // indexing, so it happens less often the bigger the project is.
            size_t built_total = lsp_project_built_total();
            if (built_total < base_total)
            {
                built_total = base_total;
            }
            size_t project_size = built_total - base_total;
            size_t limit =
                project_size > LSP_REBUILD_MIN_GROWTH ? project_size : LSP_REBUILD_MIN_GROWTH;
            size_t total = g_arena.total_alloc;
            if (total > built_total && total - built_total > limit)
            {
                lsp_project_rebuild(base_mark, &base_compiler);
            }
        }

        libc_free(body);
    }

    return 0;
}

// SPDX-License-Identifier: MIT
#include <ctype.h>
#include "../constants.h"
#include "cmd.h"
#include "colors.h"
#include "../zprep.h"
#include "../codegen/compat.h"
#include "../zen/zen_facts.h"
#include "../platform/os.h"
#include "../parser/parser.h"

void print_search_paths(CompilerConfig *cfg)
{
    // In the order an import looks in them, after the importing file's directory.
    printf("Search paths:\n");
    printf("  ./\n");
    for (size_t i = 0; i < cfg->include_paths.length; i++)
    {
        printf("  %s\n", cfg->include_paths.data[i]);
    }
    if (cfg->root_path)
    {
        printf("  %s/std\n", cfg->root_path);
        printf("  %s\n", cfg->root_path);
    }
}

void print_version(void)
{
    printf(COLOR_BOLD "zc" COLOR_RESET " %s\n", ZEN_VERSION);
}

static int get_visible_length(const char *str)
{
    int len = 0;
    const char *p = str;
    while (*p)
    {
        if (*p == '\033' && *(p + 1) == '[')
        {
            p += 2;
            while (*p && *p != 'm')
            {
                p++;
            }
            if (*p == 'm')
            {
                p++;
            }
        }
        else
        {
            len++;
            p++;
        }
    }
    return len;
}

void print_help_item(const char *option, const char *description)
{
    printf("  %s", option);
    int visible_len = get_visible_length(option) + 2; // +2 for the leading spaces
    int target_col = 22;                              // Reduced from 30

    if (visible_len >= target_col - 1)
    {
        printf("\n%-*s", target_col, "");
    }
    else
    {
        for (int i = 0; i < target_col - visible_len; i++)
        {
            putchar(' ');
        }
    }
    printf("%s\n", description);
}

void print_usage(void)
{
    printf(
        "usage: zc [-v | -h | -q | -V] [-I | -L | -l | -D <path/macro>] [--cc <c>] [-O<l>] [-g]\n");
    printf("          [--release] [--json] [--paths] <command> [<args>]\n\n");

    printf("common commands:\n");
    print_help_item(COLOR_GREEN "build, run" COLOR_RESET,
                    "Compile program (default / run immediately)");
    print_help_item(COLOR_GREEN "check, transpile" COLOR_RESET,
                    "Type check only / generate C code");
    print_help_item(COLOR_GREEN "repl, lsp, doc" COLOR_RESET,
                    "REPL / Language Server / Documentation");
    print_help_item(COLOR_GREEN "cache c-headers" COLOR_RESET,
                    "Read the system's C headers again into the cache");

    printf("\ncommon options:\n");
    print_help_item(COLOR_CYAN "-o <f>, --cc <c>" COLOR_RESET,
                    "Set output name / backend compiler");
    print_help_item(COLOR_CYAN "-I, -L, -l <p>" COLOR_RESET, "Include/Library paths and linking");
    print_help_item(COLOR_CYAN "-D <n>, -O<l>" COLOR_RESET,
                    "Define macro / Set optimization level");
    print_help_item(COLOR_CYAN "-g, -g0, --release" COLOR_RESET,
                    "Debug info (on/off) or Release mode");
    print_help_item(COLOR_CYAN "-v, --verbose" COLOR_RESET, "Show granular compiler phases");
    print_help_item(COLOR_CYAN "-q, --quiet" COLOR_RESET, "Suppress all non-error output");
    print_help_item(COLOR_CYAN "--json" COLOR_RESET, "Emit structured JSON diagnostics");

    printf("\nlanguage & advanced:\n");
    print_help_item(COLOR_CYAN "-c, --check" COLOR_RESET, "Type check only, like 'zc check'");
    print_help_item(COLOR_CYAN "--freestanding" COLOR_RESET,
                    "Freestanding mode (no standard library)");
    print_help_item(COLOR_CYAN "--misra" COLOR_RESET, "Generate strictly MISRA C compliant code");
    print_help_item(COLOR_CYAN "--cpp, --cuda" COLOR_RESET, "C++ or CUDA compatibility modes");
    print_help_item(COLOR_CYAN "--prune-unused" COLOR_RESET,
                    "Leave out of the C the functions nothing calls");
    print_help_item(COLOR_CYAN "--incremental" COLOR_RESET,
                    "Compile again only the modules whose C changed");
    print_help_item(COLOR_CYAN "--depfile <file>" COLOR_RESET,
                    "Write the files read, as a Make rule for the output");
    print_help_item(COLOR_CYAN "-S, -E, -shared" COLOR_RESET,
                    "To the C compiler: assembly / preprocess only / shared library");

    printf("\n'zc -h' for help, 'zc --version' for version. See 'zc help <command>' for info.\n");
}

void print_command_help(const char *command)
{
    if (strcmp(command, "build") == 0)
    {
        printf("usage: zc build [options] <file>\n\n");
        printf("Compile Zen C source into a standalone executable.\n\n");
        printf("options:\n");
        print_help_item("-o <file>", "Set the name of the output binary");
        print_help_item("-O<level>", "Optimization level (0-3, default 1)");
        print_help_item("-g, -g0", "Enable/disable debug information");
        print_help_item("--release", "Release mode (equivalent to -O3 -g0)");
        print_help_item("-shared", "Build a shared library (.so, .dll)");
        print_help_item("--prune-unused", "Leave out the functions nothing calls (-v lists them)");
        print_help_item("--incremental",
                        "Split the C by module in <output>.zc-cache and compile again only what "
                        "changed");
        print_help_item("--depfile <file>",
                        "Write the files zc read and the C files of the build, as a Make rule for "
                        "the output binary");
        print_help_item("-v, --verbose", "Show all granular compilation phases");
        print_help_item("-q, --quiet", "Suppress non-essential status messages");
    }
    else if (strcmp(command, "run") == 0)
    {
        printf("usage: zc run [options] <file> [<args>]\n\n");
        printf("Compile and execute a Zen C program immediately.\n\n");
        printf("options:\n");
        print_help_item("-o <file>", "Temp binary name (default: a.out)");
        print_help_item("-O<level>", "Backend optimization level");
        print_help_item("-q, --quiet", "Run without compiler status markers");
        print_help_item("--", "Pass the rest of the arguments to the program");
    }
    else if (strcmp(command, "check") == 0)
    {
        printf("usage: zc check [options] <file>\n\n");
        printf("Verify syntax and type safety without generating code.\n\n");
        printf("options:\n");
        print_help_item("--json", "Output diagnostics in structured JSON");
    }
    else if (strcmp(command, "transpile") == 0)
    {
        printf("usage: zc transpile [options] <file>\n\n");
        printf("Convert Zen C source code into human-readable C.\n\n");
        printf("options:\n");
        print_help_item("-o <file>", "Output C file name");
        print_help_item("--emit-c", "Keep the generated C file (implied)");
        print_help_item("--depfile <file>",
                        "Write the files zc read, as a Make rule for the C file");
    }
    else if (strcmp(command, "debug") == 0)
    {
        printf("usage: zc debug <file> [<args>]\n\n");
        printf("Compile and run with full debug information and GDB/LLDB support.\n");
    }
    else if (strcmp(command, "cache") == 0)
    {
        printf("usage: zc cache c-headers [--cc <c>] [-I <dir>]\n\n");
        printf("Read the C headers of the standard preamble again and cache what they declare.\n");
        printf("zc reads them on the first compilation and again when one changes on disk; run\n");
        printf("this after switching the system's C toolchain or SDK.\n");
    }
    else if (strcmp(command, "lsp") == 0)
    {
        printf("usage: zc lsp\n\n");
        printf("Start the Language Server for IDE integration.\n");
    }
    else
    {
        printf("Unknown command '%s'.\n", command);
        print_usage();
    }
}

// Whether the command `list` builds an executable from the generated C alone. Then no other code
// can call a function of the program by name, and the functions that are not `main` or @export
// can be `static`: the C compiler drops the ones nothing calls (most methods of each generic
// instance). Not with C or object files of the user (from the command line or a `//> link:`
// directive), a shared library, an object or assembly output, symbols exported to libraries
// (`-rdynamic`), MISRA (whose C already makes them `static`) or CUDA. Returns NULL when it does;
// otherwise the option or file that prevents it.
static const char *whole_program_obstacle(const ArgList *list, const char *temp_source_file,
                                          const CompilerConfig *cfg)
{
    if (cfg->misra_mode)
    {
        return "--misra";
    }
    if (cfg->use_cuda)
    {
        return "--cuda";
    }
    if (cfg->c_files.length > 0)
    {
        return cfg->c_files.data[0];
    }
    for (size_t i = 1; i < list->count; i++)
    {
        const char *arg = list->args[i];
        if (strcmp(arg, "-shared") == 0 || strcmp(arg, "-S") == 0 || strcmp(arg, "-E") == 0 ||
            strcmp(arg, "-c") == 0 || strcmp(arg, "-rdynamic") == 0 ||
            strstr(arg, "export-dynamic") != NULL)
        {
            return arg;
        }
        const char *ext = arg[0] != '-' ? strrchr(arg, '.') : NULL;
        if (ext && ZC_IS_BACKEND_EXT(ext) && strcmp(arg, temp_source_file) != 0)
        {
            return arg;
        }
    }
    return NULL;
}

// The C compiler and the flags it takes for any input, compiled or linked.
static void add_compiler_and_flags(ArgList *list, ZenCompiler *compiler)
{
    CompilerConfig *cfg = &compiler->config;

    // Compiler
    arg_list_add_from_string(list, cfg->cc);

    // GCC Flags
    arg_list_add_from_string(list, cfg->gcc_flags);
    if (cfg->debug_info)
    {
        arg_list_add(list, "-g");
    }
    arg_list_add_from_string(list, compiler->cflags);

    // Suppress warnings triggered by transpiled code
    // nvcc rejects these GCC-specific flags, so skip them for CUDA
    if (!cfg->no_suppress_warnings && !cfg->use_cuda)
    {
        arg_list_add(list, "-Wno-parentheses");
        arg_list_add(list, "-Wno-unused-value");
        arg_list_add(list, "-Wno-unused-variable");
        arg_list_add(list, "-Wno-unused-parameter");
        arg_list_add(list, "-Wno-unused-function");
        arg_list_add(list, "-Wno-unused-but-set-variable");
        arg_list_add(list, "-Wno-sign-compare");
        arg_list_add(list, "-Wno-missing-field-initializers");
    }
    // nvcc needs -x cu when source is .c (non-CUDA extension)
    // When transpiling to .cu, nvcc auto-detects CUDA from the extension

    // Freestanding
    if (cfg->is_freestanding)
    {
        arg_list_add(list, "-ffreestanding");
    }

    // Quiet
    if (cfg->quiet)
    {
        arg_list_add(list, "-w");
    }

    // C++ compatibility flags
    if (cfg->use_cpp && !cfg->use_cuda)
    {
        arg_list_add(list, "-fpermissive");
        arg_list_add(list, "-Wno-write-strings");
    }

    // ObjC mode: tell the compiler to treat input as Objective-C
    if (cfg->use_objc)
    {
        arg_list_add(list, "-x");
        arg_list_add(list, "objective-c");
        arg_list_add(list, "-std=gnu11");
    }
}

// `-o outfile`, the inputs (`sources`, then the program's C files) and what the linker takes.
static void add_inputs_and_libraries(ArgList *list, const char *outfile, const char *const *sources,
                                     size_t source_count, ZenCompiler *compiler)
{
    CompilerConfig *cfg = &compiler->config;

    // Output file
    arg_list_add(list, "-o");
    arg_list_add(list, outfile);

    // Input files
    for (size_t i = 0; i < source_count; i++)
    {
        arg_list_add(list, sources[i]);
    }
    for (size_t i = 0; i < cfg->c_files.length; i++)
    {
        const char *file = cfg->c_files.data[i];
        size_t len = strlen(file);
        if (cfg->use_cpp && len > 2 && file[len - 2] == '.' && file[len - 1] == 'c')
        {
            // Force C compilation for .c files in C++ mode to match extern "C" linkage
            arg_list_add(list, "-x");
            arg_list_add(list, "c");
        }
        arg_list_add(list, file);
    }

    // Platform flags
    if (z_is_windows() && !cfg->is_freestanding)
    {
        arg_list_add(list, "-static");
    }
    if (!z_is_windows() && !cfg->is_freestanding)
    {
        arg_list_add(list, "-lm");
    }

    // Linker flags
    arg_list_add_from_string(list, compiler->link_flags);
    if (z_is_windows())
    {
        arg_list_add(list, "-lws2_32");
    }
}

// The include paths the generated C needs.
static void add_include_paths(ArgList *list, ZenCompiler *compiler)
{
    CompilerConfig *cfg = &compiler->config;

    // Include paths
    if (cfg->root_path && cfg->root_path[0])
    {
        char abs_root[MAX_PATH_LEN];
        z_get_absolute_path(cfg->root_path, abs_root, sizeof(abs_root));
        if (abs_root[0])
        {
            arg_list_add_fmt(list, "-I%s", abs_root);
        }

        // Installed compilers resolve std via cfg->std_root (discovered from an
        // actual std import); add it as an include path so generated C that
        // does `#include "std/..."` (e.g. the vendored TRE unity build) works.
        if (!cfg->is_freestanding && cfg->std_root[0])
        {
            arg_list_add_fmt(list, "-I%s", cfg->std_root);
        }

        char tre_path[MAX_PATH_LEN + 128];
        snprintf(tre_path, sizeof(tre_path), "%s/std/third-party/tre/include", abs_root);

        int tre_found = 0;
        if (!cfg->is_freestanding && access(tre_path, F_OK) == 0)
        {
            arg_list_add_fmt(list, "-I%s", tre_path);
            tre_found = 1;
        }

        // The executable walk-up (root_path) fails for an installed compiler
        // (std.zc lives under the share dir, not a parent of the binary), so
        // also try the std root resolved from an actual std import.
        if (!tre_found && !cfg->is_freestanding && cfg->std_root[0])
        {
            snprintf(tre_path, sizeof(tre_path), "%s/std/third-party/tre/include", cfg->std_root);
            if (access(tre_path, F_OK) == 0)
            {
                arg_list_add_fmt(list, "-I%s", tre_path);
                tre_found = 1;
            }
        }

        // Robust fallback: if not found via root_path, try relative to the executable's physical
        // location
        if (!tre_found && !cfg->is_freestanding)
        {
            char self_exe[MAX_PATH_SIZE];
            z_get_executable_path(self_exe, sizeof(self_exe));
            // z_get_executable_path gives the directory.
            // If we are in out/bin, the repo root is ../..
            snprintf(tre_path, sizeof(tre_path), "%s/../../std/third-party/tre/include", self_exe);
            if (access(tre_path, F_OK) == 0)
            {
                char abs_tre[MAX_PATH_SIZE];
                z_get_absolute_path(tre_path, abs_tre, sizeof(abs_tre));
                arg_list_add_fmt(list, "-I%s", abs_tre);
                tre_found = 1;
            }
        }

        // Heuristic: try current directory if all else fails
        if (!tre_found && !cfg->is_freestanding)
        {
            if (access("std/third-party/tre/include", F_OK) == 0)
            {
                arg_list_add(list, "-Istd/third-party/tre/include");
                tre_found = 1;
            }
        }

        // Final fallback: Always add the relative path just in case,
        // as the backend compiler is usually run from the same directory as zc.
        if (!tre_found && !cfg->is_freestanding)
        {
            arg_list_add(list, "-Istd/third-party/tre/include");
        }
    }

    // Always add standard library root as an include path for convenience
    if (cfg->root_path)
    {
        arg_list_add_fmt(list, "-I%s", cfg->root_path);
    }

    // User-defined include paths
    for (size_t i = 0; i < cfg->include_paths.length; i++)
    {
        char abs_inc[MAX_PATH_LEN];
        z_get_absolute_path(cfg->include_paths.data[i], abs_inc, sizeof(abs_inc));
        if (abs_inc[0])
        {
            arg_list_add_fmt(list, "-I%s", abs_inc);
        }
    }

    // Input directory (to resolve relative includes in raw blocks)
    if (cfg->input_dir)
    {
        char abs_input_dir[MAX_PATH_LEN];
        z_get_absolute_path(cfg->input_dir, abs_input_dir, sizeof(abs_input_dir));
        if (abs_input_dir[0])
        {
            arg_list_add_fmt(list, "-I%s", abs_input_dir);
        }

        // Only use -iquote for GCC, Clang, and Emscripten (TCC does not support it)
        if (abs_input_dir[0] &&
            (z_path_match_compiler(cfg->cc, "gcc") || z_path_match_compiler(cfg->cc, "g++") ||
             z_path_match_compiler(cfg->cc, "clang") || z_path_match_compiler(cfg->cc, "emcc") ||
             z_path_match_compiler(cfg->cc, "filcc")))
        {
            arg_list_add(list, "-iquote");
            arg_list_add(list, abs_input_dir);
        }
    }
}

int build_compile_arg_list(ArgList *list, const char *outfile, const char *temp_source_file,
                           ZenCompiler *compiler)
{
    CompilerConfig *cfg = &compiler->config;
    add_compiler_and_flags(list, compiler);
    add_inputs_and_libraries(list, outfile, &temp_source_file, 1, compiler);
    add_include_paths(list, compiler);

    if (!cfg->prune_unused)
    {
        return 0;
    }
    const char *obstacle = whole_program_obstacle(list, temp_source_file, cfg);
    if (obstacle)
    {
        zwarn("--prune-unused has no effect with %s", obstacle);
        return 0;
    }
    arg_list_add(list, "-DZC_WHOLE_PROGRAM");
    return 1;
}

void build_unit_compile_arg_list(ArgList *list, const char *object, const char *unit,
                                 ZenCompiler *compiler)
{
    add_compiler_and_flags(list, compiler);
    arg_list_add(list, "-c");
    arg_list_add(list, "-o");
    arg_list_add(list, object);
    arg_list_add(list, unit);
    add_include_paths(list, compiler);
}

void build_link_arg_list(ArgList *list, const char *outfile, const char *const *objects,
                         size_t object_count, ZenCompiler *compiler)
{
    add_compiler_and_flags(list, compiler);
    add_inputs_and_libraries(list, outfile, objects, object_count, compiler);
    add_include_paths(list, compiler); // for the program's own C files
}

void arg_list_init(ArgList *list)
{
    list->cap = 32;
    list->count = 0;
    list->args = xmalloc(list->cap * sizeof(char *));
}

void arg_list_add(ArgList *list, const char *arg)
{
    if (!arg || !arg[0])
    {
        return;
    }
    if (list->count + 1 >= list->cap)
    {
        list->cap *= 2;
        list->args = xrealloc(list->args, list->cap * sizeof(char *));
    }
    list->args[list->count++] = xstrdup(arg);
    list->args[list->count] = NULL;
}

void arg_list_add_fmt(ArgList *list, const char *fmt, ...)
{
    va_list args;
    va_start(args, fmt);
    if (!fmt)
    {
        va_end(args);
        return;
    }
    int size = vsnprintf(NULL, 0, fmt, args);
    va_end(args);

    if (size < 0)
    {
        return;
    }

    char *buf = xmalloc((size_t)(size + 1));
    va_start(args, fmt);
    vsnprintf(buf, (size_t)(size + 1), fmt, args);
    va_end(args);

    arg_list_add(list, buf);
    zfree(buf);
}

void arg_list_free(ArgList *list)
{
    for (size_t i = 0; i < list->count; i++)
    {
        zfree(list->args[i]);
    }
    zfree(list->args);
    list->args = NULL;
    list->count = 0;
    list->cap = 0;
}

int arg_run(ArgList *list)
{
    return z_run_command(list->args);
}

void arg_list_add_from_string(ArgList *list, const char *str)
{
    if (!str || !str[0])
    {
        return;
    }

    const char *p = str;
    while (*p)
    {
        while (*p && isspace((unsigned char)*p))
        {
            p++;
        }
        if (!*p)
        {
            break;
        }

        char arg[MAX_PATH_LEN];
        char *d = arg;
        int in_quote = 0;

        while (*p && (in_quote || (!isspace((unsigned char)*p) && *p != '\r')))
        {
            if (*p == '\\' && *(p + 1) == '\"')
            {
                if (d - arg < 4095)
                {
                    *d++ = '\"';
                }
                p += 2;
            }
            else if (*p == '\"')
            {
                in_quote = !in_quote;
                p++;
            }
            else
            {
                if (d - arg < 4095)
                {
                    *d++ = *p++;
                }
                else
                {
                    p++;
                }
            }
        }
        *d = '\0';
        arg_list_add(list, arg);
    }
}

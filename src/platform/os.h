// SPDX-License-Identifier: MIT
#ifndef ZC_PLATFORM_OS_H
#ifndef ZC_ALLOW_INTERNAL
#error "platform/os.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define ZC_PLATFORM_OS_H

#include "lang.h"
#include "arch.h"
#include "../compat/c23_compat.h"

// OS Detection
#ifdef __COSMOPOLITAN__
#include <cosmo.h>
#define z_is_windows() IsWindows()
#else
#if ZC_OS_WINDOWS
#define z_is_windows() 1
#else
#define z_is_windows() 0
#endif
#endif

// System headers
#if ZC_OS_WINDOWS
#include <windows.h>
#include <direct.h>
#include <io.h>
#ifndef PATH_MAX
#define PATH_MAX 260
#endif
#define realpath(N, R) _fullpath((R), (N), PATH_MAX)
#define F_OK 0
#define access _access
#define getcwd _getcwd
#else
#include <unistd.h>
#include <sys/types.h>
#include <limits.h> /* PATH_MAX */
#endif

// Path helpers
// Whether `p`, a path that is not NULL, is absolute.
static inline int z_is_abs_path(const char *p)
{
    if (p[0] == '/')
    {
        return 1;
    }
#if ZC_OS_WINDOWS
    if (p[0] == '\\' || (isalpha((unsigned char)p[0]) && p[1] == ':'))
    {
        return 1;
    }
#endif
    return 0;
}

// Whether `c` separates the parts of a path: `/`, and also `\` on Windows.
static inline int z_is_path_sep(char c)
{
#if ZC_OS_WINDOWS
    return c == '/' || c == '\\';
#else
    return c == '/';
#endif
}

// The separator that opens the first `std` directory of `path` (`/std/`, or `\\std\\` on
// Windows), or NULL.
static inline const char *z_find_std_dir(const char *path)
{
    for (const char *p = path; *p; p++)
    {
        if (z_is_path_sep(p[0]) && strncmp(p + 1, "std", 3) == 0 && z_is_path_sep(p[4]))
        {
            return p;
        }
    }
    return NULL;
}

static inline char *z_path_last_sep(const char *path)
{
    char *last_slash = (char *)strrchr(path, '/');
#if ZC_OS_WINDOWS
    char *last_bs = (char *)strrchr(path, '\\');
    if (last_bs > last_slash)
    {
        return last_bs;
    }
#endif
    return last_slash;
}

static inline const char *z_get_exe_ext(void)
{
#if ZC_OS_WINDOWS
    return ".exe";
#else
    return ".bin";
#endif
}

static inline const char *z_get_null_redirect(void)
{
#if ZC_OS_WINDOWS
    return " > NUL 2>&1";
#else
    return " > /dev/null 2>&1";
#endif
}

static inline const char *z_get_run_prefix(void)
{
#if ZC_OS_WINDOWS
    return "";
#else
    return "./";
#endif
}

static inline const char *z_get_plugin_ext(void)
{
#if ZC_OS_WINDOWS
    return ".dll";
#else
    return ".so";
#endif
}

/**
 * @brief Setup terminal (enable ANSI colors on Windows).
 */
void z_setup_terminal(void);

/**
 * @brief Get wall clock time in seconds.
 */
double z_get_time(void);

/**
 * @brief Get monotonic time in seconds (high precision).
 */
double z_get_monotonic_time(void);

/**
 * @brief Get temporary directory path.
 */
#if !ZC_OS_WINDOWS
ZEN_CONST
#endif
const char *z_get_temp_dir(void);

/**
 * @brief Create a new directory, readable only by the user, under the temporary directory, with
 *        a name that starts with `prefix` and cannot be guessed (mkdtemp on POSIX).
 * @param out Receives the path of the directory.
 * @return 0 on success, -1 otherwise.
 */
int z_make_private_temp_dir(const char *prefix, char *out, size_t size);

/**
 * @brief Remove an empty directory.
 * @return 0 on success, -1 otherwise.
 */
int z_remove_directory(const char *path);

/**
 * @brief Get current process ID.
 */
int z_get_pid(void);

/**
 * @brief Rename a file, replacing the destination if it exists (as POSIX rename() does;
 * on Windows rename() fails when the destination exists).
 * @return 0 on success, -1 with errno set on failure.
 */
int z_rename_replace(const char *from, const char *to);

/**
 * @brief Get the directory of the current executable.
 */
void z_get_executable_path(char *buffer, size_t size);

/**
 * @brief Get the path of the current executable file itself.
 */
void z_get_executable_file(char *buffer, size_t size);

/**
 * @brief Create a directory and the missing ones above it, like `mkdir -p`.
 * @return 0 when the directory exists afterwards, -1 otherwise.
 */
int z_make_directories(const char *path);

/**
 * @brief The directory where zc keeps its caches: $XDG_CACHE_HOME/zenc, or the platform's
 * user cache directory (~/.cache/zenc, ~/Library/Caches/zenc, %LOCALAPPDATA%/zenc).
 * @return NULL when there is no home directory to put it in.
 */
const char *z_get_cache_dir(void);

/**
 * @brief Resolve a path to an absolute path.
 * @param path The path to resolve.
 * @param buffer Buffer to store the absolute path.
 * @param size Size of the buffer.
 */
void z_get_absolute_path(const char *path, char *buffer, size_t size);

/**
 * @brief Check if file descriptor refers to a terminal.
 */
int z_isatty(int fd);

// Console / REPL
void repl_enable_raw_mode(void);
void repl_disable_raw_mode(void);
int repl_read_char(char *c);
/**
 * @brief Wait up to timeout_ms for input.
 * @return Non-zero if repl_read_char would return without blocking.
 */
int repl_input_pending(int timeout_ms);
int repl_get_window_size(int *rows, int *cols);

// Dynamic Library Loading
void *z_dlopen(const char *path);
void *z_dlsym(void *handle, const char *symbol);
void z_dlclose(void *handle);

// OS Helpers
ZEN_CONST const char *z_get_system_name(void);
FILE *z_tmpfile(void);

/**
 * @brief Check if a compiler path/command matches a specific compiler family.
 * @param path The compiler path or command string.
 * @param compiler_name The name to match against (e.g. "gcc", "clang", "tcc", "emcc", "msvc").
 * @return 1 if matched, 0 otherwise.
 */
int z_path_match_compiler(const char *path, const char *compiler_name);

/**
 * @brief Check if a path has a specific extension.
 * @param path The path to check.
 * @param ext The extension to look for (including the dot).
 * @return 1 if matched, 0 otherwise.
 */
int z_path_has_extension(const char *path, const char *ext);

/**
 * @brief Run a command securely without shell interpretation.
 * @param argv NULL-terminated array of arguments.
 * @return Exit code of the process.
 */
int z_run_command(char *const argv[]);

/** @brief The number of processors online (at least 1). */
int z_cpu_count(void);

/**
 * @brief Runs the `count` commands `argvs` (each NULL-terminated, no shell), up to `jobs` at a
 *        time (one after another on Windows), and waits for all of them.
 * @param failed Set, for each command, to 1 when it did not exit with 0 (may be NULL).
 * @return 0 when every command exited with 0; otherwise 1.
 */
int z_run_commands(char *const *const argvs[], int count, int jobs, int *failed);

/**
 * @brief Run a command securely and capture its stdout.
 * @param argv NULL-terminated array of arguments.
 * @param buffer Buffer to store output.
 * @param size Size of the buffer.
 * @return Exit code of the process, or -1 on error.
 */
int z_run_command_capture(char *const argv[], char *buffer, size_t size);

/**
 * @brief Run a command securely and capture its output, with stdin closed.
 *
 * Unlike z_run_command_capture(), the child's stdin is the null device, so it can never
 * read its parent's input (e.g. the LSP protocol stream), and output is read until EOF.
 * @param argv NULL-terminated array of arguments.
 * @param buffer Buffer to store output; longer output is truncated.
 * @param size Size of the buffer.
 * @param capture_stderr If non-zero, stderr is captured into the same buffer.
 * @return Exit code of the process, or -1 on error.
 */
int z_run_command_capture_ex(char *const argv[], char *buffer, size_t size, int capture_stderr);

#endif // ZC_PLATFORM_OS_H

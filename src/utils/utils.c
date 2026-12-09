// SPDX-License-Identifier: MIT

#include "parser.h"
#include "constants.h"
#include "zprep.h"
#include "cmd.h"
#include "platform/os.h"
#include "utils/c_headers.h"
#include "utils/depfile.h"
#include <sys/stat.h>
#include <stdarg.h>

// ** Arena Implementation **
#define ARENA_BLOCK_SIZE (1024 * 1024)

// Every allocation of the compiler comes from the global arena g_arena, after a header of
// XMALLOC_HDR_SIZE bytes (16, to keep the alignment) whose first word is its size, which xrealloc
// reads.
#define XMALLOC_HDR_SIZE 16

#include <time.h>
#include "platform/arch.h"
#include "platform/os.h"

// `size` bytes of the arena after their header, or NULL. A size above half of the address space
// cannot be allocated, and is most likely a count that went below zero (`len - 1` of an empty
// text): adding the header and the arena's own padding to it must not wrap around to a small one.
static void *arena_alloc(size_t size)
{
    if (size > SIZE_MAX / 2)
    {
        return NULL;
    }
    size_t *header = zarena_alloc_align(&g_arena, size + XMALLOC_HDR_SIZE, 16);
    if (!header)
    {
        return NULL;
    }
    header[0] = size;
    header[1] = 0;
    return (char *)header + XMALLOC_HDR_SIZE;
}

void *xmalloc(size_t size)
{
    void *ptr = arena_alloc(size);
    if (!ptr)
    {
        zfatal("xmalloc: out of memory");
        exit(1); // whitelisted
    }
    return ptr;
}

void *xcalloc(size_t n, size_t size)
{
    void *ptr = size && n > SIZE_MAX / size ? NULL : arena_alloc(n * size);
    if (!ptr)
    {
        zfatal("xcalloc: out of memory");
        exit(1); // whitelisted
    }
    memset(ptr, 0, n * size);
    return ptr;
}

void *xrealloc(void *ptr, size_t new_size)
{
    if (!ptr)
    {
        return xmalloc((size_t)(new_size));
    }

    // Header is XMALLOC_HDR_SIZE bytes before the returned pointer
    size_t *header = (size_t *)(void *)((char *)ptr - XMALLOC_HDR_SIZE);
    size_t old_size = header[0];

    if (new_size <= old_size)
    {
        return ptr;
    }

    void *new_ptr = xmalloc((size_t)(new_size));
    memcpy(new_ptr, ptr, (size_t)(old_size));
    return new_ptr;
}

char *xstrdup(const char *s)
{
    if (!s)
    {
        zfatal("xstrdup(NULL)");
    }
    size_t len = strlen(s);
    char *d = xmalloc((size_t)(len + 1));
    memcpy(d, s, (size_t)(len));
    d[len] = 0;
    return d;
}

char *sanitize_path_for_c_string(const char *path)
{
    if (!path)
    {
        return NULL;
    }
    char *sanitized = xstrdup(path);
    for (int i = 0; sanitized[i]; i++)
    {
        if (sanitized[i] == '\\')
        {
            sanitized[i] = '/';
        }
    }
    return sanitized;
}

// Drops the "." and ".." components of a path without touching the filesystem.
static char *collapse_dot_segments(const char *path)
{
    char *out = xmalloc(strlen(path) + 2);
    size_t len = 0;
    int absolute = path[0] == '/';
    if (absolute)
    {
        out[len++] = '/';
    }
    size_t root = len; // ".." never removes what is before this

    const char *p = path;
    while (*p)
    {
        while (*p == '/')
        {
            p++;
        }
        const char *seg = p;
        while (*p && *p != '/')
        {
            p++;
        }
        size_t seg_len = (size_t)(p - seg);
        if (seg_len == 0 || (seg_len == 1 && seg[0] == '.'))
        {
            continue;
        }
        if (seg_len == 2 && seg[0] == '.' && seg[1] == '.')
        {
            size_t last = len;
            while (last > root && out[last - 1] != '/')
            {
                last--;
            }
            int last_is_dotdot = len - last == 2 && out[last] == '.' && out[last + 1] == '.';
            if (len > root && !last_is_dotdot)
            {
                len = last > root ? last - 1 : root;
                continue;
            }
            if (absolute)
            {
                continue; // "/.." is "/"
            }
        }
        if (len > root)
        {
            out[len++] = '/';
        }
        memcpy(out + len, seg, seg_len);
        len += seg_len;
    }
    if (len == 0)
    {
        out[len++] = '.';
    }
    out[len] = '\0';
    return out;
}

// The resolved path names the module, so two spellings of one file must give the same string.
// realpath() already gives that for files on disk, but Cosmopolitan returns the paths inside
// the executable's own zip (/zip/std/./core.zc) as they are, which imported std modules twice.
static char *z_realpath_arena(const char *path)
{
    char *real = realpath(path, NULL);
    if (real)
    {
        char *res = collapse_dot_segments(real);
        libc_free(real);
        return res;
    }
    return collapse_dot_segments(path);
}

static int is_std_import(const char *fn)
{
    return strncmp(fn, "std/", 4) == 0 || strncmp(fn, "./std/", 6) == 0;
}

static void maybe_lock_std_root(CompilerConfig *cfg, const char *resolved)
{
    if (cfg->std_locked || !resolved)
    {
        return;
    }
    const char *std_pos = z_find_std_dir(resolved);
    if (!std_pos)
    {
        return;
    }
    size_t root_len = (size_t)(std_pos - resolved);
    if (root_len >= sizeof(cfg->std_root))
    {
        return;
    }
    memcpy(cfg->std_root, resolved, (size_t)(root_len));
    cfg->std_root[root_len] = '\0';
    cfg->std_locked = 1;
}

/* * Helper: try to resolve fn at a given search directory, also trying
 * fn/mod.zc and fn/mod.zenc for directory-as-module resolution.
 * Uses stat() to ensure we only match regular files, not directories. */
static char *try_resolve_at(const char *search_dir, const char *fn, CompilerConfig *cfg)
{
    char path[MAX_PATH_LEN];
    struct stat st;

    // Try the exact path first
    snprintf(path, sizeof(path), "%s/%s", search_dir, fn);
    if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
    {
        char *resolved = z_realpath_arena(path);
        maybe_lock_std_root(cfg, resolved);
        return resolved;
    }

    // Not found — try as a directory with mod.zc / mod.zenc
    if (strlen(fn) < MAX_PATH_LEN - 20)
    {
        char modpath[MAX_PATH_LEN];

        snprintf(modpath, sizeof(modpath), "%s/%s/mod.zc", search_dir, fn);
        if (stat(modpath, &st) == 0 && S_ISREG(st.st_mode))
        {
            char *resolved = z_realpath_arena(modpath);
            maybe_lock_std_root(cfg, resolved);
            return resolved;
        }

        snprintf(modpath, sizeof(modpath), "%s/%s/mod.zenc", search_dir, fn);
        if (stat(modpath, &st) == 0 && S_ISREG(st.st_mode))
        {
            char *resolved = z_realpath_arena(modpath);
            maybe_lock_std_root(cfg, resolved);
            return resolved;
        }
    }

    return NULL;
}

// z_resolve_path's search: the file `fn` names, in the first directory that has it.
typedef struct
{
    const char *fn;
    CompilerConfig *cfg;
    char *resolved;
} ResolveSearch;

static int resolve_in_dir(const char *dir, void *data)
{
    ResolveSearch *search = data;
    search->resolved = try_resolve_at(dir, search->fn, search->cfg);
    return search->resolved != NULL;
}

char *z_resolve_path(const char *fn, const char *relative_to, CompilerConfig *cfg)
{
    if (!fn)
    {
        return NULL;
    }

    char path[MAX_PATH_LEN];

    // 1. Absolute path
    if (z_is_abs_path(fn))
    {
        struct stat st;
        if (stat(fn, &st) == 0 && S_ISREG(st.st_mode))
        {
            return z_realpath_arena(fn);
        }
        // Try as a directory with mod.zc / mod.zenc
        snprintf(path, sizeof(path), "%s/mod.zc", fn);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
        {
            return z_realpath_arena(path);
        }
        snprintf(path, sizeof(path), "%s/mod.zenc", fn);
        if (stat(path, &st) == 0 && S_ISREG(st.st_mode))
        {
            return z_realpath_arena(path);
        }
        return NULL;
    }

    ResolveSearch search = {fn, cfg, NULL};
    z_import_search_dirs(fn, relative_to, cfg, resolve_in_dir, &search);
    return search.resolved;
}

void z_import_search_dirs(const char *fn, const char *relative_to, CompilerConfig *cfg,
                          int (*visit)(const char *dir, void *data), void *data)
{
    // If std library location is locked and this is a std import,
    // only search the locked location — skip other paths entirely.
    if (cfg->std_locked && is_std_import(fn))
    {
        visit(cfg->std_root, data);
        return;
    }

    // 1. Relative to current file
    if (relative_to)
    {
        char *dir = xstrdup(relative_to);
        char *last_slash = z_path_last_sep(dir);
        if (last_slash)
        {
            *last_slash = 0;
            int found = visit(dir, data);
            zfree(dir);
            if (found)
            {
                return;
            }
        }
        else
        {
            zfree(dir);
        }
    }

    // 2. Current directory
    if (visit(".", data))
    {
        return;
    }

    // 3. Include paths (-I)
    for (size_t i = 0; i < cfg->include_paths.length; i++)
    {
        if (visit(cfg->include_paths.data[i], data))
        {
            return;
        }
    }

    // 4. Root path (ZC_ROOT): with std/ (for stdlib modules like "slice.zc"), and as it is.
    if (cfg->root_path)
    {
        char std_path[MAX_PATH_LEN];
        snprintf(std_path, sizeof(std_path), "%s/std", cfg->root_path);
        if (visit(std_path, data) || visit(cfg->root_path, data))
        {
            return;
        }
    }

    // 5. System paths — only search if std library isn't locked yet.
    if (!cfg->std_locked)
    {
#ifdef ZEN_SHARE_DIR
        const char *system_paths[] = {ZEN_SHARE_DIR, "/usr/local/share/zenc", "/usr/share/zenc"};
        int sys_count = 3;
#else
        const char *system_paths[] = {"/usr/local/share/zenc", "/usr/share/zenc"};
        int sys_count = 2;
#endif

        for (int i = 0; i < sys_count; i++)
        {
            // As it is, and with std/.
            char sstd[MAX_PATH_LEN];
            snprintf(sstd, sizeof(sstd), "%s/std", system_paths[i]);
            if (visit(system_paths[i], data) || visit(sstd, data))
            {
                return;
            }
        }
    }
}

char *load_file(const char *fn, const char *relative_to, CompilerConfig *cfg)
{
    char *resolved = z_resolve_path(fn, relative_to, cfg);
    if (!resolved)
    {
        return NULL;
    }

    FILE *f = fopen(resolved, "rb");
    if (!f)
    {
        return NULL;
    }
    fseek(f, 0, SEEK_END);
    long l = ftell(f);
    if (l < 0)
    {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *b = xmalloc((size_t)(l + 1));
    if (fread(b, 1, (size_t)(l), f) != (size_t)(l))
    {
        zfree(b);
        fclose(f);
        return NULL;
    }
    b[l] = 0;
    fclose(f);
    depfile_note(cfg, resolved);
    return b;
}

// ** Global Memory Arena **
zarena g_arena = {0};

// Appends `prefix` and `val` (either may be NULL) after a space, as they are, cut to what
// fits (with a warning) and never past `max_size`. (Once the buffer was exactly full, the
// space it didn't add was still counted, and the rest was appended unbounded.)
static void append_text(char *dest, size_t max_size, const char *prefix, const char *val)
{
    size_t current_len = strlen(dest);
    if (current_len + 1 >= max_size)
    {
        zwarn("Build flags exceed %zu bytes; '%s%s' left out", max_size - 1, prefix ? prefix : "",
              val ? val : "");
        return;
    }
    size_t room = max_size - 1 - current_len;
    char *end = dest + current_len;
    int cut = 0;
    if (current_len > 0 && dest[current_len - 1] != ' ')
    {
        *end++ = ' ';
        room--;
    }
    const char *parts[2] = {prefix, val};
    for (int k = 0; k < 2; k++)
    {
        size_t len = parts[k] ? strlen(parts[k]) : 0;
        if (len > room)
        {
            len = room;
            cut = 1;
        }
        memcpy(end, parts[k] ? parts[k] : "", len);
        end += len;
        room -= len;
    }
    *end = '\0';
    if (cut)
    {
        zwarn("Build flags exceed %zu bytes; '%s%s' cut short", max_size - 1, prefix ? prefix : "",
              val ? val : "");
    }
}

// Appends `prefix` and `val` (either may be NULL) as one flag. arg_list_add_from_string splits
// the flags at spaces later, so a flag with a space or a quote in it is written in quotes,
// with `\"` for each quote: `-I"my dir"` reaches the C compiler as `-Imy dir`.
void append_flag(char *dest, size_t max_size, const char *prefix, const char *val)
{
    const char *parts[2] = {prefix ? prefix : "", val ? val : ""};
    size_t length = strlen(parts[0]) + strlen(parts[1]);
    char *flag = xmalloc(length * 2 + 3);
    char *end = flag;
    int quoted = strpbrk(parts[0], " \t\n\v\f\r\"") || strpbrk(parts[1], " \t\n\v\f\r\"");
    if (quoted)
    {
        *end++ = '"';
    }
    for (int k = 0; k < 2; k++)
    {
        for (const char *c = parts[k]; *c; c++)
        {
            if (*c == '"')
            {
                *end++ = '\\';
            }
            *end++ = *c;
        }
    }
    if (quoted)
    {
        // Before the backslashes it ends with, if any: `\"` would be read as a quote.
        char *close = end;
        while (close > flag + 1 && close[-1] == '\\')
        {
            close--;
        }
        memmove(close + 1, close, (size_t)(end - close));
        *close = '"';
        end++;
    }
    *end = '\0';
    append_text(dest, max_size, flag, NULL);
}

// Appends `flags`, which may hold several flags separated by spaces, as they are written:
// the value of `//> cflags:` or `//> link:`, or what pkg-config prints.
void append_flag_list(char *dest, size_t max_size, const char *flags)
{
    append_text(dest, max_size, flags, NULL);
}

void str_join(char *out, size_t size, const char *const *parts, const char *sep)
{
    out[0] = '\0';
    const char *const *p = parts;
    while (p && *p)
    {
        if (p != parts)
        {
            strncat(out, sep, size - strlen(out) - 1);
        }
        strncat(out, *p, size - strlen(out) - 1);
        p++;
    }
}

int str_appendf(char *buf, size_t size, size_t *used, const char *fmt, ...)
{
    if (*used >= size)
    {
        *used = size - 1;
        return 0;
    }
    va_list args;
    va_start(args, fmt);
    int written = vsnprintf(buf + *used, size - *used, fmt, args);
    va_end(args);
    if (written < 0)
    {
        buf[*used] = '\0';
        return 0;
    }
    if ((size_t)written >= size - *used)
    {
        *used = size - 1;
        return 0;
    }
    *used += (size_t)written;
    return 1;
}

// Helper for environment expansion
static void expand_env_vars(char *dest, size_t dest_size, const char *src)
{
    char *d = dest;
    const char *s = src;
    size_t remaining = dest_size - 1;

    while (*s && remaining > 0)
    {
        if (*s == '$' && *(s + 1) == '{')
        {
            const char *end = (char *)strchr(s + 2, '}');
            if (end)
            {
                char var_name[MAX_VAR_NAME_LEN];
                ptrdiff_t len = end - (s + 2);
                if (len < MAX_VAR_NAME_LEN - 1)
                {
                    strncpy(var_name, s + 2, (size_t)(len));
                    var_name[len] = 0;
                    char *val = getenv(var_name);
                    if (val)
                    {
                        size_t val_len = strlen(val);
                        if (val_len < remaining)
                        {
                            strncpy(d, val, (size_t)(remaining));
                            d += val_len;
                            remaining -= val_len;
                            s = end + 1;
                            continue;
                        }
                    }
                }
            }
        }
        *d++ = *s++;
        remaining--;
    }
    *d = 0;
}

// Helper to determine active OS
static int is_os_active(const char *os_name)
{
    if (0 == strcmp(os_name, "linux"))
    {
#if ZC_OS_LINUX
        return 1;
#else
        return 0;
#endif
    }
    else if (0 == strcmp(os_name, "windows"))
    {
#if ZC_OS_WINDOWS
        return 1;
#else
        return 0;
#endif
    }
    else if (0 == strcmp(os_name, "macos") || 0 == strcmp(os_name, "darwin"))
    {
#if ZC_OS_MACOS
        return 1;
#else
        return 0;
#endif
    }
    return 0;
}

// Applies `${VAR}` expansion and the optional OS prefix (`linux:`, `windows:`, `macos:`,
// `darwin:`) to the text that follows `//>`, and writes the directive itself
// (e.g. "include: ./path") into `out`. Returns 0 when the directive targets another OS.
int resolve_build_directive(const char *raw, char *out, size_t out_size)
{
    char line[2048];
    expand_env_vars(line, sizeof(line), raw);

    const char *directive = line;
    char *colon = (char *)strchr(line, ':');
    if (colon)
    {
        *colon = 0; // split the string temporarily
        if (0 == strcmp(line, "linux") || 0 == strcmp(line, "windows") ||
            0 == strcmp(line, "macos") || 0 == strcmp(line, "darwin"))
        {
            if (!is_os_active(line))
            {
                return 0;
            }
            directive = colon + 1;
            while (*directive && isspace((unsigned char)*directive))
            {
                directive++;
            }
        }
        else
        {
            // Not an OS prefix, restore the colon
            *colon = ':';
        }
    }

    snprintf(out, out_size, "%s", directive);
    return 1;
}

int is_safe_pkg_config_spec(const char *libs)
{
    // Only package names are allowed: words of alphanumeric characters and '-', '_', '.', '+',
    // separated by spaces. A word that starts with '-' would be an option of pkg-config
    // (`--define-variable=...`), not a package.
    if (!libs || !*libs)
    {
        return 0;
    }
    for (int i = 0; libs[i]; i++)
    {
        if (!isalnum((unsigned char)libs[i]) && libs[i] != '-' && libs[i] != '_' &&
            libs[i] != ' ' && libs[i] != '.' && libs[i] != '+')
        {
            return 0;
        }
        if (libs[i] == '-' && (i == 0 || libs[i - 1] == ' '))
        {
            return 0;
        }
    }
    return 1;
}

const char *path_from_file_dir(const char *base_dir, const char *word, char *out, size_t out_size)
{
    struct stat st;
    if (!base_dir || !base_dir[0] || z_is_abs_path(word) || word[0] == '-')
    {
        return word;
    }
    c_headers_join_path(base_dir, word, out, out_size);
    return stat(out, &st) == 0 ? out : word;
}

// `value`, what a `//> link:` gives the linker, with each path in it from `base_dir`
// (path_from_file_dir): `impl.c` beside the file, as one flag (append_flag) though the file's
// directory may have a space in it. Flags, quoted words and spacing are as written.
static void link_value_from_file_dir(const char *base_dir, const char *value, char *out,
                                     size_t out_size)
{
    out[0] = '\0';
    for (const char *p = value; *p;)
    {
        size_t len = 0;
        while (p[len] && isspace((unsigned char)p[len]) == isspace((unsigned char)*p))
        {
            len++;
        }
        char word[MAX_PATH_LEN], joined[MAX_PATH_LEN * 2];
        snprintf(word, sizeof(word), "%.*s", (int)len, p);
        const char *path = word;
        if (!isspace((unsigned char)*p) && !strpbrk(word, "\"'"))
        {
            path = path_from_file_dir(base_dir, word, joined, sizeof(joined));
        }
        if (path == joined)
        {
            append_flag(out, out_size, NULL, joined);
        }
        else
        {
            size_t used = strlen(out);
            str_appendf(out, out_size, &used, "%s", word);
        }
        p += len;
    }
}

// Appends `prefix` followed by each word of `value` (separated by spaces) to the flags in `dst`,
// as `//> include:`, `lib:` and `framework:` do with -I, -L and -framework; a word is a path from
// `base_dir` (path_from_file_dir).
static void append_prefixed_words(char *dst, size_t dst_size, const char *value, const char *prefix,
                                  const char *base_dir)
{
    const char *dp = value;
    while (*dp)
    {
        while (*dp && isspace((unsigned char)*dp))
        {
            dp++;
        }
        if (!*dp)
        {
            break;
        }

        char word[MAX_PATH_LEN];
        size_t len = 0;
        while (*dp && !isspace((unsigned char)*dp))
        {
            if (len < sizeof(word) - 1)
            {
                word[len++] = *dp;
            }
            dp++;
        }
        word[len] = '\0';

        char joined[MAX_PATH_LEN * 2];
        if (path_from_file_dir(base_dir, word, joined, sizeof(joined)) == joined)
        {
            // One flag, though the file's directory may have a space in it.
            append_flag(dst, dst_size, prefix, joined);
            continue;
        }
        char flag[MAX_PATH_LEN + 32];
        snprintf(flag, sizeof(flag), "%s%s", prefix, word);
        append_flag_list(dst, dst_size, flag);
    }
}

void scan_build_directives(ParserContext *ctx, const char *src)
{
    scan_file_build_directives(ctx, src, NULL);
}

void scan_file_build_directives(ParserContext *ctx, const char *src, const char *path)
{
    char base_dir[MAX_PATH_LEN] = "";
    if (path)
    {
        c_headers_directory_of(path, base_dir, sizeof(base_dir));
    }
    ZenCompiler *compiler = ctx->compiler;
    // Without a compiler (the language server) there is no build for the flags to go to.
    if (!compiler)
    {
        return;
    }
    const char *p = src;
    while (*p)
    {
        if (p[0] == '/' && p[1] == '/' && p[2] == '>')
        {
            p += 3;
            while (*p && isspace((unsigned char)*p) && *p != '\n')
            {
                p++;
            }

            const char *start = p;
            int len = 0;
            while (p[len] && p[len] != '\n')
            {
                len++;
            }

            char raw_line[2048];
            if (len >= 2047)
            {
                len = 2047;
            }
            strncpy(raw_line, start, (size_t)(len));
            raw_line[len] = 0;

            // Strip trailing \r (Windows CRLF)
            size_t rlen = strlen(raw_line);
            while (rlen > 0 && (raw_line[rlen - 1] == '\r' || raw_line[rlen - 1] == '\n' ||
                                isspace((unsigned char)raw_line[rlen - 1])))
            {
                raw_line[--rlen] = 0;
            }

            char line[2048];
            if (!resolve_build_directive(raw_line, line, sizeof(line)))
            {
                // OS specified but not active, skip this directive completely
                goto next_line;
            }
            char *directive = line;

            char *directive_val = NULL;
            // Process Directive
            if (0 == strncmp(directive, "link:", 5))
            {
                directive_val = directive + 5;
                while (*directive_val && isspace((unsigned char)*directive_val))
                {
                    directive_val++;
                }
                char link_value[MAX_PATH_LEN * 4];
                link_value_from_file_dir(base_dir, directive_val, link_value, sizeof(link_value));
                append_flag_list(compiler->link_flags, sizeof(compiler->link_flags), link_value);
            }
            else if (0 == strncmp(directive, "cflags:", 7))
            {
                directive_val = directive + 7;
                while (*directive_val && isspace((unsigned char)*directive_val))
                {
                    directive_val++;
                }
                append_flag_list(compiler->cflags, sizeof(compiler->cflags), directive_val);
            }
            else if (0 == strncmp(directive, "include:", 8))
            {
                append_prefixed_words(compiler->cflags, sizeof(compiler->cflags), directive + 8,
                                      "-I", base_dir);
            }
            else if (strncmp(directive, "lib:", 4) == 0)
            {
                append_prefixed_words(compiler->link_flags, sizeof(compiler->link_flags),
                                      directive + 4, "-L", base_dir);
            }
            else if (strncmp(directive, "framework:", 10) == 0)
            {
                append_prefixed_words(compiler->link_flags, sizeof(compiler->link_flags),
                                      directive + 10, "-framework ", NULL);
            }
            else if (strncmp(directive, "define:", 7) == 0)
            {
                directive_val = directive + 7;
                while (*directive_val && isspace((unsigned char)*directive_val))
                {
                    directive_val++;
                }

                char *dp = directive_val;
                while (*dp)
                {
                    while (*dp && isspace((unsigned char)*dp))
                    {
                        dp++;
                    }
                    if (!*dp)
                    {
                        break;
                    }

                    char def_val[MAX_ERROR_MSG_LEN];
                    char *d = def_val;
                    while (*dp && !isspace((unsigned char)*dp))
                    {
                        if (d - def_val < 1023)
                        {
                            *d++ = *dp++;
                        }
                        else
                        {
                            dp++;
                        }
                    }
                    *d = '\0';

                    // As written: a quote in it is read by arg_list_add_from_string, as before.
                    char define_flag[sizeof(def_val) + 2];
                    snprintf(define_flag, sizeof(define_flag), "-D%s", def_val);
                    append_flag_list(compiler->cflags, sizeof(compiler->cflags), define_flag);

                    char *name = xstrdup(def_val);
                    char *eq = (char *)strchr(name, '=');
                    if (eq)
                    {
                        *eq = '\0';
                    }
                    zvec_push_Str(&ctx->config->cfg_defines, name);
                }
            }
            else if (0 == strncmp(directive, "shell:", 6))
            {
                directive_val = directive + 6;
                while (*directive_val && isspace((unsigned char)*directive_val))
                {
                    directive_val++;
                }
                zwarn("Security Alert: Execution of 'shell:' directive (%s) was BLOCKED by default "
                      "to prevent Remote Code Execution.",
                      directive_val);
                // Intentionally ignored system() call for security reasons
            }
            else if (strncmp(directive, "get:", 4) == 0)
            {
                char *url = directive + 4;
                while (*url && isspace((unsigned char)*url))
                {
                    url++;
                }
                zwarn("Security Alert: Execution of 'get:' directive (%s) was BLOCKED. Please "
                      "download external dependencies manually.",
                      url);
                // Intentionally ignored external network hit for security reasons
            }
            else if (strncmp(directive, "pkg-config:", 11) == 0)
            {
                char *libs = directive + 11;

                if (!is_safe_pkg_config_spec(libs))
                {
                    zwarn("Security Alert: Execution of 'pkg-config:' directive (%s) was BLOCKED: "
                          "it takes package names only.",
                          libs);
                }
                else
                {
                    ArgList args;
                    arg_list_init(&args);
                    arg_list_add(&args, "pkg-config");
                    arg_list_add(&args, "--cflags");
                    arg_list_add_from_string(&args, libs);

                    char buf[MAX_ERROR_MSG_LEN];
                    if (z_run_command_capture(args.args, buf, sizeof(buf)) == 0)
                    {
                        size_t l = strlen(buf);
                        if (l > 0 && buf[l - 1] == '\n')
                        {
                            buf[l - 1] = 0;
                        }
                        append_flag_list(compiler->cflags, sizeof(compiler->cflags), buf);
                    }
                    arg_list_free(&args);

                    arg_list_init(&args);
                    arg_list_add(&args, "pkg-config");
                    arg_list_add(&args, "--libs");
                    arg_list_add_from_string(&args, libs);

                    if (z_run_command_capture(args.args, buf, sizeof(buf)) == 0)
                    {
                        size_t l = strlen(buf);
                        if (l > 0 && buf[l - 1] == '\n')
                        {
                            buf[l - 1] = 0;
                        }
                        append_flag_list(compiler->link_flags, sizeof(compiler->link_flags), buf);
                    }
                    arg_list_free(&args);
                }
            }
            else
            {
                zwarn("Unknown build directive: '%s'", directive);
            }

            p += len;
        }
    next_line:
        while (*p && *p != '\n')
        {
            p++;
        }
        if (*p == '\n')
        {
            p++;
        }
    }
}

// Levenshtein distance for "did you mean?" suggestions.
int levenshtein(const char *s1, const char *s2)
{
    size_t len1 = strlen(s1);
    size_t len2 = strlen(s2);

    // Quick optimization.
    if (len1 > len2 ? len1 - len2 > 3 : len2 - len1 > 3)
    {
        return 999;
    }

    // Use a single-dimensional array to avoid VLA stack overflow
    int *matrix = malloc((size_t)(len1 + 1) * (size_t)(len2 + 1) * sizeof(int));
    if (!matrix)
    {
        return 999;
    }

#define MATRIX(i, j) matrix[(i) * (len2 + 1) + (j)]

    for (size_t i = 0; i <= len1; i++)
    {
        MATRIX(i, 0) = (int)i;
    }
    for (size_t j = 0; j <= len2; j++)
    {
        MATRIX(0, j) = (int)j;
    }

    for (size_t i = 1; i <= len1; i++)
    {
        for (size_t j = 1; j <= len2; j++)
        {
            int cost = (s1[i - 1] == s2[j - 1]) ? 0 : 1;
            int del = MATRIX(i - 1, j) + 1;
            int ins = MATRIX(i, j - 1) + 1;
            int sub = MATRIX(i - 1, j - 1) + cost;

            MATRIX(i, j) = (del < ins) ? del : ins;
            if (sub < MATRIX(i, j))
            {
                MATRIX(i, j) = sub;
            }
        }
    }

    int result = MATRIX(len1, len2);
    zfree(matrix);
    return result;
}

char *z_basename(const char *path)
{
    if (!path)
    {
        return NULL;
    }
    const char *last_slash = (char *)strrchr(path, '/');
    const char *last_bslash = (char *)strrchr(path, '\\');
    const char *last_sep = last_slash > last_bslash ? last_slash : last_bslash;
    if (last_sep)
    {
        return xstrdup(last_sep + 1);
    }
    return xstrdup(path);
}

char *z_strip_ext(const char *filename)
{
    if (!filename)
    {
        return NULL;
    }
    char *res = xstrdup(filename);
    if (!res)
    {
        return NULL;
    }
    char *last_dot = (char *)strrchr(res, '.');
    if (last_dot)
    {
        *last_dot = '\0';
    }
    return res;
}

// SPDX-License-Identifier: MIT
#ifndef UTILS_UTILS_H
#define UTILS_UTILS_H

/**
 * @file utils/utils.h
 * @brief Utility functions declared in zprep.h but defined in utils.c.
 *
 * Files that need these functions should include this header directly
 * instead of relying on the transitive include through zprep.h.
 */

#include <stddef.h>
#include "../compat/c23_compat.h"

struct ParserContext;
struct CompilerConfig;
struct zarena;
struct ASTNode;

char *z_resolve_path(const char *fn, const char *relative_to, struct CompilerConfig *cfg);
/**
 * @brief Calls `visit` with each directory an import of `fn` (from the file `relative_to`) is
 *        looked for in, in the order z_resolve_path tries them, until `visit` returns non-zero:
 *        the importing file's directory, `.`, the -I paths, ZC_ROOT (and its std/), the system
 *        paths (and their std/). With the std library located, a `std/` import only looks there.
 *        `fn` is not absolute.
 */
void z_import_search_dirs(const char *fn, const char *relative_to, struct CompilerConfig *cfg,
                          int (*visit)(const char *dir, void *data), void *data);
char *load_file(const char *fn, const char *relative_to, struct CompilerConfig *cfg);
char *sanitize_path_for_c_string(const char *path);
char *z_basename(const char *path);
char *z_strip_ext(const char *filename);
void append_flag(char *dest, size_t max_size, const char *prefix, const char *val);
void append_flag_list(char *dest, size_t max_size, const char *flags);
/** Joins the NULL-terminated `parts` (or none, if NULL) with `sep` into `out`, which
 *  holds `size` bytes (size > 0). The result is cut to fit and always terminated. */
void str_join(char *out, size_t size, const char *const *parts, const char *sep);
/** Appends formatted text to `buf` (of `size` bytes, size > 0, `*used` of them taken), cut to
 *  fit and always terminated. `*used` never goes past `size - 1`, so it can be passed on to the
 *  next call: using what snprintf returns instead overflows once the text is cut.
 *  Returns 0 if the text did not fit. */
ZEN_FORMAT_PRINTF(4, 5) int str_appendf(char *buf, size_t size, size_t *used, const char *fmt, ...);
/// `word`, a path a file writes (in a `//>` directive, in `@link`), as it is used: from
/// `base_dir` (the directory of that file, or NULL) when it is relative and names something
/// there, as C's paths are; else as written, from where zc runs. `out` holds the joined path.
const char *path_from_file_dir(const char *base_dir, const char *word, char *out, size_t out_size);
void scan_build_directives(struct ParserContext *ctx, const char *src);
/// The //> directives of `src`, the text of the file at `path`: a relative `include:` or `lib:`
/// directory is taken from that file's directory when it is there. `path` may be NULL.
void scan_file_build_directives(struct ParserContext *ctx, const char *src, const char *path);
int resolve_build_directive(const char *raw, char *out, size_t out_size);
int is_safe_pkg_config_spec(const char *libs);
int levenshtein(const char *s1, const char *s2);
void load_all_configs(struct CompilerConfig *cfg);

#endif // UTILS_UTILS_H

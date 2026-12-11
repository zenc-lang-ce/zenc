// SPDX-License-Identifier: MIT
#ifndef DEPFILE_H
#ifndef ZC_ALLOW_INTERNAL
#error "utils/depfile.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define DEPFILE_H

/**
 * @file depfile.h
 * @brief `--depfile`: the files a compilation read, written as a Make rule for the build
 * system that runs zc, which cannot know them otherwise (what a file imports is zc's to say).
 */

struct CompilerConfig;

/// Remembers that the compilation read `path`. Every reader of an input calls it: the sources,
/// embedded files, C headers, configuration files and plugins. Nothing without `--depfile`.
void depfile_note(struct CompilerConfig *cfg, const char *path);

/// Writes `target: <every file noted>` to the file `--depfile` named, as absolute paths in
/// Make syntax. Returns 0, or -1 when the file cannot be written.
int depfile_write(const struct CompilerConfig *cfg, const char *target);

#endif

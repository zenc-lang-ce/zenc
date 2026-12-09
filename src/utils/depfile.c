// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "depfile.h"
#include "../arena.h"
#include "../compiler_config.h"
#include "../platform/os.h"
#include "c_headers.h"

void depfile_note(CompilerConfig *cfg, const char *path)
{
    if (!cfg || !cfg->depfile || !path)
    {
        return;
    }
    // Absolute: the build system reads the rule from its own directory, not from zc's. A file
    // is read under several names (`a.zc`, `./a.zc`, through a link), and listed once.
    char *real = realpath(path, NULL);
    if (!real)
    {
        return;
    }
    // A library the system found by its name alone is no file here, and a rule that names a
    // file that does not exist is never up to date. (Windows gives a full path for any name.)
    if (c_headers_is_regular_file(real))
    {
        zvec_push_Str(&cfg->depfile_inputs, xstrdup(real));
    }
    libc_free(real);
}

// Make has no escape for a line break in a file name; the other characters it reads as
// syntax are escaped the way the C compilers do it. `\` becomes `/`, which Windows takes too:
// Make and Ninja read `\` as the start of an escape.
static void write_path(FILE *out, const char *path)
{
    for (const char *p = path; *p; p++)
    {
        if (*p == '\\')
        {
            fputc('/', out);
            continue;
        }
        if (*p == '$')
        {
            fputc('$', out);
        }
        else if (*p == ' ' || *p == '#')
        {
            fputc('\\', out);
        }
        fputc(*p, out);
    }
}

static int compare_paths(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

int depfile_write(const CompilerConfig *cfg, const char *target)
{
    FILE *out = fopen(cfg->depfile, "wb");
    if (!out)
    {
        return -1;
    }
    // Sorted: the same program gives the same file, whatever order its imports were read in.
    char **paths = cfg->depfile_inputs.data;
    size_t count = cfg->depfile_inputs.length;
    if (count > 0)
    {
        qsort(paths, count, sizeof(char *), compare_paths);
    }
    write_path(out, target);
    fputc(':', out);
    for (size_t i = 0; i < count; i++)
    {
        if (i > 0 && strcmp(paths[i], paths[i - 1]) == 0)
        {
            continue;
        }
        fputs(" \\\n  ", out);
        write_path(out, paths[i]);
    }
    fputc('\n', out);
    return fclose(out) == 0 ? 0 : -1;
}

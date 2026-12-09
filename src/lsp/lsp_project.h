// SPDX-License-Identifier: MIT
#ifndef LSP_PROJECT_H
#ifndef ZC_ALLOW_INTERNAL
#error "lsp/lsp_project.h is internal to Zen C. Include the appropriate public header instead."
#endif

#define LSP_PROJECT_H

#include "parser.h"
#include "lsp_index.h"
#include "lsp_protocol.h"
struct cJSON;

/**
 * @brief Represents a tracked file in the LSP project.
 */
/// A file that a file imports.
typedef struct
{
    char *path;  ///< Resolved as the parser resolves it.
    char *alias; ///< `geo` of `import "geo.zc" as geo`; NULL without one, or with `as *`.
} FileImport;

typedef struct ProjectFile
{
    char *path; ///< Absolute file path: what identifies the file.
    /// The path an import that finds it resolves it to, its real path (/tmp is /private/tmp on
    /// macOS), read while it was on disk: what the files that imported it name once it is gone.
    char *imported_path;
    char *uri;       ///< Its file:// URI, percent-encoded, as responses give it (lsp_path_to_uri).
    char *source;    ///< Cached source content (in-memory).
    ASTNode *ast;    ///< Cached AST for semantic analysis.
    LSPIndex *index; ///< File-specific symbol index.
    /// 1 for a module only imported from outside the workspace (the standard library): go to
    /// definition and hover reach it, references, rename and workspace symbols leave it out.
    int is_external;
    /// The generic impls (`impl Vec<T>`) and functions (`fn id<T>`) its last parse declared:
    /// templates, not nodes of `ast`.
    ASTNode **generic_impls;
    int generic_impl_count;
    ASTNode **generic_functions;
    int generic_function_count;
    /// The type names its last parse read in it that name no type it sees, newest first: no type
    /// of the program, or one that only files it does not import declare. A C header may still
    /// declare them.
    TypeUsage *unknown_types;
    /// The files its text imports, in the order written.
    FileImport *imports;
    int import_count;
    /// The head of the project's generic instances at the end of this file's last check. Its
    /// next check typechecks the instances above it, plus the ones whose body is this file.
    ASTNode *instantiations_checked;
    struct ProjectFile *next;
} ProjectFile;

/**
 * @brief Global state for the Language Server Project.
 */
typedef struct
{
    ParserContext *ctx;
    ProjectFile *files;        ///< List of tracked open files.
    char *root_path;           ///< Project root directory.
    zvec_Str exclude_patterns; ///< `exclude` of zenc.server.json, in .gitignore syntax.
    int use_gitignore;         ///< `use_gitignore` of zenc.server.json (default 1).
    /// `files` by path (lsp_project_get_file_by_path).
    zmap_FileByPath files_by_path;
} LSPProject;

// Global project instance
extern LSPProject *g_project;

// The compiler the server works with: set once by lsp_main(), read by projects and
// the C header support.
void lsp_set_compiler(ZenCompiler *compiler);
ZenCompiler *lsp_compiler(void);

// Initialize the project with a root directory
void lsp_project_init(const char *root_path);

// Perform full project indexing
void lsp_project_index_workspace(void);

// The path of a file:// URI as a client writes it: without the scheme, percent-decoded, and
// without the `/` before a Windows drive (`file:///C:/x` is `C:/x`). Any other URI is copied as it
// is. In the arena.
char *lsp_uri_to_path(const char *uri);

// The file:// URI of a path, percent-encoded, as a client expects it. In the arena.
char *lsp_path_to_uri(const char *path);

// The first declaration of `pf` at the top level of its file, the rest linked by `next`; NULL when
// it has no AST. Declarations a parse made outside the AST, such as generic impls, are not there.
ASTNode *lsp_project_top_level(const ProjectFile *pf);

// Find a file in the project by its URI, however the client encodes it.
ProjectFile *lsp_project_get_file(const char *uri);

// The text of the document `uri`, which the positions of a message about it count in: what the
// server holds of a file of the project, else what the file holds. NULL when it cannot be read.
const char *lsp_project_document_text(const char *uri);
// Line `line` (from 0) of `text`, or the line that many lines after the start of a line `text`
// is; NULL when the text ends before it.
const char *lsp_text_line(const char *text, int line);
// A column of the line that starts at `line_text`, between how the server counts it, in bytes,
// and how the protocol does, in UTF-16 code units: `é` is two bytes and one unit, `😀` four
// bytes and two units. The two are the same on a line of ASCII, for a column past the end of
// the line, and with no line (NULL).
int lsp_byte_col(const char *line_text, int character);
int lsp_client_col(const char *line_text, int byte_col);
// Find a file in the project by its path, as tokens name it (Token.file); NULL if not there.
ProjectFile *lsp_project_get_file_by_path(const char *path);

// The module that `pf` imports as `alias` (`import "geo.zc" as geo`), as the last parse of `pf`
// read its imports; NULL if no import has that alias or the server has not read the module.
ProjectFile *lsp_project_aliased_module(const ProjectFile *pf, const char *alias);

// The declaration of the type `name` (a struct, an enum, a trait or an alias, by the name the
// parser gives it) that the file `path` sees: its own, or one of a file it imports, directly or
// through another import. The server parses the whole workspace with one context, so a type of
// that name in a file `path` does not import is not this one. NULL when no file it sees declares
// it.
ASTNode *lsp_project_visible_type(const char *path, const char *name);

// Writes to `out` what an `import` in the file `importer` writes to import the file `target`: the
// path from `std/` for a file of the standard library (`std/net/http.zc`), the path relative to
// `importer` otherwise (`../shapes.zc`). Each is checked as the parser resolves an import. Returns
// 0 when it leads to `target` neither way.
int lsp_project_import_text(const char *importer, const char *target, char *out, size_t size);

// Update a file (re-parse and re-index)
void lsp_project_update_file(const char *uri, const char *src);

// Runs the typechecker on the document, as `zc build` does after parsing it: what it reports goes
// to the compiler's diagnostic consumer. Nothing runs when the document did not parse cleanly.
void lsp_project_check_file(const char *uri);

// Remember the latest text of an open document (outside the arena) so a rebuild can
// re-apply it.
void lsp_project_track_document(const char *uri, const char *src);

// Forget a document the client closed: a rebuild reads it from disk again.
void lsp_project_untrack_document(const char *uri);

// Whether the client holds `uri` open, however it encodes the URI: the server keeps its text, not
// the file's on disk.
int lsp_project_is_tracked(const char *uri);

// Whether the workspace scan takes the file `path`: a .zc file under the root, in no directory and
// with no name that starts with `.` or that the .gitignore or `exclude` skips.
int lsp_project_in_workspace(const char *path);

// Drop a file gone from disk: what is found by going over the project's files (references,
// workspace symbols, definitions) no longer finds it, and the files that imported it no longer see
// it. What its parse registered in the parser context stays, as what a file no longer declares
// does after an edit.
void lsp_project_remove_file(ProjectFile *pf);

// Calls `visit` with the URI and latest text of each open document, other than `seen`, whose file
// sees `seen`: imports it, directly or through another import. `seen` may be gone from disk and
// from the project: the documents are matched by the path their imports resolved it to.
void lsp_project_visit_documents_seeing(const ProjectFile *seen,
                                        void (*visit)(const char *uri, const char *source));

// Calls `visit` with the URI and latest text of each open document.
void lsp_project_visit_documents(void (*visit)(const char *uri, const char *source));

// Arena usage right after the last full build (workspace indexing or rebuild).
size_t lsp_project_built_total(void);

// Rewind the arena to `base`, restore the compiler state saved together with it and
// rebuild the project from disk plus the tracked documents. Every pointer into the
// arena taken after `base` is invalid afterwards.
void lsp_project_rebuild(ZarenaMark base, const ZenCompiler *base_compiler);

// The definition of the symbol that `r`, a range of `pf`, names: `r` itself if it is a definition.
// NULL when the file that declares it has no definition there (a declaration not in the index,
// such as one the parser generates). The file goes to *def_file, if given.
LSPRange *lsp_project_definition(ProjectFile *pf, LSPRange *r, ProjectFile **def_file);

typedef struct ReferenceResult
{
    char *uri;
    LSPRange *range;
    struct ReferenceResult *next;
} ReferenceResult;

// The ranges of the workspace's files that name the symbol declared at `definition` (see
// lsp_range_names): its declaration and its uses.
ReferenceResult *lsp_project_find_references(Token definition);

#endif

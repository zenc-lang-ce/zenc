// SPDX-License-Identifier: MIT

#ifndef ZC_ALLOW_INTERNAL
#error "lsp/lsp_analysis.h is internal to Zen C. Include the appropriate public header instead."
#endif

#ifndef LSP_ANALYSIS_H
#define LSP_ANALYSIS_H

#include "diagnostics/diagnostics.h"

struct cJSON;

// The diagnostics of the open documents: collected while a document is checked and published.
void lsp_diagnose_consumer(void *data, const ZenDiagnostic *d);
// A document opened or edited: analyze it, keep its text and, when the text is not the one the
// server had, analyze again the open documents that import it, directly or not.
void lsp_change_file(const char *uri, const char *src);
// A document closed: back to the file on disk, and its diagnostics cleared.
void lsp_close_file(const char *uri);
// A file created, changed or deleted on disk (workspace/didChangeWatchedFiles), unless the client
// holds it open: read again, added to the project or dropped from it, and the open documents that
// import it, directly or not, analyzed again. A directory deleted drops the files of the project
// in it, as if each had been reported. Returns 1 when the file was added: no import names
// it yet, so it is lsp_check_open_documents() that analyzes them, once for all the files of a
// notification.
int lsp_file_changed_on_disk(const char *uri);
// Analyzes again every open document, and publishes its diagnostics.
void lsp_check_open_documents(void);

// The handlers of the requests: each returns the `result` of its response, which
// lsp_handle_message sends. NULL answers `null`.
struct cJSON *lsp_goto_definition(const char *uri, int line, int col);
struct cJSON *lsp_hover(const char *uri, int line, int col);
// `trigger` is the character that opened the completion on its own (`.`, `:`), NULL when it was
// asked for.
struct cJSON *lsp_completion(const char *uri, int line, int col, const char *trigger);
struct cJSON *lsp_document_symbol(const char *uri);
struct cJSON *lsp_workspace_symbol(const char *query);
struct cJSON *lsp_references(const char *uri, int line, int col);
struct cJSON *lsp_signature_help(const char *uri, int line, int col);
struct cJSON *lsp_rename(const char *uri, int line, int col, const char *new_name);
// The code actions at (line, col): writing the methods that an impl of a trait lacks, and
// importing a file that declares the type named there when the file does not see one.
struct cJSON *lsp_code_actions(const char *uri, int line, int col);

#endif
